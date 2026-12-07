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

struct alignas(16) TransformHistory {
    fb::Quat m_prevOrientation{};
    fb::Quat m_currentOrientation{};
    fb::Vec3 m_prevPosition{};
    fb::Vec3 m_currentPosition{};
};
static_assert(sizeof(TransformHistory) == 0x40, "Wrong TransformHistory size!");

struct VehicleExtraState {
    std::atomic<bool> hasValidHistory{false};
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

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_ctorHook{};
std::atomic<OnDeinitFn>          g_origOnDeinit{nullptr};
std::atomic<DeletingDtorFn>      g_origDeletingDtor{nullptr};
ru::NoDestruct<SafetyHookInline> g_postPhysicsHook{};
ru::NoDestruct<SafetyHookInline> g_frameInterpHook{};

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
    bool forceWrite) {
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
    interpBodyT.trans.simdValue.m128_u32[3] =
        self->m_raceVehicleBodyTransform.get().trans.simdValue.m128_u32[3];
    self->m_interpolatedBodyTransform = interpBodyT;
}

ClientRaceVehicleComponentLayout* __fastcall hkCtor(
    ClientRaceVehicleComponentLayout* self,
    void* creationInfo,
    const void* componentData) {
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
    });

    return ret;
}

void __fastcall hkOnDeinit(ClientRaceVehicleComponentLayout* self) {
    g_vehicleExtra->WithFoundMut(self, [](VehicleExtraState& extra) {
        extra.hasValidHistory.store(false, std::memory_order_release);
    });
    if (const OnDeinitFn orig = g_origOnDeinit.load(std::memory_order_acquire)) {
        orig(self);
    }
}

void* __fastcall hkDeletingDtor(
    ClientRaceVehicleComponentLayout* self,
    uintptr_t flags) {
    g_vehicleExtra->WithFoundMut(self, [](VehicleExtraState& extra) {
        extra.hasValidHistory.store(false, std::memory_order_release);
    });
    const DeletingDtorFn orig = g_origDeletingDtor.load(std::memory_order_acquire);
    void* ret = (orig != nullptr) ? orig(self, flags) : nullptr;
    g_vehicleExtra->Erase(self);
    return ret;
}

template <size_t SubOffset>
void* __fastcall hkSubDeletingDtor(void* subSelf, uintptr_t flags) {
    if (subSelf == nullptr) {
        return nullptr;
    }
    auto* primarySelf = reinterpret_cast<ClientRaceVehicleComponentLayout*>(
        reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
    g_vehicleExtra->WithFoundMut(primarySelf, [](VehicleExtraState& extra) {
        extra.hasValidHistory.store(false, std::memory_order_release);
    });
    const DeletingDtorFn orig = g_origDeletingDtor.load(std::memory_order_acquire);
    void* ret = (orig != nullptr) ? orig(primarySelf, flags) : nullptr;
    g_vehicleExtra->Erase(primarySelf);
    return ret;
}

void __fastcall hkOnPostPhysicsUpdateSync(
    ClientRaceVehicleComponentLayout* self,
    const fb::EntityUpdateInfo& updateInfo) {
    ru::engine::NotifyGameplaySimTick();
    if (*g_postPhysicsHook) {
        g_postPhysicsHook->call<void, ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&>(self, updateInfo);
    }

    const fb::Vec3 newChassisPos = self->m_raceVehicleTransformCache.trans;
    const fb::Quat newChassisRot(self->m_raceVehicleTransformCache);

    const fb::LinearTransform rawBodyT = self->m_raceVehicleBodyTransform.get();
    const fb::Vec3 newBodyPos = rawBodyT.trans;
    const fb::Quat newBodyRot(rawBodyT);

    const float newRpm = (self->m_vehiclePhysics != nullptr) ? self->m_vehiclePhysics->rpm() : 0.0f;

    if (!IsFiniteVec3(newChassisPos) || !IsFiniteQuat(newChassisRot) ||
        !IsFiniteVec3(newBodyPos) || !IsFiniteQuat(newBodyRot) || !std::isfinite(newRpm)) {
        return;
    }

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
    });

    ApplyVehicleComponentInterpolation(self, updateInfo.interpolationFactor, snapNow);
}

