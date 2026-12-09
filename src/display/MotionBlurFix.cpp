// SPDX-License-Identifier: MIT
#include "display/MotionBlurFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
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

// Verified against NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000, ASLR off):
//   WorldRenderer::drawView .pdata: 0x1406DF0C0..0x1406E2B9C (root unwind entry)
//   CalcVelocityFromZBuffer motionBlurParams.x setup:
//     0x1406E0F4F  F3 0F 10 41 78           movss xmm0, dword ptr [rcx + 0x78]      ; wrs->MotionBlurScale
//     0x1406E0F54  F3 0F 59 86 D8 24 03 00  mulss xmm0, dword ptr [rsi + 0x324d8]   ; * vem.MotionBlurScale
//     0x1406E0F5C  F3 0F 11 85 98 01 00 00  movss dword ptr [rbp + 0x198], xmm0     ; arg2+0xB8 -> cb0[6].x
//   Live registers at 0x1406E0F5C:
//     r15  = WorldRenderer* (dereferenced at 0x1406E0F0D: mov rcx, [r15 + 0xc8])
//     rcx  = WorldRenderSettings*
//     rsi  = WorldRendererView*
//     xmm0 = wrs->MotionBlurScale * view->vem.MotionBlurScale
//   WorldRenderer + 0x210 = unpaused wall-clock realDeltaTime (from Main+0x70 GameTime+0x58
//   via 0x1403B5F30 -> GameRenderer+0x128 -> WorldRenderModule::render -> RenderParams+0x10).
constexpr uintptr_t kAddrWorldRendererDrawViewStart = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrWorldRendererDrawViewEnd   = 0x1406E2B9CULL;
constexpr uintptr_t kAddrCalcVelocityScaleSig       = 0x1406E0F4FULL;
constexpr uintptr_t kAddrCalcVelocityScaleHook      = 0x1406E0F5CULL;
constexpr size_t    kOffWorldRendererRealDeltaTime  = 0x210ULL;

constexpr float kVanilla30HzShutterSec  = 1.0f / 30.0f;
constexpr float kMinValidDeltaTimeSec   = 1.0e-4f;
constexpr float kMaxVelocityScaleFactor = 12.0f; // covers up to 360 FPS cleanly

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_calcVelocityScaleHook{};
std::atomic<bool>             g_installed{false};
std::atomic<uint32_t>         g_activeHookCalls{0};
std::atomic<float>            g_shutterOverrideSec{0.0f};

ru::seh::FaultSite g_readRealDtFault{"MotionBlurFix::ReadRealDeltaTime"};

bool VerifyDrawViewPdataBounds() noexcept {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(
        static_cast<DWORD64>(kAddrWorldRendererDrawViewStart), &imageBase, nullptr);
    if (!rf || imageBase == 0) {
        return false;
    }
    const uintptr_t actualStart = static_cast<uintptr_t>(imageBase) + rf->BeginAddress;
    const uintptr_t actualEnd   = static_cast<uintptr_t>(imageBase) + rf->EndAddress;
    return actualStart == kAddrWorldRendererDrawViewStart &&
           actualEnd == kAddrWorldRendererDrawViewEnd;
}

bool ReadRealDeltaTimeSeh(uintptr_t worldRendererAddr, float& outDt) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldRendererAddr)) {
        return false;
    }
    __try {
        outDt = *reinterpret_cast<const float*>(worldRendererAddr + kOffWorldRendererRealDeltaTime);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_readRealDtFault, GetExceptionCode())) {
        return false;
    }
}

void OnCalcVelocityMotionBlurScale(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    const float baseScale = ctx.xmm0.f32[0];
    if (!std::isfinite(baseScale) || baseScale <= 0.0f) {
        return;
    }

    float dt = 0.0f;
    if (!ReadRealDeltaTimeSeh(ctx.r15, dt) || !std::isfinite(dt) || dt < kMinValidDeltaTimeSec) {
        return;
    }

    const float overrideShutter = g_shutterOverrideSec.load(std::memory_order_acquire);
    float factor = 1.0f;
    if (std::isfinite(overrideShutter) && overrideShutter > 0.0f) {
        factor = std::clamp(overrideShutter / dt, 0.0f, kMaxVelocityScaleFactor);
    } else if (dt < kVanilla30HzShutterSec) {
        factor = std::clamp(kVanilla30HzShutterSec / dt, 1.0f, kMaxVelocityScaleFactor);
    } else {
        return;
    }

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

    static constexpr uint8_t kSigCalcVelocityScale[21] = {
        0xF3, 0x0F, 0x10, 0x41, 0x78,                   // movss xmm0, dword ptr [rcx + 0x78]
        0xF3, 0x0F, 0x59, 0x86, 0xD8, 0x24, 0x03, 0x00, // mulss xmm0, dword ptr [rsi + 0x324d8]
        0xF3, 0x0F, 0x11, 0x85, 0x98, 0x01, 0x00, 0x00, // movss dword ptr [rbp + 0x198], xmm0
    };

    if (!VerifyDrawViewPdataBounds() ||
        !mem::IsMemoryReadable(kAddrCalcVelocityScaleSig, sizeof(kSigCalcVelocityScale)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrCalcVelocityScaleSig),
                    kSigCalcVelocityScale,
                    sizeof(kSigCalcVelocityScale)) != 0) {
        log::Warn("MotionBlurFix: WorldRenderer::drawView signature/.pdata mismatch at 0x%llX; skipping.",
                  static_cast<unsigned long long>(kAddrCalcVelocityScaleSig));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 100);
    if (!tx.AddMid(
            g_calcVelocityScaleHook,
            kAddrCalcVelocityScaleHook,
            &OnCalcVelocityMotionBlurScale,
            "MotionBlurFix::CalcVelocityScale")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("MotionBlurFix: armed velocity shutter-compensation mid-hook @ 0x%llX (30 Hz shutter equivalence).",
              static_cast<unsigned long long>(kAddrCalcVelocityScaleHook));
}

void SetMotionBlurShutterOverride(float shutterSeconds) noexcept {
    if (!std::isfinite(shutterSeconds) || shutterSeconds <= 0.0f) {
        g_shutterOverrideSec.store(0.0f, std::memory_order_release);
        return;
    }
    g_shutterOverrideSec.store(shutterSeconds, std::memory_order_release);
}

void ClearMotionBlurShutterOverride() noexcept {
    g_shutterOverrideSec.store(0.0f, std::memory_order_release);
}

void ShutdownMotionBlurFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    g_shutterOverrideSec.store(0.0f, std::memory_order_release);

    if (*g_calcVelocityScaleHook) {
        g_calcVelocityScaleHook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 100)) {
        if (*g_calcVelocityScaleHook) {
            g_calcVelocityScaleHook->reset();
        }
    }
}

} // namespace ru::display
