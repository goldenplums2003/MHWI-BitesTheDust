#include "tas_hook.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "safe_probe.h"

// BTD 移植：mingw 没有 _InterlockedCompareExchange128。语义照 MSVC：成功返回 1；
// 无论成败，comparand[0..1] 都改成目标处原来的 16 字节（低 8 字节在 [0]）。需要 -mcx16。
static inline unsigned char _InterlockedCompareExchange128(volatile long long* dest, long long hi, long long lo,
                                                           long long* comparand) noexcept {
    const unsigned __int128 expect = (static_cast<unsigned __int128>(static_cast<unsigned long long>(comparand[1])) << 64) |
                                     static_cast<unsigned long long>(comparand[0]);
    const unsigned __int128 desired = (static_cast<unsigned __int128>(static_cast<unsigned long long>(hi)) << 64) |
                                      static_cast<unsigned long long>(lo);
    const unsigned __int128 old =
        __sync_val_compare_and_swap(reinterpret_cast<volatile unsigned __int128*>(dest), expect, desired);
    comparand[0] = static_cast<long long>(static_cast<unsigned long long>(old));
    comparand[1] = static_cast<long long>(static_cast<unsigned long long>(old >> 64));
    return old == expect ? 1 : 0;
}

namespace tas {
namespace {

constexpr std::size_t      kRelayOffset      = 0x00U;
constexpr std::size_t      kRelayTargetOff   = 0x08U; // Naturally 8-byte aligned inside 16-byte relay
constexpr std::size_t      kTrampolineOffset = 0x20U;
constexpr std::size_t      kHookPageSize     = 0x1000U;  // Isolated strict-W^X 4KB page per hook
constexpr std::size_t      kArenaReserveSize = 0x20000U; // Single 128KB OS reservation = 32 isolated 4KB pages
constexpr std::uint32_t    kPagesPerArena    = static_cast<std::uint32_t>(kArenaReserveSize / kHookPageSize); // 32
constexpr std::uint32_t    kMaxArenas        = 16U;
constexpr std::uintptr_t   kMaxRel32Span     = 0x7FFD0000ULL; // 128KB safety margin; still clears 0x1C0000000 from 0x140485D90
constexpr int              kMaxCasRetries    = 4;

static_assert(kPagesPerArena == 32U, "SharedReserveArena expects 32 isolated 4KB pages per 128KB arena");

struct SharedReserveArena {
    std::uintptr_t base              = 0U; // 128KB MEM_RESERVE base
    std::uint32_t  activeMask        = 0U; // Bit i = 4KB page i currently owned by a live detour
    std::uint32_t  leakedMask        = 0U; // Bit i = 4KB page i retained alive for unload passthrough
    std::uint32_t  retiredMask       = 0U; // Bit i = 4KB page i drained cleanly; kept committed RX and reusable
    std::uint32_t  everActivatedMask = 0U; // Bit i = 4KB page i ever became executable (NEVER MEM_DECOMMIT)
};

std::mutex         g_codePatchMx; // Serializes all code patches & relay writes (acquired before g_arenaMx)
std::mutex         g_arenaMx;
SharedReserveArena g_arenas[kMaxArenas]{};

void FormatErr(char* errBuf, std::size_t errCap, const char* fmt, ...) noexcept {
    if (!errBuf || errCap == 0U || !fmt) return;
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(errBuf, errCap, fmt, ap);
    va_end(ap);
    errBuf[errCap - 1U] = '\0';
}

bool InRel32(std::uintptr_t from, std::uintptr_t to) noexcept {
    const std::int64_t diff = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from);
    return diff >= static_cast<std::int64_t>(INT32_MIN) &&
           diff <= static_cast<std::int64_t>(INT32_MAX);
}

// Emits a 16-byte relay whose target pointer sits at offset +8 (8-byte aligned):
//   +0x00: 90 90                   nop; nop
//   +0x02: FF 25 00 00 00 00       jmp qword ptr [rip + 0]
//   +0x08: <uint64_t target>
void EmitAlignedAbsJmp16(std::uint8_t* dst, std::uintptr_t target) noexcept {
    dst[0] = 0x90;
    dst[1] = 0x90;
    dst[2] = 0xFF;
    dst[3] = 0x25;
    dst[4] = 0x00;
    dst[5] = 0x00;
    dst[6] = 0x00;
    dst[7] = 0x00;
    const auto t64 = static_cast<std::uint64_t>(target);
    std::memcpy(dst + kRelayTargetOff, &t64, sizeof(t64));
}

void EmitAbsJmp14(std::uint8_t* dst, std::uintptr_t target) noexcept {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    const auto t64 = static_cast<std::uint64_t>(target);
    std::memcpy(dst + 6U, &t64, sizeof(t64));
}

// Fast VirtualQuery region-leapfrogging 64KB MEM_RESERVE allocator inside [reqMin, reqMax].
// Scans upward first from `anchor` (full RegionSize hops, <0.1ms), then downward with
// AllocationBase leapfrogging + 64KB aligned steps, skipping sub-64KB MEM_FREE tails.
std::uintptr_t ReserveArena64KFast(std::uintptr_t reqMin,
                                   std::uintptr_t reqMax,
                                   std::uintptr_t anchor) noexcept {
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    const std::uintptr_t gran  = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000ULL;
    const std::uintptr_t rSize = (kArenaReserveSize >= gran) ? kArenaReserveSize : gran;
    const std::uintptr_t sysLo = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
    const std::uintptr_t sysHi = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);

    const std::uintptr_t minAddr = (std::max<std::uintptr_t>)(reqMin, (std::max<std::uintptr_t>)(gran, sysLo));
    const std::uintptr_t maxAddr = (std::min<std::uintptr_t>)(reqMax, sysHi);
    if (maxAddr <= minAddr + rSize) return 0U;
    if (anchor < minAddr) anchor = minAddr;
    if (anchor > maxAddr) anchor = maxAddr;

