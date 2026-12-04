// SPDX-License-Identifier: MIT
#include "core/EngineSettings.h"
#include "audio/HeadphoneBinauralFix.h"
#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "frostbite/Types.h"
#include "photomode/PhotoMode.h"

#include <d3d11.h>
#include <windows.h>
#include <MinHook.h>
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
constexpr uintptr_t kExecutionContextMidAddr = 0x14016860DULL;

// Frostbite 3 SettingsManager singleton & leaf lookup routine in NFS14.exe v1.4.0.0 x64:
// NOTE: 0x14016FAC0 is a leaf function (no .pdata entry), so we NEVER inline-hook it with MinHook;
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
constexpr uintptr_t kClassInfoWorldRenderSettings      = 0x141F9BBC0ULL;
constexpr uintptr_t kClassInfoGlobalPostProcessSettings = 0x141F8D1F0ULL;
constexpr uintptr_t kGameRenderSettingsGlobalPtr       = 0x141A4A8E0ULL;
constexpr uintptr_t kWorldRenderSettingsGlobalPtr      = 0x141D04600ULL;
constexpr uintptr_t kPrimaryWindowHwndGlobalPtr        = 0x1419F6108ULL;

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

// Verified RacingFeatures post-tonemap AR road overlay pass (.pdata + prologue):
// - 0x1406A3980..0x1406A39F6: RacingFeatures::drawAROverlays (called from WorldRenderer::drawView @ 0x1406E2714
//   after resampling into the unscaled output RenderTarget [wrView+0x329C0] with viewport [wrView+0x329D0]).
//   Vanilla RacingFeatures::ctor (0x1406984EF..0x1406984FB) mistakenly copied the ResolutionScale-multiplied
//   G-Buffer viewport [rf+0x40] into [rf+0x50], causing drawJumpArcs (0x1406A4528), drawJunctionDirections
//   (0x1406A4A7C / 0x1406A4D18), and drawStartRegions (0x1406A5E8D -> startRegionVolume 0x1406A57F0) to bind
//   a scaled RSSetViewports (0x14060A25F) against an unscaled RenderTarget & cb2[1] screenSize (0x140609A90).
constexpr uintptr_t kAddrRacingFeaturesDrawArOverlays    = 0x1406A3980ULL;
constexpr uintptr_t kAddrRacingFeaturesDrawArOverlaysEnd = 0x1406A39F6ULL;

// Verified RenderView jitter & matrix refresh routines for post-SMAA-T2x AR overlay de-jitter:
// - 0x1405AF660: RenderView::setJitterOffset (37-byte leaf: writes float2 [rcx+0x40], sets [rcx+0x90] |= 9)
// - 0x1405B22C0..0x1405B278E: RenderView::updateMatrices (rebuilds projection/viewProj matrices from [rcx+0x40])
constexpr uintptr_t kAddrRenderViewSetJitterOffset       = 0x1405AF660ULL;
constexpr uintptr_t kAddrRenderViewUpdateMatrices        = 0x1405B22C0ULL;
constexpr uintptr_t kAddrRenderViewUpdateMatricesEnd     = 0x1405B278EULL;
constexpr size_t    kOffRenderViewJitterOffset           = 0x40ULL;
constexpr size_t    kOffRenderViewDirtyFlags             = 0x90ULL;

// Verified RacingFeatures / Dx11RenderContext / Dx11RenderTarget / Dx11Texture offsets for
// on-demand de-jittered SV_Depth resampling when ResolutionScale != 100% detaches scene depth
// ([wrView+0xE8/+0x508], W_int x H_int) from SwapChain default depth ([outputRT+0x68], W_out x H_out):
constexpr uintptr_t kRacingFeaturesViewStride            = 0x37070ULL;
constexpr uintptr_t kOffRfJumpArcsBegin                  = 0x4180ULL;  // +0x00 begin, +0x08 end (0x1406A4499)
constexpr uintptr_t kOffRfJunctionSignsBegin             = 0x4520ULL;  // +0x00 begin, +0x08 end (0x1406A49E3)
constexpr uintptr_t kOffRfJunctionFloorsBegin            = 0x4AC0ULL;  // +0x00 begin, +0x08 end (0x1406A4C89)
constexpr uintptr_t kOffRfStartRegionsBegin              = 0x370A0ULL; // +0x00 begin, +0x08 end (0x1406A5DF2)
constexpr uintptr_t kOffRenderCtxD3dContext              = 0x18ULL;    // ID3D11DeviceContext* (0x1405F66D4)
constexpr uintptr_t kOffRenderCtxActiveRt                = 0x28ULL;    // Dx11RenderTarget* (0x1405F668F)
constexpr uintptr_t kOffRenderTargetDsv                  = 0x68ULL;    // ID3D11DepthStencilView* (0x14001FBF0)
constexpr uintptr_t kOffDx11TextureSrv                   = 0xB0ULL;    // ID3D11ShaderResourceView* (0x1405F649D)

// Verified VisualTerrain / TerrainTextureTree addresses in NFS14.exe v1.4.0.0 x64:
// - 0x14063F829 (6B `2B B3 50 02 00 00` = `sub esi, [rbx+0x250]`), mid-hook @ 0x14063F82F
// - 0x1406418CD (7B `44 2B AF 50 02 00 00` = `sub r13d, [rdi+0x250]`), mid-hook @ 0x1406418D4
// - 0x140635F7B (8B `48 8B 56 18 48 8B 4E 10` = `mov rdx, [rsi+0x18]; mov rcx, [rsi+0x10]` in VisualTerrain::applySettings)
constexpr uintptr_t kAddrTerrainVtRetire1Insn   = 0x14063F829ULL;
constexpr uintptr_t kAddrTerrainVtRetire1Hook   = 0x14063F82FULL;
constexpr uintptr_t kAddrTerrainVtRetire2Insn   = 0x1406418CDULL;
constexpr uintptr_t kAddrTerrainVtRetire2Hook   = 0x1406418D4ULL;
constexpr uintptr_t kAddrVisualTerrainApplyCopy = 0x140635F7BULL;

// Verified ClientPresenceEntity startup Blaze sign-in bypass addresses in NFS14.exe v1.4.0.0 x64:
// - ClientPresenceEntity vtable: 0x14154C910 (slot[0] = 0x14085E470 getType -> ClassInfo 0x141FAB080, slot[5] @ 0x14154C938 = 0x14085CA70 event)
// - Native SkipSignIn (0x018A8B10) handler inside ClientPresenceEntity::event: 0x14085CC2A..0x14085CC5A (48 bytes)
// - OnlineManager::getInstance = 0x140842B30, OnlineManager::onSkipSignIn = 0x1408546B0, Entity::fireEvent = 0x140240550
constexpr uintptr_t kVtableClientPresence          = 0x14154C910ULL;
constexpr uintptr_t kVtableSlotClientPresenceEvent = 0x14154C938ULL;
constexpr uintptr_t kExpectedClientPresenceGetType = 0x14085E470ULL;
constexpr uintptr_t kExpectedClientPresenceEvent   = 0x14085CA70ULL;
constexpr uintptr_t kAddrClientPresenceSkipBlock   = 0x14085CC2AULL;

constexpr uintptr_t kAddrGetOnlineManager          = 0x140842B30ULL;
constexpr uintptr_t kAddrOnlineManagerOnSkipSignIn = 0x1408546B0ULL;
constexpr uintptr_t kAddrEntityFireEvent           = 0x140240550ULL;

constexpr uint32_t kEventIdBootSignIn      = 0xC7C3EA71U; // "SignIn" (FrontEnd auto-boot only; Hideout menu uses 0x83CE4262 "SignInMenu")
constexpr uint32_t kEventIdSignInSucceeded = 0xB7EAD0D2U; // "SignInSucceeded" (destroys AttractScreen immediately & pulses layer7_dlccheck once)

// Verified Hot Pursuit launcher & linked immediate race/AI spawner addresses in NFS14.exe v1.4.0.0 x64:
// - ServerHotPursuitRacerGameModeLauncherEntity vtable: 0x14162F9C0
//   (slot[0]=0x140B611D0, vt[+0xE0]=0x140B658B0 onLaunchMsg, vt[+0x128]=0x140B68CE0 enterWaitingForAiSpawn;
//    embedded spawner listener @ +0x770 has vtable 0x14162FB90 with vt[+0x30]=0x140B64E10 abortLaunch & vt[+0x38]=0x140B636D0,
//    linked spawner ptr @ +0x778, state machine @ +0x380 with WaitingForAiSpawn @ +0x438 & WaitingForAiAlive @ +0x4D8)
// - ServerRaceGameModeImmediateLauncherEntity vtable: 0x141633AD0 ('Gameplay/GameModes/RaceGameModeForHotPursuitRacer')
//   (slot[0]=0x140B7B3B0, vt[+0x110] @ 0x141633BE0 = 0x140B77DA0 onAiSpawnFailed,
//    vt[+0x120] @ 0x141633BF0 = 0x140B779B0 onAiSpawnSucceeded)
// - AI spawner listeners registered in [spawner+0x320] across all 16 HP launchers (with [listener+0x10] == spawner):
//   * ServerAiWaypointRaceGameModeLauncherEntity+0x38 vtable: 0x1416241F0
//     (vt[+0x00]=0x140B1E2C0 canSpawnAi, vt[+0x08]=0x140B277F0 doSpawnAi — rejects esi==1 && eax==0 when Heat-4 AI budget is full)
//   * ServerAiHotPursuitRacerGameModeLauncherEntity+0x38 vtable: 0x141628210
//     (vt[+0x00]=0x140B3BF90 canSpawnAi, vt[+0x08]=0x140759840)
// - ServerRaceGameModeEntity vtable: 0x141633580
//   (slot[0]=0x140B7B3A0, vt[+0x200] @ 0x141633780 = 0x140B84AA0 initFromLaunchInfo — guard +0x640 against 0.0f/0.0f -NaN)
// - Empty participant-vector fallback inside spawner::launchGameMode (0x140B7D080..0x140B7E0F1):
//   window 0x140B7DE08..0x140B7DE2D (37B), mid-hook @ 0x140B7DE12 -> proceed to 0x140B7DE21 (0x140B6ED20)
constexpr uintptr_t kVtableHpLauncher                        = 0x14162F9C0ULL;
constexpr uintptr_t kVtableSlotHpOnLaunchMsg                 = 0x14162FAA0ULL;
constexpr uintptr_t kVtableSlotHpEnterWaitingForAiSpawn      = 0x14162FAE8ULL;
constexpr uintptr_t kExpectedHpGetType                       = 0x140B611D0ULL;
constexpr uintptr_t kExpectedHpOnLaunchMsg                   = 0x140B658B0ULL;
constexpr uintptr_t kExpectedHpEnterWaitingForAiSpawn        = 0x140B68CE0ULL;

constexpr uintptr_t kVtableHpSpawnerListener                 = 0x14162FB90ULL;
constexpr uintptr_t kVtableSlotHpListenerAbort               = 0x14162FBC0ULL;
constexpr uintptr_t kVtableSlotHpListenerAiReady             = 0x14162FBC8ULL;
constexpr uintptr_t kExpectedHpListenerApprove               = 0x140759840ULL;
constexpr uintptr_t kExpectedHpListenerAbort                 = 0x140B64E10ULL;
constexpr uintptr_t kExpectedHpListenerAiReady               = 0x140B636D0ULL;

constexpr uintptr_t kVtableCopSpawner                        = 0x141633AD0ULL;
constexpr uintptr_t kVtableSlotSpawnerOnAiSpawnFailed        = 0x141633BE0ULL;
constexpr uintptr_t kVtableSlotSpawnerOnAiSpawnSucceeded     = 0x141633BF0ULL;
constexpr uintptr_t kExpectedCopSpawnerGetType               = 0x140B7B3B0ULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnFailed              = 0x140B77DA0ULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnFailedEnd           = 0x140B781BAULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnSucceeded           = 0x140B779B0ULL;
constexpr uintptr_t kAddrSpawnerOnAiSpawnSucceededEnd        = 0x140B77B5AULL;
constexpr uintptr_t kAddrSpawnerWaitingForAiAlive            = 0x140B7A440ULL;
constexpr uintptr_t kAddrSpawnerWaitingForAiAliveEnd         = 0x140B7A587ULL;
constexpr uintptr_t kAddrSpawnerLaunchGameMode               = 0x140B7D080ULL;
constexpr uintptr_t kAddrSpawnerLaunchGameModeEnd            = 0x140B7E0F1ULL;

constexpr uintptr_t kVtableAiWaypointRacerListener           = 0x1416241F0ULL;
constexpr uintptr_t kVtableSlotAiRacerCanSpawn               = 0x1416241F0ULL;
constexpr uintptr_t kVtableSlotAiRacerDoSpawn                = 0x1416241F8ULL;
constexpr uintptr_t kAddrAiRacerCanSpawn                     = 0x140B1E2C0ULL;
constexpr uintptr_t kAddrAiRacerCanSpawnPdataEnd             = 0x140B1E330ULL;
constexpr uintptr_t kAddrAiRacerDoSpawn                      = 0x140B277F0ULL;
constexpr uintptr_t kAddrAiRacerDoSpawnEnd                   = 0x140B27A6FULL;

constexpr uintptr_t kVtableAiHpCopListener                   = 0x141628210ULL;
constexpr uintptr_t kVtableSlotAiHpCopCanSpawn               = 0x141628210ULL;
constexpr uintptr_t kVtableSlotAiHpCopDoSpawn                = 0x141628218ULL;
constexpr uintptr_t kAddrAiHpCopCanSpawn                     = 0x140B3BF90ULL;
constexpr uintptr_t kAddrAiHpCopCanSpawnPdataEnd             = 0x140B3BFBEULL;

constexpr uintptr_t kVtableRaceGameMode                      = 0x141633580ULL;
constexpr uintptr_t kVtableSlotRaceGameModeInit              = 0x141633780ULL;
constexpr uintptr_t kExpectedRaceGameModeGetType             = 0x140B7B3A0ULL;
constexpr uintptr_t kAddrRaceGameModeInit                    = 0x140B84AA0ULL;
constexpr uintptr_t kAddrRaceGameModeInitEnd                 = 0x140B84CFDULL;

constexpr uintptr_t kAddrSpawnerEmptyCopWindow               = 0x140B7DE08ULL;
constexpr uintptr_t kAddrSpawnerEmptyCopMidHook              = 0x140B7DE12ULL;
constexpr uintptr_t kAddrSpawnerCreateCopGameMode            = 0x140B7DE21ULL;

constexpr uintptr_t kAddrStateMachineGetCurrent              = 0x1400A2EE0ULL;
constexpr uintptr_t kAddrStateMachineTransition              = 0x140A706B0ULL;
constexpr uintptr_t kAddrGetWorldSimTime                     = 0x140AFA760ULL;
constexpr uintptr_t kAddrSpawnerStartCountdownTimer          = 0x140B89490ULL;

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

constexpr size_t kFallbackOffWrPostProcessAaMode            = 0x244ULL;
constexpr size_t kFallbackOffWrRenderScaleResampleMode      = 0x24CULL;
constexpr size_t kFallbackOffWrRenderScaleResampleEnable    = 0x2BCULL;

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

constexpr size_t kFallbackOffTsActiveFreeDataLoadJobCount   = 0x14ULL;
constexpr size_t kFallbackOffTsHeightfieldAtlasXFactor      = 0x24ULL;
constexpr size_t kFallbackOffTsHeightfieldAtlasYFactor      = 0x28ULL;
constexpr size_t kFallbackOffTsMaskAtlasXFactor             = 0x2CULL;
constexpr size_t kFallbackOffTsMaskAtlasYFactor             = 0x30ULL;
constexpr size_t kFallbackOffTsColorAtlasXFactor            = 0x38ULL;
constexpr size_t kFallbackOffTsColorAtlasYFactor            = 0x3CULL;

struct EntityEventView {
    void*    vtable;  // +0x00
    uint32_t eventId; // +0x08 (verified @ 0x14085CA97: mov r8d, dword ptr [rbx + 8])
};
static_assert(offsetof(EntityEventView, eventId) == 0x08, "Wrong EntityEventView::eventId offset!");

// Frostbite 3 16-byte ShaderViewport ("shaderState/viewport", verified @ 0x14060A1F2..0x14060A254):
struct FrostbiteShaderViewport {
    uint16_t x;      // +0x00
    uint16_t y;      // +0x02
    uint16_t width;  // +0x04
    uint16_t height; // +0x06
    float    minZ;   // +0x08
    float    maxZ;   // +0x0C
};
static_assert(sizeof(FrostbiteShaderViewport) == 0x10, "Wrong FrostbiteShaderViewport size!");

