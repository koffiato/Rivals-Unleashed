// SPDX-License-Identifier: MIT
#include "interpolation/DriverAndAero.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"
#include "interpolation/VehicleInterpolation.h"

namespace ru::interp {

namespace {

constexpr uintptr_t kFnReturnFalse = 0x14030A0B0ULL;
constexpr uintptr_t kFnReturnTrue  = 0x140759840ULL;
constexpr uintptr_t kFnNoopStub    = 0x140169F90ULL;

constexpr uintptr_t kAddrDriverSlotReqFI          = 0x14154E4B8ULL;
constexpr uintptr_t kAddrDriverSlotOnFI           = 0x14154E540ULL;
constexpr uintptr_t kAddrRegPostSimPass           = 0x14087BC3AULL;
constexpr uintptr_t kAddrRegPostFramePass         = 0x14087BC91ULL;
constexpr uintptr_t kAddrChkPreAnimPass           = 0x14087C3E8ULL;
constexpr uintptr_t kAddrChkPostAnimPass          = 0x14087C429ULL;
constexpr uintptr_t kAddrDriverPostFrameSpawnCall = 0x14086CA6BULL;

constexpr uint8_t kExpectedPostSimPass            = 0x01;
constexpr uint8_t kPatchedPreAnimPass             = 0x06;
constexpr uint8_t kExpectedPostFramePass          = 0x02;
constexpr uint8_t kPatchedPostAnimPass            = 0x08;
constexpr uint8_t kExpectedPostFrameSpawnCall[5]  = { 0xE8, 0xB0, 0xBA, 0xFF, 0xFF };
constexpr uint8_t kNop5[5]                        = { 0x90, 0x90, 0x90, 0x90, 0x90 };

constexpr uintptr_t kAddrAnimSlotOnDeinit         = 0x14154E658ULL;
constexpr uintptr_t kAddrAnimSlotDtor             = 0x14154E660ULL;
constexpr uintptr_t kAddrAnimSlotReqFI            = 0x14154E718ULL;
constexpr uintptr_t kAddrAnimSlotPostPhys         = 0x14154E780ULL;
constexpr uintptr_t kAddrAnimSlotOnFI             = 0x14154E7A0ULL;

constexpr uintptr_t kExpectedAnimOnDeinit         = 0x1407DB280ULL;
constexpr uintptr_t kExpectedAnimDtor             = 0x1407D4B80ULL;
constexpr uintptr_t kExpectedAnimPostPhys         = 0x14086CBA0ULL;

std::atomic<uint32_t> g_activeDriverAeroCalls{0u};
std::atomic<bool>     g_animatedDriverPatched{false};

// ============================================================================
// 1. ClientAnimatedDriverComponent (Driver Skeleton Sync & Pose Passes)
// ============================================================================

void __fastcall hkAnimatedDriverOnFrameInterpolationUpdate(
    void* self,
    const fb::EntityUpdateInfo& /*updateInfo*/) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDriverAeroCalls);
    if (self == nullptr) {
        return;
    }

    auto* base = static_cast<uint8_t*>(self);

    // Match ClientAnimatedDriverComponent::postPhysicsSync (0x14086CA90) <= 250.0 (15.8 m) camera
    // distance cull: postPhysicsSync owns spawning/despawning the driver weak-ref at +0x238.
    auto* const* driverWeakSlot = *reinterpret_cast<void* const* const*>(base + 0x238);
    if (driverWeakSlot == nullptr || *driverWeakSlot == nullptr) {
        return;
    }

    auto* raceVehicle = *reinterpret_cast<fb::IRaceVehicle* const*>(base + 0x248);
    if (raceVehicle != nullptr) {
        // AnimatedDriver::updateVehicleRuntimeParameters (0x140872630) updates interpolated driver
        // and wheel transforms (+0x50..+0x18F) but also clears 1-tick shift/event edge flags (+0x19C),
        // overwrites prevGear (+0x250), decrements the tick countdown (+0x20C), and clears +0x210.
        // Preserve those 30 Hz sim-tick state fields so VFI frames never wipe shift animations.
        const uint8_t savedFlags19C     = *reinterpret_cast<const uint8_t*>(base + 0x19C);
        const int32_t savedCountdown20C = *reinterpret_cast<const int32_t*>(base + 0x20C);
        const uint8_t savedEvent210     = *reinterpret_cast<const uint8_t*>(base + 0x210);
        const int32_t savedPrevGear250  = *reinterpret_cast<const int32_t*>(base + 0x250);

        auto updateVehicleRuntimeParameters = reinterpret_cast<void(__fastcall*)(void*)>(0x140872630);
        updateVehicleRuntimeParameters(self);

        *reinterpret_cast<uint8_t*>(base + 0x19C) = savedFlags19C;
        *reinterpret_cast<int32_t*>(base + 0x20C) = savedCountdown20C;
        *reinterpret_cast<uint8_t*>(base + 0x210) = savedEvent210;
        *reinterpret_cast<int32_t*>(base + 0x250) = savedPrevGear250;
    }
}

