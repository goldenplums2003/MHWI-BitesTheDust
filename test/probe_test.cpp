// safe_probe 的离线测试：访问违例能接住，嵌套、多线程都正常
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
#include "safe_probe.h"

static int g_fail = 0;
static void Check(bool ok, const char* what) { std::printf("%s %s\n", ok ? "  [通过]" : "  [失败]", what); if (!ok) g_fail++; }

int main() {
    std::printf("== safe_probe\n");
    Check(probe::Install(), "注册处理器");
    std::uint64_t v = 0;
    unsigned long code = 1;
    Check(!probe::Copy(&v, nullptr, 8), "读空指针返回 false");
    bool ok = probe::Run([](void*) { *(volatile int*)0x10 = 1; }, nullptr, &code);
    Check(!ok && code == EXCEPTION_ACCESS_VIOLATION, "写坏地址返回 false，异常码是访问违例");
    std::uint64_t src = 0x1122334455667788ull;
    Check(probe::Read((std::uintptr_t)&src, v) && v == src, "读正常内存拿到原值");
    char big[37], dst[37];
    for (int i = 0; i < 37; ++i) big[i] = (char)i;
    Check(probe::Copy(dst, big, 37) && std::memcmp(dst, big, 37) == 0, "不是 8 的倍数的长度也完整复制");

    // 一页可读、下一页未提交：读跨页的那 16 字节，读到一半出错
    auto* page = (unsigned char*)VirtualAlloc(nullptr, 0x2000, MEM_RESERVE, PAGE_NOACCESS);
    VirtualAlloc(page, 0x1000, MEM_COMMIT, PAGE_READWRITE);
    unsigned char out16[16];
    Check(!probe::Copy(out16, page + 0x1000 - 8, 16), "读到一半跨进未提交的页返回 false");
    DWORD old = 0;
    VirtualProtect(page, 0x1000, PAGE_READONLY, &old);
    Check(!probe::Write(page, &src, 8), "写只读页返回 false");

    // 嵌套：里层出错只影响里层，外层接着跑完
    int after = 0;
    bool outer = probe::Try([&] {
        bool inner = probe::Try([&] { *(volatile int*)0x20 = 1; });
        after = inner ? 1 : 2;
    });
    Check(outer && after == 2, "嵌套：里层出错返回 false，外层照常完成");

    // 多线程同时出错
    std::atomic<int> caught{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < 4; ++t)
        ths.emplace_back([&] {
            for (int i = 0; i < 20000; ++i) {
                std::uint64_t x;
                if (!probe::Read(0x30 + i, x)) caught.fetch_add(1);
            }
        });
    for (auto& t : ths) t.join();
    Check(caught.load() == 80000, "四个线程各出错两万次，全部接住");

    probe::Remove();
    Check(probe::Copy(&v, &src, 8) && !probe::Copy(&v, nullptr, 8), "注销后再用会自动重新注册");
    std::printf("\n%s：%d 项失败\n", g_fail ? "有失败" : "全部通过", g_fail);
    return g_fail ? 1 : 0;
}
