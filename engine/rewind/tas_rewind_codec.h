#pragma once
// ============================================================================
//  MHW:I 15.23 Standalone TAS — Self-Contained Fast LZ4-Style Block Codec
//  - Zero external dependencies, zero `<windows.h>` dependency.
//  - Memory-safe bounds-checked compression & decompression (~500+ MB/s).
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tas {

// Worst-case compressed output size for `srcSize` input bytes.
std::size_t RewindCodecMaxCompressedSize(std::size_t srcSize) noexcept;

// Compresses `src[0..srcSize)` into `dst[0..dstCap)`.
// Returns compressed byte count (> 0 when srcSize > 0), or 0 on overflow/invalid args.
std::size_t RewindCodecCompress(const void* src,
                                std::size_t srcSize,
                                void*       dst,
                                std::size_t dstCap) noexcept;

// Decompresses `src[0..srcSize)` into `dst[0..dstCap)`.
// Returns decompressed byte count, or 0 on malformed/truncated/overflow input.
std::size_t RewindCodecDecompress(const void* src,
                                  std::size_t srcSize,
                                  void*       dst,
                                  std::size_t dstCap) noexcept;

// Convenience framed buffer helpers (prepends 4-byte LE uncompressed size + 1-byte mode flag:
// mode 0 = raw stored, mode 1 = LZ4 block compressed). Always succeeds for valid sizes.
bool RewindCodecCompressFramed(const void* src,
                               std::size_t srcSize,
                               std::vector<std::uint8_t>& out) noexcept;

bool RewindCodecDecompressFramed(const std::uint8_t* src,
                                 std::size_t         srcSize,
                                 void*               dst,
                                 std::size_t         expectedDstSize) noexcept;

bool RewindCodecDecompressFramedVec(const std::uint8_t*        src,
                                    std::size_t                srcSize,
                                    std::vector<std::uint8_t>& out,
                                    std::size_t                maxAllowedBytes = 256U * 1024U * 1024U) noexcept;

} // namespace tas
