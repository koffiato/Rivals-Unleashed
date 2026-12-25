// SPDX-License-Identifier: MIT
#include "frostbite/EnginePatches.h"
#include "frostbite/EngineSettings.h"
#include "display/MotionVectors.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <d3d11_1.h>
#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::frostbite {
namespace {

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

// Verified NFS14.exe v1.4.0.0 x64 WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418)
// legacy SSAO half-res ping-pong allocation (0x1406CC055..0x1406CC336):
//   Unconditionally allocates two (W/2 x H/2) ARGB8888 textures (view+0x1E0, view+0x1E8) and
//   two matching Dx11RenderTarget views (view+0x1D0, view+0x1D8) on every prepareView even when
//   DynamicAOMethod != SSAO or DynamicAOEnable == 0 (3.96 MiB @ 1080p / 15.82 MiB @ 4K per view).
//   WorldRenderer::drawView only consumes these four slots when DynamicAOEnable != 0 and
//   DynamicAOMethod == 0 (SSAO, reachable via the Medium preset or menu selection), and
//   PostProcessSystem::checkSettingsChanged (0x1405DB6D0) already triggers prepareView whenever
//   GlobalPostProcessSettings.DynamicAOEnable (+0x201) or DynamicAOMethod (+0x16C) changes.
constexpr uintptr_t kAddrPrepareViewSsaoStart          = 0x1406CC055ULL;
constexpr uintptr_t kAddrPrepareViewSsaoResume         = 0x1406CC337ULL;
constexpr uint8_t kBytesPrepareViewSsaoStart[11]       = {
    0x48, 0xC7, 0x85, 0x04, 0x03, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, // mov qword ptr [rbp + 0x304], 1
};
constexpr uint8_t kBytesPrepareViewSsaoResume[20]      = {
    0x48, 0x8B, 0x86, 0xC8, 0x00, 0x00, 0x00, // mov rax, qword ptr [rsi + 0xc8]
    0x41, 0xBD, 0x17, 0x00, 0x00, 0x00,       // mov r13d, 0x17
    0x44, 0x38, 0xB0, 0x06, 0x01, 0x00, 0x00, // cmp byte ptr [rax + 0x106], r14b
};
constexpr size_t kOffWorldRendererPostProcess          = 0xA8ULL;
constexpr size_t kOffPostProcessLiveGpps               = 0x08ULL;
constexpr size_t kOffPostProcessPendingGpps            = 0x10ULL;
constexpr size_t kOffGppsDynamicAoMethod               = 0x16CULL;
constexpr size_t kOffGppsDynamicAoEnable               = 0x201ULL;
constexpr size_t kOffGppsHbaoHalfResEnable             = 0x208ULL;
constexpr size_t kOffGppsHbaoHalfResDepthEnable        = 0x209ULL;
constexpr size_t kOffViewSsaoRts0                      = 0x1D0ULL;
constexpr size_t kOffViewSsaoRts1                      = 0x1D8ULL;
constexpr size_t kOffViewSsaoTex0                      = 0x1E0ULL;
constexpr size_t kOffViewSsaoTex1                      = 0x1E8ULL;
constexpr size_t kOffViewHbaoHalfLinZTex               = 0x538ULL;
constexpr size_t kOffViewHbaoHalfLinZRts               = 0x540ULL;

// Verified NFS14.exe v1.4.0.0 x64 WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418)
// HBAO half-res linear depth allocation (0x1406CB35C..0x1406CB451) and
// PostProcessSystem::checkSettingsChanged (.pdata 0x1405DB6D0..0x1405DB827):
//   WorldRenderer::drawView (0x1406E049F..0x1406E0518) already skips downsampleLinearDepth when
//   HbaoHalfResEnable (+0x208) == 0 or HbaoHalfResDepthEnable (+0x209) == 0 and falls back to
//   full-res linear depth (view+0x518), yet prepareView unconditionally allocates view+0x538 and
//   view+0x540 (1.98 MiB @ 1080p / 7.91 MiB @ 4K per view at R32F).
//   Because checkSettingsChanged does not watch +0x208/+0x209, hook it alongside the skip so
//   toggling between half-res HBAO and HBAO Full / VBAO allocates or releases both slots live.
constexpr uintptr_t kAddrPrepareViewHbaoHalfLinZStart  = 0x1406CB35CULL;
constexpr uintptr_t kAddrPrepareViewHbaoHalfLinZResume = 0x1406CB452ULL;
constexpr uint8_t kBytesPrepareViewHbaoHalfLinZStart[11] = {
    0x8B, 0x83, 0xB0, 0x29, 0x03, 0x00, // mov eax, dword ptr [rbx + 0x329b0]
    0xD1, 0xE8,                         // shr eax, 1
    0x89, 0x45, 0x40,                   // mov dword ptr [rbp + 0x40], eax
};
constexpr uint8_t kBytesPrepareViewHbaoHalfLinZResume[19] = {
    0x45, 0x85, 0xFF,                         // test r15d, r15d
    0x0F, 0x84, 0x82, 0x03, 0x00, 0x00,       // je   0x1406cb7dd
    0x48, 0x8D, 0x7B, 0x18,                   // lea  rdi, [rbx + 0x18]
    0x41, 0xBC, 0x0F, 0x00, 0x00, 0x00,       // mov  r12d, 0x0f
};
constexpr uintptr_t kAddrCheckPpSettingsChanged        = 0x1405DB6D0ULL;
constexpr uintptr_t kAddrCheckPpSettingsChangedEnd     = 0x1405DB827ULL;
constexpr uint8_t kSigCheckPpSettingsChanged[16]       = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0x51, 0x10, 0x48, 0x8B,
};

using FnFbRelease = void(__fastcall*)(void* obj);

