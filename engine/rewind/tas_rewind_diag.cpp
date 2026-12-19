#include "safe_probe.h"
#include "tas_rewind_diag.h"
#include "state_runtime/mhw_state_memory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace tas {
namespace {

constexpr std::uint32_t kRvaTextStart     = 0x00001000U;
constexpr std::uint32_t kRvaTextEnd       = 0x02E13000U;
constexpr std::uint32_t kRvaRdataStart    = 0x02E13000U;
constexpr std::uint32_t kRvaRdataEnd      = 0x03E77F8EU;
constexpr std::uint32_t kRvaOpDeleteSized = 0x0023D430U;
constexpr std::uint16_t kChunkMagic       = 0xCEEDU;

inline bool IsValidUserPtr(std::uintptr_t p) noexcept {
    return p >= 0x100000ULL && p <= 0x00007FFFFFFF0000ULL && (p & 0x7ULL) == 0ULL;
}

thread_local bool t_inVehHandler = false;

bool TryReadU64SEH(std::uintptr_t addr, std::uint64_t& out) noexcept {
    out = 0ULL;
    if (!IsValidUserPtr(addr)) return false;
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile std::uint64_t*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

bool TryReadU32SEH(std::uintptr_t addr, std::uint32_t& out) noexcept {
    out = 0U;
    if (!IsValidUserPtr(addr & ~7ULL)) return false;
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile std::uint32_t*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

bool TryReadU16SEH(std::uintptr_t addr, std::uint16_t& out) noexcept {
    out = 0U;
    if (!IsValidUserPtr(addr & ~7ULL)) return false;
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile std::uint16_t*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

bool IsReadableRegionSEH(std::uintptr_t base, std::size_t bytes) noexcept {
    if (!IsValidUserPtr(base) || bytes == 0U || bytes > (256ULL * 1024ULL * 1024ULL)) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<LPCVOID>(base), &mbi, sizeof(mbi)) == 0U || mbi.RegionSize == 0U) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFFU;
    if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0U) return false;
    return true;
}

void MakeDirRecursiveA(const char* dir) noexcept {
    if (!dir || dir[0] == '\0') return;
    char tmp[320]{};
    std::snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char* p = tmp; *p; ++p) {
        if (*p == '/') *p = '\\';
    }
    for (char* p = tmp + 1; *p; ++p) {
        if (*p == '\\') {
            if (p > tmp && p[-1] == ':') continue;
            *p = '\0';
            ::CreateDirectoryA(tmp, nullptr);
            *p = '\\';
        }
    }
    ::CreateDirectoryA(tmp, nullptr);
}

void FormatNowTimestamp(char outTs[32], char outFileStamp[24]) noexcept {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    if (outTs) {
        std::snprintf(outTs, 32U, "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                      static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                      static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                      static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
                      static_cast<unsigned>(st.wMilliseconds));
    }
    if (outFileStamp) {
        std::snprintf(outFileStamp, 24U, "%04u%02u%02u_%02u%02u%02u",
                      static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                      static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                      static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));
    }
}

struct StackBufWriter {
    char*       buf;
    std::size_t cap;
    std::size_t pos = 0U;

    void Printf(const char* fmt, ...) noexcept {
        if (!buf || pos + 1U >= cap) return;
        va_list ap;
        va_start(ap, fmt);
        const int n = std::vsnprintf(buf + pos, cap - pos, fmt, ap);
        va_end(ap);
        if (n > 0) {
            const std::size_t un = static_cast<std::size_t>(n);
            pos = (pos + un < cap) ? (pos + un) : (cap - 1U);
        }
    }
};

// Locate enclosing sub-block inside a 0xCEED MtScalableAllocator chunk (bounded O(B) walk on hit only)
bool InspectChunkSubBlockSEH(std::uintptr_t chunkBase,
                             std::size_t    chunkBytes,
                             std::uintptr_t queryAddr,
                             std::uintptr_t exeBase,
                             std::uintptr_t& outBlkBase,
                             std::uint32_t&  outBlkSize,
                             std::uint8_t&   outUsedBit,
                             std::uint32_t&  outVftRva) noexcept {
    outBlkBase = chunkBase;
    outBlkSize = static_cast<std::uint32_t>(chunkBytes);
    outUsedBit = 1U;
    outVftRva  = 0U;

    std::uint16_t magic = 0U;
    if (!TryReadU16SEH(chunkBase, magic) || magic != kChunkMagic) {
        return false;
    }

    // Sub-blocks begin at chunkBase + 0x40; each block header is 0x40 B with
    // size field at +0x28: bit 0 = used (1 = allocated, 0 = free), (val >> 1) << 4 = total block size.
    std::uintptr_t cur = chunkBase + 0x40U;
    const std::uintptr_t end = chunkBase + chunkBytes;
    for (std::uint32_t step = 0U; step < 65536U && cur + 0x40U <= end; ++step) {
        std::uint32_t szField = 0U;
        if (!TryReadU32SEH(cur + 0x28U, szField)) break;
        const std::size_t blkSz = static_cast<std::size_t>((szField >> 1U) << 4U);
        if (blkSz < 0x40U || cur + blkSz > end) break;
        if (queryAddr >= cur && queryAddr < cur + blkSz) {
            outBlkBase = cur;
            outBlkSize = static_cast<std::uint32_t>(blkSz);
            outUsedBit = static_cast<std::uint8_t>(szField & 1U);
            if (cur + 0x48U <= end && exeBase != 0U) {
                std::uint64_t maybeVft = 0ULL;
                if (TryReadU64SEH(cur + 0x40U, maybeVft)) {
                    const std::uintptr_t rStart = exeBase + kRvaRdataStart;
                    const std::uintptr_t rEnd   = exeBase + kRvaRdataEnd;
                    if (maybeVft >= rStart && maybeVft < rEnd) {
                        outVftRva = static_cast<std::uint32_t>(maybeVft - exeBase);
                    }
                }
            }
            return true;
        }
        cur += blkSz;
    }
    return false;
}

} // namespace

