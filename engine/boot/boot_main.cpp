#include "safe_probe.h"
#include "../include/mhw_tas_boot_api.h"
#include "boot_addresses.h"
#include "boot_hook.h"
#include "boot_quarantine.h"
#include "boot_segregation.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>

namespace tas_boot {
namespace {

std::uintptr_t             g_exeBase  = 0U;
std::uintptr_t             g_bootBase = 0U;
std::size_t                g_bootSize = 0x01000000ULL;
std::atomic<bool>          g_bootInitAttempted{ false };
std::atomic<bool>          g_bootHooked{ false };
std::atomic<bool>          g_tooLate{ false };
std::atomic<std::uint32_t> g_hooksInstalledMask{ 0U };
SRWLOCK                    g_errLock = SRWLOCK_INIT;
char                       g_initError[128]{};

BootDetour        g_hkGetStartupInfoW;

#ifdef BTDE_STATIC_BOOT
// BTD 独立版：boot 编进宿主 DLL。全部 boot 钩子装好后回调一次（还在游戏 CRT 初始化里，MtMain 之前），
// 宿主在这里装需要“从头开始”的钩子（渲染目标池放进隔离作用域）。
void (*g_postBootHook)(std::uintptr_t exeBase) noexcept = nullptr;
#endif
PVOID             g_startupVeh = nullptr;
std::atomic<bool> g_vehLogged{ false };

void SetInitError(const char* msg) noexcept {
    if (!msg) return;
    ::AcquireSRWLockExclusive(&g_errLock);
    std::size_t i = 0U;
    for (; i + 1U < sizeof(g_initError) && msg[i] != '\0'; ++i) {
        g_initError[i] = msg[i];
    }
    g_initError[i] = '\0';
    ::ReleaseSRWLockExclusive(&g_errLock);
}

bool ContainsInsensitive(const char* haystack, const char* needle) noexcept {
    if (!haystack || !needle || !*needle) return false;
    for (const char* p = haystack; *p; ++p) {
        const char* h = p;
        const char* n = needle;
        while (*h && *n) {
            char ch = (*h >= 'A' && *h <= 'Z') ? static_cast<char>(*h + 32) : *h;
            char cn = (*n >= 'A' && *n <= 'Z') ? static_cast<char>(*n + 32) : *n;
            if (ch != cn) break;
            ++h;
            ++n;
        }
        if (*n == '\0') return true;
    }
    return false;
}

const char* BaseNameOf(const char* path) noexcept {
    if (!path) return "?";
    const char* last = path;
    for (const char* p = path; *p; ++p) {
        if (*p == '\\' || *p == '/') last = p + 1;
    }
    return last;
}

void FormatAddrTag(std::uintptr_t addr, char out[96]) noexcept {
    if (g_exeBase && addr >= g_exeBase && addr < g_exeBase + 0x06000000ULL) {
        std::snprintf(out, 96U, "0x%016llX (exe+0x%08llX)",
                      static_cast<unsigned long long>(addr),
                      static_cast<unsigned long long>(addr - g_exeBase));
        return;
    }
    if (g_bootBase && addr >= g_bootBase && addr < g_bootBase + g_bootSize) {
        std::snprintf(out, 96U, "0x%016llX (boot+0x%06llX)",
                      static_cast<unsigned long long>(addr),
                      static_cast<unsigned long long>(addr - g_bootBase));
        return;
    }
    HMODULE hMod = nullptr;
    if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCSTR>(addr), &hMod) && hMod) {
        char modPath[260]{};
        if (::GetModuleFileNameA(hMod, modPath, sizeof(modPath)) > 0U) {
            const auto modBase = reinterpret_cast<std::uintptr_t>(hMod);
            std::snprintf(out, 96U, "0x%016llX (%s+0x%llX)",
                          static_cast<unsigned long long>(addr),
                          BaseNameOf(modPath),
                          static_cast<unsigned long long>(addr - modBase));
            return;
        }
    }
    std::snprintf(out, 96U, "0x%016llX", static_cast<unsigned long long>(addr));
}

std::size_t ReadStackSafeSEH(std::uintptr_t rsp, std::uint64_t outVals[12]) noexcept {
    std::size_t n = 0U;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const auto* sp = reinterpret_cast<const std::uint64_t*>(rsp);
        for (; n < 12U; ++n) {
            outVals[n] = sp[n];
        }
    })) {
    }
    LeaveBootSehProbe();
    return n;
}

