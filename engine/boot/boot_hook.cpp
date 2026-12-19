#include "safe_probe.h"
#include "boot_hook.h"
#include "boot_segregation.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include <climits>
#include <cstring>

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

namespace tas_boot {
namespace {

constexpr std::size_t    kRelayOffset      = 0x00U;
constexpr std::size_t    kRelayTargetOff   = 0x08U;
constexpr std::size_t    kTrampolineOffset = 0x20U;
constexpr std::size_t    kHookPageSize     = 0x1000U;
constexpr std::size_t    kArenaReserveSize = 0x40000U; // 256KB = 64 isolated 4KB pages
constexpr std::uint32_t  kPagesPerArena    = static_cast<std::uint32_t>(kArenaReserveSize / kHookPageSize);
constexpr std::uint32_t  kMaxArenas        = 8U;
constexpr std::uintptr_t kMaxRel32Span     = 0x7FFD0000ULL;

struct BootArena {
    std::uintptr_t base     = 0U;
    std::uint64_t  usedMask = 0ULL;
};

SRWLOCK   g_patchLock = SRWLOCK_INIT;
SRWLOCK   g_arenaLock = SRWLOCK_INIT;
BootArena g_arenas[kMaxArenas]{};

void SetErr(char* buf, std::size_t cap, const char* msg) noexcept {
    if (!buf || cap == 0U || !msg) return;
    std::size_t i = 0U;
    for (; i + 1U < cap && msg[i] != '\0'; ++i) {
        buf[i] = msg[i];
    }
    buf[i] = '\0';
}

bool InRel32(std::uintptr_t from, std::uintptr_t to) noexcept {
    const std::int64_t diff = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from);
    return diff >= static_cast<std::int64_t>(INT32_MIN) &&
           diff <= static_cast<std::int64_t>(INT32_MAX);
}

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

std::uintptr_t ReserveArenaNear(std::uintptr_t reqMin,
                                std::uintptr_t reqMax,
                                std::uintptr_t anchor) noexcept {
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    const std::uintptr_t gran  = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000ULL;
    const std::uintptr_t rSize = (kArenaReserveSize >= gran) ? kArenaReserveSize : gran;
    const std::uintptr_t sysLo = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
    const std::uintptr_t sysHi = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);

    std::uintptr_t minAddr = reqMin;
    if (minAddr < gran)  minAddr = gran;
    if (minAddr < sysLo) minAddr = sysLo;
    std::uintptr_t maxAddr = (reqMax < sysHi) ? reqMax : sysHi;
    if (maxAddr <= minAddr + rSize) return 0U;
    if (anchor < minAddr) anchor = minAddr;
    if (anchor > maxAddr) anchor = maxAddr;

