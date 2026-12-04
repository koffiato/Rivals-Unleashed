// SPDX-License-Identifier: MIT
#pragma once

#include "photomode/PhotoModeCamera.h"

#include <cstdint>

namespace ru::photomode {

enum class State : uint8_t {
    Inactive = 0,
    Active   = 1,
};

// Per-frame edge-triggered & continuous input snapshot forwarded to Phase 3 Native UI.
struct UiInputSnapshot {
    bool  navUp         = false;
    bool  navDown       = false;
    bool  navLeft       = false;
    bool  navRight      = false;
    bool  tabPrev       = false;
    bool  tabNext       = false;
    bool  accept        = false;
    bool  cancel        = false;
    bool  toggleUi      = false;
    bool  toggleDrawer  = false;
    bool  shutter       = false;
    bool  toggleCamMode = false;
    bool  togglePause   = false;
    float sliderDelta   = 0.0f; // legacy field (always 0.0f; sliders use discrete step/repeat via navLeft/navRight)
    bool  usingGamepad  = false;
};

// Installs Photo Mode input hooks (XInputGetState IAT 0x1413AB150, InputCache::getLevel 0x14028AB50),
// keyboard/mouse routing callbacks, and camera override callback.
void InstallPhotoMode() noexcept;

// Cleanly exits Photo Mode if active, restores all hooks/IAT slots, and drains active hook calls.
void ShutdownPhotoMode() noexcept;

// Fast lock-free state queries.
bool  IsPhotoModeActive() noexcept;
State GetPhotoModeState() noexcept;

// Enters Photo Mode from the Driving Pause Menu (bypasses the menu-closed hotkey gate).
void EnterPhotoModeFromMenu() noexcept;

// Cleanly exits Photo Mode, arms ReleaseLatch, and restores simulation/camera/effects/world/UI.
void ExitPhotoMode() noexcept;

// Takes an instant 1x lossless Quick Snapshot (current render scale, full frame without CropToGuide).
void TriggerQuickSnapshot() noexcept;

// Triggers a Photo Mode shutter capture (respects CaptureScale & active guide crop).
void TriggerPhotoModeShutter() noexcept;

// Simulation Pause / Slow-Mo controls (delegated to SinglePlayerPauseFix).
bool  IsSimulationPausedInPhotoMode() noexcept;
bool  IsPauseSupportedInCurrentSession() noexcept;
void  SetSimulationPausedInPhotoMode(bool paused) noexcept;
void  SetSlowMoTimeScale(float scale) noexcept;
float GetSlowMoTimeScale() noexcept;

// Hide UI toggle (also returns true while Shutter Capture is settling).
bool IsPhotoModeUiHidden() noexcept;
void SetPhotoModeUiHidden(bool hidden) noexcept;

// Returns true if the most recent input came from a gamepad (for dynamic PC/Xbox button glyphs).
bool IsUsingGamepadInput() noexcept;

// Access to the active PhotoModeCamera controller (Orbit / Free-Fly / 35mm optical primes).
PhotoModeCamera& GetCamera() noexcept;

} // namespace ru::photomode
