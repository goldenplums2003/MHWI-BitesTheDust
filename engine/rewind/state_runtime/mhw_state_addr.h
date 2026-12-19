#pragma once
// ============================================================================
//  MHW:I 15.23 Engine State Runtime — Verified RVAs, Offsets & Exclusion Tables
//  - Zero `<windows.h>`, zero `<d3d11.h>`, zero TAS/MIRA dependencies.
// ============================================================================
#include <cstddef>
#include <cstdint>

namespace mhw_state {

// ============================================================================
//  Verified MHW:I 15.23 RVAs & Offsets (from Probe 3 + #171 RE)
// ============================================================================
inline constexpr std::uint32_t kRvaSMhMainPtr          = 0x051C4148U;
inline constexpr std::uint32_t kRvaSMhScenePtr         = 0x051C4368U;
inline constexpr std::uint32_t kRvaSMhRenderPtr        = 0x051C4480U;
inline constexpr std::uint32_t kRvaSMhInstancingPtr    = 0x051C5150U; // sMhInstancing::Instance (0x1422DECA6)
inline constexpr std::uint32_t kRvaSAppExtPtr          = 0x04CB8430U; // sAppExt::Instance (0x14047FC44)
inline constexpr std::uint32_t kRvaCD3DRenderPtr       = 0x051C7050U;
inline constexpr std::uint32_t kRvaSPrimitivePtr       = 0x051CC1F8U;
inline constexpr std::uint32_t kRvaSMhResourcePtr      = 0x05123A00U;
inline constexpr std::uint32_t kRvaOutlineFontMgrPtr   = 0x051D71F8U;
inline constexpr std::uint32_t kRvaDistanceFieldMgrPtr = 0x051CBF60U;
inline constexpr std::uint32_t kRvaIatPeekMessageW     = 0x04C97730U;
inline constexpr std::uint32_t kRvaIsD3D12Flag         = 0x051CC080U;
inline constexpr std::uint32_t kRvaSWwiseManagerPtr    = 0x051C5938U;
inline constexpr std::uint32_t kRvaWwiseQueue1         = 0x04BF0CB0U;
inline constexpr std::uint32_t kRvaWwiseQueue2         = 0x04BF0D10U;
inline constexpr std::uint32_t kRvaWwiseQueue3         = 0x04BF0D70U;
inline constexpr std::uint32_t kRvaWwiseQueue4         = 0x04BF0DF0U;
inline constexpr std::uint32_t kRvaWwiseWorkerState    = 0x051D2ED8U;
inline constexpr std::uint32_t kRvaAkRegistryMgrPtr    = 0x051F36F8U;
inline constexpr std::uint32_t kRvaAkAudioMgrPtr       = 0x051F3738U;

inline constexpr std::uint32_t kRvaAkStopAll           = 0x028BE0B0U;
inline constexpr std::uint32_t kRvaAkRenderAudio       = 0x028BB9E0U;
inline constexpr std::uint32_t kRvaAkRegisterGameObj   = 0x028BB480U;
inline constexpr std::uint32_t kRvaAkUnregisterGameObj = 0x028BED90U;

inline constexpr std::uint32_t kRvaAllAllocCount       = 0x050EC710U;
inline constexpr std::uint32_t kRvaAllAllocTable       = 0x050EC720U;
inline constexpr std::uint32_t kRvaAllocatorTable      = 0x050EC920U;
inline constexpr std::uint32_t kRvaNEffectHeapAllocPtr = 0x051D21F0U; // MtHeapAllocator* backing nEffect pool (0x1426244E0)
inline constexpr std::uint32_t kRvaScalableAllocVft    = 0x032575B0U; // sizeof = 0x658
inline constexpr std::uint32_t kRvaHeapAllocVft        = 0x03502760U; // sizeof = 0x0D8
inline constexpr std::uint32_t kRvaPhysHeapAllocVft    = 0x035027D8U; // sizeof = 0x0F0
inline constexpr std::uint32_t kRvaBlockAllocVft       = 0x035028A0U; // sizeof = 0x0C0
inline constexpr std::uintptr_t kRvaMtObjectVft        = 0x02E4F640ULL; // MtObject::vft (destroyed sentinel)
inline constexpr std::uint32_t kRvaDrawPassKeyTable    = 0x0354CB70U; // .rdata uint32_t[] drawPass/subKey table
inline constexpr std::uint32_t kDrawPassIdxPrimLayout  = 0x000CU;     // .rdata[0x0C] sPrimitive::preUpdate (0x1424F0DB0, dp=0x00, subKey=0x01; CSMargeVertexFromSkinMesh is 0x5D)
inline constexpr std::uint32_t kMaxArenaSlots          = 0x23U; // 0x00..0x22 (incl. Slot 0x21/0x22)

// Scope guardrail singletons (#171 Mechanism 4A)
inline constexpr std::uint32_t kRvaSMhGuiPtr           = 0x051C4640U;
inline constexpr std::size_t   kOffMhMainSnowAttachMgr = 0x0AF8A8U; // sMhMain + 0xAF8A8 -> sSnowAttachManager* (0x141AEDF5C)
inline constexpr std::size_t   kOffMhMainEventDemo     = 0x0AF940U; // sMhMain + 0xAF940 -> sEventDemo*
inline constexpr std::size_t   kOffMhMainSpeedTree     = 0x0AF9F0U; // sMhMain + 0xAF9F0 -> sMhSpeedTree* (base ctor 0x1426D7260; aliases sSpeedTree/sWind @ 0x051D6478)
inline constexpr std::uint32_t kRvaSSpeedTreePtr       = 0x051D6478U; // sSpeedTree/sWind::Instance (0x1426D9077 / 0x14268CAF9)
inline constexpr std::uint32_t kRvaSQuestPtr           = 0x0500ED30U;
inline constexpr std::uint32_t kRvaSMhAreaPtr          = 0x051C42B8U;
inline constexpr std::uint32_t kRvaSPlayerPtr          = 0x0500CDA0U;

inline constexpr std::size_t   kOffD3DRenderDevice          = 0x013F8U;
inline constexpr std::size_t   kOffD3DRenderContext         = 0x01400U;
inline constexpr std::size_t   kOffD3DRenderContextCs       = 0x015F8U; // CRITICAL_SECTION protecting ImmediateContext (0x1423A94E0 / 0x1423ADCB0)
inline constexpr std::size_t   kOffRenderD3DPtr             = 0x00078U;
inline constexpr std::size_t   kOffRenderBusy               = 0x00090U;
inline constexpr std::size_t   kOffRenderParallel           = 0x00093U; // uint8_t mParallelRendering
inline constexpr std::size_t   kOffRenderContentScaleChanged = 0x001FCU; // uint8_t mContentScaleChanged -> CSTemporalAA3_Reset (0x142597A78)
inline constexpr std::uint32_t kRvaUTemporalAAFilter3Vft    = 0x0354DF48U; // uTemporalAAFilter3::vft (0x14354DF48; ctor 0x1425962F4)
inline constexpr std::size_t   kOffSceneFilterBuckets       = 0x00068U; // sScene::mFilterBuckets[13] (0x14226CC03 / 0x14227968B)
inline constexpr std::size_t   kOffSceneFilterCounts        = 0x000D8U; // sScene::mFilterCounts[13]  (0x14226CC08 / 0x14227968F)
inline constexpr std::uint32_t kSceneFilterBucketCount      = 13U;      // cmp r9d, 0xd @ 0x1422796B9
inline constexpr std::size_t   kOffTemporalAA3ResetFlag     = 0x00178U; // uTemporalAAFilter3::mReset (0x142597A81 / 0x142596C2C)
inline constexpr std::size_t   kOffRenderFrameCounter       = 0x1F208U;
inline constexpr std::size_t   kOffRenderScenePtr           = 0x1F450U;
inline constexpr std::size_t   kOffRenderSceneTempUpsample  = 0x00628U; // Temporal Upsampling ptr -> +0x158 reset (0x14229C7BD)
inline constexpr std::size_t   kOffTempUpsampleResetFlag    = 0x00158U;
inline constexpr std::size_t   kOffRenderSceneVrTargets     = 0x00648U;
inline constexpr std::size_t   kOffRenderSceneTemporalReset = 0x006BCU; // uint8_t -> uTemporalAAFilter (0x142595634) & GI/SHDiffuse/SSLR (0x1422862EA)
inline constexpr std::size_t   kOffVrTargetsResetFlag       = 0x00058U;
inline constexpr std::size_t   kOffSceneLumResetFrame       = 0x00478U;
inline constexpr std::size_t   kOffSceneSslrResetFlag       = 0x0B43CU;
inline constexpr std::size_t   kOffSceneGiResetFrame        = 0x0E7D8U;
inline constexpr std::size_t   kOffSceneHistResetFlag       = 0x0E970U;
inline constexpr std::size_t   kOffMainThreadNum            = 0x00CCU;
inline constexpr std::size_t   kOffMainCleanupHead          = 0xAF5C8U;
inline constexpr std::size_t   kOffMainCleanupTail          = 0xAF5D8U;
inline constexpr std::size_t   kOffResStreamThreads         = 0x219388U; // MtThread* mStreamThreads[6]
inline constexpr std::size_t   kOffResMonitorCs             = 0x2193B8U;
inline constexpr std::size_t   kOffResStreamActiveCnt       = 0x2193E8U;
inline constexpr std::size_t   kOffResStreamPauseFlag       = 0x2193F0U;
inline constexpr std::size_t   kOffResStreamParkedArr       = 0x2193F1U; // uint8_t mStreamParked[6] (set to 1 inside Sleep(100) park loop @ 0x142226585)
inline constexpr std::size_t   kOffResLoaderQ1Count         = 0x2110A0U; // uint32_t Queue 1 queued count (0x142225728)
inline constexpr std::size_t   kOffResLoaderQ1Busy          = 0x211108U; // uint8_t  Queue 1 busy flag (tid=0, stride 0x68, 1 thread @ 0x1422202D1/0x1422256C2)
inline constexpr std::size_t   kOffResLoaderQ2Count         = 0x217120U; // uint32_t Queue 2 queued count (0x14222105E)
inline constexpr std::size_t   kOffResLoaderQ2Busy          = 0x217188U; // uint8_t  Queue 2 busy flag (tid=0, stride 0x68, 1 thread @ 0x1422202E3/0x142221012)
inline constexpr std::size_t   kOffResLoaderQ1Pause         = 0x219381U; // uint8_t  Queue 1/2 loader pause flag A (checked at 0x1422256D0 & 0x142221020)
inline constexpr std::size_t   kOffResLoaderQ2Pause         = 0x219382U; // uint8_t  Queue 1/2 loader pause flag B (checked at 0x1422256DB & 0x14222102B)
inline constexpr std::size_t   kOffResLiveTailStart         = 0x2110A0U;
inline constexpr std::size_t   kOffResLiveTailEnd           = 0x219F60U;

inline constexpr std::size_t   kOffAllocChunkHead           = 0x00B0U;
inline constexpr std::uint16_t kChunkMagic                  = 0xCEEDU;
inline constexpr std::size_t   kOffChunkNext                = 0x0018U;
inline constexpr std::size_t   kOffChunkSizeField           = 0x0028U;

inline constexpr std::uint32_t kRvaDataBssStart             = 0x03E78000U;
inline constexpr std::uint32_t kRvaDataBssEnd               = 0x05215ED4U;

struct RvaRange {
    std::uint32_t startRva;
    std::uint32_t endRva;
    bool          skipWhenSegregated; // true for 0x04BEA670..0x04BEA6B0 (included when Slot 0x22 active!)
};

inline constexpr RvaRange kDataBssExclusions[] = {
    { 0x03FDF1F0U, 0x04BDFC70U, false }, // Seg2_ZlibCache_12MB
    { 0x04BEA670U, 0x04BEA6B0U, true  }, // Seg3_sWwiseDriver_GameObjArray (INCLUDED when Slot 0x22 active!)
    { 0x04BF0CB0U, 0x04BF0E60U, false }, // Seg3_WwiseQueue1to4
    { 0x04BF6D20U, 0x04C97C00U, false }, // Seg4_CRT_AK_DelayIAT
    { 0x05013808U, 0x05013830U, false }, // Seg5_sTicketManager_CS (0x1401F6454, 0x28 B)
    { 0x05032B58U, 0x05038000U, false }, // Seg5_DelayLoadHandles
    { 0x050EC580U, 0x050F9620U, false }, // Seg6_AllocatorTable_Telemetry_Bootstrap
    { 0x050F9980U, 0x051238C0U, false }, // Seg6_MtFileManager_LRU_CS
    { 0x05123A10U, 0x051C3A48U, false }, // Seg7_sMhResource_StreamRing
    { 0x051C3BE8U, 0x051C3C18U, false }, // Seg8_CRITICAL_SECTION
    { 0x051C4480U, 0x051C4498U, false }, // Seg8_sMhRenderPtr_FrameMirrors
    { 0x051C54A0U, 0x051C54D0U, false }, // Seg8_rTexture_streamMip_CS (0x1422EAEAC: CS + _Init_thread_header guard, Host TextureQuality=FULL)
    { 0x051C6E30U, 0x051C6E34U, false }, // Seg8_sMhRenderMoveFlag
    { 0x051C6F20U, 0x051C6F30U, false }, // Seg8_sCameraDrawScratch
    { 0x051C7050U, 0x051C7058U, false }, // Seg8_cD3DRenderPtr
    { 0x051C9B48U, 0x051C9B58U, false }, // Seg8_sMhRender_FrameCounterMirror
    { 0x051CA0A0U, 0x051CA0D8U, false }, // Seg8_sWwiseDriver_CS
    { 0x051CC080U, 0x051CC088U, false }, // Seg8_IsD3D12
    { 0x051CC1F8U, 0x051CC200U, false }, // Seg8_sPrimitivePtr
    { 0x051CC2F8U, 0x051CC300U, false }, // Seg8_sSyncPointCounter
    { 0x051CC458U, 0x051CC460U, false }, // Seg8_sWwiseLibPtr
    { 0x051CCD40U, 0x051CCE08U, false }, // Seg8_nDraw_VramBytesCounters
    { 0x051D2ED8U, 0x051D2EF8U, false }, // Seg8_cWwiseUpdateThreadState
    { 0x051D71F8U, 0x051D7208U, false }, // Seg8_OutlineFontManager
    { 0x051D7A20U, 0x051D8000U, false }, // Seg8_ImgDelayDescr
    { 0x051D8000U, 0x051FC540U, false }, // Seg9a_NVSDK_TLS_AK
    { 0x051FC550U, 0x051FC578U, false }, // Seg9_Havok_CS1
    { 0x051FDAF0U, 0x051FDB18U, false }, // Seg9_Havok_CS2
    { 0x051FE010U, 0x051FE038U, false }, // Seg9_Havok_CS3
    { 0x05205438U, 0x05205460U, false }, // Seg9_Havok_CS4
    { 0x05205660U, 0x05215ED4U, false }  // Seg9b_HavokTables_UCRT
};

inline constexpr std::size_t kAllocCsCount = 10U;
inline constexpr std::size_t kAllocCsOffsets[kAllocCsCount] = {
    0x060U,
    0x148U, 0x1F0U, 0x298U, 0x340U, 0x3E8U, 0x490U, 0x538U, 0x5E0U,
    0x610U
};

inline constexpr std::size_t kWwiseMgrCsCount = 7U;
inline constexpr std::size_t kWwiseMgrCsOffsets[kWwiseMgrCsCount] = {
    0x088U, 0x110U, 0x158U, 0x1A0U, 0x2C0U, 0x308U, 0x350U
};

} // namespace mhw_state
