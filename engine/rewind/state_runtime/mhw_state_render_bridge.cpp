#include "safe_probe.h"
#include "mhw_state_render_bridge.h"
#include "mhw_state_memory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

namespace mhw_state {

static_assert(sizeof(CRITICAL_SECTION) == kWin64CritSecSize,
              "Win64 CRITICAL_SECTION size must equal kWin64CritSecSize (40 bytes)");
static_assert(kOffResLiveTailEnd - kOffResLiveTailStart == kResLiveTailSize,
              "kResLiveTailSize must match kOffResLiveTailEnd - kOffResLiveTailStart");

namespace {

constexpr std::uint32_t kMaxRenderDestroyQ = 0x4000U;
std::uintptr_t g_liveRenderDestroyQ[kMaxRenderDestroyQ]{};

std::atomic<bool> g_pendingPostSceneTemporalReset{ false };
std::atomic<bool> g_pendingActiveTaa3Reset{ false };

// Pillar 3 (#425/#427): Re-arm `[atlas + 0x9C] = 1` on every live `nGUI::TextureAtlas` owned by
// `OutlineFontManager` (`+0x100/+0x108`, `+0xE0/+0xE8` @ `0x1426F7EF0`) and `DistanceFieldManager`
// (`+0xF0/+0xF8`, `+0xD0/+0xD8` @ `0x1424D9E50`) so `NeutralizeStaleDx11DrawListSEH` wiping
// `T1 - 1`'s `op 0x0D` (`CopySubresourceRegion`) can never leave excluded font/SDF glyphs un-uploaded!
void RearmAtlasVectorSEH(std::uintptr_t mgr, std::size_t beginOff, std::size_t endOff) noexcept {
    std::uintptr_t beg = 0U, end = 0U;
    if (!TryReadPtrSEH(mgr + beginOff, beg) || !TryReadPtrSEH(mgr + endOff, end)) return;
    if (!IsValidUserPtr(beg) || end <= beg) return;
    const std::size_t bytes = end - beg;
    if ((bytes & 7U) != 0U) return;
    std::size_t count = bytes / sizeof(std::uintptr_t);
    if (count > 256U) count = 256U;
    for (std::size_t i = 0U; i < count; ++i) {
        std::uintptr_t atlas = 0U;
        if (!TryReadPtrSEH(beg + i * sizeof(std::uintptr_t), atlas) || !IsValidUserPtr(atlas)) continue;
        std::uintptr_t srcTex = 0U, dstTex = 0U;
        if (TryReadPtrSEH(atlas + 0xA0U, srcTex) && IsValidUserPtr(srcTex) &&
            TryReadPtrSEH(atlas + 0xA8U, dstTex) && IsValidUserPtr(dstTex)) {
            (void)TryWriteU8SEH(atlas + 0x9CU, 1U);
        }
    }
}

void RearmGuiRingNodeListSEH(std::uintptr_t headNode, std::uint32_t dirtyBits) noexcept {
    constexpr std::uint32_t kMaxNodes = 16384U;
    constexpr std::uint32_t kDirtyMask = 0x07000000U;
    const std::uint32_t maskedDirty = dirtyBits & kDirtyMask;
    std::uintptr_t node = headNode;
    for (std::uint32_t iter = 0U; iter < kMaxNodes && IsValidUserPtr(node); ++iter) {
        std::uint32_t oldVal = 0U;
        if (!TryReadU32SEH(node + 0x04U, oldVal)) break;
        const std::uint32_t newVal = (oldVal & ~kDirtyMask) | maskedDirty;
        if (!TryWriteU32SEH(node + 0x04U, newVal)) break;
        std::uintptr_t next = 0U;
        if (!TryReadPtrSEH(node + 0x18U, next) || next == 0U || next == node || next == headNode) break;
        node = next;
    }
}

struct ExclVaSpan {
    std::uintptr_t lo;
    std::uintptr_t hi;
};

bool IsSpanInMergedExcl(const ExclVaSpan* mergedExcl,
                        std::size_t       mergedCount,
                        std::uintptr_t    addr,
                        std::size_t       bytes) noexcept {
    if (!mergedExcl || mergedCount == 0U || bytes == 0U) return false;
    const std::uintptr_t end = addr + bytes;
    if (end <= addr) return false;
    std::size_t lo = 0U;
    std::size_t hi = mergedCount;
    while (lo < hi) {
        const std::size_t mid = lo + ((hi - lo) >> 1U);
        if (addr < mergedExcl[mid].lo) {
            hi = mid;
        } else {
            lo = mid + 1U;
        }
    }
    if (lo == 0U) return false;
    const ExclVaSpan& s = mergedExcl[lo - 1U];
    return (addr >= s.lo && end <= s.hi);
}

bool ValidateDx11UploadCmdSEH(std::uint32_t     op,
                              const void*       cmd,
                              std::uintptr_t    exeBase,
                              std::uintptr_t    exeEnd,
                              const ExclVaSpan* mergedExcl,
                              std::size_t       mergedCount) noexcept {
    if (!cmd || !exeBase || exeEnd <= exeBase || !mergedExcl || mergedCount == 0U) return false;
    bool ok = false;
    if (!probe::Try([&]() {
        ok = ValidateDx11UploadCmdForRewind(
            op, cmd, exeBase, exeEnd, exeBase + kRvaMtObjectVft,
            &IsValidUserPtr,
            [mergedExcl, mergedCount](std::uintptr_t addr, std::size_t bytes) noexcept {
                return IsSpanInMergedExcl(mergedExcl, mergedCount, addr, bytes);
            });
    })) {
        ok = false;
    }
    return ok;
}

DrawNeutralizeStats NeutralizeStaleDx11DrawListCoreSEH(std::uintptr_t    exeBase,
                                                       std::uintptr_t    exeEnd,
                                                       const ExclVaSpan* mergedExcl,
                                                       std::size_t       mergedCount) noexcept {
    DrawNeutralizeStats st{};
    if (!exeBase) return st;
    const std::uintptr_t effectiveExeEnd = (exeEnd > exeBase) ? exeEnd : (exeBase + 0x06000000ULL);
    auto isSafeExcludedPtr = [mergedExcl, mergedCount](std::uintptr_t p) noexcept -> bool {
        if (!mergedExcl || mergedCount == 0U) return true;
        return IsSpanInMergedExcl(mergedExcl, mergedCount, p, 1U);
    };

    // R2: Read `.rdata[0x0C]` (`sPrimitive::preUpdate` @ 0x1424F0DB0, dp=0x00, subKey=0x01) sortKey if mapped
    bool          hasPrimLayoutKey = false;
    std::uint32_t primLayoutKey    = 0U;
    if (exeBase + kRvaDrawPassKeyTable + (kDrawPassIdxPrimLayout + 2U) * sizeof(std::uint32_t) <= effectiveExeEnd) {
        std::uint32_t dp = 0U, sk = 0U;
        if (TryReadU32SEH(exeBase + kRvaDrawPassKeyTable + kDrawPassIdxPrimLayout * sizeof(std::uint32_t), dp) &&
            TryReadU32SEH(exeBase + kRvaDrawPassKeyTable + (kDrawPassIdxPrimLayout + 1U) * sizeof(std::uint32_t), sk)) {
            if (dp != kDrawPassPostProcessCopy) {
                primLayoutKey    = PreserveComputeKeySet::PackSortKey(dp, sk);
                hasPrimLayoutKey = true;
            }
        }
    }

    auto shouldPreserveUpload = [&](std::uint32_t sortKey, std::uint32_t op, const void* cmd) noexcept -> bool {
        if (!mergedExcl || mergedCount == 0U) return false;
        const bool eligibleKey =
            (ExtractDrawPass(sortKey) == 0U) ||
            (hasPrimLayoutKey && sortKey == primLayoutKey);
        if (!eligibleKey) return false;
        return ValidateDx11UploadCmdSEH(op, cmd, exeBase, effectiveExeEnd, mergedExcl, mergedCount);
    };

    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t sRender = *reinterpret_cast<const volatile std::uintptr_t*>(exeBase + kRvaSMhRenderPtr);
        if (IsValidUserPtr(sRender)) {
            // S10: Only parallel DX11 rendering (mParallelRendering != 0) carries an unconsumed
            // pre-rollback (T1 - 1) draw list in `sMhRender + 0x1F3B0[curParity]`.
            const std::uint8_t parallelRendering =
                *reinterpret_cast<const volatile std::uint8_t*>(sRender + kOffRenderParallel);
            if (parallelRendering != 0U) {
                const std::uint32_t curParity = *reinterpret_cast<const volatile std::uint32_t*>(sRender + 0x1F200U) & 1U;
                const std::uintptr_t entriesPtr = *reinterpret_cast<const volatile std::uintptr_t*>(
                    sRender + 0x1F3B0U + static_cast<std::size_t>(curParity) * sizeof(std::uintptr_t));
                const std::uint32_t entryCount = *reinterpret_cast<const volatile std::uint32_t*>(
                    sRender + 0x1F3C0U + static_cast<std::size_t>(curParity) * sizeof(std::uint32_t));
                if (IsValidUserPtr(entriesPtr) && entryCount > 0U && isSafeExcludedPtr(entriesPtr)) {
                    st = NeutralizeStaleDrawEntriesDx11ForRewindGuarded(
                        reinterpret_cast<DrawCmdEntry*>(entriesPtr), entryCount,
                        &IsValidUserPtr, isSafeExcludedPtr, shouldPreserveUpload);
                }
            }
        }
    })) {
    }
    LeaveLocalSehProbe();
    return st;
}

} // namespace