TasRewindDiag* TasRewindDiag::s_activeInstance_ = nullptr;

void TasRewindDiag::EnterLocalSehProbe() noexcept {
    mhw_state::EnterLocalSehProbe();
}

void TasRewindDiag::LeaveLocalSehProbe() noexcept {
    mhw_state::LeaveLocalSehProbe();
}

bool TasRewindDiag::IsInLocalSehProbe() noexcept {
    return mhw_state::IsInLocalSehProbe();
}

void TasRewindDiag::Init(std::uintptr_t exeBase, std::uintptr_t exeEnd, const char* tasDir) noexcept {
    Shutdown();
    exeBase_ = exeBase;
    exeEnd_  = exeEnd;
    if (tasDir && tasDir[0] != '\0') {
        std::snprintf(logsDir_, sizeof(logsDir_), "%s\\logs", tasDir);
        for (char* p = logsDir_; *p; ++p) {
            if (*p == '/') *p = '\\';
        }
        MakeDirRecursiveA(logsDir_);
    } else {
        logsDir_[0] = '\0';
    }

    failCount_.store(0U, std::memory_order_release);
    vehArmed_.store(false, std::memory_order_release);
    vehRemainingFrames_.store(0U, std::memory_order_release);
    vehCrashCount_.store(0U, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(diagMx_);
        lastFailLog_[0] = '\0';
        eventWritePos_  = 0U;
        eventCount_     = 0U;
    }

    s_activeInstance_ = this;
    vehHandle_ = ::AddVectoredExceptionHandler(
        1U, reinterpret_cast<PVECTORED_EXCEPTION_HANDLER>(&TasRewindDiag::VehHandler));
}

void TasRewindDiag::Shutdown() noexcept {
    vehArmed_.store(false, std::memory_order_release);
    vehRemainingFrames_.store(0U, std::memory_order_release);
    if (vehHandle_) {
        ::RemoveVectoredExceptionHandler(vehHandle_);
        vehHandle_ = nullptr;
    }
    if (s_activeInstance_ == this) {
        s_activeInstance_ = nullptr;
    }
}

void TasRewindDiag::RecordEvent(std::uint32_t frame, const char* fmt, ...) noexcept {
    if (!fmt) return;
    char msg[96]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    std::lock_guard<std::mutex> lk(diagMx_);
    auto& e  = eventRing_[eventWritePos_ % kMaxEventRing];
    e.tickMs = ::GetTickCount64();
    e.frame  = frame;
    std::snprintf(e.text, sizeof(e.text), "%s", msg);
    ++eventWritePos_;
    if (eventCount_ < kMaxEventRing) ++eventCount_;
}

std::vector<RewindEventEntry> TasRewindDiag::CopyRecentEvents() const {
    std::vector<RewindEventEntry> out;
    std::lock_guard<std::mutex> lk(diagMx_);
    out.reserve(eventCount_);
    const std::uint32_t start = (eventWritePos_ >= eventCount_) ? (eventWritePos_ - eventCount_) : 0U;
    for (std::uint32_t i = 0U; i < eventCount_; ++i) {
        out.push_back(eventRing_[(start + i) % kMaxEventRing]);
    }
    return out;
}

void TasRewindDiag::BeginRestoreVehWindow(std::uint32_t fromFrame,
                                          std::uint32_t toFrame,
                                          std::uint32_t keyframeFrame,
                                          std::uint32_t mainTid,
                                          const char*   tapeName,
                                          std::uint32_t questId) noexcept {
    // Disarm FIRST before updating non-atomic metadata (`vehTapeName_`, etc.)
    // so a concurrent VehHandler never observes torn window metadata.
    vehArmed_.store(false, std::memory_order_release);
    vehFromFrame_.store(fromFrame, std::memory_order_relaxed);
    vehToFrame_.store(toFrame, std::memory_order_relaxed);
    vehKeyframeFrame_.store(keyframeFrame, std::memory_order_relaxed);
    vehMainTid_.store(mainTid, std::memory_order_relaxed);
    vehQuestId_.store(questId, std::memory_order_relaxed);
    if (tapeName) {
        std::snprintf(vehTapeName_, sizeof(vehTapeName_), "%s", tapeName);
    } else {
        vehTapeName_[0] = '\0';
    }
    vehCrashCount_.store(0U, std::memory_order_release);
    vehRemainingFrames_.store(kPostRestoreVehFrames, std::memory_order_release);
    vehArmed_.store(true, std::memory_order_release);
}

void TasRewindDiag::TickPostRestoreVehWindow() noexcept {
    if (!vehArmed_.load(std::memory_order_acquire)) return;
    std::uint32_t rem = vehRemainingFrames_.load(std::memory_order_acquire);
    if (rem <= 1U) {
        vehRemainingFrames_.store(0U, std::memory_order_release);
        vehArmed_.store(false, std::memory_order_release);
    } else {
        vehRemainingFrames_.store(rem - 1U, std::memory_order_release);
    }
}

void TasRewindDiag::DisarmVehWindow() noexcept {
    vehArmed_.store(false, std::memory_order_release);
    vehRemainingFrames_.store(0U, std::memory_order_release);
}

void TasRewindDiag::CopyLastFailLog(char outBuf[64]) const noexcept {
    if (!outBuf) return;
    std::lock_guard<std::mutex> lk(diagMx_);
    std::snprintf(outBuf, 64U, "%s", lastFailLog_);
}

