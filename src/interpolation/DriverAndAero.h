// SPDX-License-Identifier: MIT
#pragma once

namespace ru::interp {

void ApplyDriverAndAeroInterpolation();

// Synchronizes ClientAnimationComponent's 8 active-aero channels (both backing floats + SideTable
// prev history + ProxyPropertyWriter<float> outputs) so Photo Mode wing staging is never reverted
// by hkAnimOnFrameInterpolationUpdate.
// Order of values[8]:
//   [0] highSpeedWingMovement, [1] highSpeedWingMovementSimple,
//   [2] airbrakeMovement,      [3] airbrakeMovementSimple,
//   [4] airbrakeSimplePlusHighSpeedSimple, [5] airbrakeSimplePlusHighSpeed,
//   [6] airbrakePlusHighSpeedSimple,       [7] airbrakePlusHighSpeed
void SyncActiveAeroHistory(void* animComponent, const float values[8]) noexcept;

// Suppresses/resumes physics-driven wing target recalculation in hkAnimOnPostPhysicsUpdateSync
// for the specified ClientAnimationComponent while Photo Mode is overriding Active Aero.
void SetActiveAeroPhotoModeOverride(void* animComponent, bool active) noexcept;

} // namespace ru::interp