    // 1. Scan upward from anchor
    std::uintptr_t cur = anchor;
    for (int iter = 0; iter < 65536 && cur + rSize <= maxAddr; ++iter) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0U || mbi.RegionSize == 0U) {
            break;
        }
        const auto regBase = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        if (regBase > UINTPTR_MAX - mbi.RegionSize) break;
        const std::uintptr_t regEnd = regBase + mbi.RegionSize;

        if (mbi.State == MEM_FREE && mbi.RegionSize >= rSize) {
            const std::uintptr_t lo = (minAddr > regBase) ? minAddr : regBase;
            const std::uintptr_t hi = (maxAddr < regEnd) ? maxAddr : regEnd;
            if (hi >= lo + rSize) {
                std::uintptr_t cand = (lo + gran - 1ULL) & ~(gran - 1ULL);
                for (int tries = 0; tries < 64 && cand + rSize <= hi; ++tries) {
                    if (void* p = ::VirtualAlloc(reinterpret_cast<void*>(cand), rSize, MEM_RESERVE, PAGE_NOACCESS)) {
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

    // 2. Scan downward from anchor with AllocationBase leapfrogging
    cur = anchor;
    for (int iter = 0; iter < 65536 && cur > minAddr + rSize; ++iter) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cur - 1U), &mbi, sizeof(mbi)) == 0U) break;
        const auto regBase   = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const auto allocBase = reinterpret_cast<std::uintptr_t>(mbi.AllocationBase);

        if (mbi.State != MEM_FREE) {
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
            if (void* p = ::VirtualAlloc(reinterpret_cast<void*>(cand), rSize, MEM_RESERVE, PAGE_NOACCESS)) {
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

    return 0U;
}

std::uintptr_t AllocIsolatedHookPage(std::uintptr_t site) noexcept {
    ::AcquireSRWLockExclusive(&g_arenaLock);

    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        BootArena& ar = g_arenas[a];
        if (!ar.base || ar.usedMask == ~0ULL) continue;
        for (std::uint32_t p = 0U; p < kPagesPerArena; ++p) {
            const std::uint64_t bit = (1ULL << p);
            if ((ar.usedMask & bit) != 0ULL) continue;
            const std::uintptr_t pageAddr = ar.base + static_cast<std::uintptr_t>(p) * kHookPageSize;
            if (!InRel32(site + 5U, pageAddr + kRelayOffset)) continue;
            if (::VirtualAlloc(reinterpret_cast<void*>(pageAddr), kHookPageSize, MEM_COMMIT, PAGE_READWRITE)) {
                std::memset(reinterpret_cast<void*>(pageAddr), 0xCC, kHookPageSize);
                ar.usedMask |= bit;
                ::ReleaseSRWLockExclusive(&g_arenaLock);
                return pageAddr;
            }
        }
    }

    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        if (g_arenas[a].base) continue;
        const std::uintptr_t reqMin = (site > kMaxRel32Span) ? (site - kMaxRel32Span) : 0x10000ULL;
        const std::uintptr_t reqMax = (site <= UINTPTR_MAX - kMaxRel32Span) ? (site + kMaxRel32Span) : UINTPTR_MAX;
        const std::uintptr_t base   = ReserveArenaNear(reqMin, reqMax, site);
        if (base && InRel32(site + 5U, base + kRelayOffset)) {
            if (::VirtualAlloc(reinterpret_cast<void*>(base), kHookPageSize, MEM_COMMIT, PAGE_READWRITE)) {
                std::memset(reinterpret_cast<void*>(base), 0xCC, kHookPageSize);
                g_arenas[a].base     = base;
                g_arenas[a].usedMask = 1ULL;
                ::ReleaseSRWLockExclusive(&g_arenaLock);
                return base;
            }
        }
        if (base) ::VirtualFree(reinterpret_cast<void*>(base), 0U, MEM_RELEASE);
        break;
    }

    ::ReleaseSRWLockExclusive(&g_arenaLock);
    return 0U;
}

bool TryReadBytesSEH(std::uintptr_t addr, std::uint8_t* dst, std::size_t len) noexcept {
    if (!addr || !dst || len == 0U) return false;
    EnterBootSehProbe();
    const bool ok = probe::Copy(dst, reinterpret_cast<const void*>(addr), len);
    LeaveBootSehProbe();
    return ok;
}

bool CompareAndPatch8SEH(std::uintptr_t      site,
                         std::size_t         siteOff8,
                         const std::uint8_t* expected,
                         const std::uint8_t* desired,
                         std::size_t         len) noexcept {
    bool result = false;
    EnterBootSehProbe();
    probe::Try([&]() {
        auto* qwordPtr = reinterpret_cast<volatile LONG64*>(site & ~7ULL);
        LONG64 cur = *qwordPtr;
        for (;;) {
            std::uint8_t buf[8];
            std::memcpy(buf, &cur, 8U);
            if (std::memcmp(buf + siteOff8, expected, len) != 0) return;
            std::memcpy(buf + siteOff8, desired, len);
            LONG64 next = 0;
            std::memcpy(&next, buf, 8U);
            const LONG64 prev = _InterlockedCompareExchange64(qwordPtr, next, cur);
            if (prev == cur) { result = true; return; }
            cur = prev;
        }
    });
    LeaveBootSehProbe();
    return result;
}

