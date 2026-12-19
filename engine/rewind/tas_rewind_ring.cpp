#include "safe_probe.h"
#include "tas_rewind_ring.h"
#include "tas_rewind_codec.h"
#include "tas_rewind_diag.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace tas {
namespace {

constexpr std::size_t kMaxSingleChunkBytes = 256ULL * 1024ULL * 1024ULL;

struct DeltaPageRecHdr {
    std::uint64_t liveBase;
    std::uint32_t pageOffset;
    std::uint32_t pageLen;
};
static_assert(sizeof(DeltaPageRecHdr) == 16U, "DeltaPageRecHdr must be 16 bytes");

struct DataDeltaRecHdr {
    std::uint32_t packedOffset;
    std::uint32_t len;
};
static_assert(sizeof(DataDeltaRecHdr) == 8U, "DataDeltaRecHdr must be 8 bytes");

inline bool IsValidUserPtr(std::uintptr_t p) noexcept {
    return p >= 0x10000ULL && p <= 0x00007FFFFFFF0000ULL;
}

bool SafeReadSpanSEH(void* dst, std::uintptr_t srcAddr, std::size_t bytes) noexcept {
    if (!dst || !IsValidUserPtr(srcAddr) || bytes == 0U || bytes > kMaxSingleChunkBytes) return false;
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        std::memcpy(dst, reinterpret_cast<const void*>(srcAddr), bytes);
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

bool CopyDirtyPageBatchSEH(std::uint8_t*       dstBase,
                           std::uintptr_t*     outAddrs,
                           std::uint8_t*       outValid,
                           void* const*        srcAddrs,
                           std::size_t         count) noexcept {
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        for (std::size_t i = 0U; i < count; ++i) {
            const auto pg = reinterpret_cast<std::uintptr_t>(srcAddrs[i]) & ~0xFFFULL;
            if (!IsValidUserPtr(pg)) {
                outAddrs[i] = 0U;
                outValid[i] = 0U;
                continue;
            }
            std::memcpy(dstBase + i * kRewindPageSize, reinterpret_cast<const void*>(pg), kRewindPageSize);
            outAddrs[i] = pg;
            outValid[i] = 1U;
        }
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

bool SafeWriteSpanSEH(std::uintptr_t dstAddr, const void* src, std::size_t bytes) noexcept {
    if (!src || !IsValidUserPtr(dstAddr) || bytes == 0U || bytes > kMaxSingleChunkBytes) return false;
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        std::memcpy(reinterpret_cast<void*>(dstAddr), src, bytes);
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

bool SafeMemcmpSEH(std::uintptr_t liveAddr, const void* mirrorPtr, std::size_t bytes, bool& outDiffers) noexcept {
    outDiffers = false;
    if (!mirrorPtr || !IsValidUserPtr(liveAddr) || bytes == 0U) return false;
    bool ok = false;
    TasRewindDiag::EnterLocalSehProbe();
    if (!probe::Try([&]() {
        outDiffers = (std::memcmp(reinterpret_cast<const void*>(liveAddr), mirrorPtr, bytes) != 0);
        ok = true;
    })) {
        ok = false;
    }
    TasRewindDiag::LeaveLocalSehProbe();
    return ok;
}

bool IsReadableWritableSpan(std::uintptr_t base, std::size_t bytes, bool requireWrite) noexcept {
    if (!IsValidUserPtr(base) || bytes == 0U || bytes > kMaxSingleChunkBytes) return false;
    std::uintptr_t cur = base;
    const std::uintptr_t end = base + bytes;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0U || mbi.RegionSize == 0U) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) return false;
        const DWORD prot = mbi.Protect & 0xFFU;
        if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0U) return false;
        if (requireWrite &&
            prot != PAGE_READWRITE && prot != PAGE_WRITECOPY &&
            prot != PAGE_EXECUTE_READWRITE && prot != PAGE_EXECUTE_WRITECOPY) {
            return false;
        }
        const auto regEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regEnd <= cur) return false;
        cur = regEnd;
    }
    return true;
}

inline void AppendBytes(std::vector<std::uint8_t>& vec, const void* data, std::size_t bytes) {
    if (bytes == 0U) return;
    const std::size_t oldSz = vec.size();
    vec.resize(oldSz + bytes);
    std::memcpy(vec.data() + oldSz, data, bytes);
}

} // namespace

// ============================================================================
//  RewindVmBuffer
// ============================================================================

bool RewindVmBuffer::Allocate(std::size_t bytes) noexcept {
    Free();
    if (bytes == 0U || bytes > kMaxSingleChunkBytes) return false;
    void* mem = ::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) return false;
    ptr_  = static_cast<std::uint8_t*>(mem);
    size_ = bytes;
    return true;
}

void RewindVmBuffer::Free() noexcept {
    if (ptr_) {
        ::VirtualFree(ptr_, 0U, MEM_RELEASE);
        ptr_  = nullptr;
        size_ = 0U;
    }
}

// ============================================================================
//  TasRewindRing — Helpers
// ============================================================================

std::size_t TasRewindRing::ComputePackedRunSize(const TasRewindByteRun* runs, std::size_t count) noexcept {
    std::size_t total = 0U;
    if (!runs) return 0U;
    for (std::size_t i = 0U; i < count; ++i) {
        total += runs[i].length;
    }
    return total;
}

bool TasRewindRing::PackLiveDataBssRunsSEH(std::uintptr_t base,
                                           const TasRewindByteRun* runs,
                                           std::size_t count,
                                           std::uint8_t* dst,
                                           std::size_t dstSize) noexcept {
    if (!IsValidUserPtr(base) || !runs || count == 0U || !dst) return false;
    std::size_t off = 0U;
    for (std::size_t i = 0U; i < count; ++i) {
        if (runs[i].length == 0U) continue;
        if (off + runs[i].length > dstSize) return false;
        if (!SafeReadSpanSEH(dst + off, base + runs[i].offset, runs[i].length)) return false;
        off += runs[i].length;
    }
    return (off == dstSize);
}

bool TasRewindRing::UnpackMirrorDataBssRunsSEH(std::uintptr_t base,
                                               const TasRewindByteRun* runs,
                                               std::size_t count,
                                               const std::uint8_t* src,
                                               std::size_t srcSize) noexcept {
    if (!IsValidUserPtr(base) || !runs || count == 0U || !src) return false;
    std::size_t off = 0U;
    for (std::size_t i = 0U; i < count; ++i) {
        if (runs[i].length == 0U) continue;
        if (off + runs[i].length > srcSize) return false;
        if (!SafeWriteSpanSEH(base + runs[i].offset, src + off, runs[i].length)) return false;
        off += runs[i].length;
    }
    return (off == srcSize);
}

bool TasRewindRing::EnsureStagingCapacity(std::size_t pageCount) noexcept {
    if (pageCount == 0U) return true;
    // Reject >256 MB BEFORE touching `stagingPagesBuf_.Allocate()` so an oversized dirty spike
    // never destroys the already-committed pre-faulted staging buffer!
    if (pageCount > (kMaxSingleChunkBytes / kRewindPageSize)) return false;
    const std::size_t needBytes = pageCount * kRewindPageSize;
    if (stagingPagesBuf_.Size() < needBytes) {
        // Grow in 16 MB increments (capped at kMaxSingleChunkBytes = 256 MB) and keep committed
        // across keyframes so steady-state captures trigger ZERO kernel zero-page faults!
        constexpr std::size_t kGran = 16ULL * 1024ULL * 1024ULL;
        std::size_t allocBytes = ((needBytes + kGran - 1U) / kGran) * kGran;
        if (allocBytes < 32ULL * 1024ULL * 1024ULL) allocBytes = 32ULL * 1024ULL * 1024ULL;
        if (allocBytes > kMaxSingleChunkBytes) allocBytes = kMaxSingleChunkBytes;
        if (!stagingPagesBuf_.Allocate(allocBytes)) return false;
    }
    try {
        if (stagingAddrs_.size() < pageCount) stagingAddrs_.resize(pageCount);
        if (stagingValid_.size() < pageCount) stagingValid_.resize(pageCount);
    } catch (...) {
        return false;
    }
    return true;
}

void TasRewindRing::EnsureAsyncWorkerStarted() noexcept {
    if (compRunning_) return;
    try {
        compStop_    = false;
        compRunning_ = true;
        compThread_  = std::thread([this]() noexcept { AsyncCompressLoop(); });
    } catch (...) {
        compRunning_ = false;
    }
}

void TasRewindRing::RunCopyBatchLoop() noexcept {
    void* const* const srcAddrs   = copySrcAddrs_;
    const std::size_t  totalPages = copyTotalPages_;
    std::uint8_t* const  dstPages = stagingPagesBuf_.Data();
    std::uintptr_t* const dstAddr = stagingAddrs_.data();
    std::uint8_t* const   dstVal  = stagingValid_.data();

    for (;;) {
        const std::size_t k = copyNextIdx_.fetch_add(kCopyBatchPages, std::memory_order_relaxed);
        if (k >= totalPages) break;
        const std::size_t batchEnd = (k + kCopyBatchPages <= totalPages) ? (k + kCopyBatchPages) : totalPages;
        if (!CopyDirtyPageBatchSEH(dstPages + k * kRewindPageSize,
                                   dstAddr + k,
                                   dstVal + k,
                                   srcAddrs + k,
                                   batchEnd - k)) {
            for (std::size_t j = k; j < batchEnd; ++j) {
                const auto pg = reinterpret_cast<std::uintptr_t>(srcAddrs[j]) & ~0xFFFULL;
                if (IsValidUserPtr(pg)) {
                    if (SafeReadSpanSEH(dstPages + j * kRewindPageSize, pg, kRewindPageSize)) {
                        dstAddr[j] = pg;
                        dstVal[j]  = 1U;
                    } else {
                        dstAddr[j] = 0U;
                        dstVal[j]  = 0U;
                        copyReadFailCount_.fetch_add(1U, std::memory_order_relaxed);
                    }
                } else {
                    dstAddr[j] = 0U;
                    dstVal[j]  = 0U;
                }
            }
        }
    }
}

void TasRewindRing::CopyWorkerLoop() noexcept {
    std::uint64_t seenGen = 0ULL;
    for (;;) {
        while (copyGen_.load(std::memory_order_acquire) == seenGen) {
            if (copyStop_.load(std::memory_order_acquire)) {
                return;
            }
            ::WaitForSingleObject(static_cast<HANDLE>(copyStartEvt_), INFINITE);
        }
        if (copyStop_.load(std::memory_order_acquire)) {
            return;
        }
        seenGen = copyGen_.load(std::memory_order_acquire);
        RunCopyBatchLoop();
        copyDoneWorkers_.fetch_add(1U, std::memory_order_release);
    }
}

