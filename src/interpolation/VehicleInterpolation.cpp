// SPDX-License-Identifier: MIT
#include "interpolation/VehicleInterpolation.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/SideTable.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"

namespace ru::interp {

namespace {

constexpr fb::PropertyId kFieldHash_InterpolatedTransform = static_cast<fb::PropertyId>(0xDCAE85AAu);
constexpr fb::PropertyId kFieldHash_InterpolatedRpm       = static_cast<fb::PropertyId>(0x1DD6F529u);

// Frostbite 3 exact 32-bit integer sentinel stored in LinearTransform::trans.w (+0x3C) to mark a
// transform as already in world space (checked via integer cmp against 0xAFAFAFAF in both
// FullEntityBus::getTransform @ 0x140240A9A and TransformMultiplierEntity::writeOut @ 0x14022A116).
constexpr uint32_t kWorldSpaceTransformTag = 0xAFAFAFAFU;

// > 20m jump in a single 30 Hz physics tick (> 600 m/s = 2160 km/h) indicates a teleport,
// respawn, wreck reset, or garage car switch; snap history immediately to prevent streaking.
constexpr float kTeleportDistanceSqThreshold = 400.0f;

// ClientRaceVehicleComponentReplication (0x14153FFC0) & adapter (0x1415421E0) for non-local
// vehicles (MP remote players, MP/SP AI racers/cops, civilian traffic):
//   adapter[0] = 0x1415421E0, adapter[1] = ClientRaceVehicleComponent*, adapter[2] = IRaceVehicle*.
constexpr uintptr_t kVtableRaceVehicleReplication    = 0x14153FFC0ULL;
constexpr uintptr_t kAddrRepSlotWorldTransform       = 0x14153FFD8ULL; // vt[3]
constexpr uintptr_t kExpectedRepWorldTransform       = 0x14082A110ULL;
constexpr uintptr_t kAddrRepSlotFrameInterpReq       = 0x14153FFF0ULL; // vt[6]
constexpr uintptr_t kExpectedReturnFalse             = 0x14030A0B0ULL;
constexpr uintptr_t kPatchedReturnTrue               = 0x140759840ULL;
constexpr uintptr_t kVtableVehicleReplicationAdapter = 0x1415421E0ULL;

struct alignas(16) TransformHistory {
    fb::Quat m_prevOrientation{};
    fb::Quat m_currentOrientation{};
    fb::Vec3 m_prevPosition{};
    fb::Vec3 m_currentPosition{};
};
static_assert(sizeof(TransformHistory) == 0x40, "Wrong TransformHistory size!");

struct VehicleExtraState {
    std::atomic<bool> hasValidHistory{false};
    uint32_t rawBodyTagW = 0;
    float lastInterpFactor = -1.0f;
    bool postPhysicsSeenSinceWrap = false;
    bool isReplicated = false;
};

// Verify ProxyPropertyWriter sizes match Frostbite 3 binary layout.
static_assert(sizeof(fb::ProxyPropertyWriter<fb::LinearTransform>) == 0x70,
              "Wrong ProxyPropertyWriter<LinearTransform> size!");
static_assert(sizeof(fb::ProxyPropertyWriter<float>) == 0x28,
              "Wrong ProxyPropertyWriter<float> size!");

// ClientRaceVehicleComponent expanded from native 0x13D0 to 0x1530.
// IMPORTANT: ClientUIVehicleDisplayEntity::update (patched in UIAndWorldInterpolation)
// reads m_interpolatedTransform.m_value directly at offsets +0x13F0..+0x1420!
// Because ProxyPropertyWriterBase is 0x18 bytes + 8B alignment padding, placing
// m_interpolatedTransform at +0x13D0 puts m_value at +0x13F0..+0x142F.
class alignas(16) ClientRaceVehicleComponentLayout : public fb::Component {
public:
    void** __vftable;                                                       // 0x0000
    fb::ComponentCollection* m_collection;                                  // 0x0008
    char m_gap0010[0x0258 - 0x0010];                                        // 0x0010
    fb::IRaceVehicle* m_vehiclePhysics;                                     // 0x0258
    char m_gap0260[0x0680 - 0x0260];                                        // 0x0260
    fb::ClientRaceVehicleComponentSimulation* m_controller;                 // 0x0680
    char m_gap0688[0x075C - 0x0688];                                        // 0x0688
    bool m_isRailing;                                                       // 0x075C (+3B pad to 0x0760)
    fb::ProxyPropertyWriter<fb::LinearTransform> m_raceVehicleTransform;    // 0x0760
    fb::ProxyPropertyWriter<fb::LinearTransform> m_raceVehicleBodyTransform;// 0x07D0
    alignas(16) char m_gap0840[0x1360 - 0x0840];                            // 0x0840
    fb::LinearTransform m_raceVehicleTransformCache;                        // 0x1360
    char m_gap13A0[0x13C0 - 0x13A0];                                        // 0x13A0
    void* m_ghost;                                                          // 0x13C0 (+8B pad to 0x13D0)

