// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Replaces stock DeferredPointLightCS (1-UAV & 2-UAV SSSS variants) with an optimized
// 6-plane + 2.5D Z-bitmask compute shader (fixing small-light pop-out, silhouette edge
// flooding, att<=0 shading waste, pixel-center offset, matId==3 car-paint F0, and empty-tile
// UAV writes) and un-blacklists Intel Arc GPUs (0x8086) in WorldRenderer::validateSettings.
void InstallTiledLightsFix() noexcept;

// Cleanly disables hooks, restores patched bytes, drains active calls, and releases shaders.
void ShutdownTiledLightsFix() noexcept;

} // namespace ru::display