void TasRewindRing::EnsureCopyWorkersStarted() noexcept {
    if (copyWorkersRunning_) return;
    HANDLE evt = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!evt) return;
    copyStartEvt_ = static_cast<void*>(evt);
    copyStop_.store(false, std::memory_order_release);
    copyGen_.store(0ULL, std::memory_order_release);
    copyDoneWorkers_.store(0U, std::memory_order_release);

    std::uint32_t spawned = 0U;
    try {
        for (std::uint32_t i = 0U; i < kCopyWorkerCount; ++i) {
            copyThreads_[i] = std::thread([this]() noexcept { CopyWorkerLoop(); });
            ++spawned;
        }
        copyWorkersRunning_ = true;
    } catch (...) {
        copyStop_.store(true, std::memory_order_release);
        ::SetEvent(evt);
        for (std::uint32_t i = 0U; i < spawned; ++i) {
            if (copyThreads_[i].joinable()) copyThreads_[i].join();
        }
        ::CloseHandle(evt);
        copyStartEvt_       = nullptr;
        copyWorkersRunning_ = false;
    }
}

void TasRewindRing::StopCopyWorkers() noexcept {
    if (!copyWorkersRunning_) return;
    copyStop_.store(true, std::memory_order_release);
    if (copyStartEvt_) {
        ::SetEvent(static_cast<HANDLE>(copyStartEvt_));
    }
    for (std::uint32_t i = 0U; i < kCopyWorkerCount; ++i) {
        if (copyThreads_[i].joinable()) {
            copyThreads_[i].join();
        }
    }
    if (copyStartEvt_) {
        ::CloseHandle(static_cast<HANDLE>(copyStartEvt_));
        copyStartEvt_ = nullptr;
    }
    copyWorkersRunning_ = false;
    copyStop_.store(false, std::memory_order_release);
    copyGen_.store(0ULL, std::memory_order_release);
    copyNextIdx_.store(0U, std::memory_order_release);
    copyDoneWorkers_.store(0U, std::memory_order_release);
    copySrcAddrs_   = nullptr;
    copyTotalPages_ = 0U;
}

void TasRewindRing::AsyncCompressLoop() noexcept {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(compMx_);
            compCv_.wait(lk, [this]() noexcept { return compStop_ || compHasJob_; });
            if (compStop_ && !compHasJob_) {
                return;
            }
        }

        bool ok = true;
        try {
            compJob_.outLz4ChunkDelta.clear();
            compJob_.outLz4DataDelta.clear();
            compJob_.outRemoved.clear();
            compJob_.outAdded.clear();
            compJob_.outDirtyPages     = 0U;
            compJob_.outDataDirtyPages = 0U;
            compJob_.outMirrorBytes    = 0ULL;

            // Free any previously-evicted keyframes strictly OFF the Main Thread!
            compJob_.garbageToFree.clear();

            if (compJob_.stagedMode) {
                // Full off-thread Mirror update + dirty-page diff + LZ4 compression!
                // 1. Apply brand-new / resized chunks and archive any replaced old chunks
                std::vector<std::uintptr_t> newlyAddedBases;
                newlyAddedBases.reserve(compJob_.newChunks.size());
                for (auto& nc : compJob_.newChunks) {
                    auto it = mirrorChunks_.find(nc.liveBase);
                    if (it != mirrorChunks_.end()) {
                        RemovedChunkRec rem{};
                        rem.slot       = it->second.slot;
                        rem.liveBase   = it->second.liveBase;
                        rem.bytes      = it->second.bytes;
                        rem.writeWatch = it->second.writeWatch;
                        if (!it->second.shadow.Empty()) {
                            if (RewindCodecCompressFramed(it->second.shadow.Data(), it->second.bytes, rem.lz4Bytes)) {
                                compJob_.outRemoved.push_back(std::move(rem));
                            } else {
                                ok = false;
                            }
                        }
                        mirrorChunks_.erase(it);
                    }
                    MirrorChunk mc{};
                    mc.slot       = nc.slot;
                    mc.liveBase   = nc.liveBase;
                    mc.bytes      = nc.bytes;
                    mc.writeWatch = nc.writeWatch;
                    mc.shadow     = std::move(nc.raw);
                    compJob_.outAdded.push_back(AddedChunkRec{ nc.slot, nc.liveBase, nc.bytes });
                    newlyAddedBases.push_back(nc.liveBase);
                    mirrorChunks_.emplace(nc.liveBase, std::move(mc));
                }
                compJob_.newChunks.clear();
                std::sort(newlyAddedBases.begin(), newlyAddedBases.end());

                // 2. Archive & remove any Mirror chunks that disappeared since previous keyframe
                std::sort(compJob_.liveChunkBases.begin(), compJob_.liveChunkBases.end());
                for (auto it = mirrorChunks_.begin(); it != mirrorChunks_.end(); ) {
                    if (!std::binary_search(compJob_.liveChunkBases.begin(), compJob_.liveChunkBases.end(), it->first)) {
                        RemovedChunkRec rem{};
                        rem.slot       = it->second.slot;
                        rem.liveBase   = it->second.liveBase;
                        rem.bytes      = it->second.bytes;
                        rem.writeWatch = it->second.writeWatch;
                        if (!it->second.shadow.Empty()) {
                            if (RewindCodecCompressFramed(it->second.shadow.Data(), it->second.bytes, rem.lz4Bytes)) {
                                compJob_.outRemoved.push_back(std::move(rem));
                            } else {
                                ok = false;
                            }
                        }
                        it = mirrorChunks_.erase(it);
                    } else {
                        ++it;
                    }
                }

                // 3. Build sorted flat table of Mirror chunks for O(1) MRU / O(log C) lookup
                struct ChunkRef {
                    std::uintptr_t base;
                    std::uintptr_t end;
                    MirrorChunk*   mc;
                    bool           isNew;
                };
                std::vector<ChunkRef> table;
                table.reserve(mirrorChunks_.size());
                std::uint64_t mirBytes = dataBssMirror_.Size();
                for (auto& kv : mirrorChunks_) {
                    mirBytes += kv.second.shadow.Size();
                    const bool isNew = !newlyAddedBases.empty() &&
                                       std::binary_search(newlyAddedBases.begin(), newlyAddedBases.end(), kv.first);
                    table.push_back(ChunkRef{ kv.second.liveBase, kv.second.liveBase + kv.second.bytes, &kv.second, isNew });
                }
                std::sort(table.begin(), table.end(),
                          [](const ChunkRef& a, const ChunkRef& b) noexcept { return a.base < b.base; });
                compJob_.outMirrorBytes = mirBytes;

                // 4. Diff staged dirty pages against Mirror (using persistent pre-faulted scratch!)
                workerChunkDeltaScratch_.clear();
                const std::size_t needDelta = compJob_.stagedPageCount * (kRewindPageSize + sizeof(DeltaPageRecHdr));
                if (workerChunkDeltaScratch_.capacity() < needDelta) {
                    workerChunkDeltaScratch_.reserve(needDelta);
                }
                const ChunkRef* mru = nullptr;
                for (std::size_t k = 0U; k < compJob_.stagedPageCount; ++k) {
                    if (!stagingValid_[k]) continue;
                    const std::uintptr_t pgAddr = stagingAddrs_[k];
                    const ChunkRef* hit = mru;
                    if (!hit || pgAddr < hit->base || pgAddr >= hit->end) {
                        hit = nullptr;
                        auto it = std::upper_bound(table.begin(), table.end(), pgAddr,
                                                   [](std::uintptr_t val, const ChunkRef& r) noexcept { return val < r.base; });
                        if (it != table.begin()) {
                            --it;
                            if (pgAddr >= it->base && pgAddr < it->end) {
                                hit = &(*it);
                                mru = hit;
                            }
                        }
                    }
                    if (!hit || hit->isNew) continue;
                    const std::size_t pageOff = static_cast<std::size_t>(pgAddr - hit->base);
                    if (pageOff + kRewindPageSize > hit->mc->bytes) continue;

                    const std::uint8_t* stagedPtr = stagingPagesBuf_.Data() + k * kRewindPageSize;
                    std::uint8_t*       mirrorPtr = hit->mc->shadow.Data() + pageOff;
                    if (std::memcmp(stagedPtr, mirrorPtr, kRewindPageSize) != 0) {
                        DeltaPageRecHdr hdr{};
                        hdr.liveBase   = static_cast<std::uint64_t>(hit->base);
                        hdr.pageOffset = static_cast<std::uint32_t>(pageOff);
                        hdr.pageLen    = static_cast<std::uint32_t>(kRewindPageSize);
                        AppendBytes(workerChunkDeltaScratch_, &hdr, sizeof(hdr));
                        AppendBytes(workerChunkDeltaScratch_, mirrorPtr, kRewindPageSize);
                        std::memcpy(mirrorPtr, stagedPtr, kRewindPageSize);
                        ++compJob_.outDirtyPages;
                    }
                }

                // 5. Diff staged `.data/.bss` snapshot against `dataBssMirror_`
                workerDataDeltaScratch_.clear();
                if (compJob_.hasDataBssSnapshot &&
                    compJob_.dataBssPackedSize > 0U &&
                    compJob_.dataBssPackedSize == dataBssPackedSize_ &&
                    !dataBssMirror_.Empty()) {
                    const std::size_t packedSz = compJob_.dataBssPackedSize;
                    for (std::size_t off = 0U; off < packedSz; off += kRewindPageSize) {
                        const std::size_t len = (off + kRewindPageSize <= packedSz) ? kRewindPageSize : (packedSz - off);
                        if (std::memcmp(liveDataBssScratch_.data() + off, dataBssMirror_.Data() + off, len) != 0) {
                            DataDeltaRecHdr hdr{};
                            hdr.packedOffset = static_cast<std::uint32_t>(off);
                            hdr.len          = static_cast<std::uint32_t>(len);
                            AppendBytes(workerDataDeltaScratch_, &hdr, sizeof(hdr));
                            AppendBytes(workerDataDeltaScratch_, dataBssMirror_.Data() + off, len);
                            std::memcpy(dataBssMirror_.Data() + off, liveDataBssScratch_.data() + off, len);
                            ++compJob_.outDataDirtyPages;
                        }
                    }
                }

                // 6. LZ4-compress reverse deltas (keep scratch capacity allocated — NO shrink_to_fit!)
#if defined(TAS_UNIT_TESTS)
                if (testInjectCompressFail_) {
                    testInjectCompressFail_ = false;
                    ok = false;
                }
#endif
                if (ok && !workerChunkDeltaScratch_.empty()) {
                    if (!RewindCodecCompressFramed(workerChunkDeltaScratch_.data(),
                                                   workerChunkDeltaScratch_.size(),
                                                   compJob_.outLz4ChunkDelta)) {
                        ok = false;
                    }
                }
                if (ok && !workerDataDeltaScratch_.empty()) {
                    if (!RewindCodecCompressFramed(workerDataDeltaScratch_.data(),
                                                   workerDataDeltaScratch_.size(),
                                                   compJob_.outLz4DataDelta)) {
                        ok = false;
                    }
                }
                workerChunkDeltaScratch_.clear();
                workerDataDeltaScratch_.clear();
            } else {
                // Legacy pre-diffed async LZ4 compression path
#if defined(TAS_UNIT_TESTS)
                if (testInjectCompressFail_) {
                    testInjectCompressFail_ = false;
                    ok = false;
                }
#endif
                if (ok && !compJob_.rawChunkDelta.empty()) {
                    if (!RewindCodecCompressFramed(compJob_.rawChunkDelta.data(),
                                                   compJob_.rawChunkDelta.size(),
                                                   compJob_.outLz4ChunkDelta)) {
                        ok = false;
                    }
                }
                if (ok && !compJob_.rawDataDelta.empty()) {
                    if (!RewindCodecCompressFramed(compJob_.rawDataDelta.data(),
                                                   compJob_.rawDataDelta.size(),
                                                   compJob_.outLz4DataDelta)) {
                        ok = false;
                    }
                }
                if (ok && !compJob_.rawRemoved.empty()) {
                    compJob_.outRemoved.reserve(compJob_.rawRemoved.size());
                    for (const auto& rr : compJob_.rawRemoved) {
                        RemovedChunkRec rec{};
                        rec.slot       = rr.slot;
                        rec.liveBase   = rr.liveBase;
                        rec.bytes      = rr.bytes;
                        rec.writeWatch = rr.writeWatch;
                        if (!rr.raw.Empty()) {
                            if (RewindCodecCompressFramed(rr.raw.Data(), rr.bytes, rec.lz4Bytes)) {
                                compJob_.outRemoved.push_back(std::move(rec));
                            } else {
                                ok = false;
                                break;
                            }
                        }
                    }
                }
                compJob_.rawChunkDelta.clear();
                compJob_.rawDataDelta.clear();
                compJob_.rawRemoved.clear();
            }
        } catch (...) {
            ok = false;
        }
        compJob_.ok = ok;

        {
            std::lock_guard<std::mutex> lk(compMx_);
            compHasJob_ = false;
            compDone_   = true;
            compDoneAtomic_.store(true, std::memory_order_release);
        }
        compCv_.notify_all();
    }
}

