// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs native Frostbite 3 Single-Player simulation pause for NFS14.exe v1.4.0.0 x64:
// - Evaluates an authoritative multi-factor Single-Player gate at the top of Main::update
//   (ClientState_Ingame, local running Server, <= 1 ServerPeer connection, AllDrive
//   StateMachine in SinglePlayerGameState / PlayOffline mode 3, and active Driving Pause
//   Menu ClientUIMenuRootWidgetEntity with IsInGarage == false).
// - Synchronizes Main::setPaused(true/false) cleanly at the frame boundary before
//   GameTime::setTimeScale so simGameTime freezes with zero catch-up burst and preserves
//   GameTimeSettings::TimeScale.
// - Freezes world/vehicle/siren/VO audio via MixManager::setPaused while preserving native
//   UI/HUD SFX, UI_FullScreen cues, and ducked Music, with exact ref-count restoration.
// - Selectively pumps UI/Menu schematic entities (SequenceEntity, DelayEntity,
//   IntegerDeltaEntity, DeltaEntity, LetterBoxUpdater) on realDeltaTime while paused so
//   Map opening, tabs, Settings, Popups, Dimmer, and transitions feel 100% native.
void InstallSinglePlayerPauseFix();

// Fail-safe cleanup invoked on clean DLL_PROCESS_DETACH: immediately unpauses simulation,
// restores MixManager ref-counts, clears EngineSettings pause state, and unregisters hooks.
void ShutdownSinglePlayerPauseFix();

} // namespace ru::gameplay