long __stdcall TasRewindDiag::VehHandler(void* exceptionPointers) {
    // BTD 移植：probe::Try 里的访问违例由 safe_probe 的处理器接住，不算崩溃
    if (t_inVehHandler || mhw_state::IsInLocalSehProbe() || probe::Active()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    auto* self = s_activeInstance_;
    if (!self || !exceptionPointers || !self->vehArmed_.load(std::memory_order_acquire)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    auto* ep = static_cast<EXCEPTION_POINTERS*>(exceptionPointers);
    if (!ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // Ignore benign first-chance AVs caught inside `mhw_tas_boot.dll` __try/__except SEH probes
    // (e.g. `CollectAsyncMaterialChildrenSEH` probing a synchronously freed `nDraw::Material`).
    const auto bootProbe = self->bootSehProbeFn_.load(std::memory_order_acquire);
    if (bootProbe != nullptr && bootProbe()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    struct ScopedVehReentryGuard {
        ScopedVehReentryGuard() noexcept { t_inVehHandler = true; }
        ~ScopedVehReentryGuard() noexcept { t_inVehHandler = false; }
    } reentryGuard;

    const auto* er  = ep->ExceptionRecord;
    const auto* ctx = ep->ContextRecord;
    const std::uintptr_t rip  = static_cast<std::uintptr_t>(ctx->Rip);
    const std::uintptr_t base = self->exeBase_;
    const std::uintptr_t end  = self->exeEnd_;
    const bool inExe = (base != 0U && rip >= base && rip < end);

    char modName[260]{};
    std::uintptr_t modBase = 0U;
    if (!inExe) {
        HMODULE hMod = nullptr;
        if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCSTR>(rip), &hMod) != FALSE && hMod) {
            modBase = reinterpret_cast<std::uintptr_t>(hMod);
            (void)::GetModuleFileNameA(hMod, modName, static_cast<DWORD>(sizeof(modName)));
            // Ignore routine AMD DX11 driver SEH guard-page reads
            for (const char* p = modName; *p; ++p) {
                if ((p[0] == 'a' || p[0] == 'A') && (p[1] == 'm' || p[1] == 'M') &&
                    (p[2] == 'd' || p[2] == 'D') && (p[3] == 'x' || p[3] == 'X') &&
                    (p[4] == 'x' || p[4] == 'X')) {
                    return EXCEPTION_CONTINUE_SEARCH;
                }
            }
        }
    }

    if (self->vehCrashCount_.fetch_add(1U, std::memory_order_acq_rel) >= 3U) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // Zero-heap-alloc direct failure log emit on crash path!
    char tsBuf[32]{};
    char fileStamp[24]{};
    FormatNowTimestamp(tsBuf, fileStamp);
    char baseName[64]{};
    std::snprintf(baseName, sizeof(baseName), "rewind_failure_%s.log", fileStamp);

    const std::uint64_t ripRva = inExe ? (rip - base) : (modBase ? (rip - modBase) : 0ULL);
    const std::uint64_t rwFlag = (er->NumberParameters >= 1U) ? er->ExceptionInformation[0] : 99ULL;
    const std::uint64_t faultA = (er->NumberParameters >= 2U) ? er->ExceptionInformation[1] : 0ULL;
    const DWORD tid = ::GetCurrentThreadId();

    char buf[4096]{};
    StackBufWriter w{ buf, sizeof(buf), 0U };
    w.Printf("[META]\r\n");
    w.Printf("timestamp = %s\r\n", tsBuf);
    w.Printf("reason = VEH_ACCESS_VIOLATION_DURING_OR_AFTER_REWIND\r\n");
    w.Printf("tape = %s\r\n", self->vehTapeName_[0] ? self->vehTapeName_ : "<none>");
    w.Printf("quest_id = %u\r\n", self->vehQuestId_.load(std::memory_order_relaxed));
    w.Printf("from_frame = %u\r\n", self->vehFromFrame_.load(std::memory_order_relaxed));
    w.Printf("to_frame = %u\r\n", self->vehToFrame_.load(std::memory_order_relaxed));
    w.Printf("keyframe_frame = %u\r\n", self->vehKeyframeFrame_.load(std::memory_order_relaxed));
    w.Printf("\r\n[VEH_CRASH]\r\n");
    w.Printf("exception = 0x%08lX (%s)\r\n",
             static_cast<unsigned long>(er->ExceptionCode),
             (rwFlag == 0ULL) ? "READ" : ((rwFlag == 1ULL) ? "WRITE" : "EXEC"));
    w.Printf("fault_addr = 0x%016llX\r\n", static_cast<unsigned long long>(faultA));
    w.Printf("rip = 0x%016llX (+0x%08llX %s)\r\n",
             static_cast<unsigned long long>(rip),
             static_cast<unsigned long long>(ripRva),
             inExe ? "EXE" : (modName[0] ? modName : "EXT"));
    w.Printf("tid = %lu (main=%u, remFrames=%u)\r\n",
             static_cast<unsigned long>(tid),
             self->vehMainTid_.load(std::memory_order_relaxed),
             self->vehRemainingFrames_.load(std::memory_order_relaxed));
    w.Printf("regs_lo = RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX RSI=0x%llX RDI=0x%llX RBP=0x%llX RSP=0x%llX\r\n",
             static_cast<unsigned long long>(ctx->Rax), static_cast<unsigned long long>(ctx->Rbx),
             static_cast<unsigned long long>(ctx->Rcx), static_cast<unsigned long long>(ctx->Rdx),
             static_cast<unsigned long long>(ctx->Rsi), static_cast<unsigned long long>(ctx->Rdi),
             static_cast<unsigned long long>(ctx->Rbp), static_cast<unsigned long long>(ctx->Rsp));
    w.Printf("regs_hi = R8=0x%llX R9=0x%llX R10=0x%llX R11=0x%llX R12=0x%llX R13=0x%llX R14=0x%llX R15=0x%llX\r\n",
             static_cast<unsigned long long>(ctx->R8),  static_cast<unsigned long long>(ctx->R9),
             static_cast<unsigned long long>(ctx->R10), static_cast<unsigned long long>(ctx->R11),
             static_cast<unsigned long long>(ctx->R12), static_cast<unsigned long long>(ctx->R13),
             static_cast<unsigned long long>(ctx->R14), static_cast<unsigned long long>(ctx->R15));
    w.Printf("stack_rvas =");
    const auto* tib = reinterpret_cast<const NT_TIB*>(::NtCurrentTeb());
    const std::uintptr_t stackTop = tib ? reinterpret_cast<std::uintptr_t>(tib->StackBase) : 0U;
    const std::uintptr_t stackLim = tib ? reinterpret_cast<std::uintptr_t>(tib->StackLimit) : 0U;
    const std::uintptr_t rsp = static_cast<std::uintptr_t>(ctx->Rsp);
    int found = 0;
    if (stackTop > rsp && rsp >= stackLim) {
        for (int i = 0; i < 256 && found < 12; ++i) {
            const std::uintptr_t slotAddr = rsp + static_cast<std::size_t>(i) * 8U;
            if (slotAddr + sizeof(std::uint64_t) > stackTop) break;
            std::uint64_t val = 0ULL;
            if (!TryReadU64SEH(slotAddr, val)) break;
            if (base != 0U && val >= base + 0x1000U && val < base + 0x3000000U) {
                w.Printf(" exe+0x%08llX", static_cast<unsigned long long>(val - base));
                ++found;
            } else if (modBase != 0U && val >= modBase + 0x1000U && val < modBase + 0x1000000U) {
                w.Printf(" mod+0x%08llX", static_cast<unsigned long long>(val - modBase));
                ++found;
            }
        }
    }
    w.Printf("\r\n");

    if (self->logsDir_[0] != '\0' && w.pos > 0U) {
        char fullPath[384]{};
        std::snprintf(fullPath, sizeof(fullPath), "%s\\%s", self->logsDir_, baseName);
        HANDLE h = ::CreateFileA(fullPath, FILE_APPEND_DATA,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0U;
            ::WriteFile(h, buf, static_cast<DWORD>(w.pos), &written, nullptr);
            ::FlushFileBuffers(h);
            ::CloseHandle(h);
        }
    }

    self->failCount_.fetch_add(1U, std::memory_order_acq_rel);
    if (self->diagMx_.try_lock()) {
        std::snprintf(self->lastFailLog_, sizeof(self->lastFailLog_), "%s", baseName);
        self->diagMx_.unlock();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ============================================================================
//  Mechanism 4B — O(log C) Dangling-Pointer Scanner
// ============================================================================

static bool SafeReadBytesSEH(void* dst, std::uintptr_t src, std::size_t bytes) noexcept {
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        std::memcpy(dst, reinterpret_cast<const void*>(src), bytes);
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

// Resolve exact compile-time sizeof(T) from an MSVC scalar deleting destructor (vft[0]).
// Every MtObject / nDraw C++ class in MHW 15.23 emits:
//   mov edx, <sizeof(T)> ; [mov rcx, rbx/rsi/rdi] ; call operator_delete_sized (exe+0x23D430)
// Used to filter out dead uninitialized tail slack beyond sizeof(T) inside recycled MtScalableAllocator blocks.
static std::uint32_t TryResolveObjectSizeFromVftSEH(std::uintptr_t exeBase, std::uint32_t vftRva) noexcept {
    if (exeBase == 0U || vftRva < kRvaRdataStart || vftRva >= kRvaRdataEnd) return 0U;
    std::uint64_t dtorVa = 0ULL;
    if (!TryReadU64SEH(exeBase + vftRva, dtorVa)) return 0U;
    if (dtorVa < exeBase + kRvaTextStart || dtorVa + 16U >= exeBase + kRvaTextEnd) return 0U;

    std::uint8_t code[256]{};
    if (!SafeReadBytesSEH(code, static_cast<std::uintptr_t>(dtorVa), sizeof(code))) return 0U;

    const std::uintptr_t deleteTarget = exeBase + kRvaOpDeleteSized;
    for (std::size_t i = 0U; i + 13U <= sizeof(code); ++i) {
        if (code[i] != 0xBAU) continue; // mov edx, imm32
        std::uint32_t sz = 0U;
        std::memcpy(&sz, code + i + 1U, 4U);
        if (sz < 8U || sz > 0x100000U) continue;

        // Form A: BA <imm32> 48 8B C{B|E|F} E8 <rel32>  (mov edx, sz; mov rcx, rbx/rsi/rdi; call delete)
        if (code[i + 5U] == 0x48U && code[i + 6U] == 0x8BU &&
            (code[i + 7U] == 0xCBU || code[i + 7U] == 0xCEU || code[i + 7U] == 0xCFU) &&
            code[i + 8U] == 0xE8U) {
            std::int32_t rel = 0;
            std::memcpy(&rel, code + i + 9U, 4U);
            const std::uintptr_t callTarget =
                static_cast<std::uintptr_t>(dtorVa + i + 13U) + static_cast<std::ptrdiff_t>(rel);
            if (callTarget == deleteTarget) return sz;
        }
        // Form B: BA <imm32> E8 <rel32>  (mov edx, sz; call delete)
        if (code[i + 5U] == 0xE8U) {
            std::int32_t rel = 0;
            std::memcpy(&rel, code + i + 6U, 4U);
            const std::uintptr_t callTarget =
                static_cast<std::uintptr_t>(dtorVa + i + 10U) + static_cast<std::ptrdiff_t>(rel);
            if (callTarget == deleteTarget) return sz;
        }
    }
    return 0U;
}

void TasRewindDiag::RunDanglingPointerScanSEH(
    const TasRewindLiveChunkDesc*      simChunks,
    std::size_t                        simChunkCount,
    const MhwTasBootRegion*            excludedRegions,
    std::size_t                        excludedRegionCount,
    std::vector<RewindDanglingPtrHit>& outHits,
    std::uint32_t&                     outCriticalCount,
    std::uint32_t&                     outWarningCount) const noexcept {
    outHits.clear();
    outCriticalCount = 0U;
    outWarningCount  = 0U;
    if (!simChunks || simChunkCount == 0U) return;

    ScopedLocalSehProbe probeGuard;
    try {
        struct SortedSimChunk {
            std::uintptr_t base;
            std::uintptr_t end;
            std::uint32_t  slot;
        };
        std::vector<SortedSimChunk> sorted;
        sorted.reserve(simChunkCount);
        for (std::size_t i = 0U; i < simChunkCount; ++i) {
            if (simChunks[i].bytes > 0U && IsValidUserPtr(simChunks[i].liveBase)) {
                sorted.push_back(SortedSimChunk{
                    simChunks[i].liveBase,
                    simChunks[i].liveBase + simChunks[i].bytes,
                    simChunks[i].slot
                });
            }
        }
        if (sorted.empty()) return;
        std::sort(sorted.begin(), sorted.end(),
                  [](const SortedSimChunk& a, const SortedSimChunk& b) { return a.base < b.base; });

        const std::uintptr_t minSim = sorted.front().base;
        const std::uintptr_t maxSim = sorted.back().end;
        std::unordered_map<std::uint32_t, std::uint32_t> vftSizeCache;
        vftSizeCache.reserve(128U);
        auto getOwnerObjectSize = [&](std::uint32_t vftRva) -> std::uint32_t {
            if (vftRva == 0U || exeBase_ == 0U) return 0U;
            auto itCache = vftSizeCache.find(vftRva);
            if (itCache != vftSizeCache.end()) return itCache->second;
            const std::uint32_t resolved = TryResolveObjectSizeFromVftSEH(exeBase_, vftRva);
            vftSizeCache.emplace(vftRva, resolved);
            return resolved;
        };

        auto alreadyRecorded = [&](std::uint32_t ownerVft, std::uint32_t fieldOff, std::uint32_t targetSlot, bool isCrit) -> bool {
            for (const auto& h : outHits) {
                if (h.ownerVftRva == ownerVft && h.fieldOff == fieldOff &&
                    h.targetSlot == targetSlot && h.isCritical == isCrit) {
                    return true;
                }
            }
            return false;
        };

        auto scanSpan = [&](std::uintptr_t regBase, std::size_t regSize, const char* tag,
                            bool isSingleton, bool isRawInternalPool) {
            if (!IsReadableRegionSEH(regBase, regSize)) return;
            std::uintptr_t start = (regBase + 7U) & ~7ULL;
            const std::uintptr_t end = regBase + regSize;

            // Skip 0x40 chunk header if this is a 0xCEED MtScalableAllocator chunk
            bool isCeedChunk = false;
            std::uint16_t magic = 0U;
            if (!isSingleton && regSize >= 0x40U && TryReadU16SEH(regBase, magic) && magic == kChunkMagic) {
                isCeedChunk = true;
                start = regBase + 0x40U;
            }

            std::vector<std::uint64_t> pageBuf(512U); // 4KB chunked SEH read
            for (std::uintptr_t cur = start; cur + 8U <= end; cur += 4096U) {
                const std::size_t bytes = ((cur + 4096U) <= end) ? 4096U : static_cast<std::size_t>(end - cur);
                const std::size_t qCnt  = bytes / 8U;
                if (!SafeReadBytesSEH(pageBuf.data(), cur, qCnt * 8U)) continue;

                for (std::size_t q = 0U; q < qCnt; ++q) {
                    const std::uintptr_t val = static_cast<std::uintptr_t>(pageBuf[q]);
                    if (val < minSim || val >= maxSim || (val & 0x7ULL) != 0ULL) continue;

                    // O(log C) binary search in sorted sim chunks
                    auto it = std::upper_bound(sorted.begin(), sorted.end(), val,
                                               [](std::uintptr_t v, const SortedSimChunk& c) { return v < c.base; });
                    if (it == sorted.begin()) continue;
                    --it;
                    if (val < it->base || val >= it->end) continue;

                    const std::uintptr_t fieldAddr = cur + q * 8U;
                    // Skip verified non-pointer 32-bit floats whose low 3 bits can be 0 and coincide
                    // with <4GB sim chunks:
                    // - `.bss_AK + 0x1710` (`exe+0x051F4C58`): `48000.0f` (`0x473B8000`, AK 48 kHz sample rate)
                    // - `cD3DRender + 0x1680`: `float mLastPresentSec` (`movss [rdi+0x1680], xmm0` @ 0x1423AA371)
                    if (exeBase_ != 0U && fieldAddr == exeBase_ + 0x051F4C58ULL) continue;
                    if (isSingleton && tag && std::strcmp(tag, "cD3DRender") == 0 &&
                        (fieldAddr - regBase) == 0x1680U) continue;
                    std::uint32_t  ownerVft  = 0U;
                    std::uintptr_t ownerBase = regBase;
                    std::uint32_t  fieldOff  = static_cast<std::uint32_t>(fieldAddr - regBase);
                    if (isCeedChunk) {
                        std::uintptr_t ownBlk = regBase;
                        std::uint32_t  ownSz  = 0U;
                        std::uint8_t   ownUse = 1U;
                        if (InspectChunkSubBlockSEH(regBase, regSize, fieldAddr, exeBase_,
                                                    ownBlk, ownSz, ownUse, ownerVft)) {
                            if (ownUse == 0U) continue; // Ignore dead bytes inside a FREE excluded sub-block
                            if (fieldAddr < ownBlk + 0x40U) continue; // Ignore excluded sub-block header
                            ownerBase = ownBlk + 0x40U;
                            fieldOff  = static_cast<std::uint32_t>(fieldAddr - ownerBase);
                            // Ignore uninitialized tail slack past sizeof(T) in over-allocated/recycled
                            // MtScalableAllocator blocks (e.g. nDraw::Texture sizeof=0x118, CpuBuffer=0x68).
                            const std::uint32_t objSize = getOwnerObjectSize(ownerVft);
                            if (objSize >= 8U && fieldOff >= objSize) continue;
                        }
                    }

                    // Skip already-drained historical slots in `sMhRender::mDestroyQueue[0x4000]`
                    // (`+0x1F5F8..+0x3F5F8`, active count at `+0x3F650`). When `mDestroyQCount` drains
                    // to 0, vanilla MHW does not zero prior ring entries; live pending slots (`idx < dqCnt`)
                    // remain strictly scanned!
                    if ((ownerVft == 0x031E2E70U || (tag && std::strcmp(tag, "sMhRender") == 0)) &&
                        fieldOff >= 0x1F5F8U && fieldOff < 0x3F5F8U) {
                        std::uint32_t dqCnt = 0U;
                        if (TryReadU32SEH(ownerBase + 0x3F650U, dqCnt) && dqCnt <= 0x4000U) {
                            const std::uint32_t dqIdx = (fieldOff - 0x1F5F8U) / 8U;
                            if (dqIdx >= dqCnt) continue;
                        }
                    }

                    // Inspect target sim block to distinguish FREE (CRITICAL!) vs LIVE (WARNING).
                    // Note: Raw unzeroed sub-allocator/ring buffers (AK::MemoryMgr Slot 0x22 pools or
                    // non-C++ raw buffers with ownerVft == 0 inside Slot 0x21) contain historical freed
                    // entries; treat those as WARNING while keeping all live singletons, `.data/.bss`
                    // globals, and live C++ objects (ownerVft != 0) as strict CRITICAL_FREE!
                    std::uintptr_t tgtBlkBase = it->base;
                    std::uint32_t  tgtBlkSize = static_cast<std::uint32_t>(it->end - it->base);
                    std::uint8_t   tgtUsed    = 1U;
                    std::uint32_t  tgtVftRva  = 0U;
                    const bool tgtInCeedBlock = InspectChunkSubBlockSEH(
                        it->base, it->end - it->base, val, exeBase_,
                        tgtBlkBase, tgtBlkSize, tgtUsed, tgtVftRva);

                    // Skip verified non-pointer packed `(float 1.0f = 0x3F800000, uint32_t 1 = 0x00000001)`
                    // (`0x000000013F800000`) commonly present in `nDraw::Material` shader param tails unless
                    // it points cleanly to a block payload start.
                    if (val == 0x000000013F800000ULL && (!tgtInCeedBlock || val != (tgtBlkBase + 0x40U))) continue;

                    // Known benign pre-existing stale/padding/integer fields inside vanilla MHW `nDraw` wrappers:
                    // - vft +0x03545680 / +0x035455A8 / +0x035455F0 / +0x035456C8 +0x10:
                    //   32-bit `mVramByteSize` (e.g. 0x7F8000) + 32-bit `mFlags` (0), not a pointer
                    // - vft +0x03545560 / +0x035455F0 / +0x03545638 / +0x03545680 / +0x035456C8 +0x88:
                    //   2B uint16_t (`mov word ptr [this+0x88], ...` @ 0x142551FF2/24A2/2099/2A5B/3165)
                    //   + 6B uninitialized struct padding (+0x8A..+0x8F)
                    // - vft +0x035456C8 +0xD0: one-shot CPU `srcInitData` retained after `CreateBuffer`
                    // - vft +0x035455F0 +0xA0: one-shot CPU `srcInitData` (also filtered by sizeof=0x90)
                    // - All `nDraw::Resource` subclasses (`nDraw::Resource::ctor @ 0x1424717D8`) +0x50:
                    //   1-byte bool (`mov byte ptr [rcx+0x50], al`) + 7B uninitialized struct padding
                    // - vft +0x0351C870 (`nDraw::Texture`) +0x68 / +0xD8:
                    //   1-byte bools (`0x14255B4BB`, `0x14239D724`) + 7B uninitialized struct padding
                    const bool isNDrawResourceBase =
                        (ownerVft == 0x03518AC8U || // nDraw::Material
                         ownerVft == 0x0351C870U || // nDraw::Texture
                         ownerVft == 0x0351C8D0U || // nDraw::SubTexture
                         ownerVft == 0x0351CAB0U || // nDraw::ShaderResource
                         ownerVft == 0x0351CB10U || // nDraw::ShaderBuffer
                         ownerVft == 0x03546E10U || // nDraw::Buffer
                         ownerVft == 0x03546E70U || // nDraw::CpuBuffer
                         ownerVft == 0x0354D948U || // nDraw::InputLayout
                         ownerVft == 0x0354E688U || // nDraw::ExternalRegion
                         ownerVft == 0x0354E6F8U || // nDraw::Query
                         ownerVft == 0x035517A0U || // nDraw::DmaState
                         ownerVft == 0x0357DCA0U || // nDraw::UnorderedAccessView
                         ownerVft == 0x0357DF00U || // nDraw::ConstantBuffer
                         ownerVft == 0x03582AB0U || // nGUI::Atlas
                         ownerVft == 0x03582B28U || // nGUI::TextureAtlas
                         ownerVft == 0x03592500U || // nGUI::OutlineFont
                         ownerVft == 0x03592578U);  // nGUI::ShapeBuffer
                    const bool isBenignNDrawInitPtr =
                        (fieldOff == 0x10U &&
                         (ownerVft == 0x03545680U || ownerVft == 0x035455A8U ||
                          ownerVft == 0x035455F0U || ownerVft == 0x035456C8U)) ||
                        (fieldOff == 0x88U &&
                         (ownerVft == 0x03545560U || ownerVft == 0x035455F0U ||
                          ownerVft == 0x03545638U || ownerVft == 0x03545680U ||
                          ownerVft == 0x035456C8U)) ||
                        (ownerVft == 0x035456C8U && fieldOff == 0xD0U) ||
                        (ownerVft == 0x035455F0U && fieldOff == 0xA0U) ||
                        (fieldOff == 0x50U && isNDrawResourceBase) ||
                        (ownerVft == 0x0351C870U && (fieldOff == 0x68U || fieldOff == 0xD8U));

                    // Require CRITICAL_FREE targets inside a 0xCEED FREE sub-block to match a plausible
                    // MtScalableAllocator object payload start (`tgtBlkBase + 0x40`, or an over-aligned
                    // payload start whose back-offset `*(uint32_t*)(val - 4)` points cleanly to `tgtBlkBase`).
                    // Arbitrary interior offsets (e.g. packed `(float32, uint32)` pairs inside `nDraw::Material`
                    // shader param tails colliding with interior offsets of coalesced free blocks) are
                    // downgraded to WARN instead of false-tripping `DANGLING_POINTER_SCAN_CRITICAL_HITS`.
                    bool isFreePayloadStart = (!tgtInCeedBlock) || (val == (tgtBlkBase + 0x40U));
                    if (!isFreePayloadStart && tgtUsed == 0U &&
                        val > (tgtBlkBase + 0x40U) && (val & 0xFULL) == 0ULL) {
                        std::uint32_t backOff = 0U;
                        if (TryReadU32SEH(val - 4U, backOff) && backOff >= 0x40U &&
                            (backOff & 0xFU) == 0U &&
                            (val - static_cast<std::uintptr_t>(backOff)) == tgtBlkBase) {
                            isFreePayloadStart = true;
                        }
                    }

                    const bool isTrustedOwner = isSingleton || (!isRawInternalPool && ownerVft != 0U && !isBenignNDrawInitPtr);
                    const bool isCrit = (tgtUsed == 0U) && isTrustedOwner && isFreePayloadStart;
                    if (isCrit) ++outCriticalCount;
                    else        ++outWarningCount;

                    // Only record critical hits (and up to 16 cross-boundary warnings if space remains)
                    if (!isCrit && outHits.size() >= 16U) continue;
                    if (outHits.size() >= kMaxScannerHits) continue;

                    if (alreadyRecorded(ownerVft, fieldOff, it->slot, isCrit)) continue;

                    RewindDanglingPtrHit hit{};
                    hit.isCritical      = isCrit;
                    std::snprintf(hit.ownerTag, sizeof(hit.ownerTag), "%s", tag ? tag : "Excl");
                    hit.ownerAddr       = fieldAddr;
                    hit.ownerVftRva     = ownerVft;
                    hit.fieldOff        = fieldOff;
                    hit.targetAddr      = val;
                    hit.targetSlot      = it->slot;
                    hit.targetChunkBase = it->base;
                    hit.targetBlockBase = tgtBlkBase;
                    hit.targetBlockSize = tgtBlkSize;
                    hit.targetBlockUsed = tgtUsed;
                    hit.targetVftRva    = tgtVftRva;
                    outHits.push_back(hit);
                }
            }
        };

        // 1. Scan excluded regions reported by bootApi (`Slot 0x21`, `Slot 0x22`, `Slot 0x12`, singletons)
        if (excludedRegions) {
            for (std::size_t i = 0U; i < excludedRegionCount; ++i) {
                const auto& r = excludedRegions[i];
                if (r.kind == kBootRegionExcludedOther) continue; // Skip giant static RO asset slots (textures/models)
                const bool isSing    = (r.kind == kBootRegionLiveSingleton);
                const bool isRawPool = (r.kind == kBootRegionExcludedSlot22);
                scanSpan(r.base, r.size, r.tag[0] ? r.tag : "Excluded", isSing, isRawPool);
            }
        }

        // 2. Scan key excluded `.data/.bss` spans (`WwiseQueue1..4` & AK/TLS globals) when exeBase is live
        if (exeBase_ != 0U && exeEnd_ > exeBase_ + 0x051F8000U) {
            scanSpan(exeBase_ + 0x04BF0CB0U, 0x04BF0E60U - 0x04BF0CB0U, ".data_WwiseQ", true, false);
            scanSpan(exeBase_ + 0x051F3548U, 0x051F8000U - 0x051F3548U, ".bss_AK", true, false);
        }
    } catch (...) {
    }
}

// ============================================================================
//  Structured `rewind_failure_<YYYYMMDD_HHMMSS>.log` Formatter & Writer
// ============================================================================

std::string TasRewindDiag::FormatFailureLog(const RewindFailureReport& rep) {
    std::string out;
    out.reserve(4096U);
    char line[512]{};

    out += "[META]\n";
    std::snprintf(line, sizeof(line),
                  "timestamp = %s\n"
                  "reason = %s\n"
                  "tape = %s\n"
                  "quest_id = %u\n"
                  "from_frame = %u\n"
                  "to_frame = %u\n"
                  "keyframe_frame = %u\n"
                  "restore_ms = %.2f\n"
                  "ring_keyframes = %u\n"
                  "ring_window = [%u..%u]\n"
                  "ring_ram_mb = %u / %u\n",
                  rep.timestamp[0] ? rep.timestamp : "<unset>",
                  rep.reason[0] ? rep.reason : "<unspecified>",
                  rep.tapeName[0] ? rep.tapeName : "<none>",
                  rep.questId,
                  rep.fromFrame,
                  rep.toFrame,
                  rep.keyframeFrame,
                  rep.restoreMs,
                  rep.ringKeyframes,
                  rep.ringOldestFrame,
                  rep.ringNewestFrame,
                  rep.ringUsedMb,
                  rep.ringBudgetMb);
    out += line;

    out += "\n[TRIGGERS]\n";
    std::snprintf(line, sizeof(line),
                  "quiescent_ok = %d\n"
                  "gates_clean = %d\n"
                  "gpu_drain_ok = %d\n"
                  "wwise_drain_ok = %d\n"
                  "boot_hooked = %d\n"
                  "segregation_active = %d\n"
                  "quarantine_overflow = %d\n"
                  "guardrail_flags = 0x%02X\n",
                  rep.quiescentOk ? 1 : 0,
                  rep.gatesClean ? 1 : 0,
                  rep.gpuDrainOk ? 1 : 0,
                  rep.wwiseDrainOk ? 1 : 0,
                  rep.bootHooked ? 1 : 0,
                  rep.segregationActive ? 1 : 0,
                  rep.quarantineOverflow ? 1 : 0,
                  rep.guardrailFlags);
    out += line;

    out += "\n[SCANNER_HITS]\n";
    std::snprintf(line, sizeof(line),
                  "critical_count = %u\nwarning_count = %u\nrecorded_hits = %zu\n",
                  rep.scannerCriticalCount, rep.scannerWarningCount, rep.scannerHits.size());
    out += line;
    for (std::size_t i = 0U; i < rep.scannerHits.size(); ++i) {
        const auto& h = rep.scannerHits[i];
        std::snprintf(line, sizeof(line),
                      "hit[%zu] = %s owner=%s(vft=+0x%08X +0x%X @0x%llX) -> target=0x%llX(slot=0x%02X blk=0x%llX sz=0x%X used=%u vft=+0x%08X)\n",
                      i,
                      h.isCritical ? "CRITICAL_FREE" : "WARN_LIVE",
                      h.ownerTag,
                      h.ownerVftRva,
                      h.fieldOff,
                      static_cast<unsigned long long>(h.ownerAddr),
                      static_cast<unsigned long long>(h.targetAddr),
                      h.targetSlot,
                      static_cast<unsigned long long>(h.targetBlockBase),
                      h.targetBlockSize,
                      static_cast<unsigned>(h.targetBlockUsed),
                      h.targetVftRva);
        out += line;
    }

    out += "\n[VEH_CRASH]\n";
    if (!rep.veh.hasCrash) {
        out += "has_crash = 0\n";
    } else {
        std::snprintf(line, sizeof(line),
                      "has_crash = 1\n"
                      "exception = 0x%08X (%s)\n"
                      "fault_addr = 0x%016llX\n"
                      "rip = 0x%016llX (+0x%08llX %s)\n"
                      "tid = %u (main=%u)\n",
                      rep.veh.exceptionCode,
                      (rep.veh.rwFlag == 0ULL) ? "READ" : ((rep.veh.rwFlag == 1ULL) ? "WRITE" : "EXEC"),
                      static_cast<unsigned long long>(rep.veh.faultAddr),
                      static_cast<unsigned long long>(rep.veh.rip),
                      static_cast<unsigned long long>(rep.veh.ripRva),
                      rep.veh.inExe ? "EXE" : (rep.veh.modName[0] ? rep.veh.modName : "EXT"),
                      rep.veh.tid, rep.veh.mainTid);
        out += line;
        if (rep.veh.stackRvaCount > 0U) {
            out += "stack_rvas =";
            for (std::uint32_t i = 0U; i < rep.veh.stackRvaCount && i < 12U; ++i) {
                std::snprintf(line, sizeof(line), " +0x%08llX",
                              static_cast<unsigned long long>(rep.veh.stackRvas[i]));
                out += line;
            }
            out += "\n";
        }
    }

    out += "\n[RING_EVENTS]\n";
    for (const auto& ev : rep.events) {
        std::snprintf(line, sizeof(line), "t=%llu F=%u %s\n",
                      static_cast<unsigned long long>(ev.tickMs), ev.frame, ev.text);
        out += line;
    }

    return out;
}

bool TasRewindDiag::EmitFailureLog(RewindFailureReport& rep, char outBasename[64]) noexcept {
    try {
        char tsBuf[32]{};
        char fileStamp[24]{};
        FormatNowTimestamp(tsBuf, fileStamp);
        if (rep.timestamp[0] == '\0') {
            std::snprintf(rep.timestamp, sizeof(rep.timestamp), "%s", tsBuf);
        }
        if (rep.events.empty()) {
            rep.events = CopyRecentEvents();
        }

        char baseName[64]{};
        std::snprintf(baseName, sizeof(baseName), "rewind_failure_%s.log", fileStamp);
        if (outBasename) {
            std::snprintf(outBasename, 64U, "%s", baseName);
        }

        const std::string text = FormatFailureLog(rep);
        bool wrote = false;
        if (logsDir_[0] != '\0') {
            MakeDirRecursiveA(logsDir_);
            char fullPath[384]{};
            std::snprintf(fullPath, sizeof(fullPath), "%s\\%s", logsDir_, baseName);
            HANDLE h = ::CreateFileA(fullPath, GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD written = 0U;
                wrote = (::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) != FALSE &&
                         written == static_cast<DWORD>(text.size()));
                ::FlushFileBuffers(h);
                ::CloseHandle(h);
            }
        }

        failCount_.fetch_add(1U, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lk(diagMx_);
            std::snprintf(lastFailLog_, sizeof(lastFailLog_), "%s", baseName);
        }
        return wrote;
    } catch (...) {
        return false;
    }
}

} // namespace tas
