// SPDX-License-Identifier: MIT
#include "interpolation/VehicleInterpolation.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
constexpr uintptr_t kAddrRepSlotPostPhysReq          = 0x14153FFE8ULL; // vt[5]
constexpr uintptr_t kAddrRepSlotFrameInterpReq       = 0x14153FFF0ULL; // vt[6]
constexpr uintptr_t kExpectedReturnFalse             = 0x14030A0B0ULL;
constexpr uintptr_t kPatchedReturnTrue               = 0x140759840ULL;
constexpr uintptr_t kVtableVehicleReplicationAdapter = 0x1415421E0ULL;

// Component::ownerTransformChanged (0x140258270): 17-byte leaf tail-call to owner->vfunc_26().
constexpr uintptr_t kAddrComponentOwnerTransformChanged = 0x140258270ULL;
constexpr uint8_t   kSigComponentOwnerTransformChanged[17] = {
    0x48, 0x8B, 0x41, 0x08,                         // mov rax, [rcx+0x08]
    0x48, 0x8B, 0x08,                               // mov rcx, [rax]
    0x48, 0x8B, 0x01,                               // mov rax, [rcx]
    0x48, 0xFF, 0xA0, 0xD0, 0x00, 0x00, 0x00,       // jmp qword ptr [rax+0xD0]
};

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
using OwnerTransformChangedFn = void(__fastcall*)(void* component);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline>         g_ctorHook{};
std::atomic<OnDeinitFn>                  g_origOnDeinit{nullptr};
std::atomic<DeletingDtorFn>              g_origDeletingDtor{nullptr};
ru::NoDestruct<SafetyHookInline>         g_postPhysicsHook{};
ru::NoDestruct<SafetyHookInline>         g_frameInterpHook{};
std::atomic<ReplicationWorldTransformFn> g_origRepWorldTransform{nullptr};
std::atomic<OwnerTransformChangedFn>     g_ownerTransformChangedFn{nullptr};