    // Appended Rivals-Unleashed interpolation fields (0x13D0..0x1530):
    fb::ProxyPropertyWriter<fb::LinearTransform> m_interpolatedTransform;   // 0x13D0 (m_value @ 0x13F0)
    fb::ProxyPropertyWriter<float> m_interpolatedRpm;                       // 0x1440
    float m_prevRpm;                                                        // 0x1468
    float m_currentRpm;                                                     // 0x146C
    TransformHistory m_vehicleTransformHistory;                             // 0x1470
    TransformHistory m_vehicleBodyTransformHistory;                         // 0x14B0
    fb::LinearTransform m_interpolatedBodyTransform;                        // 0x14F0
};

static_assert(sizeof(ClientRaceVehicleComponentLayout) == 0x1530,
              "ClientRaceVehicleComponentLayout size must be 0x1530!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_collection) == 0x0008,
              "Wrong m_collection offset!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_vehiclePhysics) == 0x0258,
              "Wrong m_vehiclePhysics offset!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_controller) == 0x0680,
              "Wrong m_controller offset!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_raceVehicleTransform) == 0x0760,
              "Wrong m_raceVehicleTransform offset!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_raceVehicleBodyTransform) == 0x07D0,
              "Wrong m_raceVehicleBodyTransform offset!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_raceVehicleTransformCache) == 0x1360,
              "Wrong m_raceVehicleTransformCache offset!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_interpolatedTransform) == 0x13D0,
              "Wrong m_interpolatedTransform offset (m_value must sit at 0x13F0)!");
static_assert(offsetof(ClientRaceVehicleComponentLayout, m_interpolatedBodyTransform) == 0x14F0,
              "Wrong m_interpolatedBodyTransform offset!");

using CtorFn = ClientRaceVehicleComponentLayout*(__fastcall*)(
    ClientRaceVehicleComponentLayout*, void* creationInfo, const void* componentData);
using OnDeinitFn = void(__fastcall*)(
    ClientRaceVehicleComponentLayout* self);
using DeletingDtorFn = void*(__fastcall*)(
    ClientRaceVehicleComponentLayout*, uintptr_t flags);
using PostPhysicsFn = void(__fastcall*)(
    ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&);
using FrameInterpFn = void(__fastcall*)(
    ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&);
using ReplicationWorldTransformFn = fb::LinearTransform*(__fastcall*)(
    void* repSelf, fb::LinearTransform* outTransform);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline>         g_ctorHook{};
std::atomic<OnDeinitFn>                  g_origOnDeinit{nullptr};
std::atomic<DeletingDtorFn>              g_origDeletingDtor{nullptr};
ru::NoDestruct<SafetyHookInline>         g_postPhysicsHook{};
ru::NoDestruct<SafetyHookInline>         g_frameInterpHook{};
std::atomic<ReplicationWorldTransformFn> g_origRepWorldTransform{nullptr};

bool IsReplicationController(const void* controller) noexcept {
    const uintptr_t ctrlAddr = reinterpret_cast<uintptr_t>(controller);
    if (!ru::seh::IsPlausibleUserPtr(ctrlAddr)) {
        return false;
    }
    uintptr_t vtableAddr = 0;
    return ru::seh::SafeReadPtr(ctrlAddr, vtableAddr) &&
           vtableAddr == kVtableRaceVehicleReplication;
}

inline bool IsFiniteVec3(const fb::Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline bool IsFiniteQuat(const fb::Quat& q) noexcept {
    return std::isfinite(q.vec.x) && std::isfinite(q.vec.y) &&
           std::isfinite(q.vec.z) && std::isfinite(q.vec.w);
}

ru::NoDestruct<ru::SideTable<ClientRaceVehicleComponentLayout, VehicleExtraState>> g_vehicleExtra{};
static_assert(std::is_trivially_destructible_v<decltype(g_vehicleExtra)>);
std::atomic<bool> g_vehicleInterpActive{false};
std::atomic<uint32_t> g_activeVehicleHookCalls{0};
std::atomic<int64_t> g_lastFrameDeltaQpc{0};
int64_t g_qpcMinFrameInterval = 0;

void RecordRenderFrameDeltaOncePerFrame(float deltaTime) {
    if (!(deltaTime > 0.0001f && deltaTime < 0.25f)) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    int64_t prev = g_lastFrameDeltaQpc.load(std::memory_order_relaxed);
    if (g_qpcMinFrameInterval > 0 && (now.QuadPart - prev) < g_qpcMinFrameInterval) {
        return;
    }

    if (g_lastFrameDeltaQpc.compare_exchange_strong(
            prev, now.QuadPart, std::memory_order_relaxed, std::memory_order_relaxed)) {
        ru::engine::UpdateFrameDelta(deltaTime);
    }
}

void ApplyVehicleComponentInterpolation(
    ClientRaceVehicleComponentLayout* self,
    float rawFactor,
    bool forceWrite,
    uint32_t rawBodyTagW,
    bool publishBodyTransform) {
    if (!std::isfinite(rawFactor)) {
        return;
    }
    const float t = fb::clamp(rawFactor, 0.0f, 1.0f);

    const fb::Vec interpChassisPos = fb::VecLerp(
        self->m_vehicleTransformHistory.m_prevPosition,
        self->m_vehicleTransformHistory.m_currentPosition,
        t);
    const fb::Quat interpChassisRot = fb::slerp(
        self->m_vehicleTransformHistory.m_prevOrientation,
        self->m_vehicleTransformHistory.m_currentOrientation,
        t);
    fb::LinearTransform interpChassisT(interpChassisRot, fb::Vec3(interpChassisPos));
    const uint32_t rawChassisTagW = self->m_raceVehicleTransformCache.trans.simdValue.m128_u32[3];
    interpChassisT.trans.simdValue.m128_u32[3] =
        (rawChassisTagW == kWorldSpaceTransformTag) ? kWorldSpaceTransformTag : 0U;

    // Compare against the already-published m_interpolatedTransform value (NOT m_raceVehicleTransformCache!)
    // so stationary/newly-spawned cars and final stopping frames always publish their exact resting transform.
    // Note: fb::LinearTransform::operator== only checks XYZ (& 0x7), NOT lane 3 (w)!
    if (forceWrite ||
        interpChassisT != self->m_interpolatedTransform.get() ||
        interpChassisT.trans.simdValue.m128_u32[3] !=
            self->m_interpolatedTransform.get().trans.simdValue.m128_u32[3]) {
        self->m_interpolatedTransform = interpChassisT;
    }

    const float interpRpm = fb::lerp(self->m_prevRpm, self->m_currentRpm, t);
    if (forceWrite || std::fabs(interpRpm - self->m_interpolatedRpm.get()) > 1e-4f) {
        self->m_interpolatedRpm = interpRpm;
    }

    const fb::Vec interpBodyPos = fb::VecLerp(
        self->m_vehicleBodyTransformHistory.m_prevPosition,
        self->m_vehicleBodyTransformHistory.m_currentPosition,
        t);
    const fb::Quat interpBodyRot = fb::slerp(
        self->m_vehicleBodyTransformHistory.m_prevOrientation,
        self->m_vehicleBodyTransformHistory.m_currentOrientation,
        t);
    fb::LinearTransform interpBodyT(interpBodyRot, fb::Vec3(interpBodyPos));
    interpBodyT.trans.simdValue.m128_u32[3] = rawBodyTagW;
    self->m_interpolatedBodyTransform = interpBodyT;

    // Publish interpolated body transform onto m_raceVehicleBodyTransform (+0x7D0, hash 0xF61A2B34)
    // ONLY for replicated non-local vehicles (civilian traffic / AI / remote MP) so traffic
    // headlight/taillight flare prefabs stay locked to the chassis at render FPS.
    // On the local player vehicle (prediction controller), cameras/cameraprefab/hoodcamera reads
    // 0xF61A2B34 during 30 Hz PostSim (INST[30] -> INST[8] TransformDamperEntityData -> CinebotCamera);
    // overwriting +0x7D0 with sub-tick interpolated data in PostPhysics pushes Hood Camera a full
    // 30 Hz tick behind the car chassis (clipping into the cabin/driver) and breaks interpolation.
    if (publishBodyTransform) {
        const fb::LinearTransform& curBodyProp = self->m_raceVehicleBodyTransform.get();
        if (forceWrite ||
            interpBodyT != curBodyProp ||
            interpBodyT.trans.simdValue.m128_u32[3] != curBodyProp.trans.simdValue.m128_u32[3]) {
            self->m_raceVehicleBodyTransform = interpBodyT;
        }
    }
}

ClientRaceVehicleComponentLayout* __fastcall hkCtor(
    ClientRaceVehicleComponentLayout* self,
    void* creationInfo,
    const void* componentData) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    using CreateOverrideTransformFn = void(__fastcall*)(
        void*,
        fb::ProxyPropertyWriter<fb::LinearTransform>*,
        void*,
        const void*,
        fb::PropertyId,
        fb::LinearTransform*);
    using CreateOverrideFloatFn = void(__fastcall*)(
        void*,
        fb::ProxyPropertyWriter<float>*,
        void*,
        const void*,
        fb::PropertyId,
        float*);

    auto createOverrideTransform = reinterpret_cast<CreateOverrideTransformFn>(0x140816630);
    auto createOverrideFloat     = reinterpret_cast<CreateOverrideFloatFn>(0x140816310);

    ClientRaceVehicleComponentLayout* ret = *g_ctorHook
        ? g_ctorHook->call<ClientRaceVehicleComponentLayout*>(self, creationInfo, componentData)
        : nullptr;

    self->m_vehicleTransformHistory     = TransformHistory{};
    self->m_vehicleBodyTransformHistory = TransformHistory{};
    self->m_prevRpm                     = 0.0f;
    self->m_currentRpm                  = 0.0f;

    fb::LinearTransform identity(fb::LinearTransform::Identity);
    fb::LinearTransform worldIdentity(fb::LinearTransform::Identity);
    worldIdentity.trans.simdValue.m128_u32[3] = kWorldSpaceTransformTag;

    self->m_interpolatedTransform     = fb::ProxyPropertyWriter<fb::LinearTransform>();
    self->m_interpolatedRpm           = fb::ProxyPropertyWriter<float>();
    self->m_interpolatedBodyTransform = identity;

    if (creationInfo != nullptr && componentData != nullptr) {
        void* entityBus = *reinterpret_cast<void**>(creationInfo);
        if (entityBus != nullptr) {
            ru::fb_patch::NotifyEntityBus(entityBus, componentData);
            createOverrideTransform(
                self,
                &self->m_interpolatedTransform,
                entityBus,
                componentData,
                kFieldHash_InterpolatedTransform,
                &worldIdentity);

            float zeroRpm = 0.0f;
            createOverrideFloat(
                self,
                &self->m_interpolatedRpm,
                entityBus,
                componentData,
                kFieldHash_InterpolatedRpm,
                &zeroRpm);
        }
    }

    g_vehicleExtra->WithOrCreateMut(self, [](VehicleExtraState& extra) {
        extra.hasValidHistory.store(false, std::memory_order_release);
        extra.rawBodyTagW = 0;
        extra.lastInterpFactor = -1.0f;
        extra.postPhysicsSeenSinceWrap = false;
        extra.isReplicated = false;
    });

    return ret;
}

void __fastcall hkOnDeinit(ClientRaceVehicleComponentLayout* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    g_vehicleExtra->WithFoundMut(self, [](VehicleExtraState& extra) {
        extra.hasValidHistory.store(false, std::memory_order_release);
        extra.lastInterpFactor = -1.0f;
        extra.postPhysicsSeenSinceWrap = false;
    });
    if (const OnDeinitFn orig = g_origOnDeinit.load(std::memory_order_acquire)) {
        orig(self);
    }
}

void* __fastcall hkDeletingDtor(
    ClientRaceVehicleComponentLayout* self,
    uintptr_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    g_vehicleExtra->WithFoundMut(self, [](VehicleExtraState& extra) {
        extra.hasValidHistory.store(false, std::memory_order_release);
        extra.lastInterpFactor = -1.0f;
        extra.postPhysicsSeenSinceWrap = false;
    });
    g_vehicleExtra->Erase(self);
    const DeletingDtorFn orig = g_origDeletingDtor.load(std::memory_order_acquire);
    return (orig != nullptr) ? orig(self, flags) : nullptr;
}

template <size_t SubOffset>
void* __fastcall hkSubDeletingDtor(void* subSelf, uintptr_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    if (subSelf == nullptr) {
        return nullptr;
    }
    auto* primarySelf = reinterpret_cast<ClientRaceVehicleComponentLayout*>(
        reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    g_vehicleExtra->WithFoundMut(primarySelf, [](VehicleExtraState& extra) {
        extra.hasValidHistory.store(false, std::memory_order_release);
        extra.lastInterpFactor = -1.0f;
        extra.postPhysicsSeenSinceWrap = false;
    });
    g_vehicleExtra->Erase(primarySelf);
    const DeletingDtorFn orig = g_origDeletingDtor.load(std::memory_order_acquire);
    return (orig != nullptr) ? orig(primarySelf, flags) : nullptr;
}

void __fastcall hkOnPostPhysicsUpdateSync(
    ClientRaceVehicleComponentLayout* self,
    const fb::EntityUpdateInfo& updateInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    ru::engine::NotifyGameplaySimTick();
    if (*g_postPhysicsHook) {
        g_postPhysicsHook->call<void, ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&>(self, updateInfo);
    }

    // Native ClientRaceVehicleComponent::onPostPhysicsUpdateSync (0x140822400) skips updating both
    // m_raceVehicleTransformCache (+0x1360) and m_raceVehicleBodyTransform (+0x7D0) whenever
    // m_vehiclePhysics == nullptr (pre-physics / culled / despawning vehicles). Match that guard
    // here so we never read back our own interpolated +0x7D0 or overwrite history with RPM 0.
    if (self->m_vehiclePhysics == nullptr) {
        return;
    }

    const fb::Vec3 newChassisPos = self->m_raceVehicleTransformCache.trans;
    const fb::Quat newChassisRot(self->m_raceVehicleTransformCache);

    const fb::LinearTransform rawBodyT = self->m_raceVehicleBodyTransform.get();
    const fb::Vec3 newBodyPos = rawBodyT.trans;
    const fb::Quat newBodyRot(rawBodyT);
    const uint32_t rawBodyTagW = rawBodyT.trans.simdValue.m128_u32[3];

    const float newRpm = self->m_vehiclePhysics->rpm();

    if (!IsFiniteVec3(newChassisPos) || !IsFiniteQuat(newChassisRot) ||
        !IsFiniteVec3(newBodyPos) || !IsFiniteQuat(newBodyRot) || !std::isfinite(newRpm)) {
        return;
    }

    const bool isRep = IsReplicationController(self->m_controller);
    bool snapNow = false;
    g_vehicleExtra->WithOrCreateMut(self, [&](VehicleExtraState& extra) {
        snapNow = !extra.hasValidHistory.load(std::memory_order_acquire) ||
                  (newChassisPos.distanceSq(self->m_vehicleTransformHistory.m_currentPosition) >
                   kTeleportDistanceSqThreshold);

        if (snapNow) {
            self->m_vehicleTransformHistory.m_prevPosition       = newChassisPos;
            self->m_vehicleTransformHistory.m_currentPosition    = newChassisPos;
            self->m_vehicleTransformHistory.m_prevOrientation    = newChassisRot;
            self->m_vehicleTransformHistory.m_currentOrientation = newChassisRot;

            self->m_vehicleBodyTransformHistory.m_prevPosition       = newBodyPos;
            self->m_vehicleBodyTransformHistory.m_currentPosition    = newBodyPos;
            self->m_vehicleBodyTransformHistory.m_prevOrientation    = newBodyRot;
            self->m_vehicleBodyTransformHistory.m_currentOrientation = newBodyRot;

            self->m_prevRpm    = newRpm;
            self->m_currentRpm = newRpm;
            extra.hasValidHistory.store(true, std::memory_order_release);
        } else {
            self->m_vehicleTransformHistory.m_prevPosition       = self->m_vehicleTransformHistory.m_currentPosition;
            self->m_vehicleTransformHistory.m_currentPosition    = newChassisPos;
            self->m_vehicleTransformHistory.m_prevOrientation    = self->m_vehicleTransformHistory.m_currentOrientation;
            self->m_vehicleTransformHistory.m_currentOrientation = newChassisRot;

            self->m_vehicleBodyTransformHistory.m_prevPosition       = self->m_vehicleBodyTransformHistory.m_currentPosition;
            self->m_vehicleBodyTransformHistory.m_currentPosition    = newBodyPos;
            self->m_vehicleBodyTransformHistory.m_prevOrientation    = self->m_vehicleBodyTransformHistory.m_currentOrientation;
            self->m_vehicleBodyTransformHistory.m_currentOrientation = newBodyRot;

            self->m_prevRpm    = self->m_currentRpm;
            self->m_currentRpm = newRpm;
        }
        extra.rawBodyTagW = rawBodyTagW;
        extra.lastInterpFactor = -1.0f;
        extra.postPhysicsSeenSinceWrap = true;
        extra.isReplicated = isRep;
    });

    ApplyVehicleComponentInterpolation(self, updateInfo.interpolationFactor, snapNow, rawBodyTagW, isRep);
}

void __fastcall hkOnFrameInterpolationUpdate(
    ClientRaceVehicleComponentLayout* self,
    const fb::EntityUpdateInfo& updateInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    RecordRenderFrameDeltaOncePerFrame(updateInfo.deltaTime);

    bool hasValid = false;
    bool isRep = false;
    bool seededNow = false;
    uint32_t rawBodyTagW = 0;
    (void)g_vehicleExtra->WithFoundMut(self, [&](VehicleExtraState& extra) {
        hasValid = extra.hasValidHistory.load(std::memory_order_acquire);
        isRep = extra.isReplicated;
        rawBodyTagW = extra.rawBodyTagW;
        if (hasValid && extra.isReplicated && std::isfinite(updateInfo.interpolationFactor)) {
            const float clampedT = fb::clamp(updateInfo.interpolationFactor, 0.0f, 1.0f);
            if (extra.lastInterpFactor >= 0.0f &&
                clampedT < extra.lastInterpFactor - 0.05f &&
                !extra.postPhysicsSeenSinceWrap) {
                // Replicated vehicle skipped postPhysicsSync across a 30 Hz sim boundary (Havok asleep/parked).
                // Snap prev = current so stationary replicated vehicles do not oscillate across their last tick.
                self->m_vehicleTransformHistory.m_prevPosition           = self->m_vehicleTransformHistory.m_currentPosition;
                self->m_vehicleTransformHistory.m_prevOrientation        = self->m_vehicleTransformHistory.m_currentOrientation;
                self->m_vehicleBodyTransformHistory.m_prevPosition       = self->m_vehicleBodyTransformHistory.m_currentPosition;
                self->m_vehicleBodyTransformHistory.m_prevOrientation    = self->m_vehicleBodyTransformHistory.m_currentOrientation;
                self->m_prevRpm                                          = self->m_currentRpm;
            }
            extra.lastInterpFactor = clampedT;
            extra.postPhysicsSeenSinceWrap = false;
        }
    });

    // If a newly spawned vehicle hits a 0-tick render frame before its first postPhysicsSync,
    // seed history directly from IRaceVehicle so HUD/UI readers of m_interpolatedTransform (+0x13F0)
    // never observe the ctor's worldIdentity (0,0,0) for a frame.
    if (!hasValid && self->m_vehiclePhysics != nullptr) {
        fb::LinearTransform seedChassisT(fb::LinearTransform::Identity);
        fb::LinearTransform seedBodyBuf(fb::LinearTransform::Identity);
        self->m_vehiclePhysics->getChassisTransform(seedChassisT);
        const fb::LinearTransform* seedBodyPtr = self->m_vehiclePhysics->getBodyTransform(seedBodyBuf);
        const fb::LinearTransform& seedBodyT = (seedBodyPtr != nullptr) ? *seedBodyPtr : seedBodyBuf;

        const fb::Vec3 seedChassisPos = seedChassisT.trans;
        const fb::Quat seedChassisRot(seedChassisT);
        const fb::Vec3 seedBodyPos = seedBodyT.trans;
        const fb::Quat seedBodyRot(seedBodyT);
        const float seedRpm = self->m_vehiclePhysics->rpm();

        if (IsFiniteVec3(seedChassisPos) && IsFiniteQuat(seedChassisRot) &&
            IsFiniteVec3(seedBodyPos) && IsFiniteQuat(seedBodyRot) && std::isfinite(seedRpm)) {
            isRep = IsReplicationController(self->m_controller);
            rawBodyTagW = seedBodyT.trans.simdValue.m128_u32[3];
            g_vehicleExtra->WithOrCreateMut(self, [&](VehicleExtraState& extra) {
                self->m_vehicleTransformHistory.m_prevPosition       = seedChassisPos;
                self->m_vehicleTransformHistory.m_currentPosition    = seedChassisPos;
                self->m_vehicleTransformHistory.m_prevOrientation    = seedChassisRot;
                self->m_vehicleTransformHistory.m_currentOrientation = seedChassisRot;

                self->m_vehicleBodyTransformHistory.m_prevPosition       = seedBodyPos;
                self->m_vehicleBodyTransformHistory.m_currentPosition    = seedBodyPos;
                self->m_vehicleBodyTransformHistory.m_prevOrientation    = seedBodyRot;
                self->m_vehicleBodyTransformHistory.m_currentOrientation = seedBodyRot;

                self->m_prevRpm    = seedRpm;
                self->m_currentRpm = seedRpm;

                extra.rawBodyTagW = rawBodyTagW;
                extra.lastInterpFactor = -1.0f;
                extra.postPhysicsSeenSinceWrap = true;
                extra.isReplicated = isRep;
                extra.hasValidHistory.store(true, std::memory_order_release);
            });
            hasValid = true;
            seededNow = true;
        }
    }

    // Compute and publish interpolated transforms BEFORE native onFrameInterpolationUpdate runs
    // Component::ownerTransformChanged() -> ClientRaceVehicleEntity::vfunc_26 -> worldTransform().
    if (hasValid) {
        ApplyVehicleComponentInterpolation(self, updateInfo.interpolationFactor, seededNow, rawBodyTagW, isRep);
    }

    if (*g_frameInterpHook) {
        g_frameInterpHook->call<void, ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&>(self, updateInfo);
    }
}

fb::LinearTransform* __fastcall hkReplicationWorldTransform(
    void* repSelf,
    fb::LinearTransform* outTransform) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    if (repSelf != nullptr && outTransform != nullptr &&
        g_vehicleInterpActive.load(std::memory_order_acquire)) {
        uintptr_t adapterAddr = 0;
        uintptr_t adapterVt   = 0;
        uintptr_t compAddr    = 0;
        if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(repSelf) + 0x08ULL, adapterAddr) &&
            ru::seh::IsPlausibleUserPtr(adapterAddr) &&
            ru::seh::SafeReadPtr(adapterAddr, adapterVt) &&
            adapterVt == kVtableVehicleReplicationAdapter &&
            ru::seh::SafeReadPtr(adapterAddr + 0x08ULL, compAddr) &&
            ru::seh::IsPlausibleUserPtr(compAddr)) {
            const auto* comp = reinterpret_cast<const ClientRaceVehicleComponentLayout*>(compAddr);
            bool hasValid = false;
            (void)g_vehicleExtra->WithFoundConst(comp, [&](const VehicleExtraState& extra) {
                hasValid = extra.hasValidHistory.load(std::memory_order_acquire);
            });
            if (hasValid) {
                *outTransform = comp->m_interpolatedBodyTransform;
                return outTransform;
            }
        }
    }
    const auto orig = g_origRepWorldTransform.load(std::memory_order_acquire);
    return orig ? orig(repSelf, outTransform) : outTransform;
}

} // namespace

