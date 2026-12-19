// 引擎镜像测试：把解密后的 15.23 镜像盖到测试 exe 自己身上（同 test/boot_image_harness.cpp），清空分配器表，
// 加载测试宿主 DLL（DllMain 里 BootAttach → boot 挂钩 → 回调挂渲染目标池），再调 Start 挂主循环等钩子。
// 输出状态、引擎日志和所有被改动的字节区间；我们自己的钩子点单独标出来并检查补丁字节。
// 编成 boot_image_harness.dll，由 test/boot_image_stub.cpp 编出的 stub.exe 调用 Run。
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "btd_engine.h"

namespace {
struct Site {
    const char* name;
    unsigned rva;
    unsigned len;
    unsigned char orig[9];
};
const Site kSites[] = {
    {"#27 sMhMain::move", 0x01AF2B60, 9, {0x40, 0x53, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00}},
    {"#0 sMain::updateTiming", 0x0225F9F0, 5, {0x48, 0x89, 0x5C, 0x24, 0x10}},
    {"#28 WwiseQueue1::drain", 0x02651620, 6, {0x40, 0x53, 0x48, 0x83, 0xEC, 0x40}},
    {"#18 sNetwork::move", 0x022ADAE0, 5, {0x48, 0x89, 0x5C, 0x24, 0x08}},
    {"#9 sMhRender::move", 0x0229A080, 5, {0x48, 0x89, 0x5C, 0x24, 0x10}},
    {"rtpool lookup", 0x02297150, 5, {0x4C, 0x89, 0x4C, 0x24, 0x20}},
    {"rtpool remove", 0x0229A9E0, 5, {0x48, 0x89, 0x5C, 0x24, 0x08}},
};
constexpr unsigned kRvaIatPeekMessageW = 0x04C97730;
}  // namespace