bool IsReplicationController(const void* controller) noexcept {
    const uintptr_t ctrlAddr = reinterpret_cast<uintptr_t>(controller);
    if (!ru::seh::IsPlausibleUserPtr(ctrlAddr)) {
        return false;
    }
    uintptr_t vtableAddr = 0;
    return ru::seh::SafeReadPtr(ctrlAddr, vtableAddr) &&
           vtableAddr == kVtableRaceVehicleReplication;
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

    if (!fb::IsFiniteVec3(newChassisPos) || !fb::IsFiniteQuat(newChassisRot) ||
        !fb::IsFiniteVec3(newBodyPos) || !fb::IsFiniteQuat(newBodyRot) || !std::isfinite(newRpm)) {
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

    // On 30 Hz sim-tick frames, Client::update (0x140281470) skips ClientLevel::vfiUpdate (Pass 3).
    // Native onPostPhysicsUpdateSync called Component::ownerTransformChanged(self) at entry before
    // history shifted or m_interpolatedBodyTransform updated, leaving replicated vehicles frozen on
    // the previous frame's transform for every sim-tick frame and lurching on the next VFI frame.
    // Refresh the owner transform now so replicated vehicles update smoothly on sim-tick frames too.
    if (isRep && self->m_collection != nullptr) {
        if (const auto notifyOwner = g_ownerTransformChangedFn.load(std::memory_order_acquire)) {
            notifyOwner(self);
        }
    }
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
    (void)g_vehicleExtra->WithFoundConst(self, [&](const VehicleExtraState& extra) {
        hasValid    = extra.hasValidHistory.load(std::memory_order_acquire);
        isRep       = extra.isReplicated;
        rawBodyTagW = extra.rawBodyTagW;
    });
    if (hasValid && isRep && std::isfinite(updateInfo.interpolationFactor)) {
        (void)g_vehicleExtra->WithFoundMut(self, [&](VehicleExtraState& extra) {
            hasValid    = extra.hasValidHistory.load(std::memory_order_acquire);
            isRep       = extra.isReplicated;
            rawBodyTagW = extra.rawBodyTagW;
            if (hasValid && extra.isReplicated) {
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
    }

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

        if (fb::IsFiniteVec3(seedChassisPos) && fb::IsFiniteQuat(seedChassisRot) &&
            fb::IsFiniteVec3(seedBodyPos) && fb::IsFiniteQuat(seedBodyRot) && std::isfinite(seedRpm)) {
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

bool __fastcall hkReplicationPostPhysicsUpdateRequired(void* repSelf) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleHookCalls);
    if (repSelf != nullptr && g_vehicleInterpActive.load(std::memory_order_acquire)) {
        uintptr_t adapterAddr = 0;
        uintptr_t adapterVt   = 0;
        uintptr_t compAddr    = 0;
        uintptr_t vehPhysAddr = 0;
        if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(repSelf) + 0x08ULL, adapterAddr) &&
            ru::seh::IsPlausibleUserPtr(adapterAddr) &&
            ru::seh::SafeReadPtr(adapterAddr, adapterVt) &&
            adapterVt == kVtableVehicleReplicationAdapter &&
            ru::seh::SafeReadPtr(adapterAddr + 0x08ULL, compAddr) &&
            ru::seh::IsPlausibleUserPtr(compAddr) &&
            ru::seh::SafeReadPtr(
                compAddr + offsetof(ClientRaceVehicleComponentLayout, m_vehiclePhysics), vehPhysAddr) &&
            ru::seh::IsPlausibleUserPtr(vehPhysAddr)) {
            return true;
        }
    }
    return false;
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

// ============================================================================
// Slow-Mo / High-Substep Physics Fixes (Slices #80, #85, #87)
// ============================================================================
// 1. RaceCarChassis::solveSuspensionCore (0x140CB2BA6): gain = 0.3 + 0.008 / subDt exceeds 1.0
//    whenever subDt < 0.01143 s (TimeScale < 0.69), blowing up suspension under slow-mo.
// 2. ClientForceFieldEntity::computeForceAndMagnitude (0x1407BA1D0): overwrites dt (xmm3) unused,
//    applying 20x continuous impulse per game-second at 0.05x slow-mo.
// 3. RaceVehicleContactListener::decayPostStep (0x140572A60): multiplies shove by linear
//    dt * 0.9 * 30 instead of powf(0.9, dt * 30), collapsing shove in one tick under slow-mo.
// 4. WheelNFS::integrateSpinFixed30Hz (0x140581981): hardcodes 1/30 s, spinning AI/traffic/
//    replicated wheels at full speed (20x too fast) under 0.05x slow-mo.

constexpr uintptr_t kGlobalGameTimeSettingsPtr    = 0x141A4A8C8ULL; // GameTimeSettings* (+0x48 = TimeScale)
constexpr size_t    kOffGameTimeSettingsTimeScale = 0x48ULL;

constexpr uintptr_t kAddrSuspSolveChunkStart      = 0x140CB29CFULL;
constexpr uintptr_t kAddrSuspSolveChunkEnd        = 0x140CB2ED3ULL;
constexpr uintptr_t kAddrSuspSolveSite            = 0x140CB2BA6ULL;
constexpr uintptr_t kAddrSuspSolveResume          = 0x140CB2BC8ULL;
constexpr uintptr_t kAddrSuspDamperBlowoffSite    = 0x140CB2D32ULL;

constexpr uintptr_t kAddrShoveApplyChunkStart     = 0x14058921DULL;
constexpr uintptr_t kAddrShoveApplyChunkEnd       = 0x14058966FULL;
constexpr uintptr_t kAddrShoveApplySite           = 0x14058923BULL;

// AIW-03: ClientVehicleWeaponEntity collision callback (0x1408FD5F0..0x1408FDBB5) loads
// hardcoded 0.033f ([0x1413E8550]) at 0x1408FDB54 before calling AffectorEntity::applyToEntity,
// bypassing hkForceFieldComputeForceAndMag Mode-0 slow-mo scaling (20x ESF impulse in slow-mo).
constexpr uintptr_t kAddrWeaponForceFieldBegin    = 0x1408FD5F0ULL;
constexpr uintptr_t kAddrWeaponForceFieldEnd      = 0x1408FDBB5ULL;
constexpr uintptr_t kAddrWeaponForceFieldDtSite   = 0x1408FDB54ULL;
constexpr uintptr_t kAddrWeaponForceFieldDtResume = 0x1408FDB5CULL;

// AIW-04: sub_1401CBF50 (0x1401CBF50..0x1401CC088, sole caller ClientForceFieldEntity::applyToEntity)
// passes dt directly into Havok SimplePhysicsEntity::applyForce(dt, F, pos), double-scaling
// Mode 0 Debris (dt^2 * 30) and weakening Mode 1 Shockwave Debris in slow-mo.
constexpr uintptr_t kAddrDebrisForceFieldBegin    = 0x1401CBF50ULL;
constexpr uintptr_t kAddrDebrisForceFieldEnd      = 0x1401CC088ULL;
constexpr uintptr_t kAddrDebrisForceFieldDtSite   = 0x1401CBF84ULL;

// PHYS-01: hkpKeyFrameUtility::applyHardKeyFrame (0x140E81D70..0x140E81D98 chunk 1):
// all 16 call sites (including every RaceVehicle's secondary Havok collision shell at 0x14054F83A)
// pass hardcoded invDeltaTime = 30.0f, causing keyframed collision shells to desync in slow-mo.
constexpr uintptr_t kAddrApplyHardKeyFrameBegin   = 0x140E81D70ULL;
constexpr uintptr_t kAddrApplyHardKeyFrameEnd     = 0x140E81D98ULL;

constexpr uintptr_t kAddrForceFieldCompute        = 0x1407BA1D0ULL;
constexpr uintptr_t kAddrForceFieldComputeEnd     = 0x1407BA216ULL;

// 2b. ClientForceFieldEntity::applyToEntity (0x1407BFDB0..0x1407C0B80) vehicle position & impulse point:
//     Proj::postPhysicsUpdate (prio=10) runs AFTER ClientRaceVehicleEntity (prio=1), where replicated
//     AI/MP vehicles already have ComponentCollection->worldTransform overwritten to m_interpolatedBodyTransform
//     (t_sim ~= 0.05..0.25, 1.5-3.3 m behind Havok's live t=1.0 state at highway speed).
//     Hooking at 0x1407C046C (BEFORE computeForceAndMagnitude at 0x1407C04B3) and writing the victim's
//     live Havok centerOfMass1 (hkpEntity + 0x1C0) into [rbp+0x160] fixes BOTH P_t - P_f direction/distance
//     in computeForceAndMagnitude AND collisionInfo.position ([rbp+0x80], copied from [rbp+0x160] at
//     0x1407C0553) for zero VFI lever-arm torque.
// 2c. Proj::syncAttachmentTransform (0x14077EBBE..0x14077EC79 @ 0x14077EC39):
//     AttachToCreator projectiles (Racer Shockwave) copy creator->ComponentCollection->worldTransform.
//     For replicated AI/MP shooters, that transform is VFI-rewound to t_sim while local victims sit at
//     t=1.0. Substitute creator's live t=1.0 IRaceVehicle body transform ([raceVehicle+0x1160]) so P_f
//     and SphereVolume overlaps match 30 FPS vanilla 1:1 while HelicopterInterpolation handles visual VFI.
constexpr uintptr_t kAddrForceFieldApplyBegin     = 0x1407BFDB0ULL;
constexpr uintptr_t kAddrForceFieldApplyEnd       = 0x1407C0B80ULL;
constexpr uintptr_t kAddrForceFieldApplyVehPosSite = 0x1407C046CULL;
constexpr uintptr_t kAddrProjAttachSyncChunkBegin = 0x14077EBBEULL;
constexpr uintptr_t kAddrProjAttachSyncChunkEnd   = 0x14077EC79ULL;
constexpr uintptr_t kAddrProjAttachSyncSite       = 0x14077EC39ULL;
// 2d. ClientVehiclePhysicsModifierComponent::applyImpulse (0x1408F8B30..0x1408F9131):
//     EMP (empimpacteffect) & Stun Mine (stunmineimpacteffect) trigger applyImpulse via
//     stunmineemp_impacteffect_common's PostFrame SequenceEntityData. At 0x1408F8C55 it reads
//     victimTransform ([rbp-0x70]) from ComponentCollection->worldTransform (VFI-rewound to t_render,
//     1.5-3.3 m behind Havok live t=1.0), and for replicated AI/MP victims self->field_0x40..0x7F
//     was captured during PostSim from the VFI-rewound transform (t_sim). Replace [rbp-0x70] (and
//     self->field_0x40..0x7F on replicated victims) with live IRaceVehicle body transform (+0x1160)
//     for zero VFI lever-arm spinout while staying bit-exact at 30 FPS (t=1.0).
//     Also guard 0x1408F9058 (divss xmm8, xmm0) against 0-length direction when LocalYEffectScalar == 1.0.
constexpr uintptr_t kAddrPhysModImpulseChunk1Begin = 0x1408F8B95ULL;
constexpr uintptr_t kAddrPhysModImpulseChunk1End   = 0x1408F8DC1ULL;
constexpr uintptr_t kAddrPhysModImpulseTfSite      = 0x1408F8C5AULL;
constexpr uintptr_t kAddrPhysModImpulseChunk4Begin = 0x1408F9026ULL;
constexpr uintptr_t kAddrPhysModImpulseChunk4End   = 0x1408F911CULL;
constexpr uintptr_t kAddrPhysModImpulseDivSite     = 0x1408F9058ULL;
constexpr uintptr_t kVtableClientRaceVehicleComp  = 0x1415404A0ULL;
constexpr uintptr_t kVtableDynamicPhysicsEntity   = 0x1414C8930ULL;

constexpr uintptr_t kAddrContactDecayStart        = 0x140572A20ULL;
constexpr uintptr_t kAddrContactDecayEnd          = 0x140572B81ULL;
constexpr uintptr_t kAddrContactDecaySite         = 0x140572A60ULL;
constexpr uintptr_t kAddrContactDecayResume       = 0x140572A70ULL;

constexpr uintptr_t kAddrWheelSpinFixedStart      = 0x140581970ULL;
constexpr uintptr_t kAddrWheelSpinFixedEnd        = 0x1405819ADULL;
constexpr uintptr_t kAddrWheelSpinFixedSite       = 0x140581981ULL;
constexpr uintptr_t kAddrWheelSpinFixedResume     = 0x140581989ULL;

// 5. ClientNOSComponent::consumeNos (0x14081D900..0x14081DAA3): multiplies flowRate by dt
//    at 0x14081D97C, then passes it as a force into RaceVehicle+0x1568 where Havok multiplies
//    by dt a second time (dt^2 bug: 5% thrust in 0.05x slow-mo, 3x spike on 100ms hitch).
constexpr uintptr_t kAddrConsumeNosStart          = 0x14081D900ULL;
constexpr uintptr_t kAddrConsumeNosEnd            = 0x14081DAA3ULL;
constexpr uintptr_t kAddrConsumeNosForceSite      = 0x14081DA63ULL;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid>    g_suspSlowMoHook{};
std::atomic<bool>                g_suspDamperClampPatched{false};
ru::NoDestruct<SafetyHookInline> g_forceFieldComputeHook{};
ru::NoDestruct<SafetyHookMid>    g_forceFieldVehPosHook{};
ru::NoDestruct<SafetyHookMid>    g_projAttachSyncHook{};
ru::NoDestruct<SafetyHookMid>    g_physModImpulseTfHook{};
ru::NoDestruct<SafetyHookMid>    g_physModImpulseDivHook{};
ru::NoDestruct<SafetyHookMid>    g_contactDecayHook{};
ru::NoDestruct<SafetyHookMid>    g_shoveApplyScaleHook{};
ru::NoDestruct<SafetyHookMid>    g_weaponForceFieldDtHook{};
ru::NoDestruct<SafetyHookMid>    g_debrisForceFieldDtHook{};
ru::NoDestruct<SafetyHookMid>    g_applyHardKeyFrameHook{};
ru::NoDestruct<SafetyHookMid>    g_wheelSpinSlowMoHook{};
ru::NoDestruct<SafetyHookMid>    g_consumeNosDtHook{};

// Active Pass-0/1/Server gameplay SimpleUpdater_*::tick routines load hardcoded 1/30f (0x1413CDC94)
// outside their entity loops instead of reading TimeScale-scaled simDt, running up to 20x too fast
// under Photo Mode 0.05x slow-mo or crash/takedown slow-mo while staying bit-exact at TimeScale=1.0.
struct SimpleUpdaterSlowMoSpec {
    const char*           name;
    uintptr_t             pdataStart;
    uintptr_t             pdataEnd;
    uintptr_t             site;
    uint8_t               sigLen;
    uint8_t               sig[9];
    safetyhook::MidHookFn callback;
};

template <int XmmReg, uintptr_t ResumeAddr>
void OnSimpleUpdaterDtMid(SafetyHookContext& ctx);

constexpr size_t kSimpleUpdaterSlowMoCount = 21u;
ru::NoDestruct<SafetyHookMid> g_simpleUpdaterSlowMoHooks[kSimpleUpdaterSlowMoCount]{};

std::atomic<uint32_t>            g_activePhysicsFixCalls{0u};
std::atomic<bool>                g_physicsFixesInstalled{false};

void OnSuspensionSolveGainMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    float subDt = 0.0f;
    if (!ru::seh::SafeReadF32(ctx.rdi + 0x154ULL, subDt) || !std::isfinite(subDt)) {
        return;
    }
    // At nominal 30 Hz (2 substeps/tick => subDt == 1/60 s), vanilla gain = 0.3 + 0.008 / (1/60)
    // == 0.780f (retention = 0.220f). Leave nominal 30 Hz bit-exact; under slow-mo or hitches,
    // use exact exponential gain 1 - 0.22^(60 * subDt) instead of clamping gain to 1.0 (which
    // disabled filtering completely for TimeScale < 0.69 and fed raycast noise into the damper).
    constexpr float kNominalSubDt = 1.0f / 60.0f;
    if (std::fabs(subDt - kNominalSubDt) <= 1e-5f) {
        return;
    }
    const float baseGain = std::isfinite(ctx.xmm14.f32[0]) ? ctx.xmm14.f32[0] : 0.3f;
    const float retain30 = (std::clamp)(1.0f - (baseGain + 0.48f), 1e-4f, 0.9999f);
    const float expGain  = (subDt > 1e-6f)
        ? (1.0f - std::pow(retain30, (std::clamp)(subDt * 60.0f, 1e-4f, 4.0f)))
        : 0.0f;
    const float filteredVal = ctx.xmm2.f32[0] + ctx.xmm1.f32[0] * expGain;
    ctx.xmm6.f32[0] = filteredVal;
    (void)ru::seh::WriteFieldSafeNoProtect<float>(ctx.rbx, filteredVal);
    ctx.rip = kAddrSuspSolveResume;
}

void __fastcall hkForceFieldComputeForceAndMag(
    const void* data,
    void* entityBus,
    float activeAge,
    float dt,
    void* arg4,
    void* arg5,
    void* arg6,
    float speed,
    void* outDir,
    float* outMag) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    void* targetPosArg = arg6;
    alignas(16) float safeTargetPos[4]{};
    // Guard UseMajorAxis == true (Cop Shock Ram, ForceFieldEntityData +0x58) against unguarded
    // 1.0f / sqrt(distSq) division by zero on exact center overlap (distSq == 0 -> +Inf/NaN impulse).
    if (data && arg5 && arg6) {
        uint8_t useMajorAxis = 0u;
        if (ru::seh::SafeReadU8(reinterpret_cast<uintptr_t>(data) + 0x58ULL, useMajorAxis) &&
            useMajorAxis != 0u) {
            const uintptr_t fieldTfAddr = reinterpret_cast<uintptr_t>(arg5);
            const uintptr_t tgtAddr     = reinterpret_cast<uintptr_t>(arg6);
            float pf[3]{};
            float pt[4]{};
            if (ru::seh::SafeReadF32(fieldTfAddr + 0x30ULL, pf[0]) &&
                ru::seh::SafeReadF32(fieldTfAddr + 0x34ULL, pf[1]) &&
                ru::seh::SafeReadF32(fieldTfAddr + 0x38ULL, pf[2]) &&
                ru::seh::SafeReadF32(tgtAddr + 0x00ULL, pt[0]) &&
                ru::seh::SafeReadF32(tgtAddr + 0x04ULL, pt[1]) &&
                ru::seh::SafeReadF32(tgtAddr + 0x08ULL, pt[2]) &&
                ru::seh::SafeReadF32(tgtAddr + 0x0CULL, pt[3])) {
                const float dx = pt[0] - pf[0];
                const float dy = pt[1] - pf[1];
                const float dz = pt[2] - pf[2];
                const float distSq = dx * dx + dy * dy + dz * dz;
                if (std::isfinite(distSq) && distSq <= 1e-12f) {
                    float fwd[3]{ 0.0f, 0.0f, 1.0f };
                    float fx = 0.0f, fy = 0.0f, fz = 0.0f;
                    if (ru::seh::SafeReadF32(fieldTfAddr + 0x20ULL, fx) &&
                        ru::seh::SafeReadF32(fieldTfAddr + 0x24ULL, fy) &&
                        ru::seh::SafeReadF32(fieldTfAddr + 0x28ULL, fz)) {
                        const float fwdSq = fx * fx + fy * fy + fz * fz;
                        if (std::isfinite(fwdSq) && fwdSq > 1e-6f) {
                            fwd[0] = fx;
                            fwd[1] = fy;
                            fwd[2] = fz;
                        }
                    }
                    safeTargetPos[0] = pf[0] + fwd[0] * 1e-3f;
                    safeTargetPos[1] = pf[1] + fwd[1] * 1e-3f;
                    safeTargetPos[2] = pf[2] + fwd[2] * 1e-3f;
                    safeTargetPos[3] = pt[3];
                    targetPosArg = safeTargetPos;
                }
            }
        }
    }

    if (*g_forceFieldComputeHook) {
        g_forceFieldComputeHook->call<void>(
            data, entityBus, activeAge, dt, arg4, arg5, targetPosArg, speed, outDir, outMag);
    }
    if (!data || !outMag || !std::isfinite(dt) || dt < 0.0f) {
        return;
    }
    int32_t mode = 1;
    const uintptr_t dataAddr = reinterpret_cast<uintptr_t>(data);
    if (!ru::seh::SafeReadI32(dataAddr + 0x18ULL, mode)) {
        return;
    }
    // Scale continuous force fields (Mode == ForceFieldMode_ForceField == 0) by dt * 30.0f
    // so slow-mo applies true time-scaled impulse (exact 1.0x at 30 Hz TimeScale=1.0).
    // Mode == 1 (ForceFieldMode_Impulse) with ImpulseCooldown == 0.0 (Shockwave & Shock Ram
    // vehicles) is one-shot (never pruned in updateAndPruneCooldowns 0x1407BBA30) and must not scale.
    if (mode == 0) {
        float mag = 0.0f;
        const uintptr_t magAddr = reinterpret_cast<uintptr_t>(outMag);
        if (ru::seh::SafeReadF32(magAddr, mag) && std::isfinite(mag)) {
            const float scale = (std::clamp)(dt * 30.0f, 0.0f, 2.0f);
            (void)ru::seh::WriteFieldSafeNoProtect<float>(magAddr, mag * scale);
        }
    }
}

uintptr_t FindVehicleCompAddrSeh(uintptr_t victimEntityAddr, uintptr_t physCompAddr) noexcept {
    uintptr_t vft = 0ULL;
    if (ru::seh::IsPlausibleUserPtr(physCompAddr) &&
        ru::seh::SafeReadPtr(physCompAddr, vft) &&
        vft == kVtableClientRaceVehicleComp) {
        return physCompAddr;
    }
    if (ru::seh::IsPlausibleUserPtr(victimEntityAddr)) {
        uintptr_t collAddr = 0ULL;
        uint8_t compCount = 0u;
        if (ru::seh::SafeReadPtr(victimEntityAddr + 0x38ULL, collAddr) &&
            ru::seh::IsPlausibleUserPtr(collAddr) &&
            ru::seh::SafeReadU8(collAddr + 0x08ULL, compCount) &&
            compCount > 0u && compCount <= 128u) {
            for (uint8_t i = 0u; i < compCount; ++i) {
                uintptr_t compPtr = 0ULL;
                uintptr_t compVft = 0ULL;
                if (ru::seh::SafeReadPtr(collAddr + 0x10ULL + static_cast<uintptr_t>(i) * 0x10ULL + 0x08ULL, compPtr) &&
                    ru::seh::IsPlausibleUserPtr(compPtr) &&
                    ru::seh::SafeReadPtr(compPtr, compVft) &&
                    compVft == kVtableClientRaceVehicleComp) {
                    return compPtr;
                }
            }
        }
    }
    return 0ULL;
}

bool TryReadVehiclePhysicsCoMSeh(uintptr_t victimEntityAddr, uintptr_t physCompAddr, float outCom[3]) noexcept {
    const uintptr_t vehCompAddr = FindVehicleCompAddrSeh(victimEntityAddr, physCompAddr);
    if (vehCompAddr == 0ULL) {
        return false;
    }

    uintptr_t raceVehicle = 0ULL;
    uintptr_t dynPhys     = 0ULL;
    uintptr_t dynPhysVft  = 0ULL;
    uintptr_t bodyWrapper = 0ULL;
    uintptr_t hkpEntity   = 0ULL;
    if (!ru::seh::SafeReadPtr(vehCompAddr + offsetof(ClientRaceVehicleComponentLayout, m_vehiclePhysics), raceVehicle) ||
        !ru::seh::IsPlausibleUserPtr(raceVehicle) ||
        !ru::seh::SafeReadPtr(raceVehicle + 0x168ULL, dynPhys) ||
        !ru::seh::IsPlausibleUserPtr(dynPhys) ||
        !ru::seh::SafeReadPtr(dynPhys, dynPhysVft) ||
        dynPhysVft != kVtableDynamicPhysicsEntity ||
        !ru::seh::SafeReadPtr(dynPhys + 0xF8ULL, bodyWrapper) ||
        !ru::seh::IsPlausibleUserPtr(bodyWrapper) ||
        !ru::seh::SafeReadPtr(bodyWrapper + 0x30ULL, hkpEntity) ||
        !ru::seh::IsPlausibleUserPtr(hkpEntity)) {
        return false;
    }

    float cx = 0.0f;
    float cy = 0.0f;
    float cz = 0.0f;
    if (!ru::seh::SafeReadF32(hkpEntity + 0x1C0ULL, cx) ||
        !ru::seh::SafeReadF32(hkpEntity + 0x1C4ULL, cy) ||
        !ru::seh::SafeReadF32(hkpEntity + 0x1C8ULL, cz) ||
        !std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cz)) {
        return false;
    }
    outCom[0] = cx;
    outCom[1] = cy;
    outCom[2] = cz;
    return true;
}