void ApplyAnimatedDriverPatches() {
    if (g_animatedDriverPatched.load(std::memory_order_acquire)) {
        return;
    }

    // Verified vtable slots & updater registration bytes for ClientAnimatedDriverComponent
    // (.pdata: 0x14087BBD0..0x14087BCE3 ctor, 0x14087C3B0..0x14087C452 updater check).
    constexpr uintptr_t kAddrDriverPostFrameStart   = 0x14086C9D0ULL;
    constexpr uintptr_t kAddrDriverPostFrameEnd     = 0x14086CA8AULL;
    constexpr uintptr_t kAddrDriverPostPhysStart    = 0x14086CA90ULL;
    constexpr uintptr_t kAddrDriverPostPhysEnd      = 0x14086CB99ULL;
    constexpr uintptr_t kAddrDriverPostFrameCheck   = 0x14086CA5EULL;

    static constexpr uint8_t kSigRegPostSim[8]   = { 0x44, 0x8D, 0x42, 0x01, 0x48, 0x8B, 0xC8, 0xE8 };
    static constexpr uint8_t kSigRegPostFrame[8] = { 0x44, 0x8D, 0x42, 0x02, 0x48, 0x8B, 0xC8, 0xE8 };
    static constexpr uint8_t kSigChkPreAnim[8]   = { 0x83, 0xF8, 0x01, 0x75, 0x3C, 0x48, 0x83, 0xBB };
    static constexpr uint8_t kSigChkPostAnim[8]  = { 0x83, 0xF8, 0x02, 0x75, 0x08, 0x48, 0x8B, 0xCB };
    static constexpr uint8_t kSigPostFrameSpawn[28] = {
        0x48, 0x83, 0xBB, 0x30, 0x02, 0x00, 0x00, 0x00,
        0x74, 0x12,
        0x48, 0x8B, 0xCB,
        0xE8, 0xB0, 0xBA, 0xFF, 0xFF,
        0x33, 0xD2,
        0x48, 0x8B, 0xCB,
        0xE8, 0x66, 0x20, 0xB4, 0xFF,
    };

    if (!ru::hooks::VerifyFunctionPdata(0x14087BBD0ULL, 0x14087BCE3ULL, "DriverAndAero::DriverCtor", true) ||
        !ru::hooks::VerifyFunctionPdata(0x14087C3B0ULL, 0x14087C452ULL, "DriverAndAero::DriverUpdater", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrDriverPostFrameStart, kAddrDriverPostFrameEnd, "DriverAndAero::DriverPostFrame", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrDriverPostPhysStart, kAddrDriverPostPhysEnd, "DriverAndAero::DriverPostPhys", true) ||
        !ru::hooks::VerifyPrologueBytes(0x14087BC37ULL, kSigRegPostSim, sizeof(kSigRegPostSim), "DriverCtor::postSim") ||
        !ru::hooks::VerifyPrologueBytes(0x14087BC8EULL, kSigRegPostFrame, sizeof(kSigRegPostFrame), "DriverCtor::postFrame") ||
        !ru::hooks::VerifyPrologueBytes(0x14087C3E6ULL, kSigChkPreAnim, sizeof(kSigChkPreAnim), "DriverUpdater::preAnim") ||
        !ru::hooks::VerifyPrologueBytes(0x14087C427ULL, kSigChkPostAnim, sizeof(kSigChkPostAnim), "DriverUpdater::postAnim") ||
        !ru::hooks::VerifyPrologueBytes(kAddrDriverPostFrameCheck, kSigPostFrameSpawn, sizeof(kSigPostFrameSpawn), "DriverPostFrame::spawnCall")) {
        ru::log::Warn("DriverAndAero: driver animation .pdata or signature verification failed; skipping.");
        return;
    }

    if (!ru::mem::IsMemoryReadable(kAddrDriverSlotReqFI, sizeof(uintptr_t)) ||
        !ru::mem::IsMemoryReadable(kAddrDriverSlotOnFI, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kAddrDriverSlotReqFI) != kFnReturnFalse ||
        *reinterpret_cast<const uintptr_t*>(kAddrDriverSlotOnFI) != kFnNoopStub) {
        ru::log::Warn("DriverAndAero: ClientAnimatedDriverComponent vtable slots failed verification; skipping.");
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeDriverAeroCalls, 200);
    if (!tx.AddVtablePatch(
            kAddrDriverSlotReqFI,
            reinterpret_cast<void*>(kFnReturnTrue),
            nullptr,
            "ClientAnimatedDriverComponent::componentFrameInterpolationUpdateRequired") ||
        !tx.AddVtablePatch(
            kAddrDriverSlotOnFI,
            reinterpret_cast<void*>(&hkAnimatedDriverOnFrameInterpolationUpdate),
            nullptr,
            "ClientAnimatedDriverComponent::onFrameInterpolationUpdate") ||
        !tx.AddBytePatchVerified(
            kAddrRegPostSimPass,
            &kExpectedPostSimPass,
            &kPatchedPreAnimPass,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponent::s_postSimUpdater(PreAnimation)") ||
        !tx.AddBytePatchVerified(
            kAddrRegPostFramePass,
            &kExpectedPostFramePass,
            &kPatchedPostAnimPass,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponent::s_postFrameUpdater(PostAnimation)") ||
        !tx.AddBytePatchVerified(
            kAddrChkPreAnimPass,
            &kExpectedPostSimPass,
            &kPatchedPreAnimPass,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponentUpdater::checkPreAnimation") ||
        !tx.AddBytePatchVerified(
            kAddrChkPostAnimPass,
            &kExpectedPostFramePass,
            &kPatchedPostAnimPass,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponentUpdater::checkPostAnimation") ||
        !tx.AddBytePatchVerified(
            kAddrDriverPostFrameSpawnCall,
            kExpectedPostFrameSpawnCall,
            kNop5,
            sizeof(kNop5),
            "ClientAnimatedDriverComponent::postFrameUpdate(deferSpawnToPostPhysicsSync)")) {
        ru::log::Warn("DriverAndAero: failed to patch driver animation passes; rolled back.");
        return;
    }
    tx.Commit();
    g_animatedDriverPatched.store(true, std::memory_order_release);

    ru::log::Info(
        "DriverAndAero: applied ClientAnimatedDriverComponent PreAnimation/PostAnimation & deferred-spawn fixes.");
}

// ============================================================================
// 2. ClientAnimationComponent (Active Aero / Spoilers / Airbrakes)
//    Native size 0x2E8 preserved — zero binary allocation size patching!
// ============================================================================

struct ClientAnimationComponentLayout {
    void** __vftable;                                                                  // 0x000
    char m_gap008[8];                                                                  // 0x008
    fb::AnimationComponentData* m_data;                                                // 0x010
    char m_gap018[360];                                                                // 0x018
    void* m_vehicleComponent;                                                          // 0x180
    fb::ProxyPropertyWriter<float> m_highSpeedWingMovementProperty;                    // 0x188
    fb::ProxyPropertyWriter<float> m_highSpeedWingMovementSimpleProperty;              // 0x1B0
    fb::ProxyPropertyWriter<float> m_airbrakeMovementProperty;                         // 0x1D8
    fb::ProxyPropertyWriter<float> m_airbrakeMovementSimpleProperty;                   // 0x200
    fb::ProxyPropertyWriter<float> m_airbrakeSimplePlusHighSpeedSimpleProperty;        // 0x228
    fb::ProxyPropertyWriter<float> m_airbrakeSimplePlusHighSpeedProperty;              // 0x250
    fb::ProxyPropertyWriter<float> m_airbrakePlusHighSpeedSimpleProperty;              // 0x278
    fb::ProxyPropertyWriter<float> m_airbrakePlusHighSpeedProperty;                    // 0x2A0
    float m_highSpeedWingMovement;                                                     // 0x2C8
    float m_highSpeedWingMovementSimple;                                               // 0x2CC
    float m_airbrakeMovement;                                                          // 0x2D0
    float m_airbrakeMovementSimple;                                                    // 0x2D4
    float m_airbrakeSimplePlusHighSpeedSimple;                                         // 0x2D8
    float m_airbrakeSimplePlusHighSpeed;                                               // 0x2DC
    float m_airbrakePlusHighSpeedSimple;                                               // 0x2E0
    float m_airbrakePlusHighSpeed;                                                     // 0x2E4
};
static_assert(sizeof(ClientAnimationComponentLayout) == 0x2E8,
              "ClientAnimationComponentLayout must match native 0x2E8 size!");
static_assert(offsetof(ClientAnimationComponentLayout, m_data) == 0x010,
              "Wrong ClientAnimationComponent::m_data offset!");
static_assert(offsetof(ClientAnimationComponentLayout, m_vehicleComponent) == 0x180,
              "Wrong ClientAnimationComponent::m_vehicleComponent offset!");
static_assert(offsetof(ClientAnimationComponentLayout, m_highSpeedWingMovement) == 0x2C8,
              "Wrong ClientAnimationComponent::m_highSpeedWingMovement offset!");

struct AeroHistoryState {
    float highSpeedWingMovementPrev             = 0.0f;
    float highSpeedWingMovementSimplePrev       = 0.0f;
    float airbrakeMovementPrev                  = 0.0f;
    float airbrakeMovementSimplePrev            = 0.0f;
    float airbrakeSimplePlusHighSpeedSimplePrev = 0.0f;
    float airbrakeSimplePlusHighSpeedPrev       = 0.0f;
    float airbrakePlusHighSpeedSimplePrev       = 0.0f;
    float airbrakePlusHighSpeedPrev             = 0.0f;
    bool initialized                            = false;
};

using AnimOnDeinitFn     = void(__fastcall*)(ClientAnimationComponentLayout* self);
using AnimDeletingDtorFn = void*(__fastcall*)(ClientAnimationComponentLayout* self, uintptr_t flags);

std::atomic<AnimOnDeinitFn>     g_origAnimOnDeinit{nullptr};
std::atomic<AnimDeletingDtorFn> g_origAnimDtor{nullptr};

ru::NoDestruct<ru::SideTable<ClientAnimationComponentLayout, AeroHistoryState>> g_aeroStates{};
static_assert(std::is_trivially_destructible_v<decltype(g_aeroStates)>);

constexpr size_t kMaxPhotoModeAeroOverrides = 8;
std::atomic<uintptr_t> g_photoModeAeroOverrideComps[kMaxPhotoModeAeroOverrides]{};
std::atomic<bool>      g_activeAeroPatched{false};

bool IsAeroPhotoModeOverridden(const void* comp) noexcept {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(comp);
    if (addr == 0ULL) {
        return false;
    }
    for (const auto& slot : g_photoModeAeroOverrideComps) {
        if (slot.load(std::memory_order_acquire) == addr) {
            return true;
        }
    }
    return false;
}

void ClearAeroPhotoModeOverrideSlot(const void* comp) noexcept {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(comp);
    if (addr == 0ULL) {
        return;
    }
    for (auto& slot : g_photoModeAeroOverrideComps) {
        uintptr_t expected = addr;
        slot.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
    }
}

__forceinline float MoveTowards(float current, float target, float maxDelta) {
    const float diff = target - current;
    if (diff >= 0.0f) {
        return current + (diff < maxDelta ? diff : maxDelta);
    }
    const float negMax = -maxDelta;
    return current + (diff > negMax ? diff : negMax);
}

__forceinline void WriteFloatPropertyIfChanged(
    fb::ProxyPropertyWriter<float>& prop,
    float value,
    bool forceWrite) {
    if (forceWrite || std::fabs(value - prop.get()) > 1e-6f) {
        prop = value;
    }
}

void ApplyAeroInterpolation(
    ClientAnimationComponentLayout* self,
    const AeroHistoryState& st,
    float rawFactor,
    bool forceWrite) {
    const float t = fb::clamp(rawFactor, 0.0f, 1.0f);

    WriteFloatPropertyIfChanged(
        self->m_airbrakeMovementProperty,
        fb::lerp(st.airbrakeMovementPrev, self->m_airbrakeMovement, t),
        forceWrite);
    WriteFloatPropertyIfChanged(
        self->m_highSpeedWingMovementProperty,
        fb::lerp(st.highSpeedWingMovementPrev, self->m_highSpeedWingMovement, t),
        forceWrite);
    WriteFloatPropertyIfChanged(
        self->m_airbrakeMovementSimpleProperty,
        fb::lerp(st.airbrakeMovementSimplePrev, self->m_airbrakeMovementSimple, t),
        forceWrite);
    WriteFloatPropertyIfChanged(
        self->m_highSpeedWingMovementSimpleProperty,
        fb::lerp(st.highSpeedWingMovementSimplePrev, self->m_highSpeedWingMovementSimple, t),
        forceWrite);
    WriteFloatPropertyIfChanged(
        self->m_airbrakeSimplePlusHighSpeedSimpleProperty,
        fb::lerp(st.airbrakeSimplePlusHighSpeedSimplePrev, self->m_airbrakeSimplePlusHighSpeedSimple, t),
        forceWrite);
    WriteFloatPropertyIfChanged(
        self->m_airbrakeSimplePlusHighSpeedProperty,
        fb::lerp(st.airbrakeSimplePlusHighSpeedPrev, self->m_airbrakeSimplePlusHighSpeed, t),
        forceWrite);
    WriteFloatPropertyIfChanged(
        self->m_airbrakePlusHighSpeedSimpleProperty,
        fb::lerp(st.airbrakePlusHighSpeedSimplePrev, self->m_airbrakePlusHighSpeedSimple, t),
        forceWrite);
    WriteFloatPropertyIfChanged(
        self->m_airbrakePlusHighSpeedProperty,
        fb::lerp(st.airbrakePlusHighSpeedPrev, self->m_airbrakePlusHighSpeed, t),
        forceWrite);
}

void __fastcall hkAnimOnDeinit(ClientAnimationComponentLayout* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDriverAeroCalls);
    ClearAeroPhotoModeOverrideSlot(self);
    g_aeroStates->Erase(self);
    if (const AnimOnDeinitFn orig = g_origAnimOnDeinit.load(std::memory_order_acquire)) {
        orig(self);
    }
}

void* __fastcall hkAnimDeletingDtor(ClientAnimationComponentLayout* self, uintptr_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDriverAeroCalls);
    ClearAeroPhotoModeOverrideSlot(self);
    g_aeroStates->Erase(self);
    const AnimDeletingDtorFn orig = g_origAnimDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

void __fastcall hkAnimOnPostPhysicsUpdateSync(
    ClientAnimationComponentLayout* self,
    const fb::UpdateInfo& updateInfo,
    void* /*player*/) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDriverAeroCalls);
    if (self == nullptr || self->m_data == nullptr || self->m_vehicleComponent == nullptr) {
        return;
    }

    if (IsAeroPhotoModeOverridden(self)) {
        return;
    }

    fb::IRaceVehicle* vehiclePhysics = TryGetVehiclePhysics(self->m_vehicleComponent);
    if (vehiclePhysics == nullptr) {
        return;
    }

    const fb::AnimationComponentData& data = *self->m_data;
    const float forwardSpeedMph   = vehiclePhysics->getForwardSpeed() * 2.23699f;
    const float brake             = vehiclePhysics->brake();
    const float wingUpSpeedMph    = data.getWingUpSpeedMph();
    const float wingDownSpeedMph  = data.getWingDownSpeedMph();
    const float airbrakeUpMph     = data.getAirbrakeUpSpeedMph();
    const float airbrakeDownMph   = data.getAirbrakeDownSpeedMph();

    const float brakeModified = (brake * data.getBrakeScalar()) - 1.0f;
    const float finalBrake    = fb::clamp(brakeModified, 0.0f, 1.0f);

    const float wingRange = wingUpSpeedMph - wingDownSpeedMph;
    const float highSpeedFactor = (std::fabs(wingRange) > 1e-5f)
                                      ? ((forwardSpeedMph - wingDownSpeedMph) / wingRange)
                                      : (forwardSpeedMph >= wingUpSpeedMph ? 1.0f : 0.0f);
    const float highSpeedMovementFinal =
        fb::clamp(highSpeedFactor, 0.0f, 1.0f) * data.getMaxWingMovement();

    float highSpeedWingMovementSimpleFinal = self->m_highSpeedWingMovementSimple;
    const float wingSimpleUpThreshold = (wingUpSpeedMph >= wingDownSpeedMph) ? wingUpSpeedMph : wingDownSpeedMph;
    if (forwardSpeedMph > wingSimpleUpThreshold) {
        highSpeedWingMovementSimpleFinal = 1.0f;
    } else if (forwardSpeedMph < wingDownSpeedMph) {
        highSpeedWingMovementSimpleFinal = 0.0f;
    }

    const float airbrakeRange = airbrakeUpMph - airbrakeDownMph;
    const float airbrakeFactor = (std::fabs(airbrakeRange) > 1e-5f)
                                     ? ((forwardSpeedMph - airbrakeDownMph) / airbrakeRange)
                                     : (forwardSpeedMph >= airbrakeUpMph ? 1.0f : 0.0f);
    const float airbrakeMovementFinal = fb::clamp(airbrakeFactor, 0.0f, 1.0f) * finalBrake;

    float airbrakeMovementSimpleFinal = self->m_airbrakeMovementSimple;
    if (forwardSpeedMph > airbrakeUpMph) {
        airbrakeMovementSimpleFinal = 1.0f;
    } else if (forwardSpeedMph < airbrakeDownMph) {
        airbrakeMovementSimpleFinal = 0.0f;
    }
    airbrakeMovementSimpleFinal = fb::clamp(airbrakeMovementSimpleFinal * finalBrake, 0.0f, 1.0f);

    AeroHistoryState localSt{};
    bool firstTick = false;
    g_aeroStates->WithOrCreateMut(self, [&](AeroHistoryState& st) {
        firstTick = !st.initialized;

        st.highSpeedWingMovementPrev             = self->m_highSpeedWingMovement;
        st.highSpeedWingMovementSimplePrev       = self->m_highSpeedWingMovementSimple;
        st.airbrakeMovementPrev                  = self->m_airbrakeMovement;
        st.airbrakeMovementSimplePrev            = self->m_airbrakeMovementSimple;
        st.airbrakeSimplePlusHighSpeedSimplePrev = self->m_airbrakeSimplePlusHighSpeedSimple;
        st.airbrakeSimplePlusHighSpeedPrev       = self->m_airbrakeSimplePlusHighSpeed;
        st.airbrakePlusHighSpeedSimplePrev       = self->m_airbrakePlusHighSpeedSimple;
        st.airbrakePlusHighSpeedPrev             = self->m_airbrakePlusHighSpeed;

        const float maxStep = fb::max(0.0f, data.getWingMovementSpeed() * updateInfo.deltaTime);

        // MoveTowards fixes BOTH Brawltendo's copy-paste bug on highSpeedWingMovementSimple
        // (where highSpeedWingMovementSimpleFinal - m_highSpeedWingMovement was used) AND
        // the 4 combined wing/airbrake targets (where local - local == 0.0f froze them at 0).
        self->m_airbrakeMovement = MoveTowards(
            self->m_airbrakeMovement, airbrakeMovementFinal, maxStep);
        self->m_highSpeedWingMovement = MoveTowards(
            self->m_highSpeedWingMovement, highSpeedMovementFinal, maxStep);
        self->m_highSpeedWingMovementSimple = MoveTowards(
            self->m_highSpeedWingMovementSimple, highSpeedWingMovementSimpleFinal, maxStep);
        self->m_airbrakeMovementSimple = MoveTowards(
            self->m_airbrakeMovementSimple, airbrakeMovementSimpleFinal, maxStep);

        const float targetSimplePlusSimple = fb::clamp(
            self->m_airbrakeMovementSimple + self->m_highSpeedWingMovementSimple, 0.0f, 1.0f);
        self->m_airbrakeSimplePlusHighSpeedSimple = MoveTowards(
            self->m_airbrakeSimplePlusHighSpeedSimple, targetSimplePlusSimple, maxStep);

        const float targetSimplePlusHigh = fb::clamp(
            self->m_airbrakeMovementSimple + highSpeedMovementFinal, 0.0f, 1.0f);
        self->m_airbrakeSimplePlusHighSpeed = MoveTowards(
            self->m_airbrakeSimplePlusHighSpeed, targetSimplePlusHigh, maxStep);

        const float targetAirPlusSimple = fb::clamp(
            airbrakeMovementFinal + self->m_highSpeedWingMovementSimple, 0.0f, 1.0f);
        self->m_airbrakePlusHighSpeedSimple = MoveTowards(
            self->m_airbrakePlusHighSpeedSimple, targetAirPlusSimple, maxStep);

        const float targetAirPlusHigh = fb::clamp(
            airbrakeMovementFinal + highSpeedMovementFinal, 0.0f, 1.0f);
        self->m_airbrakePlusHighSpeed = MoveTowards(
            self->m_airbrakePlusHighSpeed, targetAirPlusHigh, maxStep);

        if (firstTick) {
            st.highSpeedWingMovementPrev             = self->m_highSpeedWingMovement;
            st.highSpeedWingMovementSimplePrev       = self->m_highSpeedWingMovementSimple;
            st.airbrakeMovementPrev                  = self->m_airbrakeMovement;
            st.airbrakeMovementSimplePrev            = self->m_airbrakeMovementSimple;
            st.airbrakeSimplePlusHighSpeedSimplePrev = self->m_airbrakeSimplePlusHighSpeedSimple;
            st.airbrakeSimplePlusHighSpeedPrev       = self->m_airbrakeSimplePlusHighSpeed;
            st.airbrakePlusHighSpeedSimplePrev       = self->m_airbrakePlusHighSpeedSimple;
            st.airbrakePlusHighSpeedPrev             = self->m_airbrakePlusHighSpeed;
            st.initialized                           = true;
        }
        localSt = st;
    });

    ApplyAeroInterpolation(self, localSt, updateInfo.interpolationFactor, firstTick);
}

void __fastcall hkAnimOnFrameInterpolationUpdate(
    ClientAnimationComponentLayout* self,
    const fb::UpdateInfo& updateInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDriverAeroCalls);
    if (self == nullptr) {
        return;
    }

    if (IsAeroPhotoModeOverridden(self)) {
        return;
    }

    AeroHistoryState localSt{};
    const bool hasInit = g_aeroStates->WithFoundConst(self, [&](const AeroHistoryState& st) {
        if (st.initialized) {
            localSt = st;
        }
    });
    if (hasInit && localSt.initialized) {
        ApplyAeroInterpolation(self, localSt, updateInfo.interpolationFactor, false);
    }
}