std::uint32_t TasRewindRing::FlushPendingCompression(bool enforceBudget) noexcept {
    {
        std::unique_lock<std::mutex> lk(compMx_);
        if (!compHasJob_ && !compDone_) return 0U;
        compCv_.wait(lk, [this]() noexcept { return !compHasJob_; });
    }
    if (!compDone_) return 0U;

    std::uint32_t evicted = 0U;
    bool compressFailed = false;
    if (!keyframes_.empty() && keyframes_.back().frame == compJob_.targetFrame) {
        if (compJob_.ok) {
            Keyframe& kf = keyframes_.back();
            kf.lz4ChunkReverseDelta = std::move(compJob_.outLz4ChunkDelta);
            kf.lz4DataReverseDelta  = std::move(compJob_.outLz4DataDelta);
            kf.removedChunks        = std::move(compJob_.outRemoved);
            if (compJob_.stagedMode) {
                kf.addedChunks = std::move(compJob_.outAdded);
                mirrorBytes_   = compJob_.outMirrorBytes;
                mirrorChunkCount_.store(static_cast<std::uint32_t>(mirrorChunks_.size()), std::memory_order_release);
            }

            std::size_t approx = kf.lz4ChunkReverseDelta.size() + kf.lz4DataReverseDelta.size() +
                                 kf.addedChunks.size() * sizeof(AddedChunkRec) +
                                 kf.ext.ApproxBytes();
            for (const auto& r : kf.removedChunks) {
                approx += sizeof(RemovedChunkRec) + r.lz4Bytes.size();
            }
            kf.approxBytes = approx;
            if (compJob_.stagedMode) {
                std::uint64_t ringB = 0ULL;
                for (const auto& k : keyframes_) ringB += k.approxBytes;
                deltaRingBytes_ = ringB;
            } else {
                RecomputeByteCounters();
            }
            if (enforceBudget) {
                evicted = EnforceBudget(/*minKeep=*/1U, /*deferFree=*/false);
            }
            if (keyframes_.size() == 1U) {
                StripOldestReverseDeltas();
            }
        } else {
            // Mirror was already mutated in-place to T_k before compression failed!
            // Popping back to T_{k-1} would leave Mirror == T_k while keyframes_.back() == T_{k-1}.
            // Clear the ring cleanly instead of corrupting future restores!
            compressFailed = true;
        }
    }
    compJob_.targetFrame       = kTasRewindSlotEmpty;
    compJob_.stagedMode        = false;
    compJob_.stagedPageCount   = 0U;
    compJob_.ok                = false;
    compJob_.liveChunkBases.clear();
    compJob_.newChunks.clear();
    compJob_.outAdded.clear();
    compJob_.outRemoved.clear();
    compJob_.outLz4ChunkDelta.clear();
    compJob_.outLz4DataDelta.clear();
    compDone_ = false;
    compDoneAtomic_.store(false, std::memory_order_release);
    if (compressFailed) {
        ClearRing();
        return 0U;
    }
    return evicted;
}

void TasRewindRing::StopAsyncWorker() noexcept {
    (void)FlushPendingCompression();
    StopCopyWorkers();
    if (!compRunning_) return;
    {
        std::lock_guard<std::mutex> lk(compMx_);
        compStop_ = true;
    }
    compCv_.notify_all();
    if (compThread_.joinable()) {
        compThread_.join();
    }
    compRunning_ = false;
    compStop_    = false;
    compHasJob_  = false;
    compDone_    = false;
    compDoneAtomic_.store(false, std::memory_order_release);
    compJob_     = PendingCompressJob{};
}

std::uint32_t TasRewindRing::SetRamBudgetMb(std::uint32_t budgetMb) noexcept {
    (void)FlushPendingCompression(/*enforceBudget=*/false);
    ramBudgetMb_ = ClampRewindBudgetMb(budgetMb);
    return EnforceBudget(/*minKeep=*/1U, /*deferFree=*/false);
}

void TasRewindRing::ClearRing() noexcept {
    (void)FlushPendingCompression(/*enforceBudget=*/false);
    keyframes_.clear();
    deferredFreeQueue_.clear();
    mirrorChunks_.clear();
    mirrorChunkCount_.store(0U, std::memory_order_release);
    dataBssMirror_.Free();
    stagingPagesBuf_.Free();
    stagingAddrs_.clear();
    stagingValid_.clear();
    workerChunkDeltaScratch_.clear();
    workerChunkDeltaScratch_.shrink_to_fit();
    workerDataDeltaScratch_.clear();
    workerDataDeltaScratch_.shrink_to_fit();
    dataBssPackedSize_      = 0U;
    mirrorDetachedFromLive_ = false;
    ++ringClearGen_;
    RecomputeByteCounters();
}

void TasRewindRing::ClearSlots() noexcept {
    for (auto& s : slots_) {
        s = SavestateSlot{};
    }
    // Recompute ONLY slotsBytes_ so ClearSlots() never touches mirrorChunks_
    // even if a staged async worker is active.
    RecomputeSlotBytesOnly();
}

std::uint32_t TasRewindRing::InvalidateSlotsAfter(std::uint32_t frame) noexcept {
    std::uint32_t dropped = 0U;
    for (auto& s : slots_) {
        if (s.valid && s.frame > frame) {
            s = SavestateSlot{};
            ++dropped;
        }
    }
    if (dropped > 0U) {
        RecomputeSlotBytesOnly();
    }
    return dropped;
}

void TasRewindRing::ClearAll() noexcept {
    ClearRing();
    ClearSlots();
}

void TasRewindRing::RecomputeSlotBytesOnly() noexcept {
    std::uint64_t sl = 0ULL;
    for (const auto& s : slots_) {
        if (s.valid) sl += s.approxBytes;
    }
    slotsBytes_ = sl;
}

void TasRewindRing::RecomputeByteCounters() noexcept {
    std::uint64_t mir = dataBssMirror_.Size();
    for (const auto& kv : mirrorChunks_) {
        mir += kv.second.shadow.Size();
    }
    mirrorChunkCount_.store(static_cast<std::uint32_t>(mirrorChunks_.size()), std::memory_order_release);
    std::uint64_t ring = 0ULL;
    for (const auto& kf : keyframes_) {
        ring += kf.approxBytes;
    }
    std::uint64_t sl = 0ULL;
    for (const auto& s : slots_) {
        if (s.valid) sl += s.approxBytes;
    }
    mirrorBytes_    = mir;
    deltaRingBytes_ = ring;
    slotsBytes_     = sl;
}

void TasRewindRing::StripOldestReverseDeltas() noexcept {
    if (keyframes_.empty()) return;
    auto& oldest = keyframes_.front();
    if (oldest.lz4ChunkReverseDelta.empty() &&
        oldest.lz4DataReverseDelta.empty() &&
        oldest.addedChunks.empty() &&
        oldest.removedChunks.empty()) {
        return;
    }
    const std::size_t oldApprox = oldest.approxBytes;
    oldest.lz4ChunkReverseDelta.clear();
    oldest.lz4ChunkReverseDelta.shrink_to_fit();
    oldest.lz4DataReverseDelta.clear();
    oldest.lz4DataReverseDelta.shrink_to_fit();
    oldest.addedChunks.clear();
    oldest.addedChunks.shrink_to_fit();
    oldest.removedChunks.clear();
    oldest.removedChunks.shrink_to_fit();
    oldest.approxBytes = oldest.ext.ApproxBytes();
    if (deltaRingBytes_ >= oldApprox) deltaRingBytes_ -= oldApprox;
    else deltaRingBytes_ = 0ULL;
    deltaRingBytes_ += oldest.approxBytes;
}

std::uint32_t TasRewindRing::EnforceBudget(std::size_t minKeep, bool deferFree) noexcept {
    if (minKeep < 1U) minKeep = 1U;
    std::uint64_t budgetBytes = static_cast<std::uint64_t>(ramBudgetMb_) * 1024ULL * 1024ULL;
#if defined(TAS_UNIT_TESTS)
    if (testBudgetBytesOverride_ > 0ULL) {
        budgetBytes = testBudgetBytesOverride_;
    }
#endif
    std::uint32_t evicted = 0U;
    // Always retain at least `minKeep` keyframes (`>= 2` while an async job is uncommitted;
    // `>= 1` once committed). Only defer frees onto `deferredFreeQueue_` when called right
    // before dispatching an async job that drains `deferredFreeQueue_` off-thread.
    while (keyframes_.size() > minKeep && (mirrorBytes_ + deltaRingBytes_ + slotsBytes_) > budgetBytes) {
        const std::size_t dropBytes = keyframes_.front().approxBytes;
        if (deferFree && compRunning_) {
            deferredFreeQueue_.push_back(std::move(keyframes_.front()));
        }
        keyframes_.pop_front();
        if (deltaRingBytes_ >= dropBytes) deltaRingBytes_ -= dropBytes;
        else deltaRingBytes_ = 0ULL;
        ++evicted;
    }
    if (evicted > 0U) {
        // The oldest keyframe never needs its own reverse-delta (nothing older exists to roll back to).
        StripOldestReverseDeltas();
    }
    return evicted;
}

