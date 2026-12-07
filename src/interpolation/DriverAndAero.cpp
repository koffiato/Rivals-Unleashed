// SPDX-License-Identifier: MIT
#include "interpolation/DriverAndAero.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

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

// ============================================================================
// 1. ClientAnimatedDriverComponent (Driver Skeleton Sync & Pose Passes)
// ============================================================================

void __fastcall hkAnimatedDriverOnFrameInterpolationUpdate(
    void* self,
    const fb::EntityUpdateInfo& /*updateInfo*/) {
    if (self == nullptr) {
        return;
    }

    auto* raceVehicle = *reinterpret_cast<fb::IRaceVehicle* const*>(
        static_cast<const uint8_t*>(self) + 0x248);
    if (raceVehicle != nullptr) {
        auto updateVehicleRuntimeParameters = reinterpret_cast<void(__fastcall*)(void*)>(0x140872630);
        updateVehicleRuntimeParameters(self);
    }
}

void ApplyAnimatedDriverPatches() {
    if (!ru::Config::Get().fixDriverAnimation) {
        ru::log::Info("DriverAndAero: skipped driver animation pass patches (FixDriverAnimation=false).");
        return;
    }

    // Verified vtable slots & updater registration bytes for ClientAnimatedDriverComponent
    // (.pdata: 0x14087BBD0..0x14087BCE3 ctor, 0x14087C3B0..0x14087C452 updater check).
    constexpr uintptr_t kAddrDriverSlotReqFI  = 0x14154E4B8ULL;
    constexpr uintptr_t kAddrDriverSlotOnFI   = 0x14154E540ULL;
    constexpr uintptr_t kAddrRegPostSimPass   = 0x14087BC3AULL;
    constexpr uintptr_t kAddrRegPostFramePass = 0x14087BC91ULL;
    constexpr uintptr_t kAddrChkPreAnimPass   = 0x14087C3E8ULL;
    constexpr uintptr_t kAddrChkPostAnimPass  = 0x14087C429ULL;

    static constexpr uint8_t kSigRegPostSim[8]   = { 0x44, 0x8D, 0x42, 0x01, 0x48, 0x8B, 0xC8, 0xE8 };
    static constexpr uint8_t kSigRegPostFrame[8] = { 0x44, 0x8D, 0x42, 0x02, 0x48, 0x8B, 0xC8, 0xE8 };
    static constexpr uint8_t kSigChkPreAnim[8]   = { 0x83, 0xF8, 0x01, 0x75, 0x3C, 0x48, 0x83, 0xBB };
    static constexpr uint8_t kSigChkPostAnim[8]  = { 0x83, 0xF8, 0x02, 0x75, 0x08, 0x48, 0x8B, 0xCB };

    if (!ru::hooks::VerifyFunctionPdata(0x14087BBD0ULL, 0x14087BCE3ULL, "DriverAndAero::DriverCtor", true) ||
        !ru::hooks::VerifyFunctionPdata(0x14087C3B0ULL, 0x14087C452ULL, "DriverAndAero::DriverUpdater", true) ||
        !ru::hooks::VerifyPrologueBytes(0x14087BC37ULL, kSigRegPostSim, sizeof(kSigRegPostSim), "DriverCtor::postSim") ||
        !ru::hooks::VerifyPrologueBytes(0x14087BC8EULL, kSigRegPostFrame, sizeof(kSigRegPostFrame), "DriverCtor::postFrame") ||
        !ru::hooks::VerifyPrologueBytes(0x14087C3E6ULL, kSigChkPreAnim, sizeof(kSigChkPreAnim), "DriverUpdater::preAnim") ||
        !ru::hooks::VerifyPrologueBytes(0x14087C427ULL, kSigChkPostAnim, sizeof(kSigChkPostAnim), "DriverUpdater::postAnim")) {
        ru::log::Warn("DriverAndAero: driver animation .pdata or signature verification failed; skipping.");
        return;
    }

    const uintptr_t expectedFalse = kFnReturnFalse;
    const uintptr_t patchedTrue   = kFnReturnTrue;
    const uintptr_t expectedNoop  = kFnNoopStub;
    const uintptr_t patchedDriver = reinterpret_cast<uintptr_t>(&hkAnimatedDriverOnFrameInterpolationUpdate);

    constexpr uint8_t kExpectedPostSim   = 0x01;
    constexpr uint8_t kPatchedPreAnim    = 0x06;
    constexpr uint8_t kExpectedPostFrame = 0x02;
    constexpr uint8_t kPatchedPostAnim   = 0x08;

    ru::hooks::HookTransaction tx;
    if (!tx.AddBytePatchVerified(
            kAddrDriverSlotReqFI,
            &expectedFalse,
            &patchedTrue,
            sizeof(uintptr_t),
            "ClientAnimatedDriverComponent::componentFrameInterpolationUpdateRequired") ||
        !tx.AddBytePatchVerified(
            kAddrDriverSlotOnFI,
            &expectedNoop,
            &patchedDriver,
            sizeof(uintptr_t),
            "ClientAnimatedDriverComponent::onFrameInterpolationUpdate") ||
        !tx.AddBytePatchVerified(
            kAddrRegPostSimPass,
            &kExpectedPostSim,
            &kPatchedPreAnim,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponent::s_postSimUpdater(PreAnimation)") ||
        !tx.AddBytePatchVerified(
            kAddrRegPostFramePass,
            &kExpectedPostFrame,
            &kPatchedPostAnim,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponent::s_postFrameUpdater(PostAnimation)") ||
        !tx.AddBytePatchVerified(
            kAddrChkPreAnimPass,
            &kExpectedPostSim,
            &kPatchedPreAnim,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponentUpdater::checkPreAnimation") ||
        !tx.AddBytePatchVerified(
            kAddrChkPostAnimPass,
            &kExpectedPostFrame,
            &kPatchedPostAnim,
            1,
            "ClientAnimatedDriverGameStateInterfaceComponentUpdater::checkPostAnimation")) {
        ru::log::Warn("DriverAndAero: failed to patch driver animation passes; rolled back.");
        return;
    }
    tx.Commit();

    ru::log::Info("DriverAndAero: applied ClientAnimatedDriverComponent PreAnimation/PostAnimation fixes.");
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
std::atomic<uintptr_t> g_photoModeAeroOverrideComp{0};
std::atomic<bool>      g_activeAeroPatched{false};

SRWLOCK g_pendingAeroLock = SRWLOCK_INIT;
struct PendingPhotoModeAeroSync {
    void* comp = nullptr;
    float values[8]{};
    bool  pending = false;
};
PendingPhotoModeAeroSync g_pendingAeroSync{};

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

void ClearPendingAeroSyncForComp(const void* comp) noexcept {
    AcquireSRWLockExclusive(&g_pendingAeroLock);
    if (g_pendingAeroSync.comp == comp) {
        g_pendingAeroSync.comp = nullptr;
        g_pendingAeroSync.pending = false;
    }
    ReleaseSRWLockExclusive(&g_pendingAeroLock);
}

void ConsumePendingAeroSyncIfMatching(ClientAnimationComponentLayout* self) {
    if (!self) {
        return;
    }
    float values[8]{};
    bool hasPending = false;
    AcquireSRWLockExclusive(&g_pendingAeroLock);
    if (g_pendingAeroSync.pending && g_pendingAeroSync.comp == self) {
        for (size_t i = 0; i < 8; ++i) {
            values[i] = g_pendingAeroSync.values[i];
        }
        g_pendingAeroSync.pending = false;
        hasPending = true;
    }
    ReleaseSRWLockExclusive(&g_pendingAeroLock);

    if (!hasPending) {
        return;
    }

    self->m_highSpeedWingMovement             = values[0];
    self->m_highSpeedWingMovementSimple       = values[1];
    self->m_airbrakeMovement                  = values[2];
    self->m_airbrakeMovementSimple            = values[3];
    self->m_airbrakeSimplePlusHighSpeedSimple = values[4];
    self->m_airbrakeSimplePlusHighSpeed       = values[5];
    self->m_airbrakePlusHighSpeedSimple       = values[6];
    self->m_airbrakePlusHighSpeed             = values[7];

    AeroHistoryState localSt{};
    g_aeroStates->WithOrCreateMut(self, [&](AeroHistoryState& st) {
        st.highSpeedWingMovementPrev             = values[0];
        st.highSpeedWingMovementSimplePrev       = values[1];
        st.airbrakeMovementPrev                  = values[2];
        st.airbrakeMovementSimplePrev            = values[3];
        st.airbrakeSimplePlusHighSpeedSimplePrev = values[4];
        st.airbrakeSimplePlusHighSpeedPrev       = values[5];
        st.airbrakePlusHighSpeedSimplePrev       = values[6];
        st.airbrakePlusHighSpeedPrev             = values[7];
        st.initialized                           = true;
        localSt                                  = st;
    });

    ApplyAeroInterpolation(self, localSt, 1.0f, true);
}

void __fastcall hkAnimOnDeinit(ClientAnimationComponentLayout* self) {
    uintptr_t expected = reinterpret_cast<uintptr_t>(self);
    g_photoModeAeroOverrideComp.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
    ClearPendingAeroSyncForComp(self);
    g_aeroStates->Erase(self);
    if (const AnimOnDeinitFn orig = g_origAnimOnDeinit.load(std::memory_order_acquire)) {
        orig(self);
    }
}

void* __fastcall hkAnimDeletingDtor(ClientAnimationComponentLayout* self, uintptr_t flags) {
    uintptr_t expected = reinterpret_cast<uintptr_t>(self);
    g_photoModeAeroOverrideComp.compare_exchange_strong(expected, 0ULL, std::memory_order_acq_rel);
    ClearPendingAeroSyncForComp(self);
    g_aeroStates->Erase(self);
    const AnimDeletingDtorFn orig = g_origAnimDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

void __fastcall hkAnimOnPostPhysicsUpdateSync(
    ClientAnimationComponentLayout* self,
    const fb::UpdateInfo& updateInfo,
    void* /*player*/) {
    if (self == nullptr || self->m_data == nullptr || self->m_vehicleComponent == nullptr) {
        return;
    }

    ConsumePendingAeroSyncIfMatching(self);

    if (g_photoModeAeroOverrideComp.load(std::memory_order_acquire) == reinterpret_cast<uintptr_t>(self)) {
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
    if (self == nullptr) {
        return;
    }

    ConsumePendingAeroSyncIfMatching(self);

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
    if (!ru::Config::Get().enableVehicleAndCamera) {
        ru::log::Info("DriverAndAero: skipped active aero interpolation (EnableVehicleAndCamera=false).");
        return;
    }

    // Verified ClientAnimationComponent primary vtable starts at 0x14154E620 (slot[0] = 0x14086A100):
    //   slot[7]  @ 0x14154E658 = 0x1407DB280 (onDeinit)
    //   slot[8]  @ 0x14154E660 = 0x1407D4B80 (deleting destructor — shared with ClientRaceLightComponent)
    //   slot[31] @ 0x14154E718 = 0x14030A0B0 (componentFrameInterpolationUpdateRequired)
    //   slot[44] @ 0x14154E780 = 0x14086CBA0 (onPostPhysicsUpdateSync)
    //   slot[48] @ 0x14154E7A0 = 0x140169F90 (onFrameInterpolationUpdate)
    constexpr uintptr_t kAddrAnimSlotOnDeinit = 0x14154E658ULL;
    constexpr uintptr_t kAddrAnimSlotDtor     = 0x14154E660ULL;
    constexpr uintptr_t kAddrAnimSlotReqFI    = 0x14154E718ULL;
    constexpr uintptr_t kAddrAnimSlotPostPhys = 0x14154E780ULL;
    constexpr uintptr_t kAddrAnimSlotOnFI     = 0x14154E7A0ULL;

    constexpr uintptr_t kExpectedAnimOnDeinit = 0x1407DB280ULL;
    constexpr uintptr_t kExpectedAnimDtor     = 0x1407D4B80ULL;
    constexpr uintptr_t kExpectedAnimPostPhys = 0x14086CBA0ULL;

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

    const uintptr_t expectedFalse = kFnReturnFalse;
    const uintptr_t patchedTrue   = kFnReturnTrue;

    ru::hooks::HookTransaction tx;
    if (!tx.AddVtablePatch(kAddrAnimSlotOnDeinit, reinterpret_cast<void*>(&hkAnimOnDeinit), &origOnDeinit, "ClientAnimationComponent::onDeinit") ||
        !tx.AddVtablePatch(kAddrAnimSlotDtor, reinterpret_cast<void*>(&hkAnimDeletingDtor), &origDtor, "ClientAnimationComponent::dtor") ||
        !tx.AddBytePatchVerified(
            kAddrAnimSlotReqFI,
            &expectedFalse,
            &patchedTrue,
            sizeof(uintptr_t),
            "ClientAnimationComponent::componentFrameInterpolationUpdateRequired") ||
        !tx.AddVtablePatch(kAddrAnimSlotPostPhys, reinterpret_cast<void*>(&hkAnimOnPostPhysicsUpdateSync), nullptr, "ClientAnimationComponent::onPostPhysicsUpdateSync") ||
        !tx.AddVtablePatch(kAddrAnimSlotOnFI, reinterpret_cast<void*>(&hkAnimOnFrameInterpolationUpdate), nullptr, "ClientAnimationComponent::onFrameInterpolationUpdate")) {
        tx.Rollback();
        g_origAnimOnDeinit.store(nullptr, std::memory_order_release);
        g_origAnimDtor.store(nullptr, std::memory_order_release);
        ru::log::Error("DriverAndAero: partial active-aero patch failure; rolled back.");
        return;
    }
    tx.Commit();
    g_origAnimOnDeinit.store(reinterpret_cast<AnimOnDeinitFn>(origOnDeinit), std::memory_order_release);
    g_origAnimDtor.store(reinterpret_cast<AnimDeletingDtorFn>(origDtor), std::memory_order_release);

    g_activeAeroPatched.store(true, std::memory_order_release);
    ru::log::Info("DriverAndAero: applied SideTable-backed ClientAnimationComponent active-aero interpolation (wing math bugs fixed).");
}

} // namespace

void ApplyDriverAndAeroInterpolation() {
    ApplyAnimatedDriverPatches();
    ApplyActiveAeroPatches();
}

void SyncActiveAeroHistory(void* animComponent, const float values[8]) noexcept {
    if (!g_activeAeroPatched.load(std::memory_order_acquire) || animComponent == nullptr || values == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&g_pendingAeroLock);
    g_pendingAeroSync.comp = animComponent;
    for (size_t i = 0; i < 8; ++i) {
        g_pendingAeroSync.values[i] = values[i];
    }
    g_pendingAeroSync.pending = true;
    ReleaseSRWLockExclusive(&g_pendingAeroLock);
}

void SetActiveAeroPhotoModeOverride(void* animComponent, bool active) noexcept {
    if (!active) {
        g_photoModeAeroOverrideComp.store(0ULL, std::memory_order_release);
        return;
    }
    g_photoModeAeroOverrideComp.store(reinterpret_cast<uintptr_t>(animComponent), std::memory_order_release);
}

} // namespace ru::interp
