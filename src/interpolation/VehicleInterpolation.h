// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>

namespace fb {
struct LinearTransform;
class IRaceVehicle;
} // namespace fb

namespace ru::interp {

struct ActiveVehicleSnapshot {
    const void* component = nullptr;
    float       transform[16]{}; // fb::LinearTransform layout (right, up, forward, trans)
    bool        isReplicated = false;
};

void ApplyVehicleInterpolation();
void ShutdownVehicleInterpolation() noexcept;

// Returns true once ClientRaceVehicleComponent size expansion (0x13D0 -> 0x1530) and hooks succeeded.
bool IsVehicleInterpolationActive();

// Copies up to maxCount live active vehicles within maxDistanceMeters of origin into outBuf
// under a shared SRW lock (zero heap allocations). Returns the number of vehicles written.
size_t SnapshotActiveVehicleTransforms(
    const float origin[3],
    float maxDistanceMeters,
    ActiveVehicleSnapshot* outBuf,
    size_t maxCount) noexcept;

// Safely retrieves the frame-interpolated body transform of an fb::ClientRaceVehicleComponent
// instance. Falls back to the component's raw body transform if history is not yet initialized,
// and returns false if clientRaceVehicleComponent is null or vehicle interpolation is inactive.
bool TryGetVehicleInterpolatedBodyTransform(
    const void* clientRaceVehicleComponent,
    fb::LinearTransform& outTransform);

// Strictly UAF-safe lookup for cached vehicle pointers (e.g. PostFrame EMP reticle tracking):
// reads m_interpolatedBodyTransform ONLY while holding g_vehicleExtra's SideTable lookup lock
// and only when the component is still tracked with valid history. Never dereferences the pointer
// if the vehicle was destroyed or evicted.
bool TryGetLiveVehicleInterpolatedBodyTransform(
    const void* clientRaceVehicleComponent,
    fb::LinearTransform& outTransform) noexcept;

// Safely retrieves the underlying fb::IRaceVehicle physics interface from an
// fb::ClientRaceVehicleComponent instance (returns nullptr if null).
fb::IRaceVehicle* TryGetVehiclePhysics(const void* clientRaceVehicleComponent);

} // namespace ru::interp