std::uint32_t TasRewindRing::EvictOldestKeyframes(std::uint32_t maxToEvict, std::uint32_t minKeep) noexcept {
    if (maxToEvict == 0U) return 0U;
    if (minKeep < 1U) minKeep = 1U;
    (void)FlushPendingCompression(/*enforceBudget=*/false);
    std::uint32_t evicted = 0U;
    while (evicted < maxToEvict && keyframes_.size() > static_cast<std::size_t>(minKeep)) {
        const std::size_t dropBytes = keyframes_.front().approxBytes;
        keyframes_.pop_front();
        if (deltaRingBytes_ >= dropBytes) deltaRingBytes_ -= dropBytes;
        else deltaRingBytes_ = 0ULL;
        ++evicted;
    }
    if (evicted > 0U) {
        StripOldestReverseDeltas();
    }
    return evicted;
}

// ============================================================================
//  CaptureKeyframe — Mirror + MEM_WRITE_WATCH Incremental Reverse-Delta
// ============================================================================

TasRewindCaptureResult TasRewindRing::CaptureKeyframe(
    std::uint32_t                        frame,
    const TasRewindLiveChunkDesc*        liveChunks,
    std::size_t                          liveChunkCount,
    void* const*                         dirtyPageAddrs,
    std::size_t                          dirtyPageCount,
    bool                                 dirtyListValid,
    std::uintptr_t                       dataBssBase,
    const TasRewindByteRun*              dataRuns,
    std::size_t                          dataRunCount,
    TasRewindExternalState&&             extState,
    bool                                 verifyWriteWatch,
    bool                                 asyncCompress) noexcept {
    TasRewindCaptureResult res{};
    try {
        res.evictedCount += FlushPendingCompression();

        // If Mirror was detached by an Edit-Invalidation or frame went backwards without restore,
        // start a clean baseline from the live state.
        if (mirrorDetachedFromLive_ || (!keyframes_.empty() && frame <= keyframes_.back().frame)) {
            ClearRing();
        }

        const bool isBaseline = keyframes_.empty();
        res.wasBaseline = isBaseline;

        Keyframe kf{};
        kf.frame = frame;
        kf.ext   = std::move(extState);

        // 1. First keyframe: populate Mirror completely (zero reverse delta needed) — FAIL-CLOSED (S9)
        if (isBaseline) {
            mirrorChunks_.clear();
            for (std::size_t i = 0U; i < liveChunkCount; ++i) {
                const auto& lc = liveChunks[i];
                if (!IsReadableWritableSpan(lc.liveBase, lc.bytes, false)) {
                    ClearRing();
                    return res;
                }
                MirrorChunk mc{};
                mc.slot       = lc.slot;
                mc.liveBase   = lc.liveBase;
                mc.bytes      = lc.bytes;
                mc.writeWatch = lc.writeWatch;
                if (!mc.shadow.Allocate(lc.bytes) ||
                    !SafeReadSpanSEH(mc.shadow.Data(), lc.liveBase, lc.bytes)) {
                    ClearRing();
                    return res;
                }
                mirrorChunks_.emplace(lc.liveBase, std::move(mc));
            }

            const std::size_t packedSz = ComputePackedRunSize(dataRuns, dataRunCount);
            dataBssMirror_.Free();
            dataBssPackedSize_ = 0U;
            if (packedSz > 0U) {
                if (!IsValidUserPtr(dataBssBase) ||
                    !dataBssMirror_.Allocate(packedSz) ||
                    !PackLiveDataBssRunsSEH(dataBssBase, dataRuns, dataRunCount, dataBssMirror_.Data(), packedSz)) {
                    ClearRing();
                    return res;
                }
                dataBssPackedSize_ = packedSz;
            }

            kf.approxBytes = kf.ext.ApproxBytes();
            keyframes_.push_back(std::move(kf));
            RecomputeByteCounters();
            res.ok              = true;
            res.newMinProtected = MinProtectedFrame();
            return res;
        }

        // 2. FAST ZERO-STUTTER STAGED ASYNC PATH (Main Thread ONLY copies raw dirty pages
        //    into pre-faulted stagingPagesBuf_ + packs .data/.bss, offloading 100% of Mirror
        //    diff/update, chunk removal, LZ4 compression & evicted-keyframe free to worker!)
        if (asyncCompress && dirtyListValid && !verifyWriteWatch) {
            bool canStage = true;
            for (std::size_t i = 0U; i < liveChunkCount; ++i) {
                const auto& lc = liveChunks[i];
                if ((lc.liveBase & 0xFFFULL) != 0ULL || (lc.bytes & 0xFFFULL) != 0ULL || lc.bytes < kRewindPageSize) {
                    canStage = false;
                    break;
                }
                auto it = mirrorChunks_.find(lc.liveBase);
                if (it != mirrorChunks_.end() && it->second.bytes == lc.bytes && !lc.writeWatch) {
                    canStage = false;
                    break;
                }
            }
            if (canStage) {
                EnsureAsyncWorkerStarted();
                if (compRunning_ && EnsureStagingCapacity(dirtyPageCount)) {
                    // A. Collect live chunk bases + snapshot ONLY newly-appeared / resized chunks (FAIL-CLOSED, S9)
                    //    Also refresh `mc.writeWatch` on existing Mirror chunks (S5) while worker is idle.
                    compJob_.liveChunkBases.clear();
                    compJob_.liveChunkBases.reserve(liveChunkCount);
                    compJob_.newChunks.clear();
                    bool stageSnapOk = true;
                    for (std::size_t i = 0U; i < liveChunkCount; ++i) {
                        const auto& lc = liveChunks[i];
                        auto it = mirrorChunks_.find(lc.liveBase);
                        const bool existingSame = (it != mirrorChunks_.end() && it->second.bytes == lc.bytes);
                        if (!existingSame) {
                            if (!IsReadableWritableSpan(lc.liveBase, lc.bytes, false)) {
                                stageSnapOk = false;
                                break;
                            }
                            PendingNewChunk nc{};
                            nc.slot       = lc.slot;
                            nc.liveBase   = lc.liveBase;
                            nc.bytes      = lc.bytes;
                            nc.writeWatch = lc.writeWatch;
                            if (!nc.raw.Allocate(lc.bytes) ||
                                !SafeReadSpanSEH(nc.raw.Data(), lc.liveBase, lc.bytes)) {
                                stageSnapOk = false;
                                break;
                            }
                            compJob_.liveChunkBases.push_back(lc.liveBase);
                            compJob_.newChunks.push_back(std::move(nc));
                        } else {
                            it->second.writeWatch = lc.writeWatch;
                            compJob_.liveChunkBases.push_back(lc.liveBase);
                        }
                    }
                    if (!stageSnapOk) {
                        compJob_.liveChunkBases.clear();
                        compJob_.newChunks.clear();
                        return res;
                    }

                    // B. Parallel 4-thread (3 helpers + Main Thread) 64-page SEH-batched memcpy of live
                    //    dirty pages into pre-faulted stagingPagesBuf_ (falls back to single-thread below
                    //    kCopyParallelThreshold so small dirty sets pay zero wakeup overhead!).
                    copySrcAddrs_   = dirtyPageAddrs;
                    copyTotalPages_ = dirtyPageCount;
                    copyNextIdx_.store(0U, std::memory_order_relaxed);
                    copyReadFailCount_.store(0U, std::memory_order_relaxed);
                    if (dirtyPageCount >= kCopyParallelThreshold) {
                        EnsureCopyWorkersStarted();
                    }
                    if (dirtyPageCount >= kCopyParallelThreshold && copyWorkersRunning_ && copyStartEvt_) {
                        copyDoneWorkers_.store(0U, std::memory_order_relaxed);
                        const std::uint64_t nextGen = copyGen_.load(std::memory_order_relaxed) + 1ULL;
                        copyGen_.store(nextGen, std::memory_order_release);
                        ::SetEvent(static_cast<HANDLE>(copyStartEvt_));

                        RunCopyBatchLoop();

                        std::uint32_t spin = 0U;
                        while (copyDoneWorkers_.load(std::memory_order_acquire) < kCopyWorkerCount) {
                            if ((++spin & 0xFFU) == 0U) {
                                ::SwitchToThread();
                            } else {
                                _mm_pause();
                            }
                        }
                        ::ResetEvent(static_cast<HANDLE>(copyStartEvt_));
                    } else if (dirtyPageCount > 0U) {
                        RunCopyBatchLoop();
                    }
                    copySrcAddrs_   = nullptr;
                    copyTotalPages_ = 0U;

                    if (copyReadFailCount_.load(std::memory_order_acquire) > 0U) {
                        compJob_.liveChunkBases.clear();
                        compJob_.newChunks.clear();
                        return res;
                    }

                    // C. Pack `.data/.bss` runs into pre-faulted scratch (FAIL-CLOSED if Mirror expects .data/.bss, S9)
                    const std::size_t packedSz = ComputePackedRunSize(dataRuns, dataRunCount);
                    bool gotDataSnap = false;
                    if (dataBssPackedSize_ > 0U) {
                        if (packedSz != dataBssPackedSize_ || dataBssMirror_.Empty() || !IsValidUserPtr(dataBssBase)) {
                            compJob_.liveChunkBases.clear();
                            compJob_.newChunks.clear();
                            return res;
                        }
                        if (liveDataBssScratch_.size() < packedSz) {
                            liveDataBssScratch_.resize(packedSz);
                        }
                        gotDataSnap = PackLiveDataBssRunsSEH(dataBssBase, dataRuns, dataRunCount, liveDataBssScratch_.data(), packedSz);
                        if (!gotDataSnap) {
                            compJob_.liveChunkBases.clear();
                            compJob_.newChunks.clear();
                            return res;
                        }
                    }

                    // D. Push keyframe slot on Main Thread & immediately wake background worker!
                    //    S9: Defer budget eviction strictly to `FlushPendingCompression` using real LZ4 sizes
                    //    (never evict prematurely using a 4:1 pre-LZ4 guess!).
                    kf.approxBytes       = kf.ext.ApproxBytes();
                    res.dirtyPagesStored = static_cast<std::uint32_t>(dirtyPageCount);
                    res.compressedBytes  = 0U;
                    keyframes_.push_back(std::move(kf));
                    deltaRingBytes_     += keyframes_.back().approxBytes;
                    res.newMinProtected  = MinProtectedFrame();

                    {
                        std::lock_guard<std::mutex> lk(compMx_);
                        compJob_.targetFrame        = frame;
                        compJob_.stagedMode         = true;
                        compJob_.stagedPageCount    = dirtyPageCount;
                        compJob_.dataBssPackedSize  = packedSz;
                        compJob_.hasDataBssSnapshot = gotDataSnap;
                        compJob_.garbageToFree      = std::move(deferredFreeQueue_);
                        deferredFreeQueue_.clear();
                        compHasJob_                 = true;
                        compDone_                   = false;
                        compDoneAtomic_.store(false, std::memory_order_release);
                    }
                    compCv_.notify_one();
                    res.ok = true;
                    return res;
                }
            }
        }

        // 2b. Synchronous / non-staged incremental keyframe path (unit tests, non-WW chunks, or WW overflow)
        // Reuse persistent scratch buffer for O(log D) per-chunk lookup when write-watch is valid.
        auto& sortedDirty = sortedDirtyScratch_;
        sortedDirty.clear();
        if (dirtyListValid && dirtyPageAddrs && dirtyPageCount > 0U) {
            sortedDirty.reserve(dirtyPageCount);
            for (std::size_t i = 0U; i < dirtyPageCount; ++i) {
                if (dirtyPageAddrs[i]) {
                    sortedDirty.push_back(reinterpret_cast<std::uintptr_t>(dirtyPageAddrs[i]) & ~0xFFFULL);
                }
            }
            std::sort(sortedDirty.begin(), sortedDirty.end());
            sortedDirty.erase(std::unique(sortedDirty.begin(), sortedDirty.end()), sortedDirty.end());
        }

        // Track which existing mirror chunks are still present
        std::unordered_map<std::uintptr_t, bool> seenLive;
        seenLive.reserve(liveChunkCount + 16U);

        std::vector<std::uint8_t> rawChunkDelta;
        const std::size_t reservePages = (dirtyListValid && !sortedDirty.empty())
                                             ? ((sortedDirty.size() < 16384U) ? sortedDirty.size() : 16384U)
                                             : 64U;
        rawChunkDelta.reserve(reservePages * (kRewindPageSize + sizeof(DeltaPageRecHdr)));
        std::vector<PendingRawRemoved> pendingRemoved;

        for (std::size_t i = 0U; i < liveChunkCount; ++i) {
            const auto& lc = liveChunks[i];
            auto it = mirrorChunks_.find(lc.liveBase);
            const bool existingSame = (it != mirrorChunks_.end() && it->second.bytes == lc.bytes);
            if (!(existingSame && dirtyListValid && lc.writeWatch)) {
                if (!IsReadableWritableSpan(lc.liveBase, lc.bytes, false)) {
                    ClearRing();
                    return res;
                }
            }
            seenLive[lc.liveBase] = true;

            if (!existingSame) {
                // If an old chunk at same base changed size, archive old bytes as removed first
                if (it != mirrorChunks_.end()) {
                    if (asyncCompress) {
                        PendingRawRemoved rr{};
                        rr.slot       = it->second.slot;
                        rr.liveBase   = it->second.liveBase;
                        rr.bytes      = it->second.bytes;
                        rr.writeWatch = it->second.writeWatch;
                        rr.raw        = std::move(it->second.shadow);
                        pendingRemoved.push_back(std::move(rr));
                    } else {
                        RemovedChunkRec rem{};
                        rem.slot       = it->second.slot;
                        rem.liveBase   = it->second.liveBase;
                        rem.bytes      = it->second.bytes;
                        rem.writeWatch = it->second.writeWatch;
                        if (RewindCodecCompressFramed(it->second.shadow.Data(), it->second.bytes, rem.lz4Bytes)) {
                            kf.removedChunks.push_back(std::move(rem));
                        } else {
                            ClearRing();
                            return res;
                        }
                    }
                    mirrorChunks_.erase(it);
                }

                // Brand-new chunk appeared since previous keyframe (FAIL-CLOSED, S9)
                MirrorChunk mc{};
                mc.slot       = lc.slot;
                mc.liveBase   = lc.liveBase;
                mc.bytes      = lc.bytes;
                mc.writeWatch = lc.writeWatch;
                if (!mc.shadow.Allocate(lc.bytes) ||
                    !SafeReadSpanSEH(mc.shadow.Data(), lc.liveBase, lc.bytes)) {
                    ClearRing();
                    return res;
                }
                kf.addedChunks.push_back(AddedChunkRec{ lc.slot, lc.liveBase, lc.bytes });
                mirrorChunks_.emplace(lc.liveBase, std::move(mc));
                continue;
            }

            MirrorChunk& mc = it->second;
            mc.writeWatch = lc.writeWatch;
            const std::uintptr_t chunkEnd = lc.liveBase + lc.bytes;

            bool chunkReadFailed = false;
            auto recordDirtyPage = [&](std::size_t pageOff, std::size_t pageLen) {
                bool differs = false;
                if (!SafeMemcmpSEH(lc.liveBase + pageOff, mc.shadow.Data() + pageOff, pageLen, differs)) {
                    chunkReadFailed = true;
                    return;
                }
                if (!differs) return;
                DeltaPageRecHdr hdr{};
                hdr.liveBase   = static_cast<std::uint64_t>(lc.liveBase);
                hdr.pageOffset = static_cast<std::uint32_t>(pageOff);
                hdr.pageLen    = static_cast<std::uint32_t>(pageLen);
                AppendBytes(rawChunkDelta, &hdr, sizeof(hdr));
                // Reverse-delta stores PREVIOUS Mirror bytes!
                AppendBytes(rawChunkDelta, mc.shadow.Data() + pageOff, pageLen);
                // Advance Mirror to current live bytes!
                if (!SafeReadSpanSEH(mc.shadow.Data() + pageOff, lc.liveBase + pageOff, pageLen)) {
                    chunkReadFailed = true;
                    return;
                }
                ++res.dirtyPagesStored;
            };

            if (dirtyListValid && lc.writeWatch) {
                // O(log D) range lookup into sorted dirty pages for this chunk
                const std::uintptr_t alignedStart = lc.liveBase & ~0xFFFULL;
                auto dIt = std::lower_bound(sortedDirty.begin(), sortedDirty.end(), alignedStart);
                while (dIt != sortedDirty.end() && *dIt < chunkEnd && !chunkReadFailed) {
                    const std::uintptr_t pgAddr = *dIt;
                    const std::uintptr_t lo = (pgAddr > lc.liveBase) ? pgAddr : lc.liveBase;
                    const std::uintptr_t hi = ((pgAddr + kRewindPageSize) < chunkEnd) ? (pgAddr + kRewindPageSize) : chunkEnd;
                    if (hi > lo) {
                        recordDirtyPage(static_cast<std::size_t>(lo - lc.liveBase), static_cast<std::size_t>(hi - lo));
                    }
                    ++dIt;
                }
                if (verifyWriteWatch && !chunkReadFailed) {
                    for (std::size_t off = 0U; off < lc.bytes && !chunkReadFailed; off += kRewindPageSize) {
                        const std::size_t len = (off + kRewindPageSize <= lc.bytes) ? kRewindPageSize : (lc.bytes - off);
                        bool differs = false;
                        if (!SafeMemcmpSEH(lc.liveBase + off, mc.shadow.Data() + off, len, differs)) {
                            chunkReadFailed = true;
                            break;
                        }
                        if (differs) {
                            if (res.wwMissedPages == 0U) {
                                res.wwMissedFirstSlot = lc.slot;
                                res.wwMissedFirstBase = lc.liveBase + off;
                            }
                            ++res.wwMissedPages;
                            recordDirtyPage(off, len);
                        }
                    }
                }
            } else {
                // Full page-by-page memcmp scan (overflow or non-write-watched chunk)
                for (std::size_t off = 0U; off < lc.bytes && !chunkReadFailed; off += kRewindPageSize) {
                    const std::size_t len = (off + kRewindPageSize <= lc.bytes) ? kRewindPageSize : (lc.bytes - off);
                    recordDirtyPage(off, len);
                }
            }
            if (chunkReadFailed) {
                ClearRing();
                return res;
            }
        }

        // Archive & remove any Mirror chunks that disappeared since previous keyframe
        for (auto it = mirrorChunks_.begin(); it != mirrorChunks_.end(); ) {
            if (seenLive.find(it->first) == seenLive.end()) {
                if (asyncCompress) {
                    PendingRawRemoved rr{};
                    rr.slot       = it->second.slot;
                    rr.liveBase   = it->second.liveBase;
                    rr.bytes      = it->second.bytes;
                    rr.writeWatch = it->second.writeWatch;
                    rr.raw        = std::move(it->second.shadow);
                    pendingRemoved.push_back(std::move(rr));
                } else {
                    RemovedChunkRec rem{};
                    rem.slot       = it->second.slot;
                    rem.liveBase   = it->second.liveBase;
                    rem.bytes      = it->second.bytes;
                    rem.writeWatch = it->second.writeWatch;
                    if (RewindCodecCompressFramed(it->second.shadow.Data(), it->second.bytes, rem.lz4Bytes)) {
                        kf.removedChunks.push_back(std::move(rem));
                    } else {
                        ClearRing();
                        return res;
                    }
                }
                it = mirrorChunks_.erase(it);
            } else {
                ++it;
            }
        }

        // 3. `.data/.bss` packed included-run reverse delta (4KB page granularity, FAIL-CLOSED, S9)
        std::vector<std::uint8_t> rawDataDelta;
        const std::size_t packedSz = ComputePackedRunSize(dataRuns, dataRunCount);
        if (dataBssPackedSize_ > 0U) {
            if (packedSz != dataBssPackedSize_ || dataBssMirror_.Empty() || !IsValidUserPtr(dataBssBase)) {
                ClearRing();
                return res;
            }
            if (liveDataBssScratch_.size() < packedSz) {
                liveDataBssScratch_.resize(packedSz);
            }
            if (!PackLiveDataBssRunsSEH(dataBssBase, dataRuns, dataRunCount, liveDataBssScratch_.data(), packedSz)) {
                ClearRing();
                return res;
            }
            for (std::size_t off = 0U; off < packedSz; off += kRewindPageSize) {
                const std::size_t len = (off + kRewindPageSize <= packedSz) ? kRewindPageSize : (packedSz - off);
                if (std::memcmp(liveDataBssScratch_.data() + off, dataBssMirror_.Data() + off, len) != 0) {
                    DataDeltaRecHdr hdr{};
                    hdr.packedOffset = static_cast<std::uint32_t>(off);
                    hdr.len          = static_cast<std::uint32_t>(len);
                    AppendBytes(rawDataDelta, &hdr, sizeof(hdr));
                    AppendBytes(rawDataDelta, dataBssMirror_.Data() + off, len);
                    std::memcpy(dataBssMirror_.Data() + off, liveDataBssScratch_.data() + off, len);
                    ++res.dataDirtyPages;
                }
            }
        }

        // 4. LZ4-compress reverse deltas (offloaded to background worker when `asyncCompress` is true!)
        const bool needCompress = !rawChunkDelta.empty() || !rawDataDelta.empty() || !pendingRemoved.empty();
        if (asyncCompress && needCompress) {
            EnsureAsyncWorkerStarted();
        }
        if (asyncCompress && needCompress && compRunning_) {
            // S9: Defer budget eviction strictly to `FlushPendingCompression` using real LZ4 sizes.
            kf.approxBytes      = kf.ext.ApproxBytes();
            res.compressedBytes = 0U;
            keyframes_.push_back(std::move(kf));
            RecomputeByteCounters();
            res.newMinProtected = MinProtectedFrame();

            {
                std::lock_guard<std::mutex> lk(compMx_);
                compJob_               = PendingCompressJob{};
                compJob_.targetFrame   = frame;
                compJob_.rawChunkDelta = std::move(rawChunkDelta);
                compJob_.rawDataDelta  = std::move(rawDataDelta);
                compJob_.rawRemoved    = std::move(pendingRemoved);
                compJob_.garbageToFree = std::move(deferredFreeQueue_);
                deferredFreeQueue_.clear();
                compHasJob_            = true;
                compDone_              = false;
                compDoneAtomic_.store(false, std::memory_order_release);
            }
            compCv_.notify_one();
            res.ok = true;
            return res;
        }

#if defined(TAS_UNIT_TESTS)
        if (testInjectCompressFail_) {
            testInjectCompressFail_ = false;
            ClearRing();
            return res;
        }
#endif
        if (!rawChunkDelta.empty()) {
            if (!RewindCodecCompressFramed(rawChunkDelta.data(), rawChunkDelta.size(), kf.lz4ChunkReverseDelta)) {
                ClearRing();
                return res;
            }
        }
        if (!rawDataDelta.empty()) {
            if (!RewindCodecCompressFramed(rawDataDelta.data(), rawDataDelta.size(), kf.lz4DataReverseDelta)) {
                ClearRing();
                return res;
            }
        }
        for (const auto& rr : pendingRemoved) {
            RemovedChunkRec rem{};
            rem.slot       = rr.slot;
            rem.liveBase   = rr.liveBase;
            rem.bytes      = rr.bytes;
            rem.writeWatch = rr.writeWatch;
            if (!rr.raw.Empty()) {
                if (RewindCodecCompressFramed(rr.raw.Data(), rr.bytes, rem.lz4Bytes)) {
                    kf.removedChunks.push_back(std::move(rem));
                } else {
                    ClearRing();
                    return res;
                }
            }
        }

        std::size_t approx = kf.lz4ChunkReverseDelta.size() + kf.lz4DataReverseDelta.size() +
                             kf.addedChunks.size() * sizeof(AddedChunkRec) +
                             kf.ext.ApproxBytes();
        for (const auto& r : kf.removedChunks) {
            approx += sizeof(RemovedChunkRec) + r.lz4Bytes.size();
        }
        kf.approxBytes      = approx;
        res.compressedBytes = kf.lz4ChunkReverseDelta.size() + kf.lz4DataReverseDelta.size();

        keyframes_.push_back(std::move(kf));
        RecomputeByteCounters();
        res.evictedCount   += EnforceBudget(/*minKeep=*/1U, /*deferFree=*/false);
        res.newMinProtected = MinProtectedFrame();
        res.ok              = true;
        return res;
    } catch (...) {
        ClearRing();
        return res;
    }
}

