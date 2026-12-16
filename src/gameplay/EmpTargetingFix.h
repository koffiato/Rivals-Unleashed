// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs the EMP lock-on cleanup fix for NFS14.exe v1.4.0.0 x64:
// cancels active EMP locks when the locking attacker is busted, crashed/wrecked,
// deactivated, or despawned, and recovers stale client lock-on state from unmodified peers.
void InstallEmpTargetingFix();

// Disables and removes all EMP targeting cleanup hooks on DLL detach.
void ShutdownEmpTargetingFix();

} // namespace ru::gameplay