bool DrainDx11GpuSEH(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return false;
    bool completed = false;
    CRITICAL_SECTION* lockedCs = nullptr;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        std::uintptr_t cD3D = 0U;
        if (!TryReadPtrSEH(exeBase + kRvaCD3DRenderPtr, cD3D) || !IsValidUserPtr(cD3D)) {
            std::uintptr_t sRender = 0U;
            if (TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) && IsValidUserPtr(sRender)) {
                (void)TryReadPtrSEH(sRender + kOffRenderD3DPtr, cD3D);
            }
        }
        if (IsValidUserPtr(cD3D)) {
            std::uintptr_t devRaw = 0U, ctxRaw = 0U;
            if (TryReadPtrSEH(cD3D + kOffD3DRenderDevice, devRaw) && IsValidUserPtr(devRaw) &&
                TryReadPtrSEH(cD3D + kOffD3DRenderContext, ctxRaw) && IsValidUserPtr(ctxRaw)) {
                // Acquire `cD3DRender + 0x15F8` ImmediateContext CS (matching 0x1423A94E0 / 0x1423ADCB0)
                // via bounded TryEnterCriticalSection spin (50ms) for strict DX11 ImmediateContext safety
                // without deadlock risk on an anomalous state.
                const std::uintptr_t csAddr = cD3D + kOffD3DRenderContextCs;
                bool csAcquired = false;
                if (IsValidUserPtr(csAddr)) {
                    auto* cs = reinterpret_cast<CRITICAL_SECTION*>(csAddr);
                    const std::uint64_t lockDeadline = ::GetTickCount64() + 50ULL;
                    for (;;) {
                        if (::TryEnterCriticalSection(cs) != FALSE) {
                            lockedCs   = cs;
                            csAcquired = true;
                            break;
                        }
                        if (::GetTickCount64() >= lockDeadline) break;
                        ::Sleep(0);
                    }
                }
                if (csAcquired) {
                    auto* dev = reinterpret_cast<ID3D11Device*>(devRaw);
                    auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(ctxRaw);
                    ctx->Flush();

                    D3D11_QUERY_DESC qd{};
                    qd.Query     = D3D11_QUERY_EVENT;
                    qd.MiscFlags = 0U;
                    ID3D11Query* query = nullptr;
                    if (SUCCEEDED(dev->CreateQuery(&qd, &query)) && query) {
                        ctx->End(query);
                        ctx->Flush();

                        BOOL done = FALSE;
                        const std::uint64_t deadline = ::GetTickCount64() + 500ULL;
                        while (::GetTickCount64() < deadline) {
                            const HRESULT hr = ctx->GetData(query, &done, sizeof(done), 0U);
                            if (hr == S_OK && done != FALSE) {
                                completed = true;
                                break;
                            }
                            if (hr != S_FALSE) break;
                            ::Sleep(0);
                        }
                        query->Release();
                    }
                }
            }
        }
    })) {
        completed = false;
    }
    if (lockedCs) {
        if (!probe::Try([&]() {
            ::LeaveCriticalSection(lockedCs);
        })) {
        }
    }
    LeaveLocalSehProbe();
    return completed;
}