bool SafeReadLinearTransformSeh(uintptr_t addr, fb::LinearTransform& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr) || addr > (0x00007FFFFFFEFFFFULL - sizeof(fb::LinearTransform))) {
        return false;
    }
    __try {
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(fb::LinearTransform));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteLinearTransformSeh(uintptr_t addr, const fb::LinearTransform& in) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr) || addr > (0x00007FFFFFFEFFFFULL - sizeof(fb::LinearTransform))) {
        return false;
    }
    __try {
        std::memcpy(reinterpret_cast<void*>(addr), &in, sizeof(fb::LinearTransform));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryReadVehiclePhysicsBodyTransformSeh(
    uintptr_t entityAddr,
    uintptr_t physCompAddr,
    fb::LinearTransform& outBodyTransform,
    uintptr_t* outVehCompAddr = nullptr) noexcept {
    const uintptr_t vehCompAddr = FindVehicleCompAddrSeh(entityAddr, physCompAddr);
    if (vehCompAddr == 0ULL) {
        return false;
    }
    uintptr_t raceVehicle = 0ULL;
    if (!ru::seh::SafeReadPtr(vehCompAddr + offsetof(ClientRaceVehicleComponentLayout, m_vehiclePhysics), raceVehicle) ||
        !ru::seh::IsPlausibleUserPtr(raceVehicle)) {
        return false;
    }
    // IRaceVehicle::getBodyTransform (0x140586E20) copies the authoritative t=1.0 64-byte LinearTransform
    // directly from [raceVehicle + 0x1160..0x119F].
    fb::LinearTransform bodyT(fb::LinearTransform::Identity);
    if (!SafeReadLinearTransformSeh(raceVehicle + 0x1160ULL, bodyT)) {
        return false;
    }
    if (!fb::IsFiniteLinearTransform(bodyT)) {
        return false;
    }
    const float rLenSq = bodyT.left.x * bodyT.left.x + bodyT.left.y * bodyT.left.y + bodyT.left.z * bodyT.left.z;
    const float uLenSq = bodyT.up.x * bodyT.up.x + bodyT.up.y * bodyT.up.y + bodyT.up.z * bodyT.up.z;
    const float fLenSq = bodyT.forward.x * bodyT.forward.x + bodyT.forward.y * bodyT.forward.y + bodyT.forward.z * bodyT.forward.z;
    if (rLenSq < 0.25f || rLenSq > 4.0f || uLenSq < 0.25f || uLenSq > 4.0f || fLenSq < 0.25f || fLenSq > 4.0f) {
        return false;
    }
    outBodyTransform = bodyT;
    if (outVehCompAddr) {
        *outVehCompAddr = vehCompAddr;
    }
    return true;
}

void OnForceFieldVehicleImpulsePosMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    const uintptr_t victimPosAddr = ctx.rbp + 0x160ULL;
    float curPos[3]{};
    if (!ru::seh::SafeReadF32(victimPosAddr + 0x00ULL, curPos[0]) ||
        !ru::seh::SafeReadF32(victimPosAddr + 0x04ULL, curPos[1]) ||
        !ru::seh::SafeReadF32(victimPosAddr + 0x08ULL, curPos[2])) {
        return;
    }
    float com1[3]{};
    if (!TryReadVehiclePhysicsCoMSeh(ctx.rsi, ctx.rbx, com1)) {
        return;
    }
    const float dx = com1[0] - curPos[0];
    const float dy = com1[1] - curPos[1];
    const float dz = com1[2] - curPos[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distSq) || distSq > kTeleportDistanceSqThreshold) {
        return;
    }
    // Overwrite [rbp + 0x160] BEFORE computeForceAndMagnitude (0x1407C04B3) so BOTH P_t - P_f
    // direction/distance AND collisionInfo.position ([rbp + 0x80], copied from [rbp + 0x160] at
    // 0x1407C0553) use live Havok centerOfMass1 with zero VFI phase skew or velocity lever arm.
    (void)ru::seh::WriteFieldSafeNoProtect<float>(victimPosAddr + 0x00ULL, com1[0]);
    (void)ru::seh::WriteFieldSafeNoProtect<float>(victimPosAddr + 0x04ULL, com1[1]);
    (void)ru::seh::WriteFieldSafeNoProtect<float>(victimPosAddr + 0x08ULL, com1[2]);
    (void)ru::seh::WriteFieldSafeNoProtect<float>(victimPosAddr + 0x0CULL, 0.0f);
}