    // 1. Scan UPWARD from anchor (VirtualQuery returns full forward RegionSize -> ~50 calls for 2GB!)
    std::uintptr_t cur = anchor;
    for (int iter = 0; iter < 65536 && cur + rSize <= maxAddr; ++iter) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0U ||
            mbi.RegionSize == 0U) {
            break;
        }
        const auto regBase = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        if (regBase > UINTPTR_MAX - mbi.RegionSize) break;
        const std::uintptr_t regEnd = regBase + mbi.RegionSize;

        if (mbi.State == MEM_FREE && mbi.RegionSize >= rSize) {
            const std::uintptr_t lo = (std::max)(minAddr, regBase);
            const std::uintptr_t hi = (std::min)(maxAddr, regEnd);
            if (hi >= lo + rSize) {
                std::uintptr_t cand = (lo + gran - 1ULL) & ~(gran - 1ULL);
                for (int tries = 0; tries < 64 && cand + rSize <= hi; ++tries) {
                    if (void* p = ::VirtualAlloc(reinterpret_cast<void*>(cand), rSize,
                                                 MEM_RESERVE, PAGE_NOACCESS)) {
                        return reinterpret_cast<std::uintptr_t>(p);
                    }
                    if (cand > UINTPTR_MAX - gran) break;
                    cand += gran;
                }
            }
        }
        if (regEnd <= cur || regEnd >= maxAddr) break;
        cur = regEnd;
    }

    // 2. Scan DOWNWARD from anchor with AllocationBase leapfrogging + 64KB steps
    cur = anchor;
    for (int iter = 0; iter < 65536 && cur > minAddr + rSize; ++iter) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cur - 1U), &mbi, sizeof(mbi)) == 0U) break;
        const auto regBase   = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto allocBase = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);

        if (mbi.State != MEM_FREE) {
            // Leap across the entire committed/reserved allocation in 1 syscall!
            const std::uintptr_t nextCur = (allocBase != 0U && allocBase < regBase) ? allocBase : regBase;
            if (nextCur >= cur || nextCur <= minAddr) break;
            cur = nextCur;
            continue;
        }

        if (cur < rSize) break;
        const std::uintptr_t cand = (cur - rSize) & ~(gran - 1ULL);
        if (cand < minAddr) break;

        MEMORY_BASIC_INFORMATION mbiCand{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cand), &mbiCand, sizeof(mbiCand)) == 0U) break;
        if (mbiCand.State == MEM_FREE && mbiCand.RegionSize >= rSize && cand + rSize <= maxAddr) {
            if (void* p = ::VirtualAlloc(reinterpret_cast<void*>(cand), rSize,
                                         MEM_RESERVE, PAGE_NOACCESS)) {
                return reinterpret_cast<std::uintptr_t>(p);
            }
        }

        const auto candBase  = reinterpret_cast<std::uintptr_t>(mbiCand.BaseAddress);
        const auto candAlloc = reinterpret_cast<std::uintptr_t>(mbiCand.AllocationBase);
        std::uintptr_t nextCur = cand;
        if (mbiCand.State != MEM_FREE && candAlloc != 0U && candAlloc < candBase) {
            nextCur = candAlloc;
        } else if (nextCur >= cur) {
            if (cur <= gran) break;
            nextCur = cur - gran;
        }
        if (nextCur <= minAddr || nextCur >= cur) break;
        cur = nextCur;
    }

    // 3. Fallback OS probes
    void* rejected[16]{};
    int rejectedCnt = 0;
    std::uintptr_t chosen = 0U;
    for (int probe = 0; probe < 16; ++probe) {
        void* p = ::VirtualAlloc(nullptr, rSize, MEM_RESERVE, PAGE_NOACCESS);
        if (!p) break;
        const auto addr = reinterpret_cast<std::uintptr_t>(p);
        if (addr >= minAddr && addr + rSize <= maxAddr) {
            chosen = addr;
            break;
        }
        rejected[rejectedCnt++] = p;
    }
    for (int i = 0; i < rejectedCnt; ++i) {
        ::VirtualFree(rejected[i], 0U, MEM_RELEASE);
    }
    return chosen;
}

bool AllocIsolatedHookPage(std::uintptr_t site,
                           std::uint32_t& outArenaIdx,
                           std::uint32_t& outPageIdx,
                           std::uintptr_t& outPageAddr,
                           bool& outWasRetired) noexcept {
    outArenaIdx   = 0xFFFFFFFFU;
    outPageIdx    = 0xFFFFFFFFU;
    outPageAddr   = 0U;
    outWasRetired = false;

    std::lock_guard<std::mutex> lk(g_arenaMx);

    // 1. Prefer a fresh uncommitted 4KB page inside an existing 128KB arena within +/-2GB of `site`
    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        SharedReserveArena& ar = g_arenas[a];
        if (!ar.base) continue;
        const std::uint32_t usedOrRetired = ar.activeMask | ar.leakedMask | ar.retiredMask;
        if (usedOrRetired == 0xFFFFFFFFU) continue;
        for (std::uint32_t p = 0U; p < kPagesPerArena; ++p) {
            const std::uint32_t bit = (1U << p);
            if ((usedOrRetired & bit) != 0U) continue;
            const std::uintptr_t pageAddr = ar.base + static_cast<std::uintptr_t>(p) * kHookPageSize;
            if (!InRel32(site + 5U, pageAddr + kRelayOffset)) continue;
            if (::VirtualAlloc(reinterpret_cast<void*>(pageAddr), kHookPageSize,
                               MEM_COMMIT, PAGE_READWRITE)) {
                std::memset(reinterpret_cast<void*>(pageAddr), 0xCC, kHookPageSize);
                ar.activeMask |= bit;
                outArenaIdx    = a;
                outPageIdx     = p;
                outPageAddr    = pageAddr;
                outWasRetired  = false;
                return true;
            }
        }
    }

    // 2. Reserve one new 128KB arena within +/-0x7FFD0000 of `site` and commit page 0
    std::uint32_t freeArena = kMaxArenas;
    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        if (!g_arenas[a].base) {
            freeArena = a;
            break;
        }
    }
    if (freeArena < kMaxArenas) {
        const std::uintptr_t reqMin = (site > kMaxRel32Span) ? (site - kMaxRel32Span) : 0x10000ULL;
        const std::uintptr_t reqMax = (site <= UINTPTR_MAX - kMaxRel32Span) ? (site + kMaxRel32Span) : UINTPTR_MAX;
        const std::uintptr_t base = ReserveArena64KFast(reqMin, reqMax, site);
        if (base && InRel32(site + 5U, base + kRelayOffset)) {
            if (::VirtualAlloc(reinterpret_cast<void*>(base), kHookPageSize, MEM_COMMIT, PAGE_READWRITE)) {
                std::memset(reinterpret_cast<void*>(base), 0xCC, kHookPageSize);
                g_arenas[freeArena].base              = base;
                g_arenas[freeArena].activeMask        = 1U;
                g_arenas[freeArena].leakedMask        = 0U;
                g_arenas[freeArena].retiredMask       = 0U;
                g_arenas[freeArena].everActivatedMask = 0U;
                outArenaIdx   = freeArena;
                outPageIdx    = 0U;
                outPageAddr   = base;
                outWasRetired = false;
                return true;
            }
        }
        if (base) ::VirtualFree(reinterpret_cast<void*>(base), 0U, MEM_RELEASE);
    }

    // 3. Last resort only: recycle a retired committed RX page (keeps EXECUTE intact on rewrite)
    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        SharedReserveArena& ar = g_arenas[a];
        if (!ar.base || ar.retiredMask == 0U) continue;
        for (std::uint32_t p = 0U; p < kPagesPerArena; ++p) {
            const std::uint32_t bit = (1U << p);
            if ((ar.retiredMask & bit) == 0U || ((ar.activeMask | ar.leakedMask) & bit) != 0U) continue;
            const std::uintptr_t pageAddr = ar.base + static_cast<std::uintptr_t>(p) * kHookPageSize;
            if (!InRel32(site + 5U, pageAddr + kRelayOffset)) continue;
            ar.retiredMask &= ~bit;
            ar.activeMask  |= bit;
            outArenaIdx     = a;
            outPageIdx      = p;
            outPageAddr     = pageAddr;
            outWasRetired   = true;
            return true;
        }
    }
    return false;
}

