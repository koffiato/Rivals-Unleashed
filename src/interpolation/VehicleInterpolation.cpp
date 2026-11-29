// SPDX-License-Identifier: MIT
#include "interpolation/VehicleInterpolation.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "MinHook.h"
#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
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
    ClientRaceVehicleComponentLayout*, void* deinitInfo, void* arg3, void* arg4);
using DeletingDtorFn = void*(__fastcall*)(
    ClientRaceVehicleComponentLayout*, uintptr_t flags);
using PostPhysicsFn = void(__fastcall*)(
    ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&);
using FrameInterpFn = void(__fastcall*)(
    ClientRaceVehicleComponentLayout*, const fb::EntityUpdateInfo&);

CtorFn g_origCtor                 = nullptr;
OnDeinitFn g_origOnDeinit         = nullptr;
DeletingDtorFn g_origDeletingDtor = nullptr;
PostPhysicsFn g_origPostPhysics   = nullptr;
FrameInterpFn g_origFrameInterp   = nullptr;

ru::SideTable<ClientRaceVehicleComponentLayout, VehicleExtraState> g_vehicleExtra;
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

    ClientRaceVehicleComponentLayout* ret = g_origCtor(self, creationInfo, componentData);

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

    VehicleExtraState& extra = g_vehicleExtra.GetOrCreate(self);
    extra.hasValidHistory.store(false, std::memory_order_release);

    return ret;
}

void __fastcall hkOnDeinit(
    ClientRaceVehicleComponentLayout* self,
    void* deinitInfo,
    void* arg3,
    void* arg4) {
    if (VehicleExtraState* extra = g_vehicleExtra.Find(self)) {
        extra->hasValidHistory.store(false, std::memory_order_release);
    }
    if (g_origOnDeinit != nullptr) {
        g_origOnDeinit(self, deinitInfo, arg3, arg4);
    }
}

void* __fastcall hkDeletingDtor(
    ClientRaceVehicleComponentLayout* self,
    uintptr_t flags) {
    if (VehicleExtraState* extra = g_vehicleExtra.Find(self)) {
        extra->hasValidHistory.store(false, std::memory_order_release);
    }
    void* ret = (g_origDeletingDtor != nullptr) ? g_origDeletingDtor(self, flags) : nullptr;
    g_vehicleExtra.Erase(self);
    return ret;
}

void __fastcall hkOnPostPhysicsUpdateSync(
    ClientRaceVehicleComponentLayout* self,
    const fb::EntityUpdateInfo& updateInfo) {
    ru::engine::NotifyGameplaySimTick();
    g_origPostPhysics(self, updateInfo);

    VehicleExtraState& extra = g_vehicleExtra.GetOrCreate(self);

    const fb::Vec3 newChassisPos = self->m_raceVehicleTransformCache.trans;
    const fb::Quat newChassisRot(self->m_raceVehicleTransformCache);

    const fb::LinearTransform rawBodyT = self->m_raceVehicleBodyTransform.get();
    const fb::Vec3 newBodyPos = rawBodyT.trans;
    const fb::Quat newBodyRot(rawBodyT);

    const float newRpm = (self->m_vehiclePhysics != nullptr) ? self->m_vehiclePhysics->rpm() : 0.0f;

    const bool snapNow = !extra.hasValidHistory.load(std::memory_order_acquire) ||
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

    ApplyVehicleComponentInterpolation(self, updateInfo.interpolationFactor, snapNow);
}

void __fastcall hkOnFrameInterpolationUpdate(
    ClientRaceVehicleComponentLayout* self,
    const fb::EntityUpdateInfo& updateInfo) {
    RecordRenderFrameDeltaOncePerFrame(updateInfo.deltaTime);

    g_origFrameInterp(self, updateInfo);

    const VehicleExtraState* extra = g_vehicleExtra.Find(self);
    if (extra != nullptr && extra->hasValidHistory.load(std::memory_order_acquire)) {
        ApplyVehicleComponentInterpolation(self, updateInfo.interpolationFactor, false);
    }
}

bool InstallMinHook(uintptr_t targetAddr, void* detour, void** outOrig, const char* label) {
    void* target = reinterpret_cast<void*>(targetAddr);
    const MH_STATUS createSt = MH_CreateHook(target, detour, outOrig);
    if (createSt != MH_OK) {
        ru::log::Error("VehicleInterpolation: MH_CreateHook failed for %s @ 0x%llX (status=%d)",
                       label, static_cast<unsigned long long>(targetAddr), static_cast<int>(createSt));
        return false;
    }
    const MH_STATUS enableSt = MH_EnableHook(target);
    if (enableSt != MH_OK) {
        ru::log::Error("VehicleInterpolation: MH_EnableHook failed for %s @ 0x%llX (status=%d)",
                       label, static_cast<unsigned long long>(targetAddr), static_cast<int>(enableSt));
        return false;
    }
    return true;
}

} // namespace

