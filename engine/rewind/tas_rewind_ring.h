#pragma once
// ============================================================================
//  MHW:I 15.23 Standalone TAS — Mirror + MEM_WRITE_WATCH Reverse-Delta Ring
//  - Maintains 1x Live Shadow Mirror of tracked sim chunks + packed `.data/.bss`
//  - Incremental LZ4 reverse-delta keyframes (`keyframes_.back() == Mirror`)
//  - Configurable RAM budget with oldest-keyframe eviction
//  - Edit-Invalidation (`InvalidateAfter(K)` drops > K while keeping <= K intact)
//  - 5 Independent Named Savestate Slots (`0..4`, full LZ4 compressed snapshots)
// ============================================================================
#include "tas_rewind_types.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace tas {

// RAII VirtualAlloc buffer (zero CRT heap fragmentation for multi-MB chunk mirrors)
class RewindVmBuffer {
public:
    RewindVmBuffer() noexcept = default;
    ~RewindVmBuffer() noexcept { Free(); }

    RewindVmBuffer(const RewindVmBuffer&)            = delete;
    RewindVmBuffer& operator=(const RewindVmBuffer&) = delete;

    RewindVmBuffer(RewindVmBuffer&& other) noexcept
        : ptr_(other.ptr_), size_(other.size_) {
        other.ptr_  = nullptr;
        other.size_ = 0U;
    }
    RewindVmBuffer& operator=(RewindVmBuffer&& other) noexcept {
        if (this != &other) {
            Free();
            ptr_        = other.ptr_;
            size_       = other.size_;
            other.ptr_  = nullptr;
            other.size_ = 0U;
        }
        return *this;
    }

    bool Allocate(std::size_t bytes) noexcept;
    void Free() noexcept;

    std::uint8_t*       Data() noexcept { return ptr_; }
    const std::uint8_t* Data() const noexcept { return ptr_; }
    std::size_t         Size() const noexcept { return size_; }
    bool                Empty() const noexcept { return ptr_ == nullptr || size_ == 0U; }

private:
    std::uint8_t* ptr_  = nullptr;
    std::size_t   size_ = 0U;
};

struct TasRewindRingStats {
    std::uint32_t keyframeCount     = 0U;
    std::uint32_t oldestFrame       = kTasRewindSlotEmpty;
    std::uint32_t newestFrame       = kTasRewindSlotEmpty;
    std::uint64_t mirrorBytes       = 0ULL;
    std::uint64_t deltaRingBytes    = 0ULL;
    std::uint64_t slotsBytes        = 0ULL;
    std::uint64_t totalUsedBytes    = 0ULL;
    std::uint32_t mirrorChunkCount  = 0U;
    std::uint32_t slotFrames[kTasRewindSlotCount]{
        kTasRewindSlotEmpty, kTasRewindSlotEmpty, kTasRewindSlotEmpty,
        kTasRewindSlotEmpty, kTasRewindSlotEmpty
    };
};

struct TasRewindCaptureResult {
    bool           ok                = false;
    bool           wasBaseline       = false;
    std::uint32_t  dirtyPagesStored  = 0U;
    std::uint32_t  dataDirtyPages    = 0U;
    std::size_t    compressedBytes   = 0U;
    std::uint32_t  evictedCount      = 0U;
    std::uint32_t  newMinProtected   = kTasRewindSlotEmpty;
    std::uint32_t  wwMissedPages     = 0U;
    std::uint32_t  wwMissedFirstSlot = 0U;
    std::uintptr_t wwMissedFirstBase = 0U;
};

struct TasRewindRestoreResult {
    bool           ok                  = false;
    std::uint32_t  restoredFrame       = kTasRewindSlotEmpty;
    std::uint32_t  stepsWalked         = 0U;
    std::uint32_t  pagesWrittenBack    = 0U;
    std::uint32_t  writeFailedPages    = 0U;
    std::size_t    bytesWrittenBack    = 0U;
    std::uint32_t  verifyRepairedPages = 0U;
    std::uint32_t  verifyFirstSlot     = 0U;
    std::uintptr_t verifyFirstBase     = 0U;
    std::uint32_t  firstFailedSlot     = 0U;
    std::uintptr_t firstFailedBase     = 0U;
    std::size_t    firstFailedBytes    = 0U;
};