bool WriteAndSealIsolatedPage(std::uintptr_t pageAddr,
                              const std::uint8_t* codeBuf,
                              std::size_t codeLen,
                              bool wasRetired) noexcept {
    if (!pageAddr || !codeBuf || codeLen == 0U || codeLen > kHookPageSize) return false;
    DWORD oldProt = 0;
    // Retired pages remain executable (RX -> RWX -> RX) so preempted threads exiting origTramp never hit DEP/0xCC.
    const DWORD writeProt = wasRetired ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    if (!::VirtualProtect(reinterpret_cast<void*>(pageAddr), kHookPageSize, writeProt, &oldProt)) {
        return false;
    }
    if (!wasRetired) {
        std::memset(reinterpret_cast<void*>(pageAddr), 0xCC, kHookPageSize);
    }
    std::memcpy(reinterpret_cast<void*>(pageAddr), codeBuf, codeLen);
    if (!::VirtualProtect(reinterpret_cast<void*>(pageAddr), kHookPageSize, PAGE_EXECUTE_READ, &oldProt)) {
        return false;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<void*>(pageAddr), kHookPageSize);
    return true;
}

bool WriteRelayTargetSEH(std::uintptr_t pageAddr, std::uintptr_t newTarget) noexcept {
    return probe::Try([&]() {
        auto* targetSlot = reinterpret_cast<volatile LONG64*>(pageAddr + kRelayTargetOff);
        _InterlockedExchange64(targetSlot, static_cast<LONG64>(newTarget));
    });
}

void RedirectIsolatedPageRelayLocked(std::uintptr_t pageAddr, std::uintptr_t newTarget) noexcept {
    if (!pageAddr) return;
    DWORD oldProt = 0;
    // Page is live (threads may execute its relay): flip RX -> RWX -> RX (never dropping EXECUTE)
    if (::VirtualProtect(reinterpret_cast<void*>(pageAddr), 64U, PAGE_EXECUTE_READWRITE, &oldProt)) {
        const bool ok = WriteRelayTargetSEH(pageAddr, newTarget);
        DWORD tmpProt = 0;
        ::VirtualProtect(reinterpret_cast<void*>(pageAddr), 64U, oldProt, &tmpProt);
        if (ok) {
            ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<void*>(pageAddr), 64U);
        }
    }
}

void ReleaseIsolatedHookPage(std::uint32_t arenaIdx,
                             std::uint32_t pageIdx,
                             bool retainLeaked,
                             bool neverActivated = false) noexcept {
    std::lock_guard<std::mutex> lk(g_arenaMx);
    if (arenaIdx >= kMaxArenas || pageIdx >= kPagesPerArena) return;
    SharedReserveArena& ar = g_arenas[arenaIdx];
    if (!ar.base) return;
    const std::uint32_t bit = (1U << pageIdx);
    ar.activeMask &= ~bit;
    if (retainLeaked) {
        ar.leakedMask |= bit;
        return;
    }
    if (!neverActivated) {
        // Never MEM_DECOMMIT a page that live game threads could still be exiting from.
        ar.everActivatedMask |= bit;
        ar.retiredMask       |= bit;
        return;
    }
    if ((ar.everActivatedMask & bit) != 0U) {
        ar.retiredMask |= bit;
        return;
    }
    const std::uintptr_t pageAddr = ar.base + static_cast<std::uintptr_t>(pageIdx) * kHookPageSize;
    ::VirtualFree(reinterpret_cast<void*>(pageAddr), kHookPageSize, MEM_DECOMMIT);
    if (ar.activeMask == 0U && ar.leakedMask == 0U && ar.retiredMask == 0U && ar.everActivatedMask == 0U) {
        ::VirtualFree(reinterpret_cast<void*>(ar.base), 0U, MEM_RELEASE);
        ar.base = 0U;
    }
}

bool TryReadBytesSEH(std::uintptr_t addr, std::uint8_t* dst, std::size_t len) noexcept {
    if (!addr || !dst || len == 0U) return false;
    return probe::Copy(dst, reinterpret_cast<const void*>(addr), len);
}

bool IsCanonicalExecutableAddr(std::uintptr_t addr) noexcept {
    if (addr < 0x10000ULL || addr > 0x00007FFFFFFF0000ULL) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0U) return false;
    if (mbi.State != MEM_COMMIT) return false;
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & kExecMask) != 0U;
}