// Per-TID scratch slots for OnProjAttachSyncTransformMid (zero thread_local / zero PE .tls).
struct alignas(16) LiveAttachTransformSlot {
    fb::LinearTransform transform;
    std::atomic<DWORD> tid{0u};
};
static_assert(std::is_trivially_destructible_v<LiveAttachTransformSlot>);

constexpr size_t kLiveAttachSlots = 64u;
LiveAttachTransformSlot g_liveAttachSlots[kLiveAttachSlots]{};
std::atomic<uint32_t> g_liveAttachFallbackIdx{0u};

fb::LinearTransform* AcquireLiveAttachSlot() noexcept {
    const DWORD tid = GetCurrentThreadId();
    const size_t start = static_cast<size_t>(tid * 2654435761u) & (kLiveAttachSlots - 1u);
    for (size_t probe = 0u; probe < kLiveAttachSlots; ++probe) {
        auto& slot = g_liveAttachSlots[(start + probe) & (kLiveAttachSlots - 1u)];
        DWORD owner = slot.tid.load(std::memory_order_acquire);
        if (owner == tid) {
            return &slot.transform;
        }
        if (owner == 0u &&
            slot.tid.compare_exchange_strong(owner, tid, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return &slot.transform;
        }
    }
    const size_t fallback = g_liveAttachFallbackIdx.fetch_add(1u, std::memory_order_relaxed) & (kLiveAttachSlots - 1u);
    return &g_liveAttachSlots[fallback].transform;
}

void OnProjAttachSyncTransformMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    // At 0x14077EC39 in Proj::syncAttachmentTransform (AttachToCreator == true):
    //   rbx = self (ClientVehicleWeaponProjectileEntity*)
    //   rdx = &creator->ComponentCollection->worldTransform
    // Resolve creator ClientRaceVehicleEntity via [rbx + 0x7F0] WeakToken -> (realptr - 8) -> [+0xA18].
    uintptr_t weakTok = 0ULL;
    uintptr_t realPtr = 0ULL;
    uintptr_t creatorVeh = 0ULL;
    if (!ru::seh::SafeReadPtr(ctx.rbx + 0x7F0ULL, weakTok) ||
        !ru::seh::IsPlausibleUserPtr(weakTok) ||
        !ru::seh::SafeReadPtr(weakTok, realPtr) ||
        !ru::seh::IsPlausibleUserPtr(realPtr) ||
        !ru::seh::SafeReadPtr((realPtr - 8ULL) + 0xA18ULL, creatorVeh) ||
        !ru::seh::IsPlausibleUserPtr(creatorVeh)) {
        return;
    }
    fb::LinearTransform liveBodyT(fb::LinearTransform::Identity);
    if (!TryReadVehiclePhysicsBodyTransformSeh(creatorVeh, 0ULL, liveBodyT)) {
        return;
    }
    float curPos[3]{};
    uint32_t curTagW = 0u;
    if (!ru::seh::SafeReadF32(ctx.rdx + 0x30ULL, curPos[0]) ||
        !ru::seh::SafeReadF32(ctx.rdx + 0x34ULL, curPos[1]) ||
        !ru::seh::SafeReadF32(ctx.rdx + 0x38ULL, curPos[2]) ||
        !ru::seh::SafeReadU32(ctx.rdx + 0x3CULL, curTagW)) {
        return;
    }
    const float dx = liveBodyT.trans.x - curPos[0];
    const float dy = liveBodyT.trans.y - curPos[1];
    const float dz = liveBodyT.trans.z - curPos[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distSq) || distSq > kTeleportDistanceSqThreshold) {
        return;
    }
    fb::LinearTransform* const outSlot = AcquireLiveAttachSlot();
    *outSlot = liveBodyT;
    outSlot->trans.simdValue.m128_u32[3] = curTagW;
    ctx.rdx = reinterpret_cast<uintptr_t>(outSlot);
}

void OnPhysModImpulseTransformMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    // At 0x1408F8C5A in ClientVehiclePhysicsModifierComponent::applyImpulse:
    //   rbx = self (ClientVehiclePhysicsModifierComponent*)
    //   rdi = victimEntity (ClientRaceVehicleEntity*)
    //   r14 = victimVehComp (ClientRaceVehicleComponent*, [rdi + 0x618])
    //   [rbp - 0x70] = victimTransform just copied from ComponentCollection->worldTransform.
    const uintptr_t victimTfAddr = ctx.rbp - 0x70ULL;
    fb::LinearTransform staleVictimT(fb::LinearTransform::Identity);
    if (!SafeReadLinearTransformSeh(victimTfAddr, staleVictimT)) {
        return;
    }
    fb::LinearTransform liveBodyT(fb::LinearTransform::Identity);
    uintptr_t vehCompAddr = 0ULL;
    if (!TryReadVehiclePhysicsBodyTransformSeh(ctx.rdi, ctx.r14, liveBodyT, &vehCompAddr)) {
        return;
    }
    const float dx = liveBodyT.trans.x - staleVictimT.trans.x;
    const float dy = liveBodyT.trans.y - staleVictimT.trans.y;
    const float dz = liveBodyT.trans.z - staleVictimT.trans.z;
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distSq) || distSq > kTeleportDistanceSqThreshold) {
        return;
    }
    fb::LinearTransform patchedVictimT = liveBodyT;
    patchedVictimT.trans.simdValue.m128_u32[3] = staleVictimT.trans.simdValue.m128_u32[3];
    (void)SafeWriteLinearTransformSeh(victimTfAddr, patchedVictimT);

    // On replicated AI/MP victims, ClientVehicleWeaponEffectEntity::vfunc_35 -> vfunc_25_25
    // captured the victim's VFI-rewound PostSim transform into [rbx + 0x40..+0x7F]. Sync it
    // to liveBodyT when within VFI displacement range (at 30 FPS distSq == 0, left untouched).
    uintptr_t ctrlAddr = 0ULL;
    if (vehCompAddr != 0ULL &&
        ru::seh::SafeReadPtr(vehCompAddr + offsetof(ClientRaceVehicleComponentLayout, m_controller), ctrlAddr) &&
        IsReplicationController(reinterpret_cast<const void*>(ctrlAddr))) {
        fb::LinearTransform curModT(fb::LinearTransform::Identity);
        if (SafeReadLinearTransformSeh(ctx.rbx + 0x40ULL, curModT)) {
            const float mdx = liveBodyT.trans.x - curModT.trans.x;
            const float mdy = liveBodyT.trans.y - curModT.trans.y;
            const float mdz = liveBodyT.trans.z - curModT.trans.z;
            const float modDistSq = mdx * mdx + mdy * mdy + mdz * mdz;
            if (std::isfinite(modDistSq) && modDistSq > 1e-8f && modDistSq <= kTeleportDistanceSqThreshold) {
                fb::LinearTransform patchedModT = liveBodyT;
                patchedModT.trans.simdValue.m128_u32[3] = curModT.trans.simdValue.m128_u32[3];
                (void)SafeWriteLinearTransformSeh(ctx.rbx + 0x40ULL, patchedModT);
            }
        }
    }
}

void OnPhysModImpulseDivGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    // Guard 0x1408F9058 (divss xmm8, xmm0) when LocalYEffectScalar == 1.0 collapses the
    // normalized impulse direction vector length to 0, preventing NaN/+Inf impulses.
    const float len = ctx.xmm0.f32[0];
    if (!std::isfinite(len) || len <= 1e-6f) {
        ctx.xmm0.f32[0] = 1.0f;
        ctx.xmm8.f32[0] = 0.0f;
    }
}

void OnContactDecayMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    const float dt = ctx.xmm3.f32[0];
    if (std::isfinite(dt) && dt >= 0.0f) {
        ctx.xmm3.f32[0] = std::pow(0.9f, (std::clamp)(dt * 30.0f, 0.0f, 4.0f));
    } else {
        ctx.xmm3.f32[0] = 0.9f;
    }
    ctx.rip = kAddrContactDecayResume;
}

void OnShoveApplyScaleMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    // PHYS-03: Pair OnContactDecayMid (r = 0.9^(dt*30)) with (1 - r) / 0.1 scaling on persistent
    // lateralShoveDelta ([rax+0x330], already loaded into xmm7 before one-shot +0x350 is added at
    // 0x140589240). Preserves exact geometric-series impulse sum == 10.0 * v0 at every dt (bit-exact
    // 1.0x at 30 Hz TimeScale=1.0) and eliminates the 4x..19x slow-mo shove explosion.
    const float dt = ctx.xmm6.f32[0];
    if (std::isfinite(dt) && dt >= 0.0f && std::fabs(dt - (1.0f / 30.0f)) > 1e-5f) {
        const float r     = std::pow(0.9f, (std::clamp)(dt * 30.0f, 0.0f, 4.0f));
        const float scale = (1.0f - r) / 0.1f;
        ctx.xmm7.f32[0] *= scale;
        ctx.xmm7.f32[1] *= scale;
        ctx.xmm7.f32[2] *= scale;
        ctx.xmm7.f32[3] *= scale;
    }
}

float ReadActiveTimeScaleSafe() noexcept {
    uintptr_t gts = 0ULL;
    float ts = 1.0f;
    if (ru::seh::SafeReadPtr(kGlobalGameTimeSettingsPtr, gts) &&
        ru::seh::SafeReadF32(gts + kOffGameTimeSettingsTimeScale, ts) &&
        std::isfinite(ts)) {
        return (std::clamp)(ts, 0.0f, 4.0f);
    }
    return 1.0f;
}

void OnWheelSpinFixed30HzMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    const float timeScale = ReadActiveTimeScaleSafe();
    ctx.xmm1.f32[0] *= (timeScale / 30.0f);
    ctx.rip = kAddrWheelSpinFixedResume;
}

void OnWeaponForceFieldDtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    const float timeScale = ReadActiveTimeScaleSafe();
    if (std::fabs(timeScale - 1.0f) > 1e-4f) {
        ctx.xmm6.f32[0] = (1.0f / 30.0f) * timeScale;
        ctx.rip         = kAddrWeaponForceFieldDtResume;
    }
}

void OnDebrisForceFieldDtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    // hkForceFieldComputeForceAndMag already scales Mode 0 ForceField magnitude by dt * 30.0f
    // and leaves Mode 1 one-shot Shockwave impulses unscaled; passing 1/30f into applyForce(dt, F)
    // yields exact F * dt for Mode 0 (fixing RU's dt^2 * 30 double-scale) and exact 30 Hz impulse
    // for Mode 1 Debris in slow-mo, while staying bit-exact at 30 Hz TimeScale=1.0.
    ctx.xmm1.f32[0] = 1.0f / 30.0f;
}

void OnApplyHardKeyFrameMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    const float invDt = ctx.xmm2.f32[0];
    if (std::isfinite(invDt) && std::fabs(invDt - 30.0f) < 1e-4f) {
        const float timeScale = ReadActiveTimeScaleSafe();
        if (timeScale > 1e-3f && std::fabs(timeScale - 1.0f) > 1e-4f) {
            ctx.xmm2.f32[0] = (std::clamp)(30.0f / timeScale, 1.0f, 3000.0f);
        }
    }
}

template <int XmmReg, uintptr_t ResumeAddr>
void OnSimpleUpdaterDtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    const float step = (1.0f / 30.0f) * ReadActiveTimeScaleSafe();
    auto writeScalar = [step](safetyhook::Xmm& reg) noexcept {
        reg.f32[0] = step;
        reg.f32[1] = 0.0f;
        reg.f32[2] = 0.0f;
        reg.f32[3] = 0.0f;
    };
    if constexpr (XmmReg == 2) {
        writeScalar(ctx.xmm2);
    } else if constexpr (XmmReg == 6) {
        writeScalar(ctx.xmm6);
    } else if constexpr (XmmReg == 7) {
        writeScalar(ctx.xmm7);
    } else if constexpr (XmmReg == 8) {
        writeScalar(ctx.xmm8);
    } else if constexpr (XmmReg == 9) {
        writeScalar(ctx.xmm9);
    } else if constexpr (XmmReg == 10) {
        writeScalar(ctx.xmm10);
    } else if constexpr (XmmReg == 15) {
        writeScalar(ctx.xmm15);
    }
    ctx.rip = ResumeAddr;
}

constexpr SimpleUpdaterSlowMoSpec kSimpleUpdaterSlowMoSpecs[kSimpleUpdaterSlowMoCount] = {
    { "SimpleUpdater_ClientExplosionEntity", 0x14028D360ULL, 0x14028D5CEULL, 0x14028D3B1ULL, 9u,
      { 0xF3, 0x44, 0x0F, 0x10, 0x0D, 0xDA, 0x08, 0x14, 0x01 }, &OnSimpleUpdaterDtMid<9, 0x14028D3BAULL> },
    { "SimpleUpdater_ServerExplosionEntity", 0x140463C3EULL, 0x140463CB1ULL, 0x140463C43ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0x49, 0xA0, 0xF6, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x140463C4BULL> },
    { "SimpleUpdater_ClientAnimatedDriverEntity", 0x14030F0FEULL, 0x14030F171ULL, 0x14030F103ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0x89, 0xEB, 0x0B, 0x01, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x14030F10BULL> },
    { "SimpleUpdater_ClientHomingBehaviorEntity", 0x1407C5915ULL, 0x1407C5988ULL, 0x1407C591AULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0x72, 0x83, 0xC0, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x1407C5922ULL> },
    { "SimpleUpdater_ClientTargetingEntity", 0x14090028EULL, 0x140900301ULL, 0x140900293ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0xF9, 0xD9, 0xAC, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x14090029BULL> },
    { "SimpleUpdater_ServerAttackHeliEntity", 0x140AE5998ULL, 0x140AE5A1DULL, 0x140AE59A2ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0xEA, 0x82, 0x8E, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x140AE59AAULL> },
    { "SimpleUpdater_ClientAttackHeliEntity", 0x14088AE1EULL, 0x14088AE91ULL, 0x14088AE23ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0x69, 0x2E, 0xB4, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x14088AE2BULL> },
    { "SimpleUpdater_ServerVehicleHealthComponent", 0x14043F0D4ULL, 0x14043F14EULL, 0x14043F0D9ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x3D, 0xB3, 0xEB, 0xF8, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<7, 0x14043F0E1ULL> },
    { "SimpleUpdater_ClientGameModeDnfHandler", 0x140948D18ULL, 0x140948DFFULL, 0x140948D22ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x3D, 0x6A, 0x4F, 0xA8, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<7, 0x140948D2AULL> },
    { "SimpleUpdater_ServerDamageAreaTriggerEntity", 0x14042C790ULL, 0x14042C8E4ULL, 0x14042C7D8ULL, 9u,
      { 0xF3, 0x44, 0x0F, 0x10, 0x05, 0xB3, 0x14, 0xFA, 0x00 }, &OnSimpleUpdaterDtMid<8, 0x14042C7E1ULL> },
    { "SimpleUpdater_ClientGameplayEntity", 0x14076DBB0ULL, 0x14076DF90ULL, 0x14076DC1AULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x3D, 0x72, 0x00, 0xC6, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<7, 0x14076DC22ULL> },
    { "SimpleUpdater_ClientJumpEntity", 0x14076DFDEULL, 0x14076E051ULL, 0x14076DFE3ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0xA9, 0xFC, 0xC5, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x14076DFEBULL> },
    { "SimpleUpdater_ServerOverwatchWeaponJamEntity", 0x140B0F025ULL, 0x140B0F1A0ULL, 0x140B0F034ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x3D, 0x58, 0xEC, 0x8B, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<7, 0x140B0F03CULL> },
    { "SimpleUpdater_ClientAllDriveEntity", 0x14088AB49ULL, 0x14088ADBEULL, 0x14088AB88ULL, 9u,
      { 0xF3, 0x44, 0x0F, 0x10, 0x15, 0x03, 0x31, 0xB4, 0x00 }, &OnSimpleUpdaterDtMid<10, 0x14088AB91ULL> },
    { "VehiclePoiUpdater", 0x1409FB940ULL, 0x1409FBA26ULL, 0x1409FB95FULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x15, 0x2D, 0x23, 0x9D, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<2, 0x1409FB967ULL> },
    { "ClientUIBillboardHelperEntity", 0x14092BF4EULL, 0x14092C38FULL, 0x14092BF93ULL, 9u,
      { 0xF3, 0x44, 0x0F, 0x10, 0x3D, 0xF8, 0x1C, 0xAA, 0x00 }, &OnSimpleUpdaterDtMid<15, 0x14092BF9CULL> },
    { "ServerCombatActionTriggerEntity", 0x140489BBFULL, 0x140489C3AULL, 0x140489BC9ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x35, 0xC3, 0x40, 0xF4, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<6, 0x140489BD1ULL> },
    { "ServerCharacterHealthComponent", 0x140474A63ULL, 0x140474AF0ULL, 0x140474A6DULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x3D, 0x1F, 0x92, 0xF5, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<7, 0x140474A75ULL> },
    { "SimpleUpdater_ClientDurangoEventHelper", 0x14078572BULL, 0x140785888ULL, 0x140785730ULL, 8u,
      { 0xF3, 0x0F, 0x10, 0x3D, 0x5C, 0x85, 0xC4, 0x00, 0x00 }, &OnSimpleUpdaterDtMid<7, 0x140785738ULL> },
    { "ServerAreaTriggerEntity", 0x140489800ULL, 0x140489B9EULL, 0x140489864ULL, 9u,
      { 0xF3, 0x44, 0x0F, 0x10, 0x0D, 0x27, 0x44, 0xF4, 0x00 }, &OnSimpleUpdaterDtMid<9, 0x14048986DULL> },
    { "SimpleUpdater_ServerTriggerEntity", 0x14042C918ULL, 0x14042CA64ULL, 0x14042C930ULL, 9u,
      { 0xF3, 0x44, 0x0F, 0x10, 0x05, 0x5B, 0x13, 0xFA, 0x00 }, &OnSimpleUpdaterDtMid<8, 0x14042C939ULL> },
};

void OnConsumeNosForceDtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePhysicsFixCalls);
    // xmm7 holds dt from 0x14081D915 (preserved through 0x14081DA95); xmm8 holds flowRate * dt * powerScale.
    // Dividing by (30 * dt) removes the duplicate dt factor while staying bit-exact at steady 30 Hz.
    const float dt = ctx.xmm7.f32[0];
    if (std::isfinite(dt) && dt > 0.0f && std::isfinite(ctx.xmm8.f32[0])) {
        ctx.xmm8.f32[0] /= (30.0f * (std::max)(dt, 1e-5f));
    }
}

void InstallSlowMoPhysicsFixes() {
    if (g_physicsFixesInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    static constexpr uint8_t kSigSuspSolve[11] = {
        0xF3, 0x0F, 0x59, 0x0D, 0x6E, 0x17, 0x9B, 0x00, // mulss xmm1, [0x14166431c] (0.008f)
        0x0F, 0x28, 0xC6,                               // movaps xmm0, xmm6
    };
    static constexpr uint8_t kSigSuspDamperBlowoff[4] = {
        0x41, 0x0F, 0x28, 0xF9,                         // movaps xmm7, xmm9 (zeroes damperForce)
    };
    static constexpr uint8_t kPatchSuspDamperClamp[4] = {
        0x0F, 0x28, 0xF8, 0x90,                         // movaps xmm7, xmm0; nop (clamps to maxForce)
    };
    static constexpr uint8_t kSigShoveApplyScale[12] = {
        0x45, 0x0F, 0x29, 0x43, 0xB8,                   // movaps xmmword ptr [r11 - 0x48], xmm8
        0x0F, 0x58, 0xB8, 0x50, 0x03, 0x00, 0x00,       // addps xmm7, xmmword ptr [rax + 0x350]
    };
    static constexpr uint8_t kSigWeaponForceFieldDt[8] = {
        0xF3, 0x0F, 0x10, 0x35, 0xF4, 0xA9, 0xAE, 0x00, // movss xmm6, dword ptr [0x1413E8550] (0.033f)
    };
    static constexpr uint8_t kSigDebrisForceFieldDt[6] = {
        0x0F, 0x28, 0xF1,                               // movaps xmm6, xmm1
        0x48, 0x8B, 0xD9,                               // mov rbx, rcx
    };
    static constexpr uint8_t kSigApplyHardKeyFrame[8] = {
        0x48, 0x8B, 0xC4,                               // mov rax, rsp
        0xF3, 0x0F, 0x11, 0x50, 0x18,                   // movss dword ptr [rax + 0x18], xmm2
    };
    static constexpr uint8_t kSigForceFieldCompute[16] = {
        0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48,
        0x89, 0x68, 0x10, 0x48, 0x89, 0x70, 0x18, 0x57,
    };
    static constexpr uint8_t kSigForceFieldVehPos[16] = {
        0x48, 0x8D, 0x44, 0x24, 0x58,                   // lea rax, [rsp+0x58]
        0x48, 0x89, 0x44, 0x24, 0x48,                   // mov [rsp+0x48], rax
        0x48, 0x8D, 0x45, 0xB0,                         // lea rax, [rbp-0x50]
        0x48, 0x89,                                     // mov [rsp+0x40], rax (prefix)
    };
    static constexpr uint8_t kSigProjAttachSync[12] = {
        0x41, 0xFF, 0x91, 0xC0, 0x00, 0x00, 0x00,       // call qword ptr [r9+0xC0]
        0xE9, 0x95, 0x01, 0x00, 0x00,                   // jmp 0x14077EDDA
    };
    static constexpr uint8_t kSigPhysModImpulseTf[16] = {
        0x4C, 0x8D, 0x44, 0x24, 0x50,                   // lea r8, [rsp+0x50]
        0x48, 0x8D, 0x54, 0x24, 0x30,                   // lea rdx, [rsp+0x30]
        0x48, 0x8B, 0xCE,                               // mov rcx, rsi
        0xE8, 0x14, 0x5E,                               // call 0x14137ea80 (prefix)
    };
    static constexpr uint8_t kSigPhysModImpulseDiv[16] = {
        0xF3, 0x44, 0x0F, 0x5E, 0xC0,                   // divss xmm8, xmm0
        0x41, 0x0F, 0x28, 0xC0,                         // movaps xmm0, xmm8
        0x0F, 0xC6, 0xC0, 0x00,                         // shufps xmm0, xmm0, 0
        0x0F, 0x59, 0xF0,                               // mulps xmm6, xmm0
    };
    static constexpr uint8_t kSigContactDecay[16] = {
        0xF3, 0x0F, 0x59, 0x1D, 0x0C, 0xEA, 0xE5, 0x00, // mulss xmm3, [0x1413d1474] (0.9f)
        0xF3, 0x0F, 0x59, 0x1D, 0x58, 0xB2, 0xE5, 0x00, // mulss xmm3, [0x1413cdcc8] (30.0f)
    };
    static constexpr uint8_t kSigWheelSpinFixed[11] = {
        0xF3, 0x0F, 0x59, 0x0D, 0x0B, 0xC3, 0xE4, 0x00, // mulss xmm1, [0x1413cdc94] (1/30)
        0x48, 0x8B, 0xD9,                               // mov rbx, rcx
    };
    static constexpr uint8_t kSigConsumeNosForce[15] = {
        0xF3, 0x41, 0x0F, 0x59, 0xC0,                   // mulss xmm0, xmm8
        0x41, 0x0F, 0x28, 0xC9,                         // movaps xmm1, xmm9
        0x0F, 0x28, 0xD0,                               // movaps xmm2, xmm0
        0x48, 0x8B, 0x11,                               // mov rdx, [rcx]
    };

    bool suspOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrSuspSolveSite, kAddrSuspSolveChunkStart, kAddrSuspSolveChunkEnd, "RaceCarChassis::solveSuspensionCore", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_suspSlowMoHook, kAddrSuspSolveSite, kSigSuspSolve, sizeof(kSigSuspSolve), &OnSuspensionSolveGainMid, "RaceCarChassis::solveSuspensionCore")) {
            tx.Commit();
            suspOk = true;
        }
    }

    bool forceFieldOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddInlineVerified(
                g_forceFieldComputeHook,
                kAddrForceFieldCompute,
                kAddrForceFieldComputeEnd,
                kSigForceFieldCompute,
                sizeof(kSigForceFieldCompute),
                reinterpret_cast<void*>(&hkForceFieldComputeForceAndMag),
                "ClientForceFieldEntity::computeForceAndMagnitude",
                true)) {
            tx.Commit();
            forceFieldOk = true;
        }
    }

    bool forceFieldVehPosOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrForceFieldApplyVehPosSite, kAddrForceFieldApplyBegin, kAddrForceFieldApplyEnd, "ClientForceFieldEntity::applyToEntity(VehCoM)", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_forceFieldVehPosHook, kAddrForceFieldApplyVehPosSite, kSigForceFieldVehPos, sizeof(kSigForceFieldVehPos), &OnForceFieldVehicleImpulsePosMid, "ClientForceFieldEntity::applyToEntity(VehCoM)")) {
            tx.Commit();
            forceFieldVehPosOk = true;
        }
    }

    bool projAttachSyncOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrProjAttachSyncSite, kAddrProjAttachSyncChunkBegin, kAddrProjAttachSyncChunkEnd, "Proj::syncAttachmentTransform", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_projAttachSyncHook, kAddrProjAttachSyncSite, kSigProjAttachSync, sizeof(kSigProjAttachSync), &OnProjAttachSyncTransformMid, "Proj::syncAttachmentTransform")) {
            tx.Commit();
            projAttachSyncOk = true;
        }
    }

    bool physModImpulseTfOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrPhysModImpulseTfSite, kAddrPhysModImpulseChunk1Begin, kAddrPhysModImpulseChunk1End, "ClientVehiclePhysicsModifierComponent::applyImpulse(Tf)", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_physModImpulseTfHook, kAddrPhysModImpulseTfSite, kSigPhysModImpulseTf, sizeof(kSigPhysModImpulseTf), &OnPhysModImpulseTransformMid, "ClientVehiclePhysicsModifierComponent::applyImpulse(Tf)")) {
            tx.Commit();
            physModImpulseTfOk = true;
        }
    }

    bool physModImpulseDivOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrPhysModImpulseDivSite, kAddrPhysModImpulseChunk4Begin, kAddrPhysModImpulseChunk4End, "ClientVehiclePhysicsModifierComponent::applyImpulse(DivGuard)", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_physModImpulseDivHook, kAddrPhysModImpulseDivSite, kSigPhysModImpulseDiv, sizeof(kSigPhysModImpulseDiv), &OnPhysModImpulseDivGuardMid, "ClientVehiclePhysicsModifierComponent::applyImpulse(DivGuard)")) {
            tx.Commit();
            physModImpulseDivOk = true;
        }
    }

    bool suspDamperClampOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrSuspDamperBlowoffSite, kAddrSuspSolveChunkStart, kAddrSuspSolveChunkEnd, "RaceCarChassis::solveSuspensionCore(damperClamp)", true) &&
        ru::mem::PatchBytesVerified(
            kAddrSuspDamperBlowoffSite,
            kSigSuspDamperBlowoff,
            kPatchSuspDamperClamp,
            sizeof(kSigSuspDamperBlowoff),
            "RaceCarChassis::solveSuspensionCore(damperClamp)")) {
        g_suspDamperClampPatched.store(true, std::memory_order_release);
        suspDamperClampOk = true;
    }

    bool contactDecayOk = false;
    bool shoveApplyOk   = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrContactDecaySite, kAddrContactDecayStart, kAddrContactDecayEnd, "RaceVehicleContactListener::decayPostStep", true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrShoveApplySite, kAddrShoveApplyChunkStart, kAddrShoveApplyChunkEnd, "RaceVehicle::applyPhysicsOutput(shoveScale)", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_contactDecayHook, kAddrContactDecaySite, kSigContactDecay, sizeof(kSigContactDecay), &OnContactDecayMid, "RaceVehicleContactListener::decayPostStep") &&
            tx.AddMidVerified(g_shoveApplyScaleHook, kAddrShoveApplySite, kSigShoveApplyScale, sizeof(kSigShoveApplyScale), &OnShoveApplyScaleMid, "RaceVehicle::applyPhysicsOutput(shoveScale)")) {
            tx.Commit();
            contactDecayOk = true;
            shoveApplyOk   = true;
        } else {
            tx.Rollback();
        }
    }

    bool weaponForceFieldDtOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrWeaponForceFieldDtSite, kAddrWeaponForceFieldBegin, kAddrWeaponForceFieldEnd, "ClientVehicleWeaponEntity::onCollision(dt)", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_weaponForceFieldDtHook, kAddrWeaponForceFieldDtSite, kSigWeaponForceFieldDt, sizeof(kSigWeaponForceFieldDt), &OnWeaponForceFieldDtMid, "ClientVehicleWeaponEntity::onCollision(dt)")) {
            tx.Commit();
            weaponForceFieldDtOk = true;
        }
    }

    bool debrisForceFieldDtOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrDebrisForceFieldDtSite, kAddrDebrisForceFieldBegin, kAddrDebrisForceFieldEnd, "DebrisCluster::applyForceField(dt)", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_debrisForceFieldDtHook, kAddrDebrisForceFieldDtSite, kSigDebrisForceFieldDt, sizeof(kSigDebrisForceFieldDt), &OnDebrisForceFieldDtMid, "DebrisCluster::applyForceField(dt)")) {
            tx.Commit();
            debrisForceFieldDtOk = true;
        }
    }

    bool applyHardKfOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrApplyHardKeyFrameBegin, kAddrApplyHardKeyFrameBegin, kAddrApplyHardKeyFrameEnd, "hkpKeyFrameUtility::applyHardKeyFrame", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_applyHardKeyFrameHook, kAddrApplyHardKeyFrameBegin, kSigApplyHardKeyFrame, sizeof(kSigApplyHardKeyFrame), &OnApplyHardKeyFrameMid, "hkpKeyFrameUtility::applyHardKeyFrame")) {
            tx.Commit();
            applyHardKfOk = true;
        }
    }

    bool wheelSpinOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrWheelSpinFixedSite, kAddrWheelSpinFixedStart, kAddrWheelSpinFixedEnd, "WheelNFS::integrateSpinFixed30Hz", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_wheelSpinSlowMoHook, kAddrWheelSpinFixedSite, kSigWheelSpinFixed, sizeof(kSigWheelSpinFixed), &OnWheelSpinFixed30HzMid, "WheelNFS::integrateSpinFixed30Hz")) {
            tx.Commit();
            wheelSpinOk = true;
        }
    }

    bool consumeNosOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrConsumeNosForceSite, kAddrConsumeNosStart, kAddrConsumeNosEnd, "ClientNOSComponent::consumeNos", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(g_consumeNosDtHook, kAddrConsumeNosForceSite, kSigConsumeNosForce, sizeof(kSigConsumeNosForce), &OnConsumeNosForceDtMid, "ClientNOSComponent::consumeNos")) {
            tx.Commit();
            consumeNosOk = true;
        }
    }

    uint32_t simpleUpdatersOk = 0u;
    for (size_t i = 0u; i < kSimpleUpdaterSlowMoCount; ++i) {
        const auto& spec = kSimpleUpdaterSlowMoSpecs[i];
        if (!ru::hooks::VerifyFunctionPdataContaining(spec.site, spec.pdataStart, spec.pdataEnd, spec.name, true)) {
            continue;
        }
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activePhysicsFixCalls, 200);
        if (tx.AddMidVerified(
                g_simpleUpdaterSlowMoHooks[i],
                spec.site,
                spec.sig,
                spec.sigLen,
                spec.callback,
                spec.name)) {
            tx.Commit();
            ++simpleUpdatersOk;
        }
    }

    if (!suspOk && !suspDamperClampOk && !forceFieldOk && !forceFieldVehPosOk && !projAttachSyncOk && !physModImpulseTfOk && !physModImpulseDivOk && !contactDecayOk && !shoveApplyOk && !weaponForceFieldDtOk && !debrisForceFieldDtOk && !applyHardKfOk && !wheelSpinOk && !consumeNosOk && simpleUpdatersOk == 0u) {
        g_physicsFixesInstalled.store(false, std::memory_order_release);
    }

    ru::log::Info(
        "VehicleInterpolation: slow-mo physics fixes installed (suspGain=%d, damperClamp=%d, forceField=%d, forceFieldCoM=%d, projAttach=%d, physModTf=%d, physModDiv=%d, contactDecay=%d, shoveScale=%d, wpnFfDt=%d, debrisFfDt=%d, hardKf=%d, wheelSpin=%d, nosDt=%d, simpleUpdaters=%u/%zu).",
        suspOk ? 1 : 0, suspDamperClampOk ? 1 : 0, forceFieldOk ? 1 : 0, forceFieldVehPosOk ? 1 : 0, projAttachSyncOk ? 1 : 0,
        physModImpulseTfOk ? 1 : 0, physModImpulseDivOk ? 1 : 0, contactDecayOk ? 1 : 0, shoveApplyOk ? 1 : 0,
        weaponForceFieldDtOk ? 1 : 0, debrisForceFieldDtOk ? 1 : 0, applyHardKfOk ? 1 : 0,
        wheelSpinOk ? 1 : 0, consumeNosOk ? 1 : 0,
        simpleUpdatersOk, kSimpleUpdaterSlowMoCount);
}

