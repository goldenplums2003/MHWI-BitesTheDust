// 崩溃记录：最后一个向量化异常处理器。只记录、不处理（返回 CONTINUE_SEARCH），最多记 3 次。
// 内容：异常码、地址、寄存器、完整调用栈（按 unwind 信息回溯）、是哪个线程、RCX/RDX/RDI 指向的 48 字节、
// 游戏渲染器两个锁的地址。只用栈上缓冲和预先记下的模块表，不分配内存、不拿加载器锁。
#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "btd_core.h"

namespace btd {

std::atomic<unsigned long> g_mainTid{0}, g_renderTid{0}, g_mixerTid{0};
std::atomic<std::uintptr_t> g_renderInstance{0};

namespace {

struct Mod {
    std::uintptr_t base, size;
    char name[48];
};
constexpr int kMaxMods = 320;
Mod g_mods[2][kMaxMods];
std::atomic<int> g_modsCur{-1};  // 哪一份是完整的
int g_modsCount[2] = {};
std::atomic<int> g_logged{0};
wchar_t g_path[MAX_PATH];

const char* ModName(std::uintptr_t a, std::uintptr_t& off) {
    const int cur = g_modsCur.load(std::memory_order_acquire);
    if (cur < 0) return nullptr;
    for (int i = 0; i < g_modsCount[cur]; ++i) {
        const Mod& m = g_mods[cur][i];
        if (a >= m.base && a < m.base + m.size) {
            off = a - m.base;
            return m.name;
        }
    }
    return nullptr;
}

bool Readable(std::uintptr_t a, std::size_t n) {
    MEMORY_BASIC_INFORMATION mi{};
    if (!a || !VirtualQuery(reinterpret_cast<const void*>(a), &mi, sizeof mi)) return false;
    if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    return a + n <= reinterpret_cast<std::uintptr_t>(mi.BaseAddress) + mi.RegionSize;
}

std::uintptr_t g_selfBase = 0;

// 模块表里没有时的兜底：RtlPcToFileHeader 查基址（不拿加载器锁），名字取导出目录里的 DLL 名
const char* ModNameSlow(std::uintptr_t a, std::uintptr_t& off) {
    PVOID base = nullptr;
    if (!RtlPcToFileHeader(reinterpret_cast<PVOID>(a), &base) || !base) return nullptr;
    const auto b = reinterpret_cast<std::uintptr_t>(base);
    off = a - b;
    if (b == ExeBase()) return "MonsterHunterWorld.exe";
    if (b == g_selfBase) return "BitesTheDust.dll";
    if (!Readable(b, sizeof(IMAGE_DOS_HEADER))) return "?";
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(b);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return "?";
    const std::uintptr_t nt = b + static_cast<std::uintptr_t>(dos->e_lfanew);
    if (!Readable(nt, sizeof(IMAGE_NT_HEADERS64))) return "?";
    const auto* h = reinterpret_cast<const IMAGE_NT_HEADERS64*>(nt);
    if (h->Signature != IMAGE_NT_SIGNATURE) return "?";
    const IMAGE_DATA_DIRECTORY& d = h->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!d.VirtualAddress || !Readable(b + d.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY))) return "?";
    const auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(b + d.VirtualAddress);
    if (!ex->Name || !Readable(b + ex->Name, 32)) return "?";
    return reinterpret_cast<const char*>(b + ex->Name);
}

struct Out {
    char buf[16384];
    int n = 0;
    void F(const char* fmt, ...) {
        if (n >= static_cast<int>(sizeof buf) - 1) return;
        va_list ap;
        va_start(ap, fmt);
        const int k = std::vsnprintf(buf + n, sizeof buf - n, fmt, ap);
        va_end(ap);
        if (k > 0) n += k < static_cast<int>(sizeof buf) - n ? k : static_cast<int>(sizeof buf) - n - 1;
    }
    void Addr(std::uintptr_t a) {
        std::uintptr_t off = 0;
        const char* m = ModName(a, off);
        if (!m) m = ModNameSlow(a, off);
        if (m) F("%016llx %.47s+0x%llx", static_cast<unsigned long long>(a), m, static_cast<unsigned long long>(off));
        else F("%016llx", static_cast<unsigned long long>(a));
    }
};

const char* Role(DWORD tid) {
    if (tid == g_mainTid.load()) return tid == g_renderTid.load() ? "main+render" : "main";
    if (tid == g_renderTid.load()) return "render";
    if (tid == g_mixerTid.load()) return "sfx mixer";
    return "other";
}