void ApplyActiveAeroPatches() {
    if (g_activeAeroPatched.load(std::memory_order_acquire)) {
        return;
    }

    // Verified ClientAnimationComponent primary vtable starts at 0x14154E620 (slot[0] = 0x14086A100):
    //   slot[7]  @ 0x14154E658 = 0x1407DB280 (onDeinit)
    //   slot[8]  @ 0x14154E660 = 0x1407D4B80 (deleting destructor — shared with ClientRaceLightComponent)
    //   slot[31] @ 0x14154E718 = 0x14030A0B0 (componentFrameInterpolationUpdateRequired)
    //   slot[44] @ 0x14154E780 = 0x14086CBA0 (onPostPhysicsUpdateSync)
    //   slot[48] @ 0x14154E7A0 = 0x140169F90 (onFrameInterpolationUpdate)
    if (!ru::mem::IsMemoryReadable(kAddrAnimSlotOnDeinit, (49 - 7) * sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kAddrAnimSlotOnDeinit) != kExpectedAnimOnDeinit ||
        *reinterpret_cast<const uintptr_t*>(kAddrAnimSlotDtor) != kExpectedAnimDtor ||
        *reinterpret_cast<const uintptr_t*>(kAddrAnimSlotReqFI) != kFnReturnFalse ||
        *reinterpret_cast<const uintptr_t*>(kAddrAnimSlotPostPhys) != kExpectedAnimPostPhys ||
        *reinterpret_cast<const uintptr_t*>(kAddrAnimSlotOnFI) != kFnNoopStub) {
        ru::log::Error("DriverAndAero: ClientAnimationComponent vtable @ 0x14154E620 failed verification; skipping active aero patch.");
        return;
    }

    void* origOnDeinit = reinterpret_cast<void*>(kExpectedAnimOnDeinit);
    void* origDtor     = reinterpret_cast<void*>(kExpectedAnimDtor);
    g_origAnimOnDeinit.store(reinterpret_cast<AnimOnDeinitFn>(origOnDeinit), std::memory_order_release);
    g_origAnimDtor.store(reinterpret_cast<AnimDeletingDtorFn>(origDtor), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeDriverAeroCalls, 200);
    if (!tx.AddVtablePatch(kAddrAnimSlotOnDeinit, reinterpret_cast<void*>(&hkAnimOnDeinit), &origOnDeinit, "ClientAnimationComponent::onDeinit") ||
        !tx.AddVtablePatch(kAddrAnimSlotDtor, reinterpret_cast<void*>(&hkAnimDeletingDtor), &origDtor, "ClientAnimationComponent::dtor") ||
        !tx.AddVtablePatch(
            kAddrAnimSlotReqFI,
            reinterpret_cast<void*>(kFnReturnTrue),
            nullptr,
            "ClientAnimationComponent::componentFrameInterpolationUpdateRequired") ||
        !tx.AddVtablePatch(kAddrAnimSlotPostPhys, reinterpret_cast<void*>(&hkAnimOnPostPhysicsUpdateSync), nullptr, "ClientAnimationComponent::onPostPhysicsUpdateSync") ||
        !tx.AddVtablePatch(kAddrAnimSlotOnFI, reinterpret_cast<void*>(&hkAnimOnFrameInterpolationUpdate), nullptr, "ClientAnimationComponent::onFrameInterpolationUpdate")) {
        tx.Rollback();
        if (g_activeDriverAeroCalls.load(std::memory_order_acquire) == 0u) {
            g_origAnimOnDeinit.store(nullptr, std::memory_order_release);
            g_origAnimDtor.store(nullptr, std::memory_order_release);
        }
        ru::log::Error("DriverAndAero: partial active-aero patch failure; rolled back.");
        return;
    }
    tx.Commit();
    g_origAnimOnDeinit.store(reinterpret_cast<AnimOnDeinitFn>(origOnDeinit), std::memory_order_release);
    g_origAnimDtor.store(reinterpret_cast<AnimDeletingDtorFn>(origDtor), std::memory_order_release);

    g_activeAeroPatched.store(true, std::memory_order_release);
    ru::log::Info("DriverAndAero: applied SideTable-backed ClientAnimationComponent active-aero interpolation (wing math bugs fixed).");
}

