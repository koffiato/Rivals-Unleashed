// SPDX-License-Identifier: MIT
#pragma once

namespace ru::interp {

// Installs memory-safe UI/HUD screen-effect interpolation, TransformMultiplierEntity
// interpolation, vehicle UI display transform patching, frame-rate-independent map
// cursor friction, rigid/static mesh procedural animation scaling, and breakables/debris
// launch-speed, activation-budget, and same-frame VFI render-order fixes.
void ApplyUIAndWorldInterpolation();
void ShutdownUIAndWorldInterpolation();

} // namespace ru::interp
