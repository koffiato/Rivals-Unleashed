// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::photomode {

enum class CompositionGuide : int {
    Off            = 0,
    RuleOfThirds   = 1, // 3x3 hairline grid (1/3, 2/3)
    GoldenRatio    = 2, // Phi hairline grid (0.382, 0.618)
    Cinemascope239 = 3, // Native RaceUIElementLetterBox 2.39:1 top/bottom bars
    Portrait45     = 4, // Native RaceUIElementLetterBox 4:5 left/right pillarbox
    Count          = 5,
};

enum class PhotoModeTab : int {
    Camera      = 0, // Tab 1: Optical Prime, Roll, DoF, Vignette, Film Grain, Chromatic Ab, Lens Flare
    Color       = 1, // Tab 2: Color Filter (LUT), Filter Strength, Exposure, Tonemapper, Bloom, Saturation, Contrast, RGB Tints, Hue
    WorldAndCar = 2, // Tab 3: Camera Mode, Pause, Slow-Mo, ToD, Weather, Driver, Lights, Aero, Guide, Capture Res
    Count       = 3,
};

enum class UiRowKind : uint8_t {
    Slider        = 0, // Unipolar [0.0 .. 1.0] fill bar
    BipolarSlider = 1, // Bipolar [-1.0 .. +1.0] fill bar with center-line zero tick
    Selector      = 2, // < value > discrete selector
    Action        = 3, // Single-press action button (e.g. Reset Effects)
};

struct PhotoModeUiRow {
    const char* label = "";       // "ID_RU_PHOTO_MODE_*" localization key or literal UTF-8
    char valueText[64]{};         // Live formatted value string (e.g. "35mm", "f/2.8", "+0.50 EV")
    UiRowKind kind = UiRowKind::Slider;
    float normalizedValue = 0.0f; // [0..1] for Slider, [-1..+1] for BipolarSlider
    bool canPrev = true;          // Left chevron state for Selector rows
    bool canNext = true;          // Right chevron state for Selector rows
    bool enabled = true;          // False dims row (kept synced with !disabled)
    bool disabled = false;        // True greys out row & suppresses selector arrows (e.g. Pause/Time in MP)
};

struct PhotoModeUiViewModel {
    static constexpr int kPrimeCount     = 11;
    static constexpr int kMaxVisibleRows = 9;
    static constexpr int kMaxRowsPerTab  = 20;

    // Master visibility & mode flags
    bool active              = false;
    bool hideUi              = false; // Hides Reticle, Drawer & Prompt Bar (keeps active Guide visible)
    bool hideAllForCapture   = false; // Hides everything including Guides & Toast during Shutter Capture
    bool showEffectsDrawer   = true;
    bool isCopFaction        = false; // False = Racer Red accent, True = Cop Cyan accent
    bool usingController     = false; // Adapts Paginator & Prompt Bar glyphs/labels
    int  controllerButtonMode = 0;    // 0 = L3, 1 = R3 (NFS 2015), 2 = Off

    // Simulation & camera state badges
    bool isWorldPaused       = true;
    bool isLiveOnlineSession = false;
    bool isFreeFlyMode       = false; // False = Orbit, True = Free-Fly

    // Layer 1: Composition Guides
    CompositionGuide guide   = CompositionGuide::Off;

    // Layer 2: Center Target Reticle & Optical Prime Zoom Bar
    int   activePrimeIndex    = 4;     // 0..10: 14, 18, 24, 28, 35, 50, 55, 85, 105, 135, 200 mm
    float focalLengthMm       = 35.0f;
    float rollDegrees         = 0.0f;
    bool  dofEnabled          = true;  // Physical camera DoF is always active (f/1.4 .. f/22)
    float fStop               = 5.6f;  // Active aperture f-number (default f/5.6)
    bool  autoFocus           = true;
    float focusDistanceMeters = 4.2f;
    float exposureEv          = 0.0f;

    // Layer 3: 3-Tab Effects Drawer
    PhotoModeTab activeTab    = PhotoModeTab::Camera;
    int selectedRowIndex      = 0;
    int totalRowCount         = 0;
    PhotoModeUiRow rows[kMaxRowsPerTab]{};
};

// Installs the 100% native Frostbite 3 Photo Mode UI blueprint injector (RacerHUD & CopHUD)
// and selective 2D HUD / 3D AR / Waypoint suppression hooks.
void InstallPhotoModeUI();

// Cleanly disables hooks, drains active calls, and clears live entity references on DLL teardown.
void ShutdownPhotoModeUI();

// Pushes the latest Photo Mode state for live per-frame native Frostbite UI updates
// (works continuously even while Main::m_isPaused == true).
// Set allowAudio = false on teardown/shutdown or non-user exits (e.g. DLL unload, session/level change)
// so native EventBroadcasterManager UI audio is never fired while audio schematics are tearing down.
void SyncPhotoModeUI(const PhotoModeUiViewModel& vm, bool allowAudio = true) noexcept;

// Displays a timed native Frostbite toast banner (e.g. "SNAPSHOT SAVED — 3840x2160 PNG").
// Also renders cleanly during normal driving for Quick Snapshot feedback.
void ShowPhotoModeToast(const char* text, float seconds = 2.5f) noexcept;

// Triggers a crisp camera-shutter white flash decay animation on the native Frostbite UI layer.
void TriggerPhotoModeShutterFlash() noexcept;

// Triggers a crisp optical focus-lock reticle contraction + focus readout glint + subtle native click
// (used when the player taps L3 to spot-focus in Manual Focus mode).
void TriggerPhotoModeFocusLockFeedback() noexcept;

// Registers the callback invoked when the player selects the PHOTO MODE tab in the Driving Pause Menu.
void SetLaunchFromMenuCallback(void (*callback)()) noexcept;

// Returns true while Photo Mode UI / HUD suppression is active.
bool IsPhotoModeUiActive() noexcept;

// Returns true if the most recently instantiated driving HUD blueprint was CopHUD (false = RacerHUD).
bool IsCurrentHudCopFaction() noexcept;

} // namespace ru::photomode
