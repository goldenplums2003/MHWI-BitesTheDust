// 引擎测试用的宿主 DLL：和正式的 BitesTheDust.dll 一样在 DllMain 里调 BootAttach，
// 另外导出几个函数给冒烟测试和镜像测试调。
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "btd_engine.h"

namespace {
SRWLOCK g_logLock = SRWLOCK_INIT;
char g_log[16384];
std::size_t g_logLen = 0;
int g_attachOk = -1;

void LogFn(const char* line) {
    AcquireSRWLockExclusive(&g_logLock);
    const std::size_t n = std::strlen(line);
    if (g_logLen + n + 2 < sizeof g_log) {
        std::memcpy(g_log + g_logLen, line, n);
        g_logLen += n;
        g_log[g_logLen++] = '\n';
        g_log[g_logLen] = 0;
    }
    ReleaseSRWLockExclusive(&g_logLock);
}
}  // namespace

extern "C" __declspec(dllexport) int T_AttachOk() { return g_attachOk; }

extern "C" __declspec(dllexport) int T_Start(int threadMode) {
    btde::Options o;
    o.log = &LogFn;
    o.captureThreadMode = threadMode;
    return btde::Start(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)), o) ? 1 : 0;
}

extern "C" __declspec(dllexport) void T_Status(btde::Status* s) { btde::GetStatus(*s); }

extern "C" __declspec(dllexport) const char* T_Log() { return g_log; }

extern "C" __declspec(dllexport) unsigned T_TakeBadFrees(btde::BadFree* out, unsigned cap, unsigned long long* seen,
                                                        unsigned long long* total) {
    std::uint64_t sn = *seen, t = 0;
    const unsigned n = btde::TakeBadFrees(out, cap, &sn, &t);
    *seen = sn;
    *total = t;
    return n;
}

// 主线程接口在没有主循环时也不能出事：返回 KeyAtOrBefore、RequestRestore、PollRestore 的结果
extern "C" __declspec(dllexport) void T_Api(unsigned* key, unsigned* req, int* poll0, int* pollX) {
    btde::SetRecording(true);
    btde::SetPaused(true);
    *key = btde::KeyAtOrBefore(100);
    *req = btde::RequestRestore(30);
    *poll0 = btde::PollRestore(0);
    *pollX = btde::PollRestore(12345);
    btde::Clear("test");
    btde::SetRecording(false);
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        g_attachOk = btde::BootAttach(h) ? 1 : 0;
    }
    return TRUE;
}
