// 测试用的假 dinput8.dll：被加载时记一个环境变量，供 host.c 判断加载时机。
#include <windows.h>
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    (void)inst; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) SetEnvironmentVariableW(L"BTD_FAKE_DINPUT8", L"1");
    return TRUE;
}
