// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11ShaderResourceView;

namespace ru::display {

struct GtaoDebugSrv {
    ID3D11ShaderResourceView* aoSrv  = nullptr; // Caller must Release() when non-null.
    uint32_t                  width  = 0u;
    uint32_t                  height = 0u;
    bool                      valid  = false;
};

// Installs hooks on WorldRenderer::drawView (0x1406E0A47) and HbaoSystem::drawHbao (0x1405C07E0)
// to provide full-resolution analytical Ground-Truth Ambient Occlusion (GTAO / XeGTAO) with
// Jimenez multi-bounce diffuse albedo.
void InstallGtao() noexcept;

// Toggles GTAO on/off live without requiring a restart.
void SetGtaoEnabled(bool enabled) noexcept;

// Returns an AddRef'd handle to the denoised screen-space AO SRV for profiler inspection.
GtaoDebugSrv GetGtaoDebugSrv() noexcept;

} // namespace ru::display
