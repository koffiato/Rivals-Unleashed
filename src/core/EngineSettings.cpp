// SPDX-License-Identifier: MIT
#include "core/EngineSettings.h"
#include "audio/HeadphoneBinauralFix.h"
#include "core/Config.h"
#include "display/AntiLag2.h"
#include "display/DynamicEnvmapOpt.h"
#include "display/NvidiaReflex.h"
#include "display/ResampleFix.h"
#include "display/ShadowCascadeCache.h"
#include "display/UnleashedShadows.h"
#include "display/Vbao.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ru::engine {
namespace {

// Verified IAT slots in NFS14.exe v1.4.0.0 x64 (.rdata):
// - MSVCR110.dll: __getmainargs (0x1413AA670), _initterm (0x1413AA6B0)
// - KERNEL32.dll: GetCommandLineA (0x1413AA1F8 — called by Frostbite's Main Engine Thread
//   at 0x1401475C4 after CRT _initterm has constructed all TypeInfo/ClassInfo instances and
//   immediately before fb::ExecutionContext @ 0x14016860D).
constexpr uintptr_t kIatMsvcrGetMainArgs     = 0x1413AA670ULL;
constexpr uintptr_t kIatMsvcrInitTerm        = 0x1413AA6B0ULL;
constexpr uintptr_t kIatKernelGetCmdLineA    = 0x1413AA1F8ULL;
constexpr uintptr_t kExecutionContextBegin   = 0x1401685F0ULL;
constexpr uintptr_t kExecutionContextEnd     = 0x140168756ULL;
constexpr uintptr_t kExecutionContextMidAddr = 0x14016860DULL;
constexpr uint8_t kSigExecutionContextMid[14] = {
    0x48, 0x89, 0x74, 0x24, 0x68, // mov qword ptr [rsp + 0x68], rsi
    0x4D, 0x8B, 0xF0,             // mov r14, r8
    0x48, 0x63, 0xF2,             // movsxd rsi, edx
    0x48, 0x8B, 0xE9,             // mov rbp, rcx
};

// Frostbite 3 SettingsManager singleton & leaf lookup routine in NFS14.exe v1.4.0.0 x64:
// NOTE: 0x14016FAC0 is a leaf function (no .pdata entry), so we NEVER inline-hook it;
// instead we invoke it directly once Frostbite has initialized SettingsManager (*0x141CACD28 != 0).
constexpr uintptr_t kSettingsManagerSingleton = 0x141CACD28ULL;
constexpr uintptr_t kAddrSettingsGetContainer = 0x14016FAC0ULL;

// Exact live-verified ClassInfo addresses in NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000):
constexpr uintptr_t kClassInfoAntSettings              = 0x141F317F0ULL;
constexpr uintptr_t kClassInfoGameRenderSettings       = 0x141F49760ULL;
constexpr uintptr_t kClassInfoWindowSettings           = 0x141F6B480ULL;
constexpr uintptr_t kClassInfoGameTimeSettings         = 0x141F6B540ULL;
constexpr uintptr_t kClassInfoClientSettings           = 0x141F717F0ULL;
constexpr uintptr_t kClassInfoDxDisplaySettings        = 0x141F8A060ULL;
constexpr uintptr_t kClassInfoTerrainStreamingSettings = 0x141F90E30ULL;
constexpr uintptr_t kClassInfoVisualTerrainSettings    = 0x141F92350ULL;
constexpr uintptr_t kClassInfoWorldRenderSettings       = 0x141F9BBC0ULL;
constexpr uintptr_t kClassInfoWorldRenderSettingsBase   = 0x141F9BC20ULL;
constexpr uintptr_t kClassInfoGlobalPostProcessSettings = 0x141F8D1F0ULL;
constexpr uintptr_t kClassInfoAudioSettings             = 0x142022C60ULL;
constexpr uintptr_t kGameRenderSettingsGlobalPtr        = 0x141A4A8E0ULL;
constexpr uintptr_t kWorldRenderSettingsGlobalPtr       = 0x141D04600ULL;
constexpr uintptr_t kAudioSettingsGlobalPtr             = 0x141DF2BD0ULL;
constexpr uintptr_t kPrimaryWindowHwndGlobalPtr        = 0x1419F6108ULL;
constexpr uintptr_t kProfileOptionsMgrGlobalPtr        = 0x141D043A8ULL;

// Verified ProfileOptionsCategory float lookup/write helpers (Category 2 = GstInput at mgr + 0xD0):
constexpr uintptr_t kAddrProfileCategoryGetFloat       = 0x1402A15B0ULL;
constexpr uintptr_t kAddrProfileCategoryGetFloatEnd    = 0x1402A166CULL;
constexpr uint8_t kPrologProfileCategoryGetFloat[16]   = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uintptr_t kAddrProfileCategorySetFloat       = 0x1402A7DB0ULL;
constexpr uintptr_t kAddrProfileCategorySetFloatEnd    = 0x1402A7E6FULL;
constexpr uint8_t kPrologProfileCategorySetFloat[16]   = {
    0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x60,
    0x48, 0xC7, 0x40, 0xB8, 0xFE, 0xFF, 0xFF, 0xFF,
};
constexpr size_t kOffProfileOptionsGstInput            = 0xD0ULL;

// Verified LuaOptionSetManager / SettingsManager / Console flush functions (.pdata + prologues):
// - 0x14027D9D0..0x14027DB80: LuaOptionSetManager::flush (queues *.Enable CVars when [rcx+0x38] != 0)
// - 0x14016EC50..0x14016ED71: SettingsManager::apply (called via 0x14016ED80 at boot 0x140279454 & post-Lua 0x140282291)
// - 0x140141E20..0x140141EE2: Console::flushQueuedCommands (executes queued Graphics.lua CVar commands @ 0x14000F786)
constexpr uintptr_t kAddrLuaOptionSetFlush             = 0x14027D9D0ULL;
constexpr uintptr_t kAddrLuaOptionSetFlushEnd          = 0x14027DB80ULL;
constexpr uintptr_t kAddrSettingsManagerApply          = 0x14016EC50ULL;
constexpr uintptr_t kAddrSettingsManagerApplyEnd       = 0x14016ED71ULL;
constexpr uintptr_t kAddrConsoleFlushCommands          = 0x140141E20ULL;
constexpr uintptr_t kAddrConsoleFlushCommandsEnd       = 0x140141EE2ULL;

// Verified NFS14.exe v1.4.0.0 x64 GameTime::tick (.pdata 0x1403B7230..0x1403B78B5) Mode 4 non-sim path.
// On non-sim render frames (~80% of frames at high FPS), Mode 4 computes:
//   xmm1 = 1.0 / MaxVariableFps (or 1.0 / MaxInactiveVariableFps when minimized)
//   if (xmm1 <= xmm7) xmm1 = xmm7; // xmm7 = [GameTime + 0x298], 8-sample moving avg of 30 Hz sim frame times
//   GameTime::waitForFrameTime(this, xmm1, this);
// Zeroing xmm7 at 0x1403B73BB removes Frostbite's trailing ~267 ms sim-frame average clamp across all GPUs
// and limiters (Anti-Lag 2, RTSS, NVCP, MaxFps=0, and Frostbite's own cap) while preserving
// MaxInactiveVariableFps (100 ms) when the window is minimized.
constexpr uintptr_t kAddrGameTimeTick                  = 0x1403B7230ULL;
constexpr uintptr_t kAddrGameTimeTickEnd               = 0x1403B78B5ULL;
constexpr uintptr_t kAddrGameTimeMode4NonSimCalc       = 0x1403B73BBULL;
constexpr uint8_t kBytesGameTimeMode4NonSimCalc[11]    = {
    0x0F, 0x5A, 0xC6,       // cvtps2pd xmm0, xmm6
    0x41, 0x0F, 0x28, 0xCD, // movaps   xmm1, xmm13
    0xF2, 0x0F, 0x5E, 0xC8, // divsd    xmm1, xmm0
};

// Verified NFS14.exe v1.4.0.0 x64 fb::isWindowVisible (.pdata 0x1403B66F0..0x1403B672A).
// Sole caller is GameTime::tick @ 0x1403B7390. Stock code only checks !IsIconic && IsWindowVisible,
// which stays true in unfocused Borderless/Windowed windows and prevents MaxInactiveVariableFps (10 FPS / 100ms).
constexpr uintptr_t kAddrGameTimeIsWindowVisible       = 0x1403B66F0ULL;
constexpr uintptr_t kAddrGameTimeIsWindowVisibleEnd    = 0x1403B672AULL;
constexpr uint8_t kSigGameTimeIsWindowVisible[16]      = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x33, 0xC9,
    0xE8, 0x83, 0x48, 0xDB, 0xFF, 0x48, 0x8B, 0xC8,
};

// Verified NFS14.exe v1.4.0.0 x64 fb::EnginePeer::sendPackets (entry .pdata 0x1404F87B0..0x1404F87E4).
// Called unconditionally once per render frame by Server::tickFrame (0x1403F6DF0) after EnginePeer::update
// runs dt-paced Connection::updateSendTimer (0x1404F09E0) for every connection. When m_connectionCount (+0x3A38) > 1
// (AllDrive host with 2+ peers), `seta bpl` at 0x1404F87CD switches to a tick-count modulo path assuming 30 FPS
// (`ceil(30/rate)` == 1 at 30 Hz), forcing m_canSendPacket = 1 on every render frame (4-5x packet flood at 120-165 FPS).
// Zeroing bpl (`xor bpl, bpl; nop`) keeps multi-peer hosts on the dt-paced Connection::updateSendTimer path.
constexpr uintptr_t kAddrEnginePeerSendPackets         = 0x1404F87B0ULL;
constexpr uintptr_t kAddrEnginePeerSendPacketsEnd      = 0x1404F87E4ULL;
constexpr uintptr_t kAddrEnginePeerMultiPeerSeta       = 0x1404F87CDULL;
constexpr uint8_t kSigEnginePeerSendPackets[16]        = {
    0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x60,
    0x83, 0xB9, 0x38, 0x3A, 0x00, 0x00, 0x01, 0x48,
};
constexpr uint8_t kExpectedEnginePeerMultiPeerSeta[4]  = { 0x40, 0x0F, 0x97, 0xC5 }; // seta bpl
constexpr uint8_t kPatchedEnginePeerMultiPeerZero[4]   = { 0x40, 0x30, 0xED, 0x90 }; // xor bpl, bpl; nop

// Verified NFS14.exe v1.4.0.0 x64 ClientSessionStatsEntity::getOrCreateUpdater (.pdata 0x1408C4200..0x1408C4280).
// Registers SimpleUpdater_ClientSessionStatsEntity (divider=1) on Pass 2 (UpdatePass_PostFrame, 60-240 Hz)
// instead of Pass 1 (UpdatePass_PostSim, 30 Hz), causing 2x-8x redundant PersistentData hash walks and
// OnlineManager sync checks on the main thread during FreeDrive.
constexpr uintptr_t kAddrSessionStatsUpdaterReg        = 0x1408C4200ULL;
constexpr uintptr_t kAddrSessionStatsUpdaterRegEnd     = 0x1408C4280ULL;
constexpr uintptr_t kAddrSessionStatsPassLea           = 0x1408C4256ULL;
constexpr uint8_t kSigSessionStatsUpdaterReg[16]       = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
    0x44, 0x24, 0x30, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kExpectedSessionStatsPass2[4]        = { 0x44, 0x8D, 0x42, 0x02 }; // lea r8d, [rdx + 2] (PostFrame)
constexpr uint8_t kPatchedSessionStatsPass1[4]         = { 0x44, 0x8D, 0x42, 0x01 }; // lea r8d, [rdx + 1] (PostSim)

// Verified NFS14.exe v1.4.0.0 x64 ReadOnlyDepthEnable (+0x115) & DecalVolumeRenderer DSV fix:
// - WorldRenderer::WorldRenderer (.pdata 0x1406BC3A0..0x1406BCB89) hardcodes ReadOnlyDepthEnable=0
//   at 0x1406BC5AB right above DecalVolumeEnable=1 (0x1406BC5B9), forcing Frostbite to allocate a
//   duplicate 4K D24S8 depth texture (view+0x508) and CopyResource the full depth buffer after GBuffer
//   (~0.54 ms GPU at native 4K).
// - Root cause: WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418) creates view+0x198
//   (DecalVolumeRenderer's sole RenderTargetSet, bound at drawView 0x1406DF51A) with readOnlyDepth=0
//   at 0x1406CBF55 even though DecalVolumeRenderer::render hardcodes DepthWriteMask=0 and binds the
//   depth buffer as a PS SRV. Every other post-GBuffer RTS (+0x1B0, +0x30, +0x38, +0x70, +0x1C8)
//   already honors ReadOnlyDepthEnable, and WorldRenderer::validateSettings (0x1406F5850) still
//   clamps ReadOnlyDepthEnable=0 automatically on <DX11 feature levels.
constexpr uintptr_t kAddrWorldRendererCtor             = 0x1406BC3A0ULL;
constexpr uintptr_t kAddrWorldRendererCtorEnd          = 0x1406BCB89ULL;
constexpr uintptr_t kAddrWorldRendererCtorRoDepth      = 0x1406BC5ABULL;
constexpr uint8_t kSigWorldRendererCtor[16]            = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24,
};
constexpr uint8_t kExpectedWorldRendererRoDepth0[7]    = { 0xC6, 0x80, 0x15, 0x01, 0x00, 0x00, 0x00 };
constexpr uint8_t kPatchedWorldRendererRoDepth1[7]     = { 0xC6, 0x80, 0x15, 0x01, 0x00, 0x00, 0x01 };

constexpr uintptr_t kAddrWorldRendererPrepareView      = 0x1406CA210ULL;
constexpr uintptr_t kAddrWorldRendererPrepareViewEnd   = 0x1406CD418ULL;
constexpr uintptr_t kAddrPrepareViewDecalVolRoDepth    = 0x1406CBF55ULL;
constexpr uint8_t kBytesPrepareViewDecalVolRoDepth[16] = {
    0x88, 0x85, 0x70, 0x02, 0x00, 0x00, // mov byte ptr [rbp + 0x270], al (readOnlyDepth)
    0x0F, 0xB6, 0x45, 0x21,             // movzx eax, byte ptr [rbp + 0x21]
    0x88, 0x85, 0x71, 0x02, 0x00, 0x00, // mov byte ptr [rbp + 0x271], al (readOnlyStencil)
};
constexpr size_t kOffWorldRendererSettings             = 0xC8ULL;
constexpr size_t kOffWrsReadOnlyDepthEnable            = 0x115ULL;

// NFS14.exe section bounds for overflow-safe reflection validation:
constexpr uintptr_t kExeScanStart  = 0x140000000ULL;
constexpr uintptr_t kExeScanEnd    = 0x1420BD000ULL;
constexpr uintptr_t kRdataStart    = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd      = 0x1419F0288ULL;
constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

// Frostbite 3's GameTime variable-FPS limiter computes minFrameTime = 1.0f / MaxVariableFps while
// requiring MaxVariableFps > MaxSimFps (30.0f) to keep sub-step VisualFrameInterpolation active.
// Using 10000.0f (0.1 ms min frame time) for MaxFps = 0 gives zero limiter sleep at any real GPU
// framerate while keeping variable-frame interpolation 100% active.
constexpr float kUnlimitedMaxVariableFps = 10000.0f;

// Verified fallback field offsets on WindowSettings (0x141F6B480, size 0x38),
// DxDisplaySettings (0x141F8A060, size 0x88), GameRenderSettings (0x141F49760, size 0xD0),
// WorldRenderSettings (0x141F9BBC0, size 0x2D0), VisualTerrainSettings (0x141F92350, size 0x188),
// and TerrainStreamingSettings (0x141F90E30, size 0x48):
constexpr size_t kFallbackOffDoubleNoTickWait               = 0x51ULL;
constexpr size_t kFallbackOffClientPcDeadZoneCenter         = 0x84ULL;
constexpr size_t kFallbackOffClientPcDeadZoneAxis           = 0x88ULL;

constexpr size_t kFallbackOffWinBordersEnable               = 0x30ULL;
constexpr size_t kFallbackOffWinFullscreenAutoSize          = 0x32ULL;

constexpr size_t kFallbackOffDxFullscreenHeight             = 0x28ULL;
constexpr size_t kFallbackOffDxFullscreenWidth              = 0x2CULL;
constexpr size_t kFallbackOffDxFullscreenModeEnable         = 0x70ULL;
constexpr size_t kFallbackOffDxFullscreen                   = 0x71ULL;
constexpr size_t kFallbackOffDxVsyncEnable                  = 0x72ULL;

constexpr size_t kFallbackOffRenderResolutionScale          = 0x18ULL;
constexpr size_t kFallbackOffRenderFullscreen               = 0x94ULL;
constexpr size_t kFallbackOffRenderForceVsyncEnable         = 0x95ULL;

constexpr size_t kFallbackOffWrShadowmapResolution          = 0x050ULL; // Uint32
constexpr size_t kFallbackOffWrShadowmapQuality             = 0x054ULL; // Uint32
constexpr size_t kFallbackOffWrShadowmapSliceCount          = 0x05CULL; // Uint32
constexpr size_t kFallbackOffWrShadowmapFirstSliceScale     = 0x064ULL; // Float32
constexpr size_t kFallbackOffWrShadowmapViewDistance        = 0x068ULL; // Float32
constexpr size_t kFallbackOffWrShadowmapsEnable             = 0x0F0ULL; // Boolean
constexpr size_t kFallbackOffWrTransShadowmapsEnable        = 0x0F1ULL; // Boolean
constexpr size_t kFallbackOffWrShadowmapTransBlendEnable    = 0x0F9ULL; // Boolean
constexpr size_t kFallbackOffWrDxShadowmap16BitEnable       = 0x0FDULL; // Boolean
constexpr size_t kFallbackOffWrDxSpotShadowmap16BitEnable   = 0x0FEULL; // Boolean
constexpr size_t kFallbackOffWrSpotShadowmapResolution      = 0x1D4ULL; // Uint32
constexpr size_t kFallbackOffWrSpotShadowmapLevel           = 0x1E0ULL; // QualityLevel (Int32)
constexpr size_t kFallbackOffWrDynamicEnvmapResolution      = 0x0DCULL; // Uint32 (WorldRenderSettingsBase)
constexpr size_t kFallbackOffWrDynamicEnvmapShadowRes       = 0x0E8ULL; // Uint32 (WorldRenderSettingsBase)
constexpr size_t kFallbackOffWrDynamicEnvmapEnable          = 0x153ULL; // Boolean (WorldRenderSettingsBase)
constexpr size_t kFallbackOffWrDynamicEnvmapShadowEnable    = 0x15AULL; // Boolean (WorldRenderSettingsBase)
constexpr size_t kFallbackOffWrDynamicEnvmapSkyCloudEnable  = 0x15CULL; // Boolean (WorldRenderSettingsBase)
constexpr size_t kFallbackOffWrPlanarReflectionViewScale    = 0x234ULL; // Float32 (WorldRenderSettings)
constexpr size_t kFallbackOffWrDynamicEnvmapLightingEnable  = 0x278ULL; // Boolean (WorldRenderSettings)
constexpr size_t kFallbackOffWrPlanarReflectionEnable       = 0x2B1ULL; // Boolean (WorldRenderSettings)
constexpr size_t kFallbackOffWrPlanarReflectionBlur         = 0x2B2ULL; // Boolean (WorldRenderSettings)
constexpr size_t kFallbackOffWrPostProcessAaMode            = 0x244ULL;
constexpr size_t kFallbackOffWrRenderScaleResampleMode      = 0x24CULL;
constexpr size_t kFallbackOffWrRenderScaleResampleEnable    = 0x2BCULL;

constexpr uint32_t kUnleashedSunShadowResolution            = 3072u;
constexpr uint32_t kUnleashedSpotShadowResolution           = 1024u;
constexpr float    kUnleashedShadowFirstSliceScale          = 0.32f;
constexpr float    kUnleashedShadowViewDistance             = 350.0f;
constexpr float    kStockShadowFirstSliceScale              = 0.25f;
constexpr uint32_t kStockSpotShadowResolution               = 512u;
constexpr uint32_t kStockMaxSunShadowResolution             = 2048u;
constexpr float    kStockMaxShadowViewDistance              = 250.0f;

constexpr uint32_t kUnleashedDynamicEnvmapResolution        = 1024u;
constexpr uint32_t kStockMaxDynamicEnvmapResolution         = 512u;
constexpr uint32_t kRestoredDynamicEnvmapShadowResolution   = 512u; // Game.cfg:608 (downgraded to 256 by Graphics.lua)
constexpr float    kStockUltraPlanarReflectionViewScale     = 0.4f;

constexpr size_t kFallbackOffGppsDynamicAoMethod            = 0x16CULL; // DynamicAOMethod (0=SSAO, 1=HBAO)
constexpr size_t kFallbackOffGppsDynamicAoEnable            = 0x201ULL; // Boolean
constexpr size_t kFallbackOffGppsHbaoHalfResEnable          = 0x208ULL; // Boolean