bool IsVehicleInterpolationActive() {
    return g_vehicleInterpActive.load(std::memory_order_acquire);
}

bool TryGetVehicleInterpolatedBodyTransform(
    const void* clientRaceVehicleComponent,
    fb::LinearTransform& outTransform) {
    if (clientRaceVehicleComponent == nullptr || !g_vehicleInterpActive.load(std::memory_order_acquire)) {
        return false;
    }

    const auto* comp = static_cast<const ClientRaceVehicleComponentLayout*>(clientRaceVehicleComponent);
    bool hasValid = false;
    (void)g_vehicleExtra->WithFoundConst(comp, [&](const VehicleExtraState& extra) {
        hasValid = extra.hasValidHistory.load(std::memory_order_acquire);
    });
    if (hasValid) {
        outTransform = comp->m_interpolatedBodyTransform;
    } else {
        outTransform = comp->m_raceVehicleBodyTransform.get();
    }
    return true;
}

fb::IRaceVehicle* TryGetVehiclePhysics(const void* clientRaceVehicleComponent) {
    if (clientRaceVehicleComponent == nullptr) {
        return nullptr;
    }
    const auto* comp = static_cast<const ClientRaceVehicleComponentLayout*>(clientRaceVehicleComponent);
    return comp->m_vehiclePhysics;
}