LONG CALLBACK StartupCrashVeh(PEXCEPTION_POINTERS ep) noexcept {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Log only fatal hardware exceptions (ignore SetThreadName, C++ throw, CLR managed exceptions, etc.)
    if (code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_PRIV_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // Ignore benign first-chance AVs inside our own __try/__except SEH probes!
    if (code == EXCEPTION_ACCESS_VIOLATION && IsInBootSehProbe()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const auto rip = static_cast<std::uintptr_t>(ep->ContextRecord->Rip);

    // Ignore benign AMD driver internal AVs (`amdxx64.dll`)
    HMODULE hRipMod = nullptr;
    char ripModPath[260]{};
    if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCSTR>(rip), &hRipMod) && hRipMod) {
        if (::GetModuleFileNameA(hRipMod, ripModPath, sizeof(ripModPath)) > 0U &&
            ContainsInsensitive(ripModPath, "amdxx64")) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
    }

    if (g_vehLogged.exchange(true, std::memory_order_acq_rel)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const CONTEXT& c = *ep->ContextRecord;
    char ripTag[96]{};
    FormatAddrTag(rip, ripTag);

    const std::uint64_t faultType = (ep->ExceptionRecord->NumberParameters >= 1U)
        ? static_cast<std::uint64_t>(ep->ExceptionRecord->ExceptionInformation[0]) : 0ULL;
    const std::uint64_t faultAddr = (ep->ExceptionRecord->NumberParameters >= 2U)
        ? static_cast<std::uint64_t>(ep->ExceptionRecord->ExceptionInformation[1]) : 0ULL;

    MhwTasBootStatus st{};
    st.bootHooked = g_bootHooked.load(std::memory_order_acquire) ? 1U : 0U;
    FillSegregationStatusTryLock(st);
    FillQuarantineStatusTryLock(st);

    char logBuf[4096]{};
    int pos = std::snprintf(
        logBuf, sizeof(logBuf),
        "=== mhw_tas_boot.dll ONE-SHOT STARTUP VEH CRASH LOG ===\r\n"
        "PID=%lu TID=%lu Code=0x%08lX\r\n"
        "RIP=%s\r\n"
        "FaultType=%llu (0=R,1=W,8=X) FaultAddr=0x%016llX\r\n"
        "BootStatus: hooked=%u seg=%u isD3D12=%u slot21=0x%X(reg=%u) slot22=0x%X(reg=%u) "
        "akAllocs=%llu sideAllocs=%llu freeRedir=%llu\r\n"
        "ChunkStatus: chunkOvf=%u chunkCnt=%u/%u quarFreed=%u exclCnt=%u zombieCnt=%u capSer=%llu\r\n"
        "QuarantineStatus: armed=%u quarOvf=%u quarRel=%u quarAddRef=%u quarBirth=%u\r\n"
        "RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX\r\n"
        "RSI=0x%016llX RDI=0x%016llX RBP=0x%016llX RSP=0x%016llX\r\n"
        "R8 =0x%016llX R9 =0x%016llX R10=0x%016llX R11=0x%016llX\r\n"
        "R12=0x%016llX R13=0x%016llX R14=0x%016llX R15=0x%016llX\r\n"
        "Top Stack Qwords:\r\n",
        ::GetCurrentProcessId(), ::GetCurrentThreadId(), code,
        ripTag,
        static_cast<unsigned long long>(faultType),
        static_cast<unsigned long long>(faultAddr),
        static_cast<unsigned>(st.bootHooked), static_cast<unsigned>(st.segregationActive),
        static_cast<unsigned>(st.isD3D12),
        st.slot21Id, st.slot21RegId, st.slot22Id, st.slot22RegId,
        static_cast<unsigned long long>(st.akAllocsRedirected),
        static_cast<unsigned long long>(st.sideAllocsRedirected),
        static_cast<unsigned long long>(st.freeRedirects),
        static_cast<unsigned>(st.chunkTableOverflow),
        st.trackedChunkCount, st.trackedChunkCap,
        st.quarantinedFreedCount, st.excludedChunkCount, st.zombieChunkCount,
        static_cast<unsigned long long>(st.captureSerial),
        static_cast<unsigned>(st.rewindArmed),
        static_cast<unsigned>(st.quarantineOverflow),
        st.quarantinePending, st.addRefPending, st.birthPending,
        static_cast<unsigned long long>(c.Rax), static_cast<unsigned long long>(c.Rbx),
        static_cast<unsigned long long>(c.Rcx), static_cast<unsigned long long>(c.Rdx),
        static_cast<unsigned long long>(c.Rsi), static_cast<unsigned long long>(c.Rdi),
        static_cast<unsigned long long>(c.Rbp), static_cast<unsigned long long>(c.Rsp),
        static_cast<unsigned long long>(c.R8),  static_cast<unsigned long long>(c.R9),
        static_cast<unsigned long long>(c.R10), static_cast<unsigned long long>(c.R11),
        static_cast<unsigned long long>(c.R12), static_cast<unsigned long long>(c.R13),
        static_cast<unsigned long long>(c.R14), static_cast<unsigned long long>(c.R15));

    std::uint64_t stackVals[12]{};
    const std::size_t nStack = ReadStackSafeSEH(static_cast<std::uintptr_t>(c.Rsp), stackVals);
    for (std::size_t i = 0U; i < nStack && pos > 0 && static_cast<std::size_t>(pos) + 128U < sizeof(logBuf); ++i) {
        char stTag[96]{};
        FormatAddrTag(static_cast<std::uintptr_t>(stackVals[i]), stTag);
        pos += std::snprintf(logBuf + pos, sizeof(logBuf) - static_cast<std::size_t>(pos),
                             "  [RSP+0x%02X] %s\r\n", static_cast<unsigned>(i * 8U), stTag);
    }

    // Dump VM chunk & recent release history for faultAddr and key pointer registers
    const struct { const char* name; std::uintptr_t val; } probes[] = {
        { "Fault", static_cast<std::uintptr_t>(faultAddr) },
        { "RAX",   static_cast<std::uintptr_t>(c.Rax)     },
        { "RBX",   static_cast<std::uintptr_t>(c.Rbx)     },
        { "RBP",   static_cast<std::uintptr_t>(c.Rbp)     },
        { "R15",   static_cast<std::uintptr_t>(c.R15)     },
        { "RDI",   static_cast<std::uintptr_t>(c.Rdi)     },
        { "RCX",   static_cast<std::uintptr_t>(c.Rcx)     },
        { "RSI",   static_cast<std::uintptr_t>(c.Rsi)     }
    };
    if (pos > 0 && static_cast<std::size_t>(pos) + 64U < sizeof(logBuf)) {
        pos += std::snprintf(logBuf + pos, sizeof(logBuf) - static_cast<std::size_t>(pos),
                             "VM Diagnostics (curF=%u armed=%u):\r\n",
                             GetQuarantineFrame(), IsQuarantineArmed() ? 1U : 0U);
    }
    for (const auto& pr : probes) {
        if (pr.val < 0x10000ULL || pr.val > 0x00007FFFFFFFFFFFULL) continue;
        if (pos <= 0 || static_cast<std::size_t>(pos) + 256U >= sizeof(logBuf)) break;
        char vmLine[224]{};
        (void)FormatAddrVmDiag(pr.val, vmLine, sizeof(vmLine));
        pos += std::snprintf(logBuf + pos, sizeof(logBuf) - static_cast<std::size_t>(pos),
                             "  %-5s 0x%016llX: %s\r\n",
                             pr.name, static_cast<unsigned long long>(pr.val), vmLine);
    }

    // Write directly to C:\MHW\mhw_tas_boot_crash.log (fallback to <exeDir>\mhw_tas_boot_crash.log)
    HANDLE hFile = ::CreateFileA("C:\\MHW\\mhw_tas_boot_crash.log", GENERIC_WRITE, FILE_SHARE_READ,
                                 nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        char fallbackPath[300]{};
        const DWORD len = ::GetModuleFileNameA(nullptr, fallbackPath, 260U);
        if (len > 0U && len < 260U) {
            char* slash = nullptr;
            for (char* p = fallbackPath; *p; ++p) {
                if (*p == '\\' || *p == '/') slash = p;
            }
            if (slash) {
                std::memcpy(slash + 1, "mhw_tas_boot_crash.log", 23U);
                hFile = ::CreateFileA(fallbackPath, GENERIC_WRITE, FILE_SHARE_READ,
                                      nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        }
    }
    if (hFile != INVALID_HANDLE_VALUE && pos > 0) {
        DWORD written = 0U;
        ::WriteFile(hFile, logBuf, static_cast<DWORD>(pos), &written, nullptr);
        ::CloseHandle(hFile);
    }

    // Never call EmitBootDiag here: acquiring g_diagLock or invoking host callbacks inside a VEH
    // risks non-recursive SRWLOCK self-deadlock if the exception occurred while holding a lock.
    return EXCEPTION_CONTINUE_SEARCH;
}

void UnhookFallbackOnDetach() noexcept {
    if (g_hkGetStartupInfoW.IsInstalled()) {
        g_hkGetStartupInfoW.Uninstall();
    }
    if (g_startupVeh) {
        ::RemoveVectoredExceptionHandler(g_startupVeh);
        g_startupVeh = nullptr;
    }
}

bool IsExeUnpacked(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return false;
    const auto& sAlloc = addr::kBootHookSpecs[addr::kBhSetDefaultAppAllocator];
    const auto& sVm    = addr::kBootHookSpecs[addr::kBhMtVirtualAlloc];
    return VerifyPrologueSEH(exeBase + sAlloc.rva, sAlloc.prologue, 12U) &&
           VerifyPrologueSEH(exeBase + sVm.rva, sVm.prologue, sVm.patchLen);
}

bool IsAllocatorTableInitializedSEH(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return false;
    bool initialized = false;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const auto slot1 = *reinterpret_cast<const std::uintptr_t*>(
            exeBase + addr::kRvaAllocatorTable + sizeof(std::uintptr_t));
        initialized = (slot1 != 0U);
    })) {
        initialized = false;
    }
    LeaveBootSehProbe();
    return initialized;
}