struct TasRewindPreflightFail {
    const char*    kind  = nullptr; // "ring_missing", "slot_missing", "chunk", "data_bss"
    std::uint32_t  slot  = 0U;
    std::uintptr_t base  = 0U;
    std::size_t    bytes = 0U;
};

class TasRewindRing {
public:
    TasRewindRing() noexcept = default;
    ~TasRewindRing() noexcept {
        StopAsyncWorker();
        ClearAll();
    }

    TasRewindRing(const TasRewindRing&)            = delete;
    TasRewindRing& operator=(const TasRewindRing&) = delete;

    // Wait for & commit any in-flight background LZ4 compression job onto `keyframes_.back()`.
    // Returns number of keyframes evicted by budget enforcement (0 if none).
    std::uint32_t FlushPendingCompression(bool enforceBudget = true) noexcept;
    // Non-blocking check for whether an in-flight background compression job has finished and is ready to commit.
    bool IsAsyncCompressionDone() const noexcept { return compDoneAtomic_.load(std::memory_order_acquire); }
    // Monotonic counter incremented every time ClearRing() runs (so callers propagate ClearAllEpochs / EvictEpochsBefore).
    std::uint64_t RingClearGeneration() const noexcept { return ringClearGen_; }
    // Stops & joins the background LZ4 compression worker thread (call before DLL unload!).
    void StopAsyncWorker() noexcept;

    std::uint32_t SetRamBudgetMb(std::uint32_t budgetMb) noexcept;
    std::uint32_t GetRamBudgetMb() const noexcept { return ramBudgetMb_; }
#if defined(TAS_UNIT_TESTS)
    void SetRamBudgetBytesOverrideForTest(std::uint64_t bytes) noexcept { testBudgetBytesOverride_ = bytes; }
    void SetInjectCompressFailForTest(bool fail) noexcept { testInjectCompressFail_ = fail; }
    std::size_t StagingBufferSizeForTest() const noexcept { return stagingPagesBuf_.Size(); }
    bool EnsureStagingCapacityForTest(std::size_t pageCount) noexcept { return EnsureStagingCapacity(pageCount); }
    std::size_t DeferredFreeQueueSizeForTest() const noexcept { return deferredFreeQueue_.size(); }
#endif

    // Clears keyframes & mirror (keeps named slots unless `clearSlots == true`)
    void ClearRing() noexcept;
    void ClearSlots() noexcept;
    std::uint32_t InvalidateSlotsAfter(std::uint32_t frame) noexcept;
    void ClearAll() noexcept;

    // Captures a keyframe at `frame`.
    // - `dirtyPageAddrs` / `dirtyPageCount`: addresses returned by `bootApi->PollDirtyPages`.
    // - `dirtyListValid`: false on write-watch overflow or first capture -> falls back to full memcmp scan.
    TasRewindCaptureResult CaptureKeyframe(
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
        bool                                 verifyWriteWatch = false,
        bool                                 asyncCompress    = false) noexcept;

    // Read-only Phase A VA Pre-Flight validation (ZERO mutation of Mirror, keyframes, or live RAM).
    // Verifies 100% of target chunk pages and `.data/.bss` runs are committed and writable BEFORE Phase B commit.
    // Caller MUST have flushed pending compression beforehand.
    bool PreflightValidateKeyframe(std::uint32_t           targetKeyframeFrame,
                                   std::uintptr_t          dataBssBase,
                                   const TasRewindByteRun* dataRuns,
                                   std::size_t             dataRunCount,
                                   TasRewindPreflightFail* outFail = nullptr) const noexcept;
    bool PreflightValidateSlot(std::uint32_t           slotIdx,
                               std::uintptr_t          dataBssBase,
                               const TasRewindByteRun* dataRuns,
                               std::size_t             dataRunCount,
                               TasRewindPreflightFail* outFail = nullptr) const noexcept;

