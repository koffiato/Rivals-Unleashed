// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeCamera.h"

#include "core/Memory.h"
#include "interpolation/VehicleInterpolation.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ru::photomode {
namespace {

constexpr uintptr_t kGlobalLocalPlayerVehiclePtr    = 0x141D89B58ULL; // ClientRaceVehicleEntity*
constexpr size_t    kOffVehicleEntityComponent      = 0x618ULL;       // ClientRaceVehicleComponent*
constexpr size_t    kOffVehicleTransformCache       = 0x1360ULL;      // fb::LinearTransform (always valid)
constexpr size_t    kOffVehicleInterpolatedValue    = 0x13F0ULL;      // fb::LinearTransform (valid when VehicleInterpolation active)

constexpr float kPi      = 3.14159265358979323846f;
constexpr float kDeg2Rad = kPi / 180.0f;
constexpr float kRad2Deg = 180.0f / kPi;

constexpr float kCarLookAtHeightOffset = 0.75f;
constexpr float kMinOrbitRadius        = 1.6f;
constexpr float kMaxOrbitPanRadius     = 10.0f;
constexpr float kMinOrbitPitchRad      = -15.0f * kDeg2Rad;
constexpr float kMaxOrbitPitchRad      =  84.0f * kDeg2Rad;
constexpr float kMaxFreePitchRad       =  89.0f * kDeg2Rad;

constexpr float kOrbitMoveSpeed        = 6.5f;   // m/s dolly & pan
constexpr float kFreeFlyBaseSpeed      = 9.0f;   // m/s
constexpr float kBoostMultiplier       = 3.0f;
constexpr float kPrecisionMultiplier   = 0.25f;
constexpr float kRollSpeedDegPerSec    = 45.0f;  // deg/sec

constexpr float kPosSmoothRate         = 14.0f;
constexpr float kRotSmoothRate         = 18.0f;
constexpr float kFovSmoothRate         = 14.0f;

constexpr bool IsValidUserPtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

inline bool IsFiniteVec3(const fb::Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline fb::Vec3 CrossVec3(const fb::Vec3& a, const fb::Vec3& b) noexcept {
    return fb::Vec3(
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x);
}

inline float DotVec3(const fb::Vec3& a, const fb::Vec3& b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline fb::Vec3 NormalizeVec3(const fb::Vec3& v, const fb::Vec3& fallback) noexcept {
    const float lenSq = v.lengthSq();
    if (!(lenSq > 1e-10f) || !std::isfinite(lenSq)) {
        return fallback;
    }
    const float invLen = 1.0f / std::sqrt(lenSq);
    return fb::Vec3(v.x * invLen, v.y * invLen, v.z * invLen);
}

inline float ExpAlpha(float rate, float dt) noexcept {
    if (dt <= 0.0f) {
        return 0.0f;
    }
    return 1.0f - std::exp(-rate * dt);
}

inline float WrapAngleRad(float angle) noexcept {
    while (angle > kPi)  angle -= 2.0f * kPi;
    while (angle < -kPi) angle += 2.0f * kPi;
    return angle;
}

inline float DampAngleRad(float current, float target, float alpha) noexcept {
    const float diff = WrapAngleRad(target - current);
    return WrapAngleRad(current + diff * alpha);
}

bool ReadPlayerCarTransformSeh(bool readInterpolated, fb::LinearTransform* outTransform) noexcept {
    if (outTransform == nullptr) {
        return false;
    }
    __try {
        const uintptr_t carEntity = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        if (!IsValidUserPtr(carEntity)) {
            return false;
        }
        const uintptr_t comp = *reinterpret_cast<const uintptr_t*>(carEntity + kOffVehicleEntityComponent);
        if (!IsValidUserPtr(comp)) {
            return false;
        }

        if (readInterpolated) {
            const auto* interpT = reinterpret_cast<const fb::LinearTransform*>(comp + kOffVehicleInterpolatedValue);
            if (IsFiniteVec3(interpT->trans) && interpT->trans.lengthSq() > 1e-6f) {
                *outTransform = *interpT;
                return true;
            }
        }

        const auto* cacheT = reinterpret_cast<const fb::LinearTransform*>(comp + kOffVehicleTransformCache);
        if (IsFiniteVec3(cacheT->trans) && cacheT->trans.lengthSq() > 1e-6f) {
            *outTransform = *cacheT;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ExtractYawPitchRollFromFrostbiteTransform(
    const fb::LinearTransform& t,
    float& outYawRad,
    float& outPitchRad,
    float& outRollDeg) noexcept {
    // Verified Frostbite RH camera basis (world_cam_re.md Section 1.2):
    //   row 0 (left)    = +Right
    //   row 1 (up)      = +Up
    //   row 2 (forward) = +Back = -LookDir  =>  LookDir = -t.forward
    const fb::Vec3 lookDir = NormalizeVec3(
        fb::Vec3(-t.forward.x, -t.forward.y, -t.forward.z),
        fb::Vec3(0.0f, 0.0f, -1.0f));

    outPitchRad = std::asin(fb::clamp(lookDir.y, -0.9999f, 0.9999f));
    outYawRad   = std::atan2(lookDir.x, lookDir.z);

    const fb::Vec3 worldUp(0.0f, 1.0f, 0.0f);
    const fb::Vec3 right0 = NormalizeVec3(CrossVec3(lookDir, worldUp), fb::Vec3(1.0f, 0.0f, 0.0f));
    const fb::Vec3 up0    = NormalizeVec3(CrossVec3(right0, lookDir), worldUp);
    const float rollRad   = std::atan2(-DotVec3(t.left, up0), DotVec3(t.left, right0));
    outRollDeg            = fb::clamp(rollRad * kRad2Deg, -PhotoModeCamera::kMaxRollDegrees, PhotoModeCamera::kMaxRollDegrees);
}

} // namespace

float PhotoModeCamera::FocalLengthMmToVerticalFovDeg(float focalLengthMm) noexcept {
    const float f = std::max(focalLengthMm, 1.0f);
    const float vFovRad = 2.0f * std::atan(kSensorHeightMm / (2.0f * f));
    return fb::clamp(vFovRad * kRad2Deg, 1.0f, 150.0f);
}

float PhotoModeCamera::VerticalFovDegToFocalLengthMm(float vFovDeg) noexcept {
    const float clampedDeg = fb::clamp(vFovDeg, 1.0f, 150.0f);
    const float halfRad    = (clampedDeg * 0.5f) * kDeg2Rad;
    const float t          = std::tan(halfRad);
    if (!(t > 1e-5f) || !std::isfinite(t)) {
        return kPrimeFocalLengthsMm[kDefaultPrimeIndex];
    }
    return kSensorHeightMm / (2.0f * t);
}

int PhotoModeCamera::FindNearestPrimeIndex(float focalLengthMm) noexcept {
    int bestIdx    = kDefaultPrimeIndex;
    float bestDiff = 1e9f;
    for (int i = 0; i < kPrimeCount; ++i) {
        const float diff = std::fabs(kPrimeFocalLengthsMm[i] - focalLengthMm);
        if (diff < bestDiff) {
            bestDiff = diff;
            bestIdx  = i;
        }
    }
    return bestIdx;
}

bool PhotoModeCamera::TryReadPlayerCarTransform(fb::LinearTransform& outTransform) noexcept {
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return false;
    }
    const bool useInterp = ru::interp::IsVehicleInterpolationActive();
    return ReadPlayerCarTransformSeh(useInterp, &outTransform);
}

void PhotoModeCamera::BeginSession(const fb::LinearTransform& initialCameraTransform, float initialFovDeg) noexcept {
    fb::LinearTransform carT(fb::LinearTransform::Identity);
    const bool hasCar = TryReadPlayerCarTransform(carT);

    AcquireSRWLockExclusive(&m_lock);

    m_initialTransform = initialCameraTransform;
    m_initialFovDeg    = (std::isfinite(initialFovDeg) && initialFovDeg > 1.0f && initialFovDeg < 150.0f)
                             ? initialFovDeg
                             : FocalLengthMmToVerticalFovDeg(kPrimeFocalLengthsMm[kDefaultPrimeIndex]);

    m_hasCar = hasCar;
    if (hasCar) {
        m_carPos    = carT.trans;
        m_anchorPos = m_carPos + fb::Vec3(0.0f, kCarLookAtHeightOffset, 0.0f);
    } else if (IsFiniteVec3(initialCameraTransform.trans) && initialCameraTransform.trans.lengthSq() > 1e-6f) {
        const fb::Vec3 lookDir = NormalizeVec3(
            fb::Vec3(-initialCameraTransform.forward.x, -initialCameraTransform.forward.y, -initialCameraTransform.forward.z),
            fb::Vec3(0.0f, 0.0f, -1.0f));
        m_carPos    = initialCameraTransform.trans + lookDir * 4.8f;
        m_anchorPos = m_carPos;
    }

    // Match closest 35mm prime click-stop to the gameplay vertical FoV for a seamless open.
    const float equivMm = VerticalFovDegToFocalLengthMm(m_initialFovDeg);
    m_primeIndex        = FindNearestPrimeIndex(equivMm);
    m_liveFovDeg        = m_initialFovDeg;

    m_mode           = CameraMode::Orbit;
    m_tetherRadius   = kDefaultTetherRadius;
    m_tetherUnlocked = false;

    float initYaw = 0.0f;
    float initPitch = 0.0f;
    float initRollDeg = 0.0f;
    ExtractYawPitchRollFromFrostbiteTransform(initialCameraTransform, initYaw, initPitch, initRollDeg);

    m_targetRollDeg = 0.0f;
    m_rollDeg       = 0.0f;

    const fb::Vec3 startPos =
        (IsFiniteVec3(initialCameraTransform.trans) && initialCameraTransform.trans.lengthSq() > 1e-6f)
            ? initialCameraTransform.trans
            : (m_anchorPos + fb::Vec3(0.0f, 1.2f, 4.8f));

    SyncOrbitFromPose(startPos, initYaw, initPitch);
    m_freePos         = startPos;
    m_freeTargetPos   = startPos;
    m_freeYaw         = initYaw;
    m_freeTargetYaw   = initYaw;
    m_freePitch       = initPitch;
    m_freeTargetPitch = initPitch;

    m_liveTransform     = initialCameraTransform;
    m_liveAutoFocusDist = fb::clamp((m_anchorPos - startPos).length(), 0.25f, 500.0f);
    m_liveNearPlane     = ComputeAdaptiveNearPlane(m_liveAutoFocusDist, kPrimeFocalLengthsMm[m_primeIndex]);

    ReleaseSRWLockExclusive(&m_lock);
}

void PhotoModeCamera::Reset() noexcept {
    fb::LinearTransform carT(fb::LinearTransform::Identity);
    const bool hasCar = TryReadPlayerCarTransform(carT);

    AcquireSRWLockExclusive(&m_lock);

    if (hasCar) {
        m_hasCar    = true;
        m_carPos    = carT.trans;
        m_anchorPos = m_carPos + fb::Vec3(0.0f, kCarLookAtHeightOffset, 0.0f);
    }

    m_mode          = CameraMode::Orbit;
    m_primeIndex    = kDefaultPrimeIndex; // 35mm hero lens
    m_targetRollDeg = 0.0f;
    m_orbitTargetPan = fb::Vec3(0.0f, 0.0f, 0.0f);

    // Classic 3/4 front-quarter automotive hero angle relative to car heading if available.
    float carYaw = 0.0f;
    if (hasCar) {
        carYaw = std::atan2(carT.forward.x, carT.forward.z);
    }
    m_orbitTargetYaw    = WrapAngleRad(carYaw + 0.55f);
    m_orbitTargetPitch  = 10.0f * kDeg2Rad;
    m_orbitTargetRadius = 4.6f;

    ReleaseSRWLockExclusive(&m_lock);
}

void PhotoModeCamera::SyncOrbitFromPose(const fb::Vec3& camPos, float yawRad, float pitchRad) noexcept {
    const fb::Vec3 offset = camPos - m_anchorPos;
    const float dist      = offset.length();
    const float maxR      = m_tetherUnlocked ? kUnlockedTetherRadius : m_tetherRadius;

    if (dist > 0.2f && std::isfinite(dist)) {
        const fb::Vec3 dirFromAnchor = offset * (1.0f / dist);
        m_orbitYaw    = std::atan2(dirFromAnchor.x, dirFromAnchor.z);
        m_orbitPitch  = fb::clamp(std::asin(fb::clamp(dirFromAnchor.y, -0.9999f, 0.9999f)), kMinOrbitPitchRad, kMaxOrbitPitchRad);
        m_orbitRadius = fb::clamp(dist, kMinOrbitRadius, maxR);
    } else {
        m_orbitYaw    = WrapAngleRad(yawRad + kPi);
        m_orbitPitch  = fb::clamp(-pitchRad, kMinOrbitPitchRad, kMaxOrbitPitchRad);
        m_orbitRadius = 4.8f;
    }

    m_orbitTargetYaw    = m_orbitYaw;
    m_orbitTargetPitch  = m_orbitPitch;
    m_orbitTargetRadius = m_orbitRadius;
    m_orbitPan          = fb::Vec3(0.0f, 0.0f, 0.0f);
    m_orbitTargetPan    = fb::Vec3(0.0f, 0.0f, 0.0f);
}

void PhotoModeCamera::SyncFreeFlyFromOrbit() noexcept {
    const fb::Vec3 pivot = m_anchorPos + m_orbitPan;
    const float cosPitch = std::cos(m_orbitPitch);
    const fb::Vec3 offset(
        std::sin(m_orbitYaw) * cosPitch * m_orbitRadius,
        std::sin(m_orbitPitch) * m_orbitRadius,
        std::cos(m_orbitYaw) * cosPitch * m_orbitRadius);
    fb::Vec3 camPos = pivot + offset;
    if (m_hasCar) {
        const float minY = m_carPos.y + kMinGroundClearance;
        if (camPos.y < minY) {
            camPos.y = minY;
        }
    }

    const fb::Vec3 lookDir = NormalizeVec3(pivot - camPos, fb::Vec3(0.0f, 0.0f, -1.0f));
    m_freePos         = camPos;
    m_freeTargetPos   = camPos;
    m_freePitch       = fb::clamp(std::asin(fb::clamp(lookDir.y, -0.9999f, 0.9999f)), -kMaxFreePitchRad, kMaxFreePitchRad);
    m_freeYaw         = std::atan2(lookDir.x, lookDir.z);
    m_freeTargetPitch = m_freePitch;
    m_freeTargetYaw   = m_freeYaw;
}

void PhotoModeCamera::ClampToTether(fb::Vec3& pos) const noexcept {
    const float limit = m_tetherUnlocked ? kUnlockedTetherRadius : m_tetherRadius;
    if (limit <= 0.0f) {
        return;
    }
    const fb::Vec3 delta = pos - m_anchorPos;
    const float distSq   = delta.lengthSq();
    if (distSq > limit * limit && std::isfinite(distSq)) {
        const float scale = limit / std::sqrt(distSq);
        pos = m_anchorPos + delta * scale;
    }
}

fb::LinearTransform PhotoModeCamera::BuildFrostbiteCameraTransform(
    const fb::Vec3& pos,
    float yawRad,
    float pitchRad,
    float rollRad) const noexcept {
    const float cosPitch = std::cos(pitchRad);
    const fb::Vec3 lookDir = NormalizeVec3(
        fb::Vec3(
            std::sin(yawRad) * cosPitch,
            std::sin(pitchRad),
            std::cos(yawRad) * cosPitch),
        fb::Vec3(0.0f, 0.0f, -1.0f));

    const fb::Vec3 worldUp(0.0f, 1.0f, 0.0f);
    const fb::Vec3 right0 = NormalizeVec3(CrossVec3(lookDir, worldUp), fb::Vec3(1.0f, 0.0f, 0.0f));
    const fb::Vec3 up0    = NormalizeVec3(CrossVec3(right0, lookDir), worldUp);

    const float c = std::cos(rollRad);
    const float s = std::sin(rollRad);
    const fb::Vec3 right = right0 * c - up0 * s;
    const fb::Vec3 up    = up0 * c + right0 * s;
    const fb::Vec3 back(-lookDir.x, -lookDir.y, -lookDir.z);

    // Verified Frostbite RH camera basis: row0 = +Right, row1 = +Up, row2 = +Back (-LookDir), row3 = Position.
    return fb::LinearTransform(right, up, back, pos);
}

float PhotoModeCamera::ComputeAdaptiveNearPlane(float distToCar, float focalLengthMm) const noexcept {
    // Use 0.05m for macro / close-up / wide-angle lenses (prevents clipping into bodywork/wheels),
    // smoothly relaxing up to 0.15m at > 15m to preserve distant Z-buffer & SMAA T2x depth precision.
    if (focalLengthMm <= 24.0f || distToCar <= 5.0f) {
        return kMinNearPlane;
    }
    const float t = fb::clamp((distToCar - 5.0f) / 10.0f, 0.0f, 1.0f);
    return fb::lerp(kMinNearPlane, kFarAdaptiveNearPlane, t);
}

void PhotoModeCamera::Update(
    float dtSeconds,
    const CameraInput& input,
    bool frozen,
    fb::LinearTransform& outTransform,
    float& outVerticalFovDeg,
    float& outNearPlane,
    float& outAutoFocusDist) noexcept {
    const float dt = (std::isfinite(dtSeconds) && dtSeconds > 0.0f) ? fb::clamp(dtSeconds, 0.0001f, 0.1f) : (1.0f / 60.0f);

    // Track live player car transform every frame so Orbit anchor & Auto-Focus stay locked
    // during Live-Action Slow-Mo and deterministic +1 Tick frame steps!
    fb::LinearTransform liveCarT(fb::LinearTransform::Identity);
    const bool hasLiveCar = TryReadPlayerCarTransform(liveCarT);

    AcquireSRWLockExclusive(&m_lock);

    if (hasLiveCar) {
        const fb::Vec3 newAnchor = liveCarT.trans + fb::Vec3(0.0f, kCarLookAtHeightOffset, 0.0f);
        if (m_hasCar && m_mode == CameraMode::FreeFly) {
            // In Free-Fly while unpaused/stepping, keep anchor updated for tether & Auto-Focus without dragging camera.
            m_carPos    = liveCarT.trans;
            m_anchorPos = newAnchor;
        } else {
            m_hasCar    = true;
            m_carPos    = liveCarT.trans;
            m_anchorPos = newAnchor;
        }
    }

    if (!frozen) {
        // 1. Prime optical lens click-stops
        if (input.primeZoomStep != 0) {
            m_primeIndex = fb::clamp(m_primeIndex + input.primeZoomStep, 0, kPrimeCount - 1);
        }

        // 2. Dutch roll [-90, +90 deg]
        if (input.resetRoll) {
            m_targetRollDeg = 0.0f;
        } else if (std::fabs(input.rollInput) > 1e-4f) {
            const float rollScale = input.precisionSlow ? 0.35f : (input.boostSpeed ? 1.8f : 1.0f);
            m_targetRollDeg = fb::clamp(
                m_targetRollDeg + input.rollInput * kRollSpeedDegPerSec * rollScale * dt,
                -kMaxRollDegrees,
                kMaxRollDegrees);
        }

        // Scale angular look sensitivity by tan(vFoV/2) / tan(37.85/2) so 200mm telephoto is silky precise!
        const float refHalfTan = std::tan(FocalLengthMmToVerticalFovDeg(35.0f) * 0.5f * kDeg2Rad);
        const float curHalfTan = std::tan(fb::clamp(m_liveFovDeg, 2.0f, 140.0f) * 0.5f * kDeg2Rad);
        const float fovLookScale = fb::clamp(curHalfTan / std::max(refHalfTan, 1e-4f), 0.15f, 2.0f);

        const float speedMult =
            input.boostSpeed ? kBoostMultiplier : (input.precisionSlow ? kPrecisionMultiplier : 1.0f);

        const float maxR = m_tetherUnlocked ? kUnlockedTetherRadius : m_tetherRadius;

        if (m_mode == CameraMode::Orbit) {
            // Look rotates camera smoothly around the car
            m_orbitTargetYaw   = WrapAngleRad(m_orbitTargetYaw - input.lookYaw * fovLookScale * dt);
            m_orbitTargetPitch = fb::clamp(
                m_orbitTargetPitch + input.lookPitch * fovLookScale * dt,
                kMinOrbitPitchRad,
                kMaxOrbitPitchRad);

            // Forward/back adjusts orbit radius (proportional to current radius for consistent feel)
            if (std::fabs(input.moveForward) > 1e-4f) {
                const float radiusScale = std::max(0.45f, m_orbitTargetRadius * 0.28f);
                m_orbitTargetRadius = fb::clamp(
                    m_orbitTargetRadius - input.moveForward * kOrbitMoveSpeed * radiusScale * 0.35f * speedMult * dt,
                    kMinOrbitRadius,
                    maxR);
            }

            // Right/Up pans the look-at pivot in camera-local right/up space for off-center composition
            if (std::fabs(input.moveRight) > 1e-4f || std::fabs(input.moveUp) > 1e-4f) {
                const fb::Vec3 camRight(std::cos(m_orbitYaw), 0.0f, -std::sin(m_orbitYaw));
                const fb::Vec3 worldUp(0.0f, 1.0f, 0.0f);
                const float panStep = kOrbitMoveSpeed * 0.55f * speedMult * dt;
                m_orbitTargetPan += camRight * (input.moveRight * panStep);
                m_orbitTargetPan += worldUp * (input.moveUp * panStep);
                const float panLenSq = m_orbitTargetPan.lengthSq();
                if (panLenSq > kMaxOrbitPanRadius * kMaxOrbitPanRadius) {
                    m_orbitTargetPan = m_orbitTargetPan * (kMaxOrbitPanRadius / std::sqrt(panLenSq));
                }
            }
        } else {
            // 6-DoF Free-Fly mode
            m_freeTargetYaw   = WrapAngleRad(m_freeTargetYaw - input.lookYaw * fovLookScale * dt);
            m_freeTargetPitch = fb::clamp(
                m_freeTargetPitch - input.lookPitch * fovLookScale * dt,
                -kMaxFreePitchRad,
                kMaxFreePitchRad);

            const float cosP = std::cos(m_freeTargetPitch);
            const fb::Vec3 forward(
                std::sin(m_freeTargetYaw) * cosP,
                std::sin(m_freeTargetPitch),
                std::cos(m_freeTargetYaw) * cosP);
            const fb::Vec3 worldUp(0.0f, 1.0f, 0.0f);
            const fb::Vec3 right = NormalizeVec3(CrossVec3(forward, worldUp), fb::Vec3(1.0f, 0.0f, 0.0f));

            const float moveStep = kFreeFlyBaseSpeed * speedMult * dt;
            m_freeTargetPos += forward * (input.moveForward * moveStep);
            m_freeTargetPos += right * (input.moveRight * moveStep);
            m_freeTargetPos += worldUp * (input.moveUp * moveStep);

            if (m_hasCar) {
                const float minY = m_carPos.y + kMinGroundClearance;
                if (m_freeTargetPos.y < minY) {
                    m_freeTargetPos.y = minY;
                }
            }
            ClampToTether(m_freeTargetPos);
        }

        // Smooth exponential damping
        const float posAlpha = ExpAlpha(kPosSmoothRate, dt);
        const float rotAlpha = ExpAlpha(kRotSmoothRate, dt);
        const float fovAlpha = ExpAlpha(kFovSmoothRate, dt);

        const float targetFovDeg = FocalLengthMmToVerticalFovDeg(kPrimeFocalLengthsMm[m_primeIndex]);
        m_liveFovDeg += (targetFovDeg - m_liveFovDeg) * fovAlpha;
        m_rollDeg    += (m_targetRollDeg - m_rollDeg) * rotAlpha;

        if (m_mode == CameraMode::Orbit) {
            m_orbitYaw    = DampAngleRad(m_orbitYaw, m_orbitTargetYaw, rotAlpha);
            m_orbitPitch += (m_orbitTargetPitch - m_orbitPitch) * rotAlpha;
            m_orbitRadius += (m_orbitTargetRadius - m_orbitRadius) * posAlpha;
            m_orbitPan    += (m_orbitTargetPan - m_orbitPan) * posAlpha;
        } else {
            m_freeYaw    = DampAngleRad(m_freeYaw, m_freeTargetYaw, rotAlpha);
            m_freePitch += (m_freeTargetPitch - m_freePitch) * rotAlpha;
            m_freePos   += (m_freeTargetPos - m_freePos) * posAlpha;
            ClampToTether(m_freePos);
        }
    }

    // Build final Frostbite RH camera LinearTransform
    fb::Vec3 finalPos{};
    float finalYaw   = 0.0f;
    float finalPitch = 0.0f;

    if (m_mode == CameraMode::Orbit) {
        const fb::Vec3 pivot = m_anchorPos + m_orbitPan;
        const float cosP     = std::cos(m_orbitPitch);
        const fb::Vec3 offset(
            std::sin(m_orbitYaw) * cosP * m_orbitRadius,
            std::sin(m_orbitPitch) * m_orbitRadius,
            std::cos(m_orbitYaw) * cosP * m_orbitRadius);
        finalPos = pivot + offset;
        if (m_hasCar) {
            const float minY = m_carPos.y + kMinGroundClearance;
            if (finalPos.y < minY) {
                finalPos.y = minY;
            }
        }
        const fb::Vec3 lookDir = NormalizeVec3(pivot - finalPos, fb::Vec3(0.0f, 0.0f, -1.0f));
        finalPitch             = fb::clamp(std::asin(fb::clamp(lookDir.y, -0.9999f, 0.9999f)), -kMaxFreePitchRad, kMaxFreePitchRad);
        finalYaw               = std::atan2(lookDir.x, lookDir.z);
    } else {
        finalPos   = m_freePos;
        finalYaw   = m_freeYaw;
        finalPitch = m_freePitch;
    }

    // Guard against exact world-origin zero (ClientCameraView::postFrameUpdate @ 0x1402C87F9 ignores lengthSq <= 1e-6).
    if (finalPos.lengthSq() <= 1e-4f) {
        finalPos.y += 1.0f;
    }

    m_liveTransform     = BuildFrostbiteCameraTransform(finalPos, finalYaw, finalPitch, m_rollDeg * kDeg2Rad);
    m_liveAutoFocusDist = fb::clamp((m_anchorPos - finalPos).length(), 0.25f, 500.0f);
    m_liveNearPlane     = ComputeAdaptiveNearPlane(m_liveAutoFocusDist, kPrimeFocalLengthsMm[m_primeIndex]);

    outTransform      = m_liveTransform;
    outVerticalFovDeg = m_liveFovDeg;
    outNearPlane      = m_liveNearPlane;
    outAutoFocusDist  = m_liveAutoFocusDist;

    ReleaseSRWLockExclusive(&m_lock);
}

void PhotoModeCamera::SetMode(CameraMode mode) noexcept {
    AcquireSRWLockExclusive(&m_lock);
    if (m_mode != mode) {
        if (mode == CameraMode::FreeFly) {
            SyncFreeFlyFromOrbit();
        } else {
            SyncOrbitFromPose(m_freePos, m_freeYaw, m_freePitch);
        }
        m_mode = mode;
    }
    ReleaseSRWLockExclusive(&m_lock);
}

void PhotoModeCamera::ToggleMode() noexcept {
    AcquireSRWLockExclusive(&m_lock);
    if (m_mode == CameraMode::Orbit) {
        SyncFreeFlyFromOrbit();
        m_mode = CameraMode::FreeFly;
    } else {
        SyncOrbitFromPose(m_freePos, m_freeYaw, m_freePitch);
        m_mode = CameraMode::Orbit;
    }
    ReleaseSRWLockExclusive(&m_lock);
}

CameraMode PhotoModeCamera::GetMode() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const CameraMode m = m_mode;
    ReleaseSRWLockShared(&m_lock);
    return m;
}

void PhotoModeCamera::StepPrimeZoom(int deltaSteps) noexcept {
    if (deltaSteps == 0) {
        return;
    }
    AcquireSRWLockExclusive(&m_lock);
    m_primeIndex = fb::clamp(m_primeIndex + deltaSteps, 0, kPrimeCount - 1);
    ReleaseSRWLockExclusive(&m_lock);
}

void PhotoModeCamera::SetPrimeIndex(int index) noexcept {
    AcquireSRWLockExclusive(&m_lock);
    m_primeIndex = fb::clamp(index, 0, kPrimeCount - 1);
    ReleaseSRWLockExclusive(&m_lock);
}

int PhotoModeCamera::GetPrimeIndex() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const int idx = m_primeIndex;
    ReleaseSRWLockShared(&m_lock);
    return idx;
}

float PhotoModeCamera::GetFocalLengthMm() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const float mm = kPrimeFocalLengthsMm[fb::clamp(m_primeIndex, 0, kPrimeCount - 1)];
    ReleaseSRWLockShared(&m_lock);
    return mm;
}

float PhotoModeCamera::GetLiveFovDegrees() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const float fov = m_liveFovDeg;
    ReleaseSRWLockShared(&m_lock);
    return fov;
}

