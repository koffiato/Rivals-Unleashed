// SPDX-License-Identifier: MIT
#pragma once

#include "core/Config.h"

namespace ru::display {

enum class TonemapperOverride : int {
    None    = 0, // Follow global Config::tonemapper setting
    Default = 1, // Force vanilla Frostbite tonemapper
    AgX     = 2, // Force Rivals-tuned AgX tonemapper
    GT7     = 3, // Force Rivals-tuned GT7 (Rec.2020) tonemapper
};

// Installs the PostProcessSystem::drawTonemap hook (0x1405CE8B0) for optional AgX / GT7 tonemapping.
void InstallTonemapper() noexcept;

// Cleanly drains active calls, removes the hook, and releases all D3D11 resources.
void ShutdownTonemapper() noexcept;

// Updates the live global tonemapper selection (Default / AgX / GT7) immediately without restart.
void SetTonemapperMode(TonemapperMode mode) noexcept;

// Temporary override driven by Photo Mode while active (cleared to None on Photo Mode exit).
void SetPhotoModeTonemapperOverride(TonemapperOverride overrideMode) noexcept;

// Returns true when the drawTonemap hook is installed and active.
bool IsTonemapperInstalled() noexcept;

// Marks whether the ColorGradingUpdater::update hook is actively reporting 3D LUT rebuilds.
void SetColorGradingTrackerActive(bool active) noexcept;

// Signals that Frostbite rebuilt its active 32^3 ColorGrading 3D LUT so the fused LUT re-bakes.
void NotifyColorGradingLutUpdated() noexcept;

} // namespace ru::display