using FnGetMainArgs                   = int(__cdecl*)(int*, char***, char***, int, void*);
using FnInitTerm                      = void(__cdecl*)(void*, void*);
using FnGetCommandLineA               = LPSTR(WINAPI*)();
using FnGetContainer                  = void*(__fastcall*)(uintptr_t settingsMgr, const fb::TypeInfo* typeInfo);
using FnEntityEvent                   = void(__fastcall*)(void* self, const EntityEventView* ev);
using FnGetOnlineManager              = void*(__fastcall*)();
using FnOnlineManagerOnSkipSignIn     = void(__fastcall*)(void* onlineMgr);
using FnEntityFireEvent               = void(__fastcall*)(void* self, void* entityBus, const void* data, uint32_t eventId);
using FnSpawnerOnAiSpawnFailed        = void(__fastcall*)(void* spawner);
using FnSpawnerOnAiSpawnSucceeded     = void(__fastcall*)(void* spawner, void* spawnedAiVec);
using FnSpawnerListenerSpawnHook      = bool(__fastcall*)(void* listener, void* pendingPlayersSet, void* leaderPlayer);
using FnRaceGameModeInit              = void(__fastcall*)(void* raceGameMode, void* launchInfo);
using FnStateMachineGetCurrent        = uintptr_t(__fastcall*)(uintptr_t stateMachineAddr);
using FnStateMachineTransition        = void(__fastcall*)(uintptr_t stateMachineAddr, uintptr_t targetStateAddr);
using FnGetWorldSimTime               = double*(__fastcall*)(uintptr_t worldAddr, double* outSimSeconds);
// Verified @ 0x140B7A55A (`mov rdx, [rsp+0x58]`) & 0x140B89490 (`mov [rsp+0x10], rdx; ... addsd xmm0, [rsp+0x58]`):
// fb::Time (8-byte struct wrapping double) is passed by value in RDX, NOT XMM1!
using FnSpawnerStartCountdown         = void(__fastcall*)(void* spawner, uint64_t simTimeBits);
using FnLuaOptionSetFlush             = bool(__fastcall*)(void* self);
using FnSettingsManagerApply          = void(__fastcall*)(void* settingsMgr);
using FnConsoleFlushCommands          = void(__fastcall*)();
using FnRenderContextGetViewport      = const FrostbiteShaderViewport*(__fastcall*)(void* renderCtx);
using FnRacingFeaturesDrawArOverlays  = void(__fastcall*)(void* self, void* renderCtx, uint32_t viewIndex, void* renderView, void* depthTexture);
using FnRenderViewSetJitterOffset     = void(__fastcall*)(void* renderView, const float* jitterXY);
using FnRenderViewUpdateMatrices      = void(__fastcall*)(void* renderView);

SRWLOCK g_iatHookLock = SRWLOCK_INIT;
std::atomic<FnGetMainArgs> g_origGetMainArgs{nullptr};
std::atomic<FnInitTerm> g_origInitTerm{nullptr};
std::atomic<FnGetCommandLineA> g_origGetCommandLineA{nullptr};
bool g_hookedGetMainArgs     = false;
bool g_hookedInitTerm        = false;
bool g_hookedGetCommandLineA = false;
std::atomic<int> g_armedIatHookCount{0};

void (*g_onEngineReadyCallback)() = nullptr;
std::once_flag g_engineReadyOnce;
std::atomic<bool> g_engineReadyFired{false};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid> g_executionContextHook{};
ru::NoDestruct<SafetyHookMid> g_terrainVtRetire1Hook{};
ru::NoDestruct<SafetyHookMid> g_terrainVtRetire2Hook{};
ru::NoDestruct<SafetyHookMid> g_visualTerrainApplyHook{};
ru::NoDestruct<SafetyHookMid> g_hpSpawnerEmptyCopHook{};
FnEntityEvent g_origClientPresenceEvent                     = nullptr;
FnSpawnerOnAiSpawnFailed g_origSpawnerOnAiSpawnFailed       = nullptr;
FnSpawnerOnAiSpawnSucceeded g_origSpawnerOnAiSpawnSucceeded = nullptr;
FnSpawnerListenerSpawnHook g_origAiWaypointRacerCanSpawn    = nullptr;
FnSpawnerListenerSpawnHook g_origAiWaypointRacerDoSpawn     = nullptr;
FnSpawnerListenerSpawnHook g_origAiHpCopCanSpawn            = nullptr;
FnRaceGameModeInit g_origRaceGameModeInit                   = nullptr;
FnLuaOptionSetFlush g_origLuaOptionSetFlush                           = nullptr;
FnSettingsManagerApply g_origSettingsManagerApply                     = nullptr;
FnConsoleFlushCommands g_origConsoleFlushCommands                     = nullptr;
FnRacingFeaturesDrawArOverlays g_origRacingFeaturesDrawArOverlays     = nullptr;
std::atomic<bool> g_canCallRenderViewUpdateMatrices{false};
std::atomic<bool> g_canCallRenderViewSetJitterOffset{false};
alignas(16) float g_lastHpFallbackStartPos[4]               = {0.0f, 0.0f, 0.0f, 0.0f};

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

    const fb::ClassInfo* ciClientSettings     = nullptr;
    size_t offVisualFrameInterp               = 0; // +0xCA (Boolean)
    size_t offClientVsyncEnable               = 0; // +0xC9 (Boolean)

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
};