void PhotoModeCamera::SetRollDegrees(float degrees) noexcept {
    if (!std::isfinite(degrees)) {
        return;
    }
    AcquireSRWLockExclusive(&m_lock);
    m_targetRollDeg = fb::clamp(degrees, -kMaxRollDegrees, kMaxRollDegrees);
    ReleaseSRWLockExclusive(&m_lock);
}

float PhotoModeCamera::GetRollDegrees() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const float r = m_rollDeg;
    ReleaseSRWLockShared(&m_lock);
    return r;
}

void PhotoModeCamera::SetTetherUnlocked(bool unlocked) noexcept {
    AcquireSRWLockExclusive(&m_lock);
    m_tetherUnlocked = unlocked;
    ReleaseSRWLockExclusive(&m_lock);
}

bool PhotoModeCamera::IsTetherUnlocked() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const bool u = m_tetherUnlocked;
    ReleaseSRWLockShared(&m_lock);
    return u;
}

void PhotoModeCamera::SetTetherRadius(float meters) noexcept {
    if (!std::isfinite(meters)) {
        return;
    }
    AcquireSRWLockExclusive(&m_lock);
    m_tetherRadius = fb::clamp(meters, 10.0f, kUnlockedTetherRadius);
    ReleaseSRWLockExclusive(&m_lock);
}

