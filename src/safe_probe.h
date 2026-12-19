#pragma once
// MSVC 的 `__try { ... } __except (EXCEPTION_EXECUTE_HANDLER) { ... }` 在 g++ 下的替代。
//
// 只接访问违例（含 EXCEPTION_IN_PAGE_ERROR）：本线程正在 probe::Run 里时，向量化异常处理器把执行流
// 改到恢复点，回到 Run 的调用处返回 false。别的异常、别的线程一概不管，照常交给游戏和系统。
//
// 和 MSVC 的 __try 一样的限制：fn 里不要让带析构的对象跨过可能出错的那一步（出错时不会析构），
// 也不要在里面拿锁（出错时不会放）。
#include <cstddef>
#include <cstdint>

namespace probe {

bool Install();  // 注册处理器（可以重复调用）
void Remove();

// 执行 fn(ctx)；中途访问违例返回 false，code 里是异常码
bool Run(void (*fn)(void*), void* ctx, unsigned long* code = nullptr);

template <class F>
bool Try(F&& f, unsigned long* code = nullptr) {
    return Run([](void* p) { (*static_cast<F*>(p))(); }, &f, code);
}

// 读不了（未提交、无权限、读到一半出错）返回 false
bool Copy(void* dst, const void* src, std::size_t n);
template <class T>
bool Read(std::uintptr_t addr, T& out) {
    return Copy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
}
bool Write(void* dst, const void* src, std::size_t n);

// 本线程是否正在 Run 里（诊断用：别的异常处理器据此判断这是不是我们自己会接住的）
bool Active();

}  // namespace probe
