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
// WorldRenderer::drawView (.pdata 0x1406DF0C0..0x1406E2B9C):
//  1. First motionBlurEnabled check (static-frame gate):
//       0x1406E0EB4: 80 BE 9F 27 03 00 00  cmp byte ptr [rsi + 0x3279f], 0
//       0x1406E0EBB: 0F 84 93 07 00 00     je  0x1406e1654
//     Clearing [rsi + 0x3279f] = 0 here skips CalcVelocity, stencil mask, and drawMotionBlur
//     while keeping all downstream HDR buffer selectors (0x1406E1887..0x1406E1B48) pointed at
//     HDR buffer 0 (view+0x108 / view+0x00 / view+0x30) with zero copies.
//  2. CalcVelocityFromZBuffer motionBlurParams.x setup:
//       0x1406E0F4F: movss xmm0, dword ptr [rcx + 0x78]      ; wrs->MotionBlurScale
//       0x1406E0F54: mulss xmm0, dword ptr [rsi + 0x324d8]   ; * vem.MotionBlurScale
//       0x1406E0F5C: movss dword ptr [rbp + 0x198], xmm0     ; arg2+0xB8 -> cb0[6].x
//     Frostbite's straight-line unrolled 16-tap Dx11/MotionBlur PS is kept untouched: live
//     A/B GPU timestamps on RDNA2 showed dynamic adaptive-tap loops regress driving cost
//     (+0.34 ms) via 64-lane wave divergence and serialized texture fetches.

constexpr uintptr_t kAddrWorldRendererDrawViewStart = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrWorldRendererDrawViewEnd   = 0x1406E2B9CULL;
constexpr uintptr_t kAddrMotionBlurGateHook         = 0x1406E0EB4ULL;
constexpr uintptr_t kAddrCalcVelocityScaleSig       = 0x1406E0F4FULL;
constexpr uintptr_t kAddrCalcVelocityScaleHook      = 0x1406E0F5CULL;

constexpr size_t kOffWrSettings                     = 0x00C8ULL;  // WorldRenderSettings*
constexpr size_t kOffWrRacingFeatures               = 0x0168ULL;  // RacingFeatures*
constexpr size_t kOffWrRealDeltaTime                = 0x0210ULL;  // float unpaused wall-clock dt

constexpr size_t kOffWrsMotionBlurDebugView         = 0x0107ULL;  // bool
constexpr size_t kOffWrsMotionBlurGeomPass          = 0x010EULL;  // bool

constexpr size_t kOffViewIndex                      = 0x0560ULL;  // uint32_t viewIndex
constexpr size_t kOffViewCurrRenderView             = 0x05D0ULL;  // RenderView currView
constexpr size_t kOffViewPrevRenderView             = 0x0EF0ULL;  // RenderView prevView
constexpr size_t kOffViewRadialBlurEnable           = 0x324F6ULL; // uint8_t vem.RadialBlurEnable
constexpr size_t kOffViewMotionBlurEnabled          = 0x3279FULL; // uint8_t view->motionBlurEnabled

constexpr size_t kOffRenderViewTransform            = 0x0000ULL;  // float[16]
constexpr size_t kOffRenderViewDirtyFlags           = 0x0090ULL;  // uint32_t (bit 0 = matrices dirty)
constexpr size_t kOffRenderViewProjMatrix           = 0x02D0ULL;  // float[16]

// Verified in RacingFeatures::drawRadialMotionBlur (0x1406A514E..0x1406A516E):
// per-view wheel radial blur eastl::vector (begin == end means 0 spinning blurred wheels).
constexpr size_t kOffRfViewStride                   = 0x37070ULL;
constexpr size_t kOffRfRadialWheelBegin             = 0x23080ULL;
constexpr size_t kOffRfRadialWheelEnd               = 0x23088ULL;

constexpr float kVanilla30HzShutterSec              = 1.0f / 30.0f;
constexpr float kMinValidDeltaTimeSec               = 1.0e-4f;
constexpr float kMaxVelocityScaleFactor             = 12.0f; // covers up to 360 FPS cleanly
constexpr float kStaticMatrixEps                    = 1.0e-5f;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid>          g_motionBlurGateHook{};
ru::NoDestruct<SafetyHookMid>          g_calcVelocityScaleHook{};

std::atomic<bool>                      g_installed{false};
std::atomic<bool>                      g_shuttingDown{false};
std::atomic<uint32_t>                  g_activeHookCalls{0};

ru::seh::FaultSite g_faultGate{"MotionBlurFix::StaticGate"};
ru::seh::FaultSite g_faultReadDt{"MotionBlurFix::ReadRealDeltaTime"};

// ============================================================================
// Hook 1: Static-Frame Skip Gate (WorldRenderer::drawView @ 0x1406E0EB4)
// ============================================================================

