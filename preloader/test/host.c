// 冒充游戏的测试程序（必须叫 MonsterHunterWorld.exe）。静态导入 winmm，
// 检查：假 dinput8 在 C 构造函数之前就已加载；winmm 转发能用；跳转已撤掉；时间读得对。
#include <windows.h>
#include <stdio.h>

static int g_seenInCtor = -1;
static int g_seenAfterCookie = -1;

// 模拟 MSVC CRT 的 __security_init_cookie：cookie 还是默认值时，取系统时间生成新 cookie。
// 游戏里这一步在 CRT 初始化最前面；预加载器就是认这次调用（返回地址前嵌着默认 cookie 常量）。
volatile ULONGLONG g_fakeCookie = 0x00002B992DDFA232ULL;
__attribute__((noinline)) static void FakeSecurityInitCookie(void) {
    if (g_fakeCookie != 0x00002B992DDFA232ULL) return;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    g_fakeCookie ^= ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// 入口：先做 cookie 初始化，再进 MinGW 的正常启动流程（顺序和 MSVC 一致）。
extern void mainCRTStartup(void);
void FakeCrtStartup(void) {
    wchar_t b[4];
    FakeSecurityInitCookie();
    g_seenAfterCookie = GetEnvironmentVariableW(L"BTD_FAKE_DINPUT8", b, 4) > 0;
    mainCRTStartup();
}

__attribute__((constructor)) static void Ctor(void) {
    wchar_t b[4];
    g_seenInCtor = GetEnvironmentVariableW(L"BTD_FAKE_DINPUT8", b, 4) > 0;
}

int main(void) {
    int fail = 0;
#define CHECK(cond, what) do { int ok_ = (cond); printf("%s %s\n", ok_ ? "通过" : "失败", what); fail |= !ok_; } while (0)

    CHECK(g_seenAfterCookie == 1, "cookie 初始化那一刻加载了 dinput8");
    CHECK(g_seenInCtor == 1, "dinput8 在 C 构造函数之前已加载");
    wchar_t p[MAX_PATH] = {0}, me[MAX_PATH] = {0};
    HMODULE di = GetModuleHandleW(L"dinput8.dll");
    GetModuleFileNameW(NULL, me, MAX_PATH);
    if (di) GetModuleFileNameW(di, p, MAX_PATH);
    wchar_t* s = wcsrchr(me, L'\\'); if (s) s[1] = 0;
    CHECK(di && _wcsnicmp(p, me, wcslen(me)) == 0, "加载的是游戏目录里的 dinput8.dll");

    HMODULE ours = GetModuleHandleW(L"winmm.dll");
    p[0] = 0; if (ours) GetModuleFileNameW(ours, p, MAX_PATH);
    CHECK(ours && _wcsnicmp(p, me, wcslen(me)) == 0, "winmm.dll 用的是代理");
    DWORD t = timeGetTime();
    CHECK(t != 0 && GetModuleHandleW(L"C:\\Windows\\System32\\winmm.dll") != NULL, "timeGetTime 转发到系统 winmm");
    MMRESULT r = timeBeginPeriod(1); timeEndPeriod(1);
    CHECK(r == TIMERR_NOERROR, "timeBeginPeriod 转发");

    const unsigned char* k = (const unsigned char*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetSystemTimeAsFileTime");
    int restored = k[0] == 0x48 && k[1] == 0xFF && k[2] == 0x25;
    for (int i = 7; i < 12; ++i) restored &= k[i] == 0xCC;
    CHECK(restored, "kernel32!GetSystemTimeAsFileTime 已恢复原样");

    FILETIME a, b;
    GetSystemTimeAsFileTime(&a);
    GetSystemTimePreciseAsFileTime(&b);
    ULONGLONG ua = ((ULONGLONG)a.dwHighDateTime << 32) | a.dwLowDateTime;
    ULONGLONG ub = ((ULONGLONG)b.dwHighDateTime << 32) | b.dwLowDateTime;
    CHECK(ub >= ua && ub - ua < 10000000ULL, "GetSystemTimeAsFileTime 时间正常");

    printf(fail ? "有失败项\n" : "全部通过\n");
    return fail;
}
