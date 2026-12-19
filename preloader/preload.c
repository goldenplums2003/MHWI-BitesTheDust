// 败者食尘 预加载器（winmm.dll 代理）
//
// 唯一任务：在游戏 CRT 初始化之前加载游戏目录下的 dinput8.dll（Stracker's Loader），
// 让 mhw_tas_boot.dll 赶在 MtMain 初始化分配器之前挂钩。winmm 的全部导出都转发给
// 系统 winmm（见 winmm.def），本文件不实现任何 winmm 函数。
//
// 时机的取法和 SharpPluginLoader 的 Preloader.cpp 相同：
//   1. DllMain 里把 exe 的安全 cookie 改回 MSVC 默认值，逼 CRT 的 __security_init_cookie
//      重新生成 cookie，它会调 GetSystemTimeAsFileTime；
//   2. 在 kernel32!GetSystemTimeAsFileTime 开头放一个跳转，认出这次来自 exe 的调用后
//      撤掉跳转、加载 dinput8.dll。
// 和 SharpPluginLoader 不同：不加载 .NET，不挂 WinMain / sMhMain，不画界面。
//
// 只认一种函数布局：kernel32 的 GetSystemTimeAsFileTime 是 8 字节对齐的
// `jmp qword ptr [rip+disp32]`（7 字节），后面至少 5 字节 int3 填充。不是这个样子就不挂，
// 游戏照常启动，只是 dinput8.dll 回到原来的加载时机（mhw-tas 会报 tooLate）。
//
// 日志写在游戏目录的 btd_preload.log，每次启动覆盖。

#include <stddef.h>
#include <windows.h>

#define DEFAULT_COOKIE 0x00002B992DDFA232ULL
#define PATCH_LEN 12

static HANDLE g_log = INVALID_HANDLE_VALUE;
static unsigned char* g_target;
static unsigned char g_saved[PATCH_LEN];
static volatile LONG g_fired;
static volatile LONG g_hooked;
static ULONG_PTR g_exeBase, g_exeEnd;
static wchar_t g_dir[MAX_PATH];  // 游戏目录，末尾带反斜杠
static DWORD g_t0;

// ---- 日志（不用 CRT） ----

static void LogRaw(const char* s, DWORD n) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(g_log, s, n, &w, NULL);
}

static void LogStr(const char* s) { LogRaw(s, (DWORD)lstrlenA(s)); }

