// SPDX-License-Identifier: MIT
#pragma once

#include "frostbite/Types.h"

namespace ru::interp {

struct PhotoModeCameraOverride {
    fb::LinearTransform transform{};
    float fovDegrees       = 0.0f; // vertical FoV in degrees (> 0)
    float nearPlane        = 0.0f; // > 0 overrides RenderView::setNearPlane (0x1405AF460) on view + 0xE50
    float dofFocusDistance = 0.0f; // > 0 writes Camera::m_dofFocusDistance (+0xB4)
};

// Callback invoked every render frame inside CinebotCamera::postFrameUpdate (0x1400F7D30),
// even while engine::IsSimulationPaused() is true.
// Return true to apply outOverride onto the active CinebotCamera and RenderView.
using PhotoModeCameraCallback = bool (*)(
    const fb::LinearTransform& lastGameplayTransform,
    float lastGameplayFovDegrees,
    float renderDeltaTime,
    PhotoModeCameraOverride& outOverride) noexcept;

// Installs per-instance CinebotCamera interpolation hooks (eliminating shared static globals
// and camera-cut origin-lerp artifacts) and the Photo Mode camera/near-plane override hooks.
void ApplyCameraInterpolation();

// Restores CinebotCamera vtable patches, disables/drains inline hooks, and releases state.
void ShutdownCameraInterpolation();

// Returns true when the primary ClientCameraView active camera is a Timeline cutscene camera
// (CameraTrackBase::CameraTrackCamera 0x141431D40 or AntCameraTrackCamera 0x141431E90).
bool IsActiveCameraTimelineCutscene() noexcept;

// Registers or clears the Photo Mode per-frame camera override callback.
void SetPhotoModeCameraCallback(PhotoModeCameraCallback callback) noexcept;

// Marks all tracked CinebotCamera instances discontinuous (cameraCut = true) and schedules
// immediate RenderView near-plane restoration so exiting Photo Mode has zero snap/streak.
void NotifyPhotoModeCameraExit() noexcept;

// Returns the most recent live gameplay camera transform and vertical FoV (degrees).
bool GetLastGameplayCameraPose(fb::LinearTransform& outTransform, float& outFovDegrees) noexcept;

// Returns the most recent interpolated 3D world look-at target point (shot.target) and distance
// (meters) from the active CinebotCamera. If outIsExternalDriving is non-null, writes whether the
// active Cinebot shot came from ExternalDrivingControllerEntity (shot.safeTargetValid == true).
// Returns false if no valid Cinebot target point has been published yet.
bool GetLastCinebotFocus(
    fb::Vec3& outFocusWorld,
    float& outFocusDist,
    bool* outIsExternalDriving = nullptr) noexcept;

// Returns the most recent interpolated 3D distance (meters) from the active CinebotCamera
// position to its composed focus/look-at point, or <= 0.0f if unavailable.
float GetLastCinebotTargetDistance() noexcept;

// Evaluates the interpolated CinebotCamera world transform for cameraPtr at interpolationFactor
// (matching what CinebotCamera::postFrameUpdate commits later in the frame), so UpdatePass_PostFrame
// consumers like ClientUIScreenEffectEntity do not rotate current-t velocity by a 1-frame-stale camera.
// Returns false if cameraPtr is not an actively interpolated CinebotCamera (caller falls back to getTransform()).
bool TryEvaluateInterpolatedCameraTransform(
    const void* cameraPtr,
    float interpolationFactor,
    fb::LinearTransform& outTransform) noexcept;

} // namespace ru::interp
