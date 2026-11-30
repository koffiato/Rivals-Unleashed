// SPDX-License-Identifier: MIT
#pragma once

namespace ru::input {

// Installs PC Xbox One / Xbox Series Impulse Trigger support via dynamically loaded
// Windows.Gaming.Input (combase.dll), porting Frostbite's verified XBSXRumbleConfigAsset /
// PS5RumbleConfigAsset trigger rules from Need for Speed Unbound (20% trigger-pull gate,
// 4-wheel ground-gated longitudinal tire slip, and ERM-matched gearshift pulse;
// chassis-only lateral/surface/collision rumble).
void InstallImpulseTriggerSupport(bool enableImpulseTriggers);

} // namespace ru::input
