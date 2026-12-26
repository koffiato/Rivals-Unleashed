// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::display {

constexpr uint32_t kPassKindEnvCopy   = 0u;
constexpr uint32_t kPassKindEnvReproj = 1u;
constexpr uint32_t kPassKindEnvMips   = 2u;

using EnvmapGpuPassHook = void (*)(void* d3dCtx, uint32_t passKind, bool begin);
void SetEnvmapGpuPassHook(EnvmapGpuPassHook hook) noexcept;

// Installs DynamicEnvmap face amortization (3 faces/frame, 2-frame full cycle) + depth-guided
// parallax reprojection for stale cubemap faces before Frostbite's mipmap convolution,
// plus stationary-only DynamicEnvmapShadow skipping.
void InstallDynamicEnvmapOpt() noexcept;

// Cleanly disables hooks, drains active calls, and releases all D3D11 resources.

// Forces an immediate full 6-face refresh on the next frame (e.g., on resolution change).
void InvalidateDynamicEnvmapCache() noexcept;

} // namespace ru::display