bool TrySkipStaticMotionBlurSeh(uintptr_t wrAddr, uintptr_t viewAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(wrAddr) || !ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        auto* enabledPtr = reinterpret_cast<uint8_t*>(viewAddr + kOffViewMotionBlurEnabled);
        if (*enabledPtr == 0u) {
            return false;
        }

        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        // Preserve debug visualization, dynamic-mesh velocity pass, and VEM screen-space radial blur.
        if (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurDebugView) != 0u ||
            *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurGeomPass) != 0u ||
            *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewRadialBlurEnable) != 0u) {
            return false;
        }

        // Preserve per-wheel radial blur (stationary burnouts and paused Photo Mode rolling shots).
        const uint32_t viewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        if (viewIdx > 1u) {
            return false;
        }
        const uintptr_t rfAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrRacingFeatures);
        if (ru::seh::IsPlausibleUserPtr(rfAddr)) {
            const uintptr_t viewRf = rfAddr + static_cast<uintptr_t>(viewIdx) * kOffRfViewStride;
            const uintptr_t wheelBeg = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelBegin);
            const uintptr_t wheelEnd = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelEnd);
            if (wheelBeg != wheelEnd) {
                return false;
            }
        }

        const uintptr_t currRv = viewAddr + kOffViewCurrRenderView;
        const uintptr_t prevRv = viewAddr + kOffViewPrevRenderView;

        const uint32_t currDirty = *reinterpret_cast<const uint32_t*>(currRv + kOffRenderViewDirtyFlags);
        const uint32_t prevDirty = *reinterpret_cast<const uint32_t*>(prevRv + kOffRenderViewDirtyFlags);
        if (((currDirty | prevDirty) & 1u) != 0u) {
            return false;
        }

        // Compare full 4x4 world camera transform (position + orientation).
        const auto* currXf = reinterpret_cast<const float*>(currRv + kOffRenderViewTransform);
        const auto* prevXf = reinterpret_cast<const float*>(prevRv + kOffRenderViewTransform);
        for (int i = 0; i < 16; ++i) {
            const float diff = currXf[i] - prevXf[i];
            if (!std::isfinite(diff) || std::fabs(diff) > kStaticMatrixEps) {
                return false;
            }
        }

        // Compare un-jittered projection parameters (m00, m11, m22, m32; ignore SMAA jitter in m20/m21).
        const auto* currProj = reinterpret_cast<const float*>(currRv + kOffRenderViewProjMatrix);
        const auto* prevProj = reinterpret_cast<const float*>(prevRv + kOffRenderViewProjMatrix);
        static constexpr int kProjIdx[4] = {0, 5, 10, 14};
        for (int idx : kProjIdx) {
            const float diff = currProj[idx] - prevProj[idx];
            if (!std::isfinite(diff) || std::fabs(diff) > kStaticMatrixEps) {
                return false;
            }
        }

        // Zero camera motion, zero radial blur, zero wheel blur: bypass CalcVelocity + StencilMask + Gather
        // and leave downstream passes reading HDR buffer 0 directly (0.00 ms, bit-identical).
        *enabledPtr = 0u;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultGate, GetExceptionCode())) {
        return false;
    }
}

void OnMotionBlurStaticGateMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    (void)TrySkipStaticMotionBlurSeh(static_cast<uintptr_t>(ctx.r15), static_cast<uintptr_t>(ctx.rsi));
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

    static constexpr uint8_t kSigMotionBlurGate[13] = {
        0x80, 0xBE, 0x9F, 0x27, 0x03, 0x00, 0x00, // cmp byte ptr [rsi + 0x3279f], 0
        0x0F, 0x84, 0x93, 0x07, 0x00, 0x00,       // je  0x1406e1654
    };
    static constexpr uint8_t kSigCalcVelocityScale[21] = {
        0xF3, 0x0F, 0x10, 0x41, 0x78,                   // movss xmm0, dword ptr [rcx + 0x78]
        0xF3, 0x0F, 0x59, 0x86, 0xD8, 0x24, 0x03, 0x00, // mulss xmm0, dword ptr [rsi + 0x324d8]
        0xF3, 0x0F, 0x11, 0x85, 0x98, 0x01, 0x00, 0x00, // movss dword ptr [rbp + 0x198], xmm0
    };

    const bool pdataOk = ru::hooks::VerifyFunctionPdata(
        kAddrWorldRendererDrawViewStart,
        kAddrWorldRendererDrawViewEnd,
        "WorldRenderer::drawView",
        true);

    if (!pdataOk ||
        !mem::IsMemoryReadable(kAddrMotionBlurGateHook, sizeof(kSigMotionBlurGate)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrMotionBlurGateHook),
                    kSigMotionBlurGate,
                    sizeof(kSigMotionBlurGate)) != 0 ||
        !mem::IsMemoryReadable(kAddrCalcVelocityScaleSig, sizeof(kSigCalcVelocityScale)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrCalcVelocityScaleSig),
                    kSigCalcVelocityScale,
                    sizeof(kSigCalcVelocityScale)) != 0) {
        log::Warn("MotionBlurFix: WorldRenderer::drawView signature/.pdata mismatch; skipping.");
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200u);
    if (!tx.AddMid(
            g_motionBlurGateHook,
            kAddrMotionBlurGateHook,
            &OnMotionBlurStaticGateMid,
            "MotionBlurFix::StaticGate") ||
        !tx.AddMid(
            g_calcVelocityScaleHook,
            kAddrCalcVelocityScaleHook,
            &OnCalcVelocityMotionBlurScale,
            "MotionBlurFix::CalcVelocityScale")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("MotionBlurFix: armed static-frame bypass @ 0x%llX and 30 Hz shutter compensation @ 0x%llX.",
              static_cast<unsigned long long>(kAddrMotionBlurGateHook),
              static_cast<unsigned long long>(kAddrCalcVelocityScaleHook));
}

void ShutdownMotionBlurFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    g_shuttingDown.store(true, std::memory_order_release);

    if (*g_motionBlurGateHook)    (void)g_motionBlurGateHook->disable();
    if (*g_calcVelocityScaleHook) (void)g_calcVelocityScaleHook->disable();

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 1000u)) {
        if (*g_motionBlurGateHook)    g_motionBlurGateHook->reset();
        if (*g_calcVelocityScaleHook) g_calcVelocityScaleHook->reset();
    } else {
        log::Warn("MotionBlurFix: shutdown drain timed out; retaining disabled trampolines.");
    }
}

} // namespace ru::display
