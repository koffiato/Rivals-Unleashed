// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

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
//   bridges non-'Pau0' AudioCore generator voices ('Gns0' Ginsu engines) via a
//   SoundGraphVoiceUpdater::update (0x141077CF0) spawn-gate + AudioCore::Voice::setPauseState
//   (0x140FF63B0) + slot-0 pre-mix callback ([audioCoreSys + 0x150]) for exact 1-block
//   (256-sample) 'Sen0' fades, and silences controller rumble on pause entry.
// - Selectively pumps UI/Menu schematic entities (DelayEntity, StopWatchEntity,
//   IntegerDeltaEntity, DeltaEntity, SequenceEntity with deferred command flush) plus
//   purely-UI / Map-Route Pass 1/Pass 2 singleton updaters (LetterBoxUpdater,
//   ClientDestinationManagerEntity, ClientUIDestinationTrackerEntity, Map POI providers,
//   RemotePadStatusEntity, ClientUIEntityManagerEntity) on realDeltaTime while paused so
//   Map opening, GPS Set Route, scrolling Settings lists, Popups, Dimmer, and transitions
//   feel 100% native.
void InstallSinglePlayerPauseFix();

// Fail-safe cleanup invoked on clean DLL_PROCESS_DETACH: unregisters hooks, unpauses
// simulation, restores MixManager ref-counts, destroys the AudioCore slot-0 callback,
// resumes any paused non-'Pau0' voices under [audioCoreSys + 0x118], drains in-flight
// mixer cycles ([audioCoreSys + 0x220]), and clears EngineSettings pause state.
void ShutdownSinglePlayerPauseFix();

// Photo Mode pause / slow-mo integration API (reuses verified 5-factor Solo SP gate):
// Returns true if the current session is eligible for simulation pause in Photo Mode
// (ClientState_Ingame, not in Hideout/Garage, local non-loading Server, <= 1 ServerPeer
// connection, offline/Single-Player AllDrive state). Independent of SinglePlayerPause INI toggle.
bool IsPhotoModePauseEligible() noexcept;

// Engages or disengages simulation pause on behalf of Photo Mode (coexists cleanly with
// Driving Pause Menu pause via logical OR; silences world audio clicklessly & zeroes rumble).
void SetPhotoModePauseRequested(bool paused) noexcept;

// Sets Slow-Mo GameTimeSettings::TimeScale (+0x48) in [0.05f, 1.0f] when unpaused in Solo SP.
// Passing <= 0.0f or >= 0.9999f restores normal time scale cleanly.
void SetPhotoModeTimeScale(float scale) noexcept;

// Returns true while Frostbite's fullscreen UI/Flow/FadeWidget screen (used by crash resets
// and transitions) is actively enabled in UISystem.
bool IsScreenFadeActive() noexcept;

// Thread-safe atomic snapshots updated on Main::update every frame for cross-thread consumers
// (e.g. Render Thread Scaleform Advance pacing and PlanarReflection scaling).
bool IsUiContextStateReady() noexcept;
bool IsInGarageOrHideout() noexcept;
bool IsDrivingMenuOpen() noexcept;
bool IsScreenFadeActiveCached() noexcept;
bool IsWeatherStateValid() noexcept;
bool IsWeatherWet() noexcept;
uint64_t GetMainFrameSequence() noexcept;

} // namespace ru::gameplay