static void LogHex(ULONG_PTR v) {
    char b[18];
    b[0] = '0';
    b[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        unsigned d = (unsigned)((v >> (60 - 4 * i)) & 15u);
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    LogRaw(b, 18);
}

static void LogDec(DWORD v) {
    char b[11];
    int n = 0;
    do { b[10 - n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 10);
    LogRaw(b + 11 - n, (DWORD)n);
}

static void LogWide(const wchar_t* s) {
    char b[MAX_PATH * 3];
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, b, sizeof b, NULL, NULL);
    if (n > 1) LogRaw(b, (DWORD)(n - 1));
}

static void LogMs(void) {
    LogStr("[+");
    LogDec(GetTickCount() - g_t0);
    LogStr("ms] ");
}

// ---- 小工具 ----

static int WEqI(const wchar_t* a, const wchar_t* b) {
    for (;; ++a, ++b) {
        wchar_t x = *a, y = *b;
        if (x >= L'A' && x <= L'Z') x = (wchar_t)(x + 32);
        if (y >= L'A' && y <= L'Z') y = (wchar_t)(y + 32);
        if (x != y) return 0;
        if (!x) return 1;
    }
}

static int WCat(wchar_t* dst, int cap, const wchar_t* a, const wchar_t* b) {
    int n = 0;
    for (; *a; ++a) { if (n + 1 >= cap) return 0; dst[n++] = *a; }
    for (; *b; ++b) { if (n + 1 >= cap) return 0; dst[n++] = *b; }
    dst[n] = 0;
    return 1;
}

// ---- 挂钩 ----

static void HookedGetSystemTimeAsFileTime(LPFILETIME ft);

// 先写 8..11 字节（原来是 int3 填充，没人执行），再一次性原子写入 0..7 字节，
// 别的线程任何时刻看到的都是完整的旧跳转或完整的新跳转。
static int Hook(void) {
    unsigned char* p = g_target;
    if (((ULONG_PTR)p & 7) != 0) return 0;
    if (p[0] != 0x48 || p[1] != 0xFF || p[2] != 0x25) return 0;
    for (int i = 7; i < PATCH_LEN; ++i)
        if (p[i] != 0xCC) return 0;

    unsigned char patch[PATCH_LEN];
    ULONG_PTR dst = (ULONG_PTR)&HookedGetSystemTimeAsFileTime;
    patch[0] = 0x48;  // mov rax, imm64
    patch[1] = 0xB8;
    for (int i = 0; i < 8; ++i) patch[2 + i] = (unsigned char)(dst >> (8 * i));
    patch[10] = 0xFF;  // jmp rax
    patch[11] = 0xE0;

    DWORD old = 0;
    if (!VirtualProtect(p, PATCH_LEN, PAGE_EXECUTE_READWRITE, &old)) return 0;
    for (int i = 0; i < PATCH_LEN; ++i) g_saved[i] = p[i];
    for (int i = 8; i < PATCH_LEN; ++i) p[i] = patch[i];
    LONG64 lo = 0;
    for (int i = 0; i < 8; ++i) lo |= (LONG64)patch[i] << (8 * i);
    InterlockedExchange64((volatile LONG64*)p, lo);
    VirtualProtect(p, PATCH_LEN, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, PATCH_LEN);
    return 1;
}

static void Unhook(void) {
    unsigned char* p = g_target;
    DWORD old = 0;
    if (!VirtualProtect(p, PATCH_LEN, PAGE_EXECUTE_READWRITE, &old)) return;
    LONG64 lo = 0;
    for (int i = 0; i < 8; ++i) lo |= (LONG64)g_saved[i] << (8 * i);
    InterlockedExchange64((volatile LONG64*)p, lo);
    for (int i = 8; i < PATCH_LEN; ++i) p[i] = g_saved[i];
    VirtualProtect(p, PATCH_LEN, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, PATCH_LEN);
    InterlockedExchange(&g_hooked, 0);
}

// 调用点在 exe 映像里，且返回地址前 64 字节内嵌着默认 cookie 常量
// （__security_init_cookie 拿它和当前 cookie 比较），才算是我们要等的那一次。
static int IsCookieInitCall(ULONG_PTR ret) {
    if (ret < g_exeBase + 64 || ret + 8 > g_exeEnd) return 0;
    for (int i = 0; i < 64; ++i) {
        ULONGLONG v;
        const unsigned char* q = (const unsigned char*)(ret - i);
        v = 0;
        for (int k = 0; k < 8; ++k) v |= (ULONGLONG)q[k] << (8 * k);
        if (v == DEFAULT_COOKIE) return 1;
    }
    return 0;
}

static void Preload(ULONG_PTR ret) {
    LogMs();
    LogStr("CRT 初始化调用，exe+");
    LogHex(ret - g_exeBase);
    LogStr("\r\n");

    wchar_t path[MAX_PATH];
    if (!WCat(path, MAX_PATH, g_dir, L"dinput8.dll")) {
        LogStr("路径太长，不加载\r\n");
        return;
    }
    HMODULE already = GetModuleHandleW(L"dinput8.dll");
    if (already) {
        LogMs();
        LogStr("dinput8.dll 已经加载过：");
        LogHex((ULONG_PTR)already);
        LogStr("\r\n");
        return;
    }
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        LogMs();
        LogStr("游戏目录里没有 dinput8.dll，不加载\r\n");
        return;
    }
    LogMs();
    LogStr("加载 ");
    LogWide(path);
    LogStr("\r\n");
    HMODULE h = LoadLibraryW(path);
    DWORD err = h ? 0 : GetLastError();
    LogMs();
    if (h) {
        LogStr("加载完成：");
        LogHex((ULONG_PTR)h);
    } else {
        LogStr("加载失败，错误码 ");
        LogDec(err);
    }
    LogStr("\r\n");
}

