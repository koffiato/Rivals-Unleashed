// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs the post-tonemap RacingFeatures::drawAROverlays viewport sync, SMAA T2x
// de-jitter, and on-demand SV_Depth resample pass for NFS14.exe v1.4.0.0 x64.
void InstallArOverlayFix();

} // namespace ru::display
