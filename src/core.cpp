// 基础设施：日志、路径、时钟、语言
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>

#include "btd_core.h"

namespace btd {
namespace {

HMODULE g_self = nullptr;
std::uintptr_t g_exe = 0;
wchar_t g_dir[MAX_PATH] = {};
CRITICAL_SECTION g_logCs;
bool g_logReady = false;
HANDLE g_logFile = INVALID_HANDLE_VALUE;

}  // namespace

void CoreInit(HMODULE self, std::uintptr_t exeBase) {
    g_self = self;
    g_exe = exeBase;
    GetModuleFileNameW(self, g_dir, MAX_PATH);
    wchar_t* slash = std::wcsrchr(g_dir, L'\\');
    if (slash) slash[1] = 0;
    InitializeCriticalSection(&g_logCs);
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%lsBitesTheDust.log", g_dir);
    g_logFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_logReady = true;
}

void CoreSetExe(std::uintptr_t exeBase) { g_exe = exeBase; }

std::uintptr_t ExeBase() { return g_exe; }
const wchar_t* PluginDir() { return g_dir; }

void LogRaw(const char* line) {
    if (!g_logReady) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[1100];
    const int n = std::snprintf(buf, sizeof buf, "[%02u:%02u:%02u.%03u] %s\r\n", st.wHour, st.wMinute, st.wSecond,
                                st.wMilliseconds, line);
    if (n <= 0) return;
    EnterCriticalSection(&g_logCs);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(g_logFile, buf, static_cast<DWORD>(n < static_cast<int>(sizeof buf) ? n : sizeof buf - 1), &w, nullptr);
    }
    LeaveCriticalSection(&g_logCs);
}

void Log(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    LogRaw(line);
}

#ifdef BTD_TEST
double g_testClock = -1.0;  // 离线测试：>= 0 时用它代替真实时钟
void TestSetClock(double ms) { g_testClock = ms; }
#endif

std::uint64_t NowMs() {
#ifdef BTD_TEST
    if (g_testClock >= 0.0) return static_cast<std::uint64_t>(g_testClock);
#endif
    return GetTickCount64();
}

double NowQpcMs() {
#ifdef BTD_TEST
    if (g_testClock >= 0.0) return g_testClock;
#endif
    static LARGE_INTEGER freq{};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

int Lang() {
    const int l = Cfg().language;
    if (l >= 0 && l <= 2) return l;
    static int sys = -1;
    if (sys < 0) {
        const LANGID id = GetUserDefaultUILanguage();
        const WORD primary = PRIMARYLANGID(id);
        sys = primary == LANG_CHINESE ? 0 : primary == LANG_JAPANESE ? 2 : 1;
    }
    return sys;
}

}  // namespace btd