SettingsReflectionCache g_settingsMeta{};
std::once_flag g_resolveMetadataOnce;
std::atomic<bool> g_metadataValid{false};
SRWLOCK g_settingsSyncLock = SRWLOCK_INIT;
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
bool g_prevHbaoFullApplied    = false;
SRWLOCK g_refreshRateCacheLock = SRWLOCK_INIT;
HMONITOR g_cachedRefreshMonitor = nullptr;
double g_cachedRefreshRateHz    = 0.0;
bool g_loggedUnlimitedMode      = false;
int64_t g_qpcFreq = 0;
bool g_loggedSimRateBaseline        = false;
bool g_loggedClientSettingsBaseline = false;
bool g_loggedVisualTerrainClamp     = false;
bool g_loggedTerrainStreamingClamp  = false;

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
        } __except (EXCEPTION_EXECUTE_HANDLER) {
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

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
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
            if (i + 1 < argcOld && argvOld[i + 1] && argvOld[i + 1][0] != '-') {
                ++i;
            }
            continue;
        }

        // Deduplicate settings managed by RivalsUnleashed.ini so INI settings take clean precedence.
        const bool managedFlag =
            low == "-gametime.maxvariablefps" ||
            low == "-client.visualframeinterpolation" ||
            low == "-disable-client-correction" ||
            low == "-gamerender.resolutionscale" ||
            low == "-render.resolutionscale" ||
            low == "-worldrender.postprocessantialiasingmode" ||
            IsManagedTerrainCliArg(low) ||
            (cfg.vsync != -1 && (EqualsIgnoreCase(tok, "-RenderDevice.VSyncEnable") ||
                                 EqualsIgnoreCase(tok, "-DxDisplay.VSyncEnable") ||
                                 EqualsIgnoreCase(tok, "-Client.VsyncEnable") ||
                                 EqualsIgnoreCase(tok, "-GameRender.ForceVSyncEnable"))) ||
            (low == "-window.posx" ||
             low == "-window.posy" ||
             low == "-window.width" ||
             low == "-window.height" ||
             low == "-window.bordersenable" ||
             low == "-window.autosize" ||
             low == "-window.fullscreenautosize" ||
             low == "-dxdisplay.fullscreenmodeenable" ||
             low == "-dxdisplay.fullscreen" ||
             low == "-gamerender.fullscreen") ||
            (cfg.fixDriverAnimation && (low == "-ant.interpolateposes" || low == "-ant.forceposeupdate"));

        if (managedFlag) {
            if (i + 1 < argcOld && argvOld[i + 1] && argvOld[i + 1][0] != '-') {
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
        args.emplace_back("-DxDisplay.FullscreenModeEnable");
        args.emplace_back("0");
        args.emplace_back("-DxDisplay.Fullscreen");
        args.emplace_back("0");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("0");
    } else if (cfg.windowMode == WindowMode::Windowed) {
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("1");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("0");
        args.emplace_back("-DxDisplay.FullscreenModeEnable");
        args.emplace_back("0");
        args.emplace_back("-DxDisplay.Fullscreen");
        args.emplace_back("0");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("0");
    } else if (cfg.windowMode == WindowMode::Fullscreen) {
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("0");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("0");
        args.emplace_back("-DxDisplay.FullscreenModeEnable");
        args.emplace_back("1");
        args.emplace_back("-DxDisplay.Fullscreen");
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

    if (cfg.vsync == 0) {
        args.emplace_back("-DxDisplay.VSyncEnable");
        args.emplace_back("0");
        args.emplace_back("-Client.VsyncEnable");
        args.emplace_back("0");
    } else if (cfg.vsync == 1) {
        args.emplace_back("-DxDisplay.VSyncEnable");
        args.emplace_back("1");
        args.emplace_back("-Client.VsyncEnable");
        args.emplace_back("1");
    }

    if (cfg.fixDriverAnimation) {
        args.emplace_back("-Ant.InterpolatePoses");
        args.emplace_back("0");
        args.emplace_back("-Ant.ForcePoseUpdate");
        args.emplace_back("1");
    }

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
    args.emplace_back("768");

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

    log::Info("Applied ExecutionContext arguments (%zu tokens): %s", g_persistedArgStrings->size(), summary.c_str());
}

void FireEngineReadyInternal(const char* triggerSource) {
    std::call_once(g_engineReadyOnce, [triggerSource]() {
        g_engineReadyFired.store(true, std::memory_order_release);
        RestoreEarlyIatHooks();

        log::Info("Engine unpack barrier passed via %s; installing hooks.", triggerSource ? triggerSource : "unknown");

        if (mem::IsMemoryReadable(kExecutionContextMidAddr, 16)) {
            g_executionContextHook = safetyhook::create_mid(
                reinterpret_cast<void*>(kExecutionContextMidAddr),
                &OnExecutionContextCtor);
            if (g_executionContextHook) {
                log::Info("Installed ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            } else {
                log::Error("Failed to install ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            }
        } else {
            log::Error("ExecutionContext address 0x%llX is not readable", static_cast<unsigned long long>(kExecutionContextMidAddr));
        }

        if (g_onEngineReadyCallback) {
            g_onEngineReadyCallback();
        }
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
    if (g_engineReadyFired.load(std::memory_order_acquire)) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_iatHookLock);
    if (g_engineReadyFired.load(std::memory_order_acquire)) {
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
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
            return 0;
        }
        Sleep(5);
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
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
            const ULONGLONG graceMs = hasIatHooks ? 2500ULL : 500ULL;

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
    const auto* ciWorld  = reinterpret_cast<const fb::ClassInfo*>(kClassInfoWorldRenderSettings);
    const auto* ciGpps   = reinterpret_cast<const fb::ClassInfo*>(kClassInfoGlobalPostProcessSettings);
    const auto* ciVt     = reinterpret_cast<const fb::ClassInfo*>(kClassInfoVisualTerrainSettings);
    const auto* ciTs     = reinterpret_cast<const fb::ClassInfo*>(kClassInfoTerrainStreamingSettings);

    g_settingsMeta.offMaxVariableFps = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "MaxVariableFps", "Float32");
    g_settingsMeta.offMaxSimFps      = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "MaxSimFps", "Float32");
    g_settingsMeta.offForceSimRate   = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "ForceSimRate", "Uint32");
    if (g_settingsMeta.offMaxVariableFps != 0) {
        g_settingsMeta.ciGameTimeSettings = ciTime;
    }

    g_settingsMeta.offVisualFrameInterp = FindVerifiedFieldOffset(*cache, ciClient, "ClientSettings", "VisualFrameInterpolation", "Boolean");
    g_settingsMeta.offClientVsyncEnable = FindVerifiedFieldOffset(*cache, ciClient, "ClientSettings", "VsyncEnable", "Boolean");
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
        g_settingsMeta.ciWorldRenderSettings       = ciWorld;
        g_settingsMeta.offPostProcessAaMode        = FindVerifiedEnumOrInt32FieldOffset(*cache, ciWorld, "WorldRenderSettings", "PostProcessAntialiasingMode", "PostProcessAAMode", kFallbackOffWrPostProcessAaMode);
        g_settingsMeta.offRenderScaleResampleMode  = FindVerifiedEnumOrInt32FieldOffset(*cache, ciWorld, "WorldRenderSettings", "RenderScaleResampleMode", "ScaleResampleMode", kFallbackOffWrRenderScaleResampleMode);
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
}

bool PopulateSettingsMetadataSeh(const mem::ReadableRangeCache* cache) noexcept {
    __try {
        PopulateSettingsMetadataBody(cache);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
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

        log::Info(
            "SettingsManager reflection verified: GameTime=%p(MaxVarFps=+0x%zX,MaxSim=+0x%zX,ForceSim=+0x%zX), "
            "Client=%p(VFI=+0x%zX,Vsync=+0x%zX), Ant=%p(Interp=+0x%zX,Force=+0x%zX), "
            "Window=%p(Borders=+0x%zX,FsAuto=+0x%zX), DxDisplay=%p(W=+0x%zX,H=+0x%zX,FsMode=+0x%zX,Fs=+0x%zX,VSync=+0x%zX), "
            "GameRender=%p(ResScale=+0x%zX,Fs=+0x%zX,ForceVSync=+0x%zX), WorldRender=%p(AA=+0x%zX,ResampleMode=+0x%zX,ResampleEn=+0x%zX), "
            "GlobalPostProcess=%p(AOEn=+0x%zX,AOMethod=+0x%zX,HbaoHalf=+0x%zX), "
            "VisualTerrain=%p(SkipMip=+0x%zX,Atlas=+0x%zX/+0x%zX,Clod=+0x%zX,StreamInstBuf=+0x%zX,Wait=+0x%zX,PatchSlots=+0x%zX), "
            "TerrainStreaming=%p(FreeJobs=+0x%zX)",
            reinterpret_cast<const void*>(g_settingsMeta.ciGameTimeSettings),
            g_settingsMeta.offMaxVariableFps,
            g_settingsMeta.offMaxSimFps,
            g_settingsMeta.offForceSimRate,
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
            g_settingsMeta.offTsActiveFreeDataLoadJobCount);

        g_metadataValid.store(g_settingsMeta.ciGameTimeSettings != nullptr, std::memory_order_release);
    });
}

void* QuerySettingsContainerSeh(uintptr_t settingsMgr, const fb::ClassInfo* ci) noexcept {
    __try {
        auto getContainer = reinterpret_cast<FnGetContainer>(kAddrSettingsGetContainer);
        return getContainer(settingsMgr, ci);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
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

    const uint32_t curX = (g_settingsMeta.offVtAtlasSampleXFactor != 0)
        ? std::max<uint32_t>(2u, *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtAtlasSampleXFactor))
        : 2u;
    const uint32_t curY = (g_settingsMeta.offVtAtlasSampleYFactor != 0)
        ? std::max<uint32_t>(2u, *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offVtAtlasSampleYFactor))
        : 2u;
    const uint64_t scaledBuf = static_cast<uint64_t>(curX) * static_cast<uint64_t>(curY) * 262144ULL;
    const uint32_t minStreamInstBuf = static_cast<uint32_t>(std::clamp<uint64_t>(scaledBuf, 1048576ULL, 8388608ULL));
    clampMinU32(g_settingsMeta.offVtStreamableTexInstBufSize, minStreamInstBuf);

    clampMinU32(g_settingsMeta.offVtTextureRenderJobCount, 8u);
    clampMinU32(g_settingsMeta.offVtTextureRenderJobsPerFrameMax, 8u);
    clampMinU32(g_settingsMeta.offVtTextureCompressJobCount, 8u);
    clampMinU32(g_settingsMeta.offVtSlotReuseWaitCount, waitFrames);
    clampMinU32(g_settingsMeta.offVtPatchSlotCount, 768u);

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

void ApplySettingsToContainer(
    const fb::ClassInfo* typeInfo,
    void* rawContainer,
    bool forceDisplayRequery,
    bool enforceFullscreenFlags,
    bool* outRestoredResample = nullptr) {
    if (!typeInfo || !rawContainer) {
        return;
    }

    auto* bytes = static_cast<uint8_t*>(rawContainer);
    const Config cfg = Config::Get();

    if (typeInfo == g_settingsMeta.ciGameTimeSettings) {
        const HWND targetHwnd = reinterpret_cast<HWND>(g_targetWindowHwnd.load(std::memory_order_relaxed));
        const float desiredMaxFps = ResolveDesiredMaxVariableFps(cfg, targetHwnd, forceDisplayRequery);
        g_vtSlotWaitFrames.store(ComputeTerrainWaitFrames(cfg, desiredMaxFps), std::memory_order_relaxed);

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
                if (cfg.maxFps == 0) {
                    log::Info("SettingsManager: set GameTimeSettings.MaxVariableFps: %.2f -> Unlimited (%.0f)", prev, desiredMaxFps);
                } else {
                    log::Info("SettingsManager: set GameTimeSettings.MaxVariableFps: %.2f -> %.2f", prev, desiredMaxFps);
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
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciClientSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (!g_loggedClientSettingsBaseline) {
            const unsigned curVfi = (g_settingsMeta.offVisualFrameInterp != 0)
                                        ? *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offVisualFrameInterp)
                                        : 0u;
            const unsigned curVs = (g_settingsMeta.offClientVsyncEnable != 0)
                                       ? *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offClientVsyncEnable)
                                       : 0u;
            log::Info(
                "SettingsManager: live ClientSettings (VisualFrameInterpolation=%u, VsyncEnable=%u)",
                curVfi,
                curVs);
            g_loggedClientSettingsBaseline = true;
        }
        if (g_settingsMeta.offVisualFrameInterp != 0) {
            auto* vfiPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offVisualFrameInterp);
            if (*vfiPtr != 1) {
                *vfiPtr = 1;
                log::Info("SettingsManager: enabled ClientSettings.VisualFrameInterpolation=1");
            }
        }
        if (cfg.vsync != -1 && g_settingsMeta.offClientVsyncEnable != 0) {
            const uint8_t want = (cfg.vsync == 1) ? 1u : 0u;
            auto* vsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offClientVsyncEnable);
            if (*vsPtr != want) {
                *vsPtr = want;
                log::Info("SettingsManager: set ClientSettings.VsyncEnable=%u", static_cast<unsigned>(want));
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciAntSettings && cfg.fixDriverAnimation) {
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
        if (cfg.windowMode == WindowMode::Borderless || cfg.windowMode == WindowMode::Windowed) {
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
        } else if (cfg.windowMode == WindowMode::Fullscreen && enforceFullscreenFlags) {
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
        if (cfg.vsync != -1 && g_settingsMeta.offDxVsyncEnable != 0) {
            // Frostbite intentionally sets DxDisplaySettings.VSyncEnable=1 during loading screens so
            // the render thread yields on VBlank while streaming world bundles; only force VSync=0
            // during active gameplay or native single-player pause (or always when VSync=1 is explicitly requested).
            if (cfg.vsync == 1 || IsGameplaySimActive() || IsSimulationPaused()) {
                const uint8_t want = (cfg.vsync == 1) ? 1u : 0u;
                auto* vsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxVsyncEnable);
                if (*vsPtr != want) {
                    *vsPtr = want;
                    log::Info("SettingsManager: set DxDisplaySettings.VSyncEnable=%u", static_cast<unsigned>(want));
                }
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
            if (cfg.windowMode == WindowMode::Borderless || cfg.windowMode == WindowMode::Windowed) {
                auto* rfsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offRenderFullscreen);
                if (*rfsPtr != 0) {
                    *rfsPtr = 0;
                    log::Info("SettingsManager: set GameRenderSettings.Fullscreen=0");
                }
            } else if (cfg.windowMode == WindowMode::Fullscreen && enforceFullscreenFlags) {
                auto* rfsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offRenderFullscreen);
                if (*rfsPtr != 1u) {
                    *rfsPtr = 1u;
                    log::Info("SettingsManager: set GameRenderSettings.Fullscreen=1");
                }
            }
        }
        if (cfg.vsync == 0 && g_settingsMeta.offForceVsyncEnable != 0) {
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
                log::Info("SettingsManager: set WorldRenderSettings.PostProcessAntialiasingMode: %d -> %d", prevAa, desiredAa);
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
                // Ensure Lanczos (2) or LanczosFast (3) resampling is active when scaling internal 3D resolution.
                if (*modePtr != 2 && *modePtr != 3) {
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
        return;
    }

    if (typeInfo == g_settingsMeta.ciGlobalPostProcessSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offGppsDynamicAoEnable != 0 &&
            g_settingsMeta.offGppsDynamicAoMethod != 0 &&
            g_settingsMeta.offGppsHbaoHalfResEnable != 0) {
            const uint8_t aoEnable = *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offGppsDynamicAoEnable);
            const int32_t aoMethod = *reinterpret_cast<const int32_t*>(bytes + g_settingsMeta.offGppsDynamicAoMethod);
            auto* halfResPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offGppsHbaoHalfResEnable);
            if (cfg.hbaoFull) {
                // Only promote HBAO (DynamicAOEnable != 0 && DynamicAOMethod_HBAO == 1) to full-res HBAO.
                if (aoEnable != 0u && aoMethod == 1) {
                    if (*halfResPtr != 0u) {
                        *halfResPtr = 0u;
                        log::Info("SettingsManager: set GlobalPostProcessSettings.HbaoHalfResEnable=0 (HBAO Full)");
                    }
                    g_prevHbaoFullApplied = true;
                }
            } else if (g_prevHbaoFullApplied) {
                if (aoEnable != 0u && aoMethod == 1 && *halfResPtr != 1u) {
                    *halfResPtr = 1u;
                    log::Info("SettingsManager: restored GlobalPostProcessSettings.HbaoHalfResEnable=1 (HBAO)");
                }
                g_prevHbaoFullApplied = false;
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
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
    } __except (EXCEPTION_EXECUTE_HANDLER) {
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
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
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

    const fb::ClassInfo* const targets[] = {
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
    };

    uintptr_t syncedGameRenderAddr  = 0;
    uintptr_t syncedWorldRenderAddr = 0;
    bool restoredResample           = false;
    for (const fb::ClassInfo* ci : targets) {
        if (!ci) {
            continue;
        }
        void* container = QuerySettingsContainerSeh(settingsMgr, ci);
        const auto contAddr = reinterpret_cast<uintptr_t>(container);
        uintptr_t contVft = 0;
        if (ValidateSettingsContainerSeh(contAddr, ci->getSize(), contVft) &&
            mem::IsRangeWithin(contVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            ApplySettingsToContainer(ci, container, forceDisplayRequery, enforceFullscreenFlags, &restoredResample);
            if (ci == g_settingsMeta.ciGameRenderSettings) {
                syncedGameRenderAddr = contAddr;
            } else if (ci == g_settingsMeta.ciWorldRenderSettings) {
                syncedWorldRenderAddr = contAddr;
            }
        }
    }

    // Also synchronize *0x141A4A8E0 directly if GameRenderer holds a cached GameRenderSettings*
    // distinct from SettingsManager's container pointer.
    if (g_settingsMeta.ciGameRenderSettings != nullptr) {
        uintptr_t globalGrs = 0;
        __try {
            globalGrs = *reinterpret_cast<const uintptr_t*>(kGameRenderSettingsGlobalPtr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            globalGrs = 0;
        }
        if (globalGrs != 0 && globalGrs != syncedGameRenderAddr) {
            uintptr_t grsVft = 0;
            if (ValidateSettingsContainerSeh(globalGrs, g_settingsMeta.ciGameRenderSettings->getSize(), grsVft) &&
                mem::IsRangeWithin(grsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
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
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            globalWrs = 0;
        }
        if (globalWrs != 0 && globalWrs != syncedWorldRenderAddr) {
            uintptr_t wrsVft = 0;
            if (ValidateSettingsContainerSeh(globalWrs, g_settingsMeta.ciWorldRenderSettings->getSize(), wrsVft) &&
                mem::IsRangeWithin(wrsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
                    g_settingsMeta.ciWorldRenderSettings,
                    reinterpret_cast<void*>(globalWrs),
                    forceDisplayRequery,
                    enforceFullscreenFlags,
                    &restoredResample);
            }
        }
    }

    if (restoredResample) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        const float activeTemp = g_tempResolutionScaleOverride.load(std::memory_order_acquire);
        if (!std::isfinite(activeTemp) || activeTemp <= 0.0f) {
            g_pendingResampleRestore.store(false, std::memory_order_release);
            g_savedResampleValid = false;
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

    uintptr_t syncedGameRenderAddr  = 0;
    uintptr_t syncedWorldRenderAddr = 0;
    bool restoredResample           = false;
    const fb::ClassInfo* const targets[] = {
        g_settingsMeta.ciGameRenderSettings,
        g_settingsMeta.ciWorldRenderSettings,
    };
    for (const fb::ClassInfo* ci : targets) {
        if (!ci) {
            continue;
        }
        void* container = QuerySettingsContainerSeh(settingsMgr, ci);
        const auto contAddr = reinterpret_cast<uintptr_t>(container);
        uintptr_t contVft = 0;
        if (ValidateSettingsContainerSeh(contAddr, ci->getSize(), contVft) &&
            mem::IsRangeWithin(contVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            ApplySettingsToContainer(ci, container, false, false, &restoredResample);
            if (ci == g_settingsMeta.ciGameRenderSettings) {
                syncedGameRenderAddr = contAddr;
            } else if (ci == g_settingsMeta.ciWorldRenderSettings) {
                syncedWorldRenderAddr = contAddr;
            }
        }
    }

    if (g_settingsMeta.ciGameRenderSettings != nullptr) {
        uintptr_t globalGrs = 0;
        __try {
            globalGrs = *reinterpret_cast<const uintptr_t*>(kGameRenderSettingsGlobalPtr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            globalGrs = 0;
        }
        if (globalGrs != 0 && globalGrs != syncedGameRenderAddr) {
            uintptr_t grsVft = 0;
            if (ValidateSettingsContainerSeh(globalGrs, g_settingsMeta.ciGameRenderSettings->getSize(), grsVft) &&
                mem::IsRangeWithin(grsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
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
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            globalWrs = 0;
        }
        if (globalWrs != 0 && globalWrs != syncedWorldRenderAddr) {
            uintptr_t wrsVft = 0;
            if (ValidateSettingsContainerSeh(globalWrs, g_settingsMeta.ciWorldRenderSettings->getSize(), wrsVft) &&
                mem::IsRangeWithin(wrsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
                ApplySettingsToContainer(
                    g_settingsMeta.ciWorldRenderSettings,
                    reinterpret_cast<void*>(globalWrs),
                    false,
                    false,
                    &restoredResample);
            }
        }
    }

    if (restoredResample) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        const float activeTemp = g_tempResolutionScaleOverride.load(std::memory_order_acquire);
        if (!std::isfinite(activeTemp) || activeTemp <= 0.0f) {
            g_pendingResampleRestore.store(false, std::memory_order_release);
            g_savedResampleValid = false;
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
    }
}

// ============================================================================
// High-FPS VisualTerrain / TerrainTextureTree Hooks & Startup Popup Bypass
// ============================================================================

void OnTerrainVtRetire1(SafetyHookContext& ctx) {
    if (ctx.rbx < 0x10000ULL || ctx.rbx > 0x00007FFFFFFEFFFFULL) {
        return;
    }
    const uint32_t waitFrames = g_vtSlotWaitFrames.load(std::memory_order_relaxed);
    const uint32_t fc = *reinterpret_cast<const uint32_t*>(ctx.rbx + 0x178ULL);
    ctx.rsi = static_cast<uintptr_t>((fc > waitFrames) ? (fc - waitFrames) : 0u);
}

void OnTerrainVtRetire2(SafetyHookContext& ctx) {
    if (ctx.rdi < 0x10000ULL || ctx.rdi > 0x00007FFFFFFEFFFFULL) {
        return;
    }
    const uint32_t waitFrames = g_vtSlotWaitFrames.load(std::memory_order_relaxed);
    const uint32_t fc = *reinterpret_cast<const uint32_t*>(ctx.rdi + 0x178ULL);
    ctx.r13 = static_cast<uintptr_t>((fc > waitFrames) ? (fc - waitFrames) : 0u);
}

uint8_t* ReadVisualTerrainSourceSettingsSeh(uintptr_t visualTerrainAddr) noexcept {
    if (visualTerrainAddr < 0x10000ULL || visualTerrainAddr > 0x00007FFFFFFEFFFFULL) {
        return nullptr;
    }
    __try {
        auto* src = *reinterpret_cast<uint8_t* const*>(visualTerrainAddr + 0x18ULL);
        const auto srcAddr = reinterpret_cast<uintptr_t>(src);
        if (srcAddr < 0x10000ULL || srcAddr > 0x00007FFFFFFEFFFFULL) {
            return nullptr;
        }
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(srcAddr);
        if (!mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            return nullptr;
        }
        (void)*reinterpret_cast<const volatile uint8_t*>(srcAddr + 0xD0ULL);
        return src;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void OnVisualTerrainApplySettings(SafetyHookContext& ctx) {
    EnsureSettingsMetadataResolved();
    uint8_t* srcBytes = ReadVisualTerrainSourceSettingsSeh(ctx.rsi);
    if (!srcBytes) {
        return;
    }
    const uint32_t waitFrames = g_vtSlotWaitFrames.load(std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_settingsSyncLock);
    ClampVisualTerrainSettingsLocked(srcBytes, waitFrames, "VisualTerrain::applySettings");
    ReleaseSRWLockExclusive(&g_settingsSyncLock);
}

void InstallVisualTerrainHooks() {
    static constexpr uint8_t kExpectedRetire1Bytes[6] = {
        0x2B, 0xB3, 0x50, 0x02, 0x00, 0x00,
    };
    static constexpr uint8_t kExpectedRetire2Bytes[7] = {
        0x44, 0x2B, 0xAF, 0x50, 0x02, 0x00, 0x00,
    };
    static constexpr uint8_t kExpectedApplyCopyBytes[8] = {
        0x48, 0x8B, 0x56, 0x18, 0x48, 0x8B, 0x4E, 0x10,
    };

    if (mem::IsMemoryReadable(kAddrTerrainVtRetire1Insn, 24) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrTerrainVtRetire1Insn), kExpectedRetire1Bytes, sizeof(kExpectedRetire1Bytes)) == 0) {
        g_terrainVtRetire1Hook = safetyhook::create_mid(
            reinterpret_cast<void*>(kAddrTerrainVtRetire1Hook),
            &OnTerrainVtRetire1);
    } else {
        log::Warn("VisualTerrainFix: signature mismatch at 0x%llX; skipping retire1 hook.",
                  static_cast<unsigned long long>(kAddrTerrainVtRetire1Insn));
    }

    if (mem::IsMemoryReadable(kAddrTerrainVtRetire2Insn, 24) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrTerrainVtRetire2Insn), kExpectedRetire2Bytes, sizeof(kExpectedRetire2Bytes)) == 0) {
        g_terrainVtRetire2Hook = safetyhook::create_mid(
            reinterpret_cast<void*>(kAddrTerrainVtRetire2Hook),
            &OnTerrainVtRetire2);
    } else {
        log::Warn("VisualTerrainFix: signature mismatch at 0x%llX; skipping retire2 hook.",
                  static_cast<unsigned long long>(kAddrTerrainVtRetire2Insn));
    }

    if (mem::IsMemoryReadable(kAddrVisualTerrainApplyCopy, 24) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrVisualTerrainApplyCopy), kExpectedApplyCopyBytes, sizeof(kExpectedApplyCopyBytes)) == 0) {
        g_visualTerrainApplyHook = safetyhook::create_mid(
            reinterpret_cast<void*>(kAddrVisualTerrainApplyCopy),
            &OnVisualTerrainApplySettings);
    } else {
        log::Warn("VisualTerrainFix: signature mismatch at 0x%llX; skipping applySettings hook.",
                  static_cast<unsigned long long>(kAddrVisualTerrainApplyCopy));
    }

    log::Info(
        "VisualTerrainFix: hooks armed (Retire1=%d @ 0x%llX, Retire2=%d @ 0x%llX, ApplySettings=%d @ 0x%llX, initialWaitFrames=%u).",
        g_terrainVtRetire1Hook ? 1 : 0,
        static_cast<unsigned long long>(kAddrTerrainVtRetire1Hook),
        g_terrainVtRetire2Hook ? 1 : 0,
        static_cast<unsigned long long>(kAddrTerrainVtRetire2Hook),
        g_visualTerrainApplyHook ? 1 : 0,
        static_cast<unsigned long long>(kAddrVisualTerrainApplyCopy),
        g_vtSlotWaitFrames.load(std::memory_order_relaxed));
}

void __fastcall Hooked_ClientPresenceEntityEvent(void* self, const EntityEventView* ev) {
    if (self != nullptr && ev != nullptr && ev->eventId == kEventIdBootSignIn && Config::Get().skipServerShutdownPopups) {
        auto getOnlineMgr = reinterpret_cast<FnGetOnlineManager>(kAddrGetOnlineManager);
        auto onSkipSignIn = reinterpret_cast<FnOnlineManagerOnSkipSignIn>(kAddrOnlineManagerOnSkipSignIn);
        auto fireEvent    = reinterpret_cast<FnEntityFireEvent>(kAddrEntityFireEvent);

        if (void* mgr = getOnlineMgr()) {
            onSkipSignIn(mgr);
        }

        // ClientPresenceEntity layout verified @ 0x14085CC4A..0x14085CC55:
        //   +0x20 = EntityBus* m_entityBus
        //   +0x28 = const PresenceEntityData* m_data
        const auto selfAddr = reinterpret_cast<uintptr_t>(self);
        void* entityBus     = *reinterpret_cast<void* const*>(selfAddr + 0x20ULL);
        const void* data    = *reinterpret_cast<const void* const*>(selfAddr + 0x28ULL);
        fireEvent(self, entityBus, data, kEventIdSignInSucceeded);

        log::Info("StartupFlow: skipped dead Blaze server sign-in (00090005 / shutdown popups bypassed -> Offline Singleplayer).");
        return;
    }

    if (g_origClientPresenceEvent) {
        g_origClientPresenceEvent(self, ev);
    }
}

void InstallStartupPopupBypassHook() {
    if (!Config::Get().skipServerShutdownPopups) {
        log::Info("StartupFlow: SkipServerShutdownPopups=0; keeping stock Blaze startup sign-in flow.");
        return;
    }

    // Native SkipSignIn block inside ClientPresenceEntity::event @ 0x14085CC2A..0x14085CC5A (48 bytes):
    //   41 81 F8 10 8B 8A 01 | 0F 85 A3 03 00 00 | E8 F4 5E FE FF | 48 8B C8 | E8 6C 7A FF FF |
    //   41 B9 52 34 B3 A9    | 4C 8B 46 28       | 48 8B 56 20    | 48 8B CE | E8 F6 38 9E FF
    static constexpr uint8_t kExpectedSkipBlockBytes[48] = {
        0x41, 0x81, 0xF8, 0x10, 0x8B, 0x8A, 0x01,
        0x0F, 0x85, 0xA3, 0x03, 0x00, 0x00,
        0xE8, 0xF4, 0x5E, 0xFE, 0xFF,
        0x48, 0x8B, 0xC8,
        0xE8, 0x6C, 0x7A, 0xFF, 0xFF,
        0x41, 0xB9, 0x52, 0x34, 0xB3, 0xA9,
        0x4C, 0x8B, 0x46, 0x28,
        0x48, 0x8B, 0x56, 0x20,
        0x48, 0x8B, 0xCE,
        0xE8, 0xF6, 0x38, 0x9E, 0xFF,
    };

    if (!mem::IsMemoryReadable(kVtableClientPresence, 0x30) ||
        !mem::IsMemoryReadable(kAddrClientPresenceSkipBlock, sizeof(kExpectedSkipBlockBytes))) {
        log::Warn("StartupFlow: ClientPresenceEntity vtable or SkipSignIn code page is not readable; skipping hook.");
        return;
    }

    const uintptr_t curSlot0 = *reinterpret_cast<const uintptr_t*>(kVtableClientPresence);
    const uintptr_t curSlot5 = *reinterpret_cast<const uintptr_t*>(kVtableSlotClientPresenceEvent);
    if (curSlot0 != kExpectedClientPresenceGetType || curSlot5 != kExpectedClientPresenceEvent) {
        log::Warn(
            "StartupFlow: ClientPresenceEntity vtable mismatch (slot[0]=0x%llX, slot[5]=0x%llX); skipping hook.",
            static_cast<unsigned long long>(curSlot0),
            static_cast<unsigned long long>(curSlot5));
        return;
    }

    if (std::memcmp(
            reinterpret_cast<const void*>(kAddrClientPresenceSkipBlock),
            kExpectedSkipBlockBytes,
            sizeof(kExpectedSkipBlockBytes)) != 0) {
        log::Warn(
            "StartupFlow: native SkipSignIn signature mismatch at 0x%llX; skipping hook.",
            static_cast<unsigned long long>(kAddrClientPresenceSkipBlock));
        return;
    }

    g_origClientPresenceEvent = *reinterpret_cast<const FnEntityEvent*>(kVtableSlotClientPresenceEvent);
    void* orig = nullptr;
    if (mem::PatchVtableSlot(
            kVtableSlotClientPresenceEvent,
            reinterpret_cast<void*>(&Hooked_ClientPresenceEntityEvent),
            &orig)) {
        if (orig) {
            g_origClientPresenceEvent = reinterpret_cast<FnEntityEvent>(orig);
        }
        log::Info(
            "StartupFlow: installed ClientPresenceEntity::event startup popup bypass at vtable slot 0x%llX.",
            static_cast<unsigned long long>(kVtableSlotClientPresenceEvent));
    } else {
        g_origClientPresenceEvent = nullptr;
        log::Error(
            "StartupFlow: failed to patch ClientPresenceEntity vtable slot 0x%llX.",
            static_cast<unsigned long long>(kVtableSlotClientPresenceEvent));
    }
}

// ============================================================================
// Hot Pursuit Launcher ([LB] Accept) Cop-Spawner Launch-Abort Fix
// ============================================================================
// Note on ServerHotPursuitRacerGameModeLauncherEntity::onLaunchMsg (0x140B658B0):
// Erasing the player from m_forwardPromptPlayers (+0x290, sentinel +0x298) at 0x140B65968..0x140B659A7
// BEFORE the server-side canShowPrompt re-check (0x140B659D0) is intentional HUD protocol tracking:
// the client already closed its local prompt when sending LaunchMsg (msg 8, 0x1409B8AF0), so if
// 0x140B659D0 transiently fails and returns early in WaitingForParticipants, clearing +0x298 allows
// WaitingForParticipants::update (0x140B6C180..0x140B6C223) to re-send ShowStartPrompt (msg 2) on the
// next tick rather than leaving a stationary player permanently promptless.

bool VerifyPdataFunctionBounds(uintptr_t expectedBegin, uintptr_t expectedEnd) noexcept {
    DWORD64 imageBase = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(
        static_cast<DWORD64>(expectedBegin),
        &imageBase,
        nullptr);
    if (!rf || imageBase != kExeScanStart) {
        return false;
    }
    return (imageBase + static_cast<uintptr_t>(rf->BeginAddress)) == expectedBegin &&
           (imageBase + static_cast<uintptr_t>(rf->EndAddress)) == expectedEnd;
}

uintptr_t ResolveActiveHotPursuitLauncherFromSpawnerSeh(
    uintptr_t spawnerAddr,
    uintptr_t& outSpawnerCurState) noexcept {
    outSpawnerCurState = 0;
    if (spawnerAddr < 0x10000ULL || spawnerAddr > 0x00007FFFFFFEFFFFULL) {
        return 0;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(spawnerAddr) != kVtableCopSpawner) {
            return 0;
        }
        const uintptr_t listBegin = *reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x320ULL);
        const uintptr_t listEnd   = *reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x328ULL);
        if (listBegin < 0x10000ULL || listEnd < listBegin ||
            ((listEnd - listBegin) % sizeof(uintptr_t)) != 0 ||
            (listEnd - listBegin) > (64ULL * sizeof(uintptr_t))) {
            return 0;
        }

        auto getCurState = reinterpret_cast<FnStateMachineGetCurrent>(kAddrStateMachineGetCurrent);
        for (uintptr_t cur = listBegin; cur < listEnd; cur += sizeof(uintptr_t)) {
            const uintptr_t listener = *reinterpret_cast<const uintptr_t*>(cur);
            if (listener < (0x10000ULL + 0x770ULL) || listener > 0x00007FFFFFFEFFFFULL) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(listener) != kVtableHpSpawnerListener) {
                continue;
            }
            const uintptr_t hpAddr = listener - 0x770ULL;
            if (*reinterpret_cast<const uintptr_t*>(hpAddr) != kVtableHpLauncher) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(hpAddr + 0x778ULL) != spawnerAddr) {
                continue;
            }

            // Probe entity layouts before invoking state-machine getters.
            (void)*reinterpret_cast<const volatile uint8_t*>(spawnerAddr + 0x6D0ULL);
            (void)*reinterpret_cast<const volatile uint8_t*>(hpAddr + 0x780ULL);

            // HP launcher is actively awaiting cop-spawner readiness iff its state machine (+0x380)
            // is in m_waitingForAiSpawnState (+0x438) or m_waitingForAiAliveState (+0x4D8).
            const uintptr_t hpState = getCurState(hpAddr + 0x380ULL);
            if (hpState != (hpAddr + 0x438ULL) && hpState != (hpAddr + 0x4D8ULL)) {
                continue;
            }

            outSpawnerCurState = getCurState(spawnerAddr + 0x430ULL);
            return hpAddr;
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outSpawnerCurState = 0;
        return 0;
    }
}

uintptr_t ReadSpawnerFromAiListenerSeh(uintptr_t listenerAddr, uintptr_t expectedVtable) noexcept {
    if (listenerAddr < 0x10000ULL || listenerAddr > 0x00007FFFFFFEFFFFULL) {
        return 0;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(listenerAddr) != expectedVtable) {
            return 0;
        }
        // Verified @ 0x140B279F2 (`mov rcx, [r13 + 0x10]`) & across all 16 live HP launchers:
        // [listener + 0x10] holds the linked ServerRaceGameModeImmediateLauncherEntity*.
        return *reinterpret_cast<const uintptr_t*>(listenerAddr + 0x10ULL);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void CaptureSpawnerFallbackStartPosSeh(uintptr_t spawnerAddr) noexcept {
    if (spawnerAddr < 0x10000ULL || spawnerAddr > 0x00007FFFFFFEFFFFULL) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(spawnerAddr) != kVtableCopSpawner) {
            return;
        }
        // Verified @ 0x140B7CB75 (`movdqa xmmword ptr [rcx + 0x420], xmm0`):
        // [spawner + 0x420] stores the launching player's world position captured in 0x140B68D4A.
        const auto* pos = reinterpret_cast<const float*>(spawnerAddr + 0x420ULL);
        for (int i = 0; i < 3; ++i) {
            const float v = pos[i];
            g_lastHpFallbackStartPos[i] = std::isfinite(v) ? v : 0.0f;
        }
        g_lastHpFallbackStartPos[3] = 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool SanitizeRaceGameModeCentroidSeh(uintptr_t raceGmAddr) noexcept {
    if (raceGmAddr < 0x10000ULL || raceGmAddr > 0x00007FFFFFFEFFFFULL) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(raceGmAddr) != kVtableRaceGameMode) {
            return false;
        }
        // Verified @ 0x140B84CBC..0x140B84CC7 (`divps xmm6, xmm1; movdqa [r14 + 0x640], xmm6`):
        // if 0 initial participants were passed to initFromLaunchInfo (0x140B84AA0), 0.0f / 0.0f
        // writes -NaN into +0x640, which is serialized raw via writeVec3 (0x140168380 @ 0x140B8687F).
        auto* centroid = reinterpret_cast<float*>(raceGmAddr + 0x640ULL);
        if (!std::isfinite(centroid[0]) || !std::isfinite(centroid[1]) || !std::isfinite(centroid[2])) {
            centroid[0] = g_lastHpFallbackStartPos[0];
            centroid[1] = g_lastHpFallbackStartPos[1];
            centroid[2] = g_lastHpFallbackStartPos[2];
            centroid[3] = 0.0f;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ApplySpawnerFreeRoamWaitOverrideSeh(uintptr_t spawnerAddr, bool& outSpawnedEmpty) noexcept {
    outSpawnedEmpty = false;
    __try {
        // Allow WaitingForAiAliveState::update (0x140B7A551: cmp byte ptr [rsi+0x405], 0) to
        // advance after the 3.0s spawn window even if Heat-4 pursuit aggroed spawned AI cops
        // out of FreeRoam (player+0x4F8), avoiding the 15.0s stall/abort @ 0x140B7A488.
        *reinterpret_cast<uint8_t*>(spawnerAddr + 0x405ULL) = 1u;

        // m_spawnedAiPlayers RB-tree sentinel is at +0x2F8 and begin node is at +0x300
        // (verified @ 0x140B7A499: mov rbx, [rsi+0x300]; lea rbp, [rsi+0x2f8]; cmp rbx, rbp).
        const bool empty = (*reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x300ULL) ==
                            (spawnerAddr + 0x2F8ULL));
        if (empty) {
            // Fast-forward the 3.0s minimum wait when 0 new AI vehicles were spawned (full Heat-4 AI budget).
            double& minReadyTime = *reinterpret_cast<double*>(spawnerAddr + 0x3F0ULL);
            minReadyTime -= 3.0;
        }
        outSpawnedEmpty = empty;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool AdvanceSpawnerToCountdownSeh(void* spawner, uintptr_t spawnerAddr) noexcept {
    __try {
        const uintptr_t worldAddr = *reinterpret_cast<const uintptr_t*>(spawnerAddr + 0x1C0ULL);
        if (worldAddr < 0x10000ULL || worldAddr > 0x00007FFFFFFEFFFFULL) {
            return false;
        }
        auto getWorldSimTime     = reinterpret_cast<FnGetWorldSimTime>(kAddrGetWorldSimTime);
        auto startCountdownTimer = reinterpret_cast<FnSpawnerStartCountdown>(kAddrSpawnerStartCountdownTimer);
        auto transitionState     = reinterpret_cast<FnStateMachineTransition>(kAddrStateMachineTransition);

        double nowSeconds = 0.0;
        getWorldSimTime(worldAddr, &nowSeconds);
        uint64_t nowBits = 0;
        std::memcpy(&nowBits, &nowSeconds, sizeof(nowBits));

        // Exact sequence from 0x140B7A55A..0x140B7A575 (fb::Time passed in RDX):
        startCountdownTimer(spawner, nowBits);
        transitionState(spawnerAddr + 0x430ULL, spawnerAddr + 0x628ULL);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall Hooked_SpawnerOnAiSpawnSucceeded(void* spawner, void* spawnedAiVec) {
    if (g_origSpawnerOnAiSpawnSucceeded) {
        g_origSpawnerOnAiSpawnSucceeded(spawner, spawnedAiVec);
    }

    const auto spawnerAddr = reinterpret_cast<uintptr_t>(spawner);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0) {
        bool spawnedEmpty = false;
        if (ApplySpawnerFreeRoamWaitOverrideSeh(spawnerAddr, spawnedEmpty)) {
            log::Info(
                "HotPursuitFix: armed FreeRoam-independent AI wait on spawner 0x%llX for HP launcher 0x%llX (spawnedAiEmpty=%d).",
                static_cast<unsigned long long>(spawnerAddr),
                static_cast<unsigned long long>(hpAddr),
                spawnedEmpty ? 1 : 0);
        }
    }
}

void __fastcall Hooked_SpawnerOnAiSpawnFailed(void* spawner) {
    const auto spawnerAddr = reinterpret_cast<uintptr_t>(spawner);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);

    if (hpAddr != 0 && g_origSpawnerOnAiSpawnSucceeded != nullptr) {
        // Gate A (async fallback): AI spawn manager (0x140B58790) rejected spawn in WaitingForAiSpawnState (+0x4E8)
        // due to full Heat-4 ambient cop AI budget -> promote cleanly via empty-vector onAiSpawnSucceeded
        // so HP transitions WaitingForAiSpawn (+0x438) -> WaitingForAiAlive (+0x4D8) -> Countdown (+0x578).
        if (spawnerState == (spawnerAddr + 0x4E8ULL)) {
            uintptr_t emptyAiVec[4] = {0, 0, 0, 0};
            g_origSpawnerOnAiSpawnSucceeded(spawner, emptyAiVec);
            bool spawnedEmpty = false;
            ApplySpawnerFreeRoamWaitOverrideSeh(spawnerAddr, spawnedEmpty);
            log::Info(
                "HotPursuitFix: bypassed AI-budget spawn failure in WaitingForAiSpawnState (HP=0x%llX, spawner=0x%llX).",
                static_cast<unsigned long long>(hpAddr),
                static_cast<unsigned long long>(spawnerAddr));
            return;
        }

        // Gate B fallback: WaitingForAiAliveState (+0x588) 15.0s timeout @ 0x140B7A488 -> advance to Countdown (+0x628).
        if (spawnerState == (spawnerAddr + 0x588ULL) && AdvanceSpawnerToCountdownSeh(spawner, spawnerAddr)) {
            log::Info(
                "HotPursuitFix: advanced spawner 0x%llX past WaitingForAiAlive timeout for HP launcher 0x%llX.",
                static_cast<unsigned long long>(spawnerAddr),
                static_cast<unsigned long long>(hpAddr));
            return;
        }
    }

    if (g_origSpawnerOnAiSpawnFailed) {
        g_origSpawnerOnAiSpawnFailed(spawner);
    }
}

bool __fastcall Hooked_AiWaypointRacerCanSpawn(void* listener, void* pendingPlayersSet, void* leaderPlayer) {
    const bool ok = g_origAiWaypointRacerCanSpawn
                        ? g_origAiWaypointRacerCanSpawn(listener, pendingPlayersSet, leaderPlayer)
                        : true;
    if (ok) {
        return true;
    }

    const uintptr_t spawnerAddr = ReadSpawnerFromAiListenerSeh(
        reinterpret_cast<uintptr_t>(listener),
        kVtableAiWaypointRacerListener);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0 && spawnerState == (spawnerAddr + 0x4E8ULL)) {
        log::Info(
            "HotPursuitFix: overrode singleplayer AI-racer pre-check veto under full AI budget (HP=0x%llX, spawner=0x%llX).",
            static_cast<unsigned long long>(hpAddr),
            static_cast<unsigned long long>(spawnerAddr));
        return true;
    }
    return false;
}

bool __fastcall Hooked_AiHpCopCanSpawn(void* listener, void* pendingPlayersSet, void* leaderPlayer) {
    const bool ok = g_origAiHpCopCanSpawn
                        ? g_origAiHpCopCanSpawn(listener, pendingPlayersSet, leaderPlayer)
                        : true;
    if (ok) {
        return true;
    }

    const uintptr_t spawnerAddr = ReadSpawnerFromAiListenerSeh(
        reinterpret_cast<uintptr_t>(listener),
        kVtableAiHpCopListener);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0 && spawnerState == (spawnerAddr + 0x4E8ULL)) {
        log::Info(
            "HotPursuitFix: overrode HP AI-cop pre-check veto under full AI budget (HP=0x%llX, spawner=0x%llX).",
            static_cast<unsigned long long>(hpAddr),
            static_cast<unsigned long long>(spawnerAddr));
        return true;
    }
    return false;
}

bool __fastcall Hooked_AiWaypointRacerDoSpawn(void* listener, void* pendingPlayersSet, void* leaderPlayer) {
    const bool ok = g_origAiWaypointRacerDoSpawn
                        ? g_origAiWaypointRacerDoSpawn(listener, pendingPlayersSet, leaderPlayer)
                        : true;
    if (ok) {
        return true;
    }

    const uintptr_t spawnerAddr = ReadSpawnerFromAiListenerSeh(
        reinterpret_cast<uintptr_t>(listener),
        kVtableAiWaypointRacerListener);
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(spawnerAddr, spawnerState);
    if (hpAddr != 0 && spawnerState == (spawnerAddr + 0x4E8ULL) && g_origSpawnerOnAiSpawnSucceeded != nullptr) {
        // Mirror Frostbite's multiplayer 0-AI-slot path @ 0x140B27978..0x140B27A03 so 0x140B7CB30
        // creates [spawner+0x3B0] and returns true to 0x140B7A735, registering the human Racer in
        // spawner->m_pendingPlayers (+0x2C0 @ 0x140B7A7A9) instead of launching with 0 participants!
        uintptr_t emptyAiVec[4] = {0, 0, 0, 0};
        Hooked_SpawnerOnAiSpawnSucceeded(reinterpret_cast<void*>(spawnerAddr), emptyAiVec);
        log::Info(
            "HotPursuitFix: promoted synchronous 0-slot AI-racer spawn to solo HP launch (HP=0x%llX, spawner=0x%llX).",
            static_cast<unsigned long long>(hpAddr),
            static_cast<unsigned long long>(spawnerAddr));
        return true;
    }
    return false;
}

void __fastcall Hooked_RaceGameModeInitFromLaunchInfo(void* raceGameMode, void* launchInfo) {
    if (g_origRaceGameModeInit) {
        g_origRaceGameModeInit(raceGameMode, launchInfo);
    }
    if (SanitizeRaceGameModeCentroidSeh(reinterpret_cast<uintptr_t>(raceGameMode))) {
        log::Warn(
            "HotPursuitFix: sanitized non-finite start centroid on ServerRaceGameModeEntity 0x%llX.",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(raceGameMode)));
    }
}

void OnHpSpawnerEmptyCopList(SafetyHookContext& ctx) {
    uintptr_t spawnerState = 0;
    const uintptr_t hpAddr = ResolveActiveHotPursuitLauncherFromSpawnerSeh(ctx.r13, spawnerState);
    if (hpAddr == 0) {
        return;
    }

    // Gate C: 0 participants in 0x140B7D080 @ 0x140B7DE12. Capture [spawner+0x420] for centroid fallback
    // and redirect to 0x140B7DE21 (registers ebx=1 & r13=spawner match 0x140B7DE10: jne 0x140B7DE21).
    CaptureSpawnerFallbackStartPosSeh(ctx.r13);
    ctx.rip = kAddrSpawnerCreateCopGameMode;
    log::Info(
        "HotPursuitFix: proceeding with Hot Pursuit launch (HP=0x%llX, spawner=0x%llX) with 0 initial AI participants; ambient pursuit & LateJoin active.",
        static_cast<unsigned long long>(hpAddr),
        static_cast<unsigned long long>(ctx.r13));
}

void InstallHotPursuitLauncherFixHook() {
    if (!mem::IsMainExecutableRivalsX64()) {
        log::Warn("HotPursuitFix: host executable is not NFS14.exe v1.4.0.0 x64; skipping hook.");
        return;
    }

    if (!VerifyPdataFunctionBounds(kAddrSpawnerOnAiSpawnSucceeded, kAddrSpawnerOnAiSpawnSucceededEnd) ||
        !VerifyPdataFunctionBounds(kAddrSpawnerOnAiSpawnFailed, kAddrSpawnerOnAiSpawnFailedEnd) ||
        !VerifyPdataFunctionBounds(kAddrSpawnerWaitingForAiAlive, kAddrSpawnerWaitingForAiAliveEnd) ||
        !VerifyPdataFunctionBounds(kAddrSpawnerLaunchGameMode, kAddrSpawnerLaunchGameModeEnd) ||
        !VerifyPdataFunctionBounds(kAddrAiRacerCanSpawn, kAddrAiRacerCanSpawnPdataEnd) ||
        !VerifyPdataFunctionBounds(kAddrAiRacerDoSpawn, kAddrAiRacerDoSpawnEnd) ||
        !VerifyPdataFunctionBounds(kAddrAiHpCopCanSpawn, kAddrAiHpCopCanSpawnPdataEnd) ||
        !VerifyPdataFunctionBounds(kAddrRaceGameModeInit, kAddrRaceGameModeInitEnd)) {
        log::Warn("HotPursuitFix: .pdata RUNTIME_FUNCTION bounds mismatch on spawner/listener methods; skipping hook.");
        return;
    }

    // 37-byte verified code window @ 0x140B7DE08..0x140B7DE2D inside spawner::launchGameMode (0x140B7D080):
    //   0x140B7DE08: 48 8B 45 98             mov rax, qword ptr [rbp - 0x68]
    //   0x140B7DE0C: 48 39 45 90             cmp qword ptr [rbp - 0x70], rax
    //   0x140B7DE10: 75 0F                   jne 0x140B7DE21
    //   0x140B7DE12: 49 8B 45 00             mov rax, qword ptr [r13]
    //   0x140B7DE16: 49 8B CD (or 4C 89 E9)  mov rcx, r13
    //   0x140B7DE19: FF 90 10 01 00 00       call qword ptr [rax + 0x110]
    //   0x140B7DE1F: EB 61                   jmp 0x140B7DE82
    //   0x140B7DE21: 49 8D 8D C0 03 00 00    lea rcx, [r13 + 0x3C0]
    //   0x140B7DE28: E8 53 15 5F FF          call 0x14016F380
    static constexpr uint8_t kExpectedEmptyCopPrefix[14] = {
        0x48, 0x8B, 0x45, 0x98,
        0x48, 0x39, 0x45, 0x90,
        0x75, 0x0F,
        0x49, 0x8B, 0x45, 0x00,
    };
    static constexpr uint8_t kExpectedMovRcxR13Msvc[3] = {0x49, 0x8B, 0xCD};
    static constexpr uint8_t kExpectedMovRcxR13Alt[3]  = {0x4C, 0x89, 0xE9};
    static constexpr uint8_t kExpectedEmptyCopSuffix[20] = {
        0xFF, 0x90, 0x10, 0x01, 0x00, 0x00,
        0xEB, 0x61,
        0x49, 0x8D, 0x8D, 0xC0, 0x03, 0x00, 0x00,
        0xE8, 0x53, 0x15, 0x5F, 0xFF,
    };

    // Verified singleplayer AI-slot veto & RaceGameMode centroid signatures:
    //   0x140B1E3C7: cmp esi, 1; mov rsi, [rsp+0x70]; jne +4; test eax, eax; je +2; mov al, 1
    //   0x140B27918: cmp esi, 1; jne +0x5B; test eax, eax; jne +0x57
    //   0x140B84CBC: divps xmm6, xmm1; movdqa xmmword ptr [r14 + 0x640], xmm6
    static constexpr uintptr_t kAddrAiRacerCanSpawnCheck = 0x140B1E3C7ULL;
    static constexpr uint8_t kExpectedAiRacerCanSpawnCheck[16] = {
        0x83, 0xFE, 0x01,
        0x48, 0x8B, 0x74, 0x24, 0x70,
        0x75, 0x04,
        0x85, 0xC0,
        0x74, 0x02,
        0xB0, 0x01,
    };
    static constexpr uintptr_t kAddrAiRacerDoSpawnCheck = 0x140B27918ULL;
    static constexpr uint8_t kExpectedAiRacerDoSpawnCheck[9] = {
        0x83, 0xFE, 0x01,
        0x75, 0x5B,
        0x85, 0xC0,
        0x75, 0x57,
    };
    static constexpr uintptr_t kAddrRaceCentroidStore = 0x140B84CBCULL;
    static constexpr uint8_t kExpectedRaceCentroidStore[12] = {
        0x0F, 0x5E, 0xF1,
        0x66, 0x41, 0x0F, 0x7F, 0xB6, 0x40, 0x06, 0x00, 0x00,
    };

    if (!mem::IsMemoryReadable(kVtableHpLauncher, 0x130) ||
        !mem::IsMemoryReadable(kVtableHpSpawnerListener, 0x40) ||
        !mem::IsMemoryReadable(kVtableCopSpawner, 0x128) ||
        !mem::IsMemoryReadable(kVtableAiWaypointRacerListener, 0x10) ||
        !mem::IsMemoryReadable(kVtableAiHpCopListener, 0x10) ||
        !mem::IsMemoryReadable(kVtableRaceGameMode, 0x208) ||
        !mem::IsMemoryReadable(kAddrSpawnerEmptyCopWindow, 37) ||
        !mem::IsMemoryReadable(kAddrAiRacerCanSpawnCheck, sizeof(kExpectedAiRacerCanSpawnCheck)) ||
        !mem::IsMemoryReadable(kAddrAiRacerDoSpawnCheck, sizeof(kExpectedAiRacerDoSpawnCheck)) ||
        !mem::IsMemoryReadable(kAddrRaceCentroidStore, sizeof(kExpectedRaceCentroidStore))) {
        log::Warn("HotPursuitFix: vtable or code window is not readable; skipping hook.");
        return;
    }

    if (*reinterpret_cast<const uintptr_t*>(kVtableHpLauncher) != kExpectedHpGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpOnLaunchMsg) != kExpectedHpOnLaunchMsg ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpEnterWaitingForAiSpawn) != kExpectedHpEnterWaitingForAiSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableHpSpawnerListener) != kExpectedHpListenerApprove ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpListenerAbort) != kExpectedHpListenerAbort ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotHpListenerAiReady) != kExpectedHpListenerAiReady ||
        *reinterpret_cast<const uintptr_t*>(kVtableCopSpawner) != kExpectedCopSpawnerGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotSpawnerOnAiSpawnFailed) != kAddrSpawnerOnAiSpawnFailed ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotSpawnerOnAiSpawnSucceeded) != kAddrSpawnerOnAiSpawnSucceeded ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiRacerCanSpawn) != kAddrAiRacerCanSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiRacerDoSpawn) != kAddrAiRacerDoSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiHpCopCanSpawn) != kAddrAiHpCopCanSpawn ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotAiHpCopDoSpawn) != kExpectedHpListenerApprove ||
        *reinterpret_cast<const uintptr_t*>(kVtableRaceGameMode) != kExpectedRaceGameModeGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotRaceGameModeInit) != kAddrRaceGameModeInit) {
        log::Warn("HotPursuitFix: Hot Pursuit launcher, spawner, listener, or game-mode vtable signature mismatch; skipping hook.");
        return;
    }

    const auto* windowBytes = reinterpret_cast<const uint8_t*>(kAddrSpawnerEmptyCopWindow);
    const bool movRcxR13Match =
        (std::memcmp(windowBytes + 14, kExpectedMovRcxR13Msvc, sizeof(kExpectedMovRcxR13Msvc)) == 0) ||
        (std::memcmp(windowBytes + 14, kExpectedMovRcxR13Alt, sizeof(kExpectedMovRcxR13Alt)) == 0);
    if (std::memcmp(windowBytes, kExpectedEmptyCopPrefix, sizeof(kExpectedEmptyCopPrefix)) != 0 ||
        !movRcxR13Match ||
        std::memcmp(windowBytes + 17, kExpectedEmptyCopSuffix, sizeof(kExpectedEmptyCopSuffix)) != 0 ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrAiRacerCanSpawnCheck),
            kExpectedAiRacerCanSpawnCheck,
            sizeof(kExpectedAiRacerCanSpawnCheck)) != 0 ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrAiRacerDoSpawnCheck),
            kExpectedAiRacerDoSpawnCheck,
            sizeof(kExpectedAiRacerDoSpawnCheck)) != 0 ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRaceCentroidStore),
            kExpectedRaceCentroidStore,
            sizeof(kExpectedRaceCentroidStore)) != 0) {
        log::Warn("HotPursuitFix: target instruction signature mismatch; skipping hook.");
        return;
    }

    g_hpSpawnerEmptyCopHook = safetyhook::create_mid(
        reinterpret_cast<void*>(kAddrSpawnerEmptyCopMidHook),
        &OnHpSpawnerEmptyCopList);
    if (!g_hpSpawnerEmptyCopHook) {
        log::Error(
            "HotPursuitFix: failed to arm MidHook at 0x%llX; skipping vtable hooks.",
            static_cast<unsigned long long>(kAddrSpawnerEmptyCopMidHook));
        return;
    }

    struct VtablePatchSpec {
        uintptr_t slotAddr;
        void*     detour;
        void**    origOut;
    };
    void* origSpawnOk   = *reinterpret_cast<void* const*>(kVtableSlotSpawnerOnAiSpawnSucceeded);
    void* origSpawnFail = *reinterpret_cast<void* const*>(kVtableSlotSpawnerOnAiSpawnFailed);
    void* origRacerCan  = *reinterpret_cast<void* const*>(kVtableSlotAiRacerCanSpawn);
    void* origRacerDo   = *reinterpret_cast<void* const*>(kVtableSlotAiRacerDoSpawn);
    void* origHpCopCan  = *reinterpret_cast<void* const*>(kVtableSlotAiHpCopCanSpawn);
    void* origRaceInit  = *reinterpret_cast<void* const*>(kVtableSlotRaceGameModeInit);

    g_origSpawnerOnAiSpawnSucceeded = reinterpret_cast<FnSpawnerOnAiSpawnSucceeded>(origSpawnOk);
    g_origSpawnerOnAiSpawnFailed    = reinterpret_cast<FnSpawnerOnAiSpawnFailed>(origSpawnFail);
    g_origAiWaypointRacerCanSpawn   = reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerCan);
    g_origAiWaypointRacerDoSpawn    = reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerDo);
    g_origAiHpCopCanSpawn           = reinterpret_cast<FnSpawnerListenerSpawnHook>(origHpCopCan);
    g_origRaceGameModeInit          = reinterpret_cast<FnRaceGameModeInit>(origRaceInit);

    const VtablePatchSpec specs[6] = {
        {kVtableSlotSpawnerOnAiSpawnSucceeded, reinterpret_cast<void*>(&Hooked_SpawnerOnAiSpawnSucceeded),     &origSpawnOk},
        {kVtableSlotSpawnerOnAiSpawnFailed,    reinterpret_cast<void*>(&Hooked_SpawnerOnAiSpawnFailed),        &origSpawnFail},
        {kVtableSlotAiRacerCanSpawn,           reinterpret_cast<void*>(&Hooked_AiWaypointRacerCanSpawn),       &origRacerCan},
        {kVtableSlotAiRacerDoSpawn,            reinterpret_cast<void*>(&Hooked_AiWaypointRacerDoSpawn),        &origRacerDo},
        {kVtableSlotAiHpCopCanSpawn,           reinterpret_cast<void*>(&Hooked_AiHpCopCanSpawn),               &origHpCopCan},
        {kVtableSlotRaceGameModeInit,          reinterpret_cast<void*>(&Hooked_RaceGameModeInitFromLaunchInfo), &origRaceInit},
    };

    size_t patchedCount = 0;
    for (; patchedCount < 6; ++patchedCount) {
        if (!mem::PatchVtableSlot(specs[patchedCount].slotAddr, specs[patchedCount].detour, specs[patchedCount].origOut)) {
            log::Error(
                "HotPursuitFix: failed to patch vtable slot 0x%llX; rolling back.",
                static_cast<unsigned long long>(specs[patchedCount].slotAddr));
            while (patchedCount > 0) {
                --patchedCount;
                mem::PatchVtableSlot(specs[patchedCount].slotAddr, *specs[patchedCount].origOut, nullptr);
            }
            g_origSpawnerOnAiSpawnSucceeded = nullptr;
            g_origSpawnerOnAiSpawnFailed    = nullptr;
            g_origAiWaypointRacerCanSpawn   = nullptr;
            g_origAiWaypointRacerDoSpawn    = nullptr;
            g_origAiHpCopCanSpawn           = nullptr;
            g_origRaceGameModeInit          = nullptr;
            g_hpSpawnerEmptyCopHook->reset();
            return;
        }
    }

    g_origSpawnerOnAiSpawnSucceeded = reinterpret_cast<FnSpawnerOnAiSpawnSucceeded>(origSpawnOk);
    g_origSpawnerOnAiSpawnFailed    = reinterpret_cast<FnSpawnerOnAiSpawnFailed>(origSpawnFail);
    g_origAiWaypointRacerCanSpawn   = reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerCan);
    g_origAiWaypointRacerDoSpawn    = reinterpret_cast<FnSpawnerListenerSpawnHook>(origRacerDo);
    g_origAiHpCopCanSpawn           = reinterpret_cast<FnSpawnerListenerSpawnHook>(origHpCopCan);
    g_origRaceGameModeInit          = reinterpret_cast<FnRaceGameModeInit>(origRaceInit);

    log::Info(
        "HotPursuitFix: armed Hot Pursuit launcher hooks (vtSpawnOk=0x%llX, vtSpawnFail=0x%llX, vtRacerAi=0x%llX/0x%llX, vtCopAi=0x%llX, vtRaceInit=0x%llX, emptyCopMid=0x%llX -> 0x%llX).",
        static_cast<unsigned long long>(kVtableSlotSpawnerOnAiSpawnSucceeded),
        static_cast<unsigned long long>(kVtableSlotSpawnerOnAiSpawnFailed),
        static_cast<unsigned long long>(kVtableSlotAiRacerCanSpawn),
        static_cast<unsigned long long>(kVtableSlotAiRacerDoSpawn),
        static_cast<unsigned long long>(kVtableSlotAiHpCopCanSpawn),
        static_cast<unsigned long long>(kVtableSlotRaceGameModeInit),
        static_cast<unsigned long long>(kAddrSpawnerEmptyCopMidHook),
        static_cast<unsigned long long>(kAddrSpawnerCreateCopGameMode));
}

