// SPDX-License-Identifier: MIT
#pragma once

#include <cmath>

namespace ru::photomode {

inline constexpr int kFStopCount        = 9; // 0..8 = f/1.4, f/2.0, f/2.8, f/4.0, f/5.6, f/8.0, f/11, f/16, f/22 (NO Off state)
inline constexpr int kDefaultFStopIndex = 4; // f/5.6

inline constexpr int kShutterSpeedCount        = 8; // 0=Off, 1=1/1000s, 2=1/500s, 3=1/250s, 4=1/125s, 5=1/60s, 6=1/30s, 7=1/15s
inline constexpr int kDefaultShutterSpeedIndex = 4; // 1/125s (matches live gameplay blur)

inline constexpr float kFocusDistanceDisableDofMeters = 500.0f; // Manual focus at 500m disables DoF entirely

inline constexpr int kExposureEvStepCount    = 19; // -3.0 EV .. +3.0 EV in exact 1/3 EV stops (k = -9..+9)
inline constexpr int kDefaultExposureEvIndex = 9;  // 0.0 EV (scene auto-exposure untouched)

inline constexpr int kPhotoModeTonemapDefault = 0; // Vanilla Frostbite scene tonemapper
inline constexpr int kPhotoModeTonemapAgX     = 1; // Rivals-tuned AgX
inline constexpr int kPhotoModeTonemapGT7     = 2; // Rivals-tuned GT7 (Rec.2020)
inline constexpr int kPhotoModeTonemapLinear  = 3; // Native Frostbite TonemapMethod_Linear (0)
inline constexpr int kPhotoModeTonemapCount   = 4;

enum class PhotoModeFocusMode : int {
    Auto   = 0, // Live GPU car-bounded AF (default; L3/MMB toggles Focus-and-Recompose AF-L)
    Car    = 1, // Fixed lock onto player car distance
    Manual = 2, // Manual focus distance slider + L3/MMB crosshair spot-focus
    Count  = 3,
};

// Native Frostbite 3 Photo Mode post-processing state (Tabs 1, 2, 3).
// NOTE: Lens Distortion is intentionally omitted (verified zero native fullscreen distortion shader in NFS14.exe).
struct PhotoModeEffectsState {
    // Tab 1: FILTERS (20 shipped Redview County 3D LUTs via native ColorGradingUpdater)
    int   lutIndex    = 0;     // 0 = None (Scene Default), 1..20 = shipped Redview County LUTs
    float lutStrength = 1.0f;  // 0.0f..1.0f native ColorGradingUpdater blend weight

    // Tab 2: CAMERA EFFECTS (native Frostbite 3 pipelines)
    int                fStopIndex          = kDefaultFStopIndex;      // 0..8 = f/1.4..f/22 (always-on Bokeh DoF)
    int                shutterSpeedIndex   = kDefaultShutterSpeedIndex; // 0..7 = Off, 1/1000s..1/15s
    PhotoModeFocusMode focusMode           = PhotoModeFocusMode::Auto; // 0 = Auto (GPU AF), 1 = Car, 2 = Manual
    float              manualFocusDist     = 6.0f;                    // 0.5f..500.0f meters
    float vignette            = 0.0f;               // 0.0f..1.0f (ForceVignette* with BlurEnable=0 to kill edge-blur)
    float filmGrain           = 0.0f;               // 0.0f..1.0f (GPPS FilmGrain with VE FilmGrain.Enable=0)
    float chromaticAberration = 0.0f;               // 0.0f..1.0f (native full-res Chromostereopsis radial RGB CA in Combine)
    bool  lensFlare           = true;               // WorldRenderSettings::LensFlaresEnable + SunFlareEffectState::Enable

