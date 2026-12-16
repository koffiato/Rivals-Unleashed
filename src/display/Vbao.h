// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs hooks on WorldRenderer::drawView (0x1406E0A47) and HbaoSystem::drawHbao (0x1405C07E0)
// to provide Cosine-Weighted Visibility Bitmask AO (VBAO) with G-buffer normals and Jimenez
// multi-bounce diffuse albedo.
void InstallVbao() noexcept;

// Cleanly drains active calls, removes hooks, and releases all D3D11 resources.
void ShutdownVbao() noexcept;

// Toggles VBAO on/off live without requiring a restart.
void SetVbaoEnabled(bool enabled) noexcept;

} // namespace ru::display