void SaveLiveCritSecsSEH(std::uintptr_t        exeBase,
                         const std::uintptr_t* snapAllocPtrs,
                         std::uint32_t         snapAllocPtrCount,
                         SavedCritSecs&        out) noexcept {
    out = SavedCritSecs{};
    if (!exeBase) return;
    auto isSnapshotted = [&](std::uintptr_t p) noexcept -> bool {
        for (std::uint32_t i = 0U; i < snapAllocPtrCount; ++i) {
            if (snapAllocPtrs[i] == p) return true;
        }
        return false;
    };
    auto recordAlloc = [&](std::uintptr_t a) noexcept {
        if (!IsValidUserPtr(a)) return;
        std::uintptr_t vft = 0U;
        if (!TryReadPtrSEH(a, vft)) return;
        const std::uint32_t hdrSz = GetSimAllocatorHeaderSize(exeBase, vft);
        if (hdrSz == 0U || hdrSz > kAllocHeaderSize) return;
        if (isSnapshotted(a)) {
            for (std::uint32_t j = 0U; j < out.snapAllocCount; ++j) {
                if (out.snapAllocs[j].ptr == a) return;
            }
            if (out.snapAllocCount >= 64U) return;
            auto& e = out.snapAllocs[out.snapAllocCount];
            e.ptr     = a;
            e.csCount = 0U;
            bool ok = true;
            for (std::size_t c = 0U; c < kAllocCsCount; ++c) {
                if (kAllocCsOffsets[c] + sizeof(CRITICAL_SECTION) > hdrSz) break;
                if (!SafeMemcpySEH(e.cs[c], reinterpret_cast<const void*>(a + kAllocCsOffsets[c]), sizeof(CRITICAL_SECTION))) {
                    ok = false;
                    break;
                }
                e.csCount = static_cast<std::uint32_t>(c + 1U);
            }
            if (ok && e.csCount > 0U) ++out.snapAllocCount;
        } else {
            for (std::uint32_t j = 0U; j < out.exclAllocCount; ++j) {
                if (out.exclAllocs[j].ptr == a) return;
            }
            if (out.exclAllocCount >= 64U) return;
            auto& e = out.exclAllocs[out.exclAllocCount];
            e.ptr        = a;
            e.headerSize = hdrSz;
            if (SafeMemcpySEH(e.header, reinterpret_cast<const void*>(a), hdrSz)) {
                ++out.exclAllocCount;
            }
        }
    };

    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        const auto* dtiTbl = reinterpret_cast<const volatile std::uintptr_t*>(exeBase + kRvaAllocatorTable);
        for (std::uint32_t slot = 0U; slot < kMaxArenaSlots; ++slot) {
            recordAlloc(dtiTbl[slot]);
        }
        std::uint32_t regCnt = *reinterpret_cast<const volatile std::uint32_t*>(exeBase + kRvaAllAllocCount);
        if (regCnt > 64U) regCnt = 64U;
        const auto* allTbl = reinterpret_cast<const volatile std::uintptr_t*>(exeBase + kRvaAllAllocTable);
        for (std::uint32_t i = 0U; i < regCnt; ++i) {
            recordAlloc(allTbl[i]);
        }
        std::uintptr_t nEffHeap = 0U;
        if (TryReadPtrSEH(exeBase + kRvaNEffectHeapAllocPtr, nEffHeap)) {
            recordAlloc(nEffHeap);
        }

        std::uintptr_t mgr = 0U;
        if (TryReadPtrSEH(exeBase + kRvaSWwiseManagerPtr, mgr) && IsValidUserPtr(mgr)) {
            bool ok = true;
            for (std::size_t c = 0U; c < kWwiseMgrCsCount; ++c) {
                if (!SafeMemcpySEH(out.wwiseCs[c], reinterpret_cast<const void*>(mgr + kWwiseMgrCsOffsets[c]), sizeof(CRITICAL_SECTION))) {
                    ok = false;
                    break;
                }
            }
            if (ok) out.wwiseMgrPtr = mgr;
        }

        // Pillar 4: `sSnowAttachManager` CS (`[sMhMain + 0xAF8A8] + 0x38`) & `sAppExt` CS (`[exe + 0x04CB8430] + 0x12D00`)
        std::uintptr_t mhMain = 0U;
        if (TryReadPtrSEH(exeBase + kRvaSMhMainPtr, mhMain) && IsValidUserPtr(mhMain)) {
            std::uintptr_t snowMgr = 0U;
            if (TryReadPtrSEH(mhMain + kOffMhMainSnowAttachMgr, snowMgr) && IsValidUserPtr(snowMgr) &&
                SafeMemcpySEH(out.snowAttachCs, reinterpret_cast<const void*>(snowMgr + 0x38U), sizeof(CRITICAL_SECTION))) {
                out.snowAttachPtr = snowMgr;
            }
        }
        std::uintptr_t appExt = 0U;
        if (TryReadPtrSEH(exeBase + kRvaSAppExtPtr, appExt) && IsValidUserPtr(appExt) &&
            SafeMemcpySEH(out.appExtCs, reinterpret_cast<const void*>(appExt + 0x12D00U), sizeof(CRITICAL_SECTION))) {
            out.appExtPtr = appExt;
        }
        std::uintptr_t sScene = 0U;
        if (TryReadPtrSEH(exeBase + kRvaSMhScenePtr, sScene) && IsValidUserPtr(sScene) &&
            SafeMemcpySEH(out.sceneCs08,  reinterpret_cast<const void*>(sScene + 0x008U), sizeof(CRITICAL_SECTION)) &&
            SafeMemcpySEH(out.sceneCs420, reinterpret_cast<const void*>(sScene + 0x420U), sizeof(CRITICAL_SECTION))) {
            out.sceneCsPtr = sScene;
        }
    })) {
    }
    LeaveLocalSehProbe();
}

bool RestoreLiveCritSecsSEH(const SavedCritSecs& saved) noexcept {
    bool ok = true;
    for (std::uint32_t i = 0U; i < saved.snapAllocCount; ++i) {
        const auto& e = saved.snapAllocs[i];
        if (!IsValidUserPtr(e.ptr)) continue;
        const std::uint32_t cnt = (e.csCount <= kAllocCsCount) ? e.csCount : static_cast<std::uint32_t>(kAllocCsCount);
        for (std::uint32_t c = 0U; c < cnt; ++c) {
            std::uint64_t dbg = 0ULL;
            std::memcpy(&dbg, e.cs[c], sizeof(dbg));
            if (dbg != 0ULL) {
                if (!SafeMemcpySEH(reinterpret_cast<void*>(e.ptr + kAllocCsOffsets[c]), e.cs[c], sizeof(CRITICAL_SECTION))) {
                    ok = false;
                }
            }
        }
    }
    for (std::uint32_t i = 0U; i < saved.exclAllocCount; ++i) {
        const auto& e = saved.exclAllocs[i];
        if (!IsValidUserPtr(e.ptr) || e.headerSize == 0U || e.headerSize > kAllocHeaderSize) continue;
        if (!SafeMemcpySEH(reinterpret_cast<void*>(e.ptr), e.header, e.headerSize)) {
            ok = false;
        }
    }
    if (IsValidUserPtr(saved.wwiseMgrPtr)) {
        for (std::size_t c = 0U; c < kWwiseMgrCsCount; ++c) {
            if (!SafeMemcpySEH(reinterpret_cast<void*>(saved.wwiseMgrPtr + kWwiseMgrCsOffsets[c]),
                               saved.wwiseCs[c], sizeof(CRITICAL_SECTION))) {
                ok = false;
            }
        }
    }
    if (IsValidUserPtr(saved.snowAttachPtr)) {
        if (!SafeMemcpySEH(reinterpret_cast<void*>(saved.snowAttachPtr + 0x38U),
                           saved.snowAttachCs, sizeof(CRITICAL_SECTION))) {
            ok = false;
        }
    }
    if (IsValidUserPtr(saved.appExtPtr)) {
        if (!SafeMemcpySEH(reinterpret_cast<void*>(saved.appExtPtr + 0x12D00U),
                           saved.appExtCs, sizeof(CRITICAL_SECTION))) {
            ok = false;
        }
    }
    if (IsValidUserPtr(saved.sceneCsPtr)) {
        if (!SafeMemcpySEH(reinterpret_cast<void*>(saved.sceneCsPtr + 0x008U),
                           saved.sceneCs08, sizeof(CRITICAL_SECTION))) {
            ok = false;
        }
        if (!SafeMemcpySEH(reinterpret_cast<void*>(saved.sceneCsPtr + 0x420U),
                           saved.sceneCs420, sizeof(CRITICAL_SECTION))) {
            ok = false;
        }
    }
    return ok;
}