void InstallAllBootHooks(std::uintptr_t exeBase) noexcept {
    if (g_bootInitAttempted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (IsAllocatorTableInitializedSEH(exeBase)) {
        g_tooLate.store(true, std::memory_order_release);
        SetInitError("kBootTooLate: sAllocatorTable[1] already initialized");
        return;
    }

    // Install lightweight one-shot startup VEH crash logger (first handler, always CONTINUE_SEARCH)
    if (!g_startupVeh) {
        g_startupVeh = ::AddVectoredExceptionHandler(1U, &StartupCrashVeh);
    }

    std::uintptr_t minSite = exeBase + addr::kBootHookSpecs[0].rva;
    std::uintptr_t maxSite = minSite;
    for (std::size_t i = 1U; i < addr::kBootHookCount; ++i) {
        const std::uintptr_t s = exeBase + addr::kBootHookSpecs[i].rva;
        if (s < minSite) minSite = s;
        if (s > maxSite) maxSite = s;
    }
    ReserveBootHookArena(minSite, maxSite);

    std::uint32_t mask = 0U;
    char err[128]{};

    if (!InstallSegregationHooks(exeBase, mask, err, sizeof(err))) {
        g_hooksInstalledMask.store(mask, std::memory_order_release);
        SetInitError(err[0] ? err : "InstallSegregationHooks failed");
        return;
    }

    if (!InstallQuarantineHooks(exeBase, mask, err, sizeof(err))) {
        g_hooksInstalledMask.store(mask, std::memory_order_release);
        SetInitError(err[0] ? err : "InstallQuarantineHooks failed");
        return;
    }

    g_hooksInstalledMask.store(mask, std::memory_order_release);
    g_bootHooked.store(true, std::memory_order_release);
#ifdef BTDE_STATIC_BOOT
    if (g_postBootHook) g_postBootHook(exeBase);
#endif
}

using GetStartupInfoWFn = void (WINAPI *)(LPSTARTUPINFOW lpStartupInfo);

void WINAPI Detour_GetStartupInfoW(LPSTARTUPINFOW lpStartupInfo) noexcept {
    const auto orig = g_hkGetStartupInfoW.Original<GetStartupInfoWFn>();
    if (orig) orig(lpStartupInfo);

    if (g_bootInitAttempted.load(std::memory_order_acquire)) return;

    const auto retAddr = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0))  /* BTD 移植：MSVC 的 _ReturnAddress */;
    const std::uintptr_t textLo = g_exeBase + addr::kRvaTextStart;
    const std::uintptr_t textHi = g_exeBase + addr::kRvaTextEnd;
    if (retAddr < textLo || retAddr >= textHi) return;

    if (!IsExeUnpacked(g_exeBase)) return;

    InstallAllBootHooks(g_exeBase);
    g_hkGetStartupInfoW.Uninstall();
}