    // Restores live RAM + Mirror back to `targetKeyframeFrame` (must exist in ring).
    // - `postNewestDirtyPages` / `postNewestDirtyCount`: pages dirtied since `NewestFrame()`.
    // - `postDirtyValid`: false -> full Mirror diff writeback (also forced after Edit-Invalidation).
    TasRewindRestoreResult RestoreKeyframe(
        std::uint32_t                        targetKeyframeFrame,
        void* const*                         postNewestDirtyPages,
        std::size_t                          postNewestDirtyCount,
        bool                                 postDirtyValid,
        std::uintptr_t                       dataBssBase,
        const TasRewindByteRun*              dataRuns,
        std::size_t                          dataRunCount,
        TasRewindExternalState&              outExtState,
        bool                                 verifyWriteWatch = false) noexcept;

    // Saves a self-contained LZ4-compressed full snapshot into slot `0..4`.
    bool SaveSlot(std::uint32_t                 slotIdx,
                  std::uint32_t                 frame,
                  const char*                   label,
                  const TasRewindLiveChunkDesc* liveChunks,
                  std::size_t                   liveChunkCount,
                  std::uintptr_t                dataBssBase,
                  const TasRewindByteRun*       dataRuns,
                  std::size_t                   dataRunCount,
                  TasRewindExternalState&&      extState) noexcept;

    // Restores live RAM from slot `0..4` and re-anchors the ring/mirror at `slot.frame`.
    bool LoadSlot(std::uint32_t           slotIdx,
                  std::uintptr_t          dataBssBase,
                  const TasRewindByteRun* dataRuns,
                  std::size_t             dataRunCount,
                  TasRewindExternalState& outExtState,
                  std::uint32_t&          outRestoredFrame,
                  std::size_t*            outBytesWritten = nullptr) noexcept;

    // Edit-Invalidation: drops all keyframes with `frame > editedFrame` while keeping
    // all keyframes `<= editedFrame` intact (rolling Mirror back in-memory without touching live RAM).
    // Returns number of keyframes dropped.
    std::uint32_t InvalidateAfter(std::uint32_t editedFrame) noexcept;

    // Proactive oldest-keyframe eviction (e.g., on quarantine journal watermark pressure):
    // flushes any pending compression, pops up to `maxToEvict` oldest keyframes while retaining
    // at least `minKeep >= 1`, strips the new oldest keyframe's reverse deltas, and updates
    // `deltaRingBytes_`. Returns the number of keyframes evicted.
    std::uint32_t EvictOldestKeyframes(std::uint32_t maxToEvict, std::uint32_t minKeep = 1U) noexcept;

    // Queries
    bool          HasKeyframes() const noexcept { return !keyframes_.empty(); }
    bool          IsMirrorDetached() const noexcept { return mirrorDetachedFromLive_; }
    std::uint32_t KeyframeCount() const noexcept { return static_cast<std::uint32_t>(keyframes_.size()); }
    std::uint32_t OldestFrame() const noexcept {
        return keyframes_.empty() ? kTasRewindSlotEmpty : keyframes_.front().frame;
    }
    std::uint32_t NewestFrame() const noexcept {
        return keyframes_.empty() ? kTasRewindSlotEmpty : keyframes_.back().frame;
    }
    // Highest keyframe `<= targetFrame`, or `kTasRewindSlotEmpty` if none.
    std::uint32_t FindKeyframeAtOrBefore(std::uint32_t targetFrame) const noexcept;
    // Minimum frame protected by either the ring OR any occupied savestate slot `0..4`.
    std::uint32_t MinProtectedFrame() const noexcept;
    bool          IsSlotValid(std::uint32_t slotIdx) const noexcept;
    std::uint32_t GetSlotFrame(std::uint32_t slotIdx) const noexcept;
    const char*   GetSlotLabel(std::uint32_t slotIdx) const noexcept;
    bool          GetKeyframeExternalState(std::uint32_t frame, TasRewindExternalState& outExt) const noexcept;
    bool          GetSlotExternalState(std::uint32_t slotIdx, TasRewindExternalState& outExt) const noexcept;
    void          GetMirrorChunkSpans(std::vector<TasRewindLiveChunkDesc>& outSpans) noexcept;
    void          CopyKeyframeFrames(std::vector<std::uint32_t>& outFrames) const noexcept;
    TasRewindRingStats GetStats() const noexcept;

private:
    struct MirrorChunk {
        std::uint32_t  slot       = 0U;
        std::uintptr_t liveBase   = 0U;
        std::size_t    bytes      = 0U;
        bool           writeWatch = false;
        RewindVmBuffer shadow;
    };