void SaveRenderSpansSEH(std::uintptr_t       exeBase,
                        std::uint8_t*        outCD3D,
                        std::uintptr_t&      outCD3DPtr,
                        SMhRenderLiveSpans&  outRender,
                        SPrimitiveLiveSpans& outPrim,
                        std::uint8_t*        outResTail,
                        std::uintptr_t&      outResPtr) noexcept {
    outCD3DPtr = 0U;
    outResPtr  = 0U;
    outRender  = SMhRenderLiveSpans{};
    outPrim    = SPrimitiveLiveSpans{};

    std::uintptr_t sRender = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) && IsValidUserPtr(sRender)) {
        outRender.ptr   = sRender;
        outRender.valid =
            SafeMemcpySEH(outRender.s08,    reinterpret_cast<const void*>(sRender + 0x08U),    sizeof(outRender.s08)) &&
            SafeMemcpySEH(outRender.s78,    reinterpret_cast<const void*>(sRender + 0x78U),    sizeof(outRender.s78)) &&
            SafeMemcpySEH(outRender.s90,    reinterpret_cast<const void*>(sRender + 0x90U),    sizeof(outRender.s90)) &&
            SafeMemcpySEH(outRender.s1B8,   reinterpret_cast<const void*>(sRender + 0x1B8U),   sizeof(outRender.s1B8)) &&
            SafeMemcpySEH(outRender.s1F0,   reinterpret_cast<const void*>(sRender + 0x1F0U),   sizeof(outRender.s1F0)) &&
            SafeMemcpySEH(outRender.s1F200, reinterpret_cast<const void*>(sRender + 0x1F200U), sizeof(outRender.s1F200)) &&
            SafeMemcpySEH(outRender.s7AF78, reinterpret_cast<const void*>(sRender + 0x7AF78U), sizeof(outRender.s7AF78));
        std::uint32_t dqCnt = 0U;
        if (outRender.valid && TryReadU32SEH(sRender + 0x3F650U, dqCnt)) {
            if (dqCnt > kMaxRenderDestroyQ) dqCnt = kMaxRenderDestroyQ;
            if (dqCnt > 0U) {
                if (SafeMemcpySEH(g_liveRenderDestroyQ,
                                  reinterpret_cast<const void*>(sRender + 0x1F5F8U),
                                  static_cast<std::size_t>(dqCnt) * sizeof(std::uintptr_t))) {
                    outRender.destroyQCount = dqCnt;
                } else {
                    outRender.destroyQCount = 0U;
                }
            } else {
                outRender.destroyQCount = 0U;
            }
        }
    }

    std::uintptr_t cD3D = 0U;
    if (!TryReadPtrSEH(exeBase + kRvaCD3DRenderPtr, cD3D) || !IsValidUserPtr(cD3D)) {
        if (IsValidUserPtr(sRender)) (void)TryReadPtrSEH(sRender + kOffRenderD3DPtr, cD3D);
    }
    if (outCD3D && IsValidUserPtr(cD3D) &&
        SafeMemcpySEH(outCD3D, reinterpret_cast<const void*>(cD3D), kCD3DRenderSize)) {
        outCD3DPtr = cD3D;
    }

    std::uintptr_t sPrim = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSPrimitivePtr, sPrim) && IsValidUserPtr(sPrim)) {
        outPrim.ptr   = sPrim;
        outPrim.valid =
            SafeMemcpySEH(outPrim.s38,     reinterpret_cast<const void*>(sPrim + 0x38U),    sizeof(outPrim.s38)) &&
            SafeMemcpySEH(outPrim.csC8230, reinterpret_cast<const void*>(sPrim + 0xC8230U), sizeof(outPrim.csC8230)) &&
            SafeMemcpySEH(outPrim.sC8260,  reinterpret_cast<const void*>(sPrim + 0xC8260U), sizeof(outPrim.sC8260));

        std::uintptr_t primGpu = 0U;
        if (TryReadPtrSEH(sPrim + 0xC81E0U, primGpu) && IsValidUserPtr(primGpu)) {
            outPrim.primGpuPtr   = primGpu;
            outPrim.primGpuValid =
                SafeMemcpySEH(outPrim.gpuRings,    reinterpret_cast<const void*>(primGpu + 0xB0U),    sizeof(outPrim.gpuRings)) &&
                SafeMemcpySEH(outPrim.gpuPingPong, reinterpret_cast<const void*>(primGpu + 0x170U),   sizeof(outPrim.gpuPingPong)) &&
                SafeMemcpySEH(outPrim.gpuCs,       reinterpret_cast<const void*>(primGpu + 0x26298U), sizeof(outPrim.gpuCs));
        }

        std::uintptr_t primPhys = 0U;
        if (TryReadPtrSEH(sPrim + 0xC81E8U, primPhys) && IsValidUserPtr(primPhys)) {
            outPrim.primPhysPtr   = primPhys;
            outPrim.primPhysValid =
                SafeMemcpySEH(outPrim.physRing, reinterpret_cast<const void*>(primPhys + 0x80U), sizeof(outPrim.physRing));
        }

        std::uintptr_t primTube = 0U;
        if (TryReadPtrSEH(sPrim + 0xC8208U, primTube) && IsValidUserPtr(primTube)) {
            outPrim.primTubePtr   = primTube;
            outPrim.primTubeValid =
                SafeMemcpySEH(outPrim.tubeRing, reinterpret_cast<const void*>(primTube + 0x28U), sizeof(outPrim.tubeRing));
        }

        std::uintptr_t primLayout = 0U;
        if (TryReadPtrSEH(sPrim + 0xC8210U, primLayout) && IsValidUserPtr(primLayout)) {
            outPrim.primLayoutPtr   = primLayout;
            outPrim.primLayoutValid =
                SafeMemcpySEH(outPrim.layoutCs,   reinterpret_cast<const void*>(primLayout + 0x08U),  sizeof(outPrim.layoutCs)) &&
                SafeMemcpySEH(outPrim.layoutRing, reinterpret_cast<const void*>(primLayout + 0x640U), sizeof(outPrim.layoutRing));
        }

        std::uintptr_t primOcc = 0U;
        if (TryReadPtrSEH(sPrim + 0xC81F0U, primOcc) && IsValidUserPtr(primOcc)) {
            outPrim.primOccPtr   = primOcc;
            outPrim.primOccValid =
                SafeMemcpySEH(outPrim.occBufs, reinterpret_cast<const void*>(primOcc + 0x08U), sizeof(outPrim.occBufs));
        }

        std::uintptr_t primShape = 0U;
        if (TryReadPtrSEH(sPrim + 0xC81F8U, primShape) && IsValidUserPtr(primShape)) {
            outPrim.primShapePtr   = primShape;
            outPrim.primShapeValid =
                SafeMemcpySEH(outPrim.shapeBufs, reinterpret_cast<const void*>(primShape + 0x18U),   sizeof(outPrim.shapeBufs)) &&
                SafeMemcpySEH(outPrim.shapeCs,   reinterpret_cast<const void*>(primShape + 0x1848U), sizeof(outPrim.shapeCs));
        }

        std::uintptr_t primData = 0U;
        if (TryReadPtrSEH(sPrim + 0xC8200U, primData) && IsValidUserPtr(primData)) {
            outPrim.primDataPtr   = primData;
            outPrim.primDataValid =
                SafeMemcpySEH(outPrim.dataBuf, reinterpret_cast<const void*>(primData + 0x10U), sizeof(outPrim.dataBuf));
        }
    }

    std::uintptr_t sGui = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhGuiPtr, sGui) && IsValidUserPtr(sGui)) {
        outPrim.guiPtr   = sGui;
        outPrim.guiValid =
            SafeMemcpySEH(outPrim.guiIdx,    reinterpret_cast<const void*>(sGui + 0x104U), sizeof(outPrim.guiIdx)) &&
            SafeMemcpySEH(outPrim.guiVbRing, reinterpret_cast<const void*>(sGui + 0x118U), sizeof(outPrim.guiVbRing)) &&
            SafeMemcpySEH(outPrim.guiIbRing, reinterpret_cast<const void*>(sGui + 0x168U), sizeof(outPrim.guiIbRing));
    }

    std::uintptr_t sScene = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhScenePtr, sScene) && IsValidUserPtr(sScene)) {
        outPrim.scenePtr   = sScene;
        outPrim.sceneValid =
            SafeMemcpySEH(outPrim.sceneRingA, reinterpret_cast<const void*>(sScene + 0x55B0U), sizeof(outPrim.sceneRingA)) &&
            TryReadU32SEH(sScene + 0x55DCU, outPrim.sceneRingAIdx) &&
            SafeMemcpySEH(outPrim.sceneRingB, reinterpret_cast<const void*>(sScene + 0xEB00U), sizeof(outPrim.sceneRingB)) &&
            TryReadU32SEH(sScene + 0xEB28U, outPrim.sceneRingBIdx);
        // R3: Save live `uOcean` 3-slot DX11 dynamic rings (`sMhScene + 0xEB50[0..[+0xEB98])`)
        std::uint32_t rawOceanCnt = 0U;
        if (TryReadU32SEH(sScene + 0xEB98U, rawOceanCnt)) {
            const std::int32_t signedCnt = static_cast<std::int32_t>(rawOceanCnt);
            if (signedCnt > 0) {
                std::uint32_t cnt = static_cast<std::uint32_t>(signedCnt);
                if (cnt > SPrimitiveLiveSpans::kMaxSavedOceans) cnt = SPrimitiveLiveSpans::kMaxSavedOceans;
                for (std::uint32_t i = 0U; i < cnt; ++i) {
                    std::uintptr_t oceanPtr = 0U;
                    if (!TryReadPtrSEH(sScene + 0xEB50U + static_cast<std::size_t>(i) * sizeof(std::uintptr_t), oceanPtr) ||
                        !IsValidUserPtr(oceanPtr)) {
                        continue;
                    }
                    auto& dst = outPrim.oceans[outPrim.oceanCount];
                    dst = SPrimitiveLiveSpans::SavedOceanRing{};
                    if (SafeMemcpySEH(dst.ring460,   reinterpret_cast<const void*>(oceanPtr + 0x460U), sizeof(dst.ring460)) &&
                        SafeMemcpySEH(dst.mapped478, reinterpret_cast<const void*>(oceanPtr + 0x478U), sizeof(dst.mapped478)) &&
                        TryReadU32SEH(oceanPtr + 0x488U, dst.ringIdx488) &&
                        SafeMemcpySEH(dst.ring490,   reinterpret_cast<const void*>(oceanPtr + 0x490U), sizeof(dst.ring490))) {
                        dst.oceanPtr = oceanPtr;
                        ++outPrim.oceanCount;
                    }
                }
            }
        }
    }

    std::uintptr_t sInst = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhInstancingPtr, sInst) && IsValidUserPtr(sInst)) {
        outPrim.instPtr   = sInst;
        outPrim.instValid =
            SafeMemcpySEH(outPrim.instRing1, reinterpret_cast<const void*>(sInst + 0x048U), sizeof(outPrim.instRing1)) &&
            SafeMemcpySEH(outPrim.instRing2, reinterpret_cast<const void*>(sInst + 0x0A0U), sizeof(outPrim.instRing2)) &&
            SafeMemcpySEH(outPrim.instRing3, reinterpret_cast<const void*>(sInst + 0x0F0U), sizeof(outPrim.instRing3));
    }

    std::uintptr_t sTree = 0U;
    std::uintptr_t mhMain = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhMainPtr, mhMain) && IsValidUserPtr(mhMain)) {
        (void)TryReadPtrSEH(mhMain + kOffMhMainSpeedTree, sTree);
    }
    if (!IsValidUserPtr(sTree)) {
        (void)TryReadPtrSEH(exeBase + kRvaSSpeedTreePtr, sTree);
    }
    if (IsValidUserPtr(sTree)) {
        outPrim.speedTreePtr   = sTree;
        outPrim.speedTreeValid =
            SafeMemcpySEH(outPrim.speedTreeRings, reinterpret_cast<const void*>(sTree + 0x080U), sizeof(outPrim.speedTreeRings));
    }

    std::uintptr_t sRes = 0U;
    if (outResTail && TryReadPtrSEH(exeBase + kRvaSMhResourcePtr, sRes) && IsValidUserPtr(sRes)) {
        if (SafeMemcpySEH(outResTail, reinterpret_cast<const void*>(sRes + kOffResLiveTailStart), kResLiveTailSize)) {
            outResPtr = sRes;
        }
    }
}