bool CompareAndPatch8SEH(std::uintptr_t      site,
                           std::size_t         siteOff8,
                           const std::uint8_t* expected,
                           const std::uint8_t* desired,
                           std::size_t         len) noexcept {
    bool ok = false;
    if (!probe::Try([&]() {
        auto* qwordPtr = reinterpret_cast<volatile LONG64*>(site & ~7ULL);
        LONG64 cur = *qwordPtr;
        for (;;) {
            std::uint8_t buf[8];
            std::memcpy(buf, &cur, 8U);
            if (std::memcmp(buf + siteOff8, expected, len) != 0) {
                ok = false;
                break;
            }
            std::memcpy(buf + siteOff8, desired, len);
            LONG64 next = 0;
            std::memcpy(&next, buf, 8U);
            const LONG64 prev = _InterlockedCompareExchange64(qwordPtr, next, cur);
            if (prev == cur) {
                ok = true;
                break;
            }
            cur = prev;
        }
    })) {
        return false;
    }
    return ok;
}

bool CompareAndPatch16SEH(std::uintptr_t      site,
                            std::size_t         siteOff16,
                            const std::uint8_t* expected,
                            const std::uint8_t* desired,
                            std::size_t         len) noexcept {
    bool ok = false;
    if (!probe::Try([&]() {
        auto* dqPtr = reinterpret_cast<volatile LONG64*>(site & ~15ULL);
        LONG64 cur[2];
        cur[0] = dqPtr[0];
        cur[1] = dqPtr[1];
        for (;;) {
            std::uint8_t buf[16];
            std::memcpy(buf, cur, 16U);
            if (std::memcmp(buf + siteOff16, expected, len) != 0) {
                ok = false;
                break;
            }
            std::memcpy(buf + siteOff16, desired, len);
            LONG64 next[2];
            std::memcpy(next, buf, 16U);
            if (_InterlockedCompareExchange128(dqPtr, next[1], next[0], cur) != 0) {
                ok = true;
                break;
            }
        }
    })) {
        return false;
    }
    return ok;
}

bool CompareAndPatchBytesAtomicLocked(std::uintptr_t      site,
                                      const std::uint8_t* expected,
                                      const std::uint8_t* desired,
                                      std::size_t         len) noexcept {
    if (!site || !expected || !desired || len < 5U || len > 15U) return false;

    const std::uintptr_t siteOff8  = site & 7ULL;
    const std::uintptr_t siteOff16 = site & 15ULL;
    // Reject patches crossing a 16-byte atomic cmpxchg16b boundary (never fall back to non-atomic memcpy)
    if (siteOff16 + len > 16U) {
        return false;
    }

    std::uintptr_t protBase = (siteOff8 + len <= 8U) ? (site & ~7ULL) : (site & ~15ULL);
    std::size_t    protLen  = (siteOff8 + len <= 8U) ? 8U : 16U;

    DWORD oldProt = 0;
    if (!::VirtualProtect(reinterpret_cast<void*>(protBase), protLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }

    const bool patched = (siteOff8 + len <= 8U)
        ? CompareAndPatch8SEH(site, siteOff8, expected, desired, len)
        : CompareAndPatch16SEH(site, siteOff16, expected, desired, len);

    DWORD tmpProt = 0;
    ::VirtualProtect(reinterpret_cast<void*>(protBase), protLen, oldProt, &tmpProt);
    if (patched) {
        ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<void*>(site), len);
    }
    return patched;
}

bool IsLegacyPrefix(std::uint8_t b) noexcept {
    switch (b) {
        case 0x26: case 0x2E: case 0x36: case 0x3E:
        case 0x64: case 0x65: case 0x66: case 0x67:
        case 0xF0: case 0xF2: case 0xF3:
            return true;
        default:
            return false;
    }
}

struct DecodedInsn {
    std::size_t length      = 0U;
    bool        isRipRel    = false;
    std::size_t dispOff     = 0U; // Offset of rel32/disp32 or rel8 from instruction start
    std::uint8_t relKind    = 0U; // 0=none, 1=ModRM RIP disp32, 2=E8/E9 rel32, 3=0F 8x rel32, 4=EB rel8, 5=7x rel8
    std::uint8_t branchOp   = 0U;
};

bool ParseModRm(const std::uint8_t* code,
                std::size_t         maxLen,
                std::size_t&        pos,
                bool                has67,
                bool&               outIsRipRel,
                std::size_t&        outDispOff,
                std::uint8_t&       outReg) noexcept {
    if (pos >= maxLen) return false;
    const std::uint8_t modrm = code[pos++];
    const std::uint8_t mod   = (modrm >> 6U) & 3U;
    outReg                   = (modrm >> 3U) & 7U;
    const std::uint8_t rm    = modrm & 7U;
    outIsRipRel              = false;
    outDispOff               = 0U;

    if (mod == 3U) return true;
    if (has67) return false; // 32-bit addressing prefix not expected in x64 prologues

    bool hasDisp32 = false;
    bool hasDisp8  = false;
    if (rm == 4U) {
        if (pos >= maxLen) return false;
        const std::uint8_t sib = code[pos++];
        if (mod == 0U && (sib & 7U) == 5U) {
            hasDisp32 = true;
        }
    } else if (mod == 0U && rm == 5U) {
        outIsRipRel = true;
        outDispOff  = pos;
        hasDisp32   = true;
    }

    if (mod == 1U) {
        hasDisp8 = true;
    } else if (mod == 2U) {
        hasDisp32 = true;
    }

    if (hasDisp8) {
        if (pos + 1U > maxLen) return false;
        pos += 1U;
    } else if (hasDisp32) {
        if (pos + 4U > maxLen) return false;
        pos += 4U;
    }
    return true;
}