// ============================================================================
//  ApplyReverseDeltaToMirror — Walks One Keyframe Backwards on Mirror Only
// ============================================================================

bool TasRewindRing::ApplyReverseDeltaToMirror(
    const Keyframe& kf,
    std::vector<std::pair<std::uintptr_t, std::uint32_t>>* optTouchedPages) noexcept {
    try {
        // 1. Undo added chunks (chunks that did not exist before `kf`)
        for (const auto& ac : kf.addedChunks) {
            mirrorChunks_.erase(ac.liveBase);
        }

        // 2. Restore removed chunks (chunks that existed before `kf` and were removed at `kf`)
        for (const auto& rc : kf.removedChunks) {
            MirrorChunk mc{};
            mc.slot       = rc.slot;
            mc.liveBase   = rc.liveBase;
            mc.bytes      = rc.bytes;
            mc.writeWatch = rc.writeWatch;
            if (!mc.shadow.Allocate(rc.bytes)) return false;
            if (!RewindCodecDecompressFramed(rc.lz4Bytes.data(), rc.lz4Bytes.size(), mc.shadow.Data(), rc.bytes)) {
                return false;
            }
            if (optTouchedPages) {
                for (std::size_t off = 0U; off < rc.bytes; off += kRewindPageSize) {
                    optTouchedPages->emplace_back(rc.liveBase, static_cast<std::uint32_t>(off));
                }
            }
            mirrorChunks_[rc.liveBase] = std::move(mc);
        }

        // 3. Apply reverse chunk page deltas onto Mirror
        if (!kf.lz4ChunkReverseDelta.empty()) {
            std::vector<std::uint8_t> raw;
            // Allow up to the codec's full 0x7E000000U framed limit (handles >65,280 dirty pages / >256 MB)
            if (!RewindCodecDecompressFramedVec(kf.lz4ChunkReverseDelta.data(),
                                                kf.lz4ChunkReverseDelta.size(),
                                                raw, 0x7E000000U)) {
                return false;
            }
            std::size_t pos = 0U;
            while (pos + sizeof(DeltaPageRecHdr) <= raw.size()) {
                DeltaPageRecHdr hdr{};
                std::memcpy(&hdr, raw.data() + pos, sizeof(hdr));
                pos += sizeof(hdr);
                if (pos + hdr.pageLen > raw.size()) return false;

                auto it = mirrorChunks_.find(static_cast<std::uintptr_t>(hdr.liveBase));
                if (it != mirrorChunks_.end() &&
                    static_cast<std::size_t>(hdr.pageOffset) + hdr.pageLen <= it->second.bytes) {
                    std::memcpy(it->second.shadow.Data() + hdr.pageOffset, raw.data() + pos, hdr.pageLen);
                    if (optTouchedPages) {
                        optTouchedPages->emplace_back(static_cast<std::uintptr_t>(hdr.liveBase), hdr.pageOffset);
                    }
                }
                pos += hdr.pageLen;
            }
        }

        // 4. Apply `.data/.bss` reverse deltas onto dataBssMirror_
        if (!kf.lz4DataReverseDelta.empty() && !dataBssMirror_.Empty()) {
            std::vector<std::uint8_t> rawData;
            if (!RewindCodecDecompressFramedVec(kf.lz4DataReverseDelta.data(),
                                                kf.lz4DataReverseDelta.size(),
                                                rawData, 0x7E000000U)) {
                return false;
            }
            std::size_t pos = 0U;
            while (pos + sizeof(DataDeltaRecHdr) <= rawData.size()) {
                DataDeltaRecHdr hdr{};
                std::memcpy(&hdr, rawData.data() + pos, sizeof(hdr));
                pos += sizeof(hdr);
                if (pos + hdr.len > rawData.size()) return false;
                if (static_cast<std::size_t>(hdr.packedOffset) + hdr.len <= dataBssPackedSize_) {
                    std::memcpy(dataBssMirror_.Data() + hdr.packedOffset, rawData.data() + pos, hdr.len);
                }
                pos += hdr.len;
            }
        }

        return true;
    } catch (...) {
        return false;
    }
}