void RearmGuiTextureAtlasesSEH(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return;
    std::uintptr_t fontMgr = 0U;
    if (TryReadPtrSEH(exeBase + kRvaOutlineFontMgrPtr, fontMgr) && IsValidUserPtr(fontMgr)) {
        RearmAtlasVectorSEH(fontMgr, 0x100U, 0x108U);
        RearmAtlasVectorSEH(fontMgr, 0x0E0U, 0x0E8U);
    }
    std::uintptr_t sdfMgr = 0U;
    if (TryReadPtrSEH(exeBase + kRvaDistanceFieldMgrPtr, sdfMgr) && IsValidUserPtr(sdfMgr)) {
        RearmAtlasVectorSEH(sdfMgr, 0x0F0U, 0x0F8U);
        RearmAtlasVectorSEH(sdfMgr, 0x0D0U, 0x0D8U);
    }
}

bool RebirthPrimitiveGpuEmittersInPlace(std::uint8_t* pg) noexcept {
    if (!pg) return false;

    constexpr std::uint32_t kMaxGpuEmitters     = 0x400U;   // 1024 emitters (`+0x44`)
    constexpr std::size_t   kOffPendingCount    = 0x001C8U; // int32_t
    constexpr std::size_t   kOffActiveCount     = 0x001CCU; // int32_t
    constexpr std::size_t   kOffByteCounters    = 0x001D0U; // 9 uint32_t counters: +0x1D0..+0x1F3 (incl. +0x1EC & +0x1F0)
    constexpr std::size_t   kByteCounterCount   = 9U;
    constexpr std::size_t   kOffEmittersArray   = 0x061F8U; // gEmitters[1024], stride 0x74
    constexpr std::size_t   kEmitterStride      = 0x00074U;
    constexpr std::size_t   kOffEmitterFlags    = 0x00050U; // +0x6248 + id * 0x74
    constexpr std::size_t   kOffActiveIds       = 0x241F8U; // int32_t[1024]
    constexpr std::size_t   kOffPendingIds      = 0x251F8U; // int32_t[1024]
    constexpr std::size_t   kOffGpuInitialized  = 0x2D2C0U; // uint8_t

    std::uint32_t oldPending = 0U;
    std::uint32_t oldActive  = 0U;
    std::memcpy(&oldPending, pg + kOffPendingCount, sizeof(oldPending));
    std::memcpy(&oldActive,  pg + kOffActiveCount,  sizeof(oldActive));
    if (oldPending > kMaxGpuEmitters || oldActive > kMaxGpuEmitters ||
        (oldActive + oldPending) > kMaxGpuEmitters) {
        return false;
    }

    auto* const activeIds  = reinterpret_cast<std::int32_t*>(pg + kOffActiveIds);
    auto* const pendingIds = reinterpret_cast<std::int32_t*>(pg + kOffPendingIds);

    // Pre-validate every active emitter ID before mutating anything.
    for (std::uint32_t i = 0U; i < oldActive; ++i) {
        const std::int32_t id = activeIds[i];
        if (id < 0 || static_cast<std::uint32_t>(id) >= kMaxGpuEmitters) {
            return false;
        }
    }

    // Preserve deterministic commit order: T0 active emitters first, then T0 pending emitters.
    if (oldActive > 0U && oldPending > 0U) {
        std::memmove(pendingIds + oldActive, pendingIds, static_cast<std::size_t>(oldPending) * sizeof(std::int32_t));
    }

    for (std::uint32_t i = 0U; i < oldActive; ++i) {
        const std::int32_t id = activeIds[i];
        activeIds[i] = -1;

        std::uint8_t* const em = pg + kOffEmittersArray + static_cast<std::size_t>(id) * kEmitterStride;
        std::uint32_t oldFlags = 0U;
        std::memcpy(&oldFlags, em + kOffEmitterFlags, sizeof(oldFlags));

        // Match `allocEmitter @ 0x14268ECC9`: zero the full 0x74-byte emitter slot.
        std::memset(em, 0, kEmitterStride);

        // If already `freeEmitter`'d at T0 (BIT 1 or BIT 2 set), set `BIT 2 (READY_TO_REAP)` matching
        // `freeEmitter @ 0x14268F529` when `BIT 0 == 0` so `compact @ 0x14268F25E` cleanly returns
        // `id` to `freeIdStack (+0x231F8)` before `commitNewEmitters` with zero VRAM copy!
        if ((oldFlags & 0x06U) != 0U) {
            const std::uint32_t reapFlags = (oldFlags & 0x06U) | 0x04U;
            std::memcpy(em + kOffEmitterFlags, &reapFlags, sizeof(reapFlags));
        }

        pendingIds[i] = id;
    }

    // Conserve `activeCount + pendingCount` so `freeIdStack (+0x231F8)` top index is 100% intact!
    const std::uint32_t zeroActive = 0U;
    const std::uint32_t newPending = oldActive + oldPending;
    std::memcpy(pg + kOffActiveCount,  &zeroActive, sizeof(zeroActive));
    std::memcpy(pg + kOffPendingCount, &newPending, sizeof(newPending));

    // Zero all 9 allocation / compact / unused-index high-water counters (+0x1D0..+0x1F0, incl. +0x1F0 = 0).
    std::memset(pg + kOffByteCounters, 0, kByteCounterCount * sizeof(std::uint32_t));

    // Force `CSClearSystem` + `CSClearParticles` + `CSFillUnusedIndexBuffer` on next `dispatchCompute`.
    pg[kOffGpuInitialized] = 0U;
    return true;
}

