// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Fixes occlusion query expected-pixel calculation under ResolutionScale != 100%,
// and scales OcclusionQueryManager::update's 100-frame idle batch retirement threshold
// (0x1406F12E0) by render frame rate to preserve the 3.33 s retention window at high FPS:
// - LensFlareRenderer::drawOcclusionQueries (0x1406DB440) and OcclusionQueryManager::update (0x1406F11D0)
//   render D3D11_QUERY_OCCLUSION geometry into scaled internal targets (W_int x H_int at
//   WorldViewParams +0x1C/+0x20), but compute expectedPixels from the unscaled output
//   viewport (WorldViewParams +0x44/+0x46).
// - Scaling both passes to W_int x H_int restores accurate visibility = passedPixels / expectedPixels
//   across all ResolutionScale steps (e.g. eliminating 2.25x flare bleed-through at 150%).
void InstallOcclusionScaleFix();

// Unhooks cleanly on DLL unload (never invoked during process exit).
void ShutdownOcclusionScaleFix();

} // namespace ru::display
