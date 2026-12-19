#pragma once
// 释放前检查块头（败者食尘新增，不在 mhw-tas 原版里）。
//
// 游戏 MtScalableAllocator 的块：block = ptr - *(u32*)(ptr - 4)
//   block+0x08  所在 chunk
//   block+0x28  位 0 = 已占用（分配时置 1，Free 里清 0），其余位 = 大小 / 16
//   block+0x2C  位 2..6 = 分片号（分配时必为 1..31），位 26..31 = 分配器编号
// Free（0x1421F3150）不做任何检查，直接用分片号算出分片锁 allocator+0xC8+(idx-1)*0xA8+0x80 去加锁。
//
// 回退会把参与回退的堆恢复成关键帧时的样子。不参与回退的对象（比如 nDraw::Material）如果还指着
// 关键帧之后才分配的块，这个块在恢复后的堆里已经是「空闲」，之后对象析构时再释放就是二次释放：
// 分片号读成 0，锁地址算成 allocator + 0xA800000020，游戏在 ntdll 里写坏内存崩溃（12-19 离开任务）。
// 这里认出这种块，不交给游戏释放（泄漏一小块，不崩溃）。
#include <cstdint>

namespace tas_boot {

enum FreeBlockState : std::uint32_t {
    kFreeBlockOk       = 0,  // 正常的已占用块
    kFreeBlockNotInUse = 1,  // 已占用位是 0：已经释放过
    kFreeBlockBadShard = 2,  // 分片号是 0：块头不是分配器写的（已被合并或覆盖）
    kFreeBlockUnread   = 3,  // 块头读不到（只在安全读里出现）
};

// 只看块头，调用方负责保证内存可读（游戏 Free 自己也读这几处）
inline std::uint32_t ClassifyFreeBlock(const void* ptr, std::uint32_t* outH28, std::uint32_t* outH2C) noexcept {
    const auto p = reinterpret_cast<std::uintptr_t>(ptr);
    const std::uint32_t off = *reinterpret_cast<const std::uint32_t*>(p - 4U);
    const std::uintptr_t block = p - off;
    const std::uint32_t h28 = *reinterpret_cast<const std::uint32_t*>(block + 0x28U);
    const std::uint32_t h2c = *reinterpret_cast<const std::uint32_t*>(block + 0x2CU);
    if (outH28) *outH28 = h28;
    if (outH2C) *outH2C = h2c;
    if ((h28 & 1U) == 0U) return kFreeBlockNotInUse;
    if (((h2c >> 2) & 0x1FU) == 0U) return kFreeBlockBadShard;
    return kFreeBlockOk;
}

struct BadFreeRecord {
    std::uint64_t ptr;
    std::uint64_t caller;  // 调 Free 的返回地址
    std::uint32_t h28, h2c;
    std::uint32_t state;   // FreeBlockState
    std::uint32_t tid;
};

// 取出新记录：*ioSeen 是上次看到的序号（从 0 开始），返回写进 out 的条数，*outTotal = 至今的总数。
// 记录环只有 16 格，两次调用之间超过 16 条时只拿得到最近的 16 条。任何线程可调。
std::uint32_t TakeBadFrees(BadFreeRecord* out, std::uint32_t cap, std::uint64_t* ioSeen, std::uint64_t* outTotal) noexcept;

}  // namespace tas_boot