constexpr size_t kFallbackOffVtTextureSkipMipSpeed          = 0x28ULL;
constexpr size_t kFallbackOffVtAtlasSampleXFactor           = 0x38ULL;
constexpr size_t kFallbackOffVtAtlasSampleYFactor           = 0x3CULL;
constexpr size_t kFallbackOffVtTextureRenderJobCount        = 0x58ULL;
constexpr size_t kFallbackOffVtTextureRenderJobsPerFrameMax = 0x5CULL;
constexpr size_t kFallbackOffVtTextureClodFrameCount        = 0x6CULL;
constexpr size_t kFallbackOffVtStreamableTexInstBufSize     = 0x74ULL;
constexpr size_t kFallbackOffVtTextureCompressJobCount      = 0x78ULL;
constexpr size_t kFallbackOffVtSlotReuseWaitCount           = 0xB4ULL;
constexpr size_t kFallbackOffVtPatchSlotCount               = 0xCCULL;
// TerrainVTexTileCache::evictUnusedTiles (0x14063D6B0) copies pending-evict slot indices
// into an unchecked stack fixed_vector<uint16_t, 736> ([rbp-0x60..rbp+0x560), 0x5C0 bytes)
// directly ahead of its eastl::fixed_rbtree header at [rbp+0x560]; >736 overflows the stack.
constexpr uint32_t kSafeVtPatchSlotCount                    = 736u;       // stock 368

constexpr size_t kFallbackOffTsActiveFreeDataLoadJobCount   = 0x14ULL;
constexpr size_t kFallbackOffTsHeightfieldAtlasXFactor      = 0x24ULL;
constexpr size_t kFallbackOffTsHeightfieldAtlasYFactor      = 0x28ULL;
constexpr size_t kFallbackOffTsMaskAtlasXFactor             = 0x2CULL;
constexpr size_t kFallbackOffTsMaskAtlasYFactor             = 0x30ULL;
constexpr size_t kFallbackOffTsColorAtlasXFactor            = 0x38ULL;
constexpr size_t kFallbackOffTsColorAtlasYFactor            = 0x3CULL;

constexpr size_t kFallbackOffAudioDataMgrMaxReadIssue       = 0x18ULL;
constexpr size_t kFallbackOffAudioDataMgrMaxReadActive      = 0x1CULL;
constexpr uint32_t kTargetAudioDataMgrMaxReadIssueCount     = 16u;       // stock 1
constexpr uint32_t kTargetAudioDataMgrMaxReadActiveCount    = 32u;       // stock 2

using FnGetMainArgs                   = int(__cdecl*)(int*, char***, char***, int, void*);
using FnInitTerm                      = void(__cdecl*)(void*, void*);
using FnGetCommandLineA               = LPSTR(WINAPI*)();
using FnGetContainer                  = void*(__fastcall*)(uintptr_t settingsMgr, const fb::TypeInfo* typeInfo);

SRWLOCK g_iatHookLock = SRWLOCK_INIT;
std::atomic<FnGetMainArgs> g_origGetMainArgs{nullptr};
std::atomic<FnInitTerm> g_origInitTerm{nullptr};
std::atomic<FnGetCommandLineA> g_origGetCommandLineA{nullptr};
bool g_hookedGetMainArgs     = false;
bool g_hookedInitTerm        = false;
bool g_hookedGetCommandLineA = false;
ru::seh::FaultSite g_memFault{"EngineSettings::MemoryAccess"};
std::atomic<bool> g_iatHooksClosed{false};
std::atomic<int> g_armedIatHookCount{0};
HANDLE g_watchdogStopEvent = nullptr;
HANDLE g_watchdogThread    = nullptr;

void (*g_onEngineReadyCallback)() = nullptr;
std::once_flag g_engineReadyOnce;
std::atomic<bool> g_engineReadyFired{false};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid>    g_executionContextHook{};
ru::NoDestruct<SafetyHookInline> g_luaOptionSetFlushHook{};
ru::NoDestruct<SafetyHookInline> g_settingsManagerApplyHook{};
ru::NoDestruct<SafetyHookInline> g_consoleFlushCommandsHook{};
ru::NoDestruct<SafetyHookMid>    g_gameTimeMode4ClampHook{};
ru::NoDestruct<SafetyHookInline> g_gameTimeWindowVisibleHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewDecalVolRoDepthHook{};
std::atomic<bool>                g_enginePeerSendPatchApplied{false};
std::atomic<bool>                g_sessionStatsPassPatchApplied{false};
std::atomic<bool>                g_readOnlyDepthPatchApplied{false};
std::atomic<uint32_t>            g_activeEngineSettingsCalls{0};

ru::NoDestruct<std::vector<std::string>> g_persistedArgStrings{};
ru::NoDestruct<std::vector<char*>> g_persistedArgv{};
static_assert(std::is_trivially_destructible_v<decltype(g_persistedArgStrings)>);
static_assert(std::is_trivially_destructible_v<decltype(g_persistedArgv)>);

std::atomic<float> g_smoothedFrameDelta{1.0f / 30.0f};
std::atomic<uint32_t> g_vtSlotWaitFrames{12u};

// Verified SettingsManager reflection metadata (resolved lazily once engine is live):
struct SettingsReflectionCache {
    const fb::ClassInfo* ciGameTimeSettings   = nullptr;
    size_t offMaxVariableFps                  = 0; // +0x34 (Float32)
    size_t offMaxSimFps                       = 0; // +0x2C (Float32)
    size_t offForceSimRate                    = 0; // +0x30 (Uint32)
    size_t offDoubleNoTickWait                = 0; // +0x51 (Boolean)

    const fb::ClassInfo* ciClientSettings     = nullptr;
    size_t offVisualFrameInterp               = 0; // +0xCA (Boolean)
    size_t offClientVsyncEnable               = 0; // +0xC9 (Boolean)
    size_t offPcGamepadDeadZoneCenter         = 0; // +0x84 (Float32)
    size_t offPcGamepadDeadZoneAxis           = 0; // +0x88 (Float32)

    const fb::ClassInfo* ciAntSettings        = nullptr;
    size_t offInterpolatePoses                = 0; // +0x47 (Boolean)
    size_t offForcePoseUpdate                 = 0; // +0x4A (Boolean)

    const fb::ClassInfo* ciWindowSettings     = nullptr;
    size_t offBordersEnable                   = 0; // +0x30 (Boolean)
    size_t offFullscreenAutoSize              = 0; // +0x32 (Boolean)

    const fb::ClassInfo* ciDxDisplaySettings  = nullptr;
    size_t offDxFullscreenHeight              = 0; // +0x28 (Uint32)
    size_t offDxFullscreenWidth               = 0; // +0x2C (Uint32)
    size_t offDxFullscreenModeEnable          = 0; // +0x70 (Boolean)
    size_t offDxFullscreen                    = 0; // +0x71 (Boolean)
    size_t offDxVsyncEnable                   = 0; // +0x72 (Boolean)

    const fb::ClassInfo* ciGameRenderSettings = nullptr;
    size_t offResolutionScale                 = 0; // +0x18 (Float32)
    size_t offRenderFullscreen                = 0; // +0x94 (Boolean)
    size_t offForceVsyncEnable                = 0; // +0x95 (Boolean)

    const fb::ClassInfo* ciWorldRenderSettings = nullptr;
    size_t offWrShadowmapResolution            = kFallbackOffWrShadowmapResolution;
    size_t offWrShadowmapQuality               = kFallbackOffWrShadowmapQuality;
    size_t offWrShadowmapSliceCount            = kFallbackOffWrShadowmapSliceCount;
    size_t offWrShadowmapFirstSliceScale       = kFallbackOffWrShadowmapFirstSliceScale;
    size_t offWrShadowmapViewDistance          = kFallbackOffWrShadowmapViewDistance;
    size_t offWrShadowmapsEnable               = kFallbackOffWrShadowmapsEnable;
    size_t offWrTransShadowmapsEnable          = kFallbackOffWrTransShadowmapsEnable;
    size_t offWrShadowmapTransBlendEnable      = kFallbackOffWrShadowmapTransBlendEnable;
    size_t offWrDxShadowmap16BitEnable         = kFallbackOffWrDxShadowmap16BitEnable;
    size_t offWrDxSpotShadowmap16BitEnable     = kFallbackOffWrDxSpotShadowmap16BitEnable;
    size_t offWrSpotShadowmapResolution        = kFallbackOffWrSpotShadowmapResolution;
    size_t offWrSpotShadowmapLevel             = kFallbackOffWrSpotShadowmapLevel;
    size_t offWrDynamicEnvmapResolution        = kFallbackOffWrDynamicEnvmapResolution;
    size_t offWrDynamicEnvmapShadowRes         = kFallbackOffWrDynamicEnvmapShadowRes;
    size_t offWrDynamicEnvmapEnable            = kFallbackOffWrDynamicEnvmapEnable;
    size_t offWrDynamicEnvmapShadowEnable      = kFallbackOffWrDynamicEnvmapShadowEnable;
    size_t offWrDynamicEnvmapSkyCloudEnable    = kFallbackOffWrDynamicEnvmapSkyCloudEnable;
    size_t offWrPlanarReflectionViewScale      = kFallbackOffWrPlanarReflectionViewScale;
    size_t offWrDynamicEnvmapLightingEnable    = kFallbackOffWrDynamicEnvmapLightingEnable;
    size_t offWrPlanarReflectionEnable         = kFallbackOffWrPlanarReflectionEnable;
    size_t offWrPlanarReflectionBlur           = kFallbackOffWrPlanarReflectionBlur;
    size_t offPostProcessAaMode                = 0; // +0x244 (PostProcessAAMode / Int32)
    size_t offRenderScaleResampleMode          = 0; // +0x24C (ScaleResampleMode / Int32)
    size_t offRenderScaleResampleEnable        = 0; // +0x2BC (Boolean)

    const fb::ClassInfo* ciGlobalPostProcessSettings = nullptr;
    size_t offGppsDynamicAoMethod                    = 0; // +0x16C (DynamicAOMethod / Int32)
    size_t offGppsDynamicAoEnable                    = 0; // +0x201 (Boolean)
    size_t offGppsHbaoHalfResEnable                  = 0; // +0x208 (Boolean)

    const fb::ClassInfo* ciVisualTerrainSettings = nullptr;
    size_t offVtTextureSkipMipSpeed              = kFallbackOffVtTextureSkipMipSpeed;
    size_t offVtAtlasSampleXFactor               = kFallbackOffVtAtlasSampleXFactor;
    size_t offVtAtlasSampleYFactor               = kFallbackOffVtAtlasSampleYFactor;
    size_t offVtTextureRenderJobCount            = kFallbackOffVtTextureRenderJobCount;
    size_t offVtTextureRenderJobsPerFrameMax     = kFallbackOffVtTextureRenderJobsPerFrameMax;
    size_t offVtTextureClodFrameCount            = kFallbackOffVtTextureClodFrameCount;
    size_t offVtStreamableTexInstBufSize         = kFallbackOffVtStreamableTexInstBufSize;
    size_t offVtTextureCompressJobCount          = kFallbackOffVtTextureCompressJobCount;
    size_t offVtSlotReuseWaitCount               = kFallbackOffVtSlotReuseWaitCount;
    size_t offVtPatchSlotCount                   = kFallbackOffVtPatchSlotCount;

    const fb::ClassInfo* ciTerrainStreamingSettings = nullptr;
    size_t offTsActiveFreeDataLoadJobCount          = kFallbackOffTsActiveFreeDataLoadJobCount;
    size_t offTsHeightfieldAtlasXFactor             = kFallbackOffTsHeightfieldAtlasXFactor;
    size_t offTsHeightfieldAtlasYFactor             = kFallbackOffTsHeightfieldAtlasYFactor;
    size_t offTsMaskAtlasXFactor                    = kFallbackOffTsMaskAtlasXFactor;
    size_t offTsMaskAtlasYFactor                    = kFallbackOffTsMaskAtlasYFactor;
    size_t offTsColorAtlasXFactor                   = kFallbackOffTsColorAtlasXFactor;
    size_t offTsColorAtlasYFactor                   = kFallbackOffTsColorAtlasYFactor;

    const fb::ClassInfo* ciAudioSettings     = nullptr;
    size_t offAudioDataMgrMaxReadIssue       = kFallbackOffAudioDataMgrMaxReadIssue;
    size_t offAudioDataMgrMaxReadActive      = kFallbackOffAudioDataMgrMaxReadActive;
};

SettingsReflectionCache g_settingsMeta{};
std::once_flag g_resolveMetadataOnce;
std::once_flag g_verifyProfileFloatOnce;
std::atomic<bool> g_profileFloatHelpersReady{false};
std::atomic<bool> g_metadataValid{false};
SRWLOCK g_settingsSyncLock = SRWLOCK_INIT;
std::atomic<bool> g_settingsSyncInitStarted{false};
std::atomic<bool> g_settingsSyncInstalled{false};
std::atomic<int64_t> g_nextRefreshQpc{0};
std::atomic<int64_t> g_lastGameplaySimQpc{0};
std::atomic<bool> g_simulationPaused{false};
std::atomic<uintptr_t> g_targetWindowHwnd{0};
std::atomic<float> g_tempResolutionScaleOverride{0.0f};
std::atomic<bool> g_pendingResampleRestore{false};
bool g_savedResampleValid   = false;
uint8_t g_savedResampleEnable = 0u;
int32_t g_savedResampleMode   = 2;
bool g_prevAoOverrideApplied         = false;
bool g_prevShadowOverrideApplied     = false;
bool g_prevReflectionOverrideApplied = false;
SRWLOCK g_refreshRateCacheLock = SRWLOCK_INIT;
HMONITOR g_cachedRefreshMonitor = nullptr;
double g_cachedRefreshRateHz    = 0.0;
bool g_loggedUnlimitedMode      = false;
std::atomic<int64_t> g_qpcFreq{0};
bool g_loggedSimRateBaseline        = false;
bool g_loggedClientSettingsBaseline = false;
bool g_loggedVisualTerrainClamp     = false;
bool g_loggedTerrainStreamingClamp  = false;
bool g_loggedAudioSettingsClamp     = false;
float   g_lastLoggedMaxFpsTarget    = -999.0f;
bool    g_lastLoggedMaxFpsDriverLim = false;
int32_t g_lastLoggedAaTarget        = -1;
int     g_lastLoggedShadowMode      = -1; // -1=none, 0=stock, 1=unleashed
int     g_lastLoggedReflectionMode  = -1; // -1=none, 0=stock, 1=unleashed
bool    g_loggedEnvmapShadowResFix  = false;
int     g_lastLoggedAoMode          = -1; // -1=none, 0=stock, 1=hbaofull, 2=vbao

constexpr size_t kCachedContainerSlotCount = 11u;
std::atomic<uintptr_t> g_cachedSettingsMgr{0};
std::atomic<uintptr_t> g_cachedContainerPtrs[kCachedContainerSlotCount]{};
std::atomic<uintptr_t> g_cachedContainerVfts[kCachedContainerSlotCount]{};

std::atomic<int64_t>  g_nextGstDeadzoneSyncQpc{0};
std::atomic<uint32_t> g_lastSyncedDeadzoneCenterBits{0xFFFFFFFFu};
std::atomic<uint32_t> g_lastSyncedDeadzoneAxisBits{0xFFFFFFFFu};

void SyncExistingGstInputDeadzoneOverrides(float wantCenter, float wantAxis) noexcept {
    // Validate the ProfileOptionsManager singleton and GstInput hash-table header BEFORE entering
    // ProfileOptionsCategory::getFloat/setFloat, rather than wrapping lock-taking game calls in SEH
    // (an exception caught after EnterCriticalSection would skip LeaveCriticalSection and deadlock).
    uintptr_t profileMgrAddr = 0;
    if (!ru::seh::SafeReadPtr(kProfileOptionsMgrGlobalPtr, profileMgrAddr) ||
        !ru::seh::IsPlausibleAlignedPtr(profileMgrAddr, 8u)) {
        return;
    }
    const uintptr_t gstInputAddr = profileMgrAddr + kOffProfileOptionsGstInput;
    uintptr_t bucketsPtr = 0;
    uint32_t bucketCount = 0;
    if (!ru::seh::SafeReadPtr(gstInputAddr + 0x38ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(gstInputAddr + 0x40ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return;
    }

    using FnCatGetFloat = float(__fastcall*)(void* cat, const char* key, float fallback);
    using FnCatSetFloat = void(__fastcall*)(void* cat, const char* key, float value);
    const auto getFloat = reinterpret_cast<FnCatGetFloat>(kAddrProfileCategoryGetFloat);
    const auto setFloat = reinterpret_cast<FnCatSetFloat>(kAddrProfileCategorySetFloat);
    void* const gstInput = reinterpret_cast<void*>(gstInputAddr);
    const float existingCenter = getFloat(gstInput, "DeadzoneCenter", -1.0f);
    if (existingCenter >= 0.0f && std::fabs(existingCenter - wantCenter) > 0.0005f) {
        setFloat(gstInput, "DeadzoneCenter", wantCenter);
    }
    const float existingAxis = getFloat(gstInput, "DeadzoneAxis", -1.0f);
    if (existingAxis >= 0.0f && std::fabs(existingAxis - wantAxis) > 0.0005f) {
        setFloat(gstInput, "DeadzoneAxis", wantAxis);
    }
}

HWND ResolveKnownGameHwnd(HWND candidate) noexcept {
    if (candidate != nullptr && IsWindow(candidate)) {
        return candidate;
    }
    const HWND stored = reinterpret_cast<HWND>(g_targetWindowHwnd.load(std::memory_order_relaxed));
    if (stored != nullptr && IsWindow(stored)) {
        return stored;
    }
    if (mem::IsMainExecutableRivalsX64()) {
        __try {
            const HWND globalHwnd = *reinterpret_cast<HWND const*>(kPrimaryWindowHwndGlobalPtr);
            if (globalHwnd != nullptr && IsWindow(globalHwnd)) {
                return globalHwnd;
            }
        } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        }
    }
    return nullptr;
}

double QueryMonitorRefreshRateUncached(HMONITOR hMon) noexcept {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    const bool haveMonInfo = (hMon != nullptr && GetMonitorInfoW(hMon, &mi) != FALSE);

    // 1. Prefer QueryDisplayConfig so fractional/high refresh rates (e.g. 164.92 / 165.00 / 239.76 Hz)
    // are resolved to exact hardware float/double precision rather than truncated integers.
    if (haveMonInfo) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) == ERROR_SUCCESS &&
            pathCount > 0 && pathCount <= 64) {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
            if (QueryDisplayConfig(
                    QDC_ONLY_ACTIVE_PATHS,
                    &pathCount,
                    paths.data(),
                    &modeCount,
                    modes.data(),
                    nullptr) == ERROR_SUCCESS) {
                for (UINT32 i = 0; i < pathCount; ++i) {
                    const auto& path = paths[i];
                    const UINT32 num = path.targetInfo.refreshRate.Numerator;
                    const UINT32 den = path.targetInfo.refreshRate.Denominator;
                    if (den == 0) {
                        continue;
                    }
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
                    srcName.header.type      = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    srcName.header.size      = sizeof(srcName);
                    srcName.header.adapterId = path.sourceInfo.adapterId;
                    srcName.header.id        = path.sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&srcName.header) == ERROR_SUCCESS &&
                        _wcsicmp(srcName.viewGdiDeviceName, mi.szDevice) == 0) {
                        const double hz = static_cast<double>(num) / static_cast<double>(den);
                        if (std::isfinite(hz) && hz >= 30.0 && hz <= 1000.0) {
                            return hz;
                        }
                    }
                }
            }
        }
    }

    // 2. Fallback to EnumDisplaySettingsW on the target monitor (or primary display).
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (haveMonInfo && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) != FALSE &&
        dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
        return static_cast<double>(dm.dmDisplayFrequency);
    }
    dm = DEVMODEW{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) != FALSE &&
        dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
        return static_cast<double>(dm.dmDisplayFrequency);
    }

    // Standard PC desktop monitor fallback when Win32 display-frequency APIs return 0 (MaxFps = -1);
    // valid >= 30 Hz hardware display refresh rates are returned directly above.
    return 60.0;
}

double GetTargetDisplayRefreshRateDouble(HWND hwnd, bool forceRequery = false) {
    HMONITOR hMon = nullptr;
    const HWND effectiveHwnd = ResolveKnownGameHwnd(hwnd);
    if (effectiveHwnd != nullptr) {
        hMon = MonitorFromWindow(effectiveHwnd, MONITOR_DEFAULTTONEAREST);
    }
    if (hMon == nullptr) {
        hMon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }

    if (!forceRequery) {
        AcquireSRWLockShared(&g_refreshRateCacheLock);
        if (hMon == g_cachedRefreshMonitor && g_cachedRefreshRateHz >= 30.0) {
            const double cached = g_cachedRefreshRateHz;
            ReleaseSRWLockShared(&g_refreshRateCacheLock);
            return cached;
        }
        ReleaseSRWLockShared(&g_refreshRateCacheLock);
    }

    const double queriedHz = QueryMonitorRefreshRateUncached(hMon);

    bool changed = false;
    AcquireSRWLockExclusive(&g_refreshRateCacheLock);
    if (hMon != g_cachedRefreshMonitor || std::fabs(queriedHz - g_cachedRefreshRateHz) > 0.05) {
        g_cachedRefreshMonitor = hMon;
        g_cachedRefreshRateHz  = queriedHz;
        changed = true;
    }
    ReleaseSRWLockExclusive(&g_refreshRateCacheLock);

    if (changed) {
        log::Info("Framerate: MaxFps=-1 -> detected active display refresh rate %.2f Hz.", queriedHz);
    }
    return queriedHz;
}

float GetTargetDisplayRefreshRate(HWND hwnd, bool forceRequery = false) {
    return static_cast<float>(GetTargetDisplayRefreshRateDouble(hwnd, forceRequery));
}

