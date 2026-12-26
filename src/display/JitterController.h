// SPDX-License-Identifier: MIT
#pragma once

#include "core/Config.h"

#include <cstdint>

namespace ru::display {

enum class JitterMode : uint8_t {
    Off           = 0,
    SmaaT2x2Point = 1,
    Halton23      = 2,
};

enum class MipBiasMode : uint8_t {
    NonTemporal = 0,
    FidelityFx  = 1,
};

struct EffectiveAaScaleState {
    AntiAliasingMode effectiveAa    = AntiAliasingMode::None;
    float            effectiveScale = 1.0f;
    bool             isTempOverride = false;
    bool             photoModeSsaa  = false;
};

struct JitterViewState {
    float      jitterPxX     = 0.0f; // Subpixel offset in pixels [-0.5, +0.5]; texel sp samples unjittered scene at sp + (+jxPx, -jyPx)
    float      jitterPxY     = 0.0f;
    uint32_t   width         = 0u;
    uint32_t   height        = 0u;
    uint32_t   phaseIndex    = 0u;
    uint32_t   period        = 1u;
    JitterMode mode          = JitterMode::Off;
};

void InstallJitterController();

EffectiveAaScaleState ResolveEffectiveAaScaleState() noexcept;

void SetJitterModeOverride(JitterMode mode) noexcept; // Profiler Ctrl+F7 / upscaler control
void ClearJitterModeOverride() noexcept;
JitterMode GetEffectiveJitterMode(uint32_t worldRendererAaMode) noexcept;

// Sets Halton period (using explicitPeriod when > 0, else ratio-derived period)
// and writes ShaderSystemSettings::MipmapBias (+0x34).
void SetUpscaleRatioForJitter(
    float ratio,
    MipBiasMode biasMode = MipBiasMode::NonTemporal,
    uint32_t explicitPeriod = 0u) noexcept;
uint32_t GetConfiguredHaltonPeriod() noexcept;
float GetAppliedMipmapBias() noexcept;

JitterViewState GetJitterViewState(uint32_t viewIndex = 0) noexcept; // Returns latest view state (telemetry)
// Note: MotionVectors and SmaaT2xFix read frame-paired jitter directly from RenderView+0x40 (`viewportOffset`).

} // namespace ru::display
