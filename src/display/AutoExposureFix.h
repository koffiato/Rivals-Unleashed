// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Fixes Frostbite's retail Auto-Exposure pipeline in PostProcessSystem::drawFinalPost
// (0x1405C38C0) and Dx11RenderDevice::tryMap (0x1405F7B40):
//  - Full-coverage 2-pass FP32 compute luminance reduction (eliminates 93.7%-98.4% Pass-0
//    pixel skipping and unclamped log2 NaN poisoning, using Rec.709 luminance weights)
//  - Continuous aspect-preserving metering crop honoring autoExposureArea in all modes
//  - Generation-tagged 4-slot staging readback (eliminates cold-start expf(0)=1.0 dark snap,
//    premature m_resetExposure clearing, stale ForceExposure ring pollution, and RHI-10 unmapped unlock)
//  - Preserves m_accumDt/m_accumRealDt across WAS_STILL_DRAWING / rejected frames
//  - Frame-rate-invariant exponential adaptation 1 - exp(-dt / ExposureAdjustTime)
//  - Automatic exposure reset on camera cuts, teleports, and hideout transitions (CAM-02)
void InstallAutoExposureFix() noexcept;
void ShutdownAutoExposureFix() noexcept;

} // namespace ru::display