void ShutdownSlowMoPhysicsFixes() noexcept {
    if (!g_physicsFixesInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (g_suspDamperClampPatched.exchange(false, std::memory_order_acq_rel)) {
        static constexpr uint8_t kSigSuspDamperBlowoff[4] = { 0x41, 0x0F, 0x28, 0xF9 };
        static constexpr uint8_t kPatchSuspDamperClamp[4] = { 0x0F, 0x28, 0xF8, 0x90 };
        (void)ru::mem::PatchBytesVerified(
            kAddrSuspDamperBlowoffSite,
            kPatchSuspDamperClamp,
            kSigSuspDamperBlowoff,
            sizeof(kSigSuspDamperBlowoff),
            "RaceCarChassis::solveSuspensionCore(restoreDamper)");
    }
    if (*g_suspSlowMoHook) {
        (void)g_suspSlowMoHook->disable();
    }
    if (*g_forceFieldComputeHook) {
        (void)g_forceFieldComputeHook->disable();
    }
    if (*g_forceFieldVehPosHook) {
        (void)g_forceFieldVehPosHook->disable();
    }
    if (*g_projAttachSyncHook) {
        (void)g_projAttachSyncHook->disable();
    }
    if (*g_physModImpulseTfHook) {
        (void)g_physModImpulseTfHook->disable();
    }
    if (*g_physModImpulseDivHook) {
        (void)g_physModImpulseDivHook->disable();
    }
    if (*g_contactDecayHook) {
        (void)g_contactDecayHook->disable();
    }
    if (*g_shoveApplyScaleHook) {
        (void)g_shoveApplyScaleHook->disable();
    }
    if (*g_weaponForceFieldDtHook) {
        (void)g_weaponForceFieldDtHook->disable();
    }
    if (*g_debrisForceFieldDtHook) {
        (void)g_debrisForceFieldDtHook->disable();
    }
    if (*g_applyHardKeyFrameHook) {
        (void)g_applyHardKeyFrameHook->disable();
    }
    if (*g_wheelSpinSlowMoHook) {
        (void)g_wheelSpinSlowMoHook->disable();
    }
    if (*g_consumeNosDtHook) {
        (void)g_consumeNosDtHook->disable();
    }
    for (auto& hook : g_simpleUpdaterSlowMoHooks) {
        if (*hook) {
            (void)hook->disable();
        }
    }
    if (ru::hooks::DrainActiveCalls(g_activePhysicsFixCalls, 200)) {
        if (*g_suspSlowMoHook) {
            g_suspSlowMoHook->reset();
        }
        if (*g_forceFieldComputeHook) {
            g_forceFieldComputeHook->reset();
        }
        if (*g_forceFieldVehPosHook) {
            g_forceFieldVehPosHook->reset();
        }
        if (*g_projAttachSyncHook) {
            g_projAttachSyncHook->reset();
        }
        if (*g_physModImpulseTfHook) {
            g_physModImpulseTfHook->reset();
        }
        if (*g_physModImpulseDivHook) {
            g_physModImpulseDivHook->reset();
        }
        if (*g_contactDecayHook) {
            g_contactDecayHook->reset();
        }
        if (*g_shoveApplyScaleHook) {
            g_shoveApplyScaleHook->reset();
        }
        if (*g_weaponForceFieldDtHook) {
            g_weaponForceFieldDtHook->reset();
        }
        if (*g_debrisForceFieldDtHook) {
            g_debrisForceFieldDtHook->reset();
        }
        if (*g_applyHardKeyFrameHook) {
            g_applyHardKeyFrameHook->reset();
        }
        if (*g_wheelSpinSlowMoHook) {
            g_wheelSpinSlowMoHook->reset();
        }
        if (*g_consumeNosDtHook) {
            g_consumeNosDtHook->reset();
        }
        for (auto& hook : g_simpleUpdaterSlowMoHooks) {
            if (*hook) {
                hook->reset();
            }
        }
    } else {
        ru::log::Warn("VehicleInterpolation: %u physics fix hook call(s) still active at shutdown; leaking trampoline.",
                      g_activePhysicsFixCalls.load(std::memory_order_acquire));
    }
}

bool TryReadVehicleWorldTransformSeh(
    const ClientRaceVehicleComponentLayout* comp,
    float outXf[16]) noexcept {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(comp);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        static_assert(sizeof(fb::LinearTransform) == 64, "Unexpected LinearTransform size");
        float xf[16]{};
        std::memcpy(xf, reinterpret_cast<const void*>(addr + offsetof(ClientRaceVehicleComponentLayout, m_interpolatedTransform) + 0x20ULL), sizeof(xf));
        const float interpSq = xf[12] * xf[12] + xf[13] * xf[13] + xf[14] * xf[14];
        if (!(std::isfinite(xf[12]) && std::isfinite(xf[13]) && std::isfinite(xf[14]) && interpSq > 1e-6f)) {
            std::memcpy(xf, reinterpret_cast<const void*>(addr + offsetof(ClientRaceVehicleComponentLayout, m_raceVehicleTransformCache)), sizeof(xf));
            const float cacheSq = xf[12] * xf[12] + xf[13] * xf[13] + xf[14] * xf[14];
            if (!(std::isfinite(xf[12]) && std::isfinite(xf[13]) && std::isfinite(xf[14]) && cacheSq > 1e-6f)) {
                return false;
            }
        }
        std::memcpy(outXf, xf, sizeof(xf));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

bool IsVehicleInterpolationActive() {
    return g_vehicleInterpActive.load(std::memory_order_acquire);
}

size_t SnapshotActiveVehicleTransforms(
    const float origin[3],
    float maxDistanceMeters,
    ActiveVehicleSnapshot* outBuf,
    size_t maxCount) noexcept {
    if (!outBuf || maxCount == 0u || !origin ||
        !g_vehicleInterpActive.load(std::memory_order_acquire) ||
        !std::isfinite(origin[0]) || !std::isfinite(origin[1]) || !std::isfinite(origin[2])) {
        return 0u;
    }
    const float maxDistSq =
        (std::isfinite(maxDistanceMeters) && maxDistanceMeters > 0.0f)
            ? (maxDistanceMeters * maxDistanceMeters)
            : (250.0f * 250.0f);

    size_t count = 0u;
    g_vehicleExtra->ForEachConst([&](const ClientRaceVehicleComponentLayout* comp, const VehicleExtraState& extra) {
        if (count >= maxCount || !comp || !extra.hasValidHistory.load(std::memory_order_acquire)) {
            return;
        }
        float xf[16]{};
        if (!TryReadVehicleWorldTransformSeh(comp, xf)) {
            return;
        }
        const float dx = xf[12] - origin[0];
        const float dy = xf[13] - origin[1];
        const float dz = xf[14] - origin[2];
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (!std::isfinite(distSq) || distSq > maxDistSq) {
            return;
        }
        ActiveVehicleSnapshot& dst = outBuf[count++];
        dst.component    = comp;
        dst.isReplicated = extra.isReplicated;
        std::memcpy(dst.transform, xf, sizeof(dst.transform));
    });
    return count;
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

bool TryGetLiveVehicleInterpolatedBodyTransform(
    const void* clientRaceVehicleComponent,
    fb::LinearTransform& outTransform) noexcept {
    if (clientRaceVehicleComponent == nullptr || !g_vehicleInterpActive.load(std::memory_order_acquire)) {
        return false;
    }

    const auto* comp = static_cast<const ClientRaceVehicleComponentLayout*>(clientRaceVehicleComponent);
    bool copied = false;
    (void)g_vehicleExtra->WithFoundConst(comp, [&](const VehicleExtraState& extra) {
        if (!extra.hasValidHistory.load(std::memory_order_acquire)) {
            return;
        }
        fb::LinearTransform bodyT(fb::LinearTransform::Identity);
        if (SafeReadLinearTransformSeh(
                reinterpret_cast<uintptr_t>(comp) +
                    offsetof(ClientRaceVehicleComponentLayout, m_interpolatedBodyTransform),
                bodyT) &&
            fb::IsFiniteLinearTransform(bodyT)) {
            outTransform = bodyT;
            copied = true;
        }
    });
    return copied;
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
    ru::mem::PatchVtableSlotVerified(
        0x141542188ULL,
        kExpectedPredWorldTransform,
        reinterpret_cast<void*>(kPatchedPredWorldTransform),
        nullptr,
        "ClientRaceVehicleComponentPrediction::worldTransform");

    // 5. Patch ClientRaceVehicleComponentReplication (0x14153FFC0) for non-local AI/MP/Traffic chassis
    //    interpolation: vt[3] (worldTransform), vt[5] (postPhysicsUpdateRequired), and vt[6]
    //    (componentFrameInterpolationUpdateRequired), and verify Component::ownerTransformChanged.
    if (ru::hooks::VerifyPrologueBytes(
            kAddrComponentOwnerTransformChanged,
            kSigComponentOwnerTransformChanged,
            sizeof(kSigComponentOwnerTransformChanged),
            "Component::ownerTransformChanged")) {
        g_ownerTransformChangedFn.store(
            reinterpret_cast<OwnerTransformChangedFn>(kAddrComponentOwnerTransformChanged),
            std::memory_order_release);
    } else {
        ru::log::Warn("VehicleInterpolation: Component::ownerTransformChanged (0x%llX) byte signature mismatch.",
                      static_cast<unsigned long long>(kAddrComponentOwnerTransformChanged));
    }

    bool repPatched = false;
    if (ru::mem::IsMemoryReadable(kAddrRepSlotWorldTransform, sizeof(uintptr_t)) &&
        ru::mem::IsMemoryReadable(kAddrRepSlotPostPhysReq, sizeof(uintptr_t)) &&
        ru::mem::IsMemoryReadable(kAddrRepSlotFrameInterpReq, sizeof(uintptr_t)) &&
        *reinterpret_cast<const uintptr_t*>(kAddrRepSlotWorldTransform) == kExpectedRepWorldTransform &&
        *reinterpret_cast<const uintptr_t*>(kAddrRepSlotPostPhysReq) == kExpectedReturnFalse &&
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
                kAddrRepSlotPostPhysReq,
                reinterpret_cast<void*>(&hkReplicationPostPhysicsUpdateRequired),
                nullptr,
                "ClientRaceVehicleComponentReplication::postPhysicsReq") ||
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

    // 6. Slow-mo & sub-dt physics fixes (active under Photo Mode slow-mo TimeScale down to 0.05
    //    and vanilla crash slow-mo; bit-exact at normal 30 Hz TimeScale == 1.0).
    InstallSlowMoPhysicsFixes();
}

void ShutdownVehicleInterpolation() noexcept {
    ShutdownSlowMoPhysicsFixes();
}

} // namespace ru::interp