// Verified NFS14.exe v1.4.0.0 x64 Screen-Space Subsurface Scattering (SSSS) drop:
//   WorldRenderSettings.SubSurfaceScatteringEnable (+0x2AE) defaults to false in
//   WorldRenderSettings::ctor (0x1413272E0) and is only enabled by Graphics.lua wiring
//   LightScatteringEnabled to it on High/Ultra (it drives no volumetric light scattering).
//   All four patches apply atomically in one transaction:
//     1) 0x1406CA464 (prepareView): keep HDR ABGR16F count at 1 or 2 instead of bumping to 3,
//        dropping view+0x118 (15.82 MiB @ 1080p / 63.28 MiB @ 4K per view).
//     2) 0x1406CB67E (prepareView): skip per-HDR-target SSSS RTV wrappers (view+0x18/+0x20/+0x28).
//     3) 0x1406CB942 (prepareView): skip 2-MRT SSSS RTV wrappers (view+0x68/+0x70).
//     4) 0x1406D0705 (setupView): force view+0x327AA = 0 so LightTileCs stays 1-UAV,
//        DeferredOutdoorLightTile stays 1-MRT, and drawSubSurfaceScattering is never entered.
constexpr uintptr_t kAddrPrepareViewSsssHdrCount       = 0x1406CA464ULL;
constexpr uintptr_t kAddrPrepareViewSsssHdrRtvBranch   = 0x1406CB67EULL;
constexpr uintptr_t kAddrPrepareViewSsssMrtRtvStart    = 0x1406CB942ULL;
constexpr uintptr_t kAddrSetupViewChunkBegin           = 0x1406D0529ULL;
constexpr uintptr_t kAddrSetupViewChunkEnd             = 0x1406D0ECDULL;
constexpr uintptr_t kAddrSetupViewSsssBranch           = 0x1406D0705ULL;

constexpr uint8_t kExpectedSsssHdrCount[4]             = { 0x44, 0x0F, 0x45, 0xFF };                   // cmovne r15d, edi
constexpr uint8_t kPatchedSsssHdrCount[4]              = { 0x90, 0x90, 0x90, 0x90 };                   // nop x4
constexpr uint8_t kExpectedSsssHdrRtvBranch[6]         = { 0x0F, 0x84, 0xCB, 0x00, 0x00, 0x00 };       // je  0x1406cb74f
constexpr uint8_t kPatchedSsssHdrRtvBranch[6]          = { 0xE9, 0xCC, 0x00, 0x00, 0x00, 0x90 };       // jmp 0x1406cb74f; nop
constexpr uint8_t kExpectedSsssMrtRtvStart[5]          = { 0x4C, 0x89, 0x6C, 0x24, 0x34 };             // mov [rsp+0x34], r13
constexpr uint8_t kPatchedSsssMrtRtvSkip[5]            = { 0xE9, 0xFB, 0x00, 0x00, 0x00 };             // jmp 0x1406cba42
constexpr uint8_t kExpectedSetupViewSsssBranch[2]      = { 0x74, 0x0D };                               // je  0x1406d0714
constexpr uint8_t kPatchedSetupViewSsssBranch[2]       = { 0xEB, 0x0D };                               // jmp 0x1406d0714

// Verified NFS14.exe v1.4.0.0 x64 stock motion-blur teardown and wheel radial-blur decouple:
//   1) 0x1406CA422..0x1406CA42B (prepareView): skip MotionBlurEnable (+0x106) bump of HDR target count
//      from 1 -> 2 so HDR 1 (view+0x110) allocates only when SpriteDofEnable (+0x1FC) != 0 or m_gBufferLayout == 2.
//   2) 0x1406CC344 (prepareView): release any stale view+0x1C8/+0x1C0/+0x1B8 velocity targets and skip to 0x1406CC508.
//   3) 0x1406D0757 (setupView): force view+0x3279F = 0 (motionBlurEnabled = false) so buildDrawPasses skips
//      worldVelocity / worldMotionBlurMask and routes worldMainTransparent and worldFgTransparent to HDR 0.
//   4) 0x1406E24BD (drawRootView): null-guard view+0x1B8 before drawSmaa when SmaaVelocityReprojectionEnable != 0.
//   5) 0x1406E18FC (drawRootView): run PostProcess::drawRadialMotionBlur (0x1406A5110) onto HDR 0 before
//      worldMainTransparent when MotionBlurEnable, vem.MotionBlurEnable, frame time, and wheel vector gates pass.
constexpr uintptr_t kAddrPrepareViewHdr1MotionBlurCmp    = 0x1406CA422ULL;
constexpr uintptr_t kAddrPrepareViewHdr1MotionBlurJne    = 0x1406CA429ULL;
constexpr uintptr_t kAddrPrepareViewVelTargetsStart      = 0x1406CC344ULL;
constexpr uintptr_t kAddrPrepareViewVelTargetsResume     = 0x1406CC508ULL;
constexpr uintptr_t kAddrSetupViewMotionBlurFlagStore    = 0x1406D0757ULL;
constexpr uintptr_t kAddrDrawRootViewStart               = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrDrawRootViewEnd                 = 0x1406E2B9CULL;
constexpr uintptr_t kAddrDrawRootViewPreTransparent      = 0x1406E18FCULL;
constexpr uintptr_t kAddrDrawRootViewSmaaVelRead         = 0x1406E24BDULL;
constexpr uintptr_t kAddrDrawRootViewSmaaVelNull         = 0x1406E24E4ULL;
constexpr uintptr_t kAddrDrawRadialMotionBlur            = 0x1406A5110ULL;
constexpr uintptr_t kAddrDrawRadialMotionBlurEnd         = 0x1406A5177ULL;
constexpr uintptr_t kAddrGetPpsRadialBlurTex             = 0x1410A73E0ULL;

constexpr uint8_t kBytesPrepareViewHdr1MbCmp[9] = {
    0x80, 0xB8, 0x06, 0x01, 0x00, 0x00, 0x00, // cmp byte ptr [rax + 0x106], 0
    0x75, 0x25,                               // jne 0x1406ca450
};
constexpr uint8_t kExpectedPrepareViewHdr1MbJne[2] = { 0x75, 0x25 };
constexpr uint8_t kPatchedPrepareViewHdr1MbNop[2]  = { 0x90, 0x90 };