float ResolveDesiredMaxVariableFps(const Config& cfg, HWND hwnd, bool forceDisplayRequery = false) {
    if (cfg.maxFps < 0) {
        return GetTargetDisplayRefreshRate(hwnd, forceDisplayRequery);
    }
    if (cfg.maxFps == 0) {
        return kUnlimitedMaxVariableFps;
    }
    return static_cast<float>(cfg.maxFps);
}

// Computes physical VT atlas tile retirement wait frames (~66-70 ms across multi-frame DX11 queues):
// Bounded to [6, 20] using std::min(effectiveTargetFps, 300.0f) when uncapped (e.g. 11 frames at 157 FPS).
uint32_t ComputeTerrainWaitFrames(const Config& cfg, float desiredMaxVariableFps) noexcept {
    const float rawTarget = (cfg.maxFps == 0)
        ? std::min(desiredMaxVariableFps, 300.0f)
        : std::clamp(desiredMaxVariableFps, 30.0f, 300.0f);
    const float effectiveTargetFps = std::min(std::max(rawTarget, 30.0f), 300.0f);
    const uint32_t waitFrames = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::ceil(2.0 * (static_cast<double>(effectiveTargetFps) / 30.0))),
        6u,
        20u);
    return waitFrames;
}

std::string ToLower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool IsManagedTerrainCliArg(std::string_view low) noexcept {
    return low == "-visualterrain.textureskipmipspeed" ||
           low == "-visualterrain.textureatlassamplecountxfactor" ||
           low == "-visualterrain.textureatlassamplecountyfactor" ||
           low == "-visualterrain.texturerenderjobcount" ||
           low == "-visualterrain.texturerenderjobslaunchedperframecountmax" ||
           low == "-visualterrain.textureclodframecount" ||
           low == "-visualterrain.texturestreamabletextureinstancebuffersize" ||
           low == "-visualterrain.texturecompressjobcount" ||
           low == "-visualterrain.slotreusewaitcount" ||
           low == "-visualterrain.patchslotcount" ||
           low == "-terrainstreaming.activefreestreamingdataloadjobcount" ||
           low == "-terrainstreaming.heightfieldatlassamplecountxfactor" ||
           low == "-terrainstreaming.heightfieldatlassamplecountyfactor" ||
           low == "-terrainstreaming.maskatlassamplecountxfactor" ||
           low == "-terrainstreaming.maskatlassamplecountyfactor" ||
           low == "-terrainstreaming.coloratlassamplecountxfactor" ||
           low == "-terrainstreaming.coloratlassamplecountyfactor";
}

bool IsPointerInsideModule(HMODULE mod, const void* ptr) {
    if (!mod || !ptr) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    return mem::IsRangeWithin(addr, 1, base, base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage));
}

void RestoreEarlyIatHooks() {
    AcquireSRWLockExclusive(&g_iatHookLock);
    g_iatHooksClosed.store(true, std::memory_order_release);
    if (g_hookedGetMainArgs) {
        if (const FnGetMainArgs orig = g_origGetMainArgs.load(std::memory_order_acquire)) {
            mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedGetMainArgs = false;
    }
    if (g_hookedInitTerm) {
        if (const FnInitTerm orig = g_origInitTerm.load(std::memory_order_acquire)) {
            mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedInitTerm = false;
    }
    if (g_hookedGetCommandLineA) {
        if (const FnGetCommandLineA orig = g_origGetCommandLineA.load(std::memory_order_acquire)) {
            mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedGetCommandLineA = false;
    }
    g_armedIatHookCount.store(0, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatHookLock);
}

void OnExecutionContextCtor(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    const int argcOld = static_cast<int>(ctx.rdx);
    char** const argvOld = reinterpret_cast<char**>(ctx.r8);

    if (argcOld <= 0 || argcOld > 512 || !argvOld) {
        log::Warn("ExecutionContext hook saw unexpected argc=%d argv=%p; skipping arg injection", argcOld, argvOld);
        return;
    }

    const Config& cfg = Config::Get();
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argcOld) + 64);

    // Preserve argv[0] (executable path)
    args.emplace_back(argvOld[0] ? argvOld[0] : "NFS14.exe");

    auto isOptionValueToken = [](const char* tok) noexcept -> bool {
        if (!tok || tok[0] == '\0') {
            return false;
        }
        if (tok[0] != '-') {
            return true;
        }
        return std::isdigit(static_cast<unsigned char>(tok[1])) != 0;
    };

    for (int i = 1; i < argcOld; ++i) {
        if (!argvOld[i]) {
            continue;
        }
        const std::string_view tok(argvOld[i]);
        const std::string low = ToLower(tok);

        // Strip physics-breaking simulation rate overrides that conflict with 30 Hz simulation.
        if (low == "-gametime.maxsimfps" || low == "-gametime.forcesimrate") {
            log::Warn(
                "Removed conflicting launch argument '%.*s' so Frostbite physics remain locked at 30 Hz.",
                static_cast<int>(tok.size()),
                tok.data());
            if (i + 1 < argcOld && isOptionValueToken(argvOld[i + 1])) {
                ++i;
            }
            continue;
        }

        // Deduplicate settings managed by RivalsUnleashed.ini so INI settings take clean precedence.
        const bool managedFlag =
            low == "-gametime.maxvariablefps" ||
            low == "-gametime.doublenotickwait" ||
            low == "-client.visualframeinterpolation" ||
            low == "-disable-client-correction" ||
            low == "-gamerender.resolutionscale" ||
            low == "-render.resolutionscale" ||
            low == "-worldrender.postprocessantialiasingmode" ||
            IsManagedTerrainCliArg(low) ||
            low == "-renderdevice.vsyncenable" ||
            low == "-dxdisplay.vsyncenable" ||
            low == "-client.vsyncenable" ||
            low == "-gamerender.forcevsyncenable" ||
            (low == "-window.posx" ||
             low == "-window.posy" ||
             low == "-window.width" ||
             low == "-window.height" ||
             low == "-window.bordersenable" ||
             low == "-window.autosize" ||
             low == "-window.fullscreenautosize" ||
             low == "-renderdevice.fullscreenmodeenable" ||
             low == "-renderdevice.fullscreen" ||
             low == "-dxdisplay.fullscreenmodeenable" ||
             low == "-dxdisplay.fullscreen" ||
             low == "-gamerender.fullscreen" ||
             low == "-ant.interpolateposes" ||
             low == "-ant.forceposeupdate");

        if (managedFlag) {
            if (i + 1 < argcOld && isOptionValueToken(argvOld[i + 1])) {
                ++i;
            }
            continue;
        }

        // Keep all other arguments (e.g. Frosty's `-dataPath ModData/Default`, `-Render.ForceFov`, etc.).
        args.emplace_back(tok);
    }

    const float desiredStartupFps = ResolveDesiredMaxVariableFps(cfg, nullptr, true);
    const int effectiveCliMaxFps  = static_cast<int>(std::lround(desiredStartupFps));
    const uint32_t waitFrames     = ComputeTerrainWaitFrames(cfg, desiredStartupFps);
    g_vtSlotWaitFrames.store(waitFrames, std::memory_order_relaxed);

    if (cfg.maxFps == 0) {
        log::Info("Framerate: MaxFps=0 -> unlimited framerate active.");
    }

    args.emplace_back("-disable-client-correction");
    args.emplace_back("false");

    args.emplace_back("-Client.VisualFrameInterpolation");
    args.emplace_back("1");

    args.emplace_back("-GameTime.MaxVariableFps");
    args.emplace_back(std::to_string(effectiveCliMaxFps));

    // Prevent GameTime::tick Mode 4 (0x1403B73E6) from sleeping a second time on non-sim frames
    // whenever a 30 Hz simulation tick runs slower than non-sim frames.
    args.emplace_back("-GameTime.DoubleNoTickWait");
    args.emplace_back("0");

    if (cfg.windowMode == WindowMode::Borderless) {
        RECT monRect{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        HMONITOR hPrimary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hPrimary && GetMonitorInfoW(hPrimary, &mi)) {
            monRect = mi.rcMonitor;
        }
        const int monW = monRect.right - monRect.left;
        const int monH = monRect.bottom - monRect.top;

        args.emplace_back("-Window.PosX");
        args.emplace_back(std::to_string(monRect.left));
        args.emplace_back("-Window.PosY");
        args.emplace_back(std::to_string(monRect.top));
        if (monW > 0 && monH > 0) {
            args.emplace_back("-Window.Width");
            args.emplace_back(std::to_string(monW));
            args.emplace_back("-Window.Height");
            args.emplace_back(std::to_string(monH));
        }
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("0");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("1");
        args.emplace_back("-RenderDevice.FullscreenModeEnable");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.Fullscreen");
        args.emplace_back("0");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("0");
    } else if (cfg.windowMode == WindowMode::Windowed) {
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("1");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.FullscreenModeEnable");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.Fullscreen");
        args.emplace_back("0");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("0");
    } else if (cfg.windowMode == WindowMode::Fullscreen) {
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("0");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.FullscreenModeEnable");
        args.emplace_back("1");
        args.emplace_back("-RenderDevice.Fullscreen");
        args.emplace_back("1");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("1");
    }

    {
        const int aaMode = std::clamp(static_cast<int>(cfg.antiAliasing), 0, 5);
        args.emplace_back("-WorldRender.PostProcessAntialiasingMode");
        args.emplace_back(std::to_string(aaMode));

        const int clampedScalePct = std::clamp(cfg.resolutionScale, 50, 150);
        char scaleBuf[32]{};
        std::snprintf(scaleBuf, sizeof(scaleBuf), "%.2f", static_cast<double>(clampedScalePct) / 100.0);
        args.emplace_back("-GameRender.ResolutionScale");
        args.emplace_back(scaleBuf);
    }

    // GameRenderer::ctor (0x14029420D) registers DxDisplaySettings under "RenderDevice"
    // (Scripts/Game.cfg:615 sets RenderDevice.VsyncEnable 1; ClientSettings.VsyncEnable +0xC9 is dead).
    args.emplace_back("-RenderDevice.VSyncEnable");
    args.emplace_back(cfg.vsync ? "1" : "0");
    if (!cfg.vsync) {
        args.emplace_back("-GameRender.ForceVSyncEnable");
        args.emplace_back("0");
    }

    args.emplace_back("-Ant.InterpolatePoses");
    args.emplace_back("0");
    args.emplace_back("-Ant.ForcePoseUpdate");
    args.emplace_back("1");

    // High-FPS / high-speed VisualTerrain & TerrainStreaming settings (preventing distant mountain VT
    // atlas tile thrashing, mip-skip square artifacts, 4-bit CLOD nibble overflow, fixed node pool
    // exhaustion, and CAS job starvation):
    args.emplace_back("-VisualTerrain.TextureSkipMipSpeed");
    args.emplace_back("120");
    args.emplace_back("-VisualTerrain.TextureAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-VisualTerrain.TextureAtlasSampleCountYFactor");
    args.emplace_back("2");
    args.emplace_back("-VisualTerrain.TextureRenderJobCount");
    args.emplace_back("8");
    args.emplace_back("-VisualTerrain.TextureRenderJobsLaunchedPerFrameCountMax");
    args.emplace_back("8");
    args.emplace_back("-VisualTerrain.TextureClodFrameCount");
    args.emplace_back("15");
    args.emplace_back("-VisualTerrain.TextureStreamableTextureInstanceBufferSize");
    args.emplace_back("1048576");
    args.emplace_back("-VisualTerrain.TextureCompressJobCount");
    args.emplace_back("8");
    args.emplace_back("-VisualTerrain.SlotReuseWaitCount");
    args.emplace_back(std::to_string(waitFrames));
    args.emplace_back("-VisualTerrain.PatchSlotCount");
    args.emplace_back(std::to_string(kSafeVtPatchSlotCount));

    args.emplace_back("-TerrainStreaming.ActiveFreeStreamingDataLoadJobCount");
    args.emplace_back("8");
    args.emplace_back("-TerrainStreaming.HeightfieldAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.HeightfieldAtlasSampleCountYFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.MaskAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.MaskAtlasSampleCountYFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.ColorAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.ColorAtlasSampleCountYFactor");
    args.emplace_back("2");

    // Un-choke SoundDataManager chunk I/O issue/active caps (stock 1 issue/frame, 2 active reads)
    // so first-load UI waves in Hideout are not starved behind world/texture/mesh CAS streaming.
    // Note: vanilla Win32 initfs_Win32 already overrides Audio.DataManagerCacheSize to 104857600 (100 MiB);
    // do not override DataManagerCacheSize downward because HP2 mounts >32 MiB of bundle audio.
    args.emplace_back("-Audio.DataManagerMaxReadIssueCount");
    args.emplace_back(std::to_string(kTargetAudioDataMgrMaxReadIssueCount));
    args.emplace_back("-Audio.DataManagerMaxReadActiveCount");
    args.emplace_back(std::to_string(kTargetAudioDataMgrMaxReadActiveCount));

    *g_persistedArgStrings = std::move(args);
    g_persistedArgv->clear();
    g_persistedArgv->reserve(g_persistedArgStrings->size() + 1);

    std::string summary;
    for (size_t i = 0; i < g_persistedArgStrings->size(); ++i) {
        g_persistedArgv->push_back((*g_persistedArgStrings)[i].data());
        if (i > 0) {
            if (!summary.empty()) {
                summary += ' ';
            }
            summary += (*g_persistedArgStrings)[i];
        }
    }
    g_persistedArgv->push_back(nullptr);

    ctx.rdx = static_cast<uintptr_t>(g_persistedArgStrings->size());
    ctx.r8 = reinterpret_cast<uintptr_t>(g_persistedArgv->data());

    log::Info("Applied ExecutionContext arguments (%zu tokens).", g_persistedArgStrings->size());
    log::Debug("ExecutionContext args: %s", summary.c_str());
}

void FireEngineReadyInternal(const char* triggerSource) {
    std::call_once(g_engineReadyOnce, [triggerSource]() {
        RestoreEarlyIatHooks();

        log::Info("Engine unpack barrier passed via %s; installing hooks.", triggerSource ? triggerSource : "unknown");

        // Pre-warm SafetyHook's global allocator on this single bootstrap thread before
        // installing any hook (mitigates /Zc:threadSafeInit- static init races).
        (void)safetyhook::Allocator::global();

        // Detect legacy FramerateUnlocker.asi or any pre-existing JMP hook on ExecutionContext::ctor (+0x0D).
        {
            const bool hasLegacyAsi = (GetModuleHandleW(L"FramerateUnlocker.asi") != nullptr);
            uint8_t hookBytes[5]{};
            bool hasPreHook = false;
            uintptr_t jumpTarget = 0u;
            if (mem::IsMemoryReadable(kExecutionContextMidAddr, sizeof(hookBytes))) {
                std::memcpy(hookBytes, reinterpret_cast<const void*>(kExecutionContextMidAddr), sizeof(hookBytes));
                if (hookBytes[0] == 0xE9) {
                    int32_t rel = 0;
                    std::memcpy(&rel, hookBytes + 1, sizeof(rel));
                    jumpTarget = static_cast<uintptr_t>(
                        static_cast<intptr_t>(kExecutionContextMidAddr + 5u) + static_cast<intptr_t>(rel));
                    hasPreHook = true;
                }
            }
            if (hasLegacyAsi || hasPreHook) {
                if (hasPreHook) {
                    log::Error(
                        "CONFLICT DETECTED: Legacy FramerateUnlocker.asi=%d, ExecutionContext hook @ 0x%llX already patched (jmp -> 0x%llX). "
                        "Remove FramerateUnlocker.asi, any standalone ASI loader, commands.txt, and RivalsUnlocked.fbpack.",
                        hasLegacyAsi ? 1 : 0,
                        static_cast<unsigned long long>(kExecutionContextMidAddr),
                        static_cast<unsigned long long>(jumpTarget));
                } else {
                    log::Error(
                        "CONFLICT DETECTED: Legacy FramerateUnlocker.asi is loaded alongside Rivals Unleashed. "
                        "Remove FramerateUnlocker.asi, any standalone ASI loader, commands.txt, and RivalsUnlocked.fbpack.");
                }
                log::WriteCrashLine(
                    "RivalsUnleashed: CONFLICT DETECTED (legacy FramerateUnlocker.asi or pre-hooked ExecutionContext 0x14016860D).\n");
            }
        }

        if (ru::hooks::VerifyFunctionPdataContaining(
                kExecutionContextMidAddr,
                kExecutionContextBegin,
                kExecutionContextEnd,
                "fb::ExecutionContext::ctor",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeEngineSettingsCalls, 200);
            if (tx.AddMidVerified(
                    g_executionContextHook,
                    kExecutionContextMidAddr,
                    kSigExecutionContextMid,
                    sizeof(kSigExecutionContextMid),
                    &OnExecutionContextCtor,
                    "fb::ExecutionContext::ctor")) {
                tx.Commit();
                log::Info("Installed ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            } else {
                tx.Rollback();
                log::Error("Failed to install ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            }
        } else {
            log::Error("ExecutionContext .pdata verification failed for 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
        }

        if (g_onEngineReadyCallback) {
            g_onEngineReadyCallback();
        }
        g_engineReadyFired.store(true, std::memory_order_release);
    });
}

void __cdecl Hooked_InitTerm(void* pfbegin, void* pfend) {
    const FnInitTerm orig = g_origInitTerm.load(std::memory_order_acquire);
    if (orig) {
        orig(pfbegin, pfend);
    }
    // Only fire AFTER C++ static initializers (__xc_a..__xc_z in .rdata) have finished running!
    const auto beginAddr = reinterpret_cast<uintptr_t>(pfbegin);
    if (!g_engineReadyFired.load(std::memory_order_acquire) &&
        mem::IsRangeWithin(beginAddr, sizeof(void*), kRdataStart, kRdataEnd) &&
        mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!_initterm");
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!__getmainargs");
    }
    const FnGetMainArgs orig = g_origGetMainArgs.load(std::memory_order_acquire);
    return orig ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

LPSTR WINAPI Hooked_GetCommandLineA() {
    const FnGetCommandLineA orig = g_origGetCommandLineA.load(std::memory_order_acquire);
    LPSTR cmd = orig ? orig() : nullptr;
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("KERNEL32!GetCommandLineA");
    }
    return cmd;
}

int TryArmEarlyIatHooks(bool logDiagnostics) {
    if (g_engineReadyFired.load(std::memory_order_acquire) ||
        g_iatHooksClosed.load(std::memory_order_acquire)) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_iatHookLock);
    if (g_engineReadyFired.load(std::memory_order_acquire) ||
        g_iatHooksClosed.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_iatHookLock);
        return 0;
    }

    int newlyArmed = 0;
    HMODULE hMsvcr = GetModuleHandleW(L"MSVCR110.dll");
    if (hMsvcr) {
        if (!g_hookedInitTerm && mem::IsMemoryReadable(kIatMsvcrInitTerm, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrInitTerm);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                g_origInitTerm.store(reinterpret_cast<FnInitTerm>(cur), std::memory_order_release);
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(&Hooked_InitTerm), &orig)) {
                    if (orig) {
                        g_origInitTerm.store(reinterpret_cast<FnInitTerm>(orig), std::memory_order_release);
                    }
                    g_hookedInitTerm = true;
                    ++newlyArmed;
                } else {
                    g_origInitTerm.store(nullptr, std::memory_order_release);
                }
            }
        }

        if (!g_hookedGetMainArgs && mem::IsMemoryReadable(kIatMsvcrGetMainArgs, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrGetMainArgs);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                g_origGetMainArgs.store(reinterpret_cast<FnGetMainArgs>(cur), std::memory_order_release);
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(&Hooked_GetMainArgs), &orig)) {
                    if (orig) {
                        g_origGetMainArgs.store(reinterpret_cast<FnGetMainArgs>(orig), std::memory_order_release);
                    }
                    g_hookedGetMainArgs = true;
                    ++newlyArmed;
                } else {
                    g_origGetMainArgs.store(nullptr, std::memory_order_release);
                }
            }
        }
    }

    HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.dll");
    if (hKernel32 && !g_hookedGetCommandLineA && mem::IsMemoryReadable(kIatKernelGetCmdLineA, sizeof(void*))) {
        void* cur = *reinterpret_cast<void* const*>(kIatKernelGetCmdLineA);
        if (IsPointerInsideModule(hKernel32, cur)) {
            g_origGetCommandLineA.store(reinterpret_cast<FnGetCommandLineA>(cur), std::memory_order_release);
            void* orig = nullptr;
            if (mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(&Hooked_GetCommandLineA), &orig)) {
                if (orig) {
                    g_origGetCommandLineA.store(reinterpret_cast<FnGetCommandLineA>(orig), std::memory_order_release);
                }
                g_hookedGetCommandLineA = true;
                ++newlyArmed;
            } else {
                g_origGetCommandLineA.store(nullptr, std::memory_order_release);
            }
        }
    }

    const int totalArmed =
        (g_hookedInitTerm ? 1 : 0) +
        (g_hookedGetMainArgs ? 1 : 0) +
        (g_hookedGetCommandLineA ? 1 : 0);
    g_armedIatHookCount.store(totalArmed, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatHookLock);

    if (logDiagnostics) {
        log::Info("Bootstrap: armed %d early IAT hook(s).", totalArmed);
    } else if (newlyArmed > 0) {
        log::Info("Bootstrap: armed %d deferred IAT hook(s) (total=%d).", newlyArmed, totalArmed);
    }

    return totalArmed;
}