void __fastcall Api_GetStatus(MhwTasBootStatus* outStatus) noexcept {
    if (!outStatus) return;
    std::memset(outStatus, 0, sizeof(MhwTasBootStatus));
    outStatus->structSize         = static_cast<std::uint32_t>(sizeof(MhwTasBootStatus));
    outStatus->bootHooked         = g_bootHooked.load(std::memory_order_acquire) ? 1U : 0U;
    outStatus->tooLate            = g_tooLate.load(std::memory_order_acquire) ? 1U : 0U;
    outStatus->hooksInstalledMask = g_hooksInstalledMask.load(std::memory_order_acquire);

    FillSegregationStatus(*outStatus);
    FillQuarantineStatus(*outStatus);

    ::AcquireSRWLockShared(&g_errLock);
    std::memcpy(outStatus->initError, g_initError, sizeof(outStatus->initError));
    outStatus->initError[sizeof(outStatus->initError) - 1U] = '\0';
    ::ReleaseSRWLockShared(&g_errLock);
}

bool __fastcall Api_SetRewindArmedChecked(bool armed, std::uint32_t curFrame) noexcept {
    if (!g_bootHooked.load(std::memory_order_acquire) || g_tooLate.load(std::memory_order_acquire)) {
        return false;
    }
    return Api_SetRewindArmed(armed, curFrame);
}