bool RebirthPrimitiveGpuEmittersSEH(std::uintptr_t primGpu) noexcept {
    if (!IsValidUserPtr(primGpu)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        ok = RebirthPrimitiveGpuEmittersInPlace(reinterpret_cast<std::uint8_t*>(primGpu));
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool RestoreRenderSpansSEH(const std::uint8_t*        savedCD3D,
                           std::uintptr_t             cD3DPtr,
                           const SMhRenderLiveSpans&  savedRender,
                           const SPrimitiveLiveSpans& savedPrim,
                           const std::uint8_t*        savedResTail,
                           std::uintptr_t             sResPtr) noexcept {
    bool ok = true;
    auto chk = [&](bool r) noexcept { if (!r) ok = false; };

    if (savedCD3D && IsValidUserPtr(cD3DPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(cD3DPtr), savedCD3D, kCD3DRenderSize));
    }
    if (savedRender.valid && IsValidUserPtr(savedRender.ptr)) {
        const std::uintptr_t sR = savedRender.ptr;
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x08U),    savedRender.s08,    sizeof(savedRender.s08)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x78U),    savedRender.s78,    sizeof(savedRender.s78)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x90U),    savedRender.s90,    sizeof(savedRender.s90)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x1B8U),   savedRender.s1B8,   sizeof(savedRender.s1B8)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x1F0U),   savedRender.s1F0,   sizeof(savedRender.s1F0)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x1F200U), savedRender.s1F200, sizeof(savedRender.s1F200)));
        if (savedRender.destroyQCount > 0U) {
            chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x1F5F8U),
                              g_liveRenderDestroyQ,
                              static_cast<std::size_t>(savedRender.destroyQCount) * sizeof(std::uintptr_t)));
        }
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x3F650U), &savedRender.destroyQCount, sizeof(savedRender.destroyQCount)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sR + 0x7AF78U), savedRender.s7AF78, sizeof(savedRender.s7AF78)));
    }
    if (savedPrim.valid && IsValidUserPtr(savedPrim.ptr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.ptr + 0x38U),    savedPrim.s38,     sizeof(savedPrim.s38)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.ptr + 0xC8230U), savedPrim.csC8230, sizeof(savedPrim.csC8230)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.ptr + 0xC8260U), savedPrim.sC8260,  sizeof(savedPrim.sC8260)));
        // NOTE: Do NOT zero sPrimitive+0xC8218 (intrusive cUnitPtr<uToneMapFilter>): both sPrimitive
        // and uToneMapFilter are restored atomically to T0, so zeroing +0xC8218 without unlinking
        // +0xC8220/+0xC8228 corrupts uToneMapFilter's intrusive weak-list on subsequent endFrame.
    }
    if (savedPrim.primGpuValid && IsValidUserPtr(savedPrim.primGpuPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primGpuPtr + 0xB0U),    savedPrim.gpuRings,    sizeof(savedPrim.gpuRings)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primGpuPtr + 0x170U),   savedPrim.gpuPingPong, sizeof(savedPrim.gpuPingPong)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primGpuPtr + 0x26298U), savedPrim.gpuCs,       sizeof(savedPrim.gpuCs)));
        // #494/#495: Full 100%-vanilla `nPrim::PrimitiveGpu` emitter re-birth conservation!
        chk(RebirthPrimitiveGpuEmittersSEH(savedPrim.primGpuPtr));
    }
    if (savedPrim.primPhysValid && IsValidUserPtr(savedPrim.primPhysPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primPhysPtr + 0x80U), savedPrim.physRing, sizeof(savedPrim.physRing)));
    }
    if (savedPrim.primTubeValid && IsValidUserPtr(savedPrim.primTubePtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primTubePtr + 0x28U), savedPrim.tubeRing, sizeof(savedPrim.tubeRing)));
    }
    if (savedPrim.primLayoutValid && IsValidUserPtr(savedPrim.primLayoutPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primLayoutPtr + 0x08U),  savedPrim.layoutCs,   sizeof(savedPrim.layoutCs)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primLayoutPtr + 0x640U), savedPrim.layoutRing, sizeof(savedPrim.layoutRing)));
    }
    if (savedPrim.primOccValid && IsValidUserPtr(savedPrim.primOccPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primOccPtr + 0x08U), savedPrim.occBufs, sizeof(savedPrim.occBufs)));
    }
    if (savedPrim.primShapeValid && IsValidUserPtr(savedPrim.primShapePtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primShapePtr + 0x18U),   savedPrim.shapeBufs, sizeof(savedPrim.shapeBufs)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primShapePtr + 0x1848U), savedPrim.shapeCs,   sizeof(savedPrim.shapeCs)));
    }
    if (savedPrim.primDataValid && IsValidUserPtr(savedPrim.primDataPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.primDataPtr + 0x10U), savedPrim.dataBuf, sizeof(savedPrim.dataBuf)));
    }
    if (savedPrim.guiValid && IsValidUserPtr(savedPrim.guiPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.guiPtr + 0x104U), savedPrim.guiIdx,    sizeof(savedPrim.guiIdx)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.guiPtr + 0x118U), savedPrim.guiVbRing, sizeof(savedPrim.guiVbRing)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.guiPtr + 0x168U), savedPrim.guiIbRing, sizeof(savedPrim.guiIbRing)));
    }
    if (savedPrim.sceneValid && IsValidUserPtr(savedPrim.scenePtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.scenePtr + 0x55B0U), savedPrim.sceneRingA, sizeof(savedPrim.sceneRingA)));
        chk(TryWriteU32SEH(savedPrim.scenePtr + 0x55DCU, savedPrim.sceneRingAIdx));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.scenePtr + 0xEB00U), savedPrim.sceneRingB, sizeof(savedPrim.sceneRingB)));
        chk(TryWriteU32SEH(savedPrim.scenePtr + 0xEB28U, savedPrim.sceneRingBIdx));
        // R3: Restore live `uOcean` rings ONLY for oceans still present in restored T0 `sMhScene + 0xEB50`
        if (savedPrim.oceanCount > 0U) {
            std::uintptr_t t0Oceans[SPrimitiveLiveSpans::kMaxSavedOceans]{};
            std::uint32_t  t0OceanCnt = 0U;
            std::uint32_t  rawT0Cnt   = 0U;
            if (TryReadU32SEH(savedPrim.scenePtr + 0xEB98U, rawT0Cnt)) {
                const std::int32_t signedT0 = static_cast<std::int32_t>(rawT0Cnt);
                if (signedT0 > 0) {
                    t0OceanCnt = static_cast<std::uint32_t>(signedT0);
                    if (t0OceanCnt > SPrimitiveLiveSpans::kMaxSavedOceans) t0OceanCnt = SPrimitiveLiveSpans::kMaxSavedOceans;
                    for (std::uint32_t j = 0U; j < t0OceanCnt; ++j) {
                        (void)TryReadPtrSEH(savedPrim.scenePtr + 0xEB50U + static_cast<std::size_t>(j) * sizeof(std::uintptr_t), t0Oceans[j]);
                    }
                }
            }
            const std::uint32_t savedCnt = (savedPrim.oceanCount <= SPrimitiveLiveSpans::kMaxSavedOceans)
                                               ? savedPrim.oceanCount
                                               : SPrimitiveLiveSpans::kMaxSavedOceans;
            for (std::uint32_t i = 0U; i < savedCnt; ++i) {
                const auto& e = savedPrim.oceans[i];
                if (!IsValidUserPtr(e.oceanPtr)) continue;
                bool stillPresent = false;
                for (std::uint32_t j = 0U; j < t0OceanCnt; ++j) {
                    if (t0Oceans[j] == e.oceanPtr) {
                        stillPresent = true;
                        break;
                    }
                }
                if (!stillPresent) continue;
                chk(SafeMemcpySEH(reinterpret_cast<void*>(e.oceanPtr + 0x460U), e.ring460,   sizeof(e.ring460)));
                chk(SafeMemcpySEH(reinterpret_cast<void*>(e.oceanPtr + 0x478U), e.mapped478, sizeof(e.mapped478)));
                chk(TryWriteU32SEH(e.oceanPtr + 0x488U, e.ringIdx488));
                chk(SafeMemcpySEH(reinterpret_cast<void*>(e.oceanPtr + 0x490U), e.ring490,   sizeof(e.ring490)));
            }
        }
    }
    if (savedPrim.instValid && IsValidUserPtr(savedPrim.instPtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.instPtr + 0x048U), savedPrim.instRing1, sizeof(savedPrim.instRing1)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.instPtr + 0x0A0U), savedPrim.instRing2, sizeof(savedPrim.instRing2)));
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.instPtr + 0x0F0U), savedPrim.instRing3, sizeof(savedPrim.instRing3)));
    }
    if (savedPrim.speedTreeValid && IsValidUserPtr(savedPrim.speedTreePtr)) {
        chk(SafeMemcpySEH(reinterpret_cast<void*>(savedPrim.speedTreePtr + 0x080U), savedPrim.speedTreeRings, sizeof(savedPrim.speedTreeRings)));
    }
    if (savedResTail && IsValidUserPtr(sResPtr)) {
        // Never overwrite the live CRITICAL_SECTION at sMhResource + 0x2193B8 (held by
        // ScopedRewindThreadGates and potentially contended by monitor thread 0x1422213D0).
        constexpr std::size_t kCsRelOff = kOffResMonitorCs - kOffResLiveTailStart;
        constexpr std::size_t kCsEndRel = kCsRelOff + sizeof(CRITICAL_SECTION);
        chk(SafeMemcpySEH(reinterpret_cast<void*>(sResPtr + kOffResLiveTailStart),
                          savedResTail, kCsRelOff));
        if constexpr (kCsEndRel < kResLiveTailSize) {
            chk(SafeMemcpySEH(reinterpret_cast<void*>(sResPtr + kOffResLiveTailStart + kCsEndRel),
                              savedResTail + kCsEndRel, kResLiveTailSize - kCsEndRel));
        }
    }
    return ok;
}

