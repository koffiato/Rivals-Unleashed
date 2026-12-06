// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs the post-tonemap RacingFeatures::drawAROverlays viewport sync, SMAA T2x
// de-jitter, and on-demand SV_Depth resample pass for NFS14.exe v1.4.0.0 x64.
void InstallArOverlayFix();

// Disables and drains the AR overlay hook and releases cached D3D11 depth-resample resources.
void ShutdownArOverlayFix();

} // namespace ru::display