static void HookedGetSystemTimeAsFileTime(LPFILETIME ft) {
    ULONG_PTR ret = (ULONG_PTR)__builtin_return_address(0);
    if (!g_fired && IsCookieInitCall(ret) && InterlockedExchange(&g_fired, 1) == 0) {
        Unhook();
        Preload(ret);
        if (g_log != INVALID_HANDLE_VALUE) {
            CloseHandle(g_log);
            g_log = INVALID_HANDLE_VALUE;
        }
    }
    // 与 kernelbase 的实现相同：直接读 KUSER_SHARED_DATA.SystemTime。
    volatile ULONG_PTR addr = 0x7FFE0014;
    ULONGLONG t = *(volatile ULONGLONG*)addr;
    ft->dwLowDateTime = (DWORD)t;
    ft->dwHighDateTime = (DWORD)(t >> 32);
}

// ---- 初始化 ----

static ULONGLONG* SecurityCookiePtr(void) {
    const unsigned char* base = (const unsigned char*)g_exeBase;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG) return NULL;
    const IMAGE_DATA_DIRECTORY* dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
    if (!dd->VirtualAddress || dd->Size < offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, SecurityCookie) + 8) return NULL;
    const IMAGE_LOAD_CONFIG_DIRECTORY64* lc = (const IMAGE_LOAD_CONFIG_DIRECTORY64*)(base + dd->VirtualAddress);
    return (ULONGLONG*)(ULONG_PTR)lc->SecurityCookie;
}

static void Init(void) {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    int slash = -1;
    for (DWORD i = 0; i < n; ++i)
        if (exe[i] == L'\\' || exe[i] == L'/') slash = (int)i;
    if (slash < 0 || !WEqI(exe + slash + 1, L"MonsterHunterWorld.exe")) return;
    for (int i = 0; i <= slash; ++i) g_dir[i] = exe[i];
    g_dir[slash + 1] = 0;

    g_t0 = GetTickCount();
    wchar_t logPath[MAX_PATH];
    if (WCat(logPath, MAX_PATH, g_dir, L"btd_preload.log"))
        g_log = CreateFileW(logPath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    LogStr("败者食尘 预加载器 1.0\r\n");

    g_exeBase = (ULONG_PTR)GetModuleHandleW(NULL);
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)g_exeBase;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(g_exeBase + dos->e_lfanew);
    g_exeEnd = g_exeBase + nt->OptionalHeader.SizeOfImage;

    ULONGLONG* cookie = SecurityCookiePtr();
    if (cookie) {
        DWORD old = 0;
        if (VirtualProtect(cookie, 8, PAGE_READWRITE, &old)) {
            LogStr("安全 cookie 改回默认值（原值 ");
            LogHex((ULONG_PTR)*cookie);
            LogStr("）\r\n");
            *cookie = DEFAULT_COOKIE;
            VirtualProtect(cookie, 8, old, &old);
        } else {
            LogStr("安全 cookie 所在页改不了保护属性\r\n");
        }
    } else {
        LogStr("exe 没有安全 cookie 记录\r\n");
    }

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    g_target = k32 ? (unsigned char*)GetProcAddress(k32, "GetSystemTimeAsFileTime") : NULL;
    if (g_target && Hook()) {
        InterlockedExchange(&g_hooked, 1);
        LogStr("已在 GetSystemTimeAsFileTime 放置跳转，等 CRT 初始化\r\n");
    } else {
        LogStr("GetSystemTimeAsFileTime 的布局不认识，不挂；dinput8.dll 按原时机加载\r\n");
    }
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        Init();
    }
    return TRUE;
}
