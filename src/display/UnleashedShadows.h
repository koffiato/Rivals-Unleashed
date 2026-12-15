// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs mid-hook in LightRenderer::drawShadowAccumSlice (0x1406E3D59) to replace
// Frostbite's fixed 5x5 tent shadow filter with real sun-disc (0.533 deg) variable-penumbra
// PCSS when Lighting Quality is set to Unleashed.
void InstallUnleashedShadows() noexcept;

// Cleanly drains active calls, removes the hook, and releases all D3D11 resources.
void ShutdownUnleashedShadows() noexcept;

// Toggles Unleashed PCSS shadows on/off live without requiring a restart.
void SetUnleashedShadowsEnabled(bool enabled) noexcept;

// Returns true when the Unleashed Shadows hook is installed and ready.
bool IsUnleashedShadowsInstalled() noexcept;

// Returns true when Unleashed PCSS shadows are currently enabled.
bool IsUnleashedShadowsEnabled() noexcept;

} // namespace ru::display