constexpr uint8_t kBytesPrepareViewVelTargetsStart[24] = {
    0x44, 0x38, 0xB0, 0x06, 0x01, 0x00, 0x00,             // cmp byte ptr [rax + 0x106], r14b
    0x0F, 0x84, 0xB7, 0x01, 0x00, 0x00,                   // je  0x1406cc508
    0x48, 0xC7, 0x85, 0x04, 0x03, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
};
constexpr uint8_t kBytesPrepareViewVelTargetsResume[7] = {
    0x48, 0x8B, 0x8E, 0xC8, 0x00, 0x00, 0x00,             // mov rcx, qword ptr [rsi + 0xc8]
};
constexpr uint8_t kBytesSetupViewMotionBlurFlagStore[19] = {
    0x88, 0x45, 0xAF,             // mov byte ptr [rbp - 0x51], al
    0x8D, 0x41, 0xFF,             // lea eax, [rcx - 1]
    0x83, 0xF8, 0x02,             // cmp eax, 2
    0x8D, 0x41, 0xFC,             // lea eax, [rcx - 4]
    0x0F, 0x96, 0x45, 0xB3,       // setbe byte ptr [rbp - 0x4d]
    0x83, 0xF8, 0x01,             // cmp eax, 1
};
constexpr uint8_t kBytesDrawRootViewPreTransparent[15] = {
    0x49, 0x83, 0x7C, 0x24, 0x50, 0x00,       // cmp qword ptr [r12 + 0x50], 0
    0x74, 0x31,                               // je  0x1406e1935
    0x80, 0xBE, 0x9F, 0x27, 0x03, 0x00, 0x00, // cmp byte ptr [rsi + 0x3279f], 0
};
constexpr uint8_t kBytesDrawRootViewSmaaVelRead[16] = {
    0x48, 0x8B, 0x9E, 0xB8, 0x01, 0x00, 0x00, // mov rbx, qword ptr [rsi + 0x1b8]
    0x48, 0x89, 0x5D, 0xA0,                   // mov qword ptr [rbp - 0x60], rbx
    0x48, 0x85, 0xDB,                         // test rbx, rbx
    0x74, 0x09,                               // je  0x1406e24d6
};
constexpr uint8_t kBytesDrawRootViewSmaaVelNull[9] = {
    0x33, 0xC0,                               // xor eax, eax
    0x8B, 0xC8,                               // mov ecx, eax
    0x48, 0x89, 0x45, 0xA0,                   // mov qword ptr [rbp - 0x60], rax
    0x48,
};
constexpr uint8_t kSigDrawRadialMotionBlur[16] = {
    0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x49, 0x8D,
};
constexpr uint8_t kBytesGetPpsRadialBlurTex[5] = {
    0x48, 0x8B, 0x41, 0x38, 0xC3, // mov rax, qword ptr [rcx + 0x38]; ret
};

constexpr size_t kOffWrRacingFeatures              = 0x0168ULL;
constexpr size_t kOffWrDeltaTime                   = 0x0204ULL;
constexpr size_t kOffWrsMotionBlurMaxFrameTime     = 0x0094ULL;
constexpr size_t kOffWrsMotionBlurEnable           = 0x0106ULL;
constexpr size_t kOffPpsRadialBlurTex              = 0x0038ULL;
constexpr size_t kOffViewHdr0Tex                   = 0x0108ULL;
constexpr size_t kOffViewHdr1Tex                   = 0x0110ULL;
constexpr size_t kOffViewVelocityTex               = 0x01B8ULL;
constexpr size_t kOffViewVelocityRts               = 0x01C0ULL;
constexpr size_t kOffViewVelocityRoDepthRts        = 0x01C8ULL;
constexpr size_t kOffViewIndex                     = 0x0560ULL;
constexpr size_t kOffViewCurrRenderView            = 0x05D0ULL;
constexpr size_t kOffViewIsCameraCut               = 0x1810ULL;
constexpr size_t kOffViewVemMotionBlurEnable       = 0x324F4ULL;
constexpr size_t kOffDx11TextureD3dTex             = 0x0098ULL;
constexpr size_t kOffDx11TextureSrv                = 0x00B0ULL;
constexpr size_t kOffRfViewStride                  = 0x37070ULL;
constexpr size_t kOffRfRadialWheelBegin            = 0x23080ULL;
constexpr size_t kOffRfRadialWheelEnd              = 0x23088ULL;
constexpr uint32_t kMaxWorldRendererViews          = 2u;

using FnGetPpsRadialBlurTex = void*(__fastcall*)(void* pps);
using FnDrawRadialMotionBlur = void(__fastcall*)(
    void* racingFeatures,
    void* renderContext,
    uint32_t viewIndex,
    void* renderView,
    void* hdrCopyDx11Tex,
    void* ppsRadialTex);

ru::seh::FaultSite g_patchMemFault{"EnginePatches::MemoryAccess"};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid>    g_gameTimeMode4ClampHook{};
ru::NoDestruct<SafetyHookInline> g_gameTimeWindowVisibleHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewDecalVolRoDepthHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewSsaoPingPongHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewHbaoHalfLinZHook{};
ru::NoDestruct<SafetyHookInline> g_checkPpSettingsChangedHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewVelTargetsHook{};
ru::NoDestruct<SafetyHookMid>    g_setupViewMbFlagHook{};
ru::NoDestruct<SafetyHookMid>    g_drawRootViewPreTranspHook{};
ru::NoDestruct<SafetyHookMid>    g_drawRootViewSmaaVelHook{};

struct RadialBlurViewScratch {
    ID3D11Device*             dev    = nullptr;
    ID3D11Texture2D*          tex    = nullptr;
    ID3D11ShaderResourceView* srv    = nullptr;
    uint32_t                  width  = 0u;
    uint32_t                  height = 0u;
    DXGI_FORMAT               format = DXGI_FORMAT_UNKNOWN;
    uint32_t                  parity = 0u;
    uint64_t                  shadowHeader[2][32]{};
};

struct RadialBlurScratchPool {
    SRWLOCK               lock = SRWLOCK_INIT;
    RadialBlurViewScratch views[kMaxWorldRendererViews]{};
};

ru::NoDestruct<RadialBlurScratchPool> g_radialBlurScratch{};

std::atomic<bool>                g_enginePeerSendPatchApplied{false};
std::atomic<bool>                g_sessionStatsPassPatchApplied{false};
std::atomic<bool>                g_readOnlyDepthPatchApplied{false};
std::atomic<bool>                g_ssaoPingPongDropApplied{false};
std::atomic<bool>                g_ssaoPingPongSkipLogged{false};
std::atomic<bool>                g_hbaoHalfLinZDropApplied{false};
std::atomic<bool>                g_hbaoHalfLinZSkipLogged{false};
std::atomic<bool>                g_ssssDropApplied{false};
std::atomic<bool>                g_stockMbTeardownApplied{false};
std::atomic<bool>                g_velTargetsSkipLogged{false};
std::atomic<uint32_t>            g_activePatchCalls{0};

