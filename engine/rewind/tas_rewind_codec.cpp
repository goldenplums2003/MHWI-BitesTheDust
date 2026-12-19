#include "tas_rewind_codec.h"

#include <cstring>

namespace tas {
namespace {

constexpr std::uint32_t kHashLog       = 12U;
constexpr std::uint32_t kHashTableSize = 1U << kHashLog; // 4096 entries (16 KB on stack)
constexpr std::size_t   kMinMatch      = 4U;
constexpr std::size_t   kMaxDistance   = 65535U;
constexpr std::size_t   kLastLiterals  = 5U;
constexpr std::size_t   kMFLimit       = 12U;
constexpr std::size_t   kFramedHdrSize = 5U; // uint32 rawSize + uint8 mode (0=raw, 1=lz4)

inline std::uint32_t ReadU32LE(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0U;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline std::uint16_t ReadU16LE(const std::uint8_t* p) noexcept {
    std::uint16_t v = 0U;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void WriteU16LE(std::uint8_t* p, std::uint16_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

inline void WriteU32LE(std::uint8_t* p, std::uint32_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

inline std::uint32_t Hash4(std::uint32_t v) noexcept {
    return (v * 2654435761U) >> (32U - kHashLog);
}

inline bool EmitExtendedLen(std::size_t len, std::uint8_t*& op, const std::uint8_t* oend) noexcept {
    while (len >= 255U) {
        if (op >= oend) return false;
        *op++ = 255U;
        len -= 255U;
    }
    if (op >= oend) return false;
    *op++ = static_cast<std::uint8_t>(len);
    return true;
}

inline bool ReadExtendedLen(std::size_t& ioLen, const std::uint8_t*& ip, const std::uint8_t* iend) noexcept {
    for (;;) {
        if (ip >= iend) return false;
        const std::uint8_t b = *ip++;
        if (ioLen > (static_cast<std::size_t>(-1) - b)) return false;
        ioLen += b;
        if (b != 255U) return true;
    }
}

} // namespace

std::size_t RewindCodecMaxCompressedSize(std::size_t srcSize) noexcept {
    if (srcSize == 0U) return 0U;
    if (srcSize > 0x7E000000U) return 0U;
    return srcSize + (srcSize / 255U) + 16U;
}

std::size_t RewindCodecCompress(const void* srcVoid,
                                std::size_t srcSize,
                                void*       dstVoid,
                                std::size_t dstCap) noexcept {
    if (!srcVoid || !dstVoid || srcSize == 0U || dstCap == 0U || srcSize > 0x7E000000U) {
        return 0U;
    }

    const auto* const base = static_cast<const std::uint8_t*>(srcVoid);
    const auto* const iend = base + srcSize;
    auto* const       dst  = static_cast<std::uint8_t*>(dstVoid);
    const auto* const oend = dst + dstCap;
    auto*             op   = dst;

    const std::uint8_t* anchor = base;

    if (srcSize >= kMFLimit) {
        std::uint32_t hashTable[kHashTableSize];
        std::memset(hashTable, 0, sizeof(hashTable));

        const std::uint8_t* const mflimit    = iend - kMFLimit;
        const std::uint8_t* const matchlimit = iend - kLastLiterals;

        const std::uint8_t* ip = base;
        hashTable[Hash4(ReadU32LE(ip))] = 0U;
        ++ip;

        for (;;) {
            const std::uint8_t* match = nullptr;
            std::uint32_t searchMatchNb = (1U << 6U);

            // Search for next 4-byte match
            for (;;) {
                const std::uint32_t step = searchMatchNb >> 6U;
                const std::uint8_t* nextIp = ip + step;
                if (nextIp > mflimit) {
                    goto emit_last_literals;
                }
                ++searchMatchNb;

                const std::uint32_t seq = ReadU32LE(ip);
                const std::uint32_t h   = Hash4(seq);
                const std::uint32_t refOff = hashTable[h];
                hashTable[h] = static_cast<std::uint32_t>(ip - base);

                const std::uint8_t* cand = base + refOff;
                if (cand < ip &&
                    static_cast<std::size_t>(ip - cand) <= kMaxDistance &&
                    ReadU32LE(cand) == seq) {
                    match = cand;
                    break;
                }
                ip = nextIp;
            }

            // Catch up backwards when possible
            while (ip > anchor && match > base && ip[-1] == match[-1]) {
                --ip;
                --match;
            }

            // Encode literal length
            const std::size_t litLen = static_cast<std::size_t>(ip - anchor);
            if (op >= oend) return 0U;
            std::uint8_t* const token = op++;
            if (litLen >= 15U) {
                *token = 0xF0U;
                if (!EmitExtendedLen(litLen - 15U, op, oend)) return 0U;
            } else {
                *token = static_cast<std::uint8_t>(litLen << 4U);
            }

            // Copy literals
            if (static_cast<std::size_t>(oend - op) < litLen) return 0U;
            if (litLen > 0U) {
                std::memcpy(op, anchor, litLen);
                op += litLen;
            }

            // Encode 16-bit LE match offset
            const std::uint16_t dist = static_cast<std::uint16_t>(ip - match);
            if (static_cast<std::size_t>(oend - op) < 2U) return 0U;
            WriteU16LE(op, dist);
            op += 2U;

            // Count full match length beyond initial 4 bytes
            const std::uint8_t* pIn = ip + kMinMatch;
            const std::uint8_t* pRef = match + kMinMatch;
            while (pIn + 8U <= matchlimit) {
                std::uint64_t a = 0ULL;
                std::uint64_t b = 0ULL;
                std::memcpy(&a, pIn, 8U);
                std::memcpy(&b, pRef, 8U);
                if (a != b) break;
                pIn += 8U;
                pRef += 8U;
            }
            while (pIn < matchlimit && *pIn == *pRef) {
                ++pIn;
                ++pRef;
            }

            const std::size_t matchExtra = static_cast<std::size_t>(pIn - (ip + kMinMatch));
            if (matchExtra >= 15U) {
                *token = static_cast<std::uint8_t>(*token | 0x0FU);
                if (!EmitExtendedLen(matchExtra - 15U, op, oend)) return 0U;
            } else {
                *token = static_cast<std::uint8_t>(*token | matchExtra);
            }

            ip     = pIn;
            anchor = ip;

            if (ip > mflimit) {
                break;
            }

            // Fill hash table at ip - 2 and check immediate chained match at ip
            hashTable[Hash4(ReadU32LE(ip - 2))] = static_cast<std::uint32_t>((ip - 2) - base);
            {
                const std::uint32_t seq    = ReadU32LE(ip);
                const std::uint32_t h      = Hash4(seq);
                const std::uint32_t refOff = hashTable[h];
                hashTable[h] = static_cast<std::uint32_t>(ip - base);
                const std::uint8_t* cand = base + refOff;
                if (cand < ip &&
                    static_cast<std::size_t>(ip - cand) <= kMaxDistance &&
                    ReadU32LE(cand) == seq) {
                    if (op >= oend) return 0U;
                    // Next token starts with 0 literals
                    std::uint8_t* const nextTok = op++;
                    *nextTok = 0U;
                    // Reuse encode_match with updated token/match
                    // Avoid goto-across-init by updating `match` and copying token pointer cleanly
                    match = cand;
                    const std::uint16_t dist2 = static_cast<std::uint16_t>(ip - match);
                    if (static_cast<std::size_t>(oend - op) < 2U) return 0U;
                    WriteU16LE(op, dist2);
                    op += 2U;

                    const std::uint8_t* pIn2  = ip + kMinMatch;
                    const std::uint8_t* pRef2 = match + kMinMatch;
                    while (pIn2 + 8U <= matchlimit) {
                        std::uint64_t a = 0ULL;
                        std::uint64_t b = 0ULL;
                        std::memcpy(&a, pIn2, 8U);
                        std::memcpy(&b, pRef2, 8U);
                        if (a != b) break;
                        pIn2 += 8U;
                        pRef2 += 8U;
                    }
                    while (pIn2 < matchlimit && *pIn2 == *pRef2) {
                        ++pIn2;
                        ++pRef2;
                    }
                    const std::size_t mExtra2 = static_cast<std::size_t>(pIn2 - (ip + kMinMatch));
                    if (mExtra2 >= 15U) {
                        *nextTok = 0x0FU;
                        if (!EmitExtendedLen(mExtra2 - 15U, op, oend)) return 0U;
                    } else {
                        *nextTok = static_cast<std::uint8_t>(mExtra2);
                    }
                    ip     = pIn2;
                    anchor = ip;
                    if (ip > mflimit) break;
                    hashTable[Hash4(ReadU32LE(ip - 2))] = static_cast<std::uint32_t>((ip - 2) - base);
                    ++ip;
                    continue;
                }
            }
            ++ip;
        }
    }

emit_last_literals:
    {
        const std::size_t lastRun = static_cast<std::size_t>(iend - anchor);
        if (op >= oend) return 0U;
        if (lastRun >= 15U) {
            *op++ = 0xF0U;
            if (!EmitExtendedLen(lastRun - 15U, op, oend)) return 0U;
        } else {
            *op++ = static_cast<std::uint8_t>(lastRun << 4U);
        }
        if (static_cast<std::size_t>(oend - op) < lastRun) return 0U;
        if (lastRun > 0U) {
            std::memcpy(op, anchor, lastRun);
            op += lastRun;
        }
    }

    return static_cast<std::size_t>(op - dst);
}

std::size_t RewindCodecDecompress(const void* srcVoid,
                                  std::size_t srcSize,
                                  void*       dstVoid,
                                  std::size_t dstCap) noexcept {
    if (!srcVoid || !dstVoid || srcSize == 0U || dstCap == 0U) {
        return 0U;
    }

    const auto*       ip   = static_cast<const std::uint8_t*>(srcVoid);
    const auto* const iend = ip + srcSize;
    auto* const       dst  = static_cast<std::uint8_t*>(dstVoid);
    const auto* const oend = dst + dstCap;
    auto*             op   = dst;

    while (ip < iend) {
        const std::uint8_t token = *ip++;

        // 1. Literals
        std::size_t litLen = static_cast<std::size_t>(token >> 4U);
        if (litLen == 15U) {
            if (!ReadExtendedLen(litLen, ip, iend)) return 0U;
        }
        if (litLen > static_cast<std::size_t>(iend - ip) ||
            litLen > static_cast<std::size_t>(oend - op)) {
            return 0U;
        }
        if (litLen > 0U) {
            std::memcpy(op, ip, litLen);
            ip += litLen;
            op += litLen;
        }

        // Exact end of block after trailing literals
        if (ip >= iend) {
            break;
        }

        // 2. Match offset
        if (static_cast<std::size_t>(iend - ip) < 2U) return 0U;
        const std::uint16_t offset = ReadU16LE(ip);
        ip += 2U;
        if (offset == 0U || static_cast<std::size_t>(op - dst) < offset) {
            return 0U;
        }

        // 3. Match length
        std::size_t matchLen = static_cast<std::size_t>(token & 0x0FU) + kMinMatch;
        if ((token & 0x0FU) == 15U) {
            if (!ReadExtendedLen(matchLen, ip, iend)) return 0U;
        }
        if (matchLen > static_cast<std::size_t>(oend - op)) {
            return 0U;
        }

        const std::uint8_t* match = op - offset;
        if (offset >= matchLen) {
            std::memcpy(op, match, matchLen);
            op += matchLen;
        } else if (offset == 1U) {
            std::memset(op, *match, matchLen);
            op += matchLen;
        } else {
            for (std::size_t i = 0U; i < matchLen; ++i) {
                op[i] = match[i];
            }
            op += matchLen;
        }
    }

    return static_cast<std::size_t>(op - dst);
}

bool RewindCodecCompressFramed(const void* src,
                               std::size_t srcSize,
                               std::vector<std::uint8_t>& out) noexcept {
    try {
        out.clear();
        if (srcSize > 0x7E000000U) return false;
        if (srcSize == 0U) {
            out.resize(kFramedHdrSize, 0U);
            return true;
        }
        if (!src) return false;

        const std::size_t maxComp = RewindCodecMaxCompressedSize(srcSize);
        out.resize(kFramedHdrSize + maxComp);
        const std::size_t compSz = RewindCodecCompress(src, srcSize, out.data() + kFramedHdrSize, maxComp);

        WriteU32LE(out.data(), static_cast<std::uint32_t>(srcSize));
        if (compSz > 0U && compSz < srcSize) {
            out[4] = 1U; // LZ4 compressed
            out.resize(kFramedHdrSize + compSz);
        } else {
            out[4] = 0U; // Raw stored (incompressible)
            out.resize(kFramedHdrSize + srcSize);
            std::memcpy(out.data() + kFramedHdrSize, src, srcSize);
        }
        return true;
    } catch (...) {
        out.clear();
        return false;
    }
}

bool RewindCodecDecompressFramed(const std::uint8_t* src,
                                 std::size_t         srcSize,
                                 void*               dst,
                                 std::size_t         expectedDstSize) noexcept {
    if (!src || srcSize < kFramedHdrSize) return false;
    const std::uint32_t rawSize = ReadU32LE(src);
    const std::uint8_t  mode    = src[4];
    if (rawSize != expectedDstSize) return false;
    if (rawSize == 0U) return (srcSize == kFramedHdrSize && mode == 0U);
    if (!dst) return false;

    const std::uint8_t* payload    = src + kFramedHdrSize;
    const std::size_t   payloadLen = srcSize - kFramedHdrSize;
    if (mode == 0U) {
        if (payloadLen != rawSize) return false;
        std::memcpy(dst, payload, rawSize);
        return true;
    }
    if (mode == 1U) {
        const std::size_t got = RewindCodecDecompress(payload, payloadLen, dst, rawSize);
        return got == rawSize;
    }
    return false;
}

bool RewindCodecDecompressFramedVec(const std::uint8_t*        src,
                                    std::size_t                srcSize,
                                    std::vector<std::uint8_t>& out,
                                    std::size_t                maxAllowedBytes) noexcept {
    try {
        out.clear();
        if (!src || srcSize < kFramedHdrSize) return false;
        const std::uint32_t rawSize = ReadU32LE(src);
        if (rawSize > maxAllowedBytes) return false;
        out.resize(rawSize);
        if (!RewindCodecDecompressFramed(src, srcSize, out.empty() ? nullptr : out.data(), rawSize)) {
            out.clear();
            return false;
        }
        return true;
    } catch (...) {
        out.clear();
        return false;
    }
}

} // namespace tas