DWORD WINAPI DeferredUnpackWatchdogThread(LPVOID) {
    ULONGLONG unpackDetectedTick = 0;

    for (int attempt = 0; attempt < 12000; ++attempt) {
        if (g_engineReadyFired.load(std::memory_order_acquire) ||
            g_iatHooksClosed.load(std::memory_order_acquire)) {
            return 0;
        }
        if (g_watchdogStopEvent != nullptr) {
            if (WaitForSingleObject(g_watchdogStopEvent, 5) != WAIT_TIMEOUT) {
                return 0;
            }
        } else {
            Sleep(5);
        }
        if (g_engineReadyFired.load(std::memory_order_acquire) ||
            g_iatHooksClosed.load(std::memory_order_acquire)) {
            return 0;
        }

        if (g_armedIatHookCount.load(std::memory_order_acquire) < 3) {
            TryArmEarlyIatHooks(false);
        }

        if (mem::IsExecutableUnpacked()) {
            const ULONGLONG now = GetTickCount64();
            if (unpackDetectedTick == 0) {
                unpackDetectedTick = now;
            }
            const ULONGLONG elapsedMs = now - unpackDetectedTick;
            const bool hasIatHooks = g_armedIatHookCount.load(std::memory_order_acquire) > 0;
            const ULONGLONG graceMs = hasIatHooks ? 15000ULL : 500ULL;

            if (elapsedMs >= graceMs) {
                FireEngineReadyInternal("DeferredUnpackWatchdog");
                return 0;
            }
        }
    }

    if (!g_engineReadyFired.load(std::memory_order_acquire)) {
        log::Warn("Deferred unpack watchdog timed out waiting for NFS14.exe .text unpack.");
    }
    return 0;
}

// ============================================================================
// Overflow-Safe & SEH-Guarded Direct fb::SettingsManager Synchronization
// ============================================================================

bool IsValidRdataCString(const mem::ReadableRangeCache& cache, const char* str) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(str);
    if (!mem::IsRangeWithin(addr, 2, kRdataStart, kRdataEnd)) {
        return false;
    }
    const size_t maxLen = std::min<size_t>(128, kRdataEnd - addr);
    if (!cache.IsReadable(addr, maxLen) || str[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < maxLen; ++i) {
        const unsigned char c = static_cast<unsigned char>(str[i]);
        if (c == '\0') {
            return i >= 2;
        }
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return false;
}

const char* SafeGetTypeInfoName(const mem::ReadableRangeCache& cache, const fb::TypeInfo* ti) noexcept {
    const auto tiAddr = reinterpret_cast<uintptr_t>(ti);
    const bool inKnownRange =
        mem::IsRangeWithin(tiAddr, sizeof(fb::TypeInfo), kTypeInfoStart, kTypeInfoEnd) ||
        mem::IsRangeWithin(tiAddr, sizeof(fb::TypeInfo), kDataStart, kDataEnd);
    if (!inKnownRange || !cache.IsReadable(tiAddr, sizeof(fb::TypeInfo))) {
        return nullptr;
    }

    const fb::TypeInfo::TypeInfoData* data = ti->getTypeInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    const bool validDataRange =
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kTypeInfoStart, kTypeInfoEnd) ||
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kDataStart, kDataEnd) ||
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kRdataStart, kRdataEnd);
    if (!validDataRange || !cache.IsReadable(dataAddr, sizeof(fb::TypeInfo::TypeInfoData))) {
        return nullptr;
    }
    return IsValidRdataCString(cache, data->name) ? data->name : nullptr;
}

const char* SafeGetClassInfoName(const mem::ReadableRangeCache& cache, const fb::ClassInfo* ci) noexcept {
    const auto ciAddr = reinterpret_cast<uintptr_t>(ci);
    if (!mem::IsRangeWithin(ciAddr, sizeof(fb::ClassInfo), kTypeInfoStart, kTypeInfoEnd) ||
        !cache.IsReadable(ciAddr, sizeof(fb::ClassInfo))) {
        return nullptr;
    }

    const fb::ClassInfoData* data = ci->getClassInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    if (!mem::IsRangeWithin(dataAddr, sizeof(fb::ClassInfoData), kTypeInfoStart, kTypeInfoEnd) ||
        !cache.IsReadable(dataAddr, sizeof(fb::ClassInfoData))) {
        return nullptr;
    }
    return IsValidRdataCString(cache, data->basicInfo.name) ? data->basicInfo.name : nullptr;
}

size_t FindVerifiedFieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* expectedClassName,
    const char* fieldName,
    const char* expectedTypeName) noexcept {
    const char* cname = SafeGetClassInfoName(cache, ci);
    if (!cname || std::strcmp(cname, expectedClassName) != 0) {
        return 0;
    }

    const fb::ClassInfoData* data = ci->getClassInfoData();
    const fb::u16 totalSize = data->basicInfo.totalSize;
    const fb::u8 count = data->basicInfo.fieldCount;
    const fb::FieldInfoData* fields = data->fields;
    const auto fieldsAddr = reinterpret_cast<uintptr_t>(fields);

    if (count == 0 || !fields) {
        return 0;
    }

    const size_t span = static_cast<size_t>(count) * sizeof(fb::FieldInfoData);
    if (!mem::IsRangeWithin(fieldsAddr, span, kFieldInfStart, kFieldInfEnd) ||
        !cache.IsReadable(fieldsAddr, span)) {
        return 0;
    }

    for (fb::u8 i = 0; i < count; ++i) {
        const char* fname = fields[i].name;
        if (!IsValidRdataCString(cache, fname) || std::strcmp(fname, fieldName) != 0) {
            continue;
        }
        const size_t off = static_cast<size_t>(fields[i].fieldOffset);
        if (off < sizeof(fb::DataContainer) || (totalSize > 0 && off >= totalSize)) {
            continue;
        }
        if (expectedTypeName != nullptr && fields[i].fieldTypePtr != nullptr) {
            const char* ftype = SafeGetTypeInfoName(cache, fields[i].fieldTypePtr);
            if (!ftype || std::strcmp(ftype, expectedTypeName) != 0) {
                continue;
            }
        }
        return off;
    }
    return 0;
}

size_t FindVerifiedInt32FieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* expectedClassName,
    const char* fieldName,
    size_t fallbackOffset) noexcept {
    size_t off = FindVerifiedFieldOffset(cache, ci, expectedClassName, fieldName, "Uint32");
    if (off == 0) {
        off = FindVerifiedFieldOffset(cache, ci, expectedClassName, fieldName, "Int32");
    }
    return off != 0 ? off : fallbackOffset;
}

size_t FindVerifiedFloat32FieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* expectedClassName,
    const char* fieldName,
    size_t fallbackOffset) noexcept {
    const size_t off = FindVerifiedFieldOffset(cache, ci, expectedClassName, fieldName, "Float32");
    return off != 0 ? off : fallbackOffset;
}

size_t FindVerifiedBoolFieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* expectedClassName,
    const char* fieldName,
    size_t fallbackOffset) noexcept {
    const size_t off = FindVerifiedFieldOffset(cache, ci, expectedClassName, fieldName, "Boolean");
    return off != 0 ? off : fallbackOffset;
}

size_t FindVerifiedEnumOrInt32FieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* expectedClassName,
    const char* fieldName,
    const char* expectedEnumTypeName,
    size_t fallbackOffset) noexcept {
    size_t off = FindVerifiedFieldOffset(cache, ci, expectedClassName, fieldName, expectedEnumTypeName);
    if (off == 0) {
        off = FindVerifiedInt32FieldOffset(cache, ci, expectedClassName, fieldName, 0);
    }
    return off != 0 ? off : fallbackOffset;
}

void PopulateSettingsMetadataBody(const mem::ReadableRangeCache* cache) noexcept {
    const auto* ciTime   = reinterpret_cast<const fb::ClassInfo*>(kClassInfoGameTimeSettings);
    const auto* ciClient = reinterpret_cast<const fb::ClassInfo*>(kClassInfoClientSettings);
    const auto* ciAnt    = reinterpret_cast<const fb::ClassInfo*>(kClassInfoAntSettings);
    const auto* ciWin    = reinterpret_cast<const fb::ClassInfo*>(kClassInfoWindowSettings);
    const auto* ciDx     = reinterpret_cast<const fb::ClassInfo*>(kClassInfoDxDisplaySettings);
    const auto* ciRender = reinterpret_cast<const fb::ClassInfo*>(kClassInfoGameRenderSettings);
    const auto* ciWorld     = reinterpret_cast<const fb::ClassInfo*>(kClassInfoWorldRenderSettings);
    const auto* ciWorldBase = reinterpret_cast<const fb::ClassInfo*>(kClassInfoWorldRenderSettingsBase);
    const auto* ciGpps      = reinterpret_cast<const fb::ClassInfo*>(kClassInfoGlobalPostProcessSettings);
    const auto* ciVt     = reinterpret_cast<const fb::ClassInfo*>(kClassInfoVisualTerrainSettings);
    const auto* ciTs     = reinterpret_cast<const fb::ClassInfo*>(kClassInfoTerrainStreamingSettings);
    const auto* ciAudio  = reinterpret_cast<const fb::ClassInfo*>(kClassInfoAudioSettings);

    g_settingsMeta.offMaxVariableFps   = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "MaxVariableFps", "Float32");
    g_settingsMeta.offMaxSimFps        = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "MaxSimFps", "Float32");
    g_settingsMeta.offForceSimRate     = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "ForceSimRate", "Uint32");
    g_settingsMeta.offDoubleNoTickWait = FindVerifiedBoolFieldOffset(*cache, ciTime, "GameTimeSettings", "DoubleNoTickWait", kFallbackOffDoubleNoTickWait);
    if (g_settingsMeta.offMaxVariableFps != 0) {
        g_settingsMeta.ciGameTimeSettings = ciTime;
    }

    g_settingsMeta.offVisualFrameInterp       = FindVerifiedFieldOffset(*cache, ciClient, "ClientSettings", "VisualFrameInterpolation", "Boolean");
    g_settingsMeta.offClientVsyncEnable       = FindVerifiedFieldOffset(*cache, ciClient, "ClientSettings", "VsyncEnable", "Boolean");
    g_settingsMeta.offPcGamepadDeadZoneCenter = FindVerifiedFloat32FieldOffset(*cache, ciClient, "ClientSettings", "PCGamepadDeadZoneCenter", kFallbackOffClientPcDeadZoneCenter);
    g_settingsMeta.offPcGamepadDeadZoneAxis   = FindVerifiedFloat32FieldOffset(*cache, ciClient, "ClientSettings", "PCGamepadDeadZoneAxis", kFallbackOffClientPcDeadZoneAxis);
    if (g_settingsMeta.offVisualFrameInterp != 0) {
        g_settingsMeta.ciClientSettings = ciClient;
    }

    g_settingsMeta.offInterpolatePoses = FindVerifiedFieldOffset(*cache, ciAnt, "AntSettings", "InterpolatePoses", "Boolean");
    g_settingsMeta.offForcePoseUpdate  = FindVerifiedFieldOffset(*cache, ciAnt, "AntSettings", "ForcePoseUpdate", "Boolean");
    if (g_settingsMeta.offInterpolatePoses != 0 && g_settingsMeta.offForcePoseUpdate != 0) {
        g_settingsMeta.ciAntSettings = ciAnt;
    }

    const char* winName = SafeGetClassInfoName(*cache, ciWin);
    if (winName && std::strcmp(winName, "WindowSettings") == 0 && ciWin->getSize() >= 0x38) {
        g_settingsMeta.ciWindowSettings      = ciWin;
        g_settingsMeta.offBordersEnable      = FindVerifiedBoolFieldOffset(*cache, ciWin, "WindowSettings", "BordersEnable", kFallbackOffWinBordersEnable);
        g_settingsMeta.offFullscreenAutoSize = FindVerifiedBoolFieldOffset(*cache, ciWin, "WindowSettings", "FullscreenAutoSize", kFallbackOffWinFullscreenAutoSize);
    }

    const char* dxName = SafeGetClassInfoName(*cache, ciDx);
    if (dxName && std::strcmp(dxName, "DxDisplaySettings") == 0 && ciDx->getSize() >= 0x78) {
        g_settingsMeta.ciDxDisplaySettings       = ciDx;
        g_settingsMeta.offDxFullscreenHeight     = FindVerifiedInt32FieldOffset(*cache, ciDx, "DxDisplaySettings", "FullscreenHeight", kFallbackOffDxFullscreenHeight);
        g_settingsMeta.offDxFullscreenWidth      = FindVerifiedInt32FieldOffset(*cache, ciDx, "DxDisplaySettings", "FullscreenWidth", kFallbackOffDxFullscreenWidth);
        g_settingsMeta.offDxFullscreenModeEnable = FindVerifiedBoolFieldOffset(*cache, ciDx, "DxDisplaySettings", "FullscreenModeEnable", kFallbackOffDxFullscreenModeEnable);
        g_settingsMeta.offDxFullscreen           = FindVerifiedBoolFieldOffset(*cache, ciDx, "DxDisplaySettings", "Fullscreen", kFallbackOffDxFullscreen);
        g_settingsMeta.offDxVsyncEnable          = FindVerifiedBoolFieldOffset(*cache, ciDx, "DxDisplaySettings", "VSyncEnable", kFallbackOffDxVsyncEnable);
    }

    const char* grName = SafeGetClassInfoName(*cache, ciRender);
    if (grName && std::strcmp(grName, "GameRenderSettings") == 0 && ciRender->getSize() >= 0x98) {
        g_settingsMeta.ciGameRenderSettings = ciRender;
        g_settingsMeta.offResolutionScale   = FindVerifiedFloat32FieldOffset(*cache, ciRender, "GameRenderSettings", "ResolutionScale", kFallbackOffRenderResolutionScale);
        g_settingsMeta.offRenderFullscreen  = FindVerifiedBoolFieldOffset(*cache, ciRender, "GameRenderSettings", "Fullscreen", kFallbackOffRenderFullscreen);
        g_settingsMeta.offForceVsyncEnable  = FindVerifiedBoolFieldOffset(*cache, ciRender, "GameRenderSettings", "ForceVSyncEnable", kFallbackOffRenderForceVsyncEnable);
    }

    const char* wrName = SafeGetClassInfoName(*cache, ciWorld);
    if (wrName && std::strcmp(wrName, "WorldRenderSettings") == 0 && ciWorld->getSize() >= 0x2C0) {
        g_settingsMeta.ciWorldRenderSettings        = ciWorld;
        g_settingsMeta.offWrShadowmapResolution     = FindVerifiedInt32FieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "ShadowmapResolution", kFallbackOffWrShadowmapResolution);
        g_settingsMeta.offWrShadowmapQuality        = FindVerifiedInt32FieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "ShadowmapQuality", kFallbackOffWrShadowmapQuality);
        g_settingsMeta.offWrShadowmapSliceCount     = FindVerifiedInt32FieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "ShadowmapSliceCount", kFallbackOffWrShadowmapSliceCount);
        g_settingsMeta.offWrShadowmapFirstSliceScale = FindVerifiedFloat32FieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "ShadowmapFirstSliceScale", kFallbackOffWrShadowmapFirstSliceScale);
        g_settingsMeta.offWrShadowmapViewDistance   = FindVerifiedFloat32FieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "ShadowmapViewDistance", kFallbackOffWrShadowmapViewDistance);
        g_settingsMeta.offWrShadowmapsEnable        = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "ShadowmapsEnable", kFallbackOffWrShadowmapsEnable);
        g_settingsMeta.offWrTransShadowmapsEnable   = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "TransparencyShadowmapsEnable", kFallbackOffWrTransShadowmapsEnable);
        g_settingsMeta.offWrShadowmapTransBlendEnable = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "ShadowmapTransitionBlendEnable", kFallbackOffWrShadowmapTransBlendEnable);
        g_settingsMeta.offWrDxShadowmap16BitEnable  = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "DxShadowmap16BitEnable", kFallbackOffWrDxShadowmap16BitEnable);
        g_settingsMeta.offWrDxSpotShadowmap16BitEnable = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "DxSpotLightShadowmap16BitEnable", kFallbackOffWrDxSpotShadowmap16BitEnable);
        g_settingsMeta.offWrSpotShadowmapResolution = FindVerifiedInt32FieldOffset(*cache, ciWorld, "WorldRenderSettings", "SpotLightShadowmapResolution", kFallbackOffWrSpotShadowmapResolution);
        g_settingsMeta.offWrSpotShadowmapLevel      = FindVerifiedEnumOrInt32FieldOffset(*cache, ciWorld, "WorldRenderSettings", "SpotLightShadowmapLevel", "QualityLevel", kFallbackOffWrSpotShadowmapLevel);
        g_settingsMeta.offWrDynamicEnvmapResolution = FindVerifiedInt32FieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "DynamicEnvmapResolution", kFallbackOffWrDynamicEnvmapResolution);
        g_settingsMeta.offWrDynamicEnvmapShadowRes  = FindVerifiedInt32FieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "DynamicEnvmapShadowResolution", kFallbackOffWrDynamicEnvmapShadowRes);
        g_settingsMeta.offWrDynamicEnvmapEnable     = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "DynamicEnvmapEnable", kFallbackOffWrDynamicEnvmapEnable);
        g_settingsMeta.offWrDynamicEnvmapShadowEnable = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "DynamicEnvmapShadowEnable", kFallbackOffWrDynamicEnvmapShadowEnable);
        g_settingsMeta.offWrDynamicEnvmapSkyCloudEnable = FindVerifiedBoolFieldOffset(*cache, ciWorldBase, "WorldRenderSettingsBase", "DynamicEnvmapSkyCloudLayerEnable", kFallbackOffWrDynamicEnvmapSkyCloudEnable);
        g_settingsMeta.offWrPlanarReflectionViewScale = FindVerifiedFloat32FieldOffset(*cache, ciWorld, "WorldRenderSettings", "PlanarReflectionViewScale", kFallbackOffWrPlanarReflectionViewScale);
        g_settingsMeta.offWrDynamicEnvmapLightingEnable = FindVerifiedBoolFieldOffset(*cache, ciWorld, "WorldRenderSettings", "DynamicEnvmapLightingEnable", kFallbackOffWrDynamicEnvmapLightingEnable);
        g_settingsMeta.offWrPlanarReflectionEnable  = FindVerifiedBoolFieldOffset(*cache, ciWorld, "WorldRenderSettings", "PlanarReflectionEnable", kFallbackOffWrPlanarReflectionEnable);
        g_settingsMeta.offWrPlanarReflectionBlur    = FindVerifiedBoolFieldOffset(*cache, ciWorld, "WorldRenderSettings", "PlanarReflectionBlur", kFallbackOffWrPlanarReflectionBlur);
        g_settingsMeta.offPostProcessAaMode         = FindVerifiedEnumOrInt32FieldOffset(*cache, ciWorld, "WorldRenderSettings", "PostProcessAntialiasingMode", "PostProcessAAMode", kFallbackOffWrPostProcessAaMode);
        g_settingsMeta.offRenderScaleResampleMode   = FindVerifiedEnumOrInt32FieldOffset(*cache, ciWorld, "WorldRenderSettings", "RenderScaleResampleMode", "ScaleResampleMode", kFallbackOffWrRenderScaleResampleMode);
        g_settingsMeta.offRenderScaleResampleEnable = FindVerifiedBoolFieldOffset(*cache, ciWorld, "WorldRenderSettings", "RenderScaleResampleEnable", kFallbackOffWrRenderScaleResampleEnable);
    }

    const char* gppsName = SafeGetClassInfoName(*cache, ciGpps);
    if (gppsName && std::strcmp(gppsName, "GlobalPostProcessSettings") == 0 && ciGpps->getSize() >= 0x220) {
        g_settingsMeta.ciGlobalPostProcessSettings = ciGpps;
        g_settingsMeta.offGppsDynamicAoMethod      = FindVerifiedEnumOrInt32FieldOffset(*cache, ciGpps, "GlobalPostProcessSettings", "DynamicAOMethod", "DynamicAOMethod", kFallbackOffGppsDynamicAoMethod);
        g_settingsMeta.offGppsDynamicAoEnable      = FindVerifiedBoolFieldOffset(*cache, ciGpps, "GlobalPostProcessSettings", "DynamicAOEnable", kFallbackOffGppsDynamicAoEnable);
        g_settingsMeta.offGppsHbaoHalfResEnable    = FindVerifiedBoolFieldOffset(*cache, ciGpps, "GlobalPostProcessSettings", "HbaoHalfResEnable", kFallbackOffGppsHbaoHalfResEnable);
    }

    const char* vtName = SafeGetClassInfoName(*cache, ciVt);
    if (vtName && std::strcmp(vtName, "VisualTerrainSettings") == 0 && ciVt->getSize() >= 0xD0) {
        g_settingsMeta.ciVisualTerrainSettings           = ciVt;
        g_settingsMeta.offVtTextureSkipMipSpeed          = FindVerifiedFloat32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureSkipMipSpeed", kFallbackOffVtTextureSkipMipSpeed);
        g_settingsMeta.offVtAtlasSampleXFactor           = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureAtlasSampleCountXFactor", kFallbackOffVtAtlasSampleXFactor);
        g_settingsMeta.offVtAtlasSampleYFactor           = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureAtlasSampleCountYFactor", kFallbackOffVtAtlasSampleYFactor);
        g_settingsMeta.offVtTextureRenderJobCount        = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureRenderJobCount", kFallbackOffVtTextureRenderJobCount);
        g_settingsMeta.offVtTextureRenderJobsPerFrameMax = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureRenderJobsLaunchedPerFrameCountMax", kFallbackOffVtTextureRenderJobsPerFrameMax);
        g_settingsMeta.offVtTextureClodFrameCount        = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureClodFrameCount", kFallbackOffVtTextureClodFrameCount);
        g_settingsMeta.offVtStreamableTexInstBufSize     = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureStreamableTextureInstanceBufferSize", kFallbackOffVtStreamableTexInstBufSize);
        g_settingsMeta.offVtTextureCompressJobCount      = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "TextureCompressJobCount", kFallbackOffVtTextureCompressJobCount);
        g_settingsMeta.offVtSlotReuseWaitCount           = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "SlotReuseWaitCount", kFallbackOffVtSlotReuseWaitCount);
        g_settingsMeta.offVtPatchSlotCount               = FindVerifiedInt32FieldOffset(*cache, ciVt, "VisualTerrainSettings", "PatchSlotCount", kFallbackOffVtPatchSlotCount);
    }

    const char* tsName = SafeGetClassInfoName(*cache, ciTs);
    if (tsName && std::strcmp(tsName, "TerrainStreamingSettings") == 0 && ciTs->getSize() >= 0x40) {
        g_settingsMeta.ciTerrainStreamingSettings       = ciTs;
        g_settingsMeta.offTsActiveFreeDataLoadJobCount  = FindVerifiedInt32FieldOffset(*cache, ciTs, "TerrainStreamingSettings", "ActiveFreeStreamingDataLoadJobCount", kFallbackOffTsActiveFreeDataLoadJobCount);
        g_settingsMeta.offTsHeightfieldAtlasXFactor     = FindVerifiedInt32FieldOffset(*cache, ciTs, "TerrainStreamingSettings", "HeightfieldAtlasSampleCountXFactor", kFallbackOffTsHeightfieldAtlasXFactor);
        g_settingsMeta.offTsHeightfieldAtlasYFactor     = FindVerifiedInt32FieldOffset(*cache, ciTs, "TerrainStreamingSettings", "HeightfieldAtlasSampleCountYFactor", kFallbackOffTsHeightfieldAtlasYFactor);
        g_settingsMeta.offTsMaskAtlasXFactor            = FindVerifiedInt32FieldOffset(*cache, ciTs, "TerrainStreamingSettings", "MaskAtlasSampleCountXFactor", kFallbackOffTsMaskAtlasXFactor);
        g_settingsMeta.offTsMaskAtlasYFactor            = FindVerifiedInt32FieldOffset(*cache, ciTs, "TerrainStreamingSettings", "MaskAtlasSampleCountYFactor", kFallbackOffTsMaskAtlasYFactor);
        g_settingsMeta.offTsColorAtlasXFactor           = FindVerifiedInt32FieldOffset(*cache, ciTs, "TerrainStreamingSettings", "ColorAtlasSampleCountXFactor", kFallbackOffTsColorAtlasXFactor);
        g_settingsMeta.offTsColorAtlasYFactor           = FindVerifiedInt32FieldOffset(*cache, ciTs, "TerrainStreamingSettings", "ColorAtlasSampleCountYFactor", kFallbackOffTsColorAtlasYFactor);
    }

    const char* audioName = SafeGetClassInfoName(*cache, ciAudio);
    if (audioName && std::strcmp(audioName, "AudioSettings") == 0 && ciAudio->getSize() >= 0x70) {
        g_settingsMeta.ciAudioSettings              = ciAudio;
        g_settingsMeta.offAudioDataMgrMaxReadIssue  = FindVerifiedInt32FieldOffset(*cache, ciAudio, "AudioSettings", "DataManagerMaxReadIssueCount", kFallbackOffAudioDataMgrMaxReadIssue);
        g_settingsMeta.offAudioDataMgrMaxReadActive = FindVerifiedInt32FieldOffset(*cache, ciAudio, "AudioSettings", "DataManagerMaxReadActiveCount", kFallbackOffAudioDataMgrMaxReadActive);
    }
}