void OnGameTimeMode4ClampMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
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
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return 0u;
    }
}

void OnPrepareViewDecalVolRoDepthMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (ReadWorldRendererRoDepthFlagSeh(static_cast<uintptr_t>(ctx.rsi)) != 0u) {
        ctx.rax = (ctx.rax & ~0xFFULL) | 1ULL;
    }
}

bool ShouldKeepLegacySsaoTargetsSeh(uintptr_t worldRendererAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldRendererAddr)) {
        return true;
    }
    __try {
        const uintptr_t ppsAddr = *reinterpret_cast<const uintptr_t*>(worldRendererAddr + kOffWorldRendererPostProcess);
        if (!ru::seh::IsPlausibleUserPtr(ppsAddr)) {
            return true;
        }
        const uintptr_t gppsAddr = *reinterpret_cast<const uintptr_t*>(ppsAddr + kOffPostProcessLiveGpps);
        if (!ru::seh::IsPlausibleUserPtr(gppsAddr)) {
            return true;
        }
        const uint8_t aoEnable = *reinterpret_cast<const uint8_t*>(gppsAddr + kOffGppsDynamicAoEnable);
        const int32_t aoMethod = *reinterpret_cast<const int32_t*>(gppsAddr + kOffGppsDynamicAoMethod);
        return (aoEnable != 0u && aoMethod == 0);
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return true;
    }
}

bool ReleaseViewTargetSlotSeh(uintptr_t viewAddr, size_t offset) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        auto* slot = reinterpret_cast<uintptr_t*>(viewAddr + offset);
        const uintptr_t objAddr = *slot;
        if (objAddr == 0u) {
            return false;
        }
        *slot = 0u;
        if (!ru::seh::IsPlausibleUserPtr(objAddr)) {
            return false;
        }
        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(objAddr);
        if (!ru::seh::IsPlausibleUserPtr(vtbl)) {
            return false;
        }
        const uintptr_t releaseFn = *reinterpret_cast<const uintptr_t*>(vtbl + 0x10ULL);
        if (!ru::seh::IsPlausibleUserPtr(releaseFn)) {
            return false;
        }
        reinterpret_cast<FnFbRelease>(releaseFn)(reinterpret_cast<void*>(objAddr));
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

void OnPrepareViewSsaoPingPongMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (ShouldKeepLegacySsaoTargetsSeh(static_cast<uintptr_t>(ctx.rsi))) {
        return;
    }

    const auto viewAddr = static_cast<uintptr_t>(ctx.rbx);
    // Release RTV wrappers before the textures they reference.
    const bool r0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoRts0);
    const bool r1 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoRts1);
    const bool t0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoTex0);
    const bool t1 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewSsaoTex1);
    const bool releasedAny = (r0 || r1 || t0 || t1);

    if (!g_ssaoPingPongSkipLogged.exchange(true, std::memory_order_acq_rel)) {
        log::Info("EnginePatches: skipping unused legacy SSAO half-res ping-pong allocation (view+0x1D0..+0x1E8).");
    } else if (releasedAny) {
        log::Debug("EnginePatches: released legacy SSAO half-res ping-pong targets after AO mode change.");
    }

    ctx.rip = kAddrPrepareViewSsaoResume;
}

bool ShouldKeepHbaoHalfLinZTargetsSeh(uintptr_t worldRendererAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldRendererAddr)) {
        return true;
    }
    __try {
        const uintptr_t ppsAddr = *reinterpret_cast<const uintptr_t*>(worldRendererAddr + kOffWorldRendererPostProcess);
        if (!ru::seh::IsPlausibleUserPtr(ppsAddr)) {
            return true;
        }
        const uintptr_t gppsAddr = *reinterpret_cast<const uintptr_t*>(ppsAddr + kOffPostProcessLiveGpps);
        if (!ru::seh::IsPlausibleUserPtr(gppsAddr)) {
            return true;
        }
        const uint8_t aoEnable = *reinterpret_cast<const uint8_t*>(gppsAddr + kOffGppsDynamicAoEnable);
        const int32_t aoMethod = *reinterpret_cast<const int32_t*>(gppsAddr + kOffGppsDynamicAoMethod);
        const uint8_t halfRes = *reinterpret_cast<const uint8_t*>(gppsAddr + kOffGppsHbaoHalfResEnable);
        const uint8_t halfResDepth = *reinterpret_cast<const uint8_t*>(gppsAddr + kOffGppsHbaoHalfResDepthEnable);
        return (aoEnable != 0u && aoMethod == 1 && halfRes != 0u && halfResDepth != 0u);
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return true;
    }
}

void OnPrepareViewHbaoHalfLinZMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (ShouldKeepHbaoHalfLinZTargetsSeh(static_cast<uintptr_t>(ctx.rsi))) {
        return;
    }

    const auto viewAddr = static_cast<uintptr_t>(ctx.rbx);
    // Release RTV wrapper before the underlying linear-depth texture.
    const bool r = ReleaseViewTargetSlotSeh(viewAddr, kOffViewHbaoHalfLinZRts);
    const bool t = ReleaseViewTargetSlotSeh(viewAddr, kOffViewHbaoHalfLinZTex);
    const bool releasedAny = (r || t);

    if (!g_hbaoHalfLinZSkipLogged.exchange(true, std::memory_order_acq_rel)) {
        log::Info("EnginePatches: skipping unused HBAO half-res linear depth allocation (view+0x538/+0x540).");
    } else if (releasedAny) {
        log::Debug("EnginePatches: released HBAO half-res linear depth targets after AO mode change.");
    }

    ctx.rip = kAddrPrepareViewHbaoHalfLinZResume;
}

