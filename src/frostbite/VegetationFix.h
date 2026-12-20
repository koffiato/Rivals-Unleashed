// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Installs VegetationRenderer / VegetationSystem / VegetationTreeInstance bug fixes (WLD-01)
// for NFS14.exe v1.4.0.0 x64.
void InstallVegetationFixes();

// Restores patches and disarms vegetation hooks on DLL detach.
void ShutdownVegetationFixes();

} // namespace ru::frostbite