bool PopulateSettingsMetadataSeh(const mem::ReadableRangeCache* cache) noexcept {
    __try {
        PopulateSettingsMetadataBody(cache);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

void EnsureSettingsMetadataResolved() {
    std::call_once(g_resolveMetadataOnce, []() {
        mem::ReadableRangeCache cache;
        cache.Build(kExeScanStart, kExeScanEnd);

        if (!PopulateSettingsMetadataSeh(&cache)) {
            log::Warn("SettingsManager reflection: SEH caught exception during metadata verification; skipping direct sync.");
            return;
        }

        log::Debug(
            "SettingsManager reflection verified: GameTime=%p(MaxVarFps=+0x%zX,MaxSim=+0x%zX,ForceSim=+0x%zX,DoubleNoTick=+0x%zX), "
            "Client=%p(VFI=+0x%zX,Vsync=+0x%zX), Ant=%p(Interp=+0x%zX,Force=+0x%zX), "
            "Window=%p(Borders=+0x%zX,FsAuto=+0x%zX), DxDisplay=%p(W=+0x%zX,H=+0x%zX,FsMode=+0x%zX,Fs=+0x%zX,VSync=+0x%zX), "
            "GameRender=%p(ResScale=+0x%zX,Fs=+0x%zX,ForceVSync=+0x%zX), WorldRender=%p(AA=+0x%zX,ResampleMode=+0x%zX,ResampleEn=+0x%zX), "
            "GlobalPostProcess=%p(AOEn=+0x%zX,AOMethod=+0x%zX,HbaoHalf=+0x%zX), "
            "VisualTerrain=%p(SkipMip=+0x%zX,Atlas=+0x%zX/+0x%zX,Clod=+0x%zX,StreamInstBuf=+0x%zX,Wait=+0x%zX,PatchSlots=+0x%zX), "
            "TerrainStreaming=%p(FreeJobs=+0x%zX), "
            "Audio=%p(MaxIssue=+0x%zX,MaxActive=+0x%zX)",
            reinterpret_cast<const void*>(g_settingsMeta.ciGameTimeSettings),
            g_settingsMeta.offMaxVariableFps,
            g_settingsMeta.offMaxSimFps,
            g_settingsMeta.offForceSimRate,
            g_settingsMeta.offDoubleNoTickWait,
            reinterpret_cast<const void*>(g_settingsMeta.ciClientSettings),
            g_settingsMeta.offVisualFrameInterp,
            g_settingsMeta.offClientVsyncEnable,
            reinterpret_cast<const void*>(g_settingsMeta.ciAntSettings),
            g_settingsMeta.offInterpolatePoses,
            g_settingsMeta.offForcePoseUpdate,
            reinterpret_cast<const void*>(g_settingsMeta.ciWindowSettings),
            g_settingsMeta.offBordersEnable,
            g_settingsMeta.offFullscreenAutoSize,
            reinterpret_cast<const void*>(g_settingsMeta.ciDxDisplaySettings),
            g_settingsMeta.offDxFullscreenWidth,
            g_settingsMeta.offDxFullscreenHeight,
            g_settingsMeta.offDxFullscreenModeEnable,
            g_settingsMeta.offDxFullscreen,
            g_settingsMeta.offDxVsyncEnable,
            reinterpret_cast<const void*>(g_settingsMeta.ciGameRenderSettings),
            g_settingsMeta.offResolutionScale,
            g_settingsMeta.offRenderFullscreen,
            g_settingsMeta.offForceVsyncEnable,
            reinterpret_cast<const void*>(g_settingsMeta.ciWorldRenderSettings),
            g_settingsMeta.offPostProcessAaMode,
            g_settingsMeta.offRenderScaleResampleMode,
            g_settingsMeta.offRenderScaleResampleEnable,
            reinterpret_cast<const void*>(g_settingsMeta.ciGlobalPostProcessSettings),
            g_settingsMeta.offGppsDynamicAoEnable,
            g_settingsMeta.offGppsDynamicAoMethod,
            g_settingsMeta.offGppsHbaoHalfResEnable,
            reinterpret_cast<const void*>(g_settingsMeta.ciVisualTerrainSettings),
            g_settingsMeta.offVtTextureSkipMipSpeed,
            g_settingsMeta.offVtAtlasSampleXFactor,
            g_settingsMeta.offVtAtlasSampleYFactor,
            g_settingsMeta.offVtTextureClodFrameCount,
            g_settingsMeta.offVtStreamableTexInstBufSize,
            g_settingsMeta.offVtSlotReuseWaitCount,
            g_settingsMeta.offVtPatchSlotCount,
            reinterpret_cast<const void*>(g_settingsMeta.ciTerrainStreamingSettings),
            g_settingsMeta.offTsActiveFreeDataLoadJobCount,
            reinterpret_cast<const void*>(g_settingsMeta.ciAudioSettings),
            g_settingsMeta.offAudioDataMgrMaxReadIssue,
            g_settingsMeta.offAudioDataMgrMaxReadActive);

        g_metadataValid.store(g_settingsMeta.ciGameTimeSettings != nullptr, std::memory_order_release);
    });
}

void* QuerySettingsContainerSeh(uintptr_t settingsMgr, const fb::ClassInfo* ci) noexcept {
    // Validate SettingsManager and its hash-table header (+0xA8 buckets, +0xB0 bucketCount)
    // BEFORE calling SettingsManager::getContainer (acquires +0x40 CS; SEH unwind skips unlock under /EHs).
    uintptr_t bucketsPtr = 0;
    uint32_t bucketCount = 0;
    if (!ci ||
        !ru::seh::IsPlausibleAlignedPtr(settingsMgr, 8u) ||
        !ru::seh::SafeReadPtr(settingsMgr + 0xA8ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(settingsMgr + 0xB0ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return nullptr;
    }
    auto getContainer = reinterpret_cast<FnGetContainer>(kAddrSettingsGetContainer);
    return getContainer(settingsMgr, ci);
}

void ClampVisualTerrainSettingsLocked(uint8_t* bytes, uint32_t waitFrames, const char* sourceTag) {
    bool changed = false;

    auto clampMinU32 = [&](size_t off, uint32_t minVal) {
        if (off == 0) {
            return;
        }
        auto* p = reinterpret_cast<uint32_t*>(bytes + off);
        if (static_cast<int32_t>(*p) < static_cast<int32_t>(minVal)) {
            *p = minVal;
            changed = true;
        }
    };

    if (g_settingsMeta.offVtTextureSkipMipSpeed != 0) {
        auto* p = reinterpret_cast<float*>(bytes + g_settingsMeta.offVtTextureSkipMipSpeed);
        if (!std::isfinite(*p) || *p < 120.0f) {
            *p = 120.0f;
            changed = true;
        }
    }

    clampMinU32(g_settingsMeta.offVtAtlasSampleXFactor, 2u);
    clampMinU32(g_settingsMeta.offVtAtlasSampleYFactor, 2u);

    // TerrainTextureTree::initAtlases (0x140647930) hard-caps virtual texture atlases at 8192x8192 (0x2000),
    // so effective sample factor never exceeds 4x even on 2048px base atlases (2x on standard 4096px atlases).
    const uint32_t curX = (g_settingsMeta.offVtAtlasSampleXFactor != 0)
        ? std::clamp<uint32_t>(*reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtAtlasSampleXFactor), 2u, 4u)
        : 2u;
    const uint32_t curY = (g_settingsMeta.offVtAtlasSampleYFactor != 0)
        ? std::clamp<uint32_t>(*reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtAtlasSampleYFactor), 2u, 4u)
        : 2u;
    const uint64_t scaledBuf = static_cast<uint64_t>(curX) * static_cast<uint64_t>(curY) * 262144ULL;
    const uint32_t minStreamInstBuf = static_cast<uint32_t>(std::clamp<uint64_t>(scaledBuf, 1048576ULL, 4194304ULL));
    clampMinU32(g_settingsMeta.offVtStreamableTexInstBufSize, minStreamInstBuf);

    clampMinU32(g_settingsMeta.offVtTextureRenderJobCount, 8u);
    clampMinU32(g_settingsMeta.offVtTextureRenderJobsPerFrameMax, 8u);
    clampMinU32(g_settingsMeta.offVtTextureCompressJobCount, 8u);
    clampMinU32(g_settingsMeta.offVtSlotReuseWaitCount, waitFrames);

    // Strictly enforce kSafeVtPatchSlotCount (736): TerrainVTexTileCache::evictUnusedTiles
    // (0x14063D6B0) has an unchecked stack fixed_vector<uint16_t, 736> ([rbp-0x60..rbp+0x560))
    // immediately followed by its fixed_rbtree header at [rbp+0x560].
    if (g_settingsMeta.offVtPatchSlotCount != 0) {
        auto* patchSlotsPtr = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offVtPatchSlotCount);
        if (*patchSlotsPtr != kSafeVtPatchSlotCount) {
            *patchSlotsPtr = kSafeVtPatchSlotCount;
            changed = true;
        }
    }

    // CRITICAL: TextureClodFrameCount is packed into a 4-bit nibble (bits 12..15 of uint16_t [node+2]
    // via `shl cx, 0xC` @ 0x140641A06) — strictly enforce 15u (<= 15) so it never truncates!
    if (g_settingsMeta.offVtTextureClodFrameCount != 0) {
        auto* clodPtr = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offVtTextureClodFrameCount);
        if (*clodPtr != 15u) {
            *clodPtr = 15u;
            changed = true;
        }
    }

    if (changed || !g_loggedVisualTerrainClamp) {
        g_loggedVisualTerrainClamp = true;
        log::Info(
            "%s: enforced VisualTerrainSettings (SkipMipSpeed=%.0f, AtlasFactor=%ux%u, RenderJobs=%u/%u, ClodFrames=%u, StreamInstBuf=%u, CompressJobs=%u, SlotWait=%u, PatchSlots=%u)",
            sourceTag ? sourceTag : "SettingsManager",
            *reinterpret_cast<const float*>(bytes + g_settingsMeta.offVtTextureSkipMipSpeed),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtAtlasSampleXFactor),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtAtlasSampleYFactor),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtTextureRenderJobCount),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtTextureRenderJobsPerFrameMax),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtTextureClodFrameCount),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtStreamableTexInstBufSize),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtTextureCompressJobCount),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtSlotReuseWaitCount),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtPatchSlotCount));
    }
}

void ClampTerrainStreamingSettingsLocked(uint8_t* bytes) {
    bool changed = false;

    auto clampMinU32 = [&](size_t off, uint32_t minVal) {
        if (off == 0) {
            return;
        }
        auto* p = reinterpret_cast<uint32_t*>(bytes + off);
        if (static_cast<int32_t>(*p) < static_cast<int32_t>(minVal)) {
            *p = minVal;
            changed = true;
        }
    };

    clampMinU32(g_settingsMeta.offTsActiveFreeDataLoadJobCount, 8u);
    clampMinU32(g_settingsMeta.offTsHeightfieldAtlasXFactor, 2u);
    clampMinU32(g_settingsMeta.offTsHeightfieldAtlasYFactor, 2u);
    clampMinU32(g_settingsMeta.offTsMaskAtlasXFactor, 2u);
    clampMinU32(g_settingsMeta.offTsMaskAtlasYFactor, 2u);
    clampMinU32(g_settingsMeta.offTsColorAtlasXFactor, 2u);
    clampMinU32(g_settingsMeta.offTsColorAtlasYFactor, 2u);

    if (changed || !g_loggedTerrainStreamingClamp) {
        g_loggedTerrainStreamingClamp = true;
        log::Info(
            "SettingsManager: enforced TerrainStreamingSettings (ActiveFreeLoadJobs=%u, HeightAtlas=%ux%u, MaskAtlas=%ux%u, ColorAtlas=%ux%u)",
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offTsActiveFreeDataLoadJobCount),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offTsHeightfieldAtlasXFactor),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offTsHeightfieldAtlasYFactor),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offTsMaskAtlasXFactor),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offTsMaskAtlasYFactor),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offTsColorAtlasXFactor),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offTsColorAtlasYFactor));
    }
}

void ClampAudioSettingsLocked(uint8_t* bytes) {
    bool changed = false;

    auto clampMinU32 = [&](size_t off, uint32_t minVal) {
        if (off == 0) {
            return;
        }
        auto* p = reinterpret_cast<uint32_t*>(bytes + off);
        if (*p < minVal) {
            *p = minVal;
            changed = true;
        }
    };

    clampMinU32(g_settingsMeta.offAudioDataMgrMaxReadIssue, kTargetAudioDataMgrMaxReadIssueCount);
    clampMinU32(g_settingsMeta.offAudioDataMgrMaxReadActive, kTargetAudioDataMgrMaxReadActiveCount);

    if (changed || !g_loggedAudioSettingsClamp) {
        g_loggedAudioSettingsClamp = true;
        log::Info(
            "SettingsManager: enforced AudioSettings (DataManagerMaxReadIssue=%u, DataManagerMaxReadActive=%u)",
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offAudioDataMgrMaxReadIssue),
            *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offAudioDataMgrMaxReadActive));
    }
}