bool DecodeOneX64(const std::uint8_t* code, std::size_t maxLen, DecodedInsn& out) noexcept {
    out = DecodedInsn{};
    if (!code || maxLen == 0U) return false;

    std::size_t pos   = 0U;
    bool        has66 = false;
    bool        has67 = false;
    bool        rexW  = false;

    while (pos < maxLen && IsLegacyPrefix(code[pos])) {
        if (code[pos] == 0x66U) has66 = true;
        if (code[pos] == 0x67U) has67 = true;
        ++pos;
    }
    if (pos < maxLen && (code[pos] & 0xF0U) == 0x40U) {
        rexW = (code[pos] & 0x08U) != 0U;
        ++pos;
    }
    if (pos >= maxLen) return false;

    const std::uint8_t op = code[pos++];
    std::size_t immBytes  = 0U;
    bool        hasModRm  = false;

    if (op == 0x0FU) {
        if (pos >= maxLen) return false;
        const std::uint8_t op2 = code[pos++];
        if (op2 >= 0x80U && op2 <= 0x8FU) {
            if (pos + 4U > maxLen) return false;
            out.relKind  = 3U;
            out.branchOp = op2;
            out.dispOff  = pos;
            pos += 4U;
            out.length = pos;
            return true;
        }
        if (op2 == 0x38U) {
            if (pos >= maxLen) return false;
            ++pos; // op3
            hasModRm = true;
        } else if (op2 == 0x3AU) {
            if (pos >= maxLen) return false;
            ++pos; // op3
            hasModRm = true;
            immBytes = 1U;
        } else if (op2 == 0xA2U || op2 == 0x31U || op2 == 0x05U || op2 == 0x0BU ||
                   op2 == 0xA0U || op2 == 0xA1U || op2 == 0xA8U || op2 == 0xA9U ||
                   (op2 >= 0xC8U && op2 <= 0xCFU)) {
            hasModRm = false;
        } else {
            hasModRm = true;
            if (op2 == 0x70U || op2 == 0x71U || op2 == 0x72U || op2 == 0x73U ||
                op2 == 0xA4U || op2 == 0xACU || op2 == 0xBAU || op2 == 0xC2U ||
                op2 == 0xC4U || op2 == 0xC5U || op2 == 0xC6U) {
                immBytes = 1U;
            }
        }
    } else if (op == 0xE8U || op == 0xE9U) {
        if (pos + 4U > maxLen) return false;
        out.relKind  = 2U;
        out.branchOp = op;
        out.dispOff  = pos;
        pos += 4U;
        out.length = pos;
        return true;
    } else if (op == 0xEBU) {
        if (pos + 1U > maxLen) return false;
        out.relKind  = 4U;
        out.branchOp = op;
        out.dispOff  = pos;
        pos += 1U;
        out.length = pos;
        return true;
    } else if (op >= 0x70U && op <= 0x7FU) {
        if (pos + 1U > maxLen) return false;
        out.relKind  = 5U;
        out.branchOp = op;
        out.dispOff  = pos;
        pos += 1U;
        out.length = pos;
        return true;
    } else if ((op >= 0x50U && op <= 0x5FU) ||
               (op >= 0x90U && op <= 0x9FU) ||
               op == 0xC3U || op == 0xC9U || op == 0xCCU ||
               op == 0xF4U || op == 0xF5U || op == 0xF8U || op == 0xF9U ||
               op == 0xFCU || op == 0xFDU) {
        hasModRm = false;
    } else if ((op >= 0xB0U && op <= 0xB7U) ||
               op == 0x6AU || op == 0x04U || op == 0x0CU || op == 0x14U || op == 0x1CU ||
               op == 0x24U || op == 0x2CU || op == 0x34U || op == 0x3CU || op == 0xA8U ||
               op == 0xCDU) {
        immBytes = 1U;
    } else if (op >= 0xB8U && op <= 0xBFU) {
        immBytes = rexW ? 8U : (has66 ? 2U : 4U);
    } else if (op == 0x68U || op == 0x05U || op == 0x0DU || op == 0x15U || op == 0x1DU ||
               op == 0x25U || op == 0x2DU || op == 0x35U || op == 0x3DU || op == 0xA9U) {
        immBytes = (!rexW && has66) ? 2U : 4U;
    } else if (op == 0xC2U) {
        immBytes = 2U;
    } else if (op == 0xC8U) {
        immBytes = 3U;
    } else if (op >= 0xA0U && op <= 0xA3U) {
        immBytes = has67 ? 4U : 8U;
    } else if (op == 0xC4U || op == 0xC5U) {
        // VEX-encoded instructions (rare in prologues; fail cleanly rather than mis-decoding)
        return false;
    } else {
        // Standard ModRM instructions
        switch (op) {
            case 0x00: case 0x01: case 0x02: case 0x03:
            case 0x08: case 0x09: case 0x0A: case 0x0B:
            case 0x10: case 0x11: case 0x12: case 0x13:
            case 0x18: case 0x19: case 0x1A: case 0x1B:
            case 0x20: case 0x21: case 0x22: case 0x23:
            case 0x28: case 0x29: case 0x2A: case 0x2B:
            case 0x30: case 0x31: case 0x32: case 0x33:
            case 0x38: case 0x39: case 0x3A: case 0x3B:
            case 0x63:
            case 0x84: case 0x85: case 0x86: case 0x87:
            case 0x88: case 0x89: case 0x8A: case 0x8B:
            case 0x8D: case 0x8F:
            case 0xD0: case 0xD1: case 0xD2: case 0xD3:
            case 0xFE: case 0xFF:
                hasModRm = true;
                break;
            case 0x6B: case 0x80: case 0x82: case 0x83:
            case 0xC0: case 0xC1: case 0xC6:
                hasModRm = true;
                immBytes = 1U;
                break;
            case 0x69: case 0x81: case 0xC7:
                hasModRm = true;
                immBytes = (!rexW && has66) ? 2U : 4U;
                break;
            case 0xF6:
            case 0xF7:
                hasModRm = true;
                break;
            default:
                return false;
        }
    }

    if (hasModRm) {
        bool         isRip   = false;
        std::size_t  dispOff = 0U;
        std::uint8_t reg     = 0U;
        if (!ParseModRm(code, maxLen, pos, has67, isRip, dispOff, reg)) return false;
        if (op == 0xF6U && (reg == 0U || reg == 1U)) immBytes = 1U;
        if (op == 0xF7U && (reg == 0U || reg == 1U)) immBytes = (!rexW && has66) ? 2U : 4U;
        if (isRip) {
            out.isRipRel = true;
            out.relKind  = 1U;
            out.dispOff  = dispOff;
        }
    }

    if (pos + immBytes > maxLen) return false;
    pos += immBytes;
    out.length = pos;
    return true;
}

} // namespace