void Dump(Out& o, const char* name, std::uintptr_t a) {
    if (!Readable(a, 48)) return;
    const auto* p = reinterpret_cast<const std::uint64_t*>(a);
    o.F("  [%s] %016llx: %016llx %016llx %016llx %016llx %016llx %016llx\r\n", name, static_cast<unsigned long long>(a),
        static_cast<unsigned long long>(p[0]), static_cast<unsigned long long>(p[1]), static_cast<unsigned long long>(p[2]),
        static_cast<unsigned long long>(p[3]), static_cast<unsigned long long>(p[4]), static_cast<unsigned long long>(p[5]));
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    const bool fatal = code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
                       code == EXCEPTION_PRIV_INSTRUCTION || code == EXCEPTION_INT_DIVIDE_BY_ZERO ||
                       code == EXCEPTION_IN_PAGE_ERROR || code == 0xC0000374u /* 堆损坏 */;
    if (!fatal || g_logged.fetch_add(1) >= 3) return EXCEPTION_CONTINUE_SEARCH;
    static Out o;  // 不放栈上：16 KB，栈溢出附近也安全一点
    o.n = 0;
    const CONTEXT& c = *ep->ContextRecord;
    SYSTEMTIME t;
    GetLocalTime(&t);
    const DWORD tid = GetCurrentThreadId();
    o.F("==== %04u-%02u-%02u %02u:%02u:%02u.%03u  Bites the Dust %s  exception %08lx  thread %lu (%s)\r\n", t.wYear,
        t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, kVersion, code, tid, Role(tid));
    o.F("at ");
    o.Addr(c.Rip);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        o.F("  (%s %016llx)", ep->ExceptionRecord->ExceptionInformation[0] == 1   ? "write"
                              : ep->ExceptionRecord->ExceptionInformation[0] == 8 ? "execute"
                                                                                   : "read",
            static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionInformation[1]));
    o.F("\r\nRAX %016llx RBX %016llx RCX %016llx RDX %016llx\r\nRSI %016llx RDI %016llx RBP %016llx RSP %016llx\r\n"
        "R8  %016llx R9  %016llx R10 %016llx R11 %016llx\r\nR12 %016llx R13 %016llx R14 %016llx R15 %016llx\r\n",
        c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.Rbp, c.Rsp, c.R8, c.R9, c.R10, c.R11, c.R12, c.R13, c.R14, c.R15);
    const std::uintptr_t r = g_renderInstance.load(std::memory_order_relaxed);
    if (r) o.F("cD3DRender %016llx  present lock %016llx  context lock %016llx\r\n", static_cast<unsigned long long>(r),
               static_cast<unsigned long long>(r + 0x1620), static_cast<unsigned long long>(r + 0x15F8));
    o.F("memory:\r\n");
    Dump(o, "rcx", c.Rcx);
    Dump(o, "rdx", c.Rdx);
    Dump(o, "rdi", c.Rdi);
    Dump(o, "rbx", c.Rbx);
    o.F("stack:\r\n");
    CONTEXT w = c;
    for (int i = 0; i < 40 && w.Rip; ++i) {
        o.F("  %2d ", i);
        o.Addr(w.Rip);
        o.F("\r\n");
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(w.Rip, &imageBase, nullptr);
        if (fe) {
            void* hd = nullptr;
            DWORD64 ef = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, w.Rip, fe, &w, &hd, &ef, nullptr);
        } else {  // 叶子函数：返回地址就在栈顶
            if (!Readable(w.Rsp, 8)) break;
            w.Rip = *reinterpret_cast<const DWORD64*>(w.Rsp);
            w.Rsp += 8;
        }
        if (!Readable(w.Rsp, 8)) break;
    }
    o.F("\r\n");
    HANDLE f = CreateFileW(g_path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, o.buf, static_cast<DWORD>(o.n), &wr, nullptr);
        FlushFileBuffers(f);
        CloseHandle(f);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void CrashLogSnapshotModules() {
    // 别的线程正在加载模块时会返回 ERROR_BAD_LENGTH，重试几次
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 5 && snap == INVALID_HANDLE_VALUE; ++i) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snap == INVALID_HANDLE_VALUE && GetLastError() != ERROR_BAD_LENGTH) break;
    }
    if (snap == INVALID_HANDLE_VALUE) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("[btd] crash log: module snapshot failed (%lu)", GetLastError());
        }
        return;
    }
    const int next = g_modsCur.load() == 0 ? 1 : 0;
    int n = 0;
    MODULEENTRY32W me{};
    me.dwSize = sizeof me;
    for (BOOL ok = Module32FirstW(snap, &me); ok && n < kMaxMods; ok = Module32NextW(snap, &me)) {
        Mod& m = g_mods[next][n++];
        m.base = reinterpret_cast<std::uintptr_t>(me.modBaseAddr);
        m.size = me.modBaseSize;
        if (!WideCharToMultiByte(CP_UTF8, 0, me.szModule, -1, m.name, sizeof m.name, nullptr, nullptr)) m.name[0] = 0;
    }
    CloseHandle(snap);
    g_modsCount[next] = n;
    g_modsCur.store(next, std::memory_order_release);
    static bool first = true;
    if (first) {
        first = false;
        Log("[btd] crash log: %d modules", n);
    }
}

void CrashLogInstall() {
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&CrashLogInstall), &self))
        g_selfBase = reinterpret_cast<std::uintptr_t>(self);
    std::swprintf(g_path, MAX_PATH, L"%lsBitesTheDust_crash.log", PluginDir());
    AddVectoredExceptionHandler(0, Handler);  // 0 = 排在最后：别的处理器（安全读）先处理掉预期内的异常
}

void CrashLogStartModuleThread() {
    // 模块表每 20 秒在后台线程里更新一次（拍快照要几毫秒，不放主线程）
    HANDLE th = CreateThread(
        nullptr, 64 * 1024,
        [](void*) -> DWORD {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
            for (;;) {
                CrashLogSnapshotModules();
                Sleep(20000);
            }
        },
        nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}

}  // namespace btd
