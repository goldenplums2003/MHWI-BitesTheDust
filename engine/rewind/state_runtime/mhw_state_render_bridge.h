#pragma once
// ============================================================================
//  MHW:I 15.23 Engine State Runtime — DX11/Render/Primitive/GUI/CritSec Bridge
//  - Zero `<windows.h>`, zero `<d3d11.h>`, zero TAS/MIRA dependencies.
// ============================================================================
#include "mhw_state_addr.h"
#include "mhw_state_drawlist.h"
#include "mhw_state_types.h"
#include "mhw_tas_boot_api.h"

#include <cstddef>
#include <cstdint>

namespace mhw_state {

// ============================================================================
//  Pillar 1 Live Render / Resource / CRITICAL_SECTION Overlay Structs
// ============================================================================
struct SMhRenderLiveSpans {
    bool           valid         = false;
    std::uintptr_t ptr           = 0U;
    std::uint32_t  destroyQCount = 0U;
    std::uint8_t   s08[kWin64CritSecSize]{};
    std::uint8_t   s78[8]{};
    std::uint8_t   s90[8]{};
    std::uint8_t   s1B8[16]{};
    std::uint8_t   s1F0[0x1CU]{}; // +0x1F0..+0x20B: mPendingScale..mEffectiveScale (incl. +0x1FC mContentScaleChanged)
    std::uint8_t   s1F200[0x360]{};
    std::uint8_t   s7AF78[0x788]{};
};

struct SPrimitiveLiveSpans {
    bool           valid         = false;
    std::uintptr_t ptr           = 0U;
    std::uint8_t   s38[0xD0U]{};                       // Current ptrs (+0x38..+0x67) + Rings 0..4 (+0x68..+0x107)
    std::uint8_t   csC8230[kWin64CritSecSize]{};       // sPrimitive live OS CRITICAL_SECTION (+0xC8230)
    std::uint8_t   sC8260[0x20U]{};                    // Ring 5 (+0xC8260..+0xC827F: ptr[3] + uint32 idx)

    bool           primGpuValid  = false;
    std::uintptr_t primGpuPtr    = 0U;                 // [sPrimitive + 0xC81E0] nPrim::PrimitiveGpu*
    std::uint8_t   gpuRings[0x60U]{};                  // +0xB0..+0x10F: 3 DX11 rings + indices (+0xC8/+0xE8/+0x108)
    std::uint8_t   gpuPingPong[0x30U]{};               // +0x170..+0x19F: 3 live ping-pong UAV ptr pairs
    std::uint8_t   gpuCs[kWin64CritSecSize]{};         // +0x26298: PrimitiveGpu live OS CRITICAL_SECTION

    bool           primPhysValid = false;
    std::uintptr_t primPhysPtr   = 0U;                 // [sPrimitive + 0xC81E8] nPrim::PrimitiveGpuPhysics*
    std::uint8_t   physRing[0x20U]{};                  // +0x80..+0x9F: DX11 ring + index (+0x98)

    bool           primTubeValid = false;
    std::uintptr_t primTubePtr   = 0U;                 // [sPrimitive + 0xC8208] nPrim::PrimitiveTubeLight*
    std::uint8_t   tubeRing[0x20U]{};                  // +0x28..+0x47: DX11 ring + index (+0x40)

    bool           primLayoutValid = false;
    std::uintptr_t primLayoutPtr   = 0U;               // [sPrimitive + 0xC8210] nPrim::PrimitiveLayoutCache*
    std::uint8_t   layoutCs[kWin64CritSecSize]{};      // +0x08: PrimitiveLayoutCache live OS CRITICAL_SECTION
    std::uint8_t   layoutRing[0x20U]{};                // +0x640..+0x65F: DX11 ring + index (+0x658)

    // Pillar 4 (#425): 3 remaining nPrim sub-managers (`sPrimitive + 0xC81F0/0xC81F8/0xC8200`)
    bool           primOccValid    = false;
    std::uintptr_t primOccPtr      = 0U;               // [sPrimitive + 0xC81F0] nPrim::PrimitiveGpuOcclusion*
    std::uint8_t   occBufs[0x18U]{};                   // +0x08..+0x1F: 3 ShaderBuffer* (0x142690E40)

