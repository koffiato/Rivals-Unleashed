// SPDX-License-Identifier: MIT
#pragma once

#include "photomode/PhotoModeCamera.h"

#include <cstdint>

namespace ru::photomode {

enum class State : uint8_t {
    Inactive = 0,
    Active   = 1,
};

// Capture request payload decoupled from PhotoModeCapture.h so Phase 1-3 modules have zero circular includes.
struct CaptureParams {
    float targetScale = 0.0f; // 0.0f = current render scale, 1.5f = 150%, 2.0f = 200%
    float cropAspect  = 0.0f; // 0.0f = uncropped, > 0.0f = center-crop width/height aspect ratio
    void (*onComplete)(bool ok, const wchar_t* path, uint32_t w, uint32_t h) = nullptr;
};

struct CaptureCallbacks {
    bool (*requestCapture)(const CaptureParams& params) noexcept = nullptr;
    bool (*isCaptureBusy)() noexcept = nullptr;
};

// Lifecycle + per-frame hooks for Phase 2 Effects and World/Vehicle staging modules.
struct SubsystemCallbacks {
    void (*onEnter)() noexcept = nullptr;
    void (*onExit)() noexcept = nullptr;
    void (*onFrameUpdate)(float dtSeconds, bool isPaused) noexcept = nullptr;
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
    bool  toggleControls = false;
    bool  shutter       = false;
    bool  resetCamera   = false;
    bool  toggleCamMode = false;
    bool  togglePause   = false;
    bool  frameStep     = false;
    float sliderDelta   = 0.0f; // continuous fine adjust [-1, +1] when holding left/right
    bool  usingGamepad  = false;
};

struct UiCallbacks {
    void (*onEnter)() noexcept = nullptr;
    void (*onExit)() noexcept = nullptr;
    // Returns true if the Native UI Drawer currently owns directional/cancel/accept input.
    bool (*onFrameUpdate)(float dtSeconds, const UiInputSnapshot& input) noexcept = nullptr;
    // Returns active Composition Guide aspect ratio (e.g. 2.39f, 0.80f), or 0.0f if none/uncropped.
    float (*getActiveGuideAspect)() noexcept = nullptr;
    // Optional notifications for native shutter flash & saved-file toast banner.
    void (*onCaptureStarted)(bool quickSnapshot) noexcept = nullptr;
    void (*onCaptureFinished)(bool ok, const wchar_t* path, uint32_t w, uint32_t h) noexcept = nullptr;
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

// Takes an instant lossless Quick Snapshot (respects PhotoModeCaptureScale & PhotoModeCropToGuide).
void TriggerQuickSnapshot() noexcept;

// Triggers a Photo Mode shutter capture (respects CaptureScale & active guide crop).
void TriggerPhotoModeShutter() noexcept;

// Simulation Pause / Deterministic +1 Tick / Slow-Mo controls (delegated to SinglePlayerPauseFix).
bool  IsSimulationPausedInPhotoMode() noexcept;
bool  IsPauseSupportedInCurrentSession() noexcept;
void  SetSimulationPausedInPhotoMode(bool paused) noexcept;
void  RequestFrameStep() noexcept;
void  SetSlowMoTimeScale(float scale) noexcept;
float GetSlowMoTimeScale() noexcept;

// Hide UI toggle (also returns true while Shutter Capture is settling).
bool IsPhotoModeUiHidden() noexcept;
void SetPhotoModeUiHidden(bool hidden) noexcept;

// Returns true if the most recent input came from a gamepad (for dynamic PC/Xbox button glyphs).
bool IsUsingGamepadInput() noexcept;

// Access to the active PhotoModeCamera controller (Orbit / Free-Fly / 35mm optical primes).
PhotoModeCamera& GetCamera() noexcept;

// Subsystem callback registration (Phase 1 Capture, Phase 2 Effects & World, Phase 3 Native UI).
void RegisterCaptureCallbacks(const CaptureCallbacks& cb) noexcept;
void RegisterEffectsCallbacks(const SubsystemCallbacks& cb) noexcept;
void RegisterWorldCallbacks(const SubsystemCallbacks& cb) noexcept;
void RegisterUiCallbacks(const UiCallbacks& cb) noexcept;

} // namespace ru::photomode