void ApplySettingsToContainer(
    const Config& cfg,
    const fb::ClassInfo* typeInfo,
    void* rawContainer,
    bool forceDisplayRequery,
    bool enforceFullscreenFlags,
    bool* outRestoredResample = nullptr,
    bool* outRestoredShadow = nullptr,
    bool* outRestoredReflection = nullptr) {
    if (!typeInfo || !rawContainer) {
        return;
    }

    auto* bytes = static_cast<uint8_t*>(rawContainer);

    if (typeInfo == g_settingsMeta.ciGameTimeSettings) {
        const HWND targetHwnd = reinterpret_cast<HWND>(g_targetWindowHwnd.load(std::memory_order_relaxed));
        const float userTargetFps = ResolveDesiredMaxVariableFps(cfg, targetHwnd, forceDisplayRequery);
        g_vtSlotWaitFrames.store(ComputeTerrainWaitFrames(cfg, userTargetFps), std::memory_order_relaxed);
        const bool antiLag2LimiterActive = display::IsAntiLag2LimiterActive();
        const bool reflexLimiterActive   = display::IsNvidiaReflexLimiterActive();
        const bool driverLimiterActive   = antiLag2LimiterActive || reflexLimiterActive;
        const float desiredMaxFps        = driverLimiterActive ? kUnlimitedMaxVariableFps : userTargetFps;

        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (cfg.maxFps == 0 && !g_loggedUnlimitedMode) {
            g_loggedUnlimitedMode = true;
        }
        if (!g_loggedSimRateBaseline) {
            const float curSim = (g_settingsMeta.offMaxSimFps != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offMaxSimFps)
                                     : -1.0f;
            const uint32_t curForce = (g_settingsMeta.offForceSimRate != 0)
                                          ? *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offForceSimRate)
                                          : 0u;
            const float curVar = (g_settingsMeta.offMaxVariableFps != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offMaxVariableFps)
                                     : -1.0f;
            if (cfg.maxFps == 0) {
                log::Info(
                    "SettingsManager: live GameTimeSettings (MaxVariableFps=Unlimited[%.0f], MaxSimFps=%.1f, ForceSimRate=%u)",
                    curVar,
                    curSim,
                    curForce);
            } else {
                log::Info(
                    "SettingsManager: live GameTimeSettings (MaxVariableFps=%.2f, MaxSimFps=%.1f, ForceSimRate=%u)",
                    curVar,
                    curSim,
                    curForce);
            }
            g_loggedSimRateBaseline = true;
        }

        if (g_settingsMeta.offMaxVariableFps != 0) {
            auto* maxVarPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offMaxVariableFps);
            if (std::fabs(*maxVarPtr - desiredMaxFps) > 0.05f) {
                const float prev = *maxVarPtr;
                *maxVarPtr = desiredMaxFps;
                const bool targetChanged =
                    (std::fabs(desiredMaxFps - g_lastLoggedMaxFpsTarget) > 0.05f) ||
                    (driverLimiterActive != g_lastLoggedMaxFpsDriverLim);
                g_lastLoggedMaxFpsTarget    = desiredMaxFps;
                g_lastLoggedMaxFpsDriverLim = driverLimiterActive;
                auto emitMaxFps = targetChanged ? &log::Info : &log::Debug;
                if (driverLimiterActive) {
                    emitMaxFps(
                        "SettingsManager: set GameTimeSettings.MaxVariableFps: %.2f -> Unlimited (%.0f; %s limiter active)",
                        prev,
                        desiredMaxFps,
                        antiLag2LimiterActive ? "AMD Anti-Lag 2" : "NVIDIA Reflex");
                } else if (cfg.maxFps == 0) {
                    emitMaxFps("SettingsManager: set GameTimeSettings.MaxVariableFps: %.2f -> Unlimited (%.0f)", prev, desiredMaxFps);
                } else {
                    emitMaxFps("SettingsManager: set GameTimeSettings.MaxVariableFps: %.2f -> %.2f", prev, desiredMaxFps);
                }
            }
        }

        // Guard against external user.cfg / launch option >30 Hz physics overrides.
        if (g_settingsMeta.offMaxSimFps != 0) {
            auto* maxSimPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offMaxSimFps);
            if (*maxSimPtr > 30.5f) {
                const float prev = *maxSimPtr;
                *maxSimPtr = 30.0f;
                log::Warn("SettingsManager: clamped GameTimeSettings.MaxSimFps: %.1f -> 30.0", prev);
            }
        }
        if (g_settingsMeta.offForceSimRate != 0) {
            auto* forceSimPtr = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offForceSimRate);
            if (*forceSimPtr > 30u) {
                const uint32_t prev = *forceSimPtr;
                *forceSimPtr = 0u;
                log::Warn("SettingsManager: reset GameTimeSettings.ForceSimRate: %u -> 0", prev);
            }
        }
        if (g_settingsMeta.offDoubleNoTickWait != 0) {
            auto* dntPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDoubleNoTickWait);
            if (*dntPtr != 0u) {
                *dntPtr = 0u;
                log::Info("SettingsManager: set GameTimeSettings.DoubleNoTickWait=0");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciClientSettings) {
        const float wantDeadzoneCenter = static_cast<float>(std::clamp(cfg.stickDeadzone, 0, 30)) * 0.01f;
        // Scale axial deadzone proportionally with center deadzone (vanilla: 0.22 center, 0.15 axis; 0% -> 0.0 / 0.0).
        const float wantDeadzoneAxis   = wantDeadzoneCenter * (0.15f / 0.22f);

        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (!g_loggedClientSettingsBaseline) {
            const unsigned curVfi = (g_settingsMeta.offVisualFrameInterp != 0)
                                        ? *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offVisualFrameInterp)
                                        : 0u;
            const unsigned curVs = (g_settingsMeta.offClientVsyncEnable != 0)
                                       ? *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offClientVsyncEnable)
                                       : 0u;
            const float curDzC = (g_settingsMeta.offPcGamepadDeadZoneCenter != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offPcGamepadDeadZoneCenter)
                                     : 0.22f;
            const float curDzA = (g_settingsMeta.offPcGamepadDeadZoneAxis != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offPcGamepadDeadZoneAxis)
                                     : 0.15f;
            log::Info(
                "SettingsManager: live ClientSettings (VisualFrameInterpolation=%u, VsyncEnable=%u, PCGamepadDeadZoneCenter=%.2f, PCGamepadDeadZoneAxis=%.2f)",
                curVfi,
                curVs,
                curDzC,
                curDzA);
            g_loggedClientSettingsBaseline = true;
        }
        if (g_settingsMeta.offVisualFrameInterp != 0) {
            auto* vfiPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offVisualFrameInterp);
            if (*vfiPtr != 1) {
                *vfiPtr = 1;
                log::Info("SettingsManager: enabled ClientSettings.VisualFrameInterpolation=1");
            }
        }
        // ClientSettings.VsyncEnable (+0xC9) has zero runtime readers in NFS14.exe;
        // live VSync is controlled by DxDisplaySettings.VSyncEnable (+0x72) and
        // GameRenderSettings.ForceVSyncEnable (+0x95).
        bool deadzoneChanged = false;
        if (g_settingsMeta.offPcGamepadDeadZoneCenter != 0) {
            auto* dzCPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offPcGamepadDeadZoneCenter);
            if (std::fabs(*dzCPtr - wantDeadzoneCenter) > 0.0005f) {
                *dzCPtr = wantDeadzoneCenter;
                deadzoneChanged = true;
            }
        }
        if (g_settingsMeta.offPcGamepadDeadZoneAxis != 0) {
            auto* dzAPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offPcGamepadDeadZoneAxis);
            if (std::fabs(*dzAPtr - wantDeadzoneAxis) > 0.0005f) {
                *dzAPtr = wantDeadzoneAxis;
                deadzoneChanged = true;
            }
        }
        if (deadzoneChanged) {
            log::Info(
                "SettingsManager: set ClientSettings stick deadzone (Center=%.2f, Axis=%.3f, %d%%)",
                wantDeadzoneCenter,
                wantDeadzoneAxis,
                std::clamp(cfg.stickDeadzone, 0, 30));
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);

        // If the user's PROF_SAVE_profile already contains explicit GstInput.DeadzoneCenter/Axis overrides,
        // update them in-place (never inserting new keys into clean profiles) so they cannot shadow StickDeadzone.
        std::call_once(g_verifyProfileFloatOnce, []() {
            const bool okGet = ru::hooks::VerifyFunctionPdataAndPrologue(
                kAddrProfileCategoryGetFloat,
                kAddrProfileCategoryGetFloatEnd,
                kPrologProfileCategoryGetFloat,
                sizeof(kPrologProfileCategoryGetFloat),
                "ProfileOptionsCategory::getFloat",
                true);
            const bool okSet = ru::hooks::VerifyFunctionPdataAndPrologue(
                kAddrProfileCategorySetFloat,
                kAddrProfileCategorySetFloatEnd,
                kPrologProfileCategorySetFloat,
                sizeof(kPrologProfileCategorySetFloat),
                "ProfileOptionsCategory::setFloat",
                true);
            g_profileFloatHelpersReady.store(okGet && okSet, std::memory_order_release);
        });
        if (g_profileFloatHelpersReady.load(std::memory_order_acquire)) {
            uint32_t centerBits = 0u;
            uint32_t axisBits   = 0u;
            std::memcpy(&centerBits, &wantDeadzoneCenter, sizeof(centerBits));
            std::memcpy(&axisBits, &wantDeadzoneAxis, sizeof(axisBits));
            const bool targetChanged =
                (g_lastSyncedDeadzoneCenterBits.load(std::memory_order_relaxed) != centerBits) ||
                (g_lastSyncedDeadzoneAxisBits.load(std::memory_order_relaxed) != axisBits);
            bool shouldSyncGst = deadzoneChanged || forceDisplayRequery || enforceFullscreenFlags || targetChanged;
            if (!shouldSyncGst) {
                const int64_t qpcFreq = g_qpcFreq.load(std::memory_order_acquire);
                LARGE_INTEGER now{};
                if (qpcFreq > 0 && QueryPerformanceCounter(&now)) {
                    const int64_t nextQpc = g_nextGstDeadzoneSyncQpc.load(std::memory_order_relaxed);
                    if (now.QuadPart >= nextQpc) {
                        shouldSyncGst = true;
                    }
                }
            }
            if (shouldSyncGst) {
                SyncExistingGstInputDeadzoneOverrides(wantDeadzoneCenter, wantDeadzoneAxis);
                g_lastSyncedDeadzoneCenterBits.store(centerBits, std::memory_order_relaxed);
                g_lastSyncedDeadzoneAxisBits.store(axisBits, std::memory_order_relaxed);
                const int64_t qpcFreq = g_qpcFreq.load(std::memory_order_acquire);
                LARGE_INTEGER now{};
                if (qpcFreq > 0 && QueryPerformanceCounter(&now)) {
                    g_nextGstDeadzoneSyncQpc.store(now.QuadPart + (qpcFreq * 5LL), std::memory_order_relaxed);
                }
            }
        }
        return;
    }

    if (typeInfo == g_settingsMeta.ciAntSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offInterpolatePoses != 0) {
            auto* ipPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offInterpolatePoses);
            if (*ipPtr != 0) {
                *ipPtr = 0;
                log::Info("SettingsManager: set AntSettings.InterpolatePoses=0");
            }
        }
        if (g_settingsMeta.offForcePoseUpdate != 0) {
            auto* fpPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offForcePoseUpdate);
            if (*fpPtr != 1) {
                *fpPtr = 1;
                log::Info("SettingsManager: set AntSettings.ForcePoseUpdate=1");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciWindowSettings) {
        const uint8_t wantBorders = (cfg.windowMode == WindowMode::Windowed) ? 1u : 0u;
        const uint8_t wantFsAuto  = (cfg.windowMode == WindowMode::Borderless) ? 1u : 0u;
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offBordersEnable != 0) {
            auto* bordersPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offBordersEnable);
            if (*bordersPtr != wantBorders) {
                *bordersPtr = wantBorders;
                log::Info("SettingsManager: set WindowSettings.BordersEnable=%u", static_cast<unsigned>(wantBorders));
            }
        }
        if (g_settingsMeta.offFullscreenAutoSize != 0) {
            auto* fsAutoPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offFullscreenAutoSize);
            if (*fsAutoPtr != wantFsAuto) {
                *fsAutoPtr = wantFsAuto;
                log::Info("SettingsManager: set WindowSettings.FullscreenAutoSize=%u", static_cast<unsigned>(wantFsAuto));
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciDxDisplaySettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (cfg.windowMode != WindowMode::Fullscreen) {
            if (g_settingsMeta.offDxFullscreenModeEnable != 0) {
                auto* fsModePtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxFullscreenModeEnable);
                if (*fsModePtr != 0) {
                    *fsModePtr = 0;
                    log::Info("SettingsManager: set DxDisplaySettings.FullscreenModeEnable=0");
                }
            }
            if (g_settingsMeta.offDxFullscreen != 0) {
                auto* fsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxFullscreen);
                if (*fsPtr != 0) {
                    *fsPtr = 0;
                    log::Info("SettingsManager: set DxDisplaySettings.Fullscreen=0");
                }
            }
        } else if (enforceFullscreenFlags) {
            if (g_settingsMeta.offDxFullscreenModeEnable != 0) {
                auto* fsModePtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxFullscreenModeEnable);
                if (*fsModePtr != 1u) {
                    *fsModePtr = 1u;
                    log::Info("SettingsManager: set DxDisplaySettings.FullscreenModeEnable=1");
                }
            }
            if (g_settingsMeta.offDxFullscreen != 0) {
                auto* fsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxFullscreen);
                if (*fsPtr != 1u) {
                    *fsPtr = 1u;
                    log::Info("SettingsManager: set DxDisplaySettings.Fullscreen=1");
                }
            }
        }
        if (g_settingsMeta.offDxVsyncEnable != 0) {
            const uint8_t want = cfg.vsync ? 1u : 0u;
            auto* vsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxVsyncEnable);
            if (*vsPtr != want) {
                *vsPtr = want;
                log::Info("SettingsManager: set DxDisplaySettings.VSyncEnable=%u", static_cast<unsigned>(want));
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciGameRenderSettings) {
        const float tempOverride = g_tempResolutionScaleOverride.load(std::memory_order_acquire);
        const bool isTempOverride = std::isfinite(tempOverride) && tempOverride > 0.0f;
        const float desiredScale = isTempOverride
            ? std::clamp(tempOverride, 0.50f, 2.00f)
            : std::clamp(static_cast<float>(cfg.resolutionScale) / 100.0f, 0.50f, 1.50f);
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offResolutionScale != 0) {
            auto* scalePtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offResolutionScale);
            if (!std::isfinite(*scalePtr) || std::fabs(*scalePtr - desiredScale) > 0.001f) {
                const float prevScale = *scalePtr;
                *scalePtr = desiredScale;
                log::Info("SettingsManager: set GameRenderSettings.ResolutionScale: %.2f -> %.2f%s",
                          prevScale,
                          desiredScale,
                          isTempOverride ? " (temporary override)" : "");
            }
        }
        if (g_settingsMeta.offRenderFullscreen != 0) {
            if (cfg.windowMode != WindowMode::Fullscreen) {
                auto* rfsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offRenderFullscreen);
                if (*rfsPtr != 0) {
                    *rfsPtr = 0;
                    log::Info("SettingsManager: set GameRenderSettings.Fullscreen=0");
                }
            } else if (enforceFullscreenFlags) {
                auto* rfsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offRenderFullscreen);
                if (*rfsPtr != 1u) {
                    *rfsPtr = 1u;
                    log::Info("SettingsManager: set GameRenderSettings.Fullscreen=1");
                }
            }
        }
        if (!cfg.vsync && g_settingsMeta.offForceVsyncEnable != 0) {
            auto* fvsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offForceVsyncEnable);
            if (*fvsPtr != 0) {
                *fvsPtr = 0;
                log::Info("SettingsManager: cleared GameRenderSettings.ForceVSyncEnable=0");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciWorldRenderSettings) {
        const int32_t desiredAa = std::clamp(static_cast<int32_t>(cfg.antiAliasing), 0, 5);
        const bool wantUnleashedShadows     = (cfg.lightingQuality == LightingQualityMode::Unleashed);
        const bool wantUnleashedReflections = (cfg.reflectionQuality == ReflectionQualityMode::Unleashed);
        bool shadowTargetsChanged           = false;
        bool envmapTargetsChanged           = false;
        const float tempOverride = g_tempResolutionScaleOverride.load(std::memory_order_acquire);
        const bool isTempOverride = std::isfinite(tempOverride) && tempOverride > 0.0f;
        const float desiredScale = isTempOverride
            ? std::clamp(tempOverride, 0.50f, 2.00f)
            : std::clamp(static_cast<float>(cfg.resolutionScale) / 100.0f, 0.50f, 1.50f);
        const bool needResample = isTempOverride
            ? (std::fabs(desiredScale - 1.0f) > 0.001f)
            : (cfg.resolutionScale != 100);
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offPostProcessAaMode != 0) {
            auto* aaPtr = reinterpret_cast<int32_t*>(bytes + g_settingsMeta.offPostProcessAaMode);
            if (*aaPtr != desiredAa) {
                const int32_t prevAa = *aaPtr;
                *aaPtr = desiredAa;
                const bool targetChanged = (desiredAa != g_lastLoggedAaTarget);
                g_lastLoggedAaTarget = desiredAa;
                if (targetChanged) {
                    log::Info("SettingsManager: set WorldRenderSettings.PostProcessAntialiasingMode: %d -> %d", prevAa, desiredAa);
                } else {
                    log::Debug("SettingsManager: re-applied WorldRenderSettings.PostProcessAntialiasingMode: %d -> %d", prevAa, desiredAa);
                }
            }
        }
        if (wantUnleashedShadows) {
            bool shadowChanged = false;
            auto setU32 = [&](size_t off, uint32_t val) {
                if (off != 0) {
                    auto* p = reinterpret_cast<uint32_t*>(bytes + off);
                    if (*p != val) {
                        *p = val;
                        shadowChanged = true;
                    }
                }
            };
            auto setI32 = [&](size_t off, int32_t val) {
                if (off != 0) {
                    auto* p = reinterpret_cast<int32_t*>(bytes + off);
                    if (*p != val) {
                        *p = val;
                        shadowChanged = true;
                    }
                }
            };
            auto setF32 = [&](size_t off, float val) {
                if (off != 0) {
                    auto* p = reinterpret_cast<float*>(bytes + off);
                    if (!std::isfinite(*p) || std::fabs(*p - val) > 0.0005f) {
                        *p = val;
                        shadowChanged = true;
                    }
                }
            };
            auto setU8 = [&](size_t off, uint8_t val) {
                if (off != 0) {
                    auto* p = reinterpret_cast<uint8_t*>(bytes + off);
                    if (*p != val) {
                        *p = val;
                        shadowChanged = true;
                    }
                }
            };

            // Graphics.lua only defines ShadowQuality tiers 0..3 (Low..Ultra); tier 4 (Unleashed)
            // upgrades sun CSM to 3072 D24S8 with 350m reach & wider C0 (0.32x) and spot shadows
            // to 1024 D24S8, triggering live target reallocation in WorldRenderer::validateSettings.
            setU32(g_settingsMeta.offWrShadowmapResolution, kUnleashedSunShadowResolution);
            setU32(g_settingsMeta.offWrShadowmapQuality, 1u);
            setU32(g_settingsMeta.offWrShadowmapSliceCount, 4u);
            setF32(g_settingsMeta.offWrShadowmapFirstSliceScale, kUnleashedShadowFirstSliceScale);
            setF32(g_settingsMeta.offWrShadowmapViewDistance, kUnleashedShadowViewDistance);
            setU8(g_settingsMeta.offWrShadowmapsEnable, 1u);
            setU8(g_settingsMeta.offWrTransShadowmapsEnable, 1u);
            setU8(g_settingsMeta.offWrShadowmapTransBlendEnable, 1u);
            setU8(g_settingsMeta.offWrDxShadowmap16BitEnable, 0u);
            setU8(g_settingsMeta.offWrDxSpotShadowmap16BitEnable, 0u);
            setU32(g_settingsMeta.offWrSpotShadowmapResolution, kUnleashedSpotShadowResolution);
            setI32(g_settingsMeta.offWrSpotShadowmapLevel, 3);

            if (shadowChanged) {
                shadowTargetsChanged = true;
                const bool modeChanged = (g_lastLoggedShadowMode != 1);
                g_lastLoggedShadowMode = 1;
                if (modeChanged) {
                    log::Info(
                        "SettingsManager: configured WorldRenderSettings for Unleashed shadows "
                        "(Sun=%u D24S8, ViewDist=%.0fm, FirstSlice=%.2f, Spot=%u D24S8)",
                        kUnleashedSunShadowResolution,
                        kUnleashedShadowViewDistance,
                        kUnleashedShadowFirstSliceScale,
                        kUnleashedSpotShadowResolution);
                } else {
                    log::Debug("SettingsManager: re-applied Unleashed shadow targets after Frostbite flush.");
                }
            }
            g_prevShadowOverrideApplied = true;
        } else if (g_prevShadowOverrideApplied) {
            bool restoredAny = false;
            if (g_settingsMeta.offWrShadowmapFirstSliceScale != 0) {
                auto* p = reinterpret_cast<float*>(bytes + g_settingsMeta.offWrShadowmapFirstSliceScale);
                if (!std::isfinite(*p) || std::fabs(*p - kStockShadowFirstSliceScale) > 0.0005f) {
                    *p = kStockShadowFirstSliceScale;
                    restoredAny = true;
                }
            }
            if (g_settingsMeta.offWrDxShadowmap16BitEnable != 0) {
                auto* p = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offWrDxShadowmap16BitEnable);
                if (*p != 1u) {
                    *p = 1u;
                    restoredAny = true;
                }
            }
            if (g_settingsMeta.offWrDxSpotShadowmap16BitEnable != 0) {
                auto* p = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offWrDxSpotShadowmap16BitEnable);
                if (*p != 1u) {
                    *p = 1u;
                    restoredAny = true;
                }
            }
            if (g_settingsMeta.offWrSpotShadowmapResolution != 0) {
                auto* p = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offWrSpotShadowmapResolution);
                if (*p != kStockSpotShadowResolution) {
                    *p = kStockSpotShadowResolution;
                    restoredAny = true;
                }
            }
            if (g_settingsMeta.offWrShadowmapResolution != 0) {
                auto* p = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offWrShadowmapResolution);
                if (*p > kStockMaxSunShadowResolution) {
                    *p = kStockMaxSunShadowResolution;
                    restoredAny = true;
                }
            }
            if (g_settingsMeta.offWrShadowmapViewDistance != 0) {
                auto* p = reinterpret_cast<float*>(bytes + g_settingsMeta.offWrShadowmapViewDistance);
                if (!std::isfinite(*p) || *p > kStockMaxShadowViewDistance) {
                    *p = kStockMaxShadowViewDistance;
                    restoredAny = true;
                }
            }
            if (restoredAny) {
                shadowTargetsChanged = true;
                const bool modeChanged = (g_lastLoggedShadowMode != 0);
                g_lastLoggedShadowMode = 0;
                if (modeChanged) {
                    log::Info("SettingsManager: restored stock WorldRenderSettings shadow targets (D16, FirstSlice=0.25, Spot=512)");
                } else {
                    log::Debug("SettingsManager: re-applied stock shadow targets.");
                }
            }
            if (outRestoredShadow) {
                *outRestoredShadow = true;
            } else {
                g_prevShadowOverrideApplied = false;
            }
        }
        if (!wantUnleashedShadows &&
            g_settingsMeta.offWrShadowmapResolution != 0 &&
            g_settingsMeta.offWrShadowmapQuality != 0) {
            // Retail bug fix: Graphics.lua sends "WorldRender.ShadowmapQuality QualityLevel_Low..Ultra",
            // but ShadowmapQuality (+0x54) is reflected as Uint32 (decimal parser 0x1401285B0 rejects
            // enum strings), leaving Low (608px) stuck on Pcf4x4 (1) instead of Pcf1x1 (0).
            const uint32_t curRes = *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offWrShadowmapResolution);
            const uint32_t wantQuality = (curRes <= 608u) ? 0u : 1u;
            auto* qualPtr = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offWrShadowmapQuality);
            if (*qualPtr != wantQuality) {
                const uint32_t prevQual = *qualPtr;
                *qualPtr = wantQuality;
                log::Info("SettingsManager: fixed WorldRenderSettings.ShadowmapQuality: %u -> %u (res=%u)",
                          prevQual, wantQuality, curRes);
            }
        }
        if (wantUnleashedReflections) {
            bool reflChanged = false;
            auto setU32 = [&](size_t off, uint32_t val) {
                if (off != 0) {
                    auto* p = reinterpret_cast<uint32_t*>(bytes + off);
                    if (*p != val) {
                        *p = val;
                        reflChanged = true;
                    }
                }
            };
            auto setF32 = [&](size_t off, float val) {
                if (off != 0) {
                    auto* p = reinterpret_cast<float*>(bytes + off);
                    if (!std::isfinite(*p) || std::fabs(*p - val) > 0.0005f) {
                        *p = val;
                        reflChanged = true;
                    }
                }
            };
            auto setU8 = [&](size_t off, uint8_t val) {
                if (off != 0) {
                    auto* p = reinterpret_cast<uint8_t*>(bytes + off);
                    if (*p != val) {
                        *p = val;
                        reflChanged = true;
                    }
                }
            };

            // Graphics.lua only defines ReflectionQuality tiers 0..3 (Low..Ultra, with High == Ultra
            // at 512px envmap / 256px envmap shadow, downgrading Game.cfg:608's 512px shadow).
            // Tier 4 (Unleashed) upgrades DynamicEnvmap to 1024x1024 (10 mips, live-reallocated by
            // WorldRenderer::validateSettings @ 0x1406F5B9C) and restores Game.cfg:608's 512px
            // DynamicEnvmapShadowResolution while maintaining Ultra parity on the remaining flags.
            setU8(g_settingsMeta.offWrPlanarReflectionEnable, 1u);
            setU8(g_settingsMeta.offWrPlanarReflectionBlur, 1u);
            setF32(g_settingsMeta.offWrPlanarReflectionViewScale, kStockUltraPlanarReflectionViewScale);
            setU8(g_settingsMeta.offWrDynamicEnvmapEnable, 1u);
            setU8(g_settingsMeta.offWrDynamicEnvmapShadowEnable, 1u);
            setU8(g_settingsMeta.offWrDynamicEnvmapLightingEnable, 1u);
            setU8(g_settingsMeta.offWrDynamicEnvmapSkyCloudEnable, 1u);
            setU32(g_settingsMeta.offWrDynamicEnvmapResolution, kUnleashedDynamicEnvmapResolution);
            setU32(g_settingsMeta.offWrDynamicEnvmapShadowRes, kRestoredDynamicEnvmapShadowResolution);

            if (reflChanged) {
                envmapTargetsChanged = true;
                const bool modeChanged = (g_lastLoggedReflectionMode != 1);
                g_lastLoggedReflectionMode = 1;
                if (modeChanged) {
                    log::Info(
                        "SettingsManager: configured WorldRenderSettings for Unleashed reflections "
                        "(DynamicEnvmap=%u, EnvmapShadow=%u)",
                        kUnleashedDynamicEnvmapResolution,
                        kRestoredDynamicEnvmapShadowResolution);
                } else {
                    log::Debug("SettingsManager: re-applied Unleashed reflection targets after Frostbite flush.");
                }
            }
            g_prevReflectionOverrideApplied = true;
        } else if (g_prevReflectionOverrideApplied) {
            bool restoredAny = false;
            if (g_settingsMeta.offWrDynamicEnvmapResolution != 0) {
                auto* p = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offWrDynamicEnvmapResolution);
                if (*p > kStockMaxDynamicEnvmapResolution) {
                    *p = kStockMaxDynamicEnvmapResolution;
                    restoredAny = true;
                }
            }
            if (restoredAny) {
                envmapTargetsChanged = true;
                const bool modeChanged = (g_lastLoggedReflectionMode != 0);
                g_lastLoggedReflectionMode = 0;
                if (modeChanged) {
                    log::Info(
                        "SettingsManager: restored stock WorldRenderSettings reflection targets (DynamicEnvmap<=%u)",
                        kStockMaxDynamicEnvmapResolution);
                } else {
                    log::Debug("SettingsManager: re-applied stock reflection targets.");
                }
            }
            if (outRestoredReflection) {
                *outRestoredReflection = true;
            } else {
                g_prevReflectionOverrideApplied = false;
            }
        }
        if (!wantUnleashedReflections &&
            g_settingsMeta.offWrDynamicEnvmapResolution != 0 &&
            g_settingsMeta.offWrDynamicEnvmapShadowEnable != 0 &&
            g_settingsMeta.offWrDynamicEnvmapShadowRes != 0) {
            // Retail bug fix: Graphics.lua sets DynamicEnvmapShadowResolution = 256 on both High
            // and Ultra, downgrading Game.cfg:608's 512 (which feeds both DynamicEnvmap and
            // PlanarReflection). Restore 512 whenever envmap shadows are active at High/Ultra
            // (>= 512px envmap); Low/Medium keep DynamicEnvmapShadowEnable = 0.
            const uint32_t curEnvRes = *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offWrDynamicEnvmapResolution);
            const uint8_t  shadowEn  = *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offWrDynamicEnvmapShadowEnable);
            if (shadowEn != 0u && curEnvRes >= kStockMaxDynamicEnvmapResolution) {
                auto* shadowResPtr = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offWrDynamicEnvmapShadowRes);
                if (*shadowResPtr < kRestoredDynamicEnvmapShadowResolution) {
                    const uint32_t prevRes = *shadowResPtr;
                    *shadowResPtr = kRestoredDynamicEnvmapShadowResolution;
                    envmapTargetsChanged = true;
                    if (!g_loggedEnvmapShadowResFix) {
                        g_loggedEnvmapShadowResFix = true;
                        log::Info(
                            "SettingsManager: restored WorldRenderSettings.DynamicEnvmapShadowResolution: %u -> %u (Game.cfg High/Ultra parity)",
                            prevRes,
                            kRestoredDynamicEnvmapShadowResolution);
                    } else {
                        log::Debug(
                            "SettingsManager: re-applied WorldRenderSettings.DynamicEnvmapShadowResolution=%u after Frostbite flush.",
                            kRestoredDynamicEnvmapShadowResolution);
                    }
                }
            }
        }
        if (needResample) {
            if (isTempOverride && !g_savedResampleValid) {
                if (g_settingsMeta.offRenderScaleResampleEnable != 0) {
                    g_savedResampleEnable = *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offRenderScaleResampleEnable);
                }
                if (g_settingsMeta.offRenderScaleResampleMode != 0) {
                    g_savedResampleMode = *reinterpret_cast<const int32_t*>(bytes + g_settingsMeta.offRenderScaleResampleMode);
                }
                g_savedResampleValid = true;
            }
            if (g_settingsMeta.offRenderScaleResampleEnable != 0) {
                auto* enPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offRenderScaleResampleEnable);
                if (*enPtr != 1u) {
                    *enPtr = 1u;
                }
            }
            if (g_settingsMeta.offRenderScaleResampleMode != 0) {
                auto* modePtr = reinterpret_cast<int32_t*>(bytes + g_settingsMeta.offRenderScaleResampleMode);
                // Force ScaleResampleMode_Lanczos (2) for all scaled resolutions so ResampleFix's
                // 1-pass same-sign bilinear scaled windowed-sinc hook handles both upscaling
                // (3x3) and downscaling (4x4, with stock 16-tap Lanczos2 LUT as fallback).
                if (*modePtr != 2) {
                    *modePtr = 2;
                }
            }
        } else if (!isTempOverride && g_pendingResampleRestore.load(std::memory_order_acquire) && g_savedResampleValid) {
            if (g_settingsMeta.offRenderScaleResampleEnable != 0) {
                *reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offRenderScaleResampleEnable) = g_savedResampleEnable;
            }
            if (g_settingsMeta.offRenderScaleResampleMode != 0) {
                *reinterpret_cast<int32_t*>(bytes + g_settingsMeta.offRenderScaleResampleMode) = g_savedResampleMode;
            }
            if (outRestoredResample) {
                *outRestoredResample = true;
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        display::SetUnleashedShadowsEnabled(wantUnleashedShadows);
        if (shadowTargetsChanged) {
            display::InvalidateShadowCascadeCache();
        }
        if (envmapTargetsChanged) {
            display::InvalidateDynamicEnvmapCache();
        }
        if (!needResample) {
            display::ReleaseResampleCache();
        }
        return;
    }

    if (typeInfo == g_settingsMeta.ciGlobalPostProcessSettings) {
        const bool wantVbao     = (cfg.ambientOcclusion == AmbientOcclusionMode::Vbao);
        const bool wantHbaoFull = (cfg.ambientOcclusion == AmbientOcclusionMode::HbaoFull);
        bool vbaoActive = false;

        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offGppsDynamicAoEnable != 0 &&
            g_settingsMeta.offGppsDynamicAoMethod != 0 &&
            g_settingsMeta.offGppsHbaoHalfResEnable != 0) {
            auto* aoEnablePtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offGppsDynamicAoEnable);
            auto* aoMethodPtr = reinterpret_cast<int32_t*>(bytes + g_settingsMeta.offGppsDynamicAoMethod);
            auto* halfResPtr  = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offGppsHbaoHalfResEnable);
            if (wantVbao) {
                // Graphics.lua only defines AmbientOcclusion tiers 0..3 (Off/SSAO/HBAO/HBAOFull);
                // tier 4 (VBAO) is unknown to Lua, so force DynamicAOEnable=1, Method=HBAO(1), and
                // HbaoHalfResEnable=0 (skipping Frostbite's unused half-res depth downsample) so
                // WorldRenderer::drawView always invokes HbaoSystem::drawHbao for VBAO interception.
                const bool changed = (*aoEnablePtr != 1u || *aoMethodPtr != 1 || *halfResPtr != 0u);
                *aoEnablePtr = 1u;
                *aoMethodPtr = 1;
                *halfResPtr  = 0u;
                if (changed) {
                    const bool modeChanged = (g_lastLoggedAoMode != 2);
                    g_lastLoggedAoMode = 2;
                    if (modeChanged) {
                        log::Info("SettingsManager: configured GlobalPostProcessSettings for VBAO (DynamicAOEnable=1, Method=HBAO, HbaoHalfResEnable=0)");
                    } else {
                        log::Debug("SettingsManager: re-applied GlobalPostProcessSettings for VBAO.");
                    }
                }
                g_prevAoOverrideApplied = true;
                vbaoActive = true;
            } else if (wantHbaoFull) {
                // Only promote HBAO (DynamicAOEnable != 0 && DynamicAOMethod_HBAO == 1) to full-res HBAO.
                if (*aoEnablePtr != 0u && *aoMethodPtr == 1) {
                    if (*halfResPtr != 0u) {
                        *halfResPtr = 0u;
                        const bool modeChanged = (g_lastLoggedAoMode != 1);
                        g_lastLoggedAoMode = 1;
                        if (modeChanged) {
                            log::Info("SettingsManager: set GlobalPostProcessSettings.HbaoHalfResEnable=0 (HBAO Full)");
                        } else {
                            log::Debug("SettingsManager: re-applied GlobalPostProcessSettings.HbaoHalfResEnable=0 (HBAO Full).");
                        }
                    }
                    g_prevAoOverrideApplied = true;
                }
            } else if (g_prevAoOverrideApplied) {
                if (*aoEnablePtr != 0u && *aoMethodPtr == 1 && *halfResPtr != 1u) {
                    *halfResPtr = 1u;
                    const bool modeChanged = (g_lastLoggedAoMode != 0);
                    g_lastLoggedAoMode = 0;
                    if (modeChanged) {
                        log::Info("SettingsManager: restored GlobalPostProcessSettings.HbaoHalfResEnable=1 (HBAO)");
                    } else {
                        log::Debug("SettingsManager: re-applied GlobalPostProcessSettings.HbaoHalfResEnable=1 (HBAO).");
                    }
                }
                g_prevAoOverrideApplied = false;
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        display::SetVbaoEnabled(vbaoActive);
        return;
    }

    if (typeInfo == g_settingsMeta.ciVisualTerrainSettings) {
        const uint32_t waitFrames = g_vtSlotWaitFrames.load(std::memory_order_relaxed);
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        ClampVisualTerrainSettingsLocked(bytes, waitFrames, "SettingsManager");
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciTerrainStreamingSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        ClampTerrainStreamingSettingsLocked(bytes);
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciAudioSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        ClampAudioSettingsLocked(bytes);
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }
}