    bool           primShapeValid  = false;
    std::uintptr_t primShapePtr    = 0U;               // [sPrimitive + 0xC81F8] nPrim::PrimitiveGpuShapeMesh*
    std::uint8_t   shapeBufs[0x10U]{};                 // +0x18..+0x27: 2 ShaderBuffer* (0x142692420)
    std::uint8_t   shapeCs[kWin64CritSecSize]{};       // +0x1848: PrimitiveGpuShapeMesh live OS CRITICAL_SECTION

    bool           primDataValid   = false;
    std::uintptr_t primDataPtr     = 0U;               // [sPrimitive + 0xC8200] nPrim::PrimitiveGpuData*
    std::uint8_t   dataBuf[0x08U]{};                   // +0x10: ShaderBuffer* (0x142692990)

    bool           guiValid      = false;
    std::uintptr_t guiPtr        = 0U;                 // sMhGUI::Instance (0x051C4640)
    std::uint8_t   guiIdx[8]{};                        // +0x104..+0x10B: VB/IB ringIdx + bitmask
    std::uint8_t   guiVbRing[0x18U]{};                 // +0x118..+0x12F: 3-slot dynamic VB ring
    std::uint8_t   guiIbRing[0x18U]{};                 // +0x168..+0x17F: 3-slot dynamic IB ring

    bool           sceneValid    = false;
    std::uintptr_t scenePtr      = 0U;                 // sMhScene::Instance (0x051C4368)
    std::uint8_t   sceneRingA[0x28U]{};                // +0x55B0..+0x55D7: 4-slot dynamic ring + mapped ptr
    std::uint32_t  sceneRingAIdx = 0U;                 // +0x55DC: ring index (and eax, 3)
    std::uint8_t   sceneRingB[0x18U]{};                // +0xEB00..+0xEB17: 3-slot dynamic buffer ring
    std::uint32_t  sceneRingBIdx = 0U;                 // +0xEB28: ring index

    // R3: `uOcean` (`sMhScene + 0xEB50[0..[+0xEB98])`) 3-slot DX11 dynamic ring (0x141FFAED0)
    static constexpr std::uint32_t kMaxSavedOceans = 9U; // +0xEB50..+0xEB97 = 9 qwords before count at +0xEB98
    struct SavedOceanRing {
        std::uintptr_t oceanPtr = 0U;
        std::uint8_t   ring460[0x18U]{}; // +0x460..+0x477: 3-slot DX11 dynamic buffer ring
        std::uint8_t   mapped478[8]{};   // +0x478..+0x47F: mapped CPU ptr
        std::uint32_t  ringIdx488 = 0U;  // +0x488: ring index (0..2)
        std::uint8_t   ring490[0x18U]{}; // +0x490..+0x4A7: 3-slot CpuBuffer ring
    };
    SavedOceanRing oceans[kMaxSavedOceans]{};
    std::uint32_t  oceanCount    = 0U;

    // Pillar 4 (#425): `sMhInstancing` (3 CpuBuffer rings @ +0x48/+0xA0/+0xF0) & `sMhSpeedTree` (4 rings @ +0x80..+0x19F)
    bool           instValid     = false;
    std::uintptr_t instPtr       = 0U;                 // sMhInstancing::Instance (0x051C5150)
    std::uint8_t   instRing1[0x58U]{};                 // +0x48..+0x9F: 4-slot dynamic ring (0x1422E0460)
    std::uint8_t   instRing2[0x48U]{};                 // +0xA0..+0xE7: 3-slot dynamic ring (0x1422E07E0)
    std::uint8_t   instRing3[0x48U]{};                 // +0xF0..+0x137: 3-slot dynamic ring (0x1422E0B60)

