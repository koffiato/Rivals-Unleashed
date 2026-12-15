// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs DynamicEnvmap face amortization (1-2 faces/frame) + CSP-style depth-guided
// parallax reprojection for stale cubemap faces before Frostbite's mipmap convolution,
// plus stationary-only DynamicEnvmapShadow skipping.
void InstallDynamicEnvmapOpt() noexcept;

// Cleanly disables hooks, drains active calls, and releases all D3D11 resources.
void ShutdownDynamicEnvmapOpt() noexcept;

// Forces an immediate full 6-face refresh on the next frame (e.g., on resolution change).
void InvalidateDynamicEnvmapCache() noexcept;

bool IsDynamicEnvmapOptInstalled() noexcept;

} // namespace ru::display
