// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs weather- and zone-aware PlanarReflection resolution scaling (BW-06):
// - Pre-allocates a companion 0.5x planar RT set (0.2x screen scale vs retail 0.4x)
//   for each WorldRenderer view during WorldRenderer::prepareView (zero live RT
//   reallocation stutters).
// - Dynamically switches to the 0.2x planar set ONLY on dry inland roads (cutting
//   PlanarReflection fillrate and H/V blur bandwidth by ~75%, ~79.7 MB/f @ 4K).
// - Always keeps full retail 0.4x resolution in Hideout/Garage, Photo Mode, coastal
//   water / Spatial PlanarReflectionEntity zones, bridges/overpasses over water,
//   unblurred planar mirrors, and wet/rain/snow weather (Wetness > 0.02f).
void InstallPlanarReflectionOpt() noexcept;

// Disables hooks, drains active calls, restores stock planar RT pointers on every
// tracked view, and releases all companion 0.2x Frostbite textures and RTVs cleanly.
void ShutdownPlanarReflectionOpt() noexcept;

} // namespace ru::display
