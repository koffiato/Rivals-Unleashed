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

ru::seh::FaultSite g_patchMemFault{"EnginePatches::MemoryAccess"};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid>    g_gameTimeMode4ClampHook{};
ru::NoDestruct<SafetyHookInline> g_gameTimeWindowVisibleHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewDecalVolRoDepthHook{};
std::atomic<bool>                g_enginePeerSendPatchApplied{false};
std::atomic<bool>                g_sessionStatsPassPatchApplied{false};
std::atomic<bool>                g_readOnlyDepthPatchApplied{false};
std::atomic<uint32_t>            g_activePatchCalls{0};

void MidHook_GameTimeMode4Clamp(SafetyHookContext& ctx) {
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

void MidHook_PrepareViewDecalVolRoDepth(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    if (ReadWorldRendererRoDepthFlagSeh(static_cast<uintptr_t>(ctx.rsi)) != 0u) {
        ctx.rax = (ctx.rax & ~0xFFULL) | 1ULL;
    }
}

bool __fastcall Hooked_GameTimeIsWindowVisible() {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePatchCalls);
    const bool visible = (*g_gameTimeWindowVisibleHook)
                             ? g_gameTimeWindowVisibleHook->call<bool>()
                             : true;
    if (!visible) {
        return false;
    }

    const HWND hwnd = static_cast<HWND>(ru::engine::ResolveKnownGameHwnd(nullptr));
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
                &MidHook_GameTimeMode4Clamp,
                "GameTime::tick Mode 4 avgSimFrameTime clamp bypass")) {
            tx.Commit();
            okMode4Clamp = true;
        }
    }

    bool okBgThrottle = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrGameTimeIsWindowVisible,
            kAddrGameTimeIsWindowVisibleEnd,
            kSigGameTimeIsWindowVisible,
            sizeof(kSigGameTimeIsWindowVisible),
            "fb::isWindowVisible (GameTime background 100ms cap)",
            true)) {
        auto res = SafetyHookInline::create(
            reinterpret_cast<void*>(kAddrGameTimeIsWindowVisible),
            reinterpret_cast<void*>(&Hooked_GameTimeIsWindowVisible),
            SafetyHookInline::StartDisabled);
        if (res) {
            g_gameTimeWindowVisibleHook = std::move(*res);
            if (g_gameTimeWindowVisibleHook->enable()) {
                okBgThrottle = true;
            } else {
                g_gameTimeWindowVisibleHook->reset();
            }
        }
    }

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
        "EnginePatches: armed core patches (Mode4ClampBypass=%d @ 0x%llX, BgThrottle=%d @ 0x%llX, NetMultiPeerPace=%d @ 0x%llX, SessionStats30Hz=%d @ 0x%llX, ReadOnlyDepth=%d @ 0x%llX).",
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

} // namespace ru::frostbite
