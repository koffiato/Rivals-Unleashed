// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs the Hot Pursuit Launcher ([LB] Accept) Cop-Spawner launch-abort fix
// for NFS14.exe v1.4.0.0 x64.
void InstallEventSpawnerFix();

// Restores patched vtable slots and removes the mid-hook on DLL detach.
void ShutdownEventSpawnerFix();

} // namespace ru::gameplay