extern "C" __declspec(dllexport) int Run(const char* imgPath, const char* dllPath, const char* outPath) {
    FILE* o = std::fopen(outPath, "w");
    if (!o) TerminateProcess(GetCurrentProcess(), 10);
    std::setvbuf(o, nullptr, _IONBF, 0);  // 崩了也留下已经写的
    auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    FILE* f = std::fopen(imgPath, "rb");
    if (!f) { std::fprintf(o, "打不开镜像\n"); std::fclose(o); TerminateProcess(GetCurrentProcess(), 11); }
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
        std::fprintf(o, "镜像位置不对或改不了保护 base=%p err=%lu\n", base, GetLastError());
        std::fclose(o);
        TerminateProcess(GetCurrentProcess(), 12);
    }
    // BTDE_DEFERRED=1：模拟游戏还没解壳时加载（正式环境的路径）。先加载、Start（应当推迟），
    // 再盖镜像，然后从游戏 .text 里调一次 GetStartupInfoW（boot 的兜底钩子就等这个），钩子应当全部在这时装上
    const bool deferred = std::getenv("BTDE_DEFERRED") != nullptr;
    if (!deferred) std::memcpy(base, img, n);  // 连 PE 头一起盖（同 boot 镜像测试），引擎按游戏的 SizeOfImage 算 exeEnd
    HMODULE m = LoadLibraryA(dllPath);
    if (!m) { std::fprintf(o, "加载 %s 失败 %lu\n", dllPath, GetLastError()); std::fclose(o); TerminateProcess(GetCurrentProcess(), 13); }
    auto attachOk = (int (*)())(void*)GetProcAddress(m, "T_AttachOk");
    auto start = (int (*)(int))(void*)GetProcAddress(m, "T_Start");
    auto status = (void (*)(btde::Status*))(void*)GetProcAddress(m, "T_Status");
    auto log = (const char* (*)())(void*)GetProcAddress(m, "T_Log");
    const int a = attachOk();
    const int st = start(1);
    btde::Status s;
    status(&s);
    if (deferred) {
        std::fprintf(o, "before unpack: attach=%d start=%d boot=%d hooks=%d err='%s'\n", a, st, s.boot, s.hooks, s.lastError);
        std::memcpy(base, img, n);
        // .text 开头临时放一段：mov rax,rdx; sub rsp,28h; call rax; add rsp,28h; ret
        static const unsigned char thunk[] = {0x48, 0x89, 0xD0, 0x48, 0x83, 0xEC, 0x28, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28, 0xC3};
        unsigned char* at = base + 0x1000;
        std::memcpy(at, thunk, sizeof thunk);
        FlushInstructionCache(GetCurrentProcess(), at, sizeof thunk);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        void* gsi = (void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetStartupInfoW");
        reinterpret_cast<void (*)(STARTUPINFOW*, void*)>(at)(&si, gsi);
        std::memcpy(at, img + 0x1000, sizeof thunk);
        status(&s);
    }
    std::fprintf(o, "attach=%d start=%d boot=%d hooks=%d dx12=%d conflict='%s' err='%s'\n", a, st, s.boot, s.hooks,
                 s.dx12, s.conflict, s.lastError);
    // 我们的钩子点：原字节对得上，补丁是 E9 rel32 + NOP
    int bad = 0;
    for (const Site& k : kSites) {
        const unsigned char* p = base + k.rva;
        bool ok = std::memcmp(img + k.rva, k.orig, k.len) == 0 && p[0] == 0xE9;
        for (unsigned i = 5; i < k.len; ++i) ok = ok && p[i] == 0x90;
        long long rel = *reinterpret_cast<const int*>(p + 1);
        const unsigned long long tgt = reinterpret_cast<unsigned long long>(p) + 5 + rel;
        std::fprintf(o, "site %-24s rva %08x %s -> %llx\n", k.name, k.rva, ok ? "ok" : "BAD", tgt);
        if (!ok) ++bad;
    }
    const unsigned long long iatNow = *reinterpret_cast<unsigned long long*>(base + kRvaIatPeekMessageW);
    const unsigned long long iatOld = *reinterpret_cast<unsigned long long*>(img + kRvaIatPeekMessageW);
    HMODULE owner = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(iatNow), &owner);
    const bool iatOk = iatNow != iatOld && owner == m;
    std::fprintf(o, "site %-24s rva %08x %s\n", "PeekMessageW IAT", kRvaIatPeekMessageW, iatOk ? "ok" : "BAD");
    if (!iatOk) ++bad;
    std::fprintf(o, "sites_bad=%d\n", bad);
    if (bad == 0 && s.hooks) {
        // 经补丁调真实的 sMain::updateTiming（#0）和 WwiseQueue1::drain（#28）：验证跳板能跑、帧号只在真跑模拟时加、
        // 游戏自己的暂停寄存器语义、+0xD0 → +0xCC 的线程数拷贝。镜像里的导入表是转储时的地址，先换成本进程的
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        void* qpc = (void*)GetProcAddress(k32, "QueryPerformanceCounter");
        void* qpf = (void*)GetProcAddress(k32, "QueryPerformanceFrequency");
        // 限帧用的 Sleep 一类（+0x2E13098、+0x2E13208）换成 SwitchToThread，参数无所谓、马上返回
        void* yld = (void*)GetProcAddress(k32, "SwitchToThread");
        unsigned char saveIat[0x380];  // 导入表 0x2E13000..0x2E13380
        std::memcpy(saveIat, base + 0x2E13000, sizeof saveIat);
        *reinterpret_cast<void**>(base + 0x2E13370) = qpc;
        *reinterpret_cast<void**>(base + 0x2E13378) = qpf;
        *reinterpret_cast<void**>(base + 0x2E13208) = yld;
        *reinterpret_cast<void**>(base + 0x2E13098) = yld;
        LARGE_INTEGER fq{}, now{};
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&now);
        const long long saveFreq = *reinterpret_cast<long long*>(base + 0x5215080);
        *reinterpret_cast<long long*>(base + 0x5215080) = fq.QuadPart;
        // updateTiming 结尾经全局对象 [0x1451CC280] 做一次同步（转储里是失效的指针）：置空就跳过
        const unsigned long long saveSync = *reinterpret_cast<unsigned long long*>(base + 0x51CC280);
        *reinterpret_cast<unsigned long long*>(base + 0x51CC280) = 0;
        auto* M = static_cast<unsigned char*>(VirtualAlloc(nullptr, 0xB0000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        auto u8 = [&](unsigned off) -> unsigned char& { return M[off]; };
        auto u32 = [&](unsigned off) -> unsigned& { return *reinterpret_cast<unsigned*>(M + off); };
        *reinterpret_cast<long long*>(M + 0x48) = now.QuadPart;
        *reinterpret_cast<float*>(M + 0x58) = 60.0f;
        *reinterpret_cast<float*>(M + 0x5C) = 1e9f;  // 限帧目标 = +0x58 / +0x5C ≈ 0：不等
        *reinterpret_cast<float*>(M + 0xA4) = 1.0f;
        *reinterpret_cast<long long*>(M + 0xAF670) = fq.QuadPart;
        u32(0xD0) = 8;
        auto ut = reinterpret_cast<void (*)(void*)>(base + 0x0225F9F0);
        auto frame = [&]() { btde::Status t; status(&t); return t.frame; };
        int ubad = 0;
        auto step = [&](const char* what, unsigned expDelta, unsigned expIdle) {
            const unsigned f0 = frame();
            ut(M);
            const unsigned d = frame() - f0;
            const bool ok = d == expDelta && u8(0x8F) == expIdle;
            std::fprintf(o, "ut %-34s frame+%u idle=%u skip=%u cc=%u wallMs=%lld %s\n", what, d, u8(0x8F), u8(0x8C), u32(0xCC),
                         *reinterpret_cast<long long*>(M + 0x38), ok ? "ok" : "BAD");
            if (!ok) ++ubad;
        };
        step("run", 1, 0);
        const bool cc8 = u32(0xCC) == 8;
        u8(0x8E) = 1;
        step("pauseNext=1 (this frame still runs)", 1, 0);
        step("paused", 0, 1);
        step("paused", 0, 1);
        u32(0x88) = 1;
        step("paused + step 1", 1, 0);
        step("paused (step consumed)", 0, 1);
        u32(0xD0) = 1;
        step("paused, +0xD0=1", 0, 1);
        const bool cc1 = u32(0xCC) == 1;
        u8(0x8C) = 0; u8(0x8E) = 0;  // 同 SetPaused(false)：skip 和 pauseNext 一起清
        step("unpaused", 1, 0);
        std::fprintf(o, "ut thread copy +0xD0->+0xCC: %s\n", cc8 && cc1 ? "ok" : "BAD");
        if (!(cc8 && cc1)) ++ubad;
        // #28：队列头尾相等时原函数直接返回
        auto* Q = static_cast<unsigned char*>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        reinterpret_cast<void (*)(void*)>(base + 0x02651620)(Q);
        std::fprintf(o, "q1 drain (empty queue) returned ok\n");
        std::fprintf(o, "ut_bad=%d\n", ubad);
        std::memcpy(base + 0x2E13000, saveIat, sizeof saveIat);
        *reinterpret_cast<unsigned long long*>(base + 0x51CC280) = saveSync;
        *reinterpret_cast<long long*>(base + 0x5215080) = saveFreq;
    }
    // 二次释放保护：经游戏 MtScalableAllocator::Free 的入口（boot 已挂）释放三种无效块，都要被拦下、不进游戏代码
    {
        auto take = (unsigned (*)(btde::BadFree*, unsigned, unsigned long long*, unsigned long long*))(void*)
            GetProcAddress(m, "T_TakeBadFrees");
        auto* r = static_cast<unsigned char*>(VirtualAlloc(nullptr, 0x3000, MEM_RESERVE, PAGE_READWRITE));
        VirtualAlloc(r + 0x1000, 0x2000, MEM_COMMIT, PAGE_READWRITE);  // 第一页只保留不提交：读到就出错
        auto mk = [](unsigned char* blk, unsigned off, unsigned h28, unsigned h2c) {
            *reinterpret_cast<unsigned*>(blk + 0x28) = h28;
            *reinterpret_cast<unsigned*>(blk + 0x2C) = h2c;
            *reinterpret_cast<unsigned*>(blk + off - 4) = off;
            return static_cast<void*>(blk + off);
        };
        void* freed = mk(r + 0x1100, 0x40, 0x20, (3u << 2) | 1u);   // 已占用位 0：释放过
        void* shard0 = mk(r + 0x1200, 0x40, 0x21, 1u);              // 分片号 0
        void* unread = r + 0x1040;                                   // 块头落在没提交的第一页
        *reinterpret_cast<unsigned*>(r + 0x1040 - 4) = 0x80;
        auto fr = reinterpret_cast<void (*)(void*, void*)>(base + 0x021F3150);
        fr(nullptr, freed);
        fr(nullptr, shard0);
        fr(nullptr, unread);
        btde::BadFree b[8];
        unsigned long long seen = 0, total = 0;
        const unsigned n = take ? take(b, 8, &seen, &total) : 0;
        const bool okFree = n == 3 && b[0].ptr == (unsigned long long)freed && b[0].state == 1 &&
                            b[1].ptr == (unsigned long long)shard0 && b[1].state == 2 &&
                            b[2].ptr == (unsigned long long)unread && b[2].state == 3 && total == 3 && seen == 3;
        HMODULE callerMod = nullptr;
        if (n) GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                  reinterpret_cast<LPCWSTR>(b[0].caller), &callerMod);
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&Run), &self);
        std::fprintf(o, "free_guard n=%u total=%llu states=%u,%u,%u caller_is_harness=%d free_guard_%s\n", n, total,
                     n > 0 ? b[0].state : 9, n > 1 ? b[1].state : 9, n > 2 ? b[2].state : 9, callerMod == self,
                     okFree && callerMod == self ? "ok" : "BAD");
    }
    // 其余被改动的字节区间（相邻 16 字节以内的合并），格式同 boot 镜像测试，方便和 boot 单独加载时对比
    long i = 0, runs = 0;
    while (i < n) {
        if (base[i] == img[i]) { ++i; continue; }
        long j = i, last = i;
        while (j < n && j - last <= 16) { if (base[j] != img[j]) last = j; ++j; }
        bool ours = (i >= (long)kRvaIatPeekMessageW && i < (long)kRvaIatPeekMessageW + 8);
        for (const Site& k : kSites) ours = ours || (i >= (long)k.rva && i < (long)(k.rva + k.len));
        if (!ours) {
            std::fprintf(o, "rva %08lx len %3ld first %02x orig %02x%02x%02x%02x%02x\n", i, last - i + 1, base[i], img[i],
                         img[i + 1], img[i + 2], img[i + 3], img[i + 4]);
            ++runs;
        }
        i = last + 1;
    }
    std::fprintf(o, "runs=%ld\n", runs);
    std::fprintf(o, "--- log\n%s", log());
    std::fclose(o);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