std::size_t RelocatePrologueX64(std::uintptr_t      srcAddr,
                                const std::uint8_t* srcBytes,
                                std::size_t         srcLen,
                                std::uintptr_t      dstAddr,
                                std::uint8_t*       dstBuf,
                                std::size_t         dstCap) noexcept {
    if (!srcBytes || !dstBuf || srcLen == 0U || dstCap == 0U) return 0U;

    std::size_t srcPos = 0U;
    std::size_t dstPos = 0U;

    while (srcPos < srcLen) {
        DecodedInsn insn{};
        if (!DecodeOneX64(srcBytes + srcPos, srcLen - srcPos, insn) || insn.length == 0U) {
            return 0U;
        }

        const std::uintptr_t origNextRip = srcAddr + srcPos + insn.length;

        if (insn.relKind == 0U) {
            if (dstPos + insn.length > dstCap) return 0U;
            std::memcpy(dstBuf + dstPos, srcBytes + srcPos, insn.length);
            dstPos += insn.length;
        } else if (insn.relKind == 1U || insn.relKind == 2U || insn.relKind == 3U) {
            std::int32_t origDisp = 0;
            std::memcpy(&origDisp, srcBytes + srcPos + insn.dispOff, sizeof(origDisp));
            const auto target = static_cast<std::uintptr_t>(
                static_cast<std::int64_t>(origNextRip) + static_cast<std::int64_t>(origDisp));

            if (dstPos + insn.length <= dstCap && InRel32(dstAddr + dstPos + insn.length, target)) {
                std::memcpy(dstBuf + dstPos, srcBytes + srcPos, insn.length);
                const auto newDisp = static_cast<std::int32_t>(
                    static_cast<std::int64_t>(target) -
                    static_cast<std::int64_t>(dstAddr + dstPos + insn.length));
                std::memcpy(dstBuf + dstPos + insn.dispOff, &newDisp, sizeof(newDisp));
                dstPos += insn.length;
            } else if (insn.relKind == 2U && insn.branchOp == 0xE9U) {
                if (dstPos + 14U > dstCap) return 0U;
                EmitAbsJmp14(dstBuf + dstPos, target);
                dstPos += 14U;
            } else {
                return 0U;
            }
        } else if (insn.relKind == 4U) {
            const auto rel8 = static_cast<std::int8_t>(srcBytes[srcPos + insn.dispOff]);
            const auto target = static_cast<std::uintptr_t>(
                static_cast<std::int64_t>(origNextRip) + static_cast<std::int64_t>(rel8));
            if (target >= srcAddr && target < srcAddr + srcLen) return 0U; // internal jump unsupported
            if (dstPos + 5U <= dstCap && InRel32(dstAddr + dstPos + 5U, target)) {
                dstBuf[dstPos] = 0xE9U;
                const auto newDisp = static_cast<std::int32_t>(
                    static_cast<std::int64_t>(target) - static_cast<std::int64_t>(dstAddr + dstPos + 5U));
                std::memcpy(dstBuf + dstPos + 1U, &newDisp, sizeof(newDisp));
                dstPos += 5U;
            } else if (dstPos + 14U <= dstCap) {
                EmitAbsJmp14(dstBuf + dstPos, target);
                dstPos += 14U;
            } else {
                return 0U;
            }
        } else if (insn.relKind == 5U) {
            const auto rel8 = static_cast<std::int8_t>(srcBytes[srcPos + insn.dispOff]);
            const auto target = static_cast<std::uintptr_t>(
                static_cast<std::int64_t>(origNextRip) + static_cast<std::int64_t>(rel8));
            if (target >= srcAddr && target < srcAddr + srcLen) return 0U;
            if (dstPos + 6U > dstCap || !InRel32(dstAddr + dstPos + 6U, target)) return 0U;
            dstBuf[dstPos]     = 0x0FU;
            dstBuf[dstPos + 1] = static_cast<std::uint8_t>(0x80U | (insn.branchOp & 0x0FU));
            const auto newDisp = static_cast<std::int32_t>(
                static_cast<std::int64_t>(target) - static_cast<std::int64_t>(dstAddr + dstPos + 6U));
            std::memcpy(dstBuf + dstPos + 2U, &newDisp, sizeof(newDisp));
            dstPos += 6U;
        } else {
            return 0U;
        }

        srcPos += insn.length;
    }

    return dstPos;
}

std::uintptr_t ReserveHookArena(std::uintptr_t minSite, std::uintptr_t maxSite) noexcept {
    if (!minSite || maxSite < minSite) return 0U;
    const std::uintptr_t reqMin = (maxSite > kMaxRel32Span) ? (maxSite - kMaxRel32Span) : 0x10000ULL;
    const std::uintptr_t reqMax = (minSite <= UINTPTR_MAX - kMaxRel32Span) ? (minSite + kMaxRel32Span) : UINTPTR_MAX;
    if (reqMax <= reqMin + kArenaReserveSize) return 0U;

    std::lock_guard<std::mutex> lk(g_arenaMx);
    // Reuse an existing arena if one already covers [minSite, maxSite] and has free pages
    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        const SharedReserveArena& ar = g_arenas[a];
        if (!ar.base) continue;
        if ((ar.activeMask | ar.leakedMask) == 0xFFFFFFFFU) continue;
        if (InRel32(minSite + 5U, ar.base + kArenaReserveSize - kHookPageSize) &&
            InRel32(maxSite + 5U, ar.base)) {
            return ar.base;
        }
    }

    std::uint32_t freeArena = kMaxArenas;
    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        if (!g_arenas[a].base) {
            freeArena = a;
            break;
        }
    }
    if (freeArena >= kMaxArenas) return 0U;

    const std::uintptr_t base = ReserveArena64KFast(reqMin, reqMax, maxSite);
    if (!base) return 0U;

    g_arenas[freeArena].base        = base;
    g_arenas[freeArena].activeMask  = 0U;
    g_arenas[freeArena].leakedMask  = 0U;
    g_arenas[freeArena].retiredMask = 0U;
    return base;
}

