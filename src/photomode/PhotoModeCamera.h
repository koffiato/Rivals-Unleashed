// SPDX-License-Identifier: MIT
#pragma once

#include "frostbite/Types.h"

#include <cstdint>

namespace ru::photomode {

enum class CameraMode : uint8_t {
    Orbit   = 0, // Spherical orbit around player car with ground clearance & pan (default)
    FreeFly = 1, // 6-DoF damped free-fly camera with Dutch roll & tether radius
};

// Per-frame normalized camera movement/look/lens input vector fed by PhotoMode.
struct CameraInput {
    float moveForward   = 0.0f; // [-1, +1] W/S or LS-Y (Orbit: dolly in/out; FreeFly: forward/back)
    float moveRight     = 0.0f; // [-1, +1] D/A or LS-X (Orbit: pan right/left; FreeFly: strafe)
    float moveUp        = 0.0f; // [-1, +1] E/Q or RT/LT (Orbit: pan up/down; FreeFly: world up/down)
    float lookYaw       = 0.0f; // radians/sec (or mouse-scaled delta already folded into rate)
    float lookPitch     = 0.0f; // radians/sec
    float rollInput     = 0.0f; // [-1, +1] C/Z or RB/LB Dutch roll rate
    int   primeZoomStep = 0;    // discrete click-stop delta (+1 = longer/zoom in, -1 = wider/zoom out)
    bool  boostSpeed    = false;// Shift (3x speed)
    bool  precisionSlow = false;// Ctrl/Alt (0.25x speed)
    bool  resetRoll     = false;// snaps Dutch roll back to 0 deg
};

// Read-only camera telemetry for Phase 2 Effects (DoF thin-lens optics) & Phase 3 Native UI.
struct CameraTelemetry {
    CameraMode          mode              = CameraMode::Orbit;
    fb::LinearTransform transform{};
    fb::Vec3            carPosition{};
    bool                hasPlayerCar      = false;
    int                 primeIndex        = 4;     // 0..10 into kPrimeFocalLengthsMm (default 35mm)
    float               focalLengthMm     = 35.0f; // target 35mm equivalent focal length
    float               liveFovDegrees    = 37.85f;// smoothed vertical FoV in degrees
    float               rollDegrees       = 0.0f;  // [-90, +90]
    float               autoFocusDistance = 4.5f;  // meters from camera to player car center
    float               nearPlane         = 0.05f; // active adaptive near plane in meters
    float               orbitRadius       = 4.8f;
    float               distanceFromCar   = 4.8f;
    float               tetherRadius      = 50.0f;
    bool                tetherUnlocked    = false;
};

class PhotoModeCamera {
public:
    static constexpr int   kPrimeCount = 11;
    static constexpr float kPrimeFocalLengthsMm[kPrimeCount] = {
        14.0f, 18.0f, 24.0f, 28.0f, 35.0f, 50.0f, 55.0f, 85.0f, 105.0f, 135.0f, 200.0f
    };
    static constexpr int   kDefaultPrimeIndex       = 4;     // 35mm
    static constexpr float kSensorHeightMm          = 24.0f; // 35mm full-frame gate (36x24mm)
    static constexpr float kDefaultTetherRadius     = 50.0f;
    static constexpr float kUnlockedTetherRadius    = 500.0f;
    static constexpr float kMinNearPlane            = 0.05f;
    static constexpr float kFarAdaptiveNearPlane    = 0.15f;
    static constexpr float kMinGroundClearance      = 0.20f;
    static constexpr float kMaxRollDegrees          = 90.0f;

    PhotoModeCamera() noexcept = default;

    // Exact 35mm full-frame vertical FoV conversion: vFoV = 2 * atan(24 / (2 * f)).
    static float FocalLengthMmToVerticalFovDeg(float focalLengthMm) noexcept;
    static float VerticalFovDegToFocalLengthMm(float vFovDeg) noexcept;
    static int   FindNearestPrimeIndex(float focalLengthMm) noexcept;

    // SEH-guarded player car transform reader (*0x141D89B58 -> +0x618 -> +0x13F0 / +0x1360).
    static bool TryReadPlayerCarTransform(fb::LinearTransform& outTransform) noexcept;