bool CompareAndPatch16SEH(std::uintptr_t      site,
                          std::size_t         siteOff16,
                          const std::uint8_t* expected,
                          const std::uint8_t* desired,
                          std::size_t         len) noexcept {
    bool result = false;
    EnterBootSehProbe();
    probe::Try([&]() {
        auto* dqPtr = reinterpret_cast<volatile LONG64*>(site & ~15ULL);
        LONG64 cur[2];
        cur[0] = dqPtr[0];
        cur[1] = dqPtr[1];
        for (;;) {
            std::uint8_t buf[16];
            std::memcpy(buf, cur, 16U);
            if (std::memcmp(buf + siteOff16, expected, len) != 0) return;
            std::memcpy(buf + siteOff16, desired, len);
            LONG64 next[2];
            std::memcpy(next, buf, 16U);
            if (_InterlockedCompareExchange128(dqPtr, next[1], next[0], cur) != 0) { result = true; return; }
        }
    });
    LeaveBootSehProbe();
    return result;
}

bool CompareAndPatchAtomic(std::uintptr_t      site,
                           const std::uint8_t* expected,
                           const std::uint8_t* desired,
                           std::size_t         len) noexcept {
    if (!site || !expected || !desired || len < 5U || len > 15U) return false;
    const std::uintptr_t siteOff8  = site & 7ULL;
    const std::uintptr_t siteOff16 = site & 15ULL;
    if (siteOff16 + len > 16U) return false;

    const std::uintptr_t protBase = (siteOff8 + len <= 8U) ? (site & ~7ULL) : (site & ~15ULL);
    const std::size_t    protLen  = (siteOff8 + len <= 8U) ? 8U : 16U;

    DWORD oldProt = 0;
    if (!::VirtualProtect(reinterpret_cast<void*>(protBase), protLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    const bool ok = (siteOff8 + len <= 8U)
        ? CompareAndPatch8SEH(site, siteOff8, expected, desired, len)
        : CompareAndPatch16SEH(site, siteOff16, expected, desired, len);
    DWORD tmpProt = 0;
    ::VirtualProtect(reinterpret_cast<void*>(protBase), protLen, oldProt, &tmpProt);
    if (ok) {
        ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<void*>(site), len);
    }
    return ok;
}

bool WriteRelayTargetSEH(std::uintptr_t pageAddr, std::uintptr_t target) noexcept {
    EnterBootSehProbe();
    const bool ok = probe::Try([&]() {
        auto* slot = reinterpret_cast<volatile LONG64*>(pageAddr + kRelayTargetOff);
        _InterlockedExchange64(slot, static_cast<LONG64>(target));
    });
    LeaveBootSehProbe();
    return ok;
}

// ---- Compact x64 instruction length & relocation decoder ----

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
    std::size_t  length   = 0U;
    std::size_t  dispOff  = 0U;
    std::uint8_t relKind  = 0U; // 0=none, 1=ModRM RIP disp32, 2=E8/E9 rel32, 3=0F 8x rel32, 4=EB rel8, 5=7x rel8
    std::uint8_t branchOp = 0U;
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
    if (has67) return false;

    bool hasDisp32 = false;
    bool hasDisp8  = false;
    if (rm == 4U) {
        if (pos >= maxLen) return false;
        const std::uint8_t sib = code[pos++];
        if (mod == 0U && (sib & 7U) == 5U) hasDisp32 = true;
    } else if (mod == 0U && rm == 5U) {
        outIsRipRel = true;
        outDispOff  = pos;
        hasDisp32   = true;
    }

    if (mod == 1U) hasDisp8  = true;
    else if (mod == 2U) hasDisp32 = true;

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
            ++pos;
            hasModRm = true;
        } else if (op2 == 0x3AU) {
            if (pos >= maxLen) return false;
            ++pos;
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
        return false;
    } else {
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
            case 0xF6: case 0xF7:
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
            out.relKind = 1U;
            out.dispOff = dispOff;
        }
    }

    if (pos + immBytes > maxLen) return false;
    pos += immBytes;
    out.length = pos;
    return true;
}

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
            if (target >= srcAddr && target < srcAddr + srcLen) return 0U;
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

} // namespace

