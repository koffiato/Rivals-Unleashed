// SPDX-License-Identifier: MIT
#include "display/JitterController.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "display/TemporalAa.h"
#include "frostbite/EngineSettings.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000, ASLR off):
//   fb::WorldRenderer::setupViews (entry 0x1406F69A0, chunk 1 .pdata 0x1406F69DC..0x1406F6DF8):
//     0x1406F6ABA: mov  rax, qword ptr [r14 + 0xC8]         ; WorldRenderSettings*
//     0x1406F6AC1: cmp  dword ptr [rax + 0x244], 5          ; PostProcessAntialiasingMode == SmaaT2x
//     0x1406F6AC8: jne  0x1406F6B94
//     0x1406F6ACE: mov  eax, dword ptr [r14 + 0x200]        ; WorldRenderer::m_frameCounter (stale during createUpdateJob)
//     ...
//     0x1406F6B94: mov  dword ptr [rdi + 0x329B8], 1        ; sub-pass setup loop
//   Live registers at 0x1406F6AC1:
//     r14 = WorldRenderer*
//     rdi = WorldRendererView* (+0x560 viewIndex, +0x5D0 currRenderView, +0xA60 cullRenderView, +0x329B0/+0x329B4 W/H)
//     rsi = WorldRenderUpdateParams* (+0x00 incoming frameCounter; also saved at [rbp + 0x6F])
//     rax = WorldRenderSettings* (+0x244 PostProcessAntialiasingMode)
constexpr uintptr_t kAddrSetupViewsChunkBegin      = 0x1406F69DCULL;
constexpr uintptr_t kAddrSetupViewsChunkEnd        = 0x1406F6DF8ULL;
constexpr uintptr_t kAddrSetupViewsJitterHook      = 0x1406F6AC1ULL;
constexpr uintptr_t kAddrSetupViewsJitterDone      = 0x1406F6B94ULL;
constexpr uintptr_t kAddrRenderViewSetViewportOff  = 0x1405AF660ULL;
constexpr uintptr_t kAddrGlobalDxShaderSystem      = 0x141D35818ULL;

constexpr size_t kOffWorldRendererFrameCount       = 0x200ULL;
constexpr size_t kOffWrsAaMode                     = 0x244ULL;
constexpr size_t kOffViewIndex                     = 0x560ULL;
constexpr size_t kOffViewCurrRenderView            = 0x5D0ULL;
constexpr size_t kOffViewCullRenderView            = 0xA60ULL;
constexpr size_t kOffViewInternalWidth             = 0x329B0ULL;
constexpr size_t kOffViewInternalHeight            = 0x329B4ULL;
constexpr size_t kOffRenderViewViewportOffset      = 0x40ULL;

constexpr size_t kOffShaderSystemSettings          = 0xA8ULL;
constexpr size_t kOffSettingsMipmapBias            = 0x34ULL;

constexpr uint32_t kAaModeSmaaT2x                  = 5u;
constexpr uint32_t kMinHaltonPeriod                = 8u;
constexpr uint32_t kMaxHaltonPeriod                = 256u;
constexpr uint32_t kMaxViews                       = 2u;

using FnSetViewportOffset = void(__fastcall*)(void* renderView, const float* offset2);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_setupViewsJitterHook{};
std::atomic<bool>             g_installed{false};
std::atomic<bool>             g_canCallSetViewportOffset{false};
std::atomic<uint32_t>         g_activeHookCalls{0u};
std::atomic<bool>             g_loggedFirstJitter{false};

std::atomic<bool>             g_overrideActive{false};
std::atomic<uint8_t>          g_overrideMode{static_cast<uint8_t>(JitterMode::Off)};
std::atomic<uint32_t>         g_haltonPeriod{kMinHaltonPeriod};
std::atomic<float>            g_appliedMipmapBias{0.0f};

SRWLOCK         g_stateLock = SRWLOCK_INIT;
JitterViewState g_viewStates[kMaxViews]{};

ru::seh::FaultSite g_setupViewsJitterFault{"JitterController::SetupViews"};
ru::seh::FaultSite g_updateMipBiasFault{"JitterController::UpdateMipBias"};

float ComputeHalton(uint32_t index, uint32_t base) noexcept {
    float f = 1.0f;
    float r = 0.0f;
    uint32_t i = index;
    while (i > 0u) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}