bool PreflightValidateRenderOverlaysSEH(std::uintptr_t    exeBase,
                                        PreflightFailure& outFail) noexcept {
    std::uintptr_t sRender = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) && IsValidUserPtr(sRender)) {
        if (!IsSpanCommittedAccessible(sRender + 0x1F200U, 0x360U, true) ||
            !IsSpanCommittedAccessible(sRender + 0x7AF78U, 0x788U, true)) {
            outFail.kind  = "overlay_sMhRender";
            outFail.slot  = 0x21U;
            outFail.base  = sRender;
            outFail.bytes = 0x7B700U;
            return false;
        }
    }
    std::uintptr_t cD3D = 0U;
    if (TryReadPtrSEH(exeBase + kRvaCD3DRenderPtr, cD3D) && IsValidUserPtr(cD3D)) {
        if (!IsSpanCommittedAccessible(cD3D, kCD3DRenderSize, true)) {
            outFail.kind  = "overlay_cD3DRender";
            outFail.slot  = 0x21U;
            outFail.base  = cD3D;
            outFail.bytes = kCD3DRenderSize;
            return false;
        }
    }
    std::uintptr_t sRes = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhResourcePtr, sRes) && IsValidUserPtr(sRes)) {
        if (!IsSpanCommittedAccessible(sRes + kOffResLiveTailStart, kResLiveTailSize, true)) {
            outFail.kind  = "overlay_sMhResource";
            outFail.slot  = 0x21U;
            outFail.base  = sRes + kOffResLiveTailStart;
            outFail.bytes = kResLiveTailSize;
            return false;
        }
    }
    return true;
}

void RearmGuiDynamicVertexDirtyFlagsSEH(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return;
    std::uintptr_t sGui = 0U;
    if (!TryReadPtrSEH(exeBase + kRvaSMhGuiPtr, sGui) || !IsValidUserPtr(sGui)) return;
    std::uint32_t slotMask = 0U;
    if (!TryReadU32SEH(sGui + 0x100U, slotMask)) return;
    const std::uint32_t dirtyBits = (slotMask << 24U) & 0x07000000U;
    if (dirtyBits == 0U) return;
    // Matches `0x1422A9C57..0x1422A9CBB`: inline head nodes at `sGui + 0x138` (VB) & `sGui + 0x188` (IB),
    // singly-linked via `*(uintptr_t*)(node + 0x18)`, stamping `[node + 4]` bits 24..26.
    RearmGuiRingNodeListSEH(sGui + 0x138U, dirtyBits);
    RearmGuiRingNodeListSEH(sGui + 0x188U, dirtyBits);
}

DrawNeutralizeStats NeutralizeStaleDx11DrawListSEH(std::uintptr_t          exeBase,
                                                   std::uintptr_t          exeEnd,
                                                   const MhwTasBootRegion* exclRegs,
                                                   std::size_t             exclRegCount) noexcept {
    if (!exeBase) return DrawNeutralizeStats{};

    // Pillar D (S10): Build merged sorted excluded-VA intervals so we NEVER mutate any `op 0x12`
    // sub-list or `cDraw` command residing in watched sim RAM, and R2 can verify excluded spans!
    std::vector<ExclVaSpan> mergedExcl;
    if (exclRegs && exclRegCount > 0U) {
        try {
            mergedExcl.reserve(exclRegCount);
            for (std::size_t i = 0U; i < exclRegCount; ++i) {
                if (exclRegs[i].base != 0U && exclRegs[i].size > 0U &&
                    exclRegs[i].base + exclRegs[i].size > exclRegs[i].base) {
                    mergedExcl.push_back(ExclVaSpan{ exclRegs[i].base, exclRegs[i].base + exclRegs[i].size });
                }
            }
            if (mergedExcl.size() > 1U) {
                std::sort(mergedExcl.begin(), mergedExcl.end(),
                          [](const ExclVaSpan& a, const ExclVaSpan& b) noexcept { return a.lo < b.lo; });
                std::size_t wr = 0U;
                for (std::size_t rd = 1U; rd < mergedExcl.size(); ++rd) {
                    if (mergedExcl[rd].lo <= mergedExcl[wr].hi) {
                        if (mergedExcl[rd].hi > mergedExcl[wr].hi) {
                            mergedExcl[wr].hi = mergedExcl[rd].hi;
                        }
                    } else {
                        mergedExcl[++wr] = mergedExcl[rd];
                    }
                }
                mergedExcl.resize(wr + 1U);
            }
        } catch (...) {
            mergedExcl.clear();
        }
    }
    return NeutralizeStaleDx11DrawListCoreSEH(exeBase, exeEnd, mergedExcl.data(), mergedExcl.size());
}

