// 把解密后的游戏镜像盖到 exe 自己的镜像上，再加载 boot：boot 以为自己在一个刚解壳、还没跑 MtMain 的游戏里，
// 会把钩子全部挂上。输出状态和所有被改动的字节区间，用来对比原版 boot 和移植版。
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "mhw_tas_boot_api.h"

extern "C" __declspec(dllexport) int Run(const char* imgPath, const char* bootPath, const char* outPath) {
    FILE* o = std::fopen(outPath, "w");
    if (!o) TerminateProcess(GetCurrentProcess(), 10);
    auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    FILE* f = std::fopen(imgPath, "rb");
    if (!f) { std::fprintf(o, "打不开镜像\n"); std::fclose(o); TerminateProcess(GetCurrentProcess(), 11); }
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    auto* img = static_cast<unsigned char*>(std::malloc(n));
    std::fread(img, 1, n, f);
    std::fclose(f);
    // 分配器表清零：boot 才会认为还没到 MtMain
    std::memset(img + 0x50EC920, 0, 0x40 * 8);
    std::memset(img + 0x50EC720, 0, 0x40 * 8);
    DWORD old = 0;
    if (base != reinterpret_cast<unsigned char*>(0x140000000) ||
        !VirtualProtect(base, 0x55d3000, PAGE_EXECUTE_READWRITE, &old)) {
        std::fprintf(o, "镜像位置不对或改不了保护 base=%p err=%lu\n", base, GetLastError());
        std::fclose(o);
        TerminateProcess(GetCurrentProcess(), 12);
    }
    std::memcpy(base, img, n);
    HMODULE b = LoadLibraryA(bootPath);
    if (!b) { std::fprintf(o, "加载 boot 失败 %lu\n", GetLastError()); std::fclose(o); TerminateProcess(GetCurrentProcess(), 13); }
    auto get = (MhwTasBoot_GetApiFn)(void*)GetProcAddress(b, kMhwTasBootExportName);
    const MhwTasBootApi* api = get ? get() : nullptr;
    MhwTasBootStatus st{};
    st.structSize = sizeof st;
    if (api) api->GetStatus(&st);
    std::fprintf(o, "hooked=%d tooLate=%d seg=%d dx12=%d mask=%08x slot21=%x slot22=%x err='%s'\n", st.bootHooked,
                 st.tooLate, st.segregationActive, st.isD3D12, st.hooksInstalledMask, st.slot21Id, st.slot22Id,
                 st.initError);
    // 改动过的字节区间（相邻 16 字节以内的合并）
    long i = 0, runs = 0;
    while (i < n) {
        if (base[i] == img[i]) { ++i; continue; }
        long j = i, last = i;
        while (j < n && j - last <= 16) { if (base[j] != img[j]) last = j; ++j; }
        std::fprintf(o, "rva %08lx len %3ld first %02x orig %02x%02x%02x%02x%02x\n", i, last - i + 1, base[i], img[i],
                     img[i + 1], img[i + 2], img[i + 3], img[i + 4]);
        ++runs;
        i = last + 1;
    }
    std::fprintf(o, "runs=%ld\n", runs);
    std::fclose(o);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
