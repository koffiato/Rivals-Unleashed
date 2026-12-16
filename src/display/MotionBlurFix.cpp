// SPDX-License-Identifier: MIT
#include "display/MotionBlurFix.h"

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

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================
//
// 1. WorldRenderer::draw (.pdata 0x1406D60A0..0x1406D60D9):
//    Calls WorldRenderer::buildDrawPasses (0x1406ED890) at 0x1406D60E1 BEFORE WorldRenderer::drawView.
//    WorldRenderer::buildDrawPasses reads view+0x3279F (motionBlurEnabled) at 4 sites:
//      - 0x1406EDF23: worldVelocity pass (+0x60)
//      - 0x1406EE983: bakes view+0x08 (HDR 1) vs view+0x00 (HDR 0) into worldMainTransparent (+0x50)
//      - 0x1406EF9A8: worldMotionBlurMask pass (+0xF8)
//      - 0x1406EFBCA: bakes HDR 1 vs HDR 0 into worldFgTransparent (+0xF0)
//    ShaderSystem::bindTargetAndConstants (0x1405FF530) unconditionally calls OMSetRenderTargets
//    with the IRenderTargetSet* baked during buildDrawPasses, overriding drawView's current target.
//    Clearing view+0x3279F = 0 in WorldRenderer::draw BEFORE buildDrawPasses ensures buildDrawPasses
//    and drawView agree on HDR buffer 0 (keeping worldMainTransparent car glass/water/particles and
//    worldFgTransparent flares visible) while also skipping worldVelocity/worldMotionBlurMask build.
//
// 2. WorldRenderer::drawView (.pdata 0x1406DF0C0..0x1406E2B9C):
//    CalcVelocityFromZBuffer motionBlurParams.x setup:
//      0x1406E0F4F: movss xmm0, dword ptr [rcx + 0x78]      ; wrs->MotionBlurScale
//      0x1406E0F54: mulss xmm0, dword ptr [rsi + 0x324d8]   ; * vem.MotionBlurScale
//      0x1406E0F5C: movss dword ptr [rbp + 0x198], xmm0     ; arg2+0xB8 -> cb0[6].x
//    Frostbite's straight-line unrolled 16-tap Dx11/MotionBlur PS is kept untouched: live
//    A/B GPU timestamps on RDNA2 showed dynamic adaptive-tap loops regress driving cost
//    (+0.34 ms) via 64-lane wave divergence and serialized texture fetches.

constexpr uintptr_t kAddrWorldRendererDrawStart     = 0x1406D60A0ULL;
constexpr uintptr_t kAddrWorldRendererDrawEnd       = 0x1406D60D9ULL;
constexpr uintptr_t kAddrWorldRendererBuildCall     = 0x1406D60E1ULL;

constexpr uintptr_t kAddrWorldRendererDrawViewStart = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrWorldRendererDrawViewEnd   = 0x1406E2B9CULL;
constexpr uintptr_t kAddrCalcVelocityScaleSig       = 0x1406E0F4FULL;
constexpr uintptr_t kAddrCalcVelocityScaleHook      = 0x1406E0F5CULL;

constexpr size_t kOffWrSettings                     = 0x00C8ULL;  // WorldRenderSettings*
constexpr size_t kOffWrRacingFeatures               = 0x0168ULL;  // RacingFeatures*
constexpr size_t kOffWrRealDeltaTime                = 0x0210ULL;  // float unpaused wall-clock dt
constexpr size_t kOffWrViewCount                    = 0x0214ULL;  // uint32_t active view count (verified @ 0x1406D6144 / 0x1406D6726)
constexpr size_t kOffWrViews                        = 0x0280ULL;  // WorldRendererView m_views[] (verified @ 0x1406D6739)
constexpr size_t kOffWrViewStride                   = 0x32A00ULL; // sizeof(WorldRendererView) (verified @ 0x1406D6743)
constexpr uint32_t kMaxWorldRendererViews           = 2u;

constexpr size_t kOffWrsMotionBlurDebugView         = 0x0107ULL;  // bool
constexpr size_t kOffWrsMotionBlurGeomPass          = 0x010EULL;  // bool
constexpr size_t kOffWrsRenderEnable                = 0x0113ULL;  // bool (WorldRenderer::draw gate @ 0x1406D60CC)

constexpr size_t kOffViewIndex                      = 0x0560ULL;  // uint32_t viewIndex
constexpr size_t kOffViewCurrRenderView             = 0x05D0ULL;  // RenderView currView
constexpr size_t kOffViewPrevRenderView             = 0x0EF0ULL;  // RenderView prevView
constexpr size_t kOffViewIsCameraCut                = 0x1810ULL;  // uint8_t isCameraCut
constexpr size_t kOffViewRadialBlurEnable           = 0x324F6ULL; // uint8_t vem.RadialBlurEnable
constexpr size_t kOffViewMotionBlurEnabled          = 0x3279FULL; // uint8_t view->motionBlurEnabled

