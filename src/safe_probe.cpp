#include "safe_probe.h"

#include <windows.h>

#include <cstring>

namespace probe {
namespace {

constexpr int kMaxDepth = 8;

struct Frame {
    void* jb[5];  // __builtin_setjmp 的缓冲区
};

thread_local Frame t_frames[kMaxDepth];
thread_local int t_depth = 0;
thread_local unsigned long t_code = 0;

PVOID volatile g_handler = nullptr;

[[noreturn]] __attribute__((noinline)) void Recover() {
    __builtin_longjmp(t_frames[t_depth - 1].jb, 1);
}

LONG CALLBACK Veh(EXCEPTION_POINTERS* ep) {
    if (t_depth <= 0) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_IN_PAGE_ERROR) return EXCEPTION_CONTINUE_SEARCH;
    t_code = code;
    CONTEXT* c = ep->ContextRecord;
    // 在出错时的栈上往下留一段再进 Recover：入口处 rsp 要是 16 的倍数减 8
    c->Rsp = ((c->Rsp - 0x100) & ~DWORD64(0xF)) - 8;
    c->Rip = reinterpret_cast<DWORD64>(&Recover);
    return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

bool Install() {
    if (g_handler) return true;
    PVOID h = AddVectoredExceptionHandler(1, &Veh);
    if (!h) return false;
    // 两个线程同时第一次用：只留一个
    if (InterlockedCompareExchangePointer(&g_handler, h, nullptr) != nullptr) RemoveVectoredExceptionHandler(h);
    return true;
}

void Remove() {
    PVOID h = InterlockedExchangePointer(&g_handler, nullptr);
    if (h) RemoveVectoredExceptionHandler(h);
}

bool Active() { return t_depth > 0; }

__attribute__((noinline)) bool Run(void (*fn)(void*), void* ctx, unsigned long* code) {
    if (t_depth >= kMaxDepth) return false;
    if (!g_handler && !Install()) return false;  // 第一次用时注册（boot 在 DllMain 里就要用）
    // longjmp 回来以后寄存器里的值不可信：要用的局部变量放内存里
    volatile int mine = t_depth;
    unsigned long* volatile out = code;
    if (__builtin_setjmp(t_frames[mine].jb) == 0) {
        t_depth = mine + 1;
        fn(ctx);
        t_depth = mine;
        if (out) *out = 0;
        return true;
    }
    t_depth = mine;  // 从 Recover 回来：里层（如果有）也一起作废
    if (out) *out = t_code;
    return false;
}

namespace {
struct CopyArgs {
    void* dst;
    const void* src;
    std::size_t n;
};
void DoCopy(void* p) {
    const CopyArgs* a = static_cast<const CopyArgs*>(p);
    // 不用 memcpy：编译器可能把它换成别的实现，出错位置就不在可控的范围里了（虽然也接得住）
    volatile unsigned char* d = static_cast<volatile unsigned char*>(a->dst);
    const volatile unsigned char* s = static_cast<const volatile unsigned char*>(a->src);
    std::size_t i = 0;
    for (; i + 8 <= a->n; i += 8)
        *reinterpret_cast<volatile std::uint64_t*>(d + i) = *reinterpret_cast<const volatile std::uint64_t*>(s + i);
    for (; i < a->n; ++i) d[i] = s[i];
}
}  // namespace

bool Copy(void* dst, const void* src, std::size_t n) {
    CopyArgs a{dst, src, n};
    return Run(&DoCopy, &a);
}

bool Write(void* dst, const void* src, std::size_t n) { return Copy(dst, src, n); }

}  // namespace probe