bool VerifyPrologueSEH(std::uintptr_t site, const std::uint8_t* expected, std::size_t len) noexcept {
    if (!site || !expected || len == 0U || len > 16U) return false;
    std::uint8_t live[16]{};
    if (!TryReadBytesSEH(site, live, len)) return false;
    return std::memcmp(live, expected, len) == 0;
}

bool ReserveBootHookArena(std::uintptr_t minSite, std::uintptr_t maxSite) noexcept {
    if (!minSite || maxSite < minSite) return false;
    const std::uintptr_t reqMin = (maxSite > kMaxRel32Span) ? (maxSite - kMaxRel32Span) : 0x10000ULL;
    const std::uintptr_t reqMax = (minSite <= UINTPTR_MAX - kMaxRel32Span) ? (minSite + kMaxRel32Span) : UINTPTR_MAX;
    if (reqMax <= reqMin + kArenaReserveSize) return false;

    ::AcquireSRWLockExclusive(&g_arenaLock);
    for (std::uint32_t a = 0U; a < kMaxArenas; ++a) {
        if (g_arenas[a].base) {
            if (InRel32(minSite + 5U, g_arenas[a].base + kArenaReserveSize - kHookPageSize) &&
                InRel32(maxSite + 5U, g_arenas[a].base)) {
                ::ReleaseSRWLockExclusive(&g_arenaLock);
                return true;
            }
            continue;
        }
        const std::uintptr_t anchor = minSite + ((maxSite - minSite) / 2U);
        const std::uintptr_t base   = ReserveArenaNear(reqMin, reqMax, anchor);
        if (base) {
            g_arenas[a].base     = base;
            g_arenas[a].usedMask = 0ULL;
            ::ReleaseSRWLockExclusive(&g_arenaLock);
            return true;
        }
        break;
    }
    ::ReleaseSRWLockExclusive(&g_arenaLock);
    return false;
}

bool BootDetour::Install(std::uintptr_t      site,
                         const std::uint8_t* expectedPrologue,
                         std::size_t         patchLen,
                         AnyFn               detourFn,
                         char*               errBuf,
                         std::size_t         errCap) noexcept {
    if (installed_.load(std::memory_order_acquire)) return true;
    if (!site || !detourFn || patchLen < 5U || patchLen > 15U) {
        SetErr(errBuf, errCap, "invalid hook args");
        return false;
    }

    ::AcquireSRWLockExclusive(&g_patchLock);

    std::uint8_t liveBytes[16]{};
    if (!TryReadBytesSEH(site, liveBytes, patchLen)) {
        ::ReleaseSRWLockExclusive(&g_patchLock);
        SetErr(errBuf, errCap, "unreadable hook site");
        return false;
    }
    if (expectedPrologue && std::memcmp(liveBytes, expectedPrologue, patchLen) != 0) {
        ::ReleaseSRWLockExclusive(&g_patchLock);
        SetErr(errBuf, errCap, "prologue mismatch");
        return false;
    }

    const std::uintptr_t pageAddr = AllocIsolatedHookPage(site);
    if (!pageAddr) {
        ::ReleaseSRWLockExclusive(&g_patchLock);
        SetErr(errBuf, errCap, "failed to alloc near hook page");
        return false;
    }

    std::uint8_t codeBuf[256];
    std::memset(codeBuf, 0xCC, sizeof(codeBuf));
    EmitAlignedAbsJmp16(codeBuf + kRelayOffset, reinterpret_cast<std::uintptr_t>(detourFn.p));

    const std::uintptr_t trampAddr = pageAddr + kTrampolineOffset;
    const std::size_t relocLen = RelocatePrologueX64(
        site, liveBytes, patchLen, trampAddr, codeBuf + kTrampolineOffset, sizeof(codeBuf) - kTrampolineOffset - 16U);
    if (relocLen == 0U) {
        ::ReleaseSRWLockExclusive(&g_patchLock);
        SetErr(errBuf, errCap, "prologue relocation failed");
        return false;
    }
    EmitAbsJmp14(codeBuf + kTrampolineOffset + relocLen, site + patchLen);

    std::memcpy(reinterpret_cast<void*>(pageAddr), codeBuf, sizeof(codeBuf));
    DWORD oldProt = 0;
    if (!::VirtualProtect(reinterpret_cast<void*>(pageAddr), kHookPageSize, PAGE_EXECUTE_READ, &oldProt)) {
        ::ReleaseSRWLockExclusive(&g_patchLock);
        SetErr(errBuf, errCap, "VirtualProtect RX failed");
        return false;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<void*>(pageAddr), kHookPageSize);

    std::uint8_t patch[16]{};
    const auto rel32 = static_cast<std::int32_t>(
        static_cast<std::int64_t>(pageAddr + kRelayOffset) - static_cast<std::int64_t>(site + 5U));
    patch[0] = 0xE9U;
    std::memcpy(patch + 1U, &rel32, sizeof(rel32));
    for (std::size_t i = 5U; i < patchLen; ++i) patch[i] = 0x90U;

    // Publish trampoline pointer BEFORE patching live code so concurrent callers immediately see it.
    site_     = site;
    pageAddr_ = pageAddr;
    patchLen_ = patchLen;
    std::memcpy(origBytes_, liveBytes, patchLen);
    std::memcpy(patchBytes_, patch, patchLen);
    origTramp_.store(reinterpret_cast<void*>(trampAddr), std::memory_order_release);

    if (!CompareAndPatchAtomic(site, liveBytes, patch, patchLen)) {
        origTramp_.store(nullptr, std::memory_order_release);
        ::ReleaseSRWLockExclusive(&g_patchLock);
        SetErr(errBuf, errCap, "atomic code patch failed");
        return false;
    }

    installed_.store(true, std::memory_order_release);
    ::ReleaseSRWLockExclusive(&g_patchLock);
    return true;
}

