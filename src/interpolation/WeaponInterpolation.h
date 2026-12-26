// SPDX-License-Identifier: MIT
#pragma once

namespace ru::interp {

// Installs memory-safe ClientVehicleWeaponEntity transform output interpolation
// using SideTable storage (no arena allocation size patching).
void InstallWeaponInterpolation();

} // namespace ru::interp