void ApplyVehicleInterpolation() {
    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        // Deduplicate per-vehicle UpdateFrameDelta calls within ~0.25 ms (supports up to 4000 FPS).
        g_qpcMinFrameInterval = freq.QuadPart / 4000;
    }

    // 1. Expand fb::ClientRaceVehicleComponent allocation size 0x13D0 -> 0x1530.
    constexpr uint8_t kExpectedSize[2] = {0xD0, 0x13};
    constexpr uint8_t kExpandedSize[2] = {0x30, 0x15};

    const bool typeInfoExpanded = ru::mem::PatchBytesVerified(
        0x141FA9D82,
        kExpectedSize,
        kExpandedSize,
        sizeof(kExpandedSize),
        "ClientRaceVehicleComponent::TypeInfo::totalSize");
    const bool creatorAllocExpanded = typeInfoExpanded && ru::mem::PatchBytesVerified(
        0x14081CD5A,
        kExpectedSize,
        kExpandedSize,
        sizeof(kExpandedSize),
        "ClientRaceVehicleComponent::creatorAllocSize");
    if (!typeInfoExpanded || !creatorAllocExpanded) {
        if (typeInfoExpanded) {
            ru::mem::PatchBytes(0x141FA9D82, kExpectedSize, sizeof(kExpectedSize));
        }
        ru::log::Error("VehicleInterpolation: aborting hook setup because size expansion failed verification.");
        return;
    }

    // 2 & 3. Verify primary/MI vtable slots first, then atomically install ctor /
    //        onPostPhysicsUpdateSync / onFrameInterpolationUpdate hooks AND primary/MI
    //        onDeinit + deleting-dtor vtable patches in a single HookTransaction so any
    //        failure rolls back cleanly (including the allocation-size expansion) instead
    //        of leaking g_vehicleExtra SideTable entries.
    //    slot[7] @ 0x1415404D8 = 0x140820280 (onDeinit)          -> reset hasValidHistory = false
    //    slot[8] @ 0x1415404E0 = 0x14081AB40 (deletingDtor)      -> Erase(self) before o_dtor
    //    sub70   @ 0x1415406C8 = 0x14081A840 (+0x70 MI dtor)     -> adjustor + Erase(primarySelf)
    //    sub2F0  @ 0x1415406F0 = 0x14081A834 (+0x2F0 MI dtor)    -> adjustor + Erase(primarySelf)
    constexpr uintptr_t kAddrVehicleSlotOnDeinit = 0x1415404D8ULL;
    constexpr uintptr_t kAddrVehicleSlotDtor     = 0x1415404E0ULL;
    constexpr uintptr_t kAddrVehicleSlotSub70    = 0x1415406C8ULL;
    constexpr uintptr_t kAddrVehicleSlotSub2F0   = 0x1415406F0ULL;
    constexpr uintptr_t kExpectedVehicleOnDeinit = 0x140820280ULL;
    constexpr uintptr_t kExpectedVehicleDtor     = 0x14081AB40ULL;
    constexpr uintptr_t kExpectedVehicleSub70    = 0x14081A840ULL;
    constexpr uintptr_t kExpectedVehicleSub2F0   = 0x14081A834ULL;

    if (!ru::mem::IsMemoryReadable(kAddrVehicleSlotOnDeinit, 2 * sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kAddrVehicleSlotSub70, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kAddrVehicleSlotSub2F0, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotOnDeinit) != kExpectedVehicleOnDeinit ||
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotDtor) != kExpectedVehicleDtor ||
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotSub70) != kExpectedVehicleSub70 ||
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotSub2F0) != kExpectedVehicleSub2F0) {
        ru::mem::PatchBytes(0x14081CD5A, kExpectedSize, sizeof(kExpectedSize));
        ru::mem::PatchBytes(0x141FA9D82, kExpectedSize, sizeof(kExpectedSize));
        ru::log::Error("VehicleInterpolation: ClientRaceVehicleComponent primary/MI vtable slots did not match expected values; rolled back.");
        return;
    }

    void* origDeinit = reinterpret_cast<void*>(kExpectedVehicleOnDeinit);
    void* origDtor   = reinterpret_cast<void*>(kExpectedVehicleDtor);
    g_origOnDeinit.store(reinterpret_cast<OnDeinitFn>(origDeinit), std::memory_order_release);
    g_origDeletingDtor.store(reinterpret_cast<DeletingDtorFn>(origDtor), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeVehicleHookCalls, 200);
    if (!tx.AddInlineVerified(
            g_ctorHook,
            0x1408184B0ULL,
            0x140819995ULL,
            nullptr,
            0,
            reinterpret_cast<void*>(&hkCtor),
            "ClientRaceVehicleComponent::ctor",
            true) ||
        !tx.AddInlineVerified(
            g_postPhysicsHook,
            0x140822400ULL,
            0x1408225ECULL,
            nullptr,
            0,
            reinterpret_cast<void*>(&hkOnPostPhysicsUpdateSync),
            "ClientRaceVehicleComponent::onPostPhysicsUpdateSync",
            true) ||
        !tx.AddInlineVerified(
            g_frameInterpHook,
            0x1408202E0ULL,
            0x140820341ULL,
            nullptr,
            0,
            reinterpret_cast<void*>(&hkOnFrameInterpolationUpdate),
            "ClientRaceVehicleComponent::onFrameInterpolationUpdate",
            true) ||
        !tx.AddVtablePatch(kAddrVehicleSlotOnDeinit, reinterpret_cast<void*>(&hkOnDeinit), &origDeinit, "ClientRaceVehicleComponent::onDeinit") ||
        !tx.AddVtablePatch(kAddrVehicleSlotDtor, reinterpret_cast<void*>(&hkDeletingDtor), &origDtor, "ClientRaceVehicleComponent::dtor") ||
        !tx.AddVtablePatch(kAddrVehicleSlotSub70, reinterpret_cast<void*>(&hkSubDeletingDtor<0x70>), nullptr, "ClientRaceVehicleComponent::sub70_dtor") ||
        !tx.AddVtablePatch(kAddrVehicleSlotSub2F0, reinterpret_cast<void*>(&hkSubDeletingDtor<0x2F0>), nullptr, "ClientRaceVehicleComponent::sub2F0_dtor")) {
        tx.Rollback();
        g_origOnDeinit.store(nullptr, std::memory_order_release);
        g_origDeletingDtor.store(nullptr, std::memory_order_release);
        ru::mem::PatchBytes(0x14081CD5A, kExpectedSize, sizeof(kExpectedSize));
        ru::mem::PatchBytes(0x141FA9D82, kExpectedSize, sizeof(kExpectedSize));
        ru::log::Error("VehicleInterpolation: one or more ClientRaceVehicleComponent hooks/vtable patches failed; rolled back.");
        return;
    }
    tx.Commit();
    g_origOnDeinit.store(reinterpret_cast<OnDeinitFn>(origDeinit), std::memory_order_release);
    g_origDeletingDtor.store(reinterpret_cast<DeletingDtorFn>(origDtor), std::memory_order_release);

    // 4. Redirect ClientRaceVehicleComponentPrediction::worldTransform (0x141542188: 0x14082A0E0 -> 0x1402EC1B0
    //    ClientChassisComponentPrediction::worldTransform).
    //    NOTE: Do NOT touch 0x1415421D0 — that slot belongs to ClientRaceVehicleComponentPrediction's secondary
    //    base-interface sub-vtable at 0x1415421C8 (returning IRaceVehicle*), NOT Replication::worldTransform!
    //    Cop/AllDrive AI vehicles run through our hooked ClientRaceVehicleComponent::ctor/postPhysics/frameInterp.
    const uintptr_t kExpectedPredWorldTransform = 0x14082A0E0ULL;
    const uintptr_t kPatchedPredWorldTransform  = 0x1402EC1B0ULL;
    ru::mem::PatchBytesVerified(
        0x141542188,
        &kExpectedPredWorldTransform,
        &kPatchedPredWorldTransform,
        sizeof(uintptr_t),
        "ClientRaceVehicleComponentPrediction::worldTransform");

    // 5. Patch ClientRaceVehicleComponentReplication (0x14153FFC0) for non-local AI/MP/Traffic chassis
    //    interpolation: vt[3] (worldTransform) and vt[6] (componentFrameInterpolationUpdateRequired).
    bool repPatched = false;
    if (ru::mem::IsMemoryReadable(kAddrRepSlotWorldTransform, sizeof(uintptr_t)) &&
        ru::mem::IsMemoryReadable(kAddrRepSlotFrameInterpReq, sizeof(uintptr_t)) &&
        *reinterpret_cast<const uintptr_t*>(kAddrRepSlotWorldTransform) == kExpectedRepWorldTransform &&
        *reinterpret_cast<const uintptr_t*>(kAddrRepSlotFrameInterpReq) == kExpectedReturnFalse) {
        void* origRepWt = reinterpret_cast<void*>(kExpectedRepWorldTransform);
        g_origRepWorldTransform.store(
            reinterpret_cast<ReplicationWorldTransformFn>(origRepWt), std::memory_order_release);

        ru::hooks::HookTransaction repTx;
        repTx.SetDrainCounter(&g_activeVehicleHookCalls, 200);
        if (!repTx.AddVtablePatch(
                kAddrRepSlotWorldTransform,
                reinterpret_cast<void*>(&hkReplicationWorldTransform),
                &origRepWt,
                "ClientRaceVehicleComponentReplication::worldTransform") ||
            !repTx.AddVtablePatch(
                kAddrRepSlotFrameInterpReq,
                reinterpret_cast<void*>(kPatchedReturnTrue),
                nullptr,
                "ClientRaceVehicleComponentReplication::frameInterpReq")) {
            repTx.Rollback();
            g_origRepWorldTransform.store(nullptr, std::memory_order_release);
            ru::log::Warn("VehicleInterpolation: ClientRaceVehicleComponentReplication vtable patch failed; rolled back.");
        } else {
            repTx.Commit();
            g_origRepWorldTransform.store(
                reinterpret_cast<ReplicationWorldTransformFn>(origRepWt), std::memory_order_release);
            repPatched = true;
        }
    } else {
        ru::log::Warn("VehicleInterpolation: ClientRaceVehicleComponentReplication vtable slots did not match expected values.");
    }

    g_vehicleInterpActive.store(true, std::memory_order_release);
    ru::log::Info(
        "VehicleInterpolation: applied prediction/replication (%s) worldTransform + chassis/body(+0x7D0)/RPM interpolation.",
        repPatched ? "OK" : "SKIPPED");
}

} // namespace ru::interp