void ArmGpuTemporalHistoryResetsSEH(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return;
    std::uintptr_t sRender = 0U;
    if (!TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) || !IsValidUserPtr(sRender)) return;

    // R1: Trigger `uTemporalAAFilter3::move @ 0x142597A78` -> `CSTemporalAA3_Reset` (`0x142596C2C`)
    (void)TryWriteU8SEH(sRender + kOffRenderContentScaleChanged, 1U);

    std::uintptr_t sScene = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhScenePtr, sScene) && IsValidUserPtr(sScene)) {
        std::uint32_t curFrame = 0U;
        if (TryReadU32SEH(sRender + kOffRenderFrameCounter, curFrame)) {
            const std::uint32_t nextFrame = curFrame + 1U;
            (void)TryWriteU32SEH(sScene + kOffSceneLumResetFrame, nextFrame); // CBLuminance.bClearHistory = 1
            (void)TryWriteU32SEH(sScene + kOffSceneGiResetFrame,  nextFrame); // fSpecularTemporalBlendRate = 0.0f
        }
        // NOTE: `sScene::move @ 0x14227D905/0C` zeroes both before `sCamera::draw`; we write them here
        // AND arm `g_pendingPostSceneTemporalReset` so `Hook_SMhRenderMove` PRE-`orig` re-stamps them!
        (void)TryWriteU8SEH(sScene + kOffSceneSslrResetFlag, 1U); // CBSSLR.bSSLRTemporalReset = 1
        (void)TryWriteU8SEH(sScene + kOffSceneHistResetFlag, 1U); // Temporal/checkerboard reset

        // R1 (paused-frame immediate TAA3 reset): `uFilter` registers itself in `sScene`'s 13 filter
        // buckets (`+0x68` ptrs / `+0xD8` counts, `0x14226CC03`/`0x14227968B`). Latch `[+0x178] = 1`
        // directly on any live `uTemporalAAFilter3` so even a paused exact-KF/LoadSlot/RenderSkip-exit
        // frame runs `CSTemporalAA3_Reset` without waiting for `uTemporalAAFilter3::move`!
        const std::uintptr_t taa3Vft = exeBase + kRvaUTemporalAAFilter3Vft;
        for (std::uint32_t b = 0U; b < kSceneFilterBucketCount; ++b) {
            std::uint32_t cnt = 0U;
            std::uintptr_t arr = 0U;
            if (!TryReadU32SEH(sScene + kOffSceneFilterCounts + static_cast<std::size_t>(b) * 4U, cnt) ||
                cnt == 0U || cnt > 4096U ||
                !TryReadPtrSEH(sScene + kOffSceneFilterBuckets + static_cast<std::size_t>(b) * sizeof(std::uintptr_t), arr) ||
                !IsValidUserPtr(arr)) {
                continue;
            }
            for (std::uint32_t i = 0U; i < cnt; ++i) {
                std::uintptr_t obj = 0U;
                std::uintptr_t vft = 0U;
                if (TryReadPtrSEH(arr + static_cast<std::size_t>(i) * sizeof(std::uintptr_t), obj) &&
                    IsValidUserPtr(obj) &&
                    TryReadPtrSEH(obj, vft) &&
                    vft == taa3Vft) {
                    (void)TryWriteU8SEH(obj + kOffTemporalAA3ResetFlag, 1U);
                }
            }
        }
    }

    std::uintptr_t cRenderScene = 0U;
    if (TryReadPtrSEH(sRender + kOffRenderScenePtr, cRenderScene) && IsValidUserPtr(cRenderScene)) {
        // R1: `uTemporalAAFilter @ 0x142595634` & GI/SHDiffuse/SSLR @ `0x1422862EA`
        (void)TryWriteU8SEH(cRenderScene + kOffRenderSceneTemporalReset, 1U);

        // R1: Temporal Upsampling reset (`[[cRenderScene + 0x628] + 0x158] = 1`, `0x14229C7B0..0x14229C82B`)
        std::uintptr_t tempUpsample = 0U;
        if (TryReadPtrSEH(cRenderScene + kOffRenderSceneTempUpsample, tempUpsample) && IsValidUserPtr(tempUpsample)) {
            (void)TryWriteU8SEH(tempUpsample + kOffTempUpsampleResetFlag, 1U);
        }

        // `sVolumeRenderer` `CSVRClearLuminance` (auto-cleared)
        std::uintptr_t vrTargets = 0U;
        if (TryReadPtrSEH(cRenderScene + kOffRenderSceneVrTargets, vrTargets) && IsValidUserPtr(vrTargets)) {
            (void)TryWriteU8SEH(vrTargets + kOffVrTargetsResetFlag, 1U);
        }
    }

    g_pendingPostSceneTemporalReset.store(true, std::memory_order_release);
    g_pendingActiveTaa3Reset.store(true, std::memory_order_release);
}

bool ConsumePostSceneTemporalHistoryResetsSEH(std::uintptr_t exeBase) noexcept {
    if (!g_pendingPostSceneTemporalReset.load(std::memory_order_acquire)) return false;
    if (!g_pendingPostSceneTemporalReset.exchange(false, std::memory_order_acq_rel)) return false;
    if (!exeBase) return false;

    std::uintptr_t sScene = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhScenePtr, sScene) && IsValidUserPtr(sScene)) {
        (void)TryWriteU8SEH(sScene + kOffSceneSslrResetFlag, 1U); // Re-arm after `sScene::move @ 0x14227D905`
        (void)TryWriteU8SEH(sScene + kOffSceneHistResetFlag, 1U); // Re-arm after `sScene::move @ 0x14227D90C`
    }

    std::uintptr_t sRender      = 0U;
    std::uintptr_t cRenderScene = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) && IsValidUserPtr(sRender) &&
        TryReadPtrSEH(sRender + kOffRenderScenePtr, cRenderScene) && IsValidUserPtr(cRenderScene)) {
        (void)TryWriteU8SEH(cRenderScene + kOffRenderSceneTemporalReset, 1U); // Verify still armed before `sCamera::draw`
    }
    return true;
}

bool ConsumeActiveTaa3ResetSEH(std::uintptr_t exeBase) noexcept {
    if (!g_pendingActiveTaa3Reset.load(std::memory_order_acquire)) return false;
    if (!g_pendingActiveTaa3Reset.exchange(false, std::memory_order_acq_rel)) return false;
    if (!exeBase) return false;

    std::uintptr_t sRender = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) && IsValidUserPtr(sRender)) {
        (void)TryWriteU8SEH(sRender + kOffRenderContentScaleChanged, 1U);
    }
    return true;
}

void ResetTemporalHistoryPendingFlags() noexcept {
    g_pendingPostSceneTemporalReset.store(false, std::memory_order_release);
    g_pendingActiveTaa3Reset.store(false, std::memory_order_release);
}

#if defined(TAS_UNIT_TESTS)
bool IsPendingPostSceneTemporalResetForTest() noexcept {
    return g_pendingPostSceneTemporalReset.load(std::memory_order_acquire);
}
bool IsPendingActiveTaa3ResetForTest() noexcept {
    return g_pendingActiveTaa3Reset.load(std::memory_order_acquire);
}
#endif

} // namespace mhw_state