bool __fastcall Hooked_LuaOptionSetFlush(void* self) {
    const bool flushed = g_origLuaOptionSetFlush ? g_origLuaOptionSetFlush(self) : false;
    SyncFrostbiteSettings(false, true);
    return flushed;
}

void __fastcall Hooked_SettingsManagerApply(void* settingsMgr) {
    if (g_origSettingsManagerApply) {
        g_origSettingsManagerApply(settingsMgr);
    }
    SyncFrostbiteSettings(false, true);
}

void __fastcall Hooked_ConsoleFlushCommands() {
    if (g_origConsoleFlushCommands) {
        g_origConsoleFlushCommands();
    }
    SyncFrostbiteSettings(false, true);
}

void InstallLuaOptionSetFlushHooks() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    const MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        log::Warn("SettingsSync: MH_Initialize unavailable (%d); skipping LuaOptionSetManager flush hooks.",
                  static_cast<int>(mhInit));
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
                             void** origOut,
                             const char* label) -> bool {
        if (!VerifyPdataFunctionBounds(beginAddr, endAddr) ||
            !mem::IsMemoryReadable(beginAddr, sizeof(expectedSig)) ||
            std::memcmp(reinterpret_cast<const void*>(beginAddr), expectedSig, sizeof(expectedSig)) != 0) {
            log::Warn("SettingsSync: .pdata or prologue mismatch on %s (0x%llX); skipping hook.",
                      label,
                      static_cast<unsigned long long>(beginAddr));
            return false;
        }
        if (MH_CreateHook(reinterpret_cast<LPVOID>(beginAddr), detour, origOut) != MH_OK ||
            MH_EnableHook(reinterpret_cast<LPVOID>(beginAddr)) != MH_OK) {
            log::Warn("SettingsSync: failed to hook %s at 0x%llX.",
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
        reinterpret_cast<void**>(&g_origLuaOptionSetFlush),
        "LuaOptionSetManager::flush");

    const bool okSmApply = tryHookChecked(
        kAddrSettingsManagerApply,
        kAddrSettingsManagerApplyEnd,
        kSigSettingsManagerApply,
        reinterpret_cast<void*>(&Hooked_SettingsManagerApply),
        reinterpret_cast<void**>(&g_origSettingsManagerApply),
        "SettingsManager::apply");

    const bool okConsoleFlush = tryHookChecked(
        kAddrConsoleFlushCommands,
        kAddrConsoleFlushCommandsEnd,
        kSigConsoleFlushCommands,
        reinterpret_cast<void*>(&Hooked_ConsoleFlushCommands),
        reinterpret_cast<void**>(&g_origConsoleFlushCommands),
        "Console::flushQueuedCommands");

    log::Info(
        "SettingsSync: armed zero-flicker Lua/CVar flush hooks (LuaFlush=%d @ 0x%llX, SettingsApply=%d @ 0x%llX, ConsoleFlush=%d @ 0x%llX).",
        okLuaFlush ? 1 : 0,
        static_cast<unsigned long long>(kAddrLuaOptionSetFlush),
        okSmApply ? 1 : 0,
        static_cast<unsigned long long>(kAddrSettingsManagerApply),
        okConsoleFlush ? 1 : 0,
        static_cast<unsigned long long>(kAddrConsoleFlushCommands));
}

void SyncRacingFeaturesOverlayViewportSeh(void* racingFeatures, void* renderCtx) noexcept {
    const auto rfAddr  = reinterpret_cast<uintptr_t>(racingFeatures);
    const auto ctxAddr = reinterpret_cast<uintptr_t>(renderCtx);
    if (rfAddr < 0x10000ULL || rfAddr > 0x00007FFFFFFEFFFFULL ||
        ctxAddr < 0x10000ULL || ctxAddr > 0x00007FFFFFFEFFFFULL) {
        return;
    }

    __try {
        // Verify IRenderContext vtable in .rdata (Dx11RenderContext @ 0x1414E51B0, vt[+0x38] = 0x140666DF0 getViewport,
        // same virtual call WorldRenderer::drawDecalVolumes uses @ 0x1406D91A0).
        const uintptr_t ctxVft = *reinterpret_cast<const uintptr_t*>(ctxAddr);
        if (!mem::IsRangeWithin(ctxVft, 0x40ULL, kRdataStart, kRdataEnd)) {
            return;
        }
        const uintptr_t fnGetVpAddr = *reinterpret_cast<const uintptr_t*>(ctxVft + 0x38ULL);
        if (!mem::IsRangeWithin(fnGetVpAddr, 1ULL, kExeScanStart, kRdataStart)) {
            return;
        }

        const FrostbiteShaderViewport* activeVp =
            reinterpret_cast<FnRenderContextGetViewport>(fnGetVpAddr)(renderCtx);
        const auto vpAddr = reinterpret_cast<uintptr_t>(activeVp);
        if (vpAddr < 0x10000ULL || vpAddr > 0x00007FFFFFFEFFFFULL ||
            activeVp->width == 0 || activeVp->height == 0) {
            return;
        }

        // Keep [RacingFeatures+0x40] untouched for G-Buffer decalRibbon (0x1406A3B4E), and synchronize
        // [RacingFeatures+0x50] to the unscaled output viewport bound on renderCtx ([wrView+0x329D0]) so
        // RSSetViewports (0x14060A25F) matches the bound output RenderTarget & cb2[1] screenSize (0x140609A90)
        // across all ResolutionScale steps (50%..150%).
        auto* overlayVp = reinterpret_cast<FrostbiteShaderViewport*>(rfAddr + 0x50ULL);
        if (std::memcmp(overlayVp, activeVp, sizeof(FrostbiteShaderViewport)) != 0) {
            std::memcpy(overlayVp, activeVp, sizeof(FrostbiteShaderViewport));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

struct SavedArOverlayJitter {
    bool  modified;
    float x;
    float y;
};

struct alignas(16) ArDepthResampleCb {
    float   invOutSize[2];    // (1.0f / W_out, 1.0f / H_out)
    float   srcSize[2];       // (float(W_int), float(H_int))
    float   uvJitterDelta[2]; // (-savedJitter.x, +savedJitter.y)
    int32_t maxSrcTexel[2];   // (int(W_int) - 1, int(H_int) - 1)
};
static_assert(sizeof(ArDepthResampleCb) == 32, "Wrong ArDepthResampleCb size!");

struct ArDepthResampleTargets {
    ID3D11DeviceContext*      d3dCtx;
    ID3D11DepthStencilView*   outDsv;
    ID3D11ShaderResourceView* srcSrv;
};

struct ArDepthResampleResources {
    ID3D11VertexShader*      vs;
    ID3D11PixelShader*       ps;
    ID3D11Buffer*            cb;
    ID3D11DepthStencilState* dsState;
    ID3D11RasterizerState*   rsState;
};

// Dynamically resolved D3DCompile signature (zero static d3dcompiler link dependency):
using FnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const void* pDefines,
    void* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

constexpr const char kArDepthResampleVsHlsl[] = R"HLSL(
float4 main(uint vid : SV_VertexID) : SV_Position {
    float2 uv = float2((vid << 1) & 2, vid & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)HLSL";

constexpr const char kArDepthResamplePsHlsl[] = R"HLSL(
cbuffer ArDepthResampleCb : register(b0) {
    float2 invOutSize;
    float2 srcSize;
    float2 uvJitterDelta;
    int2   maxSrcTexel;
};
Texture2D<float> srcDepthTex : register(t0);
float main(float4 pos : SV_Position) : SV_Depth {
    float2 uv = pos.xy * invOutSize + uvJitterDelta;
    int2 tc = clamp(int2(uv * srcSize), int2(0, 0), maxSrcTexel);
    return srcDepthTex.Load(int3(tc, 0));
}
)HLSL";

SRWLOCK                  g_arDepthD3dLock = SRWLOCK_INIT;
ID3D11Device*            g_arDepthDevice      = nullptr;
ID3D11VertexShader*      g_arDepthVs          = nullptr;
ID3D11PixelShader*       g_arDepthPs          = nullptr;
ID3D11Buffer*            g_arDepthCb          = nullptr;
ID3D11DepthStencilState* g_arDepthDsState     = nullptr;
ID3D11RasterizerState*   g_arDepthRsState     = nullptr;
bool                     g_arDepthInitFailed  = false;
HMODULE                  g_arDepthCompilerMod = nullptr;
std::atomic<uint32_t>    g_activeArOverlayHookCalls{0};
std::atomic<bool>        g_shuttingDownEngineSettings{false};
std::atomic<bool>        g_loggedFirstArDepthResample{false};

struct ActiveArOverlayHookGuard {
    ActiveArOverlayHookGuard() noexcept {
        g_activeArOverlayHookCalls.fetch_add(1U, std::memory_order_acq_rel);
    }
    ~ActiveArOverlayHookGuard() noexcept {
        g_activeArOverlayHookCalls.fetch_sub(1U, std::memory_order_release);
    }
    ActiveArOverlayHookGuard(const ActiveArOverlayHookGuard&) = delete;
    ActiveArOverlayHookGuard& operator=(const ActiveArOverlayHookGuard&) = delete;
};

constexpr bool IsPlausibleUserPtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

bool HasAnyVisibleArOverlaysSeh(void* racingFeatures, uint32_t viewIndex) noexcept {
    if (viewIndex >= 2U) {
        return true; // Safe fallback for unexpected view index
    }
    const auto rfAddr = reinterpret_cast<uintptr_t>(racingFeatures);
    if (!IsPlausibleUserPtr(rfAddr)) {
        return true;
    }

    __try {
        const uintptr_t viewBase = rfAddr + static_cast<uintptr_t>(viewIndex) * kRacingFeaturesViewStride;
        static constexpr uintptr_t kVectorOffsets[4] = {
            kOffRfJumpArcsBegin,
            kOffRfJunctionSignsBegin,
            kOffRfJunctionFloorsBegin,
            kOffRfStartRegionsBegin,
        };
        for (const uintptr_t off : kVectorOffsets) {
            const uintptr_t vecBegin = *reinterpret_cast<const uintptr_t*>(viewBase + off);
            const uintptr_t vecEnd   = *reinterpret_cast<const uintptr_t*>(viewBase + off + sizeof(uintptr_t));
            if (vecBegin != vecEnd) {
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true; // Safe fallback on SEH fault
    }
}

bool ExtractArDepthResampleTargetsSeh(
    void* renderCtx,
    void* depthTexture,
    ArDepthResampleTargets* outTargets) noexcept {
    outTargets->d3dCtx = nullptr;
    outTargets->outDsv = nullptr;
    outTargets->srcSrv = nullptr;

    const auto ctxAddr = reinterpret_cast<uintptr_t>(renderCtx);
    const auto texAddr = reinterpret_cast<uintptr_t>(depthTexture);
    if (!IsPlausibleUserPtr(ctxAddr) || !IsPlausibleUserPtr(texAddr)) {
        return false;
    }

    __try {
        const uintptr_t ctxVft = *reinterpret_cast<const uintptr_t*>(ctxAddr);
        if (!mem::IsRangeWithin(ctxVft, 0x40ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffRenderCtxD3dContext);
        const uintptr_t outRtAddr = *reinterpret_cast<const uintptr_t*>(ctxAddr + kOffRenderCtxActiveRt);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) || !IsPlausibleUserPtr(outRtAddr)) {
            return false;
        }

        const uintptr_t outRtVft = *reinterpret_cast<const uintptr_t*>(outRtAddr);
        if (!mem::IsRangeWithin(outRtVft, 0x30ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* outDsv = *reinterpret_cast<ID3D11DepthStencilView* const*>(outRtAddr + kOffRenderTargetDsv);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outDsv))) {
            return false;
        }

        const uintptr_t texVft = *reinterpret_cast<const uintptr_t*>(texAddr);
        if (!mem::IsRangeWithin(texVft, 0x30ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* srcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(texAddr + kOffDx11TextureSrv);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcSrv))) {
            return false;
        }

        outTargets->d3dCtx = d3dCtx;
        outTargets->outDsv = outDsv;
        outTargets->srcSrv = srcSrv;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outTargets->d3dCtx = nullptr;
        outTargets->outDsv = nullptr;
        outTargets->srcSrv = nullptr;
        return false;
    }
}

void ReleaseArDepthResourcesLocked() noexcept {
    if (g_arDepthRsState) {
        g_arDepthRsState->Release();
        g_arDepthRsState = nullptr;
    }
    if (g_arDepthDsState) {
        g_arDepthDsState->Release();
        g_arDepthDsState = nullptr;
    }
    if (g_arDepthCb) {
        g_arDepthCb->Release();
        g_arDepthCb = nullptr;
    }
    if (g_arDepthPs) {
        g_arDepthPs->Release();
        g_arDepthPs = nullptr;
    }
    if (g_arDepthVs) {
        g_arDepthVs->Release();
        g_arDepthVs = nullptr;
    }
    g_arDepthDevice = nullptr;
}

ID3DBlob* CompileArDepthShader(
    FnD3DCompile fnCompile,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* target) noexcept {
    ID3DBlob* bytecode = nullptr;
    ID3DBlob* errors   = nullptr;
    // D3DCOMPILE_OPTIMIZATION_LEVEL3 = (1 << 15)
    const HRESULT hr = fnCompile(
        source,
        sourceLen,
        sourceName,
        nullptr,
        nullptr,
        "main",
        target,
        (1U << 15),
        0,
        &bytecode,
        &errors);
    if (FAILED(hr) || !bytecode) {
        const char* errText = (errors && errors->GetBufferPointer())
                                  ? static_cast<const char*>(errors->GetBufferPointer())
                                  : "(no compiler message)";
        log::Error(
            "ResolutionScaleFix: HLSL compile failed for %s (%s, hr=0x%08lX): %s",
            sourceName,
            target,
            static_cast<unsigned long>(hr),
            errText);
        if (errors) {
            errors->Release();
        }
        if (bytecode) {
            bytecode->Release();
        }
        return nullptr;
    }
    if (errors) {
        errors->Release();
    }
    return bytecode;
}

bool EnsureArDepthResourcesLocked(ID3D11Device* device) noexcept {
    if (!device || g_shuttingDownEngineSettings.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_arDepthDevice == device &&
        g_arDepthVs && g_arDepthPs && g_arDepthCb && g_arDepthDsState && g_arDepthRsState) {
        return true;
    }
    if (g_arDepthInitFailed && g_arDepthDevice == device) {
        return false;
    }

    ReleaseArDepthResourcesLocked();
    g_arDepthDevice     = device;
    g_arDepthInitFailed = false;

    if (!g_arDepthCompilerMod) {
        g_arDepthCompilerMod = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!g_arDepthCompilerMod) {
            g_arDepthCompilerMod = LoadLibraryExW(
                L"d3dcompiler_47.dll",
                nullptr,
                LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (!g_arDepthCompilerMod) {
            g_arDepthCompilerMod = LoadLibraryW(L"d3dcompiler_47.dll");
        }
        if (!g_arDepthCompilerMod) {
            log::Error("ResolutionScaleFix: failed to load d3dcompiler_47.dll (err=%lu).", GetLastError());
            g_arDepthInitFailed = true;
            return false;
        }
    }

    const auto fnCompile = reinterpret_cast<FnD3DCompile>(
        GetProcAddress(g_arDepthCompilerMod, "D3DCompile"));
    if (!fnCompile) {
        log::Error("ResolutionScaleFix: D3DCompile export not found in d3dcompiler_47.dll.");
        g_arDepthInitFailed = true;
        return false;
    }

    ID3DBlob* vsBlob = CompileArDepthShader(
        fnCompile,
        kArDepthResampleVsHlsl,
        sizeof(kArDepthResampleVsHlsl) - 1,
        "ArDepthResampleVS.hlsl",
        "vs_5_0");
    if (!vsBlob) {
        g_arDepthInitFailed = true;
        return false;
    }

    const HRESULT hrVs = device->CreateVertexShader(
        vsBlob->GetBufferPointer(),
        vsBlob->GetBufferSize(),
        nullptr,
        &g_arDepthVs);
    vsBlob->Release();
    if (FAILED(hrVs) || !g_arDepthVs) {
        log::Error("ResolutionScaleFix: CreateVertexShader failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrVs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    ID3DBlob* psBlob = CompileArDepthShader(
        fnCompile,
        kArDepthResamplePsHlsl,
        sizeof(kArDepthResamplePsHlsl) - 1,
        "ArDepthResamplePS.hlsl",
        "ps_5_0");
    if (!psBlob) {
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    const HRESULT hrPs = device->CreatePixelShader(
        psBlob->GetBufferPointer(),
        psBlob->GetBufferSize(),
        nullptr,
        &g_arDepthPs);
    psBlob->Release();
    if (FAILED(hrPs) || !g_arDepthPs) {
        log::Error("ResolutionScaleFix: CreatePixelShader failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrPs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth      = sizeof(ArDepthResampleCb);
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    const HRESULT hrCb = device->CreateBuffer(&cbDesc, nullptr, &g_arDepthCb);
    if (FAILED(hrCb) || !g_arDepthCb) {
        log::Error("ResolutionScaleFix: CreateBuffer(cb0) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrCb));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable      = TRUE;
    dsDesc.DepthWriteMask   = D3D11_DEPTH_WRITE_MASK_ALL;
    dsDesc.DepthFunc        = D3D11_COMPARISON_ALWAYS;
    dsDesc.StencilEnable    = FALSE;
    dsDesc.StencilReadMask  = D3D11_DEFAULT_STENCIL_READ_MASK;
    dsDesc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;

    const HRESULT hrDs = device->CreateDepthStencilState(&dsDesc, &g_arDepthDsState);
    if (FAILED(hrDs) || !g_arDepthDsState) {
        log::Error("ResolutionScaleFix: CreateDepthStencilState failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrDs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode              = D3D11_FILL_SOLID;
    rsDesc.CullMode              = D3D11_CULL_NONE;
    rsDesc.FrontCounterClockwise = FALSE;
    rsDesc.DepthBias             = 0;
    rsDesc.DepthBiasClamp        = 0.0f;
    rsDesc.SlopeScaledDepthBias  = 0.0f;
    rsDesc.DepthClipEnable       = TRUE;
    rsDesc.ScissorEnable         = FALSE;
    rsDesc.MultisampleEnable     = FALSE;
    rsDesc.AntialiasedLineEnable = FALSE;

    const HRESULT hrRs = device->CreateRasterizerState(&rsDesc, &g_arDepthRsState);
    if (FAILED(hrRs) || !g_arDepthRsState) {
        log::Error("ResolutionScaleFix: CreateRasterizerState failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrRs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    log::Info("ResolutionScaleFix: compiled on-demand de-jittered AR SV_Depth resample shaders (vs_5_0 + ps_5_0).");
    return true;
}

bool AcquireArDepthResampleResources(ID3D11Device* device, ArDepthResampleResources* outRes) noexcept {
    *outRes = ArDepthResampleResources{};
    AcquireSRWLockExclusive(&g_arDepthD3dLock);
    const bool ok = EnsureArDepthResourcesLocked(device);
    if (ok) {
        outRes->vs      = g_arDepthVs;
        outRes->ps      = g_arDepthPs;
        outRes->cb      = g_arDepthCb;
        outRes->dsState = g_arDepthDsState;
        outRes->rsState = g_arDepthRsState;
        outRes->vs->AddRef();
        outRes->ps->AddRef();
        outRes->cb->AddRef();
        outRes->dsState->AddRef();
        outRes->rsState->AddRef();
    }
    ReleaseSRWLockExclusive(&g_arDepthD3dLock);
    return ok;
}

void ReleaseArDepthResampleResources(ArDepthResampleResources* res) noexcept {
    if (res->rsState) {
        res->rsState->Release();
        res->rsState = nullptr;
    }
    if (res->dsState) {
        res->dsState->Release();
        res->dsState = nullptr;
    }
    if (res->cb) {
        res->cb->Release();
        res->cb = nullptr;
    }
    if (res->ps) {
        res->ps->Release();
        res->ps = nullptr;
    }
    if (res->vs) {
        res->vs->Release();
        res->vs = nullptr;
    }
}

void ResampleArDepthBuffer(
    void* renderCtx,
    void* depthTexture,
    const SavedArOverlayJitter& savedJitter,
    bool allowSameSizeJitterResample) noexcept {
    if (g_shuttingDownEngineSettings.load(std::memory_order_acquire)) {
        return;
    }

    ArDepthResampleTargets targets{};
    if (!ExtractArDepthResampleTargetsSeh(renderCtx, depthTexture, &targets)) {
        return;
    }

    ID3D11Resource* dstRes = nullptr;
    ID3D11Resource* srcRes = nullptr;
    targets.outDsv->GetResource(&dstRes);
    targets.srcSrv->GetResource(&srcRes);

    // Early-out if either resource is missing or aliased (zero simultaneous SRV+DSV hazard;
    // also handles ResolutionScale == 100% with ReadOnlyDepthEnable != 0).
    if (!dstRes || !srcRes || dstRes == srcRes) {
        if (dstRes) dstRes->Release();
        if (srcRes) srcRes->Release();
        return;
    }

    ID3D11Texture2D* dstTex = nullptr;
    ID3D11Texture2D* srcTex = nullptr;
    const HRESULT hrDstQi = dstRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&dstTex));
    const HRESULT hrSrcQi = srcRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&srcTex));
    dstRes->Release();
    srcRes->Release();

    if (FAILED(hrDstQi) || FAILED(hrSrcQi) || !dstTex || !srcTex) {
        if (dstTex) dstTex->Release();
        if (srcTex) srcTex->Release();
        return;
    }

    D3D11_TEXTURE2D_DESC dstDesc{};
    D3D11_TEXTURE2D_DESC srcDesc{};
    dstTex->GetDesc(&dstDesc);
    srcTex->GetDesc(&srcDesc);
    dstTex->Release();
    srcTex->Release();

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    targets.outDsv->GetDesc(&dsvDesc);

    const uint32_t dstW = dstDesc.Width;
    const uint32_t dstH = dstDesc.Height;
    const uint32_t srcW = srcDesc.Width;
    const uint32_t srcH = srcDesc.Height;

    if (dstW == 0U || dstH == 0U || srcW == 0U || srcH == 0U ||
        srcDesc.SampleDesc.Count != 1U || dstDesc.SampleDesc.Count != 1U ||
        (dsvDesc.Flags & D3D11_DSV_READ_ONLY_DEPTH) != 0U ||
        (srcW == dstW && srcH == dstH && (!allowSameSizeJitterResample || !savedJitter.modified))) {
        return;
    }

    ID3D11DeviceContext* d3dCtx = targets.d3dCtx;
    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        return;
    }

    ArDepthResampleResources res{};
    const bool ready = AcquireArDepthResampleResources(d3dDev, &res);
    d3dDev->Release();
    if (!ready) {
        return;
    }

    // Upload cb0 before touching any D3D11 pipeline state so a failed Map leaves context untouched.
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3dCtx->Map(res.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        ReleaseArDepthResampleResources(&res);
        return;
    }
    ArDepthResampleCb cbData{};
    cbData.invOutSize[0]    = 1.0f / static_cast<float>(dstW);
    cbData.invOutSize[1]    = 1.0f / static_cast<float>(dstH);
    cbData.srcSize[0]       = static_cast<float>(srcW);
    cbData.srcSize[1]       = static_cast<float>(srcH);
    cbData.uvJitterDelta[0] = savedJitter.modified ? -savedJitter.x : 0.0f;
    cbData.uvJitterDelta[1] = savedJitter.modified ? +savedJitter.y : 0.0f;
    cbData.maxSrcTexel[0]   = static_cast<int32_t>(srcW) - 1;
    cbData.maxSrcTexel[1]   = static_cast<int32_t>(srcH) - 1;
    std::memcpy(mapped.pData, &cbData, sizeof(cbData));
    d3dCtx->Unmap(res.cb, 0);

    // Save all D3D11 pipeline state touched by the fullscreen SV_Depth pass.
    ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDsv = nullptr;
    d3dCtx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);

    ID3D11DepthStencilState* prevDs = nullptr;
    UINT prevStencilRef = 0U;
    d3dCtx->OMGetDepthStencilState(&prevDs, &prevStencilRef);

    ID3D11RasterizerState* prevRs = nullptr;
    d3dCtx->RSGetState(&prevRs);

    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT prevVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    d3dCtx->RSGetViewports(&numVps, prevVps);

    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    d3dCtx->IAGetPrimitiveTopology(&prevTopo);

    ID3D11InputLayout* prevIl = nullptr;
    d3dCtx->IAGetInputLayout(&prevIl);

    constexpr UINT kMaxClassInstances = 256U;
    ID3D11VertexShader*   prevVs       = nullptr;
    ID3D11PixelShader*    prevPs       = nullptr;
    ID3D11GeometryShader* prevGs       = nullptr;
    ID3D11HullShader*     prevHs       = nullptr;
    ID3D11DomainShader*   prevDsShader = nullptr;

    ID3D11ClassInstance* prevVsInst[kMaxClassInstances]{};
    ID3D11ClassInstance* prevPsInst[kMaxClassInstances]{};
    ID3D11ClassInstance* prevGsInst[kMaxClassInstances]{};
    ID3D11ClassInstance* prevHsInst[kMaxClassInstances]{};
    ID3D11ClassInstance* prevDsInst[kMaxClassInstances]{};

    UINT prevVsInstCount = kMaxClassInstances;
    UINT prevPsInstCount = kMaxClassInstances;
    UINT prevGsInstCount = kMaxClassInstances;
    UINT prevHsInstCount = kMaxClassInstances;
    UINT prevDsInstCount = kMaxClassInstances;

    d3dCtx->VSGetShader(&prevVs, prevVsInst, &prevVsInstCount);
    d3dCtx->PSGetShader(&prevPs, prevPsInst, &prevPsInstCount);
    d3dCtx->GSGetShader(&prevGs, prevGsInst, &prevGsInstCount);
    d3dCtx->HSGetShader(&prevHs, prevHsInst, &prevHsInstCount);
    d3dCtx->DSGetShader(&prevDsShader, prevDsInst, &prevDsInstCount);

    ID3D11ShaderResourceView* prevPsSrv0 = nullptr;
    d3dCtx->PSGetShaderResources(0, 1, &prevPsSrv0);

    ID3D11Buffer* prevPsCb0 = nullptr;
    d3dCtx->PSGetConstantBuffers(0, 1, &prevPsCb0);

    // Bind outDsv BEFORE binding srcSrv to t0 (and clear t0 first) to avoid any transient SRV/DSV hazard.
    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->PSSetShaderResources(0, 1, &nullSrv);
    d3dCtx->OMSetRenderTargets(0, nullptr, targets.outDsv);
    d3dCtx->OMSetDepthStencilState(res.dsState, 0U);
    d3dCtx->RSSetState(res.rsState);

    const D3D11_VIEWPORT dstFullVp = {
        0.0f,
        0.0f,
        static_cast<float>(dstW),
        static_cast<float>(dstH),
        0.0f,
        1.0f,
    };
    d3dCtx->RSSetViewports(1, &dstFullVp);
    d3dCtx->IASetInputLayout(nullptr);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx->VSSetShader(res.vs, nullptr, 0);
    d3dCtx->PSSetShader(res.ps, nullptr, 0);
    d3dCtx->GSSetShader(nullptr, nullptr, 0);
    d3dCtx->HSSetShader(nullptr, nullptr, 0);
    d3dCtx->DSSetShader(nullptr, nullptr, 0);
    d3dCtx->PSSetConstantBuffers(0, 1, &res.cb);
    d3dCtx->PSSetShaderResources(0, 1, &targets.srcSrv);

    d3dCtx->Draw(3, 0);

    // Unbind srcSrv from t0 FIRST before restoring OM render targets / DSV, then restore all state bit-for-bit.
    d3dCtx->PSSetShaderResources(0, 1, &nullSrv);
    d3dCtx->PSSetConstantBuffers(0, 1, &prevPsCb0);
    d3dCtx->VSSetShader(prevVs, prevVsInstCount > 0U ? prevVsInst : nullptr, prevVsInstCount);
    d3dCtx->PSSetShader(prevPs, prevPsInstCount > 0U ? prevPsInst : nullptr, prevPsInstCount);
    d3dCtx->GSSetShader(prevGs, prevGsInstCount > 0U ? prevGsInst : nullptr, prevGsInstCount);
    d3dCtx->HSSetShader(prevHs, prevHsInstCount > 0U ? prevHsInst : nullptr, prevHsInstCount);
    d3dCtx->DSSetShader(prevDsShader, prevDsInstCount > 0U ? prevDsInst : nullptr, prevDsInstCount);
    d3dCtx->IASetInputLayout(prevIl);
    d3dCtx->IASetPrimitiveTopology(prevTopo);
    d3dCtx->RSSetState(prevRs);
    d3dCtx->RSSetViewports(numVps, numVps > 0U ? prevVps : nullptr);
    d3dCtx->OMSetDepthStencilState(prevDs, prevStencilRef);
    d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
    d3dCtx->PSSetShaderResources(0, 1, &prevPsSrv0);

    auto releaseClassInstances = [](ID3D11ClassInstance** arr, UINT count) noexcept {
        const UINT n = (count < kMaxClassInstances) ? count : kMaxClassInstances;
        for (UINT i = 0U; i < n; ++i) {
            if (arr[i]) {
                arr[i]->Release();
                arr[i] = nullptr;
            }
        }
    };

    if (prevPsSrv0) prevPsSrv0->Release();
    if (prevPsCb0) prevPsCb0->Release();
    releaseClassInstances(prevVsInst, prevVsInstCount);
    releaseClassInstances(prevPsInst, prevPsInstCount);
    releaseClassInstances(prevGsInst, prevGsInstCount);
    releaseClassInstances(prevHsInst, prevHsInstCount);
    releaseClassInstances(prevDsInst, prevDsInstCount);
    if (prevVs) prevVs->Release();
    if (prevPs) prevPs->Release();
    if (prevGs) prevGs->Release();
    if (prevHs) prevHs->Release();
    if (prevDsShader) prevDsShader->Release();
    if (prevIl) prevIl->Release();
    if (prevRs) prevRs->Release();
    if (prevDs) prevDs->Release();
    if (prevDsv) prevDsv->Release();
    for (UINT i = 0U; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (prevRtvs[i]) {
            prevRtvs[i]->Release();
            prevRtvs[i] = nullptr;
        }
    }

    ReleaseArDepthResampleResources(&res);

    if (!g_loggedFirstArDepthResample.exchange(true, std::memory_order_relaxed)) {
        log::Info(
            "ResolutionScaleFix: AR SV_Depth resample pass active (%ux%u -> %ux%u, jitter=%d).",
            srcW,
            srcH,
            dstW,
            dstH,
            savedJitter.modified ? 1 : 0);
    }
}

void ReadArOverlayJitterSeh(void* renderView, SavedArOverlayJitter* outSaved) noexcept {
    outSaved->modified = false;
    outSaved->x        = 0.0f;
    outSaved->y        = 0.0f;

    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (!IsPlausibleUserPtr(rvAddr)) {
        return;
    }

    __try {
        const float jx = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset);
        const float jy = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float));
        if ((jx == jx && jy == jy) && (jx != 0.0f || jy != 0.0f)) {
            outSaved->x        = jx;
            outSaved->y        = jy;
            outSaved->modified = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void ClearArOverlayJitterSeh(void* renderView, SavedArOverlayJitter* outSaved) noexcept {
    outSaved->modified = false;
    outSaved->x        = 0.0f;
    outSaved->y        = 0.0f;

    if (!g_canCallRenderViewUpdateMatrices.load(std::memory_order_acquire)) {
        return;
    }
    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (rvAddr < 0x10000ULL || rvAddr > 0x00007FFFFFFEFFFFULL) {
        return;
    }

    __try {
        const float savedX = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset);
        const float savedY = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float));
        if (savedX == 0.0f && savedY == 0.0f) {
            return;
        }

        outSaved->x = savedX;
        outSaved->y = savedY;

        const float zeroJitter[2] = {0.0f, 0.0f};
        if (g_canCallRenderViewSetJitterOffset.load(std::memory_order_acquire)) {
            reinterpret_cast<FnRenderViewSetJitterOffset>(kAddrRenderViewSetJitterOffset)(renderView, zeroJitter);
        } else {
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset)                 = 0.0f;
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float)) = 0.0f;
            *reinterpret_cast<uint32_t*>(rvAddr + kOffRenderViewDirtyFlags) |= 9U;
        }
        reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices)(renderView);
        outSaved->modified = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RestoreArOverlayJitterSeh(void* renderView, const SavedArOverlayJitter* saved) noexcept {
    if (!saved || !saved->modified ||
        !g_canCallRenderViewUpdateMatrices.load(std::memory_order_acquire)) {
        return;
    }
    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (rvAddr < 0x10000ULL || rvAddr > 0x00007FFFFFFEFFFFULL) {
        return;
    }

    __try {
        const float origJitter[2] = {saved->x, saved->y};
        if (g_canCallRenderViewSetJitterOffset.load(std::memory_order_acquire)) {
            reinterpret_cast<FnRenderViewSetJitterOffset>(kAddrRenderViewSetJitterOffset)(renderView, origJitter);
        } else {
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset)                 = saved->x;
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float)) = saved->y;
            *reinterpret_cast<uint32_t*>(rvAddr + kOffRenderViewDirtyFlags) |= 9U;
        }
        reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices)(renderView);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hooked_RacingFeaturesDrawArOverlays(
    void* self,
    void* renderCtx,
    uint32_t viewIndex,
    void* renderView,
    void* depthTexture) {
    ActiveArOverlayHookGuard activeGuard;

    if (ru::photomode::IsPhotoModeActive()) {
        return;
    }

    // Step 1: Keep [RacingFeatures+0x50] synchronized with the output viewport on renderCtx.
    SyncRacingFeaturesOverlayViewportSeh(self, renderCtx);

    // Step 2: Check whether any RacingFeatures road AR overlays are queued for this view.
    const bool hasVisibleAr = HasAnyVisibleArOverlaysSeh(self, viewIndex);
    if (!hasVisibleAr) {
        // Even with 0 RacingFeatures road overlays, UISystem::render (slot 3 at 0x1402A6E00)
        // depth-tests 3D Scaleform AR HUD widgets (enemy health bars, heat tags, CHECKPOINT markers)
        // against main view's [outputRT+0x68] ([screen+0xC0]). Keep it live every main-view frame
        // whenever ResolutionScale != 100% without rebuilding currView matrices!
        if (viewIndex == 0U) {
            SavedArOverlayJitter readOnlyJitter{false, 0.0f, 0.0f};
            ReadArOverlayJitterSeh(renderView, &readOnlyJitter);
            ResampleArDepthBuffer(renderCtx, depthTexture, readOnlyJitter, /*allowSameSizeJitterResample=*/false);
        }
        if (g_origRacingFeaturesDrawArOverlays) {
            g_origRacingFeaturesDrawArOverlays(self, renderCtx, viewIndex, renderView, depthTexture);
        }
        return;
    }

    // Step 3: Temporarily clear SMAA T2x sub-pixel jitter on currView so 3D AR overlays stay rock-solid.
    SavedArOverlayJitter savedJitter{false, 0.0f, 0.0f};
    ClearArOverlayJitterSeh(renderView, &savedJitter);

    // Step 4-6: Populate [outputRT+0x68] (W_out x H_out DSV) with live de-jittered scene depth from
    // depthTexture (W_int x H_int) whenever ResolutionScale != 100% detached scene depth (or T2x jitter).
    ResampleArDepthBuffer(renderCtx, depthTexture, savedJitter, /*allowSameSizeJitterResample=*/true);

    // Step 7: Execute original AR overlay pass and restore currView jitter.
    if (g_origRacingFeaturesDrawArOverlays) {
        g_origRacingFeaturesDrawArOverlays(self, renderCtx, viewIndex, renderView, depthTexture);
    }
    if (savedJitter.modified) {
        RestoreArOverlayJitterSeh(renderView, &savedJitter);
    }
}

void InstallRacingFeaturesOverlayViewportHook() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    const MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        log::Warn("ResolutionScaleFix: MH_Initialize unavailable (%d); skipping RacingFeatures::drawAROverlays hook.",
                  static_cast<int>(mhInit));
        return;
    }

    // Verified 16-byte prologue of RenderView::updateMatrices (0x1405B22C0..0x1405B278E, matching SmaaT2xFix.cpp):
    static constexpr uint8_t kSigRenderViewUpdateMatrices[16] = {
        0x48, 0x8B, 0xC4,                         // mov rax, rsp
        0x53,                                     // push rbx
        0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, // sub rsp, 0x130
        0x0F, 0x29, 0x70, 0xE8,                   // movaps [rax-0x18], xmm6
        0x0F,                                     // movaps [rax-0x28], xmm7 (prefix)
    };
    const bool okUpdateMatrices =
        VerifyPdataFunctionBounds(kAddrRenderViewUpdateMatrices, kAddrRenderViewUpdateMatricesEnd) &&
        mem::IsMemoryReadable(kAddrRenderViewUpdateMatrices, sizeof(kSigRenderViewUpdateMatrices)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRenderViewUpdateMatrices),
            kSigRenderViewUpdateMatrices,
            sizeof(kSigRenderViewUpdateMatrices)) == 0;
    g_canCallRenderViewUpdateMatrices.store(okUpdateMatrices, std::memory_order_release);

    // Verified 37-byte leaf body of RenderView::setJitterOffset (0x1405AF660..0x1405AF685):
    static constexpr uint8_t kSigRenderViewSetJitterOffset[37] = {
        0xF3, 0x0F, 0x10, 0x02,                   // movss xmm0, [rdx]
        0x0F, 0x2E, 0x41, 0x40,                   // ucomiss xmm0, [rcx+0x40]
        0x75, 0x0B,                               // jne +0x0B
        0xF3, 0x0F, 0x10, 0x42, 0x04,             // movss xmm0, [rdx+0x04]
        0x0F, 0x2E, 0x41, 0x44,                   // ucomiss xmm0, [rcx+0x44]
        0x74, 0x0E,                               // je +0x0E
        0x48, 0x8B, 0x02,                         // mov rax, [rdx]
        0x83, 0x89, 0x90, 0x00, 0x00, 0x00, 0x09, // or dword ptr [rcx+0x90], 9
        0x48, 0x89, 0x41, 0x40,                   // mov [rcx+0x40], rax
        0xF3, 0xC3,                               // repz ret
    };
    const bool okSetJitterOffset =
        mem::IsMemoryReadable(kAddrRenderViewSetJitterOffset, sizeof(kSigRenderViewSetJitterOffset)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRenderViewSetJitterOffset),
            kSigRenderViewSetJitterOffset,
            sizeof(kSigRenderViewSetJitterOffset)) == 0;
    g_canCallRenderViewSetJitterOffset.store(okSetJitterOffset, std::memory_order_release);

    // Verified 20-byte prologue at 0x1406A3980..0x1406A3994:
    //   48 89 5C 24 08  mov [rsp+0x08], rbx
    //   48 89 6C 24 10  mov [rsp+0x10], rbp
    //   48 89 74 24 18  mov [rsp+0x18], rsi
    //   48 89 7C 24 20  mov [rsp+0x20], rdi
    static constexpr uint8_t kSigRacingFeaturesDrawArOverlays[20] = {
        0x48, 0x89, 0x5C, 0x24, 0x08,
        0x48, 0x89, 0x6C, 0x24, 0x10,
        0x48, 0x89, 0x74, 0x24, 0x18,
        0x48, 0x89, 0x7C, 0x24, 0x20,
    };

    if (!VerifyPdataFunctionBounds(kAddrRacingFeaturesDrawArOverlays, kAddrRacingFeaturesDrawArOverlaysEnd) ||
        !mem::IsMemoryReadable(kAddrRacingFeaturesDrawArOverlays, sizeof(kSigRacingFeaturesDrawArOverlays)) ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrRacingFeaturesDrawArOverlays),
            kSigRacingFeaturesDrawArOverlays,
            sizeof(kSigRacingFeaturesDrawArOverlays)) != 0) {
        log::Warn("ResolutionScaleFix: .pdata or prologue mismatch on RacingFeatures::drawAROverlays (0x%llX); skipping hook.",
                  static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays));
        return;
    }

    if (MH_CreateHook(
            reinterpret_cast<LPVOID>(kAddrRacingFeaturesDrawArOverlays),
            reinterpret_cast<LPVOID>(&Hooked_RacingFeaturesDrawArOverlays),
            reinterpret_cast<LPVOID*>(&g_origRacingFeaturesDrawArOverlays)) != MH_OK ||
        MH_EnableHook(reinterpret_cast<LPVOID>(kAddrRacingFeaturesDrawArOverlays)) != MH_OK) {
        log::Warn("ResolutionScaleFix: failed to hook RacingFeatures::drawAROverlays at 0x%llX.",
                  static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays));
        return;
    }

    log::Info(
        "ResolutionScaleFix: armed RacingFeatures::drawAROverlays viewport sync, AR de-jitter & SV_Depth resample hook @ 0x%llX..0x%llX (updateMatrices=%d, setJitterOffset=%d).",
        static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays),
        static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlaysEnd),
        okUpdateMatrices ? 1 : 0,
        okSetJitterOffset ? 1 : 0);
}

} // namespace