// Verified RenderView un-jittered projection parameters (RenderView::updateMatrices @ 0x1405B22C0).
// Comparing raw un-jittered inputs instead of cached ProjMatrix (+0x2D0) avoids dirtyFlags (+0x90 & 1)
// rejections when SMAA T2x calls RenderView::setJitterOffset (+0x40) on stationary frames.
constexpr size_t kOffRenderViewTransform            = 0x0000ULL;  // float[16]
constexpr size_t kOffRenderViewProjType             = 0x0060ULL;  // uint32_t projectionType
constexpr size_t kOffRenderViewFovY                 = 0x0064ULL;  // float fovY
constexpr size_t kOffRenderViewNearPlane            = 0x006CULL;  // float nearPlane
constexpr size_t kOffRenderViewFarPlane             = 0x0070ULL;  // float farPlane
constexpr size_t kOffRenderViewAspectRatio          = 0x0074ULL;  // float aspectRatio
constexpr size_t kOffRenderViewOrthoWidth           = 0x0078ULL;  // float orthoWidth
constexpr size_t kOffRenderViewOrthoHeight          = 0x007CULL;  // float orthoHeight
constexpr size_t kOffRenderViewFrustumOffsetX       = 0x0080ULL;  // float frustumOffsetX
constexpr size_t kOffRenderViewFrustumOffsetY       = 0x0084ULL;  // float frustumOffsetY
constexpr size_t kOffRenderViewUseObliqueClip       = 0x0088ULL;  // uint8_t useObliqueClipPlane
constexpr size_t kOffRenderViewFlipZ                = 0x0089ULL;  // uint8_t flipZ

// Verified in RacingFeatures::drawRadialMotionBlur (0x1406A514E..0x1406A516E):
// per-view wheel radial blur eastl::vector (begin == end means 0 spinning blurred wheels).
constexpr size_t kOffRfViewStride                   = 0x37070ULL;
constexpr size_t kOffRfRadialWheelBegin             = 0x23080ULL;
constexpr size_t kOffRfRadialWheelEnd               = 0x23088ULL;

constexpr float kVanilla30HzShutterSec              = 1.0f / 30.0f;
constexpr float kMinValidDeltaTimeSec               = 1.0e-4f;
constexpr float kMaxVelocityScaleFactor             = 12.0f; // covers up to 360 FPS cleanly
constexpr float kStaticMatrixEps                    = 1.0e-5f;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookInline>       g_worldRendererDrawHook{};
ru::NoDestruct<SafetyHookMid>          g_calcVelocityScaleHook{};

std::atomic<bool>                      g_installed{false};
std::atomic<bool>                      g_shuttingDown{false};
std::atomic<uint32_t>                  g_activeHookCalls{0};

ru::seh::FaultSite g_faultGate{"MotionBlurFix::StaticGate"};
ru::seh::FaultSite g_faultReadDt{"MotionBlurFix::ReadRealDeltaTime"};

// ============================================================================
// Hook 1: Pre-buildDrawPasses Static-Frame Skip (WorldRenderer::draw @ 0x1406D60A0)
// ============================================================================

bool FloatsMatchWithinEps(float a, float b) noexcept {
    const float diff = a - b;
    return std::isfinite(diff) && std::fabs(diff) <= kStaticMatrixEps;
}

bool RenderViewsMatchUnjittered(uintptr_t currRv, uintptr_t prevRv) noexcept {
    // Compare full 4x4 world camera transform (position + orientation).
    const auto* currXf = reinterpret_cast<const float*>(currRv + kOffRenderViewTransform);
    const auto* prevXf = reinterpret_cast<const float*>(prevRv + kOffRenderViewTransform);
    for (int i = 0; i < 16; ++i) {
        if (!FloatsMatchWithinEps(currXf[i], prevXf[i])) {
            return false;
        }
    }

    // Compare all un-jittered projection inputs (ignoring SMAA jitter at +0x40..+0x4F).
    if (*reinterpret_cast<const uint32_t*>(currRv + kOffRenderViewProjType) !=
        *reinterpret_cast<const uint32_t*>(prevRv + kOffRenderViewProjType)) {
        return false;
    }
    if (*reinterpret_cast<const uint8_t*>(currRv + kOffRenderViewUseObliqueClip) !=
        *reinterpret_cast<const uint8_t*>(prevRv + kOffRenderViewUseObliqueClip) ||
        *reinterpret_cast<const uint8_t*>(currRv + kOffRenderViewFlipZ) !=
        *reinterpret_cast<const uint8_t*>(prevRv + kOffRenderViewFlipZ)) {
        return false;
    }

    static constexpr size_t kProjFloatOffsets[8] = {
        kOffRenderViewFovY,
        kOffRenderViewNearPlane,
        kOffRenderViewFarPlane,
        kOffRenderViewAspectRatio,
        kOffRenderViewOrthoWidth,
        kOffRenderViewOrthoHeight,
        kOffRenderViewFrustumOffsetX,
        kOffRenderViewFrustumOffsetY,
    };
    for (size_t off : kProjFloatOffsets) {
        if (!FloatsMatchWithinEps(
                *reinterpret_cast<const float*>(currRv + off),
                *reinterpret_cast<const float*>(prevRv + off))) {
            return false;
        }
    }
    return true;
}

