// SPDX-License-Identifier: MIT
#pragma once

namespace ru::input {

// Installs native PC Xbox One / Xbox Series Impulse Trigger haptic support via
// dynamically loaded Windows.Gaming.Input (combase.dll), bridging live NFS14.exe
// RaceVehicle tire slip, braking/ABS, throttle/RPM, gearshift, nitrous, and
// collision telemetry into 4-motor GamepadVibration without new static DLL imports.
void InstallImpulseTriggerSupport(bool enableImpulseTriggers);

} // namespace ru::input