    bool           speedTreeValid = false;
    std::uintptr_t speedTreePtr   = 0U;                // [sMhMain + 0xAF9F0] == [exe + 0x051D6478] sMhSpeedTree / sWind*
    std::uint8_t   speedTreeRings[0x120U]{};           // +0x80..+0x19F: 4x 0x48B dynamic rings
};

// Large (~130 KB) overlay struct — keep static/heap-allocated at callsites, never on stack!
struct SavedCritSecs {
    struct AllocCsEntry {
        std::uintptr_t ptr     = 0U;
        std::uint32_t  csCount = 0U;
        std::uint8_t   cs[kAllocCsCount][kWin64CritSecSize]{};
    };
    struct ExclAllocHeaderEntry {
        std::uintptr_t ptr        = 0U;
        std::uint32_t  headerSize = 0U;
        std::uint8_t   header[kAllocHeaderSize]{};
    };
    AllocCsEntry         snapAllocs[64]{};
    std::uint32_t        snapAllocCount = 0U;
    ExclAllocHeaderEntry exclAllocs[64]{};
    std::uint32_t        exclAllocCount = 0U;
    std::uintptr_t       wwiseMgrPtr    = 0U;
    std::uint8_t         wwiseCs[kWwiseMgrCsCount][kWin64CritSecSize]{};
    // Pillar 4 (#425): remaining live OS CRITICAL_SECTIONs (`sSnowAttachManager` +0x38, `sAppExt` +0x12D00)
    std::uintptr_t       snowAttachPtr  = 0U;
    std::uint8_t         snowAttachCs[kWin64CritSecSize]{};
    std::uintptr_t       appExtPtr      = 0U;
    std::uint8_t         appExtCs[kWin64CritSecSize]{};
    // R3: `sMhScene` live OS CRITICAL_SECTIONs (`+0x08` @ 0x141B19728, `+0x420` @ 0x14228A4BA for SHDiffuse=High)
    std::uintptr_t       sceneCsPtr     = 0U;
    std::uint8_t         sceneCs08[kWin64CritSecSize]{};
    std::uint8_t         sceneCs420[kWin64CritSecSize]{};
};

bool DrainDx11GpuSEH(std::uintptr_t exeBase) noexcept;

void SaveLiveCritSecsSEH(std::uintptr_t        exeBase,
                         const std::uintptr_t* snapAllocPtrs,
                         std::uint32_t         snapAllocPtrCount,
                         SavedCritSecs&        out) noexcept;
bool RestoreLiveCritSecsSEH(const SavedCritSecs& saved) noexcept;

void SaveRenderSpansSEH(std::uintptr_t       exeBase,
                        std::uint8_t*        outCD3D,
                        std::uintptr_t&      outCD3DPtr,
                        SMhRenderLiveSpans&  outRender,
                        SPrimitiveLiveSpans& outPrim,
                        std::uint8_t*        outResTail,
                        std::uintptr_t&      outResPtr) noexcept;
bool RestoreRenderSpansSEH(const std::uint8_t*        savedCD3D,
                           std::uintptr_t             cD3DPtr,
                           const SMhRenderLiveSpans&  savedRender,
                           const SPrimitiveLiveSpans& savedPrim,
                           const std::uint8_t*        savedResTail,
                           std::uintptr_t             sResPtr) noexcept;

bool PreflightValidateRenderOverlaysSEH(std::uintptr_t    exeBase,
                                        PreflightFailure& outFail) noexcept;

void RearmGuiTextureAtlasesSEH(std::uintptr_t exeBase) noexcept;

bool RebirthPrimitiveGpuEmittersInPlace(std::uint8_t* pg) noexcept;
bool RebirthPrimitiveGpuEmittersSEH(std::uintptr_t primGpu) noexcept;

void RearmGuiDynamicVertexDirtyFlagsSEH(std::uintptr_t exeBase) noexcept;

DrawNeutralizeStats NeutralizeStaleDx11DrawListSEH(std::uintptr_t          exeBase,
                                                   std::uintptr_t          exeEnd,
                                                   const MhwTasBootRegion* exclRegs,
                                                   std::size_t             exclRegCount) noexcept;

// Pillar 2 Invariant 3 (#427 + R1): Native GPU temporal history resets
void ArmGpuTemporalHistoryResetsSEH(std::uintptr_t exeBase) noexcept;
bool ConsumePostSceneTemporalHistoryResetsSEH(std::uintptr_t exeBase) noexcept;
bool ConsumeActiveTaa3ResetSEH(std::uintptr_t exeBase) noexcept;
void ResetTemporalHistoryPendingFlags() noexcept;

#if defined(TAS_UNIT_TESTS)
bool IsPendingPostSceneTemporalResetForTest() noexcept;
bool IsPendingActiveTaa3ResetForTest() noexcept;
#endif

} // namespace mhw_state