bool AtomicDetour::Install(std::uintptr_t      site,
                           const std::uint8_t* expectedPrologue,
                           std::size_t         patchLen,
                           const void*         detourFn,
                           char*               errBuf,
                           std::size_t         errCap,
                           bool                allowChain) noexcept {
    if (installed_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!site || !expectedPrologue || !detourFn || patchLen < 5U || patchLen > 15U) {
        FormatErr(errBuf, errCap, "invalid hook args (site=0x%llX len=%zu)",
                  static_cast<unsigned long long>(site), patchLen);
        return false;
    }

    std::lock_guard<std::mutex> codeLk(g_codePatchMx);
    if (installed_.load(std::memory_order_acquire)) {
        return true;
    }

    // Commit one isolated 4KB W^X page inside our shared 64KB +/-2GB reservation ONCE
    // before the CAS retry loop (zero interference with sibling live hooks, <1ms total).
    std::uint32_t  arenaIdx = 0xFFFFFFFFU;
    std::uint32_t  pageIdx  = 0xFFFFFFFFU;
    std::uintptr_t pageAddr = 0U;
    bool           wasRetired = false;
    if (!AllocIsolatedHookPage(site, arenaIdx, pageIdx, pageAddr, wasRetired)) {
        FormatErr(errBuf, errCap, "failed to allocate +/-2GB relay near 0x%llX",
                  static_cast<unsigned long long>(site));
        return false;
    }

    const std::uintptr_t trampAddr = pageAddr + kTrampolineOffset;

    for (int attempt = 0; attempt < kMaxCasRetries; ++attempt) {
        std::uint8_t curBytes[16]{};
        if (!TryReadBytesSEH(site, curBytes, patchLen)) {
            ReleaseIsolatedHookPage(arenaIdx, pageIdx, false, /*neverActivated=*/true);
            FormatErr(errBuf, errCap, "unreadable target at 0x%llX", static_cast<unsigned long long>(site));
            return false;
        }

        const bool     matchesExpected   = (std::memcmp(curBytes, expectedPrologue, patchLen) == 0);
        bool           isChained         = false;
        std::uintptr_t prevTarget        = 0U;
        std::size_t    effectivePatchLen = patchLen;

        if (!matchesExpected) {
            if (allowChain && curBytes[0] == 0xE9U) {
                std::int32_t prevRel = 0;
                std::memcpy(&prevRel, curBytes + 1U, sizeof(prevRel));
                prevTarget = static_cast<std::uintptr_t>(
                    static_cast<std::int64_t>(site + 5U) + static_cast<std::int64_t>(prevRel));
                if (!IsCanonicalExecutableAddr(prevTarget)) {
                    ReleaseIsolatedHookPage(arenaIdx, pageIdx, false, /*neverActivated=*/true);
                    FormatErr(errBuf, errCap,
                              "chained E9 target 0x%llX at 0x%llX is not canonical executable memory",
                              static_cast<unsigned long long>(prevTarget),
                              static_cast<unsigned long long>(site));
                    return false;
                }
                isChained         = true;
                effectivePatchLen = 5U; // Preserve bytes [5..] verbatim when chaining over prior E9
            } else if (allowChain && curBytes[0] == 0xFFU && curBytes[1] == 0x25U) {
                std::uint8_t ind6[6]{};
                if (TryReadBytesSEH(site, ind6, sizeof(ind6))) {
                    std::int32_t disp = 0;
                    std::memcpy(&disp, ind6 + 2U, sizeof(disp));
                    const auto ptrAddr = static_cast<std::uintptr_t>(
                        static_cast<std::int64_t>(site + 6U) + static_cast<std::int64_t>(disp));
                    std::uint8_t ptrBytes[8]{};
                    if (TryReadBytesSEH(ptrAddr, ptrBytes, sizeof(ptrBytes))) {
                        std::memcpy(&prevTarget, ptrBytes, sizeof(prevTarget));
                    }
                }
                if (!IsCanonicalExecutableAddr(prevTarget)) {
                    ReleaseIsolatedHookPage(arenaIdx, pageIdx, false, /*neverActivated=*/true);
                    FormatErr(errBuf, errCap,
                              "chained FF 25 target 0x%llX at 0x%llX is not canonical executable memory",
                              static_cast<unsigned long long>(prevTarget),
                              static_cast<unsigned long long>(site));
                    return false;
                }
                isChained         = true;
                effectivePatchLen = 5U; // Restore exact first 5 bytes on uninstall (byte [5] untouched)
            } else {
                ReleaseIsolatedHookPage(arenaIdx, pageIdx, false, /*neverActivated=*/true);
                FormatErr(errBuf, errCap,
                          "prologue mismatch at 0x%llX (got %02X %02X %02X %02X %02X, exp %02X %02X %02X %02X %02X)",
                          static_cast<unsigned long long>(site),
                          curBytes[0], curBytes[1], curBytes[2], curBytes[3], curBytes[4],
                          expectedPrologue[0], expectedPrologue[1], expectedPrologue[2],
                          expectedPrologue[3], expectedPrologue[4]);
                return false;
            }
        }

        std::uint8_t pageBuf[256];
        std::memset(pageBuf, 0xCC, sizeof(pageBuf));

        // Relay at page + 0x00: 16B aligned abs-jmp to detourFn
        EmitAlignedAbsJmp16(pageBuf + kRelayOffset, reinterpret_cast<std::uintptr_t>(detourFn));

        // Trampoline at page + 0x20:
        //   - Chained: direct 14B abs-jmp to prior hook (`prevTarget`), no prologue copy needed
        //   - Vanilla: relocated stolen prologue + 14B abs-jmp back to `site + patchLen`
        if (isChained) {
            EmitAbsJmp14(pageBuf + kTrampolineOffset, prevTarget);
        } else {
            const std::size_t relocLen = RelocatePrologueX64(
                site, expectedPrologue, patchLen,
                trampAddr, pageBuf + kTrampolineOffset, sizeof(pageBuf) - kTrampolineOffset - 16U);
            if (relocLen == 0U) {
                ReleaseIsolatedHookPage(arenaIdx, pageIdx, false, /*neverActivated=*/true);
                FormatErr(errBuf, errCap, "failed to relocate %zu-byte prologue at 0x%llX",
                          patchLen, static_cast<unsigned long long>(site));
                return false;
            }
            EmitAbsJmp14(pageBuf + kTrampolineOffset + relocLen, site + patchLen);
        }

        if (!WriteAndSealIsolatedPage(pageAddr, pageBuf, sizeof(pageBuf), wasRetired)) {
            ReleaseIsolatedHookPage(arenaIdx, pageIdx, false, /*neverActivated=*/true);
            FormatErr(errBuf, errCap, "WriteAndSealIsolatedPage failed at 0x%llX",
                      static_cast<unsigned long long>(pageAddr));
            return false;
        }

        std::memset(origBytes_, 0, sizeof(origBytes_));
        std::memset(patchBytes_, 0x90, sizeof(patchBytes_));
        std::memcpy(origBytes_, curBytes, effectivePatchLen);

        patchBytes_[0] = 0xE9U;
        const auto rel32 = static_cast<std::int32_t>(
            static_cast<std::int64_t>(pageAddr + kRelayOffset) - static_cast<std::int64_t>(site + 5U));
        std::memcpy(patchBytes_ + 1U, &rel32, sizeof(rel32));

        shuttingDown_.store(false, std::memory_order_release);
        origTramp_.store(reinterpret_cast<void*>(trampAddr), std::memory_order_release);

        if (CompareAndPatchBytesAtomicLocked(site, origBytes_, patchBytes_, effectivePatchLen)) {
            site_          = site;
            slotAddr_      = pageAddr;
            arenaIdx_      = arenaIdx;
            slotIdx_       = pageIdx;
            chainedTarget_ = prevTarget;
            patchLen_      = effectivePatchLen;
            lastUninstallPinned_.store(false, std::memory_order_release);
            chained_.store(isChained, std::memory_order_release);
            installed_.store(true, std::memory_order_release);
            return true;
        }

        // Concurrent patcher raced us (e.g. cpuopt.dll at boot): re-read & retry cleanly!
        origTramp_.store(nullptr, std::memory_order_release);
        ::_mm_pause();
    }

    ReleaseIsolatedHookPage(arenaIdx, pageIdx, false, /*neverActivated=*/true);
    FormatErr(errBuf, errCap, "atomic CAS patch failed after %d retries at 0x%llX",
              kMaxCasRetries, static_cast<unsigned long long>(site));
    return false;
}

