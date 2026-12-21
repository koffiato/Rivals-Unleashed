// SPDX-License-Identifier: MIT
#include "display/HudScalingFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// UICppScreen::setupViewport (chained .pdata chunk 0x14037CA54..0x14037CBC6):
// ScaleUpAndKeepAspectRatio branch at 0x14037CAA2 checks W > H instead of W > layoutW, clobbers
// layoutW (xmm1), and divides W / H (aspect ratio) instead of W / layoutW, shrinking UI at 4K
// (2160x1215 virtual instead of 1920x1080) and clipping 6.25%-10% horizontally on 16:10 displays.
constexpr uintptr_t kAddrUICppScreenSetupChunkStart = 0x14037CA54ULL;
constexpr uintptr_t kAddrUICppScreenSetupChunkEnd   = 0x14037CBC6ULL;
constexpr uintptr_t kAddrUICppScreenSetupSite       = 0x14037CAA2ULL;
constexpr uintptr_t kAddrUICppScreenSetupResume     = 0x14037CAD1ULL;

// WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418):
// Allocates m_uiFullResOverlayRts (color-only RGBA8_UNORM, hasDepth=0) using scaled internal
// dimensions ([rbx+0x329B0]/[rbx+0x329B4]) instead of native display dimensions, causing the
// Scaleform HUD to scale with ResolutionScale.
constexpr uintptr_t kAddrPrepareViewStart             = 0x1406CA210ULL;
constexpr uintptr_t kAddrPrepareViewEnd               = 0x1406CD418ULL;
constexpr uintptr_t kAddrPrepareViewHudOverlayRtSite  = 0x1406CD2A6ULL;

// PostProcessSystem::drawTonemap (.pdata 0x1405CE8B0..0x1405CF21A):
// Chromostereopsis CA divides raw pixel offset ([rbx+0x98]) by W_int ([rdi+0x10] = 1/W_int) into
// cb0[33].y (swizzled .yyyy by all 96 Combine shaders), weakening CA by 50% at 4K and halving CA
// on 200% SSAA Photo Mode captures relative to live preview.
constexpr uintptr_t kAddrDrawTonemapStart           = 0x1405CE8B0ULL;
constexpr uintptr_t kAddrDrawTonemapEnd             = 0x1405CF21AULL;
constexpr uintptr_t kAddrDrawTonemapCaSite          = 0x1405CEC36ULL;


static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
std::atomic<uint32_t>         g_activeHudScaleCalls{0};
ru::NoDestruct<SafetyHookMid> g_uiViewportScaleMidHook{};
ru::NoDestruct<SafetyHookMid> g_prepareViewHudRtMidHook{};
ru::NoDestruct<SafetyHookMid> g_drawTonemapCaMidHook{};
bool g_uiViewportScaleHooked  = false;
bool g_prepareViewHudRtHooked = false;
bool g_drawTonemapCaHooked    = false;

void OnUICppScreenSetupViewportMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHudScaleCalls);
    const float w       = ctx.xmm3.f32[0];
    const float h       = ctx.xmm2.f32[0];
    const float layoutW = ctx.xmm1.f32[0];
    const float layoutH = ctx.xmm4.f32[0];
    if (std::isfinite(w) && std::isfinite(h) &&
        std::isfinite(layoutW) && std::isfinite(layoutH) &&
        layoutW > 0.0f && layoutH > 0.0f &&
        w > layoutW && h > layoutH) {
        const float scaleX = w / layoutW;
        const float scaleY = h / layoutH;
        const float scale  = (scaleX < scaleY) ? scaleX : scaleY;
        if (std::isfinite(scale) && scale > 0.0f) {
            const float invScale = 1.0f / scale;
            ctx.xmm3.f32[0] = w * invScale;
            ctx.xmm2.f32[0] = h * invScale;
        }
    }
    ctx.rip = kAddrUICppScreenSetupResume;
}

void OnPrepareViewHudOverlayRtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHudScaleCalls);
    // At 0x1406CD2A6 in WorldRenderer::prepareView:
    //   rcx = g_renderDevice (0x141D37498)
    //   [rbp + 0x300] = RenderTargetSetDesc (+0x04 = width, +0x08 = height)
    // Dx11RenderDevice::getScreenInfo(0) (0x1405EF970) returns [rcx + 0x38] + 0x20
    // (+0x00 = native display width, +0x04 = native display height).
    if (!ru::seh::IsPlausibleAlignedPtr(ctx.rcx, 8u) ||
        !ru::seh::IsPlausibleUserPtr(ctx.rbp + 0x300ULL)) {
        return;
    }
    uintptr_t screensPtr = 0;
    uint32_t screenW = 0;
    uint32_t screenH = 0;
    if (!ru::seh::SafeReadPtr(ctx.rcx + 0x38ULL, screensPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(screensPtr, 8u) ||
        !ru::seh::SafeReadU32(screensPtr + 0x20ULL, screenW) ||
        !ru::seh::SafeReadU32(screensPtr + 0x24ULL, screenH) ||
        screenW < 320u || screenH < 200u || screenW > 16384u || screenH > 16384u) {
        return;
    }

    uint32_t prevW = 0;
    uint32_t prevH = 0;
    (void)ru::seh::SafeReadU32(ctx.rbp + 0x304ULL, prevW);
    (void)ru::seh::SafeReadU32(ctx.rbp + 0x308ULL, prevH);
    if (prevW != screenW || prevH != screenH) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(ctx.rbp + 0x304ULL, screenW);
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(ctx.rbp + 0x308ULL, screenH);
        ru::log::Debug(
            "HudScalingFix: Overrode m_uiFullResOverlayRts dimensions %ux%u -> %ux%u (native display).",
            prevW,
            prevH,
            screenW,
            screenH);
    }
}

void OnDrawTonemapCaMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHudScaleCalls);
    const float rawOffset = ctx.xmm0.f32[0];
    if (!std::isfinite(rawOffset) || rawOffset == 0.0f) {
        return;
    }
    float invW = 0.0f;
    if (!ru::seh::SafeReadF32(ctx.rdi + 0x10ULL, invW) ||
        !std::isfinite(invW) || invW <= 1e-6f || invW >= 0.05f) {
        return;
    }
    // Scale raw pixel offset relative to 1920px baseline so cb0[33].y = offset / 1920.0f
    // regardless of output resolution or ResolutionScale (150%/200% SSAA Photo Mode parity).
    const float wInt  = 1.0f / invW;
    const float scale = (std::clamp)(wInt / 1920.0f, 0.25f, 8.0f);
    ctx.xmm0.f32[0]   = rawOffset * scale;
}


} // namespace