void __fastcall hkOnFrameInterpolationUpdate(
    ClientRaceVehicleComponentLayout* self,
    const fb::EntityUpdateInfo& updateInfo) {
    RecordRenderFrameDeltaOncePerFrame(updateInfo.deltaTime);

    if (*g_frameInterpHook) {
        g_frameInterpHook->call<void, ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&>(self, updateInfo);
    }

    bool hasValid = false;
    (void)g_vehicleExtra->WithFoundConst(self, [&](const VehicleExtraState& extra) {
        hasValid = extra.hasValidHistory.load(std::memory_order_acquire);
    });
    if (hasValid) {
        ApplyVehicleComponentInterpolation(self, updateInfo.interpolationFactor, false);
    }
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
    if (!ru::Config::Get().enableVehicleAndCamera) {
        ru::log::Info("VehicleInterpolation: skipped (EnableVehicleAndCamera=false).");
        return;
    }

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

    // 2. Hook ctor, onPostPhysicsUpdateSync, and onFrameInterpolationUpdate atomically.
    ru::hooks::HookTransaction tx;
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
            true)) {
        ru::mem::PatchBytes(0x14081CD5A, kExpectedSize, sizeof(kExpectedSize));
        ru::mem::PatchBytes(0x141FA9D82, kExpectedSize, sizeof(kExpectedSize));
        ru::log::Error("VehicleInterpolation: one or more ClientRaceVehicleComponent hooks failed; rolled back.");
        return;
    }
    tx.Commit();

    // 3. Patch ClientRaceVehicleComponent primary vtable (0x1415404A0) and secondary MI deleting-dtor thunks:
    //    slot[7] @ 0x1415404D8 = 0x140820280 (onDeinit)          -> reset hasValidHistory = false
    //    slot[8] @ 0x1415404E0 = 0x14081AB40 (deletingDtor)      -> Erase(self) after o_dtor returns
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

    if (ru::mem::IsMemoryReadable(kAddrVehicleSlotOnDeinit, 2 * sizeof(uintptr_t)) &&
        ru::mem::IsMemoryReadable(kAddrVehicleSlotSub70, sizeof(uintptr_t)) &&
        ru::mem::IsMemoryReadable(kAddrVehicleSlotSub2F0, sizeof(uintptr_t)) &&
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotOnDeinit) == kExpectedVehicleOnDeinit &&
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotDtor) == kExpectedVehicleDtor &&
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotSub70) == kExpectedVehicleSub70 &&
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotSub2F0) == kExpectedVehicleSub2F0) {
        void* origDeinit = reinterpret_cast<void*>(kExpectedVehicleOnDeinit);
        void* origDtor   = reinterpret_cast<void*>(kExpectedVehicleDtor);
        g_origOnDeinit.store(reinterpret_cast<OnDeinitFn>(origDeinit), std::memory_order_release);
        g_origDeletingDtor.store(reinterpret_cast<DeletingDtorFn>(origDtor), std::memory_order_release);

        ru::hooks::HookTransaction vtTx;
        if (!vtTx.AddVtablePatch(kAddrVehicleSlotOnDeinit, reinterpret_cast<void*>(&hkOnDeinit), &origDeinit, "ClientRaceVehicleComponent::onDeinit") ||
            !vtTx.AddVtablePatch(kAddrVehicleSlotDtor, reinterpret_cast<void*>(&hkDeletingDtor), &origDtor, "ClientRaceVehicleComponent::dtor") ||
            !vtTx.AddVtablePatch(kAddrVehicleSlotSub70, reinterpret_cast<void*>(&hkSubDeletingDtor<0x70>), nullptr, "ClientRaceVehicleComponent::sub70_dtor") ||
            !vtTx.AddVtablePatch(kAddrVehicleSlotSub2F0, reinterpret_cast<void*>(&hkSubDeletingDtor<0x2F0>), nullptr, "ClientRaceVehicleComponent::sub2F0_dtor")) {
            vtTx.Rollback();
            g_origOnDeinit.store(nullptr, std::memory_order_release);
            g_origDeletingDtor.store(nullptr, std::memory_order_release);
            ru::log::Warn("VehicleInterpolation: partial vtable slot patch failure; rolled back slots.");
        } else {
            vtTx.Commit();
            g_origOnDeinit.store(reinterpret_cast<OnDeinitFn>(origDeinit), std::memory_order_release);
            g_origDeletingDtor.store(reinterpret_cast<DeletingDtorFn>(origDtor), std::memory_order_release);
        }
    } else {
        ru::log::Warn("VehicleInterpolation: ClientRaceVehicleComponent primary/MI vtable slots did not match expected values.");
    }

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

    g_vehicleInterpActive.store(true, std::memory_order_release);
    ru::log::Info("VehicleInterpolation: applied prediction worldTransform + teleport-safe chassis/body/RPM interpolation.");
}

} // namespace ru::interp
