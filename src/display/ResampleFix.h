// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs the 1-pass same-sign bilinear-paired scaled windowed-sinc resampler:
// Hooks PostProcessSystem::drawRenderScaleResampleLanczos (0x1405C9690) to replace
// Frostbite's unscaled LUT shader with a 257x4 RGBA32F per-scale LUT and 3x3
// (upscale <= 100%) or 4x4 (downscale up to 200%) hardware bilinear gather.
void InstallResampleFix() noexcept;

// Detaches the hook, drains active calls, and releases all cached D3D11 resources.
void ShutdownResampleFix() noexcept;

// Returns true if the ResampleFix inline hook is currently installed.
bool IsResampleFixInstalled() noexcept;

// Immediately releases the cached 257x4 bilinear LUT texture when ResolutionScale
// returns to 100% (safe to call from EngineSettings thread).
void ReleaseResampleCache() noexcept;

} // namespace ru::display
