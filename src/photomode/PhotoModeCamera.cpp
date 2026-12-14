// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeCamera.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SehMemory.h"
#include "interpolation/VehicleInterpolation.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace ru::photomode {
namespace {

constexpr uintptr_t kGlobalLocalPlayerVehiclePtr    = 0x141D89B58ULL; // ClientRaceVehicleEntity*
constexpr size_t    kOffVehicleEntityComponent      = 0x618ULL;       // ClientRaceVehicleComponent*
constexpr size_t    kOffVehicleTransformCache       = 0x1360ULL;      // fb::LinearTransform (always valid)
constexpr size_t    kOffVehicleInterpolatedValue    = 0x13F0ULL;      // fb::LinearTransform (valid when VehicleInterpolation active)

// Verified Frostbite 3 Havok world raycast chain (world_cam_re.md Section 9):
//   *0x141CF8F08 (ClientGameWorld*)
//     +0x30 -> embedded IPhysicsRayCaster subobject (vtable 0x14146BA70, vt[0] = 0x1403ADC10 physicsRayQuery)
//     +0x48 -> SpatialQueryManager* (read-only SIMD broadphase grids +0x54B48 / +0x5EEB8)
//     +0x50 -> HavokPhysicsManager* (+0x58 == m_rayCaster == ClientGameWorld + 0x30)
constexpr uintptr_t kGlobalClientGameWorldPtr       = 0x141CF8F08ULL; // ClientGameWorld* (nulled before dtor @ 0x14027C9A0)
constexpr size_t    kOffGameWorldRayCaster          = 0x30ULL;        // embedded IPhysicsRayCaster
constexpr size_t    kOffGameWorldSpatialQueryMgr    = 0x48ULL;        // SpatialQueryManager*
constexpr size_t    kOffGameWorldPhysicsMgr         = 0x50ULL;        // HavokPhysicsManager*
constexpr size_t    kOffHavokPhysicsMgrRayCaster    = 0x58ULL;        // IPhysicsRayCaster* (returned by vt[38] @ 0x1407D8D40)
constexpr uintptr_t kVtIPhysicsRayCaster            = 0x14146BA70ULL; // GameWorld IPhysicsRayCaster vtable
constexpr uintptr_t kAddrPhysicsRayQuery            = 0x1403ADC10ULL; // IPhysicsRayCaster::vt[0] (GameWorld::physicsRayQuery)

// Verified PhysicsEntityBase concrete vtables & metadata bitfield (+0x38):
constexpr uintptr_t kVtTerrainPhysicsEntity         = 0x1414C77A0ULL; // type 4, motionCategory 2 (static terrain heightfield)
constexpr uintptr_t kVtStaticPhysicsEntity          = 0x1414C7350ULL; // type 6, motionCategory 2 (roads, bridges, cliffs, walls)
constexpr uintptr_t kVtGroupPhysicsEntity           = 0x1414C8B40ULL; // type 1, motionCategory 2 (batched static world props)
constexpr uintptr_t kVtDynamicPhysicsEntity         = 0x1414C8930ULL; // type 7, motionCategory != 2 (vehicles, movable props)
constexpr size_t    kOffPhysicsEntityMeta           = 0x38ULL;        // bits 0..3 = entityType, bits 4..7 = motionCategory (2=Static)

// Verified RayCastFlags bitmask (world_cam_re.md Section 9.3):
//   0x02 DontCheckMaterial  (skip vt[8] material table lookup)
//   0x04 DontCheckWater     (skip WaterPhysicsEntity::rayCast @ 0x140546668)
//   0x10 DontCheckRagdoll   (skip RagdollEntity::rayCast @ 0x140537301)
//   0x20 DontCheckCharacter (skip CharacterPhysicsEntity::rayCast @ 0x14056ADE7)
//   0x80 DontCheckPhantoms  (skip PhantomPhysicsEntity::rayCast @ 0x140545FB2)
//   (0x08 DontCheckTerrain & 0x40 DontCheckGroup intentionally CLEAR so terrain/roads/bridges/static props collide!)
constexpr uint32_t kRayFlagsStaticWorld = 0x02u | 0x04u | 0x10u | 0x20u | 0x80u; // 0xB6

constexpr float kPi      = 3.14159265358979323846f;
constexpr float kDeg2Rad = kPi / 180.0f;
constexpr float kRad2Deg = 180.0f / kPi;

constexpr float kCarLookAtHeightOffset = 0.75f;
constexpr float kMinOrbitRadius        = 1.6f;
constexpr float kMaxOrbitPanRadius     = 10.0f;
constexpr float kMinOrbitPitchRad      = -65.0f * kDeg2Rad; // allows dramatic below-car low/upward angles on hills, ramps & bridges
constexpr float kMaxOrbitPitchRad      =  84.0f * kDeg2Rad;
constexpr float kMaxFreePitchRad       =  89.0f * kDeg2Rad;

constexpr float kGroundProbeUp         = 0.50f;  // local upward ceiling check / downward ground-probe ceiling
constexpr float kGroundProbeDown       = 0.20f;  // local downward ground-probe depth below camera
constexpr float kMinWalkableNormalY    = 0.25f;  // upward-facing floor/slope normal threshold (ignores ceilings/undersides)
constexpr size_t kMaxRayExclusions     = 8;      // fixed_vector capacity verified in RayCastQuery::ctor (0x1406776E0) & 0x14059472D

constexpr float kOrbitMoveSpeed        = 6.5f;   // m/s dolly & pan
constexpr float kFreeFlyBaseSpeed      = 9.0f;   // m/s
constexpr float kBoostMultiplier       = 3.0f;
constexpr float kPrecisionMultiplier   = 0.25f;
constexpr float kRollSpeedDegPerSec    = 45.0f;  // deg/sec

constexpr float kPosSmoothRate         = 14.0f;
constexpr float kRotSmoothRate         = 18.0f;
constexpr float kFovSmoothRate         = 14.0f;

// Verified 64-byte Frostbite RayCastHit layout (0x1403ADEA6..0x1403ADF04 & 0x14028F290..0x14028F2AB).
struct alignas(16) NativeRayCastHit {
    fb::Vec3 m_position{};  // +0x00 (16B, movaps)
    fb::Vec3 m_normal{};    // +0x10 (16B, movdqa)
    void*    m_rigidBody{}; // +0x20 (8B,  PhysicsEntityBase*)
    uint32_t m_material{};  // +0x28 (4B,  MaterialDecl)
    uint32_t m_part{};      // +0x2C (4B)
    uint32_t m_bone{};      // +0x30 (4B)
    float    m_lambda{};    // +0x34 (4B,  fraction in [0, 1))
    uint64_t m_pad{};       // +0x38 (8B)
};
static_assert(sizeof(NativeRayCastHit) == 0x40, "NativeRayCastHit must be 64 bytes");
static_assert(alignof(NativeRayCastHit) == 16, "NativeRayCastHit must be 16-byte aligned");
static_assert(std::is_trivially_destructible_v<NativeRayCastHit>, "NativeRayCastHit must be SEH-safe");
static_assert(std::is_trivially_destructible_v<fb::Vec3>, "fb::Vec3 must be SEH-safe");

// Verified eastl::fixed_vector<const PhysicsEntityBase*, 8, false> header consumed by RayCastQuery::ctor (0x1406776FC).
struct ExcludedPhysicsEntities {
    const void* const* mpBegin = nullptr;
    const void* const* mpEnd   = nullptr;
    const void* const* mpCap   = nullptr;
    const void*        mStorage[kMaxRayExclusions]{};
};
static_assert(std::is_trivially_destructible_v<ExcludedPhysicsEntities>, "ExcludedPhysicsEntities must be SEH-safe");

using FnPhysicsRayQuery = bool(__fastcall*)(
    void*                          rayCaster,
    const char*                    identifier,
    const fb::Vec3*                from,
    const fb::Vec3*                to,
    NativeRayCastHit*              outHit,
    uint32_t                       flags,
    const ExcludedPhysicsEntities* excluded);

std::atomic<bool> g_loggedRayCasterActive{ false };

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
        if (!ru::seh::IsPlausibleUserPtr(carEntity)) {
            return false;
        }
        const uintptr_t comp = *reinterpret_cast<const uintptr_t*>(carEntity + kOffVehicleEntityComponent);
        if (!ru::seh::IsPlausibleUserPtr(comp)) {
            return false;
        }