bool BootDetour::InstallDynamic(std::uintptr_t site,
                                AnyFn          detourFn,
                                char*          errBuf,
                                std::size_t    errCap) noexcept {
    if (!site || !detourFn) return false;
    std::uint8_t buf[16]{};
    if (!TryReadBytesSEH(site, buf, sizeof(buf))) {
        SetErr(errBuf, errCap, "unreadable dynamic hook site");
        return false;
    }
    std::size_t total = 0U;
    while (total < 5U) {
        DecodedInsn insn{};
        if (!DecodeOneX64(buf + total, sizeof(buf) - total, insn) || insn.length == 0U) {
            SetErr(errBuf, errCap, "dynamic decode failed");
            return false;
        }
        total += insn.length;
        if (total > 15U || ((site & 15ULL) + total > 16U)) {
            SetErr(errBuf, errCap, "dynamic patch crosses 16B boundary");
            return false;
        }
    }
    return Install(site, buf, total, detourFn, errBuf, errCap);
}

bool BootDetour::Uninstall() noexcept {
    if (!installed_.load(std::memory_order_acquire)) return true;
    ::AcquireSRWLockExclusive(&g_patchLock);
    if (!installed_.load(std::memory_order_acquire)) {
        ::ReleaseSRWLockExclusive(&g_patchLock);
        return true;
    }

    const bool unpatched = CompareAndPatchAtomic(site_, patchBytes_, origBytes_, patchLen_);
    // Always redirect relay to origTramp_ so any caller already in the relay lands cleanly on original code.
    if (pageAddr_ && origTramp_.load(std::memory_order_acquire)) {
        DWORD oldProt = 0;
        if (::VirtualProtect(reinterpret_cast<void*>(pageAddr_), 64U, PAGE_EXECUTE_READWRITE, &oldProt)) {
            WriteRelayTargetSEH(pageAddr_, reinterpret_cast<std::uintptr_t>(origTramp_.load(std::memory_order_relaxed)));
            DWORD tmpProt = 0;
            ::VirtualProtect(reinterpret_cast<void*>(pageAddr_), 64U, oldProt, &tmpProt);
            ::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<void*>(pageAddr_), 64U);
        }
    }
    installed_.store(false, std::memory_order_release);
    ::ReleaseSRWLockExclusive(&g_patchLock);
    return unpatched;
}

} // namespace tas_boot
