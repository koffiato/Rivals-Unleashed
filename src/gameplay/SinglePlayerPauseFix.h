// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs native Frostbite 3 Single-Player simulation pause for NFS14.exe v1.4.0.0 x64:
// - Evaluates an authoritative multi-factor Single-Player gate at the top of Main::update
//   (ClientState_Ingame, local running non-loading Server, <= 1 ServerPeer connection,
//   OnlineRoot+0xE44 authState / AllDrive StateMachine SinglePlayerGameState verification,
//   and active Driving Pause Menu ClientUIMenuRootWidgetEntity with IsInGarage == false).
// - Synchronizes Main::setPaused(true/false) cleanly at the frame boundary before
//   GameTime::setTimeScale so simGameTime freezes with zero catch-up burst and preserves
//   GameTimeSettings::TimeScale.
// - Freezes SessionClock::getTime (0x1404D30B0) via a shared Client/Server virtual pause
//   offset so all event, countdown, pursuit, Pursuit Tech, and HUD timers halt cleanly.
// - Freezes world/vehicle/siren/VO audio via MixManager::setPaused while preserving native
//   UI/HUD SFX, UI_FullScreen cues, and ducked Music, with exact ref-count restoration,
//   and silences controller rumble on pause entry.
// - Selectively pumps UI/Menu schematic entities (DelayEntity, StopWatchEntity,
//   IntegerDeltaEntity, DeltaEntity, SequenceEntity with deferred command flush) plus
//   purely-UI Pass 1/Pass 2 singleton updaters (LetterBoxUpdater, Map POI providers,
//   RemotePadStatusEntity, ClientUIEntityManagerEntity) on realDeltaTime while paused so
//   Map opening, scrolling Settings lists, Popups, Dimmer, and transitions feel 100% native.
void InstallSinglePlayerPauseFix();

// Fail-safe cleanup invoked on clean DLL_PROCESS_DETACH: immediately unpauses simulation,
// restores MixManager ref-counts, clears EngineSettings pause state, and unregisters hooks.
void ShutdownSinglePlayerPauseFix();

} // namespace ru::gameplay