void ComputeFrameJitter(
    JitterMode mode,
    uint32_t frameCounter,
    uint32_t haltonPeriod,
    float& outPxX,
    float& outPxY,
    uint32_t& outPhaseIndex,
    uint32_t& outPeriod) noexcept {
    switch (mode) {
    case JitterMode::SmaaT2x2Point: {
        const uint32_t phase = frameCounter & 1u;
        outPxX        = (phase == 0u) ? 0.25f : -0.25f;
        outPxY        = (phase == 0u) ? -0.25f : 0.25f;
        outPhaseIndex = phase;
        outPeriod     = 2u;
        break;
    }
    case JitterMode::Halton23: {
        const uint32_t period = (std::clamp)(haltonPeriod, 1u, kMaxHaltonPeriod);
        const uint32_t phase  = (frameCounter % period) + 1u;
        outPxX        = ComputeHalton(phase, 2u) - 0.5f;
        outPxY        = ComputeHalton(phase, 3u) - 0.5f;
        outPhaseIndex = phase;
        outPeriod     = period;
        break;
    }
    case JitterMode::Off:
    default:
        outPxX        = 0.0f;
        outPxY        = 0.0f;
        outPhaseIndex = 0u;
        outPeriod     = 1u;
        break;
    }
}

bool ApplySetupViewsJitterSeh(
    uintptr_t worldRendererAddr,
    uintptr_t wrViewAddr,
    uintptr_t paramsAddr,
    uintptr_t rbpAddr,
    uintptr_t settingsAddr,
    uint32_t& outViewIndex,
    JitterViewState& outState) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldRendererAddr) ||
        !ru::seh::IsPlausibleUserPtr(wrViewAddr) ||
        !ru::seh::IsPlausibleUserPtr(settingsAddr)) {
        return false;
    }

    __try {
        const uint32_t aaMode =
            *reinterpret_cast<const uint32_t*>(settingsAddr + kOffWrsAaMode);

        uint32_t frameCounter = 0u;
        if (ru::seh::IsPlausibleUserPtr(paramsAddr)) {
            frameCounter = *reinterpret_cast<const uint32_t*>(paramsAddr);
        } else if (ru::seh::IsPlausibleUserPtr(rbpAddr + 0x6FULL)) {
            const uintptr_t savedParams =
                *reinterpret_cast<const uintptr_t*>(rbpAddr + 0x6FULL);
            if (ru::seh::IsPlausibleUserPtr(savedParams)) {
                frameCounter = *reinterpret_cast<const uint32_t*>(savedParams);
            } else {
                frameCounter = *reinterpret_cast<const uint32_t*>(
                    worldRendererAddr + kOffWorldRendererFrameCount);
            }
        } else {
            frameCounter = *reinterpret_cast<const uint32_t*>(
                worldRendererAddr + kOffWorldRendererFrameCount);
        }

        outViewIndex = *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewIndex);
        const uint32_t width =
            *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewInternalWidth);
        const uint32_t height =
            *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewInternalHeight);

        const JitterMode mode = GetEffectiveJitterMode(aaMode);
        const uint32_t haltonPeriod = g_haltonPeriod.load(std::memory_order_acquire);

        float jxPx = 0.0f;
        float jyPx = 0.0f;
        uint32_t phaseIndex = 0u;
        uint32_t period = 1u;
        if (outViewIndex == 0u && ru::display::IsPausedTemporalFrozen()) {
            jxPx = 0.0f;
            jyPx = 0.0f;
            phaseIndex = 0u;
            period = (mode == JitterMode::SmaaT2x2Point) ? 2u : (std::clamp)(haltonPeriod, 1u, kMaxHaltonPeriod);
        } else {
            ComputeFrameJitter(mode, frameCounter, haltonPeriod, jxPx, jyPx, phaseIndex, period);
        }

        const float jxUv = (width > 0u) ? (jxPx / static_cast<float>(width)) : 0.0f;
        const float jyUv = (height > 0u) ? (jyPx / static_cast<float>(height)) : 0.0f;

        if ((jxUv != 0.0f || jyUv != 0.0f) &&
            g_canCallSetViewportOffset.load(std::memory_order_acquire)) {
            const auto setViewportOffset =
                reinterpret_cast<FnSetViewportOffset>(kAddrRenderViewSetViewportOff);

            const uintptr_t currViewAddr = wrViewAddr + kOffViewCurrRenderView;
            const auto* currBase = reinterpret_cast<const float*>(
                currViewAddr + kOffRenderViewViewportOffset);
            const float currOffset[2] = { currBase[0] + jxUv, currBase[1] + jyUv };
            setViewportOffset(reinterpret_cast<void*>(currViewAddr), currOffset);

            const uintptr_t cullViewAddr = wrViewAddr + kOffViewCullRenderView;
            const auto* cullBase = reinterpret_cast<const float*>(
                cullViewAddr + kOffRenderViewViewportOffset);
            const float cullOffset[2] = { cullBase[0] + jxUv, cullBase[1] + jyUv };
            setViewportOffset(reinterpret_cast<void*>(cullViewAddr), cullOffset);
        }

        outState.jitterPxX    = jxPx;
        outState.jitterPxY    = jyPx;
        outState.width        = width;
        outState.height       = height;
        outState.phaseIndex   = phaseIndex;
        outState.period       = period;
        outState.mode         = mode;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_setupViewsJitterFault, GetExceptionCode())) {
        return false;
    }
}