void InstallHudScalingFix() {
    // Fix UICppScreen::setupViewport (0x14037CAA2) aspect-ratio typo (W / H instead of W / layoutW)
    // that shrinks UI at 4K and clips 6.25%-10% horizontally on 16:10 displays.
    if (!g_uiViewportScaleHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigUICppScreenSetup[13] = {
            0x0F, 0x2F, 0xDA,             // comiss xmm3, xmm2
            0x76, 0x2A,                   // jbe    0x14037cad1
            0x0F, 0x2F, 0xD4,             // comiss xmm2, xmm4
            0x76, 0x25,                   // jbe    0x14037cad1
            0x0F, 0x28, 0xC3,             // movaps xmm0, xmm3
        };
        static constexpr uint8_t kSigUICppScreenResume[4] = {
            0x49, 0x8B, 0x46, 0x10,       // mov rax, qword ptr [r14 + 0x10]
        };
        const bool pdataOk = ru::hooks::VerifyFunctionPdataContaining(
            kAddrUICppScreenSetupSite,
            kAddrUICppScreenSetupChunkStart,
            kAddrUICppScreenSetupChunkEnd,
            "UICppScreen::setupViewport",
            true);
        const bool resumeOk =
            ru::mem::IsMemoryReadable(kAddrUICppScreenSetupResume, sizeof(kSigUICppScreenResume)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrUICppScreenSetupResume),
                kSigUICppScreenResume,
                sizeof(kSigUICppScreenResume)) == 0;
        if (pdataOk && resumeOk) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeHudScaleCalls, 200);
            if (tx.AddMidVerified(
                    g_uiViewportScaleMidHook,
                    kAddrUICppScreenSetupSite,
                    kSigUICppScreenSetup,
                    sizeof(kSigUICppScreenSetup),
                    &OnUICppScreenSetupViewportMid,
                    "UICppScreen::setupViewport scale-up")) {
                tx.Commit();
                g_uiViewportScaleHooked = true;
                ru::log::Info("HudScalingFix: Installed UICppScreen::setupViewport 4K/16:10 scaling fix at 0x%llX.",
                              static_cast<unsigned long long>(kAddrUICppScreenSetupSite));
            } else {
                tx.Rollback();
                ru::log::Warn("HudScalingFix: Failed to install UICppScreen::setupViewport scaling fix.");
            }
        } else {
            ru::log::Warn("HudScalingFix: .pdata or resume mismatch for UICppScreen::setupViewport; skipping.");
        }
    }

    // Keep WorldRenderer::prepareView's color-only m_uiFullResOverlayRts at native display
    // resolution instead of scaled internal resolution so the HUD stays crisp regardless of
    // ResolutionScale.
    if (!g_prepareViewHudRtHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigPrepareViewHudOverlayRt[17] = {
            0x4C, 0x8D, 0x85, 0x00, 0x03, 0x00, 0x00, // lea  r8, [rbp + 0x300]
            0x48, 0x8B, 0x56, 0x10,                   // mov  rdx, qword ptr [rsi + 0x10]
            0xFF, 0x90, 0x80, 0x00, 0x00, 0x00,       // call qword ptr [rax + 0x80]
        };
        if (ru::hooks::VerifyFunctionPdataContaining(
                kAddrPrepareViewHudOverlayRtSite,
                kAddrPrepareViewStart,
                kAddrPrepareViewEnd,
                "WorldRenderer::prepareView",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeHudScaleCalls, 200);
            if (tx.AddMidVerified(
                    g_prepareViewHudRtMidHook,
                    kAddrPrepareViewHudOverlayRtSite,
                    kSigPrepareViewHudOverlayRt,
                    sizeof(kSigPrepareViewHudOverlayRt),
                    &OnPrepareViewHudOverlayRtMid,
                    "WorldRenderer::prepareView HUD overlay RT")) {
                tx.Commit();
                g_prepareViewHudRtHooked = true;
                ru::log::Info(
                    "HudScalingFix: Installed WorldRenderer::prepareView native-res HUD RT fix at 0x%llX.",
                    static_cast<unsigned long long>(kAddrPrepareViewHudOverlayRtSite));
            } else {
                tx.Rollback();
                ru::log::Warn("HudScalingFix: Failed to install WorldRenderer::prepareView native-res HUD RT fix.");
            }
        } else {
            ru::log::Warn("HudScalingFix: .pdata mismatch for WorldRenderer::prepareView; skipping HUD RT fix.");
        }
    }

    // Make PostProcessSystem::drawTonemap Chromostereopsis CA resolution- and ResolutionScale-invariant
    // (1920px baseline) so 4K and 150%/200% SSAA Photo Mode captures preserve preview dispersion.
    if (!g_drawTonemapCaHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigDrawTonemapCa[13] = {
            0x0F, 0x28, 0xD0,             // movaps xmm2, xmm0
            0xF3, 0x0F, 0x59, 0x47, 0x14, // mulss  xmm0, dword ptr [rdi + 0x14]
            0xF3, 0x0F, 0x59, 0x57, 0x10, // mulss  xmm2, dword ptr [rdi + 0x10]
        };
        if (ru::hooks::VerifyFunctionPdataContaining(
                kAddrDrawTonemapCaSite,
                kAddrDrawTonemapStart,
                kAddrDrawTonemapEnd,
                "PostProcessSystem::drawTonemap",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeHudScaleCalls, 200);
            if (tx.AddMidVerified(
                    g_drawTonemapCaMidHook,
                    kAddrDrawTonemapCaSite,
                    kSigDrawTonemapCa,
                    sizeof(kSigDrawTonemapCa),
                    &OnDrawTonemapCaMid,
                    "PostProcessSystem::drawTonemap Chromostereopsis CA")) {
                tx.Commit();
                g_drawTonemapCaHooked = true;
                ru::log::Info("HudScalingFix: Installed drawTonemap Chromostereopsis CA resolution-scaling fix at 0x%llX.",
                              static_cast<unsigned long long>(kAddrDrawTonemapCaSite));
            } else {
                tx.Rollback();
                ru::log::Warn("HudScalingFix: Failed to install drawTonemap CA scaling fix.");
            }
        } else {
            ru::log::Warn("HudScalingFix: .pdata mismatch for PostProcessSystem::drawTonemap; skipping CA fix.");
        }
    }
}

} // namespace ru::display
