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

// Registers or clears the Photo Mode per-frame camera override callback.
void SetPhotoModeCameraCallback(PhotoModeCameraCallback callback) noexcept;

// Marks all tracked CinebotCamera instances discontinuous (cameraCut = true) and schedules
// immediate RenderView near-plane restoration so exiting Photo Mode has zero snap/streak.
void NotifyPhotoModeCameraExit() noexcept;

// Returns the most recent live gameplay camera transform and vertical FoV (degrees).
bool GetLastGameplayCameraPose(fb::LinearTransform& outTransform, float& outFovDegrees) noexcept;

} // namespace ru::interp
