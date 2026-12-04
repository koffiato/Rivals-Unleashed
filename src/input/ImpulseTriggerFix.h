// SPDX-License-Identifier: MIT
#pragma once

namespace ru::input {

// Installs PC Xbox One / Xbox Series Impulse Trigger support via dynamically loaded
// Windows.Gaming.Input (combase.dll), porting Frostbite's verified XBSXRumbleConfigAsset /
// PS5RumbleConfigAsset trigger rules from Need for Speed Unbound (20% trigger-pull gate,
// 4-wheel ground-gated longitudinal tire slip, and ERM-matched gearshift pulse;
// chassis-only lateral/surface/collision rumble).
void InstallImpulseTriggerSupport(bool enableImpulseTriggers);

// Dynamically enables or disables WGI 4-motor Impulse Trigger rumble at runtime.
void SetImpulseTriggersEnabled(bool enabled);

// Unregisters WGI hotplug events, zeroes active rumble motors, restores hooks/IAT, and releases COM refs.
void ShutdownImpulseTriggerSupport(bool inDllMain = false);

} // namespace ru::input