// ============================================================================
//  Phase A Read-Only VA Pre-Flight Validation (Pillar B / S3)
// ============================================================================

bool TasRewindRing::PreflightValidateKeyframe(std::uint32_t           targetKeyframeFrame,
                                              std::uintptr_t          dataBssBase,
                                              const TasRewindByteRun* dataRuns,
                                              std::size_t             dataRunCount,
                                              TasRewindPreflightFail* outFail) const noexcept {
    auto setFail = [&](const char* kind, std::uint32_t slot, std::uintptr_t base, std::size_t bytes) noexcept {
        if (outFail) {
            outFail->kind  = kind;
            outFail->slot  = slot;
            outFail->base  = base;
            outFail->bytes = bytes;
        }
    };
    try {
        std::size_t targetIdx = keyframes_.size();
        for (std::size_t i = 0U; i < keyframes_.size(); ++i) {
            if (keyframes_[i].frame == targetKeyframeFrame) {
                targetIdx = i;
                break;
            }
        }
        if (targetIdx >= keyframes_.size()) {
            setFail("ring_missing", 0U, 0U, 0U);
            return false;
        }

        // Reconstruct exact target chunk table at `targetIdx` read-only (zero LZ4 decompression, zero Mirror mutation!)
        struct SpanMeta {
            std::uint32_t slot;
            std::size_t   bytes;
        };
        std::unordered_map<std::uintptr_t, SpanMeta> targetSpans;
        targetSpans.reserve(mirrorChunks_.size() + 32U);
        for (const auto& kv : mirrorChunks_) {
            targetSpans.emplace(kv.first, SpanMeta{ kv.second.slot, kv.second.bytes });
        }
        for (std::size_t i = keyframes_.size() - 1U; i > targetIdx; --i) {
            const Keyframe& kf = keyframes_[i];
            for (const auto& ac : kf.addedChunks) {
                targetSpans.erase(ac.liveBase);
            }
            for (const auto& rc : kf.removedChunks) {
                targetSpans[rc.liveBase] = SpanMeta{ rc.slot, rc.bytes };
            }
        }

        for (const auto& kv : targetSpans) {
            if (!IsReadableWritableSpan(kv.first, kv.second.bytes, /*requireWrite=*/true)) {
                setFail("chunk", kv.second.slot, kv.first, kv.second.bytes);
                return false;
            }
        }

        if (!dataBssMirror_.Empty() && dataBssPackedSize_ > 0U) {
            if (!IsValidUserPtr(dataBssBase) || !dataRuns || dataRunCount == 0U ||
                ComputePackedRunSize(dataRuns, dataRunCount) != dataBssPackedSize_) {
                setFail("data_bss", 0U, dataBssBase, dataBssPackedSize_);
                return false;
            }
            for (std::size_t i = 0U; i < dataRunCount; ++i) {
                if (dataRuns[i].length == 0U) continue;
                const std::uintptr_t addr = dataBssBase + dataRuns[i].offset;
                if (!IsReadableWritableSpan(addr, dataRuns[i].length, /*requireWrite=*/true)) {
                    setFail("data_bss", 0U, addr, dataRuns[i].length);
                    return false;
                }
            }
        }
        return true;
    } catch (...) {
        setFail("exception", 0U, 0U, 0U);
        return false;
    }
}

