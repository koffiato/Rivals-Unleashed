// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::display {

enum class JitterMode : uint8_t {
    Off           = 0,
    SmaaT2x2Point = 1,
    Halton23      = 2,
};

struct JitterViewState {
    float      jitterPxX  = 0.0f; // Subpixel offset in pixels [-0.5, +0.5]
    float      jitterPxY  = 0.0f;
    float      jitterUvX  = 0.0f; // Applied to RenderView::viewportOffset (+0x40)
    float      jitterUvY  = 0.0f;
    uint32_t   width      = 0u;
    uint32_t   height     = 0u;
    uint32_t   phaseIndex = 0u;
    uint32_t   period     = 1u;
    JitterMode mode       = JitterMode::Off;
};

void InstallJitterController();

void SetJitterModeOverride(JitterMode mode) noexcept; // Profiler Ctrl+F7 / upscaler control
void ClearJitterModeOverride() noexcept;
JitterMode GetEffectiveJitterMode(uint32_t worldRendererAaMode) noexcept;

void SetUpscaleRatioForJitter(float ratio) noexcept;  // Sets Halton period & ShaderSystemSettings::MipmapBias (+0x34)
float GetAppliedMipmapBias() noexcept;

JitterViewState GetJitterViewState(uint32_t viewIndex = 0) noexcept; // Returns latest view state (telemetry)
// Note: MotionVectors and SmaaT2xFix read frame-paired jitter directly from RenderView+0x40 (`viewportOffset`).

} // namespace ru::display
