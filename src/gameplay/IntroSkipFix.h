// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs startup boot/intro movie skip and AttractScreen bypass hooks:
// - skipIntro: automatically skips the FrontEnd boot bumper and opening intro movies
//   while preserving the title screen background loop and gameplay cutscenes.
// - skippableWithAnyKey: allows skipping active boot/intro movies with rising-edge
//   keyboard, mouse, or controller input.
void InstallIntroSkipFixes(bool skipIntro, bool skippableWithAnyKey);

// Dynamically updates the automatic startup intro skip flag at runtime.
void SetSkipIntroEnabled(bool enabled);

// Callback invoked right after UISystem::update / RaceUISystem::update runs on realDeltaTime.
// Used by SinglePlayerPauseFix to selectively pump UI/Menu schematic entities while paused.
using PostUISystemUpdateCallback = void (*)(float realDeltaTime);
void SetPostUISystemUpdateCallback(PostUISystemUpdateCallback callback) noexcept;
bool AreUISystemUpdateHooksInstalled() noexcept;

} // namespace ru::gameplay