    // Initializes a new Photo Mode session from the live gameplay camera pose.
    void BeginSession(const fb::LinearTransform& initialCameraTransform, float initialFovDeg) noexcept;

    // Resets camera back to the default Orbit framing around the player car (35mm, 0 roll).
    void Reset() noexcept;

    // Advances camera smoothing/kinematics for the current render frame.
    // Pass frozen=true while Shutter Capture is settling SMAA T2x / super-sampled RTs.
    void Update(
        float dtSeconds,
        const CameraInput& input,
        bool frozen,
        fb::LinearTransform& outTransform,
        float& outVerticalFovDeg,
        float& outNearPlane,
        float& outAutoFocusDist) noexcept;

    void       SetMode(CameraMode mode) noexcept;
    void       ToggleMode() noexcept;
    CameraMode GetMode() const noexcept;

    void  StepPrimeZoom(int deltaSteps) noexcept;
    void  SetPrimeIndex(int index) noexcept;
    int   GetPrimeIndex() const noexcept;
    float GetFocalLengthMm() const noexcept;
    float GetLiveFovDegrees() const noexcept;

    void  SetRollDegrees(float degrees) noexcept;
    float GetRollDegrees() const noexcept;

    void  SetTetherUnlocked(bool unlocked) noexcept;
    bool  IsTetherUnlocked() const noexcept;
    void  SetTetherRadius(float meters) noexcept;
    float GetTetherRadius() const noexcept;

    float           GetAutoFocusDistance() const noexcept;
    CameraTelemetry GetTelemetry() const noexcept;

private:
    void SyncOrbitFromPose(const fb::Vec3& camPos, float yawRad, float pitchRad) noexcept;
    void SyncFreeFlyFromOrbit() noexcept;
    void ClampToTether(fb::Vec3& pos) const noexcept;
    fb::LinearTransform BuildFrostbiteCameraTransform(
        const fb::Vec3& pos,
        float yawRad,
        float pitchRad,
        float rollRad) const noexcept;
    float ComputeAdaptiveNearPlane(float distToCar, float focalLengthMm) const noexcept;

    mutable SRWLOCK m_lock = SRWLOCK_INIT;

    CameraMode m_mode = CameraMode::Orbit;

    // Anchor (player car world position + look-at height offset)
    fb::Vec3 m_carPos{};
    fb::Vec3 m_anchorPos{};
    bool     m_hasCar = false;

    // Initial entry snapshot for clean Reset()
    fb::LinearTransform m_initialTransform{};
    float               m_initialFovDeg = 37.85f;

    // Orbit target & damped state
    float    m_orbitTargetYaw    = 0.0f;
    float    m_orbitTargetPitch  = 0.14f; // slight downward hero angle (~8 deg)
    float    m_orbitTargetRadius = 4.8f;
    fb::Vec3 m_orbitTargetPan{};

    float    m_orbitYaw    = 0.0f;
    float    m_orbitPitch  = 0.14f;
    float    m_orbitRadius = 4.8f;
    fb::Vec3 m_orbitPan{};

    // Free-Fly target & damped state
    fb::Vec3 m_freeTargetPos{};
    fb::Vec3 m_freePos{};
    float    m_freeTargetYaw   = 0.0f;
    float    m_freeTargetPitch = 0.0f;
    float    m_freeYaw         = 0.0f;
    float    m_freePitch       = 0.0f;

    // Shared Dutch roll & 35mm optical prime state
    float m_targetRollDeg = 0.0f;
    float m_rollDeg       = 0.0f;
    int   m_primeIndex    = kDefaultPrimeIndex;
    float m_liveFovDeg    = 37.85f;

    // Tether configuration
    float m_tetherRadius   = kDefaultTetherRadius;
    bool  m_tetherUnlocked = false;

    // Latest computed outputs (for telemetry queries)
    fb::LinearTransform m_liveTransform{};
    float               m_liveAutoFocusDist = 4.8f;
    float               m_liveNearPlane     = kMinNearPlane;
};

} // namespace ru::photomode