    struct AddedChunkRec {
        std::uint32_t  slot     = 0U;
        std::uintptr_t liveBase = 0U;
        std::size_t    bytes    = 0U;
    };

    struct RemovedChunkRec {
        std::uint32_t             slot       = 0U;
        std::uintptr_t            liveBase   = 0U;
        std::size_t               bytes      = 0U;
        bool                      writeWatch = false;
        std::vector<std::uint8_t> lz4Bytes;
    };

    struct Keyframe {
        std::uint32_t                frame = 0U;
        std::vector<std::uint8_t>    lz4ChunkReverseDelta;
        std::vector<std::uint8_t>    lz4DataReverseDelta;
        std::vector<AddedChunkRec>   addedChunks;
        std::vector<RemovedChunkRec> removedChunks;
        TasRewindExternalState       ext;
        std::size_t                  approxBytes = 0U;
    };

    struct SlotChunkBlob {
        std::uint32_t             slot       = 0U;
        std::uintptr_t            liveBase   = 0U;
        std::size_t               bytes      = 0U;
        bool                      writeWatch = false;
        std::vector<std::uint8_t> lz4Bytes;
    };

    struct SavestateSlot {
        bool                       valid = false;
        std::uint32_t              frame = kTasRewindSlotEmpty;
        char                       label[32]{};
        std::vector<SlotChunkBlob> chunks;
        std::vector<std::uint8_t>  lz4DataBssPacked;
        std::size_t                dataBssPackedSize = 0U;
        TasRewindExternalState     ext;
        std::size_t                approxBytes = 0U;
    };

    bool ApplyReverseDeltaToMirror(const Keyframe& kf,
                                   std::vector<std::pair<std::uintptr_t, std::uint32_t>>* optTouchedPages) noexcept;
    std::uint32_t EnforceBudget(std::size_t minKeep = 1U, bool deferFree = false) noexcept;
    void StripOldestReverseDeltas() noexcept;
    void RecomputeByteCounters() noexcept;
    void RecomputeSlotBytesOnly() noexcept;
    static std::size_t ComputePackedRunSize(const TasRewindByteRun* runs, std::size_t count) noexcept;
    static bool PackLiveDataBssRunsSEH(std::uintptr_t base,
                                       const TasRewindByteRun* runs,
                                       std::size_t count,
                                       std::uint8_t* dst,
                                       std::size_t dstSize) noexcept;
    static bool UnpackMirrorDataBssRunsSEH(std::uintptr_t base,
                                           const TasRewindByteRun* runs,
                                           std::size_t count,
                                           const std::uint8_t* src,
                                           std::size_t srcSize) noexcept;

    struct PendingRawRemoved {
        std::uint32_t  slot       = 0U;
        std::uintptr_t liveBase   = 0U;
        std::size_t    bytes      = 0U;
        bool           writeWatch = false;
        RewindVmBuffer raw;
    };

    struct PendingNewChunk {
        std::uint32_t  slot       = 0U;
        std::uintptr_t liveBase   = 0U;
        std::size_t    bytes      = 0U;
        bool           writeWatch = false;
        RewindVmBuffer raw;
    };

    struct PendingCompressJob {
        std::uint32_t                   targetFrame        = kTasRewindSlotEmpty;
        bool                            stagedMode         = false;
        std::size_t                     stagedPageCount    = 0U;
        std::size_t                     dataBssPackedSize  = 0U;
        bool                            hasDataBssSnapshot = false;

        // Legacy pre-diffed buffers (when stagedMode == false)
        std::vector<std::uint8_t>       rawChunkDelta;
        std::vector<std::uint8_t>       rawDataDelta;
        std::vector<PendingRawRemoved>  rawRemoved;

