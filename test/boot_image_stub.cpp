// 镜像测试的壳：链接在 0x140000000，.bss 撑到比游戏镜像还大。真正的逻辑在 boot_image_harness.dll 里，
// 它会把游戏镜像盖到这个 exe 自己身上，所以这里调进去以后就不会再回来。
#include <windows.h>
#include <cstdio>
extern "C" { __attribute__((used)) char g_pad[0x5700000]; }
int main(int argc, char** argv) {
    g_pad[0] = 1;
    if (*(volatile char*)&g_pad[0x56FFFFF]) return 9;
    if (argc < 4) { std::printf("用法：stub 镜像 boot.dll 输出\n"); return 2; }
    HMODULE h = LoadLibraryA("boot_image_harness.dll");
    if (!h) { std::printf("加载 harness 失败 %lu\n", GetLastError()); return 3; }
    auto run = (int (*)(const char*, const char*, const char*))(void*)GetProcAddress(h, "Run");
    return run(argv[1], argv[2], argv[3]);
}