void TrySkipStaticMotionBlurAllViewsSeh(uintptr_t wrAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(wrAddr)) {
        return;
    }
    __try {
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return;
        }
        if (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsRenderEnable) == 0u) {
            return;
        }
        // Preserve debug visualization and dynamic-mesh velocity pass.
        if (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurDebugView) != 0u ||
            *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurGeomPass) != 0u) {
            return;
        }

        const uint32_t rawViewCount = *reinterpret_cast<const uint32_t*>(wrAddr + kOffWrViewCount);
        const uint32_t viewCount = (rawViewCount <= kMaxWorldRendererViews) ? rawViewCount : kMaxWorldRendererViews;
        if (viewCount == 0u) {
            return;
        }

        const uintptr_t rfAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrRacingFeatures);
        const bool hasRf = ru::seh::IsPlausibleUserPtr(rfAddr);

        for (uint32_t v = 0u; v < viewCount; ++v) {
            const uintptr_t viewAddr = wrAddr + kOffWrViews + static_cast<uintptr_t>(v) * kOffWrViewStride;
            auto* enabledPtr = reinterpret_cast<uint8_t*>(viewAddr + kOffViewMotionBlurEnabled);
            if (*enabledPtr == 0u) {
                continue;
            }
            if (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut) != 0u ||
                *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewRadialBlurEnable) != 0u) {
                continue;
            }

            // Preserve per-wheel radial blur (stationary burnouts and paused Photo Mode rolling shots).
            const uint32_t viewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
            if (viewIdx >= kMaxWorldRendererViews) {
                continue;
            }
            if (hasRf) {
                const uintptr_t viewRf = rfAddr + static_cast<uintptr_t>(viewIdx) * kOffRfViewStride;
                const uintptr_t wheelBeg = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelBegin);
                const uintptr_t wheelEnd = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelEnd);
                if (wheelBeg != wheelEnd) {
                    continue;
                }
            }

            if (!RenderViewsMatchUnjittered(viewAddr + kOffViewCurrRenderView, viewAddr + kOffViewPrevRenderView)) {
                continue;
            }

            // Zero camera motion, zero radial blur, zero wheel blur: clear motionBlurEnabled BEFORE
            // WorldRenderer::buildDrawPasses runs so worldMainTransparent (+0x50), worldFgTransparent
            // (+0xF0), and all drawView passes consistently target HDR buffer 0 with zero extra copies.
            *enabledPtr = 0u;
        }
    } __except (ru::seh::RecordFaultFilter(g_faultGate, GetExceptionCode())) {
    }
}

void __fastcall Hooked_WorldRendererDraw(void* self, void* arg2) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        TrySkipStaticMotionBlurAllViewsSeh(reinterpret_cast<uintptr_t>(self));
    }
    g_worldRendererDrawHook->call<void>(self, arg2);
}

// ============================================================================
// Hook 2: High-FPS 30 Hz Shutter Compensation (WorldRenderer::drawView @ 0x1406E0F5C)
// ============================================================================

bool ReadRealDeltaTimeSeh(uintptr_t worldRendererAddr, float& outDt) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldRendererAddr)) {
        return false;
    }
    __try {
        outDt = *reinterpret_cast<const float*>(worldRendererAddr + kOffWrRealDeltaTime);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultReadDt, GetExceptionCode())) {
        return false;
    }
}