void OnSetupViewsJitterCheck(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    uint32_t viewIndex = 0u;
    JitterViewState state{};
    if (ApplySetupViewsJitterSeh(
            ctx.r14,
            ctx.rdi,
            ctx.rsi,
            ctx.rbp,
            ctx.rax,
            viewIndex,
            state)) {
        if (viewIndex < kMaxViews) {
            AcquireSRWLockExclusive(&g_stateLock);
            g_viewStates[viewIndex] = state;
            ReleaseSRWLockExclusive(&g_stateLock);
        }

        if (state.mode != JitterMode::Off &&
            !g_loggedFirstJitter.exchange(true, std::memory_order_acq_rel)) {
            log::Info(
                "JitterController: applied jitter (mode=%u, view=%u, %ux%u, px=(%.3f, %.3f), period=%u).",
                static_cast<unsigned>(state.mode),
                viewIndex,
                state.width,
                state.height,
                static_cast<double>(state.jitterPxX),
                static_cast<double>(state.jitterPxY),
                state.period);
        }
    }

    ctx.rip = kAddrSetupViewsJitterDone;
}

void WriteLiveShaderSystemMipmapBiasSeh(float bias) noexcept {
    __try {
        const uintptr_t shaderSysAddr =
            *reinterpret_cast<const uintptr_t*>(kAddrGlobalDxShaderSystem);
        if (!ru::seh::IsPlausibleUserPtr(shaderSysAddr)) {
            return;
        }
        const uintptr_t settingsAddr =
            *reinterpret_cast<const uintptr_t*>(shaderSysAddr + kOffShaderSystemSettings);
        if (!ru::seh::IsPlausibleUserPtr(settingsAddr)) {
            return;
        }
        *reinterpret_cast<float*>(settingsAddr + kOffSettingsMipmapBias) = bias;
    } __except (ru::seh::RecordFaultFilter(g_updateMipBiasFault, GetExceptionCode())) {
    }
}

} // namespace

void InstallJitterController() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    static constexpr uint8_t kSigSetViewportOffset[37] = {
        0xF3, 0x0F, 0x10, 0x02,                   // movss   xmm0, dword ptr [rdx]
        0x0F, 0x2E, 0x41, 0x40,                   // ucomiss xmm0, dword ptr [rcx + 0x40]
        0x75, 0x0B,                               // jne     +0x0B
        0xF3, 0x0F, 0x10, 0x42, 0x04,             // movss   xmm0, dword ptr [rdx + 0x4]
        0x0F, 0x2E, 0x41, 0x44,                   // ucomiss xmm0, dword ptr [rcx + 0x44]
        0x74, 0x0E,                               // je      +0x0E
        0x48, 0x8B, 0x02,                         // mov     rax, qword ptr [rdx]
        0x83, 0x89, 0x90, 0x00, 0x00, 0x00, 0x09, // or      dword ptr [rcx + 0x90], 9
        0x48, 0x89, 0x41, 0x40,                   // mov     qword ptr [rcx + 0x40], rax
        0xF3, 0xC3,                               // repz ret
    };

    static constexpr uint8_t kSigSetupViewsJitterCheck[20] = {
        0x83, 0xB8, 0x44, 0x02, 0x00, 0x00, 0x05, // cmp dword ptr [rax + 0x244], 5
        0x0F, 0x85, 0xC6, 0x00, 0x00, 0x00,       // jne 0x1406F6B94
        0x41, 0x8B, 0x86, 0x00, 0x02, 0x00, 0x00, // mov eax, dword ptr [r14 + 0x200]
    };

    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrSetupViewsJitterHook,
            kAddrSetupViewsChunkBegin,
            kAddrSetupViewsChunkEnd,
            "WorldRenderer::setupViews",
            true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrRenderViewSetViewportOff,
            kSigSetViewportOffset,
            sizeof(kSigSetViewportOffset),
            "JitterController::SetViewportOffset")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_canCallSetViewportOffset.store(true, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMidVerified(
            g_setupViewsJitterHook,
            kAddrSetupViewsJitterHook,
            kSigSetupViewsJitterCheck,
            sizeof(kSigSetupViewsJitterCheck),
            &OnSetupViewsJitterCheck,
            "JitterController::SetupViews")) {
        g_canCallSetViewportOffset.store(false, std::memory_order_release);
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    ru::events::RegisterOnWorldRenderSettingsSync([](const ru::events::WorldRenderSyncEvent& evt) {
        if (evt.jitterRatioChanged) {
            SetUpscaleRatioForJitter(
                evt.jitterRatio,
                evt.fidelityFxMipBias ? MipBiasMode::FidelityFx : MipBiasMode::NonTemporal);
        }
    });

    log::Info(
        "JitterController: armed setupViews jitter mid-hook @ 0x%llX.",
        static_cast<unsigned long long>(kAddrSetupViewsJitterHook));
}

