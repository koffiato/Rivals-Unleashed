// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11ShaderResourceView;

namespace ru::display {

struct VbaoDebugSrv {
    ID3D11ShaderResourceView* aoSrv  = nullptr; // Caller must Release() when non-null.
    uint32_t                  width  = 0u;
    uint32_t                  height = 0u;
    bool                      valid  = false;
};

// Installs hooks on WorldRenderer::drawView (0x1406E0A47) and HbaoSystem::drawHbao (0x1405C07E0)
// to provide Cosine-Weighted Visibility Bitmask AO (VBAO) with G-buffer normals and Jimenez
// multi-bounce diffuse albedo.
void InstallVbao() noexcept;

// Toggles VBAO on/off live without requiring a restart.
void SetVbaoEnabled(bool enabled) noexcept;

// Returns an AddRef'd handle to the denoised screen-space AO SRV for profiler inspection.
VbaoDebugSrv GetVbaoDebugSrv() noexcept;

} // namespace ru::display
