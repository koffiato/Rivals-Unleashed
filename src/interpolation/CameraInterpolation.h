// SPDX-License-Identifier: MIT
#pragma once

namespace ru::interp {

// Installs per-instance CinebotCamera interpolation hooks (eliminating shared static globals
// and camera-cut origin-lerp artifacts).
void ApplyCameraInterpolation();

} // namespace ru::interp
