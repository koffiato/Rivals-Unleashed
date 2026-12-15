// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs Sun CSM far-cascade (C2/C3) temporal caching across WorldRenderer::buildDrawPasses
// and WorldRenderer::drawOutdoorShadowmaps. Works for both stock game shadow settings
// (Default Low/Medium/High/Ultra) and Unleashed lighting quality by dynamically matching
// the live shadowmap resolution, format (D16 or D24S8), and optional transparency shadowmap.
void InstallShadowCascadeCache() noexcept;

// Cleanly disables hooks, drains active calls, and releases all cached D3D11 textures/SRVs.
void ShutdownShadowCascadeCache() noexcept;

// Forces immediate refresh of all cached cascades on the next frame (e.g., on settings change).
void InvalidateShadowCascadeCache() noexcept;

bool IsShadowCascadeCacheInstalled() noexcept;

} // namespace ru::display