float PhotoModeCamera::GetTetherRadius() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const float r = m_tetherRadius;
    ReleaseSRWLockShared(&m_lock);
    return r;
}

float PhotoModeCamera::GetAutoFocusDistance() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const float d = m_liveAutoFocusDist;
    ReleaseSRWLockShared(&m_lock);
    return d;
}

CameraTelemetry PhotoModeCamera::GetTelemetry() const noexcept {
    CameraTelemetry t{};
    AcquireSRWLockShared(&m_lock);
    t.mode              = m_mode;
    t.transform         = m_liveTransform;
    t.carPosition       = m_carPos;
    t.hasPlayerCar      = m_hasCar;
    t.primeIndex        = m_primeIndex;
    t.focalLengthMm     = kPrimeFocalLengthsMm[fb::clamp(m_primeIndex, 0, kPrimeCount - 1)];
    t.liveFovDegrees    = m_liveFovDeg;
    t.rollDegrees       = m_rollDeg;
    t.autoFocusDistance = m_liveAutoFocusDist;
    t.nearPlane         = m_liveNearPlane;
    t.orbitRadius       = m_orbitRadius;
    t.distanceFromCar   = (m_anchorPos - m_liveTransform.trans).length();
    t.tetherRadius      = m_tetherUnlocked ? kUnlockedTetherRadius : m_tetherRadius;
    t.tetherUnlocked    = m_tetherUnlocked;
    ReleaseSRWLockShared(&m_lock);
    return t;
}

} // namespace ru::photomode