void OnCalcVelocityMotionBlurScale(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const float baseScale = ctx.xmm0.f32[0];
    if (!std::isfinite(baseScale) || baseScale <= 0.0f) {
        return;
    }

    float dt = 0.0f;
    if (!ReadRealDeltaTimeSeh(ctx.r15, dt) || !std::isfinite(dt) || dt < kMinValidDeltaTimeSec) {
        return;
    }

    if (dt >= kVanilla30HzShutterSec) {
        return;
    }

    const float factor = std::clamp(kVanilla30HzShutterSec / dt, 1.0f, kMaxVelocityScaleFactor);
    ctx.xmm0.f32[0] = baseScale * factor;
}

} // namespace

void InstallMotionBlurFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    static constexpr uint8_t kSigWorldRendererDraw[20] = {
        0x4C, 0x8B, 0xDC,                               // mov r11, rsp
        0x56,                                           // push rsi
        0x41, 0x56,                                     // push r14
        0x48, 0x81, 0xEC, 0xA8, 0x01, 0x00, 0x00,       // sub rsp, 0x1a8
        0x48, 0x8B, 0x05, 0xCC, 0x30, 0x34, 0x01,       // mov rax, qword ptr [rip + 0x13430cc]
    };
    static constexpr uint8_t kSigBuildDrawPassesCall[5] = {
        0xE8, 0xAA, 0x77, 0x01, 0x00,                   // call WorldRenderer::buildDrawPasses (0x1406ED890)
    };
    static constexpr uint8_t kSigCalcVelocityScale[21] = {
        0xF3, 0x0F, 0x10, 0x41, 0x78,                   // movss xmm0, dword ptr [rcx + 0x78]
        0xF3, 0x0F, 0x59, 0x86, 0xD8, 0x24, 0x03, 0x00, // mulss xmm0, dword ptr [rsi + 0x324d8]
        0xF3, 0x0F, 0x11, 0x85, 0x98, 0x01, 0x00, 0x00, // movss dword ptr [rbp + 0x198], xmm0
    };

    const bool drawPdataOk = ru::hooks::VerifyFunctionPdata(
        kAddrWorldRendererDrawStart,
        kAddrWorldRendererDrawEnd,
        "WorldRenderer::draw",
        true);
    const bool drawViewPdataOk = ru::hooks::VerifyFunctionPdata(
        kAddrWorldRendererDrawViewStart,
        kAddrWorldRendererDrawViewEnd,
        "WorldRenderer::drawView",
        true);

    if (!drawPdataOk ||
        !drawViewPdataOk ||
        !mem::IsMemoryReadable(kAddrWorldRendererDrawStart, sizeof(kSigWorldRendererDraw)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrWorldRendererDrawStart),
                    kSigWorldRendererDraw,
                    sizeof(kSigWorldRendererDraw)) != 0 ||
        !mem::IsMemoryReadable(kAddrWorldRendererBuildCall, sizeof(kSigBuildDrawPassesCall)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrWorldRendererBuildCall),
                    kSigBuildDrawPassesCall,
                    sizeof(kSigBuildDrawPassesCall)) != 0 ||
        !mem::IsMemoryReadable(kAddrCalcVelocityScaleSig, sizeof(kSigCalcVelocityScale)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrCalcVelocityScaleSig),
                    kSigCalcVelocityScale,
                    sizeof(kSigCalcVelocityScale)) != 0) {
        log::Warn("MotionBlurFix: WorldRenderer::draw/drawView signature/.pdata mismatch; skipping.");
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200u);
    if (!tx.AddInline(
            g_worldRendererDrawHook,
            kAddrWorldRendererDrawStart,
            &Hooked_WorldRendererDraw,
            "MotionBlurFix::WorldRendererDrawStaticGate") ||
        !tx.AddMid(
            g_calcVelocityScaleHook,
            kAddrCalcVelocityScaleHook,
            &OnCalcVelocityMotionBlurScale,
            "MotionBlurFix::CalcVelocityScale")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("MotionBlurFix: armed pre-buildDrawPasses static bypass @ 0x%llX and 30 Hz shutter compensation @ 0x%llX.",
              static_cast<unsigned long long>(kAddrWorldRendererDrawStart),
              static_cast<unsigned long long>(kAddrCalcVelocityScaleHook));
}

void ShutdownMotionBlurFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    g_shuttingDown.store(true, std::memory_order_release);

    if (*g_worldRendererDrawHook) (void)g_worldRendererDrawHook->disable();
    if (*g_calcVelocityScaleHook) (void)g_calcVelocityScaleHook->disable();

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 1000u)) {
        if (*g_worldRendererDrawHook) g_worldRendererDrawHook->reset();
        if (*g_calcVelocityScaleHook) g_calcVelocityScaleHook->reset();
    } else {
        log::Warn("MotionBlurFix: shutdown drain timed out; retaining disabled trampolines.");
    }
}

} // namespace ru::display
