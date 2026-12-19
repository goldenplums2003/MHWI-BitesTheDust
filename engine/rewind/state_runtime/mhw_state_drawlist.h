#pragma once
// ============================================================================
//  MHW:I 15.23 Engine State Runtime — Pure DX11/DX12 `cDraw` List Neutralizer
//  - Zero `<windows.h>`, zero `<d3d11.h>`, zero TAS/MIRA dependencies.
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace mhw_state {

// ============================================================================
//  Verified MHW:I 15.23 `cDraw` Command Entry & Opcode Constants
// ============================================================================
inline constexpr std::uint32_t kDrawCopyToBackBufferSortKey = 0x8FFFFFFFU; // drawPass==0x11 && subKey==0x07FFFFFF (0x142297A22)
inline constexpr std::uint32_t kDrawOpMask                  = 0x1FU;
inline constexpr std::uint32_t kDrawOpBindCb                = 0x0BU; // SomeDrawStruct12::op_0x0B @ 0x14259E1E0 (barrier-only when +0x10==0)
inline constexpr std::uint32_t kDrawOpUpdateResource        = 0x0CU; // SomeDrawStruct::UpdateResource @ 0x142599BA0 (vft+0x80)
inline constexpr std::uint32_t kDrawOpCopySubresource       = 0x0DU; // SomeDrawStruct::CopySubresourceRegion @ 0x142598A20 (vft+0x88)
inline constexpr std::uint32_t kDrawOpNop                   = 0x11U; // Pure NOP on both DX11 (0x1422989D7) & DX12
inline constexpr std::uint32_t kDrawOpSubList               = 0x12U; // DX11 nested sub-list: +0x18=DrawCmdEntry*, +0x20=uint32_t count
inline constexpr std::uint32_t kDrawOpQuery                 = 0x13U; // DX11 BeginQuery/EndQuery (ONLY sMhRender::move 6-slot timestamp ring)
inline constexpr std::uint32_t kDrawOpBarrierSync           = 0x16U; // DX12 sync/async barrier op (always preserved)
inline constexpr std::uint32_t kDrawOpDlss                  = 0x17U; // DLSS / NGX pass
inline constexpr std::uint32_t kDrawPassPostProcessCopy     = 0x10U; // Pass 0x10 rdi -> RTScreen copy (0x1423C7AD6)

inline constexpr std::size_t   kDrawCmdOffBarrierPtr        = 0x08U; // DX12 singly-linked Barrier* list (0x14259BA50)
inline constexpr std::size_t   kDrawCmdOffOp0BCount         = 0x10U; // SomeDrawStruct12::op_0x0B loop count (0x14259E1E0)
inline constexpr std::size_t   kDrawSubListOffEntries       = 0x18U; // op 0x12 sub-list entry array ptr (0x1422988E6 & 0x1423CA809)
inline constexpr std::size_t   kDrawSubListOffCount         = 0x20U; // op 0x12 sub-list entry count (0x1422988F6 & 0x1423CA80D)

inline constexpr std::uint32_t kDrawNeutralizeMaxEntries    = 524288U;
inline constexpr std::uint32_t kDrawNeutralizeMaxSubDepth   = 16U;
inline constexpr std::size_t   kMaxPreserveComputeKeys      = 16U;

// Verified persistent drawPass != 0 compute shader sortKeys (#427):
//   - `WaterWaveComputeHeightMap` (0x1423F4820): DX12 async (dp=2, subKey=0) & DX11/sync (dp=5, subKey=0x07FFFFFE)
//   - DX12 async `cpUpdateBufferFromMesh` (0x140660EA0 / 0x1406614C0): dp=2, subKey=0x64 (0xC80 >> 5)
inline constexpr std::uint32_t kSortKeyWaterWaveDx12            = (0x02U << 27U) | 0x00000000U;
inline constexpr std::uint32_t kSortKeyWaterWaveDx11            = (0x05U << 27U) | 0x07FFFFFEU;
inline constexpr std::uint32_t kSortKeyCpUpdateBufFromMeshDx12  = (0x02U << 27U) | 0x00000064U;

struct DrawCmdEntry {
    std::uint32_t sortKey;
    std::uint32_t pad;
    void*         cmd;
};
static_assert(sizeof(DrawCmdEntry) == 16U, "DrawCmdEntry must match 16-byte MHW cDraw entry");

// Small exact-match set of persistent GPU particle/setup compute sortKeys
// (`sPrimitive_postMove` 0x15 + `CSMargeVertexFromSkinMesh` 0x5D + `nPrim_post1` 0x60 / 0x9F / 0xC3
// from `.rdata` 0x0354CB70U, plus WaterWave & DX12 cpUpdateBufferFromMesh).
struct PreserveComputeKeySet {
    std::uint32_t keys[kMaxPreserveComputeKeys]{};
    std::uint32_t count = 0U;

    static constexpr std::uint32_t PackSortKey(std::uint32_t drawPass, std::uint32_t subKey) noexcept {
        return ((drawPass & 0x1FU) << 27U) | (subKey & 0x07FFFFFFU);
    }

    void Clear() noexcept {
        count = 0U;
        for (std::size_t i = 0U; i < kMaxPreserveComputeKeys; ++i) {
            keys[i] = 0U;
        }
    }

    void Add(std::uint32_t sortKey) noexcept {
        if (sortKey == kDrawCopyToBackBufferSortKey) return;
        for (std::uint32_t i = 0U; i < count; ++i) {
            if (keys[i] == sortKey) return;
        }
        if (count < kMaxPreserveComputeKeys) {
            keys[count++] = sortKey;
        }
    }

    bool Contains(std::uint32_t sortKey) const noexcept {
        for (std::uint32_t i = 0U; i < count; ++i) {
            if (keys[i] == sortKey) return true;
        }
        return false;
    }
};

struct DrawNeutralizeStats {
    std::uint32_t visited            = 0U;
    std::uint32_t neutralizedToNop   = 0U; // rewritten to op 0x11
    std::uint32_t neutralizedBarrier = 0U; // DX12 with-barrier -> op 0x0B + *(u32*)(cmd+0x10)=0
    std::uint32_t preservedCopyToBb  = 0U; // sortKey == 0x8FFFFFFF
    std::uint32_t preservedCompute   = 0U; // 0x06/0x07/0x09 kept (drawPass==0 or PreserveComputeKeySet)
    std::uint32_t preservedOther     = 0U; // 0x0B..0x16 & other preserved ops
    std::uint32_t subListsDescended  = 0U; // DX11 op 0x12 sub-lists traversed
    std::uint32_t skippedInvalidPtr  = 0U; // rejected by ptrValidator
    bool          hitSafetyCap       = false;
};

inline std::uint32_t ExtractDrawPass(std::uint32_t sortKey) noexcept {
    return (sortKey >> 27U) & 0x1FU;
}

inline bool IsCopyToBackBufferEntry(std::uint32_t sortKey) noexcept {
    return sortKey == kDrawCopyToBackBufferSortKey;
}

inline void RewriteDrawCmdOp(void* cmd, std::uint32_t newOp) noexcept {
    auto* header = reinterpret_cast<std::uint32_t*>(cmd);
    *header = (*header & ~kDrawOpMask) | (newOp & kDrawOpMask);
}

inline bool ShouldNeutralizeDrawOp(std::uint32_t sortKey,
                                   std::uint32_t op,
                                   const PreserveComputeKeySet* preserveComputeKeys = nullptr) noexcept {
    if (IsCopyToBackBufferEntry(sortKey)) return false;
    // Pillar 2 Invariant 1 (#427): `drawPass == 0` is MHW's dedicated pre-scene persistent
    // GPU resource pass (PrecomputeEnvironmentBRDF, uSpecularProbe, mTextureStream, SnowShoveler,
    // Hermite LUTs, YuvConverter, Effect_RenderTerget, ComputeSkinning, SSCubeToIRM, SpeedTree).
    // NEVER neutralize ANY opcode (0x00..0x17) on `drawPass == 0`!
    if (ExtractDrawPass(sortKey) == 0U) return false;
    switch (op) {
        case 0x00U: // Draw
        case 0x01U: // DrawIndexed
        case 0x02U: // DrawInstanced
        case 0x03U: // DrawIndexedInstanced
        case 0x04U: // DrawInstancedIndirect
        case 0x05U: // DrawIndexedInstancedIndirect
        case 0x08U: // ClearRenderTarget / ClearDepthStencil
        case 0x0AU: // Blit / Resolve / CopyResourceRT
        case 0x17U: // DLSS / NGX
            return true;
        case 0x06U: // Dispatch
        case 0x07U: // DispatchIndirect
        case 0x09U: // ClearUAV (coupled with 0x06/0x07 so ClearUAV never runs without its Dispatch)
            if (preserveComputeKeys != nullptr && preserveComputeKeys->Contains(sortKey)) return false;
            return true;
        case kDrawOpCopySubresource: // 0x0D CopySubresourceRegion
            // #480: Pass 0x10 (`0x1423C7AD6`) switches from `op 0x00` upscale to `op 0x0D` 1:1 copy
            // whenever DynRes scale == 1.0f, overwriting `RTScreen (+0x460/+0x4A0)` with stale
            // un-upscaled `rdi` sub-rect margins & wiping HUD on skipped FF frames.
            // Preserves 100% of `drawPass == 0` (`TextureAtlas`, `.rdata[0x0C]` `sPrimitive::preUpdate`),
            // `PrimitiveGpuShapeMesh` (`op 0x0D` index upload on `dp != 0x10`), and `drawPass == 0x11`
            // (`SnowHeightPick`/`System_CopyToBackBuffer`).
            return ExtractDrawPass(sortKey) == kDrawPassPostProcessCopy;
        default:
            // Preserve state/upload/copy/sync ops 0x0B..0x16 (except Pass 0x10 op 0x0D above) and any unknown > 0x17
            return false;
    }
}

template <typename PtrValidator>
inline DrawNeutralizeStats NeutralizeDrawEntriesDx12(DrawCmdEntry* entries,
                                                     std::uint32_t count,
                                                     PtrValidator&& isValidPtr,
                                                     const PreserveComputeKeySet* preserveComputeKeys = nullptr,
                                                     std::uint32_t maxEntries = kDrawNeutralizeMaxEntries) noexcept {
    DrawNeutralizeStats st{};
    if (!entries || count == 0U) return st;
    if (!isValidPtr(reinterpret_cast<std::uintptr_t>(entries))) {
        ++st.skippedInvalidPtr;
        return st;
    }

    std::uint32_t limit = count;
    if (limit > maxEntries) {
        limit = maxEntries;
        st.hitSafetyCap = true;
    }

    for (std::uint32_t i = 0U; i < limit; ++i) {
        ++st.visited;
        void* const cmd = entries[i].cmd;
        if (!cmd || !isValidPtr(reinterpret_cast<std::uintptr_t>(cmd))) {
            ++st.skippedInvalidPtr;
            continue;
        }

        const std::uint32_t sortKey = entries[i].sortKey;
        const std::uint32_t op = (*reinterpret_cast<const std::uint32_t*>(cmd)) & kDrawOpMask;

        if (IsCopyToBackBufferEntry(sortKey)) {
            ++st.preservedCopyToBb;
            continue;
        }

        if (!ShouldNeutralizeDrawOp(sortKey, op, preserveComputeKeys)) {
            if (op == 0x06U || op == 0x07U || op == 0x09U) {
                ++st.preservedCompute;
            } else {
                ++st.preservedOther;
            }
            continue;
        }

        auto* const raw = reinterpret_cast<std::uint8_t*>(cmd);
        const std::uintptr_t barrierPtr = *reinterpret_cast<const std::uintptr_t*>(raw + kDrawCmdOffBarrierPtr);
        if (barrierPtr != 0U) {
            // Preserve DX12 resource barriers via SomeDrawStruct12::op_0x0B @ 0x14259E1E0:
            // emits/flushes cmd+0x08 barrier list, then checks *(u32*)(cmd+0x10) == 0 and returns!
            *reinterpret_cast<std::uint32_t*>(raw + kDrawCmdOffOp0BCount) = 0U;
            RewriteDrawCmdOp(cmd, kDrawOpBindCb);
            ++st.neutralizedBarrier;
        } else {
            RewriteDrawCmdOp(cmd, kDrawOpNop);
            ++st.neutralizedToNop;
        }
    }
    return st;
}

template <typename PtrValidator>
inline DrawNeutralizeStats NeutralizeDrawEntriesDx11(DrawCmdEntry* rootEntries,
                                                     std::uint32_t rootCount,
                                                     PtrValidator&& isValidPtr,
                                                     const PreserveComputeKeySet* preserveComputeKeys = nullptr,
                                                     std::uint32_t maxVisited = kDrawNeutralizeMaxEntries) noexcept {
    DrawNeutralizeStats st{};
    if (!rootEntries || rootCount == 0U) return st;
    if (!isValidPtr(reinterpret_cast<std::uintptr_t>(rootEntries))) {
        ++st.skippedInvalidPtr;
        return st;
    }

    struct StackFrame {
        DrawCmdEntry* entries;
        std::uint32_t index;
        std::uint32_t count;
    };
    StackFrame stack[kDrawNeutralizeMaxSubDepth]{};
    std::uint32_t sp = 1U;
    stack[0] = StackFrame{ rootEntries, 0U, rootCount };

    while (sp > 0U) {
        StackFrame& top = stack[sp - 1U];
        if (top.index >= top.count) {
            --sp;
            continue;
        }
        if (st.visited >= maxVisited) {
            st.hitSafetyCap = true;
            break;
        }

        const DrawCmdEntry entry = top.entries[top.index++];
        ++st.visited;

        void* const cmd = entry.cmd;
        if (!cmd || !isValidPtr(reinterpret_cast<std::uintptr_t>(cmd))) {
            ++st.skippedInvalidPtr;
            continue;
        }

        const std::uint32_t sortKey = entry.sortKey;
        const std::uint32_t op = (*reinterpret_cast<const std::uint32_t*>(cmd)) & kDrawOpMask;

        if (op == kDrawOpSubList) {
            auto* const raw = reinterpret_cast<const std::uint8_t*>(cmd);
            auto* const subEntries = *reinterpret_cast<DrawCmdEntry* const*>(raw + kDrawSubListOffEntries);
            const std::uint32_t subCount = *reinterpret_cast<const std::uint32_t*>(raw + kDrawSubListOffCount);
            ++st.preservedOther;
            if (subCount > 0U && subEntries != nullptr) {
                if (!isValidPtr(reinterpret_cast<std::uintptr_t>(subEntries))) {
                    ++st.skippedInvalidPtr;
                } else if (sp >= kDrawNeutralizeMaxSubDepth) {
                    st.hitSafetyCap = true;
                } else {
                    stack[sp++] = StackFrame{ subEntries, 0U, subCount };
                    ++st.subListsDescended;
                }
            }
            continue;
        }

        if (IsCopyToBackBufferEntry(sortKey)) {
            ++st.preservedCopyToBb;
            continue;
        }

        if (!ShouldNeutralizeDrawOp(sortKey, op, preserveComputeKeys)) {
            if (op == 0x06U || op == 0x07U || op == 0x09U) {
                ++st.preservedCompute;
            } else {
                ++st.preservedOther;
            }
            continue;
        }

        RewriteDrawCmdOp(cmd, kDrawOpNop);
        ++st.neutralizedToNop;
    }
    return st;
}

// Verified DX11 `op 0x0C` (`0x1423D2B90` / `SomeDrawStruct::UpdateResource @ 0x142599BA0`) and
// `op 0x0D` (`0x1423C9250` / `SomeDrawStruct::CopySubresourceRegion @ 0x142598A20`) packet validator (R2):
// Neither DX11 executor reads `stateCtx` (`rdx`) — both are self-contained 2-pointer GPU uploads:
//   - `op 0x0C` (0x28B): +0x10 = `nDraw::Resource* dst`, +0x18 = `const void* src`, +0x20 = dstOff, +0x24 = byteSize
//   - `op 0x0D` (0x50B): +0x10 = `nDraw::Resource* dst` (when +0x20 == 0), +0x18 = `nDraw::Resource* src`, +0x20 = dstIsHandle
// Preserves an upload ONLY when every dereferenced `nDraw::Resource`, `nDraw::Base` wrapper, COM `ID3D11Resource*`,
// and CPU source span is proven alive and strictly inside excluded memory (never rolled-back sim RAM or destroyed T1 births!).
template <typename PtrValidator, typename ExcludedSpanChecker>
inline bool ValidateDx11UploadCmdForRewind(std::uint32_t op,
                                           const void* cmd,
                                           std::uintptr_t exeBase,
                                           std::uintptr_t exeEnd,
                                           std::uintptr_t mtObjectVft,
                                           PtrValidator&& isValidPtr,
                                           ExcludedSpanChecker&& isSafeExcludedSpan) noexcept {
    if (!cmd || exeBase == 0U || exeEnd <= exeBase) return false;
    const auto* raw = reinterpret_cast<const std::uint8_t*>(cmd);

    auto isLiveExcludedNDrawRes = [&](std::uintptr_t obj, bool allowType6F0) noexcept -> bool {
        if (!isValidPtr(obj) || !isSafeExcludedSpan(obj, 0x68U)) return false;
        const std::uintptr_t vft = *reinterpret_cast<const volatile std::uintptr_t*>(obj);
        if (vft < exeBase || vft >= exeEnd || vft == mtObjectVft) return false;
        const std::int32_t refCnt = *reinterpret_cast<const volatile std::int32_t*>(obj + 0x48U);
        if (refCnt <= 0) return false;
        const std::uint32_t usage = *reinterpret_cast<const volatile std::uint32_t*>(obj + 0x58U);
        if (!allowType6F0 && usage != 0U && usage != 2U) return false;
        const std::size_t wrapOff = (allowType6F0 && usage == 6U) ? 0xF0U : 0x60U;
        if (wrapOff == 0xF0U && !isSafeExcludedSpan(obj, 0xF8U)) return false;
        const std::uintptr_t wrapper = *reinterpret_cast<const volatile std::uintptr_t*>(obj + wrapOff);
        if (!isValidPtr(wrapper) || !isSafeExcludedSpan(wrapper, 0x20U)) return false;
        const std::uintptr_t wrapVft = *reinterpret_cast<const volatile std::uintptr_t*>(wrapper);
        if (wrapVft < exeBase || wrapVft >= exeEnd || wrapVft == mtObjectVft) return false;
        const std::int32_t wrapRef = *reinterpret_cast<const volatile std::int32_t*>(wrapper + 0x08U);
        if (wrapRef <= 0) return false;
        const std::uintptr_t d3dRes = *reinterpret_cast<const volatile std::uintptr_t*>(wrapper + 0x18U);
        if (!isValidPtr(d3dRes)) return false;
        const std::uintptr_t d3dVft = *reinterpret_cast<const volatile std::uintptr_t*>(d3dRes);
        return isValidPtr(d3dVft);
    };

    if (op == kDrawOpUpdateResource) {
        const std::uintptr_t dst = *reinterpret_cast<const volatile std::uintptr_t*>(raw + 0x10U);
        const std::uintptr_t src = *reinterpret_cast<const volatile std::uintptr_t*>(raw + 0x18U);
        const std::uint32_t byteSize = *reinterpret_cast<const volatile std::uint32_t*>(raw + 0x24U);
        if (byteSize == 0U || byteSize > (64U * 1024U * 1024U)) return false;
        if (!isValidPtr(src & ~static_cast<std::uintptr_t>(7U))) return false;
        if (src + byteSize <= src) return false;
        if (!isSafeExcludedSpan(src, byteSize)) return false;
        return isLiveExcludedNDrawRes(dst, /*allowType6F0=*/false);
    }

    if (op == kDrawOpCopySubresource) {
        const std::uint32_t dstIsHandle = *reinterpret_cast<const volatile std::uint32_t*>(raw + 0x20U);
        if (dstIsHandle != 0U) return false;
        const std::uintptr_t dst = *reinterpret_cast<const volatile std::uintptr_t*>(raw + 0x10U);
        const std::uintptr_t src = *reinterpret_cast<const volatile std::uintptr_t*>(raw + 0x18U);
        return isLiveExcludedNDrawRes(dst, /*allowType6F0=*/true) &&
               isLiveExcludedNDrawRes(src, /*allowType6F0=*/true);
    }

    return false;
}

// Rewind-restore stale DX11 pre-rollback command list neutralizer (#293 + R2):
// Under parallel DX11 rendering (mParallelRendering==1), when Rewind restores at the 0%-started
// `sMhMain::move` boundary, `sMhRender+0x1F3B0[curParity]` still holds the UNCONSUMED draw list
// recorded by pre-rollback frame (T1 - 1). On the very first tick after restore, `beginFrame`
// flips `curParity` and `RenderingThread` executes that stale `(T1 - 1)` list against rewound T0
// memory (dereferencing rewound/NULL shader techniques, materials, buffers, etc.!).
// Rewrite scene/post-process ops (including nested `op 0x12` sub-lists, BindCB, Draw*, Dispatch*,
// Clear*, Blit, DLSS, `System_CopyToBackBuffer`, and any unsafe/drawPass>0 `op 0x0C`/`0x0D`) to
// `op 0x11` (pure NOP), strictly preserving ONLY:
//   - `op 0x11` (already NOP)
//   - `op 0x12` (sub-list container -> descended)
//   - `op 0x13` (BeginQuery/EndQuery -> ONLY emitted by `sMhRender::move` for boot-time 6-slot
//                `+0x1F4F8 % 6` timestamp queries, required to prevent `0x142293510` spin deadlock)
//   - `op 0x0C` / `op 0x0D` when `shouldPreserveUpload(sortKey, op, cmd)` proves it is a UAF-safe
//     persistent GPU upload (`drawPass == 0` or `.rdata[0x0C]`, live excluded `nDraw::Resource` & src).
template <typename PtrValidator, typename MutateGuard, typename UploadPreserver,
          typename std::enable_if<!std::is_integral<typename std::decay<UploadPreserver>::type>::value, int>::type = 0>
inline DrawNeutralizeStats NeutralizeStaleDrawEntriesDx11ForRewindGuarded(
    DrawCmdEntry* rootEntries,
    std::uint32_t rootCount,
    PtrValidator&& isValidPtr,
    MutateGuard&& isSafeMutatePtr,
    UploadPreserver&& shouldPreserveUpload,
    std::uint32_t maxVisited = kDrawNeutralizeMaxEntries) noexcept {
    DrawNeutralizeStats st{};
    if (!rootEntries || rootCount == 0U) return st;
    if (!isValidPtr(reinterpret_cast<std::uintptr_t>(rootEntries))) {
        ++st.skippedInvalidPtr;
        return st;
    }

    struct StackFrame {
        DrawCmdEntry* entries;
        std::uint32_t index;
        std::uint32_t count;
    };
    StackFrame stack[kDrawNeutralizeMaxSubDepth]{};
    std::uint32_t sp = 1U;
    stack[0] = StackFrame{ rootEntries, 0U, rootCount };

    while (sp > 0U) {
        StackFrame& top = stack[sp - 1U];
        if (top.index >= top.count) {
            --sp;
            continue;
        }
        if (st.visited >= maxVisited) {
            st.hitSafetyCap = true;
            break;
        }

        const DrawCmdEntry entry = top.entries[top.index++];
        ++st.visited;

        void* const cmd = entry.cmd;
        const auto cmdAddr = reinterpret_cast<std::uintptr_t>(cmd);
        if (!cmd || !isValidPtr(cmdAddr)) {
            ++st.skippedInvalidPtr;
            continue;
        }

        const std::uint32_t op = (*reinterpret_cast<const std::uint32_t*>(cmd)) & kDrawOpMask;

        if (op == kDrawOpSubList) {
            auto* const raw = reinterpret_cast<const std::uint8_t*>(cmd);
            auto* const subEntries = *reinterpret_cast<DrawCmdEntry* const*>(raw + kDrawSubListOffEntries);
            const std::uint32_t subCount = *reinterpret_cast<const std::uint32_t*>(raw + kDrawSubListOffCount);
            ++st.preservedOther;
            if (subCount > 0U && subEntries != nullptr) {
                const auto subAddr = reinterpret_cast<std::uintptr_t>(subEntries);
                if (!isValidPtr(subAddr) || !isSafeMutatePtr(subAddr)) {
                    ++st.skippedInvalidPtr;
                } else if (sp >= kDrawNeutralizeMaxSubDepth) {
                    st.hitSafetyCap = true;
                } else {
                    stack[sp++] = StackFrame{ subEntries, 0U, subCount };
                    ++st.subListsDescended;
                }
            }
            continue;
        }

        if (op == kDrawOpNop || op == kDrawOpQuery) {
            ++st.preservedOther;
            continue;
        }

        if ((op == kDrawOpUpdateResource || op == kDrawOpCopySubresource) &&
            shouldPreserveUpload(entry.sortKey, op, cmd)) {
            ++st.preservedOther;
            continue;
        }

        if (!isSafeMutatePtr(cmdAddr)) {
            ++st.skippedInvalidPtr;
            continue;
        }

        RewriteDrawCmdOp(cmd, kDrawOpNop);
        ++st.neutralizedToNop;
    }
    return st;
}

template <typename PtrValidator, typename MutateGuard>
inline DrawNeutralizeStats NeutralizeStaleDrawEntriesDx11ForRewindGuarded(
    DrawCmdEntry* rootEntries,
    std::uint32_t rootCount,
    PtrValidator&& isValidPtr,
    MutateGuard&& isSafeMutatePtr,
    std::uint32_t maxVisited = kDrawNeutralizeMaxEntries) noexcept {
    return NeutralizeStaleDrawEntriesDx11ForRewindGuarded(
        rootEntries,
        rootCount,
        isValidPtr,
        isSafeMutatePtr,
        [](std::uint32_t, std::uint32_t, const void*) noexcept { return false; },
        maxVisited);
}

template <typename PtrValidator>
inline DrawNeutralizeStats NeutralizeStaleDrawEntriesDx11ForRewind(
    DrawCmdEntry* rootEntries,
    std::uint32_t rootCount,
    PtrValidator&& isValidPtr,
    std::uint32_t maxVisited = kDrawNeutralizeMaxEntries) noexcept {
    return NeutralizeStaleDrawEntriesDx11ForRewindGuarded(
        rootEntries,
        rootCount,
        isValidPtr,
        [](std::uintptr_t) noexcept { return true; },
        maxVisited);
}

} // namespace mhw_state