bool IsVehicleInterpolationActive() {
    return g_vehicleInterpActive.load(std::memory_order_acquire);
}

bool TryGetVehicleInterpolatedBodyTransform(
    const void* clientRaceVehicleComponent,
    fb::LinearTransform& outTransform) {
    if (clientRaceVehicleComponent == nullptr || !g_vehicleInterpActive.load(std::memory_order_relaxed)) {
        return false;
    }

    const auto* comp = static_cast<const ClientRaceVehicleComponentLayout*>(clientRaceVehicleComponent);
    const VehicleExtraState* extra = g_vehicleExtra.Find(comp);
    if (extra != nullptr && extra->hasValidHistory.load(std::memory_order_acquire)) {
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

    if (!ru::mem::PatchBytesVerified(
            0x141FA9D82,
            kExpectedSize,
            kExpandedSize,
            sizeof(kExpandedSize),
            "ClientRaceVehicleComponent::TypeInfo::totalSize") ||
        !ru::mem::PatchBytesVerified(
            0x14081CD5A,
            kExpectedSize,
            kExpandedSize,
            sizeof(kExpandedSize),
            "ClientRaceVehicleComponent::creatorAllocSize")) {
        ru::log::Error("VehicleInterpolation: aborting hook setup because size expansion failed verification.");
        return;
    }

    // 2. Hook ctor, onPostPhysicsUpdateSync, and onFrameInterpolationUpdate.
    const bool hooksOk =
        InstallMinHook(0x1408184B0, reinterpret_cast<void*>(&hkCtor),
                       reinterpret_cast<void**>(&g_origCtor),
                       "ClientRaceVehicleComponent::ctor") &&
        InstallMinHook(0x140822400, reinterpret_cast<void*>(&hkOnPostPhysicsUpdateSync),
                       reinterpret_cast<void**>(&g_origPostPhysics),
                       "ClientRaceVehicleComponent::onPostPhysicsUpdateSync") &&
        InstallMinHook(0x1408202E0, reinterpret_cast<void*>(&hkOnFrameInterpolationUpdate),
                       reinterpret_cast<void**>(&g_origFrameInterp),
                       "ClientRaceVehicleComponent::onFrameInterpolationUpdate");

    if (!hooksOk) {
        ru::log::Error("VehicleInterpolation: one or more ClientRaceVehicleComponent hooks failed.");
        return;
    }

    // 3. Patch ClientRaceVehicleComponent primary vtable (0x1415404A0):
    //    slot[7] @ 0x1415404D8 = 0x140820280 (onDeinit)     -> reset hasValidHistory = false
    //    slot[8] @ 0x1415404E0 = 0x14081AB40 (deletingDtor) -> Erase(self) after o_dtor returns
    constexpr uintptr_t kAddrVehicleSlotOnDeinit = 0x1415404D8ULL;
    constexpr uintptr_t kAddrVehicleSlotDtor     = 0x1415404E0ULL;
    constexpr uintptr_t kExpectedVehicleOnDeinit = 0x140820280ULL;
    constexpr uintptr_t kExpectedVehicleDtor     = 0x14081AB40ULL;

    if (ru::mem::IsMemoryReadable(kAddrVehicleSlotOnDeinit, 2 * sizeof(uintptr_t)) &&
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotOnDeinit) == kExpectedVehicleOnDeinit &&
        *reinterpret_cast<const uintptr_t*>(kAddrVehicleSlotDtor) == kExpectedVehicleDtor) {
        ru::mem::PatchVtableSlot(
            kAddrVehicleSlotOnDeinit,
            reinterpret_cast<void*>(&hkOnDeinit),
            reinterpret_cast<void**>(&g_origOnDeinit));
        ru::mem::PatchVtableSlot(
            kAddrVehicleSlotDtor,
            reinterpret_cast<void*>(&hkDeletingDtor),
            reinterpret_cast<void**>(&g_origDeletingDtor));
    } else {
        ru::log::Warn("VehicleInterpolation: ClientRaceVehicleComponent vtable slots @ 0x1415404D8..0x1415404E0 did not match expected values.");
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
