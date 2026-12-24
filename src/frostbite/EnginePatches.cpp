// SPDX-License-Identifier: MIT
#include "frostbite/EnginePatches.h"
#include "frostbite/EngineSettings.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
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

ru::seh::FaultSite g_patchMemFault{"EnginePatches::MemoryAccess"};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid>    g_gameTimeMode4ClampHook{};
ru::NoDestruct<SafetyHookInline> g_gameTimeWindowVisibleHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewDecalVolRoDepthHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewSsaoPingPongHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewHbaoHalfLinZHook{};
ru::NoDestruct<SafetyHookInline> g_checkPpSettingsChangedHook{};
std::atomic<bool>                g_enginePeerSendPatchApplied{false};
std::atomic<bool>                g_sessionStatsPassPatchApplied{false};
std::atomic<bool>                g_readOnlyDepthPatchApplied{false};
std::atomic<bool>                g_ssaoPingPongDropApplied{false};
std::atomic<bool>                g_ssaoPingPongSkipLogged{false};
std::atomic<bool>                g_hbaoHalfLinZDropApplied{false};
std::atomic<bool>                g_hbaoHalfLinZSkipLogged{false};
std::atomic<bool>                g_ssssDropApplied{false};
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
}

} // namespace ru::frostbite