void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)()) {
    g_onEngineReadyCallback = onEngineReadyCallback;

    TryArmEarlyIatHooks(true);

    HANDLE hThread = CreateThread(nullptr, 0, &DeferredUnpackWatchdogThread, nullptr, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    }
}

void TriggerEngineReadyIfUnpacked() {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("ProxyEntrypoint");
    }
}

void InstallSettingsManagerSync() {
    if (g_settingsSyncInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcFreq = freq.QuadPart;
    }

    const Config& cfg = Config::Get();
    const float initialDesiredFps = ResolveDesiredMaxVariableFps(cfg, nullptr, false);
    g_vtSlotWaitFrames.store(ComputeTerrainWaitFrames(cfg, initialDesiredFps), std::memory_order_relaxed);

    InstallVisualTerrainHooks();
    InstallLuaOptionSetFlushHooks();
    InstallRacingFeaturesOverlayViewportHook();
    InstallStartupPopupBypassHook();
    InstallHotPursuitLauncherFixHook();

    // Metadata resolution and SettingsManager container sync run lazily on Present once
    // Frostbite's SettingsManager is live (zero inline hook on leaf 0x14016FAC0).
    log::Info("Armed deferred SettingsManager container sync.");
}

void RefreshEngineSettings(void* hwnd) {
    if (hwnd != nullptr) {
        g_targetWindowHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
    }
    if (!g_settingsSyncInstalled.load(std::memory_order_acquire) || g_qpcFreq <= 0) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t nextAllowed = g_nextRefreshQpc.load(std::memory_order_relaxed);
    if (now.QuadPart < nextAllowed) {
        return;
    }

    // Throttle container re-verification to once every 0.5 seconds so Present overhead is zero.
    const int64_t interval = g_qpcFreq / 2;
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
    if (g_qpcFreq <= 0) {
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
    return now.QuadPart >= lastSim && (now.QuadPart - lastSim) <= (g_qpcFreq / 5);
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

void ShutdownEngineSettings() {
    g_shuttingDownEngineSettings.store(true, std::memory_order_release);
    g_tempResolutionScaleOverride.store(0.0f, std::memory_order_release);
    g_pendingResampleRestore.store(false, std::memory_order_release);
    AcquireSRWLockExclusive(&g_settingsSyncLock);
    g_savedResampleValid = false;
    ReleaseSRWLockExclusive(&g_settingsSyncLock);

    auto* arTarget = reinterpret_cast<LPVOID>(kAddrRacingFeaturesDrawArOverlays);
    if (g_origRacingFeaturesDrawArOverlays) {
        MH_DisableHook(arTarget);
    }

    for (int i = 0; i < 100 && g_activeArOverlayHookCalls.load(std::memory_order_acquire) != 0U; ++i) {
        Sleep(1);
    }

    if (g_origRacingFeaturesDrawArOverlays &&
        g_activeArOverlayHookCalls.load(std::memory_order_acquire) == 0U) {
        MH_RemoveHook(arTarget);
        g_origRacingFeaturesDrawArOverlays = nullptr;
    }

    AcquireSRWLockExclusive(&g_arDepthD3dLock);
    ReleaseArDepthResourcesLocked();
    g_arDepthInitFailed = false;
    // Never call FreeLibrary(g_arDepthCompilerMod) here: ShutdownEngineSettings may run
    // from DllMain(DLL_PROCESS_DETACH) under the OS Loader Lock.
    ReleaseSRWLockExclusive(&g_arDepthD3dLock);

    g_loggedFirstArDepthResample.store(false, std::memory_order_relaxed);
}

} // namespace ru::engine
