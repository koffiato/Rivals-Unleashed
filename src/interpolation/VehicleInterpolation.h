// SPDX-License-Identifier: MIT
#pragma once

namespace fb {
struct LinearTransform;
class IRaceVehicle;
} // namespace fb

namespace ru::interp {

void ApplyVehicleInterpolation();
void ShutdownVehicleInterpolation() noexcept;

// Returns true once ClientRaceVehicleComponent size expansion (0x13D0 -> 0x1530) and hooks succeeded.
bool IsVehicleInterpolationActive();

// Safely retrieves the frame-interpolated body transform of an fb::ClientRaceVehicleComponent
// instance. Falls back to the component's raw body transform if history is not yet initialized,
// and returns false if clientRaceVehicleComponent is null or vehicle interpolation is inactive.
bool TryGetVehicleInterpolatedBodyTransform(
    const void* clientRaceVehicleComponent,
    fb::LinearTransform& outTransform);

// Safely retrieves the underlying fb::IRaceVehicle physics interface from an
// fb::ClientRaceVehicleComponent instance (returns nullptr if null).
fb::IRaceVehicle* TryGetVehiclePhysics(const void* clientRaceVehicleComponent);

} // namespace ru::interp
