// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::display {

// Live physical camera parameters published by Photo Mode for the 7-blade Near+Far Diaphragm Bokeh.
// When active == false (regular gameplay, Hideout/garage exit, cutscenes), DiaphragmDof reads
// Frostbite's live DofComponentState / GlobalPostProcessSettings directly so stock SpriteDof is
// replaced seamlessly game-wide.
struct DiaphragmDofPhotoParams {
    bool  active        = false; // True when Photo Mode Bokeh (dofMode == 0) drives optics
    bool  useAutoFocus  = false; // True in Photo Mode "Auto" (live GPU car-bounded AF; focusDistM = anchor fallback)
    float focalLengthMm = 35.0f; // 35mm full-frame equivalent focal length (14..200 mm)
    float fStop         = 5.6f;  // Physical aperture N (1.4..22.0)
    float focusDistM    = 6.0f;  // Car anchor (in Auto/Car) or manual focus plane distance in meters (0.3..500 m)
    bool  captureBoost  = false; // True on Photo Mode PNG capture frames (6-ring 148-tap gather)
};

// Installs the PostProcessSystem::drawSpriteDof (0x1405CB8F0) hook replacing stock SpriteDof
// globally with a fast, 7-blade Cinema Prime Near+Far Diaphragm Bokeh DX11 pipeline.
void InstallDiaphragmDof() noexcept;

// Cleanly disables the hook, drains in-flight calls, and releases all D3D11 resources.
void ShutdownDiaphragmDof() noexcept;

// Returns true if the global DiaphragmDof hook is installed and active.
bool IsDiaphragmDofInstalled() noexcept;

// Publishes live Photo Mode physical camera parameters (lock-free / SRW-guarded, called on main thread).
void SetDiaphragmDofPhotoParams(const DiaphragmDofPhotoParams& params) noexcept;

// Returns the latest stall-free GPU-sampled 3x3 median optical depth (in meters) at the
// screen-center crosshair while Photo Mode DiaphragmDof is active, or <= 0.0f if unavailable.
float GetCenterCrosshairDepthMeters() noexcept;

// Returns the latest resolved focus plane distance (in meters) computed by DiaphragmDof
// (e.g. live Photo Mode Auto AF surface distance), or <= 0.0f if unavailable.
float GetActiveDofFocusMeters() noexcept;

} // namespace ru::display