// ============================================================================
// 3. LoosePartConstraintState::stepHingePendulum (High-FPS Wind Flutter Fix)
// ============================================================================
// ClientLoosePartComponent::onPreFrameUpdate (0x140820FB0) steps hinged loose body parts
// (hoods, doors, bumpers) at full render FPS. stepHingePendulum (0x140826B40) integrates
// angular velocity with dt, but adds raw `sinf(m_windPhase) * windAmplitude` directly to
// m_angle without `* dt` on both the unconstrained (0x140826D7C) and bounce-clamped
// (0x140826E54) branches, slamming loose parts into hinge stops at FPS/30x speed.

constexpr uintptr_t kAddrLoosePartUnconstrainedStart = 0x140826D74ULL;
constexpr uintptr_t kAddrLoosePartUnconstrainedEnd   = 0x140826D99ULL;
constexpr uintptr_t kAddrLoosePartUnconstrainedSite  = 0x140826D7CULL;

constexpr uintptr_t kAddrLoosePartConstrainedStart   = 0x140826DC3ULL;
constexpr uintptr_t kAddrLoosePartConstrainedEnd     = 0x140826EA9ULL;
constexpr uintptr_t kAddrLoosePartConstrainedSite    = 0x140826E54ULL;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_loosePartUnconstrainedHook{};
ru::NoDestruct<SafetyHookMid> g_loosePartConstrainedHook{};
std::atomic<uint32_t>         g_activeLoosePartCalls{0u};
std::atomic<bool>             g_loosePartPatched{false};

void OnLoosePartWindFlutterMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeLoosePartCalls);
    // At both 0x140826D7C and 0x140826E54, xmm6 holds remaining dt (seconds) and xmm0 holds
    // sinf(m_windPhase) right before `mulss xmm6, [rbx+8]; mulss xmm0, xmm10`.
    const float dt = ctx.xmm6.f32[0];
    if (std::isfinite(dt) && dt >= 0.0f) {
        const float scale = (std::clamp)(dt * 30.0f, 0.0f, 2.0f);
        ctx.xmm0.f32[0] *= scale;
    }
}

void ApplyLoosePartWindFlutterFix() {
    if (g_loosePartPatched.load(std::memory_order_acquire)) {
        return;
    }

    static constexpr uint8_t kSigUnconstrained[14] = {
        0xF3, 0x0F, 0x59, 0x73, 0x08,       // mulss xmm6, dword ptr [rbx + 8]
        0xF3, 0x41, 0x0F, 0x59, 0xC2,       // mulss xmm0, xmm10
        0xF3, 0x0F, 0x58, 0xC6,             // addss xmm0, xmm6
    };
    static constexpr uint8_t kSigConstrained[15] = {
        0xF3, 0x0F, 0x59, 0x73, 0x08,       // mulss xmm6, dword ptr [rbx + 8]
        0xF3, 0x41, 0x0F, 0x59, 0xC2,       // mulss xmm0, xmm10
        0xF3, 0x0F, 0x58, 0x73, 0x04,       // addss xmm6, dword ptr [rbx + 4]
    };

    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrLoosePartUnconstrainedSite,
            kAddrLoosePartUnconstrainedStart,
            kAddrLoosePartUnconstrainedEnd,
            "LoosePartConstraintState::stepHingePendulum (unconstrained)",
            true) ||
        !ru::hooks::VerifyFunctionPdataContaining(
            kAddrLoosePartConstrainedSite,
            kAddrLoosePartConstrainedStart,
            kAddrLoosePartConstrainedEnd,
            "LoosePartConstraintState::stepHingePendulum (constrained)",
            true)) {
        ru::log::Warn("DriverAndAero: .pdata mismatch for LoosePartConstraintState::stepHingePendulum; skipping wind flutter fix.");
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeLoosePartCalls, 200);
    if (!tx.AddMidVerified(
            g_loosePartUnconstrainedHook,
            kAddrLoosePartUnconstrainedSite,
            kSigUnconstrained,
            sizeof(kSigUnconstrained),
            &OnLoosePartWindFlutterMid,
            "LoosePartConstraintState::stepHingePendulum (unconstrained wind)") ||
        !tx.AddMidVerified(
            g_loosePartConstrainedHook,
            kAddrLoosePartConstrainedSite,
            kSigConstrained,
            sizeof(kSigConstrained),
            &OnLoosePartWindFlutterMid,
            "LoosePartConstraintState::stepHingePendulum (constrained wind)")) {
        tx.Rollback();
        ru::log::Warn("DriverAndAero: failed to install LoosePartConstraintState wind flutter hooks.");
        return;
    }

    tx.Commit();
    g_loosePartPatched.store(true, std::memory_order_release);
    ru::log::Info("DriverAndAero: scaled LoosePartConstraintState::stepHingePendulum wind flutter by dt*30Hz.");
}

} // namespace