EffectiveAaScaleState ResolveEffectiveAaScaleState() noexcept {
    EffectiveAaScaleState out{};
    const Config cfg = Config::Get();
    const float tempOverride = ru::frostbite::GetTemporaryResolutionScaleOverride();
    out.isTempOverride = std::isfinite(tempOverride) && (tempOverride > 0.0f);
    out.photoModeSsaa  = out.isTempOverride && (tempOverride > 1.001f);
    out.effectiveScale = out.isTempOverride ? tempOverride : GetEffectiveRenderScale(cfg);
    out.effectiveAa    = ResolveEffectiveAntiAliasingMode(cfg);
    return out;
}

void SetJitterModeOverride(JitterMode mode) noexcept {
    g_overrideMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
    g_overrideActive.store(true, std::memory_order_release);
}

void ClearJitterModeOverride() noexcept {
    g_overrideActive.store(false, std::memory_order_release);
}

JitterMode GetEffectiveJitterMode(uint32_t worldRendererAaMode) noexcept {
    if (g_overrideActive.load(std::memory_order_acquire)) {
        return static_cast<JitterMode>(g_overrideMode.load(std::memory_order_acquire));
    }

    const EffectiveAaScaleState aa = ResolveEffectiveAaScaleState();
    if (IsFidelityFxTemporalUpscaler(aa.effectiveAa) && !aa.photoModeSsaa) {
        return JitterMode::Halton23;
    }
    return (worldRendererAaMode == kAaModeSmaaT2x) ? JitterMode::SmaaT2x2Point : JitterMode::Off;
}

void SetUpscaleRatioForJitter(float ratio, MipBiasMode biasMode, uint32_t explicitPeriod) noexcept {
    const double ratioD = (std::isfinite(ratio) && ratio > 1.0f) ? static_cast<double>(ratio) : 1.0;
    uint32_t period = kMinHaltonPeriod;
    if (explicitPeriod > 0u) {
        period = (std::clamp)(explicitPeriod, 1u, kMaxHaltonPeriod);
    } else if (biasMode == MipBiasMode::FidelityFx) {
        const double rawPeriod = std::floor(8.0 * ratioD * ratioD + 1e-6);
        period = (rawPeriod >= static_cast<double>(kMaxHaltonPeriod))
            ? kMaxHaltonPeriod
            : (std::clamp)(static_cast<uint32_t>(rawPeriod), kMinHaltonPeriod, kMaxHaltonPeriod);
    } else {
        const double rawPeriod = std::ceil(8.0 * ratioD * ratioD);
        period = (rawPeriod >= static_cast<double>(kMaxHaltonPeriod))
            ? kMaxHaltonPeriod
            : (std::clamp)(static_cast<uint32_t>(rawPeriod), kMinHaltonPeriod, kMaxHaltonPeriod);
    }
    double biasD = 0.0;
    switch (biasMode) {
    case MipBiasMode::FidelityFx:
        // FidelityFX FSR 3/4 formula: log2(renderWidth / displayWidth) - 1.0
        biasD = std::log2(1.0 / (std::max)(ratioD, 1.0)) - 1.0;
        break;
    case MipBiasMode::NonTemporal:
    default:
        if (ratioD > 1.0001) {
            biasD = -std::log2(ratioD);
        }
        break;
    }
    const float mipBias = static_cast<float>(biasD);

    g_haltonPeriod.store(period, std::memory_order_release);
    g_appliedMipmapBias.store(mipBias, std::memory_order_release);

    if (mem::IsMainExecutableRivalsX64()) {
        WriteLiveShaderSystemMipmapBiasSeh(mipBias);
    }
}

uint32_t GetConfiguredHaltonPeriod() noexcept {
    return g_haltonPeriod.load(std::memory_order_acquire);
}

float GetAppliedMipmapBias() noexcept {
    return g_appliedMipmapBias.load(std::memory_order_acquire);
}

JitterViewState GetJitterViewState(uint32_t viewIndex) noexcept {
    if (viewIndex >= kMaxViews) {
        return {};
    }
    AcquireSRWLockShared(&g_stateLock);
    const JitterViewState copy = g_viewStates[viewIndex];
    ReleaseSRWLockShared(&g_stateLock);
    return copy;
}

} // namespace ru::display