    // Tab 3: COLOR & EXPOSURE (native GlobalPostProcessSettings + custom Tonemapper)
    float exposureEv    = 0.0f; // -3.0f..+3.0f EV stops (0.0f = scene auto-exposure untouched)
    int   tonemapMethod = kPhotoModeTonemapDefault; // 0 = Default (vanilla), 1 = AgX, 2 = GT7, 3 = Linear (native)
    float bloom         = 1.0f; // 0.0f..2.0f (1.0f = scene VE bloom untouched, 0.0f = off)
    float saturation    = 1.0f; // 0.0f..2.0f (1.0f = neutral, 0.0f = grayscale)
    float contrast      = 1.0f; // 0.5f..1.5f (1.0f = neutral)
    float redTint       = 1.0f; // 0.5f..1.5f (Brightness.x)
    float greenTint     = 1.0f; // 0.5f..1.5f (Brightness.y)
    float blueTint      = 1.0f; // 0.5f..1.5f (Brightness.z)
    float hue           = 0.0f; // -180.0f..+180.0f degrees (0.0f = neutral)
};

// Returns true when Photo Mode DoF is disabled (Manual focus set at 500m).
inline bool IsPhotoModeDofDisabled(const PhotoModeEffectsState& state) noexcept {
    return state.focusMode == PhotoModeFocusMode::Manual &&
           std::isfinite(state.manualFocusDist) &&
           state.manualFocusDist >= (kFocusDistanceDisableDofMeters - 0.5f);
}

// Clamps fStopIndex to [0, kFStopCount - 1] and returns physical aperture N (1.4f..22.0f).
float GetFStopValue(int fStopIndex) noexcept;

// Clamps fStopIndex to [0, kFStopCount - 1] and returns human-readable aperture label ("f/1.4" .. "f/22").
const char* GetFStopLabel(int fStopIndex) noexcept;

// Clamps shutterSpeedIndex to [0, kShutterSpeedCount - 1] and returns blur velocity scale.
float GetShutterSpeedBlurScale(int shutterSpeedIndex) noexcept;

// Clamps shutterSpeedIndex to [0, kShutterSpeedCount - 1] and returns max-blur clamp scale.
float GetShutterSpeedMaxBlurScale(int shutterSpeedIndex) noexcept;

// Clamps shutterSpeedIndex to [0, kShutterSpeedCount - 1] and returns EXIF shutter denominator (0 for Off).
uint32_t GetShutterSpeedDenominator(int shutterSpeedIndex) noexcept;

// Clamps shutterSpeedIndex to [0, kShutterSpeedCount - 1] and returns label ("Off", "1/1000s" .. "1/15s").
const char* GetShutterSpeedLabel(int shutterSpeedIndex) noexcept;

// Returns human-readable Focus Mode label ("Auto", "Car", "Manual").
const char* GetFocusModeLabel(PhotoModeFocusMode mode) noexcept;

// Clamps evIndex to [0, kExposureEvStepCount - 1] and returns exact 1/3 EV stop value ((evIndex - 9) / 3.0f).
float GetExposureEvFromIndex(int evIndex) noexcept;

// Snaps an EV stop offset to the nearest discrete 1/3 EV detent index in [0, kExposureEvStepCount - 1].
int GetExposureEvIndex(float exposureEv) noexcept;

// Clamps evIndex to [0, kExposureEvStepCount - 1] and returns SOTA camera dial label ("-3.0 EV" .. "0.0 EV" .. "+3.0 EV").
const char* GetExposureEvLabel(int evIndex) noexcept;

// Returns human-readable tonemapper label ("Default", "AgX", "GT7", "Linear").
const char* GetTonemapMethodLabel(int tonemapMethod) noexcept;

// Installs native post-FX hooks (ColorGradingUpdater::update, Dx11RenderDevice::lock/unlockTexture,
// VisualEnvironmentManager::updateStates).
void InstallPhotoModeEffects() noexcept;

// Restores any active Photo Mode state and cleanly tears down hooks.

// Snapshots all mutated GlobalPostProcessSettings & WorldRenderSettings fields and lazily loads
// all 20 shipped Redview County 3D LUTs on first Photo Mode open.
void OnPhotoModeEnterEffects() noexcept;

// Restores all snapshotted engine settings bit-identically and marks VEM dirty for immediate rebuild.
void OnPhotoModeExitEffects() noexcept;

// Applies the current Photo Mode effects state using live 35mm focal length (mm) and focus distance (m).
// When afLocked is true in Auto focus mode, GPU continuous AF pauses and holds the exact locked focus plane
// passed in autoFocusDistM.
void ApplyPhotoModeEffects(
    const PhotoModeEffectsState& state,
    float focalLengthMm,
    float autoFocusDistM,
    bool afLocked = false) noexcept;

} // namespace ru::photomode