void __fastcall Api_SetDiagCallback(MhwTasBootDiagFn fn, void* ctx) noexcept {
    SetBootDiagCallback(fn, ctx);
}

bool __fastcall Api_IsInSehProbe() noexcept {
    return IsInBootSehProbe();
}

const MhwTasBootApi g_bootApi = {
    kMhwTasBootMagic,
    kMhwTasBootApiVersion,
    static_cast<std::uint32_t>(sizeof(MhwTasBootApi)),
    0U,
    &Api_GetStatus,
    &Api_EnterSideArena,
    &Api_LeaveSideArena,
    &Api_EnumWatchedRegions,
    &Api_PollDirtyPages,
    &Api_EnumExcludedRegions,
    &Api_SetRewindArmedChecked,
    &Api_OnFrameAdvance,
    &Api_RollbackToEpoch,
    &Api_EvictEpochsBefore,
    &Api_ClearAllEpochs,
    &Api_SetDiagCallback,
    &Api_BeginRestoreBarrier,
    &Api_EndRestoreBarrier,
    &Api_IsInSehProbe,
    &Api_CommitCaptureEpoch
};

void InitializeBootModule(HMODULE hSelf) noexcept {
    g_bootBase = reinterpret_cast<std::uintptr_t>(hSelf);
    if (hSelf) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hSelf);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
                reinterpret_cast<const std::uint8_t*>(hSelf) + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage > 0U) {
                g_bootSize = static_cast<std::size_t>(nt->OptionalHeader.SizeOfImage);
            }
        }
    }

    if (!InitSegregationTls()) {
        SetInitError("TlsAlloc failed in DllMain");
        return;
    }

    g_exeBase = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
    if (!g_exeBase) {
        SetInitError("GetModuleHandleW(nullptr) failed");
        return;
    }

    const bool unpacked = IsExeUnpacked(g_exeBase);
    if (unpacked) {
        if (IsAllocatorTableInitializedSEH(g_exeBase)) {
            g_bootInitAttempted.store(true, std::memory_order_release);
            g_tooLate.store(true, std::memory_order_release);
            SetInitError("kBootTooLate: loaded after setDefaultAppAllocator");
            return;
        }
        InstallAllBootHooks(g_exeBase);
        return;
    }

    HMODULE hK32 = ::GetModuleHandleW(L"kernel32.dll");
    if (!hK32) {
        SetInitError("GetModuleHandleW(kernel32.dll) failed");
        return;
    }
    const auto fnGetStartupInfoW = reinterpret_cast<std::uintptr_t>(::GetProcAddress(hK32, "GetStartupInfoW"));
    if (!fnGetStartupInfoW) {
        SetInitError("GetProcAddress(GetStartupInfoW) failed");
        return;
    }

    char err[128]{};
    if (!g_hkGetStartupInfoW.InstallDynamic(fnGetStartupInfoW, &Detour_GetStartupInfoW, err, sizeof(err))) {
        SetInitError(err[0] ? err : "failed to hook GetStartupInfoW fallback");
    }
}

} // namespace
} // namespace tas_boot

#ifdef BTDE_STATIC_BOOT
// BTD 独立版的入口（engine/driver/btd_engine.cpp 调）：宿主 DllMain 里调 Attach，进程退出前调 Detach。
namespace btde_boot {
void Attach(HMODULE hSelf, void (*postBootHook)(std::uintptr_t exeBase) noexcept) noexcept {
    tas_boot::g_postBootHook = postBootHook;
    tas_boot::InitializeBootModule(hSelf);
}
void Detach() noexcept {
    tas_boot::UnhookFallbackOnDetach();
}
const MhwTasBootApi* GetApi() noexcept {
    return &tas_boot::g_bootApi;
}
} // namespace btde_boot
#else
extern "C" __declspec(dllexport) const MhwTasBootApi* __fastcall MhwTasBoot_GetApi() noexcept {
    return &tas_boot::g_bootApi;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        ::DisableThreadLibraryCalls(hModule);
        tas_boot::InitializeBootModule(hModule);
    } else if (reason == DLL_PROCESS_DETACH && lpReserved == nullptr) {
        tas_boot::UnhookFallbackOnDetach();
    }
    return TRUE;
}
#endif