bool DidHbaoHalfResDepthFlagsChangeSeh(uintptr_t ppsAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(ppsAddr)) {
        return false;
    }
    __try {
        const uintptr_t prevGpps = *reinterpret_cast<const uintptr_t*>(ppsAddr + kOffPostProcessLiveGpps);
        const uintptr_t nextGpps = *reinterpret_cast<const uintptr_t*>(ppsAddr + kOffPostProcessPendingGpps);
        if (!ru::seh::IsPlausibleUserPtr(prevGpps) || !ru::seh::IsPlausibleUserPtr(nextGpps)) {
            return false;
        }
        return (*reinterpret_cast<const uint8_t*>(prevGpps + kOffGppsHbaoHalfResEnable) !=
                *reinterpret_cast<const uint8_t*>(nextGpps + kOffGppsHbaoHalfResEnable)) ||
               (*reinterpret_cast<const uint8_t*>(prevGpps + kOffGppsHbaoHalfResDepthEnable) !=
                *reinterpret_cast<const uint8_t*>(nextGpps + kOffGppsHbaoHalfResDepthEnable));
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

bool __fastcall Hooked_CheckPostProcessSettingsChanged(void* pps) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    const bool halfResChanged = DidHbaoHalfResDepthFlagsChangeSeh(reinterpret_cast<uintptr_t>(pps));
    const bool changed = (*g_checkPpSettingsChangedHook)
                             ? g_checkPpSettingsChangedHook->call<bool>(pps)
                             : false;
    return changed || halfResChanged;
}

bool __fastcall Hooked_GameTimeIsWindowVisible() {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    const bool visible = (*g_gameTimeWindowVisibleHook)
                             ? g_gameTimeWindowVisibleHook->call<bool>()
                             : true;
    if (!visible) {
        return false;
    }

    const HWND hwnd = static_cast<HWND>(ru::frostbite::ResolveKnownGameHwnd(nullptr));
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

void ReleaseRadialBlurViewScratch(RadialBlurViewScratch& s) noexcept {
    if (s.srv != nullptr) {
        s.srv->Release();
        s.srv = nullptr;
    }
    if (s.tex != nullptr) {
        s.tex->Release();
        s.tex = nullptr;
    }
    if (s.dev != nullptr) {
        s.dev->Release();
        s.dev = nullptr;
    }
    s.width = 0u;
    s.height = 0u;
    s.format = DXGI_FORMAT_UNKNOWN;
}

void ReleaseAllRadialBlurScratch() noexcept {
    AcquireSRWLockExclusive(&g_radialBlurScratch->lock);
    for (uint32_t i = 0u; i < kMaxWorldRendererViews; ++i) {
        ReleaseRadialBlurViewScratch(g_radialBlurScratch->views[i]);
    }
    ReleaseSRWLockExclusive(&g_radialBlurScratch->lock);
}

void OnPrepareViewVelocityTargetsMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    const auto viewAddr = static_cast<uintptr_t>(ctx.rbx);
    // Release RTV wrappers before the texture they reference.
    const bool r1 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewVelocityRoDepthRts);
    const bool r0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewVelocityRts);
    const bool t0 = ReleaseViewTargetSlotSeh(viewAddr, kOffViewVelocityTex);
    if (!g_velTargetsSkipLogged.exchange(true, std::memory_order_acq_rel)) {
        log::Info("EnginePatches: skipping stock velocity target allocation (view+0x1B8/+0x1C0/+0x1C8).");
    } else if (r1 || r0 || t0) {
        log::Debug("EnginePatches: released stale stock velocity targets.");
    }
    ctx.rip = kAddrPrepareViewVelTargetsResume;
}

void OnSetupViewMotionBlurFlagMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    // Force view+0x3279F = 0 (motionBlurEnabled = false) while [rbp-0x20] retains the original value.
    ctx.rax = 0ULL;
}

void OnDrawRootViewSmaaVelGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    uintptr_t velTex = 0u;
    if (!ru::seh::SafeReadPtr(static_cast<uintptr_t>(ctx.rsi) + kOffViewVelocityTex, velTex) ||
        velTex == 0u) {
        ctx.rip = kAddrDrawRootViewSmaaVelNull;
    }
}

struct RadialBlurInvokeParams {
    bool      shouldRun = false;
    uintptr_t rfAddr = 0u;
    uintptr_t renderCtxAddr = 0u;
    uint32_t  viewIdx = 0u;
    void*     renderView = nullptr;
    uintptr_t hdr0TexAddr = 0u;
    uintptr_t hdr1TexAddr = 0u;
    void*     ppsTex = nullptr;
};

bool ReadRadialBlurInvokeParamsSeh(
    uintptr_t wrAddr,
    uintptr_t viewAddr,
    uintptr_t renderCtxAddr,
    RadialBlurInvokeParams& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(wrAddr) ||
        !ru::seh::IsPlausibleUserPtr(viewAddr) ||
        !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
        return false;
    }
    __try {
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurEnable) == 0u) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut) != 0u ||
            *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemMotionBlurEnable) == 0u) {
            return false;
        }

        const float dt = *reinterpret_cast<const float*>(wrAddr + kOffWrDeltaTime);
        const float maxDt = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurMaxFrameTime);
        if (!std::isfinite(dt) || !std::isfinite(maxDt) || dt < 0.0f || dt > maxDt) {
            return false;
        }

        const uint32_t viewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        if (viewIdx >= kMaxWorldRendererViews) {
            return false;
        }

        const uintptr_t rfAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrRacingFeatures);
        if (!ru::seh::IsPlausibleUserPtr(rfAddr)) {
            return false;
        }
        const uintptr_t viewRf = rfAddr + static_cast<uintptr_t>(viewIdx) * kOffRfViewStride;
        const uintptr_t wheelBeg = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelBegin);
        const uintptr_t wheelEnd = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelEnd);
        if (wheelBeg == wheelEnd) {
            return false;
        }

        const uintptr_t ppsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererPostProcess);
        if (!ru::seh::IsPlausibleUserPtr(ppsAddr)) {
            return false;
        }
        void* const ppsTex = reinterpret_cast<FnGetPpsRadialBlurTex>(kAddrGetPpsRadialBlurTex)(
            reinterpret_cast<void*>(ppsAddr));
        if (ppsTex == nullptr) {
            return false;
        }

        const uintptr_t hdr0TexAddr = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr0Tex);
        if (!ru::seh::IsPlausibleUserPtr(hdr0TexAddr)) {
            return false;
        }

        out.shouldRun = true;
        out.rfAddr = rfAddr;
        out.renderCtxAddr = renderCtxAddr;
        out.viewIdx = viewIdx;
        out.renderView = reinterpret_cast<void*>(viewAddr + kOffViewCurrRenderView);
        out.hdr0TexAddr = hdr0TexAddr;
        out.hdr1TexAddr = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr1Tex);
        out.ppsTex = ppsTex;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return false;
    }
}

