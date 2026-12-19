// 成品镜像测试：把解密后的 15.23 镜像盖到测试 exe 上，加载测试版 BitesTheDust.dll（走真正的 DllMain：
// 读配置 → BootAttach → Start），再装画面钩子，检查引擎状态、画面提交入口的补丁和日志。
// 编成 boot_image_harness.dll，由 boot_image_stub.cpp 编出的 stub.exe 调用 Run。
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "btd_engine.h"

extern "C" __declspec(dllexport) int Run(const char* imgPath, const char* dllPath, const char* outPath) {
    FILE* o = std::fopen(outPath, "w");
    if (!o) TerminateProcess(GetCurrentProcess(), 10);
    std::setvbuf(o, nullptr, _IONBF, 0);
    auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    FILE* f = std::fopen(imgPath, "rb");
    if (!f) TerminateProcess(GetCurrentProcess(), 11);
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    auto* img = static_cast<unsigned char*>(std::malloc(n));
    std::fread(img, 1, n, f);
    std::fclose(f);
    std::memset(img + 0x50EC920, 0, 0x40 * 8);
    std::memset(img + 0x50EC720, 0, 0x40 * 8);
    DWORD old = 0;
    if (base != reinterpret_cast<unsigned char*>(0x140000000) ||
        !VirtualProtect(base, 0x55d3000, PAGE_EXECUTE_READWRITE, &old)) {
        std::fprintf(o, "镜像位置不对\n");
        TerminateProcess(GetCurrentProcess(), 12);
    }
    std::memcpy(base, img, n);
    HMODULE m = LoadLibraryA(dllPath);
    if (!m) {
        std::fprintf(o, "load_failed %lu\n", GetLastError());
        TerminateProcess(GetCurrentProcess(), 13);
    }
    auto install = (int (*)())(void*)GetProcAddress(m, "BtdTest_InstallRenderHook");
    auto status = (void (*)(btde::Status*))(void*)GetProcAddress(m, "BtdTest_EngineStatus");
    btde::Status st;
    status(&st);
    std::fprintf(o, "boot=%d hooks=%d dx12=%d conflict='%s' err='%s'\n", st.boot, st.hooks, st.dx12, st.conflict,
                 st.lastError);
    const unsigned char* site = base + 0x23AA290;
    const int ok = install();
    std::fprintf(o, "present_hook=%d site=%02x", ok, site[0]);
    // E9 → 中转页 → 绝对跳转到本 DLL 里的函数
    if (site[0] == 0xE9) {
        const unsigned char* relay = site + 5 + *reinterpret_cast<const int*>(site + 1);
        const void* target = nullptr;
        for (int i = 0; i < 16; ++i)  // 找 FF 25 00 00 00 00 + 8 字节地址
            if (relay[i] == 0xFF && relay[i + 1] == 0x25 && *reinterpret_cast<const int*>(relay + i + 2) == 0) {
                target = *reinterpret_cast<void* const*>(relay + i + 6);
                break;
            }
        HMODULE owner = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<const char*>(target), &owner);
        std::fprintf(o, " target_in_dll=%d", owner == m ? 1 : 0);
    }
    std::fprintf(o, "\n");
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