bool ReadSettingsManagerPtrSeh(uintptr_t& outMgr) noexcept {
    __try {
        const uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(kSettingsManagerSingleton);
        if (mgr < 0x10000ULL || mgr > 0x00007FFFFFFEFFFFULL) {
            return false;
        }
        (void)*reinterpret_cast<const volatile uintptr_t*>(mgr);
        outMgr = mgr;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

bool ValidateSettingsContainerSeh(uintptr_t contAddr, size_t totalSize, uintptr_t& outVft) noexcept {
    if (contAddr < 0x10000ULL || contAddr > 0x00007FFFFFFEFFFFULL || totalSize < sizeof(uintptr_t)) {
        return false;
    }
    __try {
        outVft = *reinterpret_cast<const uintptr_t*>(contAddr);
        (void)*reinterpret_cast<const volatile uint8_t*>(contAddr + totalSize - 1);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return false;
    }
}

uintptr_t ResolveCachedSettingsContainer(
    uintptr_t settingsMgr,
    size_t slotIdx,
    const fb::ClassInfo* ci,
    bool forceRequery) noexcept {
    if (!ci || slotIdx >= kCachedContainerSlotCount) {
        return 0;
    }

    const size_t typeSize = ci->getSize();
    if (!forceRequery && g_cachedSettingsMgr.load(std::memory_order_acquire) == settingsMgr) {
        const uintptr_t cachedAddr = g_cachedContainerPtrs[slotIdx].load(std::memory_order_acquire);
        const uintptr_t cachedVft  = g_cachedContainerVfts[slotIdx].load(std::memory_order_relaxed);
        uintptr_t liveVft = 0;
        if (cachedAddr != 0 &&
            cachedVft != 0 &&
            ValidateSettingsContainerSeh(cachedAddr, typeSize, liveVft) &&
            liveVft == cachedVft) {
            return cachedAddr;
        }
    }

    if (g_cachedSettingsMgr.load(std::memory_order_acquire) != settingsMgr) {
        for (size_t i = 0; i < kCachedContainerSlotCount; ++i) {
            g_cachedContainerPtrs[i].store(0, std::memory_order_relaxed);
            g_cachedContainerVfts[i].store(0, std::memory_order_relaxed);
        }
        g_cachedSettingsMgr.store(settingsMgr, std::memory_order_release);
    }

    void* container = QuerySettingsContainerSeh(settingsMgr, ci);
    const auto contAddr = reinterpret_cast<uintptr_t>(container);
    uintptr_t contVft = 0;
    if (ValidateSettingsContainerSeh(contAddr, typeSize, contVft) &&
        mem::IsRangeWithin(contVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        g_cachedContainerVfts[slotIdx].store(contVft, std::memory_order_relaxed);
        g_cachedContainerPtrs[slotIdx].store(contAddr, std::memory_order_release);
        return contAddr;
    }

    g_cachedContainerPtrs[slotIdx].store(0, std::memory_order_release);
    g_cachedContainerVfts[slotIdx].store(0, std::memory_order_relaxed);
    return 0;
}

void SyncFrostbiteSettings(bool forceDisplayRequery = false, bool enforceFullscreenFlags = false) {
    // Zero-syscall SEH validation (eliminates VirtualQuery syscalls on Dx11Render Present thread).
    uintptr_t settingsMgr = 0;
    if (!ReadSettingsManagerPtrSeh(settingsMgr)) {
        return;
    }

    EnsureSettingsMetadataResolved();
    if (!g_metadataValid.load(std::memory_order_acquire)) {
        return;
    }

    const Config cfg = Config::Get();
    const bool forceRequery = forceDisplayRequery || enforceFullscreenFlags;

    const fb::ClassInfo* const targets[kCachedContainerSlotCount] = {
        g_settingsMeta.ciGameTimeSettings,
        g_settingsMeta.ciClientSettings,
        g_settingsMeta.ciAntSettings,
        g_settingsMeta.ciWindowSettings,
        g_settingsMeta.ciDxDisplaySettings,
        g_settingsMeta.ciGameRenderSettings,
        g_settingsMeta.ciWorldRenderSettings,
        g_settingsMeta.ciGlobalPostProcessSettings,
        g_settingsMeta.ciVisualTerrainSettings,
        g_settingsMeta.ciTerrainStreamingSettings,
        g_settingsMeta.ciAudioSettings,
    };

    uintptr_t syncedGameRenderAddr  = 0;
    uintptr_t syncedWorldRenderAddr = 0;
    uintptr_t syncedAudioAddr       = 0;
    bool restoredResample           = false;
    bool restoredShadow             = false;
    bool restoredReflection         = false;
    for (size_t i = 0; i < kCachedContainerSlotCount; ++i) {
        const fb::ClassInfo* ci = targets[i];
        if (!ci) {
            continue;
        }
        const uintptr_t contAddr = ResolveCachedSettingsContainer(settingsMgr, i, ci, forceRequery);
        if (contAddr != 0) {
            ApplySettingsToContainer(
                cfg,
                ci,
                reinterpret_cast<void*>(contAddr),
                forceDisplayRequery,
                enforceFullscreenFlags,
                &restoredResample,
                &restoredShadow,
                &restoredReflection);
            if (ci == g_settingsMeta.ciGameRenderSettings) {
                syncedGameRenderAddr = contAddr;
            } else if (ci == g_settingsMeta.ciWorldRenderSettings) {
                syncedWorldRenderAddr = contAddr;
            } else if (ci == g_settingsMeta.ciAudioSettings) {
                syncedAudioAddr = contAddr;
            }
        }
    }

    // Also synchronize *0x141A4A8E0 directly if GameRenderer holds a cached GameRenderSettings*
    // distinct from SettingsManager's container pointer.
    if (g_settingsMeta.ciGameRenderSettings != nullptr) {
        uintptr_t globalGrs = 0;
        __try {
            globalGrs = *reinterpret_cast<const uintptr_t*>(kGameRenderSettingsGlobalPtr);
        } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
            globalGrs = 0;
        }
        if (globalGrs != 0 && globalGrs != syncedGameRenderAddr) {
            uintptr_t grsVft = 0;
            if (ValidateSettingsContainerSeh(globalGrs, g_settingsMeta.ciGameRenderSettings->getSize(), grsVft) &&
                mem::IsRangeWithin(grsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
                    cfg,
                    g_settingsMeta.ciGameRenderSettings,
                    reinterpret_cast<void*>(globalGrs),
                    forceDisplayRequery,
                    enforceFullscreenFlags);
            }
        }
    }

    // Also synchronize *0x141D04600 directly if WorldRenderer holds a live WorldRenderSettings*
    // distinct from SettingsManager's container pointer.
    if (g_settingsMeta.ciWorldRenderSettings != nullptr) {
        uintptr_t globalWrs = 0;
        __try {
            globalWrs = *reinterpret_cast<const uintptr_t*>(kWorldRenderSettingsGlobalPtr);
        } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
            globalWrs = 0;
        }
        if (globalWrs != 0 && globalWrs != syncedWorldRenderAddr) {
            uintptr_t wrsVft = 0;
            if (ValidateSettingsContainerSeh(globalWrs, g_settingsMeta.ciWorldRenderSettings->getSize(), wrsVft) &&
                mem::IsRangeWithin(wrsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
                    cfg,
                    g_settingsMeta.ciWorldRenderSettings,
                    reinterpret_cast<void*>(globalWrs),
                    forceDisplayRequery,
                    enforceFullscreenFlags,
                    &restoredResample,
                    &restoredShadow,
                    &restoredReflection);
            }
        }
    }

    if (g_settingsMeta.ciAudioSettings != nullptr) {
        uintptr_t globalAudio = 0;
        __try {
            globalAudio = *reinterpret_cast<const uintptr_t*>(kAudioSettingsGlobalPtr);
        } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
            globalAudio = 0;
        }
        if (globalAudio != 0 && globalAudio != syncedAudioAddr) {
            uintptr_t audioVft = 0;
            if (ValidateSettingsContainerSeh(globalAudio, g_settingsMeta.ciAudioSettings->getSize(), audioVft) &&
                mem::IsRangeWithin(audioVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
                    cfg,
                    g_settingsMeta.ciAudioSettings,
                    reinterpret_cast<void*>(globalAudio),
                    forceDisplayRequery,
                    enforceFullscreenFlags);
            }
        }
    }

    if (restoredResample || restoredShadow || restoredReflection) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (restoredResample) {
            const float activeTemp = g_tempResolutionScaleOverride.load(std::memory_order_acquire);
            if (!std::isfinite(activeTemp) || activeTemp <= 0.0f) {
                g_pendingResampleRestore.store(false, std::memory_order_release);
                g_savedResampleValid = false;
            }
        }
        if (restoredShadow) {
            g_prevShadowOverrideApplied = false;
        }
        if (restoredReflection) {
            g_prevReflectionOverrideApplied = false;
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
    }
}

void SyncResolutionScaleContainersOnly() {
    uintptr_t settingsMgr = 0;
    if (!ReadSettingsManagerPtrSeh(settingsMgr)) {
        return;
    }

    EnsureSettingsMetadataResolved();
    if (!g_metadataValid.load(std::memory_order_acquire)) {
        return;
    }

    const Config cfg = Config::Get();

    uintptr_t syncedGameRenderAddr  = 0;
    uintptr_t syncedWorldRenderAddr = 0;
    bool restoredResample           = false;
    bool restoredShadow             = false;
    bool restoredReflection         = false;
    struct ResTarget {
        size_t               slotIdx;
        const fb::ClassInfo* ci;
    };
    const ResTarget targets[] = {
        {5u, g_settingsMeta.ciGameRenderSettings},
        {6u, g_settingsMeta.ciWorldRenderSettings},
    };
    for (const ResTarget& t : targets) {
        if (!t.ci) {
            continue;
        }
        const uintptr_t contAddr = ResolveCachedSettingsContainer(settingsMgr, t.slotIdx, t.ci, false);
        if (contAddr != 0) {
            ApplySettingsToContainer(
                cfg,
                t.ci,
                reinterpret_cast<void*>(contAddr),
                false,
                false,
                &restoredResample,
                &restoredShadow,
                &restoredReflection);
            if (t.ci == g_settingsMeta.ciGameRenderSettings) {
                syncedGameRenderAddr = contAddr;
            } else if (t.ci == g_settingsMeta.ciWorldRenderSettings) {
                syncedWorldRenderAddr = contAddr;
            }
        }
    }

    if (g_settingsMeta.ciGameRenderSettings != nullptr) {
        uintptr_t globalGrs = 0;
        __try {
            globalGrs = *reinterpret_cast<const uintptr_t*>(kGameRenderSettingsGlobalPtr);
        } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
            globalGrs = 0;
        }
        if (globalGrs != 0 && globalGrs != syncedGameRenderAddr) {
            uintptr_t grsVft = 0;
            if (ValidateSettingsContainerSeh(globalGrs, g_settingsMeta.ciGameRenderSettings->getSize(), grsVft) &&
                mem::IsRangeWithin(grsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
                    cfg,
                    g_settingsMeta.ciGameRenderSettings,
                    reinterpret_cast<void*>(globalGrs),
                    false,
                    false);
            }
        }
    }

    if (g_settingsMeta.ciWorldRenderSettings != nullptr) {
        uintptr_t globalWrs = 0;
        __try {
            globalWrs = *reinterpret_cast<const uintptr_t*>(kWorldRenderSettingsGlobalPtr);
        } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
            globalWrs = 0;
        }
        if (globalWrs != 0 && globalWrs != syncedWorldRenderAddr) {
            uintptr_t wrsVft = 0;
            if (ValidateSettingsContainerSeh(globalWrs, g_settingsMeta.ciWorldRenderSettings->getSize(), wrsVft) &&
                mem::IsRangeWithin(wrsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
                    cfg,
                    g_settingsMeta.ciWorldRenderSettings,
                    reinterpret_cast<void*>(globalWrs),
                    false,
                    false,
                    &restoredResample,
                    &restoredShadow,
                    &restoredReflection);
            }
        }
    }

    if (restoredResample || restoredShadow || restoredReflection) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (restoredResample) {
            const float activeTemp = g_tempResolutionScaleOverride.load(std::memory_order_acquire);
            if (!std::isfinite(activeTemp) || activeTemp <= 0.0f) {
                g_pendingResampleRestore.store(false, std::memory_order_release);
                g_savedResampleValid = false;
            }
        }
        if (restoredShadow) {
            g_prevShadowOverrideApplied = false;
        }
        if (restoredReflection) {
            g_prevReflectionOverrideApplied = false;
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
    }
}