void* PrepareHdr0CopyForRadialBlurSeh(const RadialBlurInvokeParams& p) noexcept {
    ID3D11Texture2D* srcD3dTex = nullptr;
    ID3D11ShaderResourceView* srcSrv = nullptr;
    ID3D11Texture2D* hdr1D3dTex = nullptr;
    ID3D11ShaderResourceView* hdr1Srv = nullptr;

    __try {
        srcD3dTex = *reinterpret_cast<ID3D11Texture2D* const*>(p.hdr0TexAddr + kOffDx11TextureD3dTex);
        srcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(p.hdr0TexAddr + kOffDx11TextureSrv);
        if (ru::seh::IsPlausibleUserPtr(p.hdr1TexAddr)) {
            hdr1D3dTex = *reinterpret_cast<ID3D11Texture2D* const*>(p.hdr1TexAddr + kOffDx11TextureD3dTex);
            hdr1Srv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(p.hdr1TexAddr + kOffDx11TextureSrv);
        }
    } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
        return nullptr;
    }

    if (srcD3dTex == nullptr || srcSrv == nullptr) {
        return nullptr;
    }

    ID3D11Device* dev = nullptr;
    srcSrv->GetDevice(&dev);
    if (dev == nullptr) {
        return nullptr;
    }
    ID3D11DeviceContext* d3dCtx = nullptr;
    dev->GetImmediateContext(&d3dCtx);
    if (d3dCtx == nullptr) {
        dev->Release();
        return nullptr;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcD3dTex->GetDesc(&srcDesc);

    ID3D11Texture2D* dstD3dTex = nullptr;
    void* outDx11Tex = nullptr;

    // Reuse idle HDR 1 when allocated (SpriteDofEnable != 0 or GBufferLayout == 2) with matching descriptor.
    if (hdr1D3dTex != nullptr && hdr1Srv != nullptr) {
        D3D11_TEXTURE2D_DESC hdr1Desc{};
        hdr1D3dTex->GetDesc(&hdr1Desc);
        if (hdr1Desc.Width == srcDesc.Width &&
            hdr1Desc.Height == srcDesc.Height &&
            hdr1Desc.Format == srcDesc.Format &&
            hdr1Desc.MipLevels == srcDesc.MipLevels &&
            hdr1Desc.ArraySize == srcDesc.ArraySize &&
            hdr1Desc.SampleDesc.Count == srcDesc.SampleDesc.Count) {
            dstD3dTex = hdr1D3dTex;
            outDx11Tex = reinterpret_cast<void*>(p.hdr1TexAddr);
        }
    }

    if (outDx11Tex == nullptr) {
        AcquireSRWLockExclusive(&g_radialBlurScratch->lock);
        RadialBlurViewScratch& s = g_radialBlurScratch->views[p.viewIdx];
        if (s.dev != dev ||
            s.width != srcDesc.Width ||
            s.height != srcDesc.Height ||
            s.format != srcDesc.Format ||
            s.tex == nullptr ||
            s.srv == nullptr) {
            ReleaseRadialBlurViewScratch(s);

            D3D11_TEXTURE2D_DESC scratchDesc = srcDesc;
            scratchDesc.Usage = D3D11_USAGE_DEFAULT;
            scratchDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            scratchDesc.CPUAccessFlags = 0u;
            scratchDesc.MiscFlags = 0u;

            ID3D11Texture2D* newTex = nullptr;
            ID3D11ShaderResourceView* newSrv = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&scratchDesc, nullptr, &newTex)) && newTex != nullptr) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                srcSrv->GetDesc(&srvDesc);
                if (SUCCEEDED(dev->CreateShaderResourceView(newTex, &srvDesc, &newSrv)) && newSrv != nullptr) {
                    dev->AddRef();
                    s.dev = dev;
                    s.tex = newTex;
                    s.srv = newSrv;
                    s.width = srcDesc.Width;
                    s.height = srcDesc.Height;
                    s.format = srcDesc.Format;
                    s.parity ^= 1u;
                } else {
                    if (newSrv != nullptr) {
                        newSrv->Release();
                    }
                    newTex->Release();
                }
            }
        }

        if (s.tex != nullptr && s.srv != nullptr) {
            auto* hdr = reinterpret_cast<uint8_t*>(s.shadowHeader[s.parity]);
            bool copiedHdr = false;
            __try {
                std::memcpy(hdr, reinterpret_cast<const void*>(p.hdr0TexAddr), sizeof(s.shadowHeader[0]));
                copiedHdr = true;
            } __except (ru::seh::RecordFaultFilter(g_patchMemFault, GetExceptionCode())) {
                copiedHdr = false;
            }
            if (copiedHdr) {
                *reinterpret_cast<ID3D11Texture2D**>(hdr + kOffDx11TextureD3dTex) = s.tex;
                *reinterpret_cast<ID3D11ShaderResourceView**>(hdr + kOffDx11TextureSrv) = s.srv;
                dstD3dTex = s.tex;
                outDx11Tex = hdr;
            }
        }
        ReleaseSRWLockExclusive(&g_radialBlurScratch->lock);
    }

    if (dstD3dTex != nullptr && outDx11Tex != nullptr) {
        // Briefly unbind OM targets around CopyResource from active HDR 0 RTV.
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11DepthStencilView* dsv = nullptr;
        d3dCtx->OMGetRenderTargets(1u, &rtv, &dsv);
        d3dCtx->OMSetRenderTargets(0u, nullptr, nullptr);
        d3dCtx->CopyResource(dstD3dTex, srcD3dTex);
        d3dCtx->OMSetRenderTargets(1u, &rtv, dsv);
        if (rtv != nullptr) {
            rtv->Release();
        }
        if (dsv != nullptr) {
            dsv->Release();
        }
    } else {
        outDx11Tex = nullptr;
    }

    d3dCtx->Release();
    dev->Release();
    return outDx11Tex;
}

void OnDrawRootViewPreTransparentMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    RadialBlurInvokeParams params{};
    if (ReadRadialBlurInvokeParamsSeh(
            static_cast<uintptr_t>(ctx.r15),
            static_cast<uintptr_t>(ctx.rsi),
            static_cast<uintptr_t>(ctx.r14),
            params) &&
        params.shouldRun) {
        void* const hdrCopyDx11Tex = PrepareHdr0CopyForRadialBlurSeh(params);
        if (hdrCopyDx11Tex != nullptr) {
            reinterpret_cast<FnDrawRadialMotionBlur>(kAddrDrawRadialMotionBlur)(
                reinterpret_cast<void*>(params.rfAddr),
                reinterpret_cast<void*>(params.renderCtxAddr),
                params.viewIdx,
                params.renderView,
                hdrCopyDx11Tex,
                params.ppsTex);
        }
    }

    ru::display::OnPreMainTransparent(
        reinterpret_cast<void*>(ctx.r15),
        reinterpret_cast<void*>(ctx.rsi),
        reinterpret_cast<void*>(ctx.r14),
        reinterpret_cast<void*>(ctx.r12));
}

} // namespace