        if (readInterpolated) {
            const auto* interpT = reinterpret_cast<const fb::LinearTransform*>(comp + kOffVehicleInterpolatedValue);
            if (fb::IsFiniteVec3(interpT->trans) && interpT->trans.lengthSq() > 1e-6f) {
                *outTransform = *interpT;
                return true;
            }
        }

        const auto* cacheT = reinterpret_cast<const fb::LinearTransform*>(comp + kOffVehicleTransformCache);
        if (fb::IsFiniteVec3(cacheT->trans) && cacheT->trans.lengthSq() > 1e-6f) {
            *outTransform = *cacheT;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ResolvePhysicsRayCasterSeh(void** outRayCaster, FnPhysicsRayQuery* outQueryFn) noexcept {
    if (outRayCaster == nullptr || outQueryFn == nullptr) {
        return false;
    }
    __try {
        const uintptr_t gameWorld = *reinterpret_cast<const uintptr_t*>(kGlobalClientGameWorldPtr);
        if (!ru::seh::IsPlausibleUserPtr(gameWorld)) {
            return false;
        }
        const uintptr_t spatialMgr = *reinterpret_cast<const uintptr_t*>(gameWorld + kOffGameWorldSpatialQueryMgr);
        const uintptr_t physicsMgr = *reinterpret_cast<const uintptr_t*>(gameWorld + kOffGameWorldPhysicsMgr);
        if (!ru::seh::IsPlausibleUserPtr(spatialMgr) || !ru::seh::IsPlausibleUserPtr(physicsMgr)) {
            return false;
        }

        const uintptr_t rayCasterAddr = gameWorld + kOffGameWorldRayCaster;
        const uintptr_t vt            = *reinterpret_cast<const uintptr_t*>(rayCasterAddr);
        if (vt != kVtIPhysicsRayCaster) {
            return false;
        }

        // Cross-check HavokPhysicsManager::m_rayCaster (+0x58) agrees (prevents stale access during level unload).
        const uintptr_t mgrRayCaster = *reinterpret_cast<const uintptr_t*>(physicsMgr + kOffHavokPhysicsMgrRayCaster);
        if (mgrRayCaster != rayCasterAddr) {
            return false;
        }

        const uintptr_t fnAddr = *reinterpret_cast<const uintptr_t*>(vt);
        if (fnAddr != kAddrPhysicsRayQuery) {
            return false;
        }

        *outRayCaster = reinterpret_cast<void*>(rayCasterAddr);
        *outQueryFn   = reinterpret_cast<FnPhysicsRayQuery>(fnAddr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryResolvePhysicsRayCaster(void*& outRayCaster, FnPhysicsRayQuery& outQueryFn) noexcept {
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return false;
    }
    if (!ResolvePhysicsRayCasterSeh(&outRayCaster, &outQueryFn)) {
        return false;
    }
    if (!g_loggedRayCasterActive.exchange(true, std::memory_order_relaxed)) {
        ru::log::Info(
            "PhotoModeCamera: Native Havok IPhysicsRayCaster collision active (0x%llX).",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(outRayCaster)));
    }
    return true;
}

bool IsDynamicOrNonWorldBodyUnsafe(const void* rigidBody) noexcept {
    const uintptr_t rbAddr = reinterpret_cast<uintptr_t>(rigidBody);
    if (!ru::seh::IsPlausibleUserPtr(rbAddr)) {
        return false;
    }
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(rbAddr);
    if (vt == kVtTerrainPhysicsEntity || vt == kVtStaticPhysicsEntity || vt == kVtGroupPhysicsEntity) {
        return false;
    }
    if (vt == kVtDynamicPhysicsEntity) {
        return true;
    }
    const uint32_t meta           = *reinterpret_cast<const uint32_t*>(rbAddr + kOffPhysicsEntityMeta);
    const uint32_t entityType     = meta & 0x0Fu;
    const uint32_t motionCategory = (meta >> 4) & 0x0Fu;
    return (entityType == 7u) || (motionCategory != 2u);
}

// SEH leaf wrapper for GameWorld::physicsRayQuery (0x1403ADC10).
// Filters out dynamic vehicles/props by excluding hit DynamicPhysicsEntity bodies (up to 8 per segment),
// returning only static world, terrain, road, bridge, rock, and building hits.
bool CastStaticWorldRaySeh(
    void*             rayCaster,
    FnPhysicsRayQuery queryFn,
    const fb::Vec3*   from,
    const fb::Vec3*   to,
    NativeRayCastHit* outHit) noexcept {
    if (rayCaster == nullptr || queryFn == nullptr || from == nullptr || to == nullptr || outHit == nullptr) {
        return false;
    }

    __try {
        alignas(16) const fb::Vec3 aFrom = *from;
        alignas(16) const fb::Vec3 aTo   = *to;

        ExcludedPhysicsEntities excluded{};
        excluded.mpBegin = excluded.mStorage;
        excluded.mpEnd   = excluded.mStorage;
        excluded.mpCap   = excluded.mStorage + kMaxRayExclusions;
        size_t exclCount = 0;

        for (size_t attempt = 0; attempt <= kMaxRayExclusions; ++attempt) {
            alignas(16) NativeRayCastHit localHit{};
            localHit.m_part   = 0xFFFFFFFFu;
            localHit.m_bone   = 0xFFFFFFFFu;
            localHit.m_lambda = 1.0f;

            const ExcludedPhysicsEntities* exclPtr = (exclCount > 0) ? &excluded : nullptr;
            const bool hit = queryFn(
                rayCaster,
                "PhotoModeCamera",
                &aFrom,
                &aTo,
                &localHit,
                kRayFlagsStaticWorld,
                exclPtr);

            if (!hit) {
                return false;
            }
            if (!std::isfinite(localHit.m_lambda) || localHit.m_lambda < 0.0f || localHit.m_lambda > 1.0f ||
                !fb::IsFiniteVec3(localHit.m_position) || !fb::IsFiniteVec3(localHit.m_normal)) {
                return false;
            }

            if (localHit.m_rigidBody != nullptr && IsDynamicOrNonWorldBodyUnsafe(localHit.m_rigidBody)) {
                if (exclCount >= kMaxRayExclusions) {
                    return false;
                }
                bool duplicate = false;
                for (size_t i = 0; i < exclCount; ++i) {
                    if (excluded.mStorage[i] == localHit.m_rigidBody) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) {
                    return false;
                }
                excluded.mStorage[exclCount++] = localHit.m_rigidBody;
                excluded.mpEnd                 = excluded.mStorage + exclCount;
                continue;
            }

            *outHit = localHit;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CastStaticWorldRay(
    void*             rayCaster,
    FnPhysicsRayQuery queryFn,
    const fb::Vec3&   from,
    const fb::Vec3&   to,
    NativeRayCastHit& outHit) noexcept {
    if (!fb::IsFiniteVec3(from) || !fb::IsFiniteVec3(to)) {
        return false;
    }
    // Guard against zero-length ray division-by-zero in RayPrep (0x140677467).
    const fb::Vec3 delta = to - from;
    if (!(delta.lengthSq() > 1e-6f)) {
        return false;
    }
    return CastStaticWorldRaySeh(rayCaster, queryFn, &from, &to, &outHit);
}

// Local terrain/road ground-clearance probe safe under bridges and low overpasses:
// 1. Checks upward (+0.50m) so probeStart stays strictly below any overhead bridge deck / tunnel ceiling.
// 2. Casts downward to (y - 0.20m) and keeps the camera at least kMinGroundClearance (0.15m) above
//    upward-facing road/terrain surfaces directly beneath it, without ever snapping onto a bridge deck overhead.
bool ApplyLocalGroundClearance(
    void*             rayCaster,
    FnPhysicsRayQuery queryFn,
    fb::Vec3&         inOutPos) noexcept {
    float probeTopOffset = kGroundProbeUp;
    bool  hasCeiling     = false;
    float ceilingY       = 0.0f;

    NativeRayCastHit ceilHit{};
    const fb::Vec3 upEnd(inOutPos.x, inOutPos.y + kGroundProbeUp, inOutPos.z);
    if (CastStaticWorldRay(rayCaster, queryFn, inOutPos, upEnd, ceilHit)) {
        hasCeiling     = true;
        ceilingY       = ceilHit.m_position.y;
        probeTopOffset = std::max(0.03f, ceilHit.m_lambda * kGroundProbeUp - 0.02f);
    }

    const fb::Vec3 probeStart(inOutPos.x, inOutPos.y + probeTopOffset, inOutPos.z);
    const fb::Vec3 probeEnd(inOutPos.x, inOutPos.y - kGroundProbeDown, inOutPos.z);

    NativeRayCastHit groundHit{};
    if (!CastStaticWorldRay(rayCaster, queryFn, probeStart, probeEnd, groundHit)) {
        return false;
    }

    const fb::Vec3 n = NormalizeVec3(groundHit.m_normal, fb::Vec3(0.0f, 1.0f, 0.0f));
    if (n.y < kMinWalkableNormalY) {
        return false;
    }

    float minSafeY = groundHit.m_position.y + PhotoModeCamera::kMinGroundClearance;
    if (hasCeiling) {
        const float maxSafeY = ceilingY - 0.05f;
        if (minSafeY > maxSafeY) {
            minSafeY = std::max(groundHit.m_position.y + 0.05f, maxSafeY);
        }
    }

    if (inOutPos.y < minSafeY) {
        inOutPos.y = minSafeY;
        return true;
    }
    return false;
}

inline float ComputePlanarFocusDistance(const fb::LinearTransform& camXf, const fb::Vec3& targetPos) noexcept {
    const fb::Vec3 toTarget = targetPos - camXf.trans;
    const float euclid = toTarget.length();
    // Frostbite RH camera transform has row 2 (forward) = +Back = -LookDir.
    const fb::Vec3 lookDir = NormalizeVec3(
        fb::Vec3(-camXf.forward.x, -camXf.forward.y, -camXf.forward.z),
        fb::Vec3(0.0f, 0.0f, -1.0f));
    const float planarZ = DotVec3(toTarget, lookDir);
    const float rawDist = (std::isfinite(planarZ) && planarZ > 0.25f) ? planarZ : euclid;
    return fb::clamp(std::isfinite(rawDist) ? rawDist : 4.8f, 0.25f, 500.0f);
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

    const float safeInitialFovDeg =
        (std::isfinite(initialFovDeg) && initialFovDeg > 1.0f && initialFovDeg < 150.0f)
            ? initialFovDeg
            : FocalLengthMmToVerticalFovDeg(kPrimeFocalLengthsMm[kDefaultPrimeIndex]);

    m_hasCar = hasCar;
    if (hasCar) {
        m_carPos    = carT.trans;
        m_anchorPos = m_carPos + fb::Vec3(0.0f, kCarLookAtHeightOffset, 0.0f);
    } else if (fb::IsFiniteVec3(initialCameraTransform.trans) && initialCameraTransform.trans.lengthSq() > 1e-6f) {
        const fb::Vec3 lookDir = NormalizeVec3(
            fb::Vec3(-initialCameraTransform.forward.x, -initialCameraTransform.forward.y, -initialCameraTransform.forward.z),
            fb::Vec3(0.0f, 0.0f, -1.0f));
        m_carPos    = initialCameraTransform.trans + lookDir * 4.8f;
        m_anchorPos = m_carPos;
    }

    // Match closest 35mm prime click-stop to the gameplay vertical FoV for a seamless open.
    const float equivMm = VerticalFovDegToFocalLengthMm(safeInitialFovDeg);
    m_primeIndex        = FindNearestPrimeIndex(equivMm);
    m_liveFovDeg        = safeInitialFovDeg;

    m_mode           = CameraMode::Orbit;

    float initYaw = 0.0f;
    float initPitch = 0.0f;
    float initRollDeg = 0.0f;
    ExtractYawPitchRollFromFrostbiteTransform(initialCameraTransform, initYaw, initPitch, initRollDeg);

    m_targetRollDeg = 0.0f;
    m_rollDeg       = 0.0f;

    const fb::Vec3 startPos =
        (fb::IsFiniteVec3(initialCameraTransform.trans) && initialCameraTransform.trans.lengthSq() > 1e-6f)
            ? initialCameraTransform.trans
            : (m_anchorPos + fb::Vec3(0.0f, 1.2f, 4.8f));

    SyncOrbitFromPose(startPos, initYaw, initPitch);
    m_freePos         = startPos;
    m_freeTargetPos   = startPos;
    m_lastSafeFreePos = startPos;
    m_freeYaw         = initYaw;
    m_freeTargetYaw   = initYaw;
    m_freePitch       = initPitch;
    m_freeTargetPitch = initPitch;

    m_liveTransform     = initialCameraTransform;
    const float initDistToCar = fb::clamp((m_anchorPos - startPos).length(), 0.25f, 500.0f);
    m_liveAutoFocusDist = ComputePlanarFocusDistance(m_liveTransform, m_anchorPos);
    m_liveNearPlane     = ComputeAdaptiveNearPlane(initDistToCar, kPrimeFocalLengthsMm[m_primeIndex]);

    ReleaseSRWLockExclusive(&m_lock);
}

void PhotoModeCamera::SyncOrbitFromPose(const fb::Vec3& camPos, float yawRad, float pitchRad) noexcept {
    const fb::Vec3 offset = camPos - m_anchorPos;
    const float dist      = offset.length();
    constexpr float maxR  = kDefaultTetherRadius;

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
    fb::Vec3 pivot = m_anchorPos + m_orbitPan;
    const float cosPitch = std::cos(m_orbitPitch);
    const fb::Vec3 offset(
        std::sin(m_orbitYaw) * cosPitch * m_orbitRadius,
        std::sin(m_orbitPitch) * m_orbitRadius,
        std::cos(m_orbitYaw) * cosPitch * m_orbitRadius);
    fb::Vec3 camPos = pivot + offset;
    ResolveOrbitCollision(pivot, camPos);

    const fb::Vec3 lookDir = NormalizeVec3(pivot - camPos, fb::Vec3(0.0f, 0.0f, -1.0f));
    m_freePos         = camPos;
    m_freeTargetPos   = camPos;
    m_lastSafeFreePos = camPos;
    m_freePitch       = fb::clamp(std::asin(fb::clamp(lookDir.y, -0.9999f, 0.9999f)), -kMaxFreePitchRad, kMaxFreePitchRad);
    m_freeYaw         = std::atan2(lookDir.x, lookDir.z);
    m_freeTargetPitch = m_freePitch;
    m_freeTargetYaw   = m_freeYaw;
}

void PhotoModeCamera::ResolveOrbitCollision(fb::Vec3& inOutPivot, fb::Vec3& inOutCamPos) const noexcept {
    void*             rayCaster = nullptr;
    FnPhysicsRayQuery queryFn   = nullptr;
    if (!TryResolvePhysicsRayCaster(rayCaster, queryFn)) {
        if (m_hasCar) {
            const float fallbackMinY = m_carPos.y - kFallbackMaxDropBelowCar;
            if (inOutCamPos.y < fallbackMinY) {
                inOutCamPos.y = fallbackMinY;
            }
        }
        return;
    }

    // 1. If the orbit pivot is panned away from the car anchor, keep the pivot itself out of solid walls/ground.
    const fb::Vec3 panDelta = inOutPivot - m_anchorPos;
    const float    panLen   = panDelta.length();
    if (panLen > 1e-3f && std::isfinite(panLen)) {
        NativeRayCastHit panHit{};
        if (CastStaticWorldRay(rayCaster, queryFn, m_anchorPos, inOutPivot, panHit)) {
            const fb::Vec3 panDir = panDelta * (1.0f / panLen);
            fb::Vec3       n      = NormalizeVec3(panHit.m_normal, fb::Vec3(-panDir.x, -panDir.y, -panDir.z));
            if (DotVec3(n, panDir) > 0.0f) {
                n = fb::Vec3(-n.x, -n.y, -n.z);
            }
            const float pullDist = std::max(0.0f, panHit.m_lambda * panLen - kCollisionClearance);
            inOutPivot           = m_anchorPos + panDir * pullDist;
            const float normalClear = DotVec3(inOutPivot - panHit.m_position, n);
            if (normalClear < kCollisionClearance) {
                inOutPivot += n * (kCollisionClearance - normalClear);
            }
        }
    }

    // 2. Cast static-world segment from pivot to desired camera position (ignores dynamic vehicles).
    const fb::Vec3 rayDelta = inOutCamPos - inOutPivot;
    const float    rayLen   = rayDelta.length();
    if (rayLen > 1e-3f && std::isfinite(rayLen)) {
        const fb::Vec3   rayDir = rayDelta * (1.0f / rayLen);
        NativeRayCastHit hit{};
        if (CastStaticWorldRay(rayCaster, queryFn, inOutPivot, inOutCamPos, hit)) {
            fb::Vec3 n = NormalizeVec3(hit.m_normal, fb::Vec3(-rayDir.x, -rayDir.y, -rayDir.z));
            if (DotVec3(n, rayDir) > 0.0f) {
                n = fb::Vec3(-n.x, -n.y, -n.z);
            }
            const float hitDist  = hit.m_lambda * rayLen;
            const float pullDist = std::max(0.05f, hitDist - kCollisionClearance);
            fb::Vec3    resolved = inOutPivot + rayDir * pullDist;
            const float normalClear = DotVec3(resolved - hit.m_position, n);
            if (normalClear < kCollisionClearance) {
                resolved += n * (kCollisionClearance - normalClear);
            }
            inOutCamPos = resolved;
        }
    }

    // 3. Enforce razor-low local ground clearance (0.15m) above actual road/terrain beneath camera.
    ApplyLocalGroundClearance(rayCaster, queryFn, inOutCamPos);
}

void PhotoModeCamera::ResolveFreeFlyCollision(
    const fb::Vec3& prevSafePos,
    fb::Vec3&       inOutPos,
    fb::Vec3*       inOutTargetPos) const noexcept {
    void*             rayCaster = nullptr;
    FnPhysicsRayQuery queryFn   = nullptr;
    if (!TryResolvePhysicsRayCaster(rayCaster, queryFn)) {
        if (m_hasCar) {
            const float fallbackMinY = m_carPos.y - kFallbackMaxDropBelowCar;
            if (inOutPos.y < fallbackMinY) {
                inOutPos.y = fallbackMinY;
            }
            if (inOutTargetPos != nullptr && inOutTargetPos->y < fallbackMinY) {
                inOutTargetPos->y = fallbackMinY;
            }
        }
        return;
    }

    // 1. Segment sweep prevSafePos -> desiredPos with kCollisionClearance margin + surface-plane sliding.
    const fb::Vec3 move    = inOutPos - prevSafePos;
    const float    moveLen = move.length();
    if (moveLen > 1e-4f && std::isfinite(moveLen)) {
        const fb::Vec3   moveDir   = move * (1.0f / moveLen);
        const float      sweepLen  = moveLen + kCollisionClearance;
        const fb::Vec3   sweepEnd  = prevSafePos + moveDir * sweepLen;
        NativeRayCastHit hit{};

        if (CastStaticWorldRay(rayCaster, queryFn, prevSafePos, sweepEnd, hit)) {
            fb::Vec3 n = NormalizeVec3(hit.m_normal, fb::Vec3(-moveDir.x, -moveDir.y, -moveDir.z));
            if (DotVec3(n, moveDir) > 0.0f) {
                n = fb::Vec3(-n.x, -n.y, -n.z);
            }

            const float hitDist    = hit.m_lambda * sweepLen;
            const float stopDist   = std::max(0.0f, hitDist - kCollisionClearance);
            fb::Vec3    contactPos = prevSafePos + moveDir * stopDist;
            const float clearDist  = DotVec3(contactPos - hit.m_position, n);
            if (clearDist < kCollisionClearance) {
                contactPos += n * (kCollisionClearance - clearDist);
            }

            // Slide remaining motion parallel to the hit surface (smoothly hugs hills, asphalt, walls & bridges).
            const fb::Vec3 remaining = inOutPos - contactPos;
            const float    intoSurf  = DotVec3(remaining, n);
            fb::Vec3       slideVec  = (intoSurf < 0.0f) ? (remaining - n * intoSurf) : remaining;
            const float    slideLen  = slideVec.length();

            fb::Vec3 resolved = contactPos;
            if (slideLen > 1e-4f && std::isfinite(slideLen)) {
                const fb::Vec3   slideDir      = slideVec * (1.0f / slideLen);
                const float      slideSweepLen = slideLen + kCollisionClearance;
                const fb::Vec3   slideSweepEnd = contactPos + slideDir * slideSweepLen;
                NativeRayCastHit slideHit{};
                if (CastStaticWorldRay(rayCaster, queryFn, contactPos, slideSweepEnd, slideHit)) {
                    const float slideStop = std::max(0.0f, slideHit.m_lambda * slideSweepLen - kCollisionClearance);
                    resolved = contactPos + slideDir * slideStop;
                } else {
                    resolved = contactPos + slideVec;
                }
            }

            inOutPos = resolved;

            // Project target out of the blocked plane so pulling away from walls/ground responds immediately.
            if (inOutTargetPos != nullptr) {
                const float targetInto = DotVec3(*inOutTargetPos - resolved, n);
                if (targetInto < 0.0f) {
                    *inOutTargetPos -= n * targetInto;
                }
            }
        }
    }

    // 2. Local downward ground-clearance probe (+0.50m ceiling-clamped down to -0.20m -> 0.15m floor margin).
    if (ApplyLocalGroundClearance(rayCaster, queryFn, inOutPos)) {
        if (inOutTargetPos != nullptr && inOutTargetPos->y < inOutPos.y) {
            inOutTargetPos->y = inOutPos.y;
        }
    }
}

void PhotoModeCamera::ClampToTether(fb::Vec3& pos) const noexcept {
    constexpr float limit = kDefaultTetherRadius;
    static_assert(limit > 0.0f, "Tether radius must be positive");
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
        if (std::fabs(input.rollInput) > 1e-4f) {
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

        constexpr float maxR = kDefaultTetherRadius;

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
            const fb::Vec3 prevSafe = m_lastSafeFreePos;
            m_freeYaw    = DampAngleRad(m_freeYaw, m_freeTargetYaw, rotAlpha);
            m_freePitch += (m_freeTargetPitch - m_freePitch) * rotAlpha;
            m_freePos   += (m_freeTargetPos - m_freePos) * posAlpha;
            ClampToTether(m_freePos);
            ResolveFreeFlyCollision(prevSafe, m_freePos, &m_freeTargetPos);
            ClampToTether(m_freePos);
            ClampToTether(m_freeTargetPos);
            m_lastSafeFreePos = m_freePos;
        }
    }

    // Build final Frostbite RH camera LinearTransform
    fb::Vec3 finalPos{};
    float finalYaw   = 0.0f;
    float finalPitch = 0.0f;

    if (m_mode == CameraMode::Orbit) {
        fb::Vec3 pivot = m_anchorPos + m_orbitPan;
        const float cosP = std::cos(m_orbitPitch);
        const fb::Vec3 offset(
            std::sin(m_orbitYaw) * cosP * m_orbitRadius,
            std::sin(m_orbitPitch) * m_orbitRadius,
            std::cos(m_orbitYaw) * cosP * m_orbitRadius);
        finalPos = pivot + offset;
        ResolveOrbitCollision(pivot, finalPos);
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
    const float distToCar = fb::clamp((m_anchorPos - finalPos).length(), 0.25f, 500.0f);
    m_liveAutoFocusDist = ComputePlanarFocusDistance(m_liveTransform, m_anchorPos);
    m_liveNearPlane     = ComputeAdaptiveNearPlane(distToCar, kPrimeFocalLengthsMm[m_primeIndex]);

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

float PhotoModeCamera::GetTargetRollDegrees() const noexcept {
    AcquireSRWLockShared(&m_lock);
    const float r = m_targetRollDeg;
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
    ReleaseSRWLockShared(&m_lock);
    return t;
}

} // namespace ru::photomode