        // Staged off-thread Mirror-update + diff + compress inputs (when stagedMode == true)
        std::vector<std::uintptr_t>     liveChunkBases;
        std::vector<PendingNewChunk>    newChunks;
        std::vector<Keyframe>           garbageToFree;

        bool                            ok                 = false;
        std::uint32_t                   outDirtyPages      = 0U;
        std::uint32_t                   outDataDirtyPages  = 0U;
        std::uint64_t                   outMirrorBytes     = 0ULL;
        std::vector<AddedChunkRec>      outAdded;
        std::vector<std::uint8_t>       outLz4ChunkDelta;
        std::vector<std::uint8_t>       outLz4DataDelta;
        std::vector<RemovedChunkRec>    outRemoved;
    };

    void EnsureAsyncWorkerStarted() noexcept;
    void AsyncCompressLoop() noexcept;
    void EnsureCopyWorkersStarted() noexcept;
    void StopCopyWorkers() noexcept;
    void CopyWorkerLoop() noexcept;
    void RunCopyBatchLoop() noexcept;
    bool EnsureStagingCapacity(std::size_t pageCount) noexcept;

    std::uint32_t ramBudgetMb_            = kRewindDefaultBudgetMb;
#if defined(TAS_UNIT_TESTS)
    std::uint64_t testBudgetBytesOverride_ = 0ULL;
    bool          testInjectCompressFail_  = false;
#endif
    bool          mirrorDetachedFromLive_ = false;

    std::unordered_map<std::uintptr_t, MirrorChunk> mirrorChunks_;
    std::atomic<std::uint32_t>                      mirrorChunkCount_{ 0U };
    RewindVmBuffer                                  dataBssMirror_;
    std::size_t                                     dataBssPackedSize_ = 0U;

    std::deque<Keyframe> keyframes_;
    SavestateSlot        slots_[kTasRewindSlotCount]{};

    std::uint64_t mirrorBytes_    = 0ULL;
    std::uint64_t deltaRingBytes_ = 0ULL;
    std::uint64_t slotsBytes_     = 0ULL;
    std::uint64_t ringClearGen_   = 0ULL;

    // Reusable pre-faulted capture & worker scratch buffers (zero per-keyframe OS page faults!)
    std::vector<std::uintptr_t> sortedDirtyScratch_;
    std::vector<std::uint8_t>   liveDataBssScratch_;
    RewindVmBuffer              stagingPagesBuf_;
    std::vector<std::uintptr_t> stagingAddrs_;
    std::vector<std::uint8_t>   stagingValid_;
    std::vector<std::uint8_t>   workerChunkDeltaScratch_;
    std::vector<std::uint8_t>   workerDataDeltaScratch_;
    std::vector<Keyframe>       deferredFreeQueue_;

    // Background LZ4 compression worker (only reads/writes `compJob_`, never touches `keyframes_`!)
    std::mutex              compMx_;
    std::condition_variable compCv_;
    std::thread             compThread_;
    bool                    compRunning_ = false;
    bool                    compStop_    = false;
    bool                    compHasJob_  = false;
    bool                    compDone_    = false;
    std::atomic<bool>       compDoneAtomic_{ false };
    PendingCompressJob      compJob_;

    // Parallel dirty-page staging copy pool (3 helpers + Main Thread = 4 threads total)
    static constexpr std::uint32_t kCopyWorkerCount       = 3U;
    static constexpr std::size_t   kCopyParallelThreshold = 512U;
    static constexpr std::size_t   kCopyBatchPages        = 64U;

    void*                         copyStartEvt_       = nullptr;
    std::thread                   copyThreads_[kCopyWorkerCount];
    bool                          copyWorkersRunning_ = false;
    std::atomic<bool>             copyStop_{ false };
    std::atomic<std::uint64_t>    copyGen_{ 0ULL };
    std::atomic<std::size_t>      copyNextIdx_{ 0U };
    std::atomic<std::uint32_t>    copyDoneWorkers_{ 0U };
    void* const*                  copySrcAddrs_       = nullptr;
    std::size_t                   copyTotalPages_     = 0U;
    std::atomic<std::uint32_t>    copyReadFailCount_{ 0U };
};

} // namespace tas
