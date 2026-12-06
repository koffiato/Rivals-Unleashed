// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs startup boot/intro movie fixes for NFS14.exe v1.4.0.0 x64:
// - skipIntro: automatically skips ONLY the FrontEnd boot bumper and opening intro movies
//   ("UI/Bootflow/Rivals_Logo_Boot_Flow_G4" and "UI/Video/Game_Intro/Game_Intro_1088"),
//   while preserving the Title screen background loop ("UI/Bootflow/Rivals_Logo_Loop_G4")
//   and all Career/tutorial/assignment/story cutscenes during gameplay (HP2.sb).
// - skippableWithAnyKey: allows immediately skipping active FrontEnd boot/intro movies
//   by pressing any keyboard key, mouse button, or controller button/trigger, with
//   rising-edge detection and post-skip input suppression so held inputs never click
//   through into AttractScreen or menu items on the next screen.
void InstallIntroSkipFixes(bool skipIntro, bool skippableWithAnyKey);

// Dynamically updates the automatic startup intro skip flag at runtime.
void SetSkipIntroEnabled(bool enabled);

// Callback invoked right after UISystem::update / RaceUISystem::update runs on realDeltaTime.
// Used by SinglePlayerPauseFix to selectively pump UI/Menu schematic entities while paused
// without installing duplicate hooks on UISystem/RaceUISystem vtable slots.
using PostUISystemUpdateCallback = void (*)(float realDeltaTime);
void SetPostUISystemUpdateCallback(PostUISystemUpdateCallback callback) noexcept;
bool AreUISystemUpdateHooksInstalled() noexcept;

// Installs/removes the ClientPresenceEntity::event startup Blaze sign-in bypass hook.
void InstallStartupPopupBypassHook();
void ShutdownStartupPopupBypassHook();

} // namespace ru::gameplay