static void PinCurrentModuleForActiveStack() noexcept {
    HMODULE pinnedMod = nullptr;
    (void)::GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCSTR>(&PinCurrentModuleForActiveStack),
        &pinnedMod);
}

bool AtomicDetour::Uninstall(std::uint32_t maxDrainMs) noexcept {
    if (!installed_.load(std::memory_order_acquire)) {
        return true;
    }

    shuttingDown_.store(true, std::memory_order_release);

    bool unpatched = false;
    {
        std::lock_guard<std::mutex> codeLk(g_codePatchMx);
        // Cut off new callers immediately at the isolated relay BEFORE unpatching & draining.
        void* const tramp = origTramp_.load(std::memory_order_acquire);
        if (tramp && slotAddr_) {
            RedirectIsolatedPageRelayLocked(slotAddr_, reinterpret_cast<std::uintptr_t>(tramp));
        }
        unpatched = CompareAndPatchBytesAtomicLocked(site_, patchBytes_, origBytes_, patchLen_);
    }

    // Give any thread that already branched through the relay a moment to enter/exit ScopedCall.
    for (int spin = 0; spin < 64; ++spin) {
        ::_mm_pause();
    }
    if (inFlight_.load(std::memory_order_acquire) == 0U) {
        ::Sleep(1);
    }

    const std::uint32_t limitMs = (maxDrainMs == 0U) ? 1U : maxDrainMs;
    for (std::uint32_t elapsed = 0U;
         elapsed < limitMs && inFlight_.load(std::memory_order_acquire) > 0U;
         ++elapsed) {
        ::Sleep(1);
    }

    const bool drained = (inFlight_.load(std::memory_order_acquire) == 0U);
    if (unpatched && drained) {
        lastUninstallPinned_.store(false, std::memory_order_release);
        origTramp_.store(nullptr, std::memory_order_release);
        ReleaseIsolatedHookPage(arenaIdx_, slotIdx_, /*retainLeaked=*/false, /*neverActivated=*/false);
    } else {
        if (!drained) {
            // Pin module so FreeLibrary NEVER unmaps an active call stack on drain timeout.
            PinCurrentModuleForActiveStack();
            lastUninstallPinned_.store(true, std::memory_order_release);
        } else {
            lastUninstallPinned_.store(false, std::memory_order_release);
        }
        ReleaseIsolatedHookPage(arenaIdx_, slotIdx_, /*retainLeaked=*/true, /*neverActivated=*/false);
    }

    // Publish installed_=false BEFORE clearing site_/patchLen_ so lock-free readers never observe
    // zeroed metadata while installed_ is still true (P0-4).
    installed_.store(false, std::memory_order_release);
    chained_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> codeLk(g_codePatchMx);
        slotAddr_      = 0U;
        arenaIdx_      = 0xFFFFFFFFU;
        slotIdx_       = 0xFFFFFFFFU;
        site_          = 0U;
        chainedTarget_ = 0U;
        patchLen_      = 0U;
    }
    return unpatched && drained;
}

bool AtomicDetour::MatchesInstalledPatchAtSite() const noexcept {
    std::lock_guard<std::mutex> codeLk(g_codePatchMx);
    if (!installed_.load(std::memory_order_acquire) || !site_ || patchLen_ < 5U || patchLen_ > 15U) {
        return false;
    }
    std::uint8_t live[16]{};
    if (!TryReadBytesSEH(site_, live, patchLen_)) {
        return false;
    }
    return std::memcmp(live, patchBytes_, patchLen_) == 0;
}

bool AtomicDetour::ReadLiveSiteBytes(std::uint8_t outBytes[8], std::size_t& outLen) const noexcept {
    outLen = 0U;
    if (!outBytes) return false;
    std::memset(outBytes, 0, 8U);
    std::lock_guard<std::mutex> codeLk(g_codePatchMx);
    if (!installed_.load(std::memory_order_acquire) || !site_) return false;
    const std::size_t n = (patchLen_ >= 5U && patchLen_ <= 8U) ? patchLen_ : 8U;
    if (!TryReadBytesSEH(site_, outBytes, n)) return false;
    outLen = n;
    return true;
}

} // namespace tas
