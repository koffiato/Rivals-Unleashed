// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;

namespace ru::display {

// Live physical camera parameters published by Photo Mode for the 7-blade Near+Far Diaphragm Bokeh.
// When active == false (regular gameplay, Hideout/garage exit, cutscenes), DiaphragmDof reads
// Frostbite's live DofComponentState / GlobalPostProcessSettings directly so stock SpriteDof is
// replaced cleanly game-wide.
struct DiaphragmDofPhotoParams {
    bool  active        = false; // True when Photo Mode Bokeh (dofMode == 0) drives optics
    bool  disableDof    = false; // True when Photo Mode disables DoF (e.g. Manual Focus at 500m) -> lossless passthrough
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

// Publishes live Photo Mode physical camera parameters (lock-free / SRW-guarded, called on main thread).
void SetDiaphragmDofPhotoParams(const DiaphragmDofPhotoParams& params) noexcept;

// Returns the latest stall-free GPU-sampled 3x3 median optical depth (in meters) at the
// screen-center crosshair while Photo Mode DiaphragmDof is active, or <= 0.0f if unavailable.
float GetCenterCrosshairDepthMeters() noexcept;

// Returns the latest resolved focus plane distance (in meters) computed by DiaphragmDof
// (e.g. live Photo Mode Auto AF surface distance), or <= 0.0f if unavailable.
float GetActiveDofFocusMeters() noexcept;

// Clears any captured Stage 22/23 deferred DoF state for the given view.
void ResetDeferredDof(uint32_t viewIndex = 0u) noexcept;

// Evaluates pending DoF optics and runs the 1x1 FocusMeter pass on linearDepthSrv.
// Returns true if a full color bokeh pass is needed (i.e. not hyperfocal passthrough).
bool PrepareDeferredDof(
    ID3D11DeviceContext* d3dCtx,
    uint32_t             colorWidth,
    uint32_t             colorHeight) noexcept;

// Executes the prepared 7-blade bokeh passes from srcSrv -> dstRtv (must not alias).
// Consumes the prepared state.
bool ExecuteDeferredDof(
    ID3D11DeviceContext*      d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView*   dstRtv,
    bool                      decodeSrgbInput,
    bool                      encodeSrgbOutput) noexcept;

} // namespace ru::display