void ApplyDriverAndAeroInterpolation() {
    ApplyAnimatedDriverPatches();
    ApplyActiveAeroPatches();
    ApplyLoosePartWindFlutterFix();
}

void ShutdownDriverAndAeroInterpolation() noexcept {
    const bool hadActiveAero = g_activeAeroPatched.exchange(false, std::memory_order_acq_rel);
    if (hadActiveAero) {
        (void)ru::mem::PatchVtableSlot(kAddrAnimSlotOnFI, reinterpret_cast<void*>(kFnNoopStub));
        (void)ru::mem::PatchVtableSlot(kAddrAnimSlotPostPhys, reinterpret_cast<void*>(kExpectedAnimPostPhys));
        (void)ru::mem::PatchVtableSlot(kAddrAnimSlotReqFI, reinterpret_cast<void*>(kFnReturnFalse));
        const AnimDeletingDtorFn origDtor = g_origAnimDtor.load(std::memory_order_acquire);
        (void)ru::mem::PatchVtableSlot(
            kAddrAnimSlotDtor,
            origDtor ? reinterpret_cast<void*>(origDtor) : reinterpret_cast<void*>(kExpectedAnimDtor));
        const AnimOnDeinitFn origDeinit = g_origAnimOnDeinit.load(std::memory_order_acquire);
        (void)ru::mem::PatchVtableSlot(
            kAddrAnimSlotOnDeinit,
            origDeinit ? reinterpret_cast<void*>(origDeinit) : reinterpret_cast<void*>(kExpectedAnimOnDeinit));
    }

    const bool hadAnimatedDriver = g_animatedDriverPatched.exchange(false, std::memory_order_acq_rel);
    if (hadAnimatedDriver) {
        (void)ru::mem::PatchVtableSlot(kAddrDriverSlotOnFI, reinterpret_cast<void*>(kFnNoopStub));
        (void)ru::mem::PatchVtableSlot(kAddrDriverSlotReqFI, reinterpret_cast<void*>(kFnReturnFalse));
        (void)ru::mem::PatchBytes(kAddrDriverPostFrameSpawnCall, kExpectedPostFrameSpawnCall, sizeof(kExpectedPostFrameSpawnCall));
        (void)ru::mem::PatchBytes(kAddrChkPostAnimPass, &kExpectedPostFramePass, 1);
        (void)ru::mem::PatchBytes(kAddrChkPreAnimPass, &kExpectedPostSimPass, 1);
        (void)ru::mem::PatchBytes(kAddrRegPostFramePass, &kExpectedPostFramePass, 1);
        (void)ru::mem::PatchBytes(kAddrRegPostSimPass, &kExpectedPostSimPass, 1);
    }

    if (hadActiveAero || hadAnimatedDriver) {
        if (ru::hooks::DrainActiveCalls(g_activeDriverAeroCalls, 200)) {
            g_origAnimOnDeinit.store(nullptr, std::memory_order_release);
            g_origAnimDtor.store(nullptr, std::memory_order_release);
        } else {
            ru::log::Warn("DriverAndAero: %u driver/aero vtable call(s) still active at shutdown; retaining fallback pointers.",
                          g_activeDriverAeroCalls.load(std::memory_order_acquire));
        }
    }

    if (g_loosePartPatched.exchange(false, std::memory_order_acq_rel)) {
        if (*g_loosePartUnconstrainedHook) {
            (void)g_loosePartUnconstrainedHook->disable();
        }
        if (*g_loosePartConstrainedHook) {
            (void)g_loosePartConstrainedHook->disable();
        }
        if (ru::hooks::DrainActiveCalls(g_activeLoosePartCalls, 200)) {
            if (*g_loosePartUnconstrainedHook) {
                g_loosePartUnconstrainedHook->reset();
            }
            if (*g_loosePartConstrainedHook) {
                g_loosePartConstrainedHook->reset();
            }
        } else {
            ru::log::Warn("DriverAndAero: %u loose-part hook call(s) still active at shutdown; leaking trampoline.",
                          g_activeLoosePartCalls.load(std::memory_order_acquire));
        }
    }
}