bool __fastcall Hooked_LuaOptionSetFlush(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    const bool flushed = g_luaOptionSetFlushHook->call<bool>(self);
    SyncFrostbiteSettings(false, true);
    return flushed;
}

void __fastcall Hooked_SettingsManagerApply(void* settingsMgr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    g_settingsManagerApplyHook->call<void>(settingsMgr);
    SyncFrostbiteSettings(false, true);
}

void __fastcall Hooked_ConsoleFlushCommands() {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    g_consoleFlushCommandsHook->call<void>();
    SyncFrostbiteSettings(false, true);
}

void MidHook_GameTimeMode4Clamp(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    ctx.xmm7.f64[0] = 0.0;
}

uint8_t ReadWorldRendererRoDepthFlagSeh(uintptr_t worldRendererAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldRendererAddr)) {
        return 0u;
    }
    __try {
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(worldRendererAddr + kOffWorldRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return 0u;
        }
        return *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsReadOnlyDepthEnable);
    } __except (ru::seh::RecordFaultFilter(g_memFault, GetExceptionCode())) {
        return 0u;
    }
}

void MidHook_PrepareViewDecalVolRoDepth(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    if (ReadWorldRendererRoDepthFlagSeh(static_cast<uintptr_t>(ctx.rsi)) != 0u) {
        ctx.rax = (ctx.rax & ~0xFFULL) | 1ULL;
    }
}

bool __fastcall Hooked_GameTimeIsWindowVisible() {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    const bool visible = (*g_gameTimeWindowVisibleHook)
                             ? g_gameTimeWindowVisibleHook->call<bool>()
                             : true;
    if (!visible) {
        return false;
    }

    const HWND hwnd = ResolveKnownGameHwnd(nullptr);
    if (!hwnd) {
        return true;
    }
    const HWND fg = GetForegroundWindow();
    if (!fg) {
        return false;
    }
    if (fg == hwnd) {
        return true;
    }
    DWORD fgPid = 0u;
    GetWindowThreadProcessId(fg, &fgPid);
    return (fgPid == GetCurrentProcessId());
}

void InstallLuaOptionSetFlushHooks() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kSigLuaOptionSetFlush[16] = {
        0x48, 0x81, 0xEC, 0xB8, 0x00, 0x00, 0x00, 0x48,
        0x8B, 0x05, 0xA2, 0xB7, 0x79, 0x01, 0x48, 0x33,
    };
    static constexpr uint8_t kSigSettingsManagerApply[16] = {
        0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC,
        0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF,
    };
    static constexpr uint8_t kSigConsoleFlushCommands[16] = {
        0x4C, 0x8B, 0xDC, 0x57, 0x48, 0x83, 0xEC, 0x50,
        0x49, 0xC7, 0x43, 0xC8, 0xFE, 0xFF, 0xFF, 0xFF,
    };

    auto tryHookChecked = [](uintptr_t beginAddr,
                             uintptr_t endAddr,
                             const uint8_t (&expectedSig)[16],
                             void* detour,
                             ru::NoDestruct<SafetyHookInline>& outHook,
                             const char* label) -> bool {
        if (!ru::hooks::VerifyFunctionPdataAndPrologue(
                beginAddr, endAddr, expectedSig, sizeof(expectedSig), label, true)) {
            log::Warn("SettingsSync: .pdata or prologue mismatch on %s (0x%llX); skipping hook.",
                      label,
                      static_cast<unsigned long long>(beginAddr));
            return false;
        }
        auto res = SafetyHookInline::create(
            reinterpret_cast<void*>(beginAddr), detour, SafetyHookInline::StartDisabled);
        if (!res) {
            log::Warn("SettingsSync: failed to hook %s at 0x%llX.",
                      label,
                      static_cast<unsigned long long>(beginAddr));
            return false;
        }
        outHook = std::move(*res);
        if (!outHook->enable()) {
            outHook->reset();
            log::Warn("SettingsSync: failed to enable hook %s at 0x%llX.",
                      label,
                      static_cast<unsigned long long>(beginAddr));
            return false;
        }
        return true;
    };

    const bool okLuaFlush = tryHookChecked(
        kAddrLuaOptionSetFlush,
        kAddrLuaOptionSetFlushEnd,
        kSigLuaOptionSetFlush,
        reinterpret_cast<void*>(&Hooked_LuaOptionSetFlush),
        g_luaOptionSetFlushHook,
        "LuaOptionSetManager::flush");

    const bool okSmApply = tryHookChecked(
        kAddrSettingsManagerApply,
        kAddrSettingsManagerApplyEnd,
        kSigSettingsManagerApply,
        reinterpret_cast<void*>(&Hooked_SettingsManagerApply),
        g_settingsManagerApplyHook,
        "SettingsManager::apply");

    const bool okConsoleFlush = tryHookChecked(
        kAddrConsoleFlushCommands,
        kAddrConsoleFlushCommandsEnd,
        kSigConsoleFlushCommands,
        reinterpret_cast<void*>(&Hooked_ConsoleFlushCommands),
        g_consoleFlushCommandsHook,
        "Console::flushQueuedCommands");

    bool okMode4Clamp = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeEngineSettingsCalls, 200u);
        if (ru::hooks::VerifyFunctionPdata(
                kAddrGameTimeTick,
                kAddrGameTimeTickEnd,
                "GameTime::tick (Mode 4 clamp bypass)",
                true) &&
            tx.AddMidVerified(
                g_gameTimeMode4ClampHook,
                kAddrGameTimeMode4NonSimCalc,
                kBytesGameTimeMode4NonSimCalc,
                sizeof(kBytesGameTimeMode4NonSimCalc),
                &MidHook_GameTimeMode4Clamp,
                "GameTime::tick Mode 4 avgSimFrameTime clamp bypass")) {
            tx.Commit();
            okMode4Clamp = true;
        }
    }

    const bool okBgThrottle = tryHookChecked(
        kAddrGameTimeIsWindowVisible,
        kAddrGameTimeIsWindowVisibleEnd,
        kSigGameTimeIsWindowVisible,
        reinterpret_cast<void*>(&Hooked_GameTimeIsWindowVisible),
        g_gameTimeWindowVisibleHook,
        "fb::isWindowVisible (GameTime background 100ms cap)");

    bool okNetMultiPeerPace = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrEnginePeerSendPackets,
            kAddrEnginePeerSendPacketsEnd,
            kSigEnginePeerSendPackets,
            sizeof(kSigEnginePeerSendPackets),
            "fb::EnginePeer::sendPackets",
            true)) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrEnginePeerMultiPeerSeta,
                kExpectedEnginePeerMultiPeerSeta,
                kPatchedEnginePeerMultiPeerZero,
                sizeof(kPatchedEnginePeerMultiPeerZero),
                "EnginePeer::sendPackets multi-peer dt pacing")) {
            tx.Commit();
            g_enginePeerSendPatchApplied.store(true, std::memory_order_release);
            okNetMultiPeerPace = true;
        }
    }

    bool okSessionStatsPass = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrSessionStatsUpdaterReg,
            kAddrSessionStatsUpdaterRegEnd,
            kSigSessionStatsUpdaterReg,
            sizeof(kSigSessionStatsUpdaterReg),
            "ClientSessionStatsEntity::getOrCreateUpdater",
            true)) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrSessionStatsPassLea,
                kExpectedSessionStatsPass2,
                kPatchedSessionStatsPass1,
                sizeof(kPatchedSessionStatsPass1),
                "ClientSessionStatsEntity Pass-1 (30 Hz PostSim) registration")) {
            tx.Commit();
            g_sessionStatsPassPatchApplied.store(true, std::memory_order_release);
            okSessionStatsPass = true;
        }
    }

    bool okReadOnlyDepth = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrWorldRendererCtor,
            kAddrWorldRendererCtorEnd,
            kSigWorldRendererCtor,
            sizeof(kSigWorldRendererCtor),
            "WorldRenderer::WorldRenderer",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewDecalVolRoDepth,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (DecalVolume read-only DSV)",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeEngineSettingsCalls, 200u);
        if (tx.AddMidVerified(
                g_prepareViewDecalVolRoDepthHook,
                kAddrPrepareViewDecalVolRoDepth,
                kBytesPrepareViewDecalVolRoDepth,
                sizeof(kBytesPrepareViewDecalVolRoDepth),
                &MidHook_PrepareViewDecalVolRoDepth,
                "WorldRenderer::prepareView DecalVolume read-only DSV") &&
            tx.AddBytePatchVerified(
                kAddrWorldRendererCtorRoDepth,
                kExpectedWorldRendererRoDepth0,
                kPatchedWorldRendererRoDepth1,
                sizeof(kPatchedWorldRendererRoDepth1),
                "WorldRenderer::WorldRenderer ReadOnlyDepthEnable=1")) {
            tx.Commit();
            g_readOnlyDepthPatchApplied.store(true, std::memory_order_release);
            okReadOnlyDepth = true;
        }
    }

    log::Info(
        "SettingsSync: armed flush & pacing hooks (LuaFlush=%d @ 0x%llX, SettingsApply=%d @ 0x%llX, ConsoleFlush=%d @ 0x%llX, Mode4ClampBypass=%d @ 0x%llX, BgThrottle=%d @ 0x%llX, NetMultiPeerPace=%d @ 0x%llX, SessionStats30Hz=%d @ 0x%llX, ReadOnlyDepth=%d @ 0x%llX).",
        okLuaFlush ? 1 : 0,
        static_cast<unsigned long long>(kAddrLuaOptionSetFlush),
        okSmApply ? 1 : 0,
        static_cast<unsigned long long>(kAddrSettingsManagerApply),
        okConsoleFlush ? 1 : 0,
        static_cast<unsigned long long>(kAddrConsoleFlushCommands),
        okMode4Clamp ? 1 : 0,
        static_cast<unsigned long long>(kAddrGameTimeMode4NonSimCalc),
        okBgThrottle ? 1 : 0,
        static_cast<unsigned long long>(kAddrGameTimeIsWindowVisible),
        okNetMultiPeerPace ? 1 : 0,
        static_cast<unsigned long long>(kAddrEnginePeerMultiPeerSeta),
        okSessionStatsPass ? 1 : 0,
        static_cast<unsigned long long>(kAddrSessionStatsPassLea),
        okReadOnlyDepth ? 1 : 0,
        static_cast<unsigned long long>(kAddrWorldRendererCtorRoDepth));
}

} // namespace

void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)()) {
    g_onEngineReadyCallback = onEngineReadyCallback;

    TryArmEarlyIatHooks(true);

    if (g_watchdogStopEvent == nullptr) {
        g_watchdogStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    g_watchdogThread = CreateThread(nullptr, 0, &DeferredUnpackWatchdogThread, nullptr, 0, nullptr);
    if (g_watchdogThread == nullptr && g_watchdogStopEvent != nullptr) {
        CloseHandle(g_watchdogStopEvent);
        g_watchdogStopEvent = nullptr;
    }
}

void TriggerEngineReadyIfUnpacked() {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("ProxyEntrypoint");
    }
}

void InstallSettingsManagerSync() {
    if (g_settingsSyncInitStarted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcFreq.store(freq.QuadPart, std::memory_order_release);
    }

    const Config& cfg = Config::Get();
    const float initialDesiredFps = ResolveDesiredMaxVariableFps(cfg, nullptr, false);
    g_vtSlotWaitFrames.store(ComputeTerrainWaitFrames(cfg, initialDesiredFps), std::memory_order_relaxed);

    InstallLuaOptionSetFlushHooks();

    g_settingsSyncInstalled.store(true, std::memory_order_release);

    // Metadata resolution and SettingsManager container sync run lazily on Present once
    // Frostbite's SettingsManager is live (no inline hook on SettingsManager::getContainer 0x14016FAC0).
    log::Info("Armed deferred SettingsManager container sync.");
}

void RefreshEngineSettings(void* hwnd) {
    if (hwnd != nullptr) {
        g_targetWindowHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
    }
    const int64_t qpcFreq = g_qpcFreq.load(std::memory_order_acquire);
    if (!g_settingsSyncInstalled.load(std::memory_order_acquire) || qpcFreq <= 0) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t nextAllowed = g_nextRefreshQpc.load(std::memory_order_relaxed);
    if (now.QuadPart < nextAllowed) {
        return;
    }

    // Throttle container re-verification to once every 0.5 seconds so Present overhead is zero.
    const int64_t interval = qpcFreq / 2;
    if (g_nextRefreshQpc.compare_exchange_strong(
            nextAllowed,
            now.QuadPart + interval,
            std::memory_order_relaxed,
            std::memory_order_relaxed)) {
        SyncFrostbiteSettings(false);
        ru::audio::PollHeadphoneBinauralDiagnostics();
    }
}

void ForceRefreshEngineSettings(void* hwnd) {
    if (hwnd != nullptr) {
        g_targetWindowHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
    }
    if (!g_settingsSyncInstalled.load(std::memory_order_acquire)) {
        return;
    }
    SyncFrostbiteSettings(true, true);
}

double GetPrimaryDisplayRefreshHz() {
    return GetTargetDisplayRefreshRateDouble(nullptr, false);
}

void RequestImmediateSettingsSync() {
    g_nextRefreshQpc.store(0, std::memory_order_release);
    ForceRefreshEngineSettings(nullptr);
}

void SetTemporaryResolutionScaleOverride(float scale) noexcept {
    const bool clearing = (!std::isfinite(scale) || scale <= 0.0f);
    const float nextVal = clearing ? 0.0f : std::clamp(scale, 0.50f, 2.00f);
    const float prevVal = g_tempResolutionScaleOverride.exchange(nextVal, std::memory_order_acq_rel);

    if (clearing) {
        if (prevVal > 0.0f) {
            g_pendingResampleRestore.store(true, std::memory_order_release);
        }
    } else {
        g_pendingResampleRestore.store(false, std::memory_order_release);
    }

    g_nextRefreshQpc.store(0, std::memory_order_release);
    if (g_settingsSyncInstalled.load(std::memory_order_acquire)) {
        try {
            SyncResolutionScaleContainersOnly();
        } catch (...) {
        }
    }
}

float GetTemporaryResolutionScaleOverride() noexcept {
    return g_tempResolutionScaleOverride.load(std::memory_order_acquire);
}

void NotifyGameplaySimTick() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    g_lastGameplaySimQpc.store(now.QuadPart, std::memory_order_relaxed);
}

bool IsGameplaySimActive() noexcept {
    const int64_t qpcFreq = g_qpcFreq.load(std::memory_order_acquire);
    if (qpcFreq <= 0) {
        return false;
    }
    const int64_t lastSim = g_lastGameplaySimQpc.load(std::memory_order_relaxed);
    if (lastSim <= 0) {
        return false;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    // Active if a 30 Hz vehicle simulation tick ran within the last 0.20 seconds (6 physics ticks),
    // allowing VSync to yield immediately when simulation pauses for sector streaming.
    return now.QuadPart >= lastSim && (now.QuadPart - lastSim) <= (qpcFreq / 5);
}

bool IsSimulationPaused() noexcept {
    return g_simulationPaused.load(std::memory_order_acquire);
}

void SetSimulationPaused(bool paused) noexcept {
    g_simulationPaused.store(paused, std::memory_order_release);
}

void UpdateFrameDelta(float dtSeconds) {
    if (!std::isfinite(dtSeconds) || dtSeconds <= 0.0001f || dtSeconds >= 0.25f) {
        return;
    }

    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    const float clamped = std::clamp(dtSeconds, kMinDt, kMaxDt);

    const float prev = g_smoothedFrameDelta.load(std::memory_order_relaxed);
    const float smoothed = std::clamp(prev + 0.15f * (clamped - prev), kMinDt, kMaxDt);
    g_smoothedFrameDelta.store(smoothed, std::memory_order_relaxed);
}

float GetSmoothedFrameDelta() {
    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    return std::clamp(g_smoothedFrameDelta.load(std::memory_order_relaxed), kMinDt, kMaxDt);
}

uint32_t GetTerrainVtSlotWaitFrames() noexcept {
    return g_vtSlotWaitFrames.load(std::memory_order_relaxed);
}

void ClampVisualTerrainSettings(uint8_t* bytes, uint32_t waitFrames, const char* sourceTag) {
    if (!bytes) {
        return;
    }
    EnsureSettingsMetadataResolved();
    AcquireSRWLockExclusive(&g_settingsSyncLock);
    ClampVisualTerrainSettingsLocked(bytes, waitFrames, sourceTag);
    ReleaseSRWLockExclusive(&g_settingsSyncLock);
}

void ShutdownEngineSettings(bool inDllMain) {
    g_settingsSyncInstalled.store(false, std::memory_order_release);
    RestoreEarlyIatHooks();

    if (g_watchdogStopEvent != nullptr) {
        SetEvent(g_watchdogStopEvent);
    }
    bool watchdogExited = true;
    if (g_watchdogThread != nullptr) {
        using FnRtlDllShutdownInProgress = BOOLEAN(NTAPI*)();
        bool shuttingDown = false;
        if (HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll")) {
            if (auto fn = reinterpret_cast<FnRtlDllShutdownInProgress>(
                    GetProcAddress(hNtdll, "RtlDllShutdownInProgress"))) {
                shuttingDown = (fn() != FALSE);
            }
        }
        const DWORD waitMs = (inDllMain || shuttingDown) ? 0U : 200U;
        watchdogExited = (WaitForSingleObject(g_watchdogThread, waitMs) == WAIT_OBJECT_0);
        CloseHandle(g_watchdogThread);
        g_watchdogThread = nullptr;
    }
    if (g_watchdogStopEvent != nullptr && watchdogExited) {
        CloseHandle(g_watchdogStopEvent);
        g_watchdogStopEvent = nullptr;
    }

    if (g_enginePeerSendPatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytes(
            kAddrEnginePeerMultiPeerSeta,
            kExpectedEnginePeerMultiPeerSeta,
            sizeof(kExpectedEnginePeerMultiPeerSeta));
    }
    if (g_sessionStatsPassPatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytes(
            kAddrSessionStatsPassLea,
            kExpectedSessionStatsPass2,
            sizeof(kExpectedSessionStatsPass2));
    }
    if (g_readOnlyDepthPatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytes(
            kAddrWorldRendererCtorRoDepth,
            kExpectedWorldRendererRoDepth0,
            sizeof(kExpectedWorldRendererRoDepth0));
    }

    if (*g_executionContextHook) {
        g_executionContextHook->disable();
    }
    if (*g_luaOptionSetFlushHook) {
        g_luaOptionSetFlushHook->disable();
    }
    if (*g_settingsManagerApplyHook) {
        g_settingsManagerApplyHook->disable();
    }
    if (*g_consoleFlushCommandsHook) {
        g_consoleFlushCommandsHook->disable();
    }
    if (*g_gameTimeMode4ClampHook) {
        g_gameTimeMode4ClampHook->disable();
    }
    if (*g_gameTimeWindowVisibleHook) {
        g_gameTimeWindowVisibleHook->disable();
    }
    if (*g_prepareViewDecalVolRoDepthHook) {
        g_prepareViewDecalVolRoDepthHook->disable();
    }

    if (ru::hooks::DrainActiveCalls(g_activeEngineSettingsCalls, 200)) {
        g_executionContextHook->reset();
        g_luaOptionSetFlushHook->reset();
        g_settingsManagerApplyHook->reset();
        g_consoleFlushCommandsHook->reset();
        g_gameTimeMode4ClampHook->reset();
        g_gameTimeWindowVisibleHook->reset();
        g_prepareViewDecalVolRoDepthHook->reset();
    }

    g_tempResolutionScaleOverride.store(0.0f, std::memory_order_release);
    g_pendingResampleRestore.store(false, std::memory_order_release);
    AcquireSRWLockExclusive(&g_settingsSyncLock);
    g_savedResampleValid = false;
    ReleaseSRWLockExclusive(&g_settingsSyncLock);
}

} // namespace ru::engine
