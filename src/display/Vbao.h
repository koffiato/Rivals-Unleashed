// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs hooks on WorldRenderer::drawView (0x1406E02DE / 0x1406E0A47), LightRenderer::drawOutdoorLight
// (0x1406DC52C), and HbaoSystem::drawHbao (0x1405C07E0) to provide Cosine-Weighted Visibility Bitmask AO
// (VBAO) fused directly into DeferredOutdoorLightTile (indirect-only GI + Lagarde specular occlusion,
// eliminating the Pass 16 4K HDR multiply blend pass) with automatic Pass 16 fallback.
void InstallVbao() noexcept;

// Cleanly drains active calls, removes hooks, and releases all D3D11 resources.
void ShutdownVbao() noexcept;

// Toggles VBAO on/off live without requiring a restart.
void SetVbaoEnabled(bool enabled) noexcept;

// Returns true when VBAO hooks are installed and ready.
bool IsVbaoInstalled() noexcept;

// Returns true when VBAO is currently enabled.
bool IsVbaoEnabled() noexcept;

} // namespace ru::display