bool TasRewindRing::PreflightValidateSlot(std::uint32_t           slotIdx,
                                          std::uintptr_t          dataBssBase,
                                          const TasRewindByteRun* dataRuns,
                                          std::size_t             dataRunCount,
                                          TasRewindPreflightFail* outFail) const noexcept {
    auto setFail = [&](const char* kind, std::uint32_t slot, std::uintptr_t base, std::size_t bytes) noexcept {
        if (outFail) {
            outFail->kind  = kind;
            outFail->slot  = slot;
            outFail->base  = base;
            outFail->bytes = bytes;
        }
    };
    if (slotIdx >= kTasRewindSlotCount || !slots_[slotIdx].valid) {
        setFail("slot_missing", slotIdx, 0U, 0U);
        return false;
    }
    const SavestateSlot& slot = slots_[slotIdx];
    for (const auto& blob : slot.chunks) {
        if (!IsReadableWritableSpan(blob.liveBase, blob.bytes, /*requireWrite=*/true)) {
            setFail("chunk", blob.slot, blob.liveBase, blob.bytes);
            return false;
        }
    }
    if (slot.dataBssPackedSize > 0U && !slot.lz4DataBssPacked.empty()) {
        if (!IsValidUserPtr(dataBssBase) || !dataRuns || dataRunCount == 0U ||
            ComputePackedRunSize(dataRuns, dataRunCount) != slot.dataBssPackedSize) {
            setFail("data_bss", 0U, dataBssBase, slot.dataBssPackedSize);
            return false;
        }
        for (std::size_t i = 0U; i < dataRunCount; ++i) {
            if (dataRuns[i].length == 0U) continue;
            const std::uintptr_t addr = dataBssBase + dataRuns[i].offset;
            if (!IsReadableWritableSpan(addr, dataRuns[i].length, /*requireWrite=*/true)) {
                setFail("data_bss", 0U, addr, dataRuns[i].length);
                return false;
            }
        }
    }
    return true;
}

// ============================================================================
//  RestoreKeyframe — Reverse-Delta Walk + Fast Selective Live Writeback
// ============================================================================

TasRewindRestoreResult TasRewindRing::RestoreKeyframe(
    std::uint32_t           targetKeyframeFrame,
    void* const*            postNewestDirtyPages,
    std::size_t             postNewestDirtyCount,
    bool                    postDirtyValid,
    std::uintptr_t          dataBssBase,
    const TasRewindByteRun* dataRuns,
    std::size_t             dataRunCount,
    TasRewindExternalState& outExtState,
    bool                    verifyWriteWatch) noexcept {
    TasRewindRestoreResult res{};
    try {
        // Do NOT enforce budget here so we never evict `targetKeyframeFrame` right before restoring it!
        (void)FlushPendingCompression(/*enforceBudget=*/false);
        std::size_t targetIdx = keyframes_.size();
        for (std::size_t i = 0U; i < keyframes_.size(); ++i) {
            if (keyframes_[i].frame == targetKeyframeFrame) {
                targetIdx = i;
                break;
            }
        }
        if (targetIdx >= keyframes_.size()) {
            return res;
        }

        const bool useSelectiveWriteback = postDirtyValid && !mirrorDetachedFromLive_;
        std::vector<std::pair<std::uintptr_t, std::uint32_t>> touchedPages;
        if (useSelectiveWriteback) {
            touchedPages.reserve(4096U);
        }

        // 1. Walk reverse deltas from newest down to targetIdx + 1 onto Mirror
        while (keyframes_.size() - 1U > targetIdx) {
            const Keyframe& top = keyframes_.back();
            if (!ApplyReverseDeltaToMirror(top, useSelectiveWriteback ? &touchedPages : nullptr)) {
                // Never leave Mirror half-walked with inconsistent keyframes!
                ClearRing();
                return res;
            }
            keyframes_.pop_back();
            ++res.stepsWalked;
        }

        // 2. Write Mirror back to live sim RAM!
        if (useSelectiveWriteback) {
            // Merge post-newest dirty pages from MEM_WRITE_WATCH into `touchedPages`
            if (postNewestDirtyPages && postNewestDirtyCount > 0U) {
                // Build sorted list of mirror chunk ranges for O(log C) lookup
                struct ChunkRange {
                    std::uintptr_t base;
                    std::uintptr_t end;
                    bool           writeWatch;
                };
                std::vector<ChunkRange> ranges;
                ranges.reserve(mirrorChunks_.size());
                for (const auto& kv : mirrorChunks_) {
                    ranges.push_back(ChunkRange{ kv.second.liveBase, kv.second.liveBase + kv.second.bytes, kv.second.writeWatch });
                }
                std::sort(ranges.begin(), ranges.end(),
                          [](const ChunkRange& a, const ChunkRange& b) { return a.base < b.base; });

                for (std::size_t i = 0U; i < postNewestDirtyCount; ++i) {
                    if (!postNewestDirtyPages[i]) continue;
                    const std::uintptr_t pg = reinterpret_cast<std::uintptr_t>(postNewestDirtyPages[i]) & ~0xFFFULL;
                    // Find last range with range.base <= pg + 0xFFF
                    auto it = std::upper_bound(ranges.begin(), ranges.end(), pg,
                                               [](std::uintptr_t val, const ChunkRange& r) { return val < r.base; });
                    if (it != ranges.begin()) {
                        --it;
                        if (pg >= it->base && pg < it->end) {
                            touchedPages.emplace_back(it->base, static_cast<std::uint32_t>(pg - it->base));
                        }
                    }
                }
            }

            std::sort(touchedPages.begin(), touchedPages.end());
            touchedPages.erase(std::unique(touchedPages.begin(), touchedPages.end()), touchedPages.end());

            auto recordWriteFail = [&](std::uint32_t slot, std::uintptr_t base, std::size_t bytes, std::uint32_t pages) noexcept {
                if (res.writeFailedPages == 0U) {
                    res.firstFailedSlot  = slot;
                    res.firstFailedBase  = base;
                    res.firstFailedBytes = bytes;
                }
                res.writeFailedPages += pages;
            };

            // Write selective dirty pages for write-watched chunks
            for (const auto& tp : touchedPages) {
                auto it = mirrorChunks_.find(tp.first);
                if (it == mirrorChunks_.end() || !it->second.writeWatch) continue;
                const auto& mc = it->second;
                if (tp.second >= mc.bytes) continue;
                const std::size_t len = (tp.second + kRewindPageSize <= mc.bytes)
                                            ? kRewindPageSize
                                            : (mc.bytes - tp.second);
                if (SafeWriteSpanSEH(mc.liveBase + tp.second, mc.shadow.Data() + tp.second, len)) {
                    ++res.pagesWrittenBack;
                    res.bytesWrittenBack += len;
                } else {
                    recordWriteFail(mc.slot, mc.liveBase + tp.second, len, 1U);
                }
            }

            // For any chunk WITHOUT write-watch, write back all differing pages unconditionally
            for (const auto& kv : mirrorChunks_) {
                const auto& mc = kv.second;
                if (mc.writeWatch) continue;
                if (!IsReadableWritableSpan(mc.liveBase, mc.bytes, true)) {
                    recordWriteFail(mc.slot, mc.liveBase, mc.bytes,
                                    static_cast<std::uint32_t>((mc.bytes + kRewindPageSize - 1U) / kRewindPageSize));
                    continue;
                }
                for (std::size_t off = 0U; off < mc.bytes; off += kRewindPageSize) {
                    const std::size_t len = (off + kRewindPageSize <= mc.bytes) ? kRewindPageSize : (mc.bytes - off);
                    bool diff = true;
                    (void)SafeMemcmpSEH(mc.liveBase + off, mc.shadow.Data() + off, len, diff);
                    if (diff) {
                        if (SafeWriteSpanSEH(mc.liveBase + off, mc.shadow.Data() + off, len)) {
                            ++res.pagesWrittenBack;
                            res.bytesWrittenBack += len;
                        } else {
                            recordWriteFail(mc.slot, mc.liveBase + off, len, 1U);
                        }
                    }
                }
            }

            // Diagnostic self-verify: catch and repair any page missed by selective write-watch restore
            if (verifyWriteWatch) {
                for (const auto& kv : mirrorChunks_) {
                    const auto& mc = kv.second;
                    if (!mc.writeWatch) continue;
                    for (std::size_t off = 0U; off < mc.bytes; off += kRewindPageSize) {
                        const std::size_t len = (off + kRewindPageSize <= mc.bytes) ? kRewindPageSize : (mc.bytes - off);
                        bool diff = false;
                        if (SafeMemcmpSEH(mc.liveBase + off, mc.shadow.Data() + off, len, diff) && diff) {
                            if (res.verifyRepairedPages == 0U) {
                                res.verifyFirstSlot = mc.slot;
                                res.verifyFirstBase = mc.liveBase + off;
                            }
                            ++res.verifyRepairedPages;
                            if (SafeWriteSpanSEH(mc.liveBase + off, mc.shadow.Data() + off, len)) {
                                ++res.pagesWrittenBack;
                                res.bytesWrittenBack += len;
                            } else {
                                recordWriteFail(mc.slot, mc.liveBase + off, len, 1U);
                            }
                        }
                    }
                }
            }
        } else {
            // Full Mirror diff writeback (post-Edit-Invalidation or write-watch overflow)
            for (const auto& kv : mirrorChunks_) {
                const auto& mc = kv.second;
                if (!IsReadableWritableSpan(mc.liveBase, mc.bytes, true)) {
                    if (res.writeFailedPages == 0U) {
                        res.firstFailedSlot  = mc.slot;
                        res.firstFailedBase  = mc.liveBase;
                        res.firstFailedBytes = mc.bytes;
                    }
                    res.writeFailedPages += static_cast<std::uint32_t>((mc.bytes + kRewindPageSize - 1U) / kRewindPageSize);
                    continue;
                }
                for (std::size_t off = 0U; off < mc.bytes; off += kRewindPageSize) {
                    const std::size_t len = (off + kRewindPageSize <= mc.bytes) ? kRewindPageSize : (mc.bytes - off);
                    bool diff = true;
                    (void)SafeMemcmpSEH(mc.liveBase + off, mc.shadow.Data() + off, len, diff);
                    if (diff) {
                        if (SafeWriteSpanSEH(mc.liveBase + off, mc.shadow.Data() + off, len)) {
                            ++res.pagesWrittenBack;
                            res.bytesWrittenBack += len;
                        } else {
                            if (res.writeFailedPages == 0U) {
                                res.firstFailedSlot  = mc.slot;
                                res.firstFailedBase  = mc.liveBase + off;
                                res.firstFailedBytes = len;
                            }
                            ++res.writeFailedPages;
                        }
                    }
                }
            }
        }

        // 3. Write packed `.data/.bss` included runs back to live RAM
        if (!dataBssMirror_.Empty() && dataBssPackedSize_ > 0U) {
            if (!IsValidUserPtr(dataBssBase) ||
                !UnpackMirrorDataBssRunsSEH(dataBssBase, dataRuns, dataRunCount,
                                            dataBssMirror_.Data(), dataBssPackedSize_)) {
                RecomputeByteCounters();
                return res;
            }
            res.bytesWrittenBack += dataBssPackedSize_;
        }

        RecomputeByteCounters();

        // Pillar B (S3): NEVER silently return `ok = true` on partial restore (`writeFailedPages > 0`)!
        if (res.writeFailedPages > 0U) {
            res.ok            = false;
            res.restoredFrame = kTasRewindSlotEmpty;
            return res;
        }

        mirrorDetachedFromLive_ = false;
        outExtState             = keyframes_.back().ext;
        res.ok            = true;
        res.restoredFrame = keyframes_.back().frame;
        return res;
    } catch (...) {
        return res;
    }
}

