// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>

namespace ru::interp {

void ApplyDriverAndAeroInterpolation();

// Returns true when ClientAnimationComponent's active-aero vtable patch (replacing
// onPostPhysicsUpdateSync @ slot[44]) is active.
bool IsActiveAeroInterpolationPatched() noexcept;

// Synchronizes ClientAnimationComponent's 8 active-aero channels in DriverAndAero's SideTable
// prev history immediately so hkAnimOnFrameInterpolationUpdate never reverts Photo Mode wing
// staging upon unpause or interpolation ticks.
// Order of values[8]:
//   [0] highSpeedWingMovement, [1] highSpeedWingMovementSimple,
//   [2] airbrakeMovement,      [3] airbrakeMovementSimple,
//   [4] airbrakeSimplePlusHighSpeedSimple, [5] airbrakeSimplePlusHighSpeed,
//   [6] airbrakePlusHighSpeedSimple,       [7] airbrakePlusHighSpeed
void SyncActiveAeroHistory(void* animComponent, const float values[8]) noexcept;

// Suppresses/resumes physics-driven wing target recalculation and frame interpolation
// for a single ClientAnimationComponent while Photo Mode is overriding Active Aero.
void SetActiveAeroPhotoModeOverride(void* animComponent, bool active) noexcept;

// Suppresses/resumes physics-driven wing target recalculation and frame interpolation
// for up to 8 ClientAnimationComponent instances (dual-aero vehicles such as Aventador,
// Veyron, and Venom GT carry 2 ClientAnimationComponents on the same vehicle entity).
void SetActiveAeroPhotoModeOverrides(void* const* animComponents, size_t count) noexcept;

} // namespace ru::interp