void SyncActiveAeroHistory(void* animComponent, const float values[8]) noexcept {
    if (!g_activeAeroPatched.load(std::memory_order_acquire) || animComponent == nullptr || values == nullptr) {
        return;
    }
    auto* comp = static_cast<ClientAnimationComponentLayout*>(animComponent);
    g_aeroStates->WithOrCreateMut(comp, [&](AeroHistoryState& st) {
        st.highSpeedWingMovementPrev             = values[0];
        st.highSpeedWingMovementSimplePrev       = values[1];
        st.airbrakeMovementPrev                  = values[2];
        st.airbrakeMovementSimplePrev            = values[3];
        st.airbrakeSimplePlusHighSpeedSimplePrev = values[4];
        st.airbrakeSimplePlusHighSpeedPrev       = values[5];
        st.airbrakePlusHighSpeedSimplePrev       = values[6];
        st.airbrakePlusHighSpeedPrev             = values[7];
        st.initialized                           = true;
    });
}

void SetActiveAeroPhotoModeOverrides(void* const* animComponents, size_t count) noexcept {
    const size_t clamped = (animComponents != nullptr && count > 0)
                               ? (count < kMaxPhotoModeAeroOverrides ? count : kMaxPhotoModeAeroOverrides)
                               : 0;
    for (size_t i = 0; i < kMaxPhotoModeAeroOverrides; ++i) {
        const uintptr_t addr = (i < clamped && animComponents[i] != nullptr)
                                   ? reinterpret_cast<uintptr_t>(animComponents[i])
                                   : 0ULL;
        g_photoModeAeroOverrideComps[i].store(addr, std::memory_order_release);
    }
}

} // namespace ru::interp