// ============================================================================
//  5 Independent Named Savestate Slots (`0..4`)
// ============================================================================

bool TasRewindRing::SaveSlot(std::uint32_t                 slotIdx,
                             std::uint32_t                 frame,
                             const char*                   label,
                             const TasRewindLiveChunkDesc* liveChunks,
                             std::size_t                   liveChunkCount,
                             std::uintptr_t                dataBssBase,
                             const TasRewindByteRun*       dataRuns,
                             std::size_t                   dataRunCount,
                             TasRewindExternalState&&      extState) noexcept {
    if (slotIdx >= kTasRewindSlotCount) return false;
    try {
        (void)FlushPendingCompression();
        SavestateSlot slot{};
        slot.valid = true;
        slot.frame = frame;
        if (label && label[0] != '\0') {
            std::snprintf(slot.label, sizeof(slot.label), "%s", label);
        } else {
            std::snprintf(slot.label, sizeof(slot.label), "F%u", frame);
        }
        slot.ext = std::move(extState);

        std::size_t approx = slot.ext.ApproxBytes();
        std::vector<std::uint8_t> scratch;
        slot.chunks.reserve(liveChunkCount);
        for (std::size_t i = 0U; i < liveChunkCount; ++i) {
            const auto& lc = liveChunks[i];
            if (!IsReadableWritableSpan(lc.liveBase, lc.bytes, false)) {
                return false;
            }
            scratch.resize(lc.bytes);
            if (!SafeReadSpanSEH(scratch.data(), lc.liveBase, lc.bytes)) {
                return false;
            }

            SlotChunkBlob blob{};
            blob.slot       = lc.slot;
            blob.liveBase   = lc.liveBase;
            blob.bytes      = lc.bytes;
            blob.writeWatch = lc.writeWatch;
            if (!RewindCodecCompressFramed(scratch.data(), lc.bytes, blob.lz4Bytes)) {
                return false;
            }
            approx += sizeof(SlotChunkBlob) + blob.lz4Bytes.size();
            slot.chunks.push_back(std::move(blob));
        }

        const std::size_t packedSz = ComputePackedRunSize(dataRuns, dataRunCount);
        if (packedSz > 0U) {
            if (!IsValidUserPtr(dataBssBase)) {
                return false;
            }
            scratch.resize(packedSz);
            if (!PackLiveDataBssRunsSEH(dataBssBase, dataRuns, dataRunCount, scratch.data(), packedSz) ||
                !RewindCodecCompressFramed(scratch.data(), packedSz, slot.lz4DataBssPacked)) {
                return false;
            }
            slot.dataBssPackedSize = packedSz;
            approx += slot.lz4DataBssPacked.size();
        }

        slot.approxBytes = approx;
        slots_[slotIdx]  = std::move(slot);
        RecomputeByteCounters();
        return true;
    } catch (...) {
        return false;
    }
}

bool TasRewindRing::LoadSlot(std::uint32_t           slotIdx,
                             std::uintptr_t          dataBssBase,
                             const TasRewindByteRun* dataRuns,
                             std::size_t             dataRunCount,
                             TasRewindExternalState& outExtState,
                             std::uint32_t&          outRestoredFrame,
                             std::size_t*            outBytesWritten) noexcept {
    if (outBytesWritten) *outBytesWritten = 0U;
    outRestoredFrame = kTasRewindSlotEmpty;
    if (slotIdx >= kTasRewindSlotCount || !slots_[slotIdx].valid) return false;

    try {
        const SavestateSlot& slot = slots_[slotIdx];
        std::size_t written = 0U;

        // Rebuild live RAM AND Mirror cleanly from the slot snapshot
        ClearRing();

        for (const auto& blob : slot.chunks) {
            if (!IsReadableWritableSpan(blob.liveBase, blob.bytes, true)) {
                ClearRing();
                return false;
            }
            MirrorChunk mc{};
            mc.slot       = blob.slot;
            mc.liveBase   = blob.liveBase;
            mc.bytes      = blob.bytes;
            mc.writeWatch = blob.writeWatch;
            if (!mc.shadow.Allocate(blob.bytes)) {
                ClearRing();
                return false;
            }
            if (!RewindCodecDecompressFramed(blob.lz4Bytes.data(), blob.lz4Bytes.size(),
                                             mc.shadow.Data(), blob.bytes)) {
                ClearRing();
                return false;
            }
            if (!SafeWriteSpanSEH(blob.liveBase, mc.shadow.Data(), blob.bytes)) {
                ClearRing();
                return false;
            }
            written += blob.bytes;
            mirrorChunks_.emplace(blob.liveBase, std::move(mc));
        }

        if (slot.dataBssPackedSize > 0U && !slot.lz4DataBssPacked.empty()) {
            if (!IsValidUserPtr(dataBssBase) ||
                !dataBssMirror_.Allocate(slot.dataBssPackedSize) ||
                !RewindCodecDecompressFramed(slot.lz4DataBssPacked.data(), slot.lz4DataBssPacked.size(),
                                             dataBssMirror_.Data(), slot.dataBssPackedSize)) {
                ClearRing();
                return false;
            }
            dataBssPackedSize_ = slot.dataBssPackedSize;
            if (!UnpackMirrorDataBssRunsSEH(dataBssBase, dataRuns, dataRunCount,
                                            dataBssMirror_.Data(), dataBssPackedSize_)) {
                ClearRing();
                return false;
            }
            written += dataBssPackedSize_;
        }

        // Anchor the ring at `slot.frame` so subsequent rewinding works immediately
        Keyframe baseKf{};
        baseKf.frame       = slot.frame;
        baseKf.ext         = slot.ext;
        baseKf.approxBytes = baseKf.ext.ApproxBytes();
        keyframes_.push_back(std::move(baseKf));
        mirrorDetachedFromLive_ = false;
        RecomputeByteCounters();

        outExtState      = slot.ext;
        outRestoredFrame = slot.frame;
        if (outBytesWritten) *outBytesWritten = written;
        return true;
    } catch (...) {
        return false;
    }
}

// ============================================================================
//  Edit-Invalidation (`InvalidateAfter(editedFrame)`)
// ============================================================================

std::uint32_t TasRewindRing::InvalidateAfter(std::uint32_t editedFrame) noexcept {
    (void)FlushPendingCompression();
    if (keyframes_.empty() || keyframes_.back().frame <= editedFrame) {
        return 0U;
    }
    if (keyframes_.front().frame > editedFrame) {
        const std::uint32_t dropped = static_cast<std::uint32_t>(keyframes_.size());
        ClearRing();
        return dropped;
    }

    std::uint32_t dropped = 0U;
    while (!keyframes_.empty() && keyframes_.back().frame > editedFrame) {
        const Keyframe& top = keyframes_.back();
        if (!ApplyReverseDeltaToMirror(top, nullptr)) {
            // Safety: if reverse delta decompression ever fails, clear ring cleanly
            const std::uint32_t rem = static_cast<std::uint32_t>(keyframes_.size());
            ClearRing();
            return dropped + rem;
        }
        keyframes_.pop_back();
        ++dropped;
    }
    if (dropped > 0U) {
        mirrorDetachedFromLive_ = true;
        RecomputeByteCounters();
    }
    return dropped;
}

// ============================================================================
//  Queries
// ============================================================================

std::uint32_t TasRewindRing::FindKeyframeAtOrBefore(std::uint32_t targetFrame) const noexcept {
    std::uint32_t best = kTasRewindSlotEmpty;
    for (const auto& kf : keyframes_) {
        if (kf.frame <= targetFrame) {
            best = kf.frame;
        } else {
            break;
        }
    }
    return best;
}

std::uint32_t TasRewindRing::MinProtectedFrame() const noexcept {
    std::uint32_t minF = OldestFrame();
    for (const auto& s : slots_) {
        if (s.valid && s.frame < minF) {
            minF = s.frame;
        }
    }
    return minF;
}

bool TasRewindRing::IsSlotValid(std::uint32_t slotIdx) const noexcept {
    return (slotIdx < kTasRewindSlotCount) && slots_[slotIdx].valid;
}

std::uint32_t TasRewindRing::GetSlotFrame(std::uint32_t slotIdx) const noexcept {
    return IsSlotValid(slotIdx) ? slots_[slotIdx].frame : kTasRewindSlotEmpty;
}

const char* TasRewindRing::GetSlotLabel(std::uint32_t slotIdx) const noexcept {
    return IsSlotValid(slotIdx) ? slots_[slotIdx].label : "";
}

bool TasRewindRing::GetKeyframeExternalState(std::uint32_t frame, TasRewindExternalState& outExt) const noexcept {
    for (const auto& kf : keyframes_) {
        if (kf.frame == frame) {
            outExt = kf.ext;
            return true;
        }
    }
    return false;
}

bool TasRewindRing::GetSlotExternalState(std::uint32_t slotIdx, TasRewindExternalState& outExt) const noexcept {
    if (!IsSlotValid(slotIdx)) return false;
    outExt = slots_[slotIdx].ext;
    return true;
}

void TasRewindRing::GetMirrorChunkSpans(std::vector<TasRewindLiveChunkDesc>& outSpans) noexcept {
    try {
        (void)FlushPendingCompression(/*enforceBudget=*/false);
        outSpans.clear();
        outSpans.reserve(mirrorChunks_.size());
        for (const auto& kv : mirrorChunks_) {
            outSpans.push_back(TasRewindLiveChunkDesc{
                kv.second.slot, kv.second.liveBase, kv.second.bytes, kv.second.writeWatch
            });
        }
    } catch (...) {
        outSpans.clear();
    }
}

void TasRewindRing::CopyKeyframeFrames(std::vector<std::uint32_t>& outFrames) const noexcept {
    try {
        outFrames.clear();
        outFrames.reserve(keyframes_.size());
        for (const auto& kf : keyframes_) {
            outFrames.push_back(kf.frame);
        }
    } catch (...) {
        outFrames.clear();
    }
}

TasRewindRingStats TasRewindRing::GetStats() const noexcept {
    TasRewindRingStats st{};
    st.keyframeCount    = static_cast<std::uint32_t>(keyframes_.size());
    st.oldestFrame      = OldestFrame();
    st.newestFrame      = NewestFrame();
    st.mirrorBytes      = mirrorBytes_;
    st.deltaRingBytes   = deltaRingBytes_;
    st.slotsBytes       = slotsBytes_;
    st.totalUsedBytes   = mirrorBytes_ + deltaRingBytes_ + slotsBytes_;
    st.mirrorChunkCount = mirrorChunkCount_.load(std::memory_order_acquire);
    for (std::size_t i = 0U; i < kTasRewindSlotCount; ++i) {
        st.slotFrames[i] = slots_[i].valid ? slots_[i].frame : kTasRewindSlotEmpty;
    }
    return st;
}

} // namespace tas