void InstallEnginePatches() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    bool okMode4Clamp = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePatchCalls, 200u);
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
                &OnGameTimeMode4ClampMid,
                "GameTime::tick Mode 4 avgSimFrameTime clamp bypass")) {
            tx.Commit();
            okMode4Clamp = true;
        }
    }

    const bool okBgThrottle = ru::hooks::InstallInlineHookVerified(
        g_gameTimeWindowVisibleHook,
        kAddrGameTimeIsWindowVisible,
        kAddrGameTimeIsWindowVisibleEnd,
        kSigGameTimeIsWindowVisible,
        sizeof(kSigGameTimeIsWindowVisible),
        reinterpret_cast<void*>(&Hooked_GameTimeIsWindowVisible),
        "fb::isWindowVisible (GameTime background 100ms cap)",
        true);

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
        tx.SetDrainCounter(&g_activePatchCalls, 200u);
        if (tx.AddMidVerified(
                g_prepareViewDecalVolRoDepthHook,
                kAddrPrepareViewDecalVolRoDepth,
                kBytesPrepareViewDecalVolRoDepth,
                sizeof(kBytesPrepareViewDecalVolRoDepth),
                &OnPrepareViewDecalVolRoDepthMid,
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

    bool okSsaoPingPongDrop = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewSsaoStart,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (legacy SSAO ping-pong skip)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewSsaoResume,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (legacy SSAO ping-pong resume)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrPrepareViewSsaoResume,
            kBytesPrepareViewSsaoResume,
            sizeof(kBytesPrepareViewSsaoResume),
            "WorldRenderer::prepareView (legacy SSAO ping-pong resume)")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePatchCalls, 200u);
        if (tx.AddMidVerified(
                g_prepareViewSsaoPingPongHook,
                kAddrPrepareViewSsaoStart,
                kBytesPrepareViewSsaoStart,
                sizeof(kBytesPrepareViewSsaoStart),
                &OnPrepareViewSsaoPingPongMid,
                "WorldRenderer::prepareView legacy SSAO ping-pong skip")) {
            tx.Commit();
            g_ssaoPingPongDropApplied.store(true, std::memory_order_release);
            okSsaoPingPongDrop = true;
        }
    }

    bool okHbaoHalfLinZDrop = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewHbaoHalfLinZStart,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (HBAO half-res linZ skip)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewHbaoHalfLinZResume,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (HBAO half-res linZ resume)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrPrepareViewHbaoHalfLinZResume,
            kBytesPrepareViewHbaoHalfLinZResume,
            sizeof(kBytesPrepareViewHbaoHalfLinZResume),
            "WorldRenderer::prepareView (HBAO half-res linZ resume)")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePatchCalls, 200u);
        if (tx.AddMidVerified(
                g_prepareViewHbaoHalfLinZHook,
                kAddrPrepareViewHbaoHalfLinZStart,
                kBytesPrepareViewHbaoHalfLinZStart,
                sizeof(kBytesPrepareViewHbaoHalfLinZStart),
                &OnPrepareViewHbaoHalfLinZMid,
                "WorldRenderer::prepareView HBAO half-res linZ skip") &&
            tx.AddInlineVerified(
                g_checkPpSettingsChangedHook,
                kAddrCheckPpSettingsChanged,
                kAddrCheckPpSettingsChangedEnd,
                kSigCheckPpSettingsChanged,
                sizeof(kSigCheckPpSettingsChanged),
                reinterpret_cast<void*>(&Hooked_CheckPostProcessSettingsChanged),
                "PostProcessSystem::checkSettingsChanged",
                true)) {
            tx.Commit();
            g_hbaoHalfLinZDropApplied.store(true, std::memory_order_release);
            okHbaoHalfLinZDrop = true;
        }
    }

    bool okSsssDrop = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewSsssHdrCount,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (SSSS HDR target count)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewSsssHdrRtvBranch,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (SSSS HDR RTV skip)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewSsssMrtRtvStart,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (SSSS 2-MRT RTV skip)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrSetupViewSsssBranch,
            kAddrSetupViewChunkBegin,
            kAddrSetupViewChunkEnd,
            "WorldRenderer::setupView (SSSS split-light gate)",
            true)) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrPrepareViewSsssHdrCount,
                kExpectedSsssHdrCount,
                kPatchedSsssHdrCount,
                sizeof(kPatchedSsssHdrCount),
                "WorldRenderer::prepareView SSSS 3rd HDR RT skip") &&
            tx.AddBytePatchVerified(
                kAddrPrepareViewSsssHdrRtvBranch,
                kExpectedSsssHdrRtvBranch,
                kPatchedSsssHdrRtvBranch,
                sizeof(kPatchedSsssHdrRtvBranch),
                "WorldRenderer::prepareView SSSS HDR RTV skip") &&
            tx.AddBytePatchVerified(
                kAddrPrepareViewSsssMrtRtvStart,
                kExpectedSsssMrtRtvStart,
                kPatchedSsssMrtRtvSkip,
                sizeof(kPatchedSsssMrtRtvSkip),
                "WorldRenderer::prepareView SSSS 2-MRT RTV skip") &&
            tx.AddBytePatchVerified(
                kAddrSetupViewSsssBranch,
                kExpectedSetupViewSsssBranch,
                kPatchedSetupViewSsssBranch,
                sizeof(kPatchedSetupViewSsssBranch),
                "WorldRenderer::setupView SSSS split-light disable")) {
            tx.Commit();
            g_ssssDropApplied.store(true, std::memory_order_release);
            okSsssDrop = true;
        }
    }

    log::Info(
        "EnginePatches: armed core patches (Mode4ClampBypass=%d @ 0x%llX, BgThrottle=%d @ 0x%llX, NetMultiPeerPace=%d @ 0x%llX, SessionStats30Hz=%d @ 0x%llX, ReadOnlyDepth=%d @ 0x%llX, SsaoPingPongDrop=%d @ 0x%llX, HbaoHalfLinZDrop=%d @ 0x%llX, SsssDrop=%d @ 0x%llX).",
        okMode4Clamp ? 1 : 0,
        static_cast<unsigned long long>(kAddrGameTimeMode4NonSimCalc),
        okBgThrottle ? 1 : 0,
        static_cast<unsigned long long>(kAddrGameTimeIsWindowVisible),
        okNetMultiPeerPace ? 1 : 0,
        static_cast<unsigned long long>(kAddrEnginePeerMultiPeerSeta),
        okSessionStatsPass ? 1 : 0,
        static_cast<unsigned long long>(kAddrSessionStatsPassLea),
        okReadOnlyDepth ? 1 : 0,
        static_cast<unsigned long long>(kAddrWorldRendererCtorRoDepth),
        okSsaoPingPongDrop ? 1 : 0,
        static_cast<unsigned long long>(kAddrPrepareViewSsaoStart),
        okHbaoHalfLinZDrop ? 1 : 0,
        static_cast<unsigned long long>(kAddrPrepareViewHbaoHalfLinZStart),
        okSsssDrop ? 1 : 0,
        static_cast<unsigned long long>(kAddrPrepareViewSsssHdrCount));

    bool okStockMbTeardown = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewHdr1MotionBlurCmp,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (HDR1 MotionBlurEnable skip)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrPrepareViewHdr1MotionBlurCmp,
            kBytesPrepareViewHdr1MbCmp,
            sizeof(kBytesPrepareViewHdr1MbCmp),
            "WorldRenderer::prepareView (HDR1 MotionBlurEnable cmp)") &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewVelTargetsStart,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (velocity target skip)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrPrepareViewVelTargetsResume,
            kAddrWorldRendererPrepareView,
            kAddrWorldRendererPrepareViewEnd,
            "WorldRenderer::prepareView (velocity target resume)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrPrepareViewVelTargetsResume,
            kBytesPrepareViewVelTargetsResume,
            sizeof(kBytesPrepareViewVelTargetsResume),
            "WorldRenderer::prepareView (velocity target resume)") &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrSetupViewMotionBlurFlagStore,
            kAddrSetupViewChunkBegin,
            kAddrSetupViewChunkEnd,
            "WorldRenderer::setupView (view+0x3279F force 0)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawRootViewPreTransparent,
            kAddrDrawRootViewStart,
            kAddrDrawRootViewEnd,
            "WorldRenderer::drawRootView (radial blur decouple)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawRootViewSmaaVelRead,
            kAddrDrawRootViewStart,
            kAddrDrawRootViewEnd,
            "WorldRenderer::drawRootView (SMAA velocity null guard)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrDrawRootViewSmaaVelNull,
            kBytesDrawRootViewSmaaVelNull,
            sizeof(kBytesDrawRootViewSmaaVelNull),
            "WorldRenderer::drawRootView (SMAA velocity null branch)") &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawRadialMotionBlur,
            kAddrDrawRadialMotionBlurEnd,
            kSigDrawRadialMotionBlur,
            sizeof(kSigDrawRadialMotionBlur),
            "PostProcess::drawRadialMotionBlur",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrGetPpsRadialBlurTex,
            kBytesGetPpsRadialBlurTex,
            sizeof(kBytesGetPpsRadialBlurTex),
            "PostProcessSystem::getRadialBlurTexture")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePatchCalls, 200u);
        if (tx.AddBytePatchVerified(
                kAddrPrepareViewHdr1MotionBlurJne,
                kExpectedPrepareViewHdr1MbJne,
                kPatchedPrepareViewHdr1MbNop,
                sizeof(kPatchedPrepareViewHdr1MbNop),
                "WorldRenderer::prepareView HDR1 MotionBlurEnable skip") &&
            tx.AddMidVerified(
                g_prepareViewVelTargetsHook,
                kAddrPrepareViewVelTargetsStart,
                kBytesPrepareViewVelTargetsStart,
                sizeof(kBytesPrepareViewVelTargetsStart),
                &OnPrepareViewVelocityTargetsMid,
                "WorldRenderer::prepareView velocity target skip") &&
            tx.AddMidVerified(
                g_setupViewMbFlagHook,
                kAddrSetupViewMotionBlurFlagStore,
                kBytesSetupViewMotionBlurFlagStore,
                sizeof(kBytesSetupViewMotionBlurFlagStore),
                &OnSetupViewMotionBlurFlagMid,
                "WorldRenderer::setupView view+0x3279F force 0") &&
            tx.AddMidVerified(
                g_drawRootViewSmaaVelHook,
                kAddrDrawRootViewSmaaVelRead,
                kBytesDrawRootViewSmaaVelRead,
                sizeof(kBytesDrawRootViewSmaaVelRead),
                &OnDrawRootViewSmaaVelGuardMid,
                "WorldRenderer::drawRootView SMAA velocity null guard") &&
            tx.AddMidVerified(
                g_drawRootViewPreTranspHook,
                kAddrDrawRootViewPreTransparent,
                kBytesDrawRootViewPreTransparent,
                sizeof(kBytesDrawRootViewPreTransparent),
                &OnDrawRootViewPreTransparentMid,
                "WorldRenderer::drawRootView decoupled wheel radial blur")) {
            tx.Commit();
            ru::events::RegisterOnCleanExit(&ReleaseAllRadialBlurScratch);
            g_stockMbTeardownApplied.store(true, std::memory_order_release);
            okStockMbTeardown = true;
        }
    }

    log::Info(
        "EnginePatches: stock motion blur teardown & wheel radial blur decouple=%d (HDR1=0x%llX, VelTargets=0x%llX, SetupViewFlag=0x%llX, SmaaGuard=0x%llX, RadialBlur=0x%llX).",
        okStockMbTeardown ? 1 : 0,
        static_cast<unsigned long long>(kAddrPrepareViewHdr1MotionBlurJne),
        static_cast<unsigned long long>(kAddrPrepareViewVelTargetsStart),
        static_cast<unsigned long long>(kAddrSetupViewMotionBlurFlagStore),
        static_cast<unsigned long long>(kAddrDrawRootViewSmaaVelRead),
        static_cast<unsigned long long>(kAddrDrawRootViewPreTransparent));
}

} // namespace ru::frostbite
