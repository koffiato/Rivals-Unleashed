// SPDX-License-Identifier: MIT
#include "interpolation/WheelAndFxInterpolation.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "frostbite/Types.h"
#include "interpolation/VehicleInterpolation.h"
#include "safetyhook.hpp"

namespace ru::interp {

namespace {

constexpr uintptr_t kFnReturnFalse                  = 0x14030A0B0ULL;
constexpr uintptr_t kFnReturnTrue                   = 0x140759840ULL;
constexpr uintptr_t kFnNoopStub                     = 0x140169F90ULL;
constexpr uintptr_t kFnFxOnPostPhysicsUpdateSync    = 0x14086D060ULL;
constexpr uintptr_t kFnWheelComputeContactPosition  = 0x140577330ULL;

// Exact layout verification for fb::ClientRaceLightComponent (sizeof == 0x350).
struct alignas(16) ClientRaceLightComponentLayout {
    void** __vftable;                                              // 0x000
    char m_gap008[376];                                            // 0x008
    void* m_vehicleComponent;                                      // 0x180
    void* m_copComponent;                                          // 0x188
    fb::ProxyPropertyWriter<float> m_tailBrakeLightIntensity;      // 0x190 (+8B pad to 0x1C0)
    fb::ProxyPropertyWriter<fb::Vec4> m_carLightsMain;             // 0x1C0
    fb::ProxyPropertyWriter<fb::Vec4> m_carLightsBlinkers;         // 0x200
    fb::ProxyPropertyWriter<fb::Vec4> m_sirens;                    // 0x240
    fb::ProxyPropertyWriter<fb::Vec4> m_onOff;                     // 0x280
    fb::ProxyPropertyWriter<fb::LinearTransform> m_bodyTransform;  // 0x2C0
    char m_tail[0x350 - 0x330];                                    // 0x330..0x350
};
static_assert(sizeof(ClientRaceLightComponentLayout) == 0x350,
              "Wrong ClientRaceLightComponentLayout size!");
static_assert(offsetof(ClientRaceLightComponentLayout, m_vehicleComponent) == 0x180,
              "Wrong ClientRaceLightComponent::m_vehicleComponent offset!");
static_assert(offsetof(ClientRaceLightComponentLayout, m_bodyTransform) == 0x2C0,
              "Wrong ClientRaceLightComponent::m_bodyTransform offset!");

ru::NoDestruct<SafetyHookMid> g_wheelGetStateMidHook{};
ru::NoDestruct<SafetyHookMid> g_wheelRotationMidHook{};
ru::NoDestruct<SafetyHookMid> g_wheelContactPosMidHook{};
ru::NoDestruct<SafetyHookMid> g_lightBodyTransformMidHook{};
ru::NoDestruct<SafetyHookMid> g_fxContactNormalMidHook{};
ru::NoDestruct<SafetyHookMid> g_fxContactPosMidHook{};

bool VerifyPdataBoundsContaining(uintptr_t addr, uintptr_t expectedBegin, uintptr_t expectedEnd) noexcept {
    DWORD64 imageBase = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(static_cast<DWORD64>(addr), &imageBase, nullptr);
    if (!rf || imageBase != 0x140000000ULL) {
        return false;
    }
    return (imageBase + static_cast<uintptr_t>(rf->BeginAddress)) == expectedBegin &&
           (imageBase + static_cast<uintptr_t>(rf->EndAddress)) == expectedEnd;
}

bool TryInstallVerifiedMidHook(
    uintptr_t targetAddr,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    safetyhook::MidHookFn callback,
    ru::NoDestruct<SafetyHookMid>& outHook,
    const char* label) {
    if (!ru::mem::IsMemoryReadable(targetAddr, 16) ||
        !VerifyPdataBoundsContaining(targetAddr, expectedBegin, expectedEnd)) {
        ru::log::Warn("WheelAndFxInterpolation: %s (0x%llX) failed .pdata verification; skipping.",
                      label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    if (auto res = SafetyHookMid::create(reinterpret_cast<void*>(targetAddr), callback)) {
        outHook = std::move(*res);
        return true;
    }
    ru::log::Warn("WheelAndFxInterpolation: failed to install %s MidHook at 0x%llX.",
                  label, static_cast<unsigned long long>(targetAddr));
    return false;
}

void __fastcall hkRaceLightOnFrameInterpolationUpdate(
    ClientRaceLightComponentLayout* self,
    const fb::EntityUpdateInfo& /*updateInfo*/) {
    if (self == nullptr || self->m_vehicleComponent == nullptr) {
        return;
    }

    fb::LinearTransform interpBody;
    if (TryGetVehicleInterpolatedBodyTransform(self->m_vehicleComponent, interpBody)) {
        const fb::LinearTransform& currentBody = self->m_bodyTransform.get();
        if (interpBody != currentBody ||
            interpBody.trans.simdValue.m128_u32[3] != currentBody.trans.simdValue.m128_u32[3]) {
            self->m_bodyTransform = interpBody;
        }
    }
}

void ApplyWheelNfsPatches() {
    // 1. Replace tire patch local position with computed contact position in fb::WheelNFS::getState.
    TryInstallVerifiedMidHook(
        0x14057A4B9ULL,
        0x14057A430ULL,
        0x14057A4D5ULL,
        [](SafetyHookContext& ctx) {
            if (ctx.rbx == 0) {
                return;
            }
            using ComputeContactPosFn = fb::Vec3&(__fastcall*)(void* wheel, fb::Vec3& retstr, float yPos);
            auto computeContactPos = reinterpret_cast<ComputeContactPosFn>(kFnWheelComputeContactPosition);

            const fb::Vec3 tirePatchLocalPos(_mm_loadu_ps(ctx.xmm1.f32));
            fb::Vec3 contactPos;
            computeContactPos(reinterpret_cast<void*>(ctx.rbx), contactPos, tirePatchLocalPos.y);
            _mm_storeu_ps(ctx.xmm1.f32, contactPos.simdValue);
        },
        g_wheelGetStateMidHook,
        "WheelNFS::getState");

    // 2. Slerp wheel spin rotation alongside steering orientation in fb::WheelNFS::getFrameInterpolationState.
    TryInstallVerifiedMidHook(
        0x140579150ULL,
        0x1405790F0ULL,
        0x140579562ULL,
        [](SafetyHookContext& ctx) {
            if (ctx.r8 == 0 || ctx.r9 == 0) {
                return;
            }
            const float factor = fb::clamp(ctx.xmm11.f32[0], 0.0f, 1.0f);
            const fb::Quat prevRotation(_mm_loadu_ps(reinterpret_cast<const float*>(ctx.r8 + 0x30)));
            const fb::Quat currRotation(_mm_loadu_ps(reinterpret_cast<const float*>(ctx.r9 + 0x30)));
            _mm_storeu_ps(ctx.xmm9.f32, fb::slerp(prevRotation, currRotation, factor).vec.simdValue);
        },
        g_wheelRotationMidHook,
        "WheelNFS::getFrameInterpolationState(rot)");

    // 3. NOP redundant uninterpolated contact call at 0x1405794EC (8 bytes) and lerp contact position at 0x1405794F8.
    constexpr uint8_t kExpectedContactCall[8] = {0xE8, 0x3F, 0xDE, 0xFF, 0xFF, 0x0F, 0x28, 0x00};
    constexpr uint8_t kNop8[8]                = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    if (ru::mem::PatchBytesVerified(
            0x1405794ECULL,
            kExpectedContactCall,
            kNop8,
            sizeof(kNop8),
            "WheelNFS::getFrameInterpolationState(nopContactCall)")) {
        if (!TryInstallVerifiedMidHook(
                0x1405794F8ULL,
                0x1405790F0ULL,
                0x140579562ULL,
                [](SafetyHookContext& ctx) {
                    if (ctx.rdi == 0 || ctx.rbx == 0) {
                        return;
                    }
                    const float factor = fb::clamp(ctx.xmm11.f32[0], 0.0f, 1.0f);
                    const fb::Vec prevContactPos = _mm_loadu_ps(reinterpret_cast<const float*>(ctx.rdi + 0x60));
                    const fb::Vec currContactPos = _mm_loadu_ps(reinterpret_cast<const float*>(ctx.rbx + 0x60));
                    _mm_storeu_ps(ctx.xmm0.f32, fb::VecLerp(prevContactPos, currContactPos, factor));
                },
                g_wheelContactPosMidHook,
                "WheelNFS::getFrameInterpolationState(contactPos)")) {
            ru::mem::PatchBytes(0x1405794ECULL, kExpectedContactCall, sizeof(kExpectedContactCall));
        }
    }
}

void ApplyRaceLightPatches() {
    TryInstallVerifiedMidHook(
        0x140821686ULL,
        0x14082160DULL,
        0x140821DF7ULL,
        [](SafetyHookContext& ctx) {
            if (ctx.rbx == 0 || ctx.rbp == 0) {
                return;
            }
            const auto* self = reinterpret_cast<const ClientRaceLightComponentLayout*>(ctx.rbx);
            if (self->m_vehicleComponent == nullptr) {
                return;
            }
            fb::LinearTransform interpBody;
            if (TryGetVehicleInterpolatedBodyTransform(self->m_vehicleComponent, interpBody)) {
                *reinterpret_cast<fb::LinearTransform*>(ctx.rbp - 0x70) = interpBody;
            }
        },
        g_lightBodyTransformMidHook,
        "ClientRaceLightComponent::bodyTransform");

    const uintptr_t expectedFalse = kFnReturnFalse;
    const uintptr_t patchedTrue   = kFnReturnTrue;
    if (!ru::mem::PatchBytesVerified(
            0x141541268,
            &expectedFalse,
            &patchedTrue,
            sizeof(uintptr_t),
            "ClientRaceLightComponent::componentFrameInterpolationUpdateRequired")) {
        return;
    }

    const uintptr_t expectedNoop   = kFnNoopStub;
    const uintptr_t patchedLightFn = reinterpret_cast<uintptr_t>(&hkRaceLightOnFrameInterpolationUpdate);
    if (!ru::mem::PatchBytesVerified(
            0x1415412F0,
            &expectedNoop,
            &patchedLightFn,
            sizeof(uintptr_t),
            "ClientRaceLightComponent::onFrameInterpolationUpdate")) {
        ru::mem::PatchBytes(0x141541268, &expectedFalse, sizeof(uintptr_t));
    }
}

void ApplyFxComponentPatches() {
    const uintptr_t expectedFalse = kFnReturnFalse;
    const uintptr_t patchedTrue   = kFnReturnTrue;
    if (!ru::mem::PatchBytesVerified(
            0x14154E958,
            &expectedFalse,
            &patchedTrue,
            sizeof(uintptr_t),
            "ClientFxComponent::componentFrameInterpolationUpdateRequired")) {
        return;
    }

    const uintptr_t expectedNoop = kFnNoopStub;
    const uintptr_t patchedFxFn  = kFnFxOnPostPhysicsUpdateSync;
    if (!ru::mem::PatchBytesVerified(
            0x14154E9E0,
            &expectedNoop,
            &patchedFxFn,
            sizeof(uintptr_t),
            "ClientFxComponent::onFrameInterpolationUpdate")) {
        ru::mem::PatchBytes(0x14154E958, &expectedFalse, sizeof(uintptr_t));
        return;
    }

    const bool normalOk = TryInstallVerifiedMidHook(
        0x140872D05ULL,
        0x140872B20ULL,
        0x140873429ULL,
        [](SafetyHookContext& ctx) {
            if (ctx.r15 == 0 || ctx.rbp == 0) {
                return;
            }
            auto* wheelSim = *reinterpret_cast<fb::ClientRaceWheelComponentSimulation**>(ctx.r15 + 0x338);
            if (wheelSim != nullptr && *reinterpret_cast<void* const*>(wheelSim) != nullptr) {
                *reinterpret_cast<fb::Vec*>(ctx.rbp - 0x40) = wheelSim->contactNormal();
            }
        },
        g_fxContactNormalMidHook,
        "ClientFxComponent::contactNormal");

    const bool posOk = normalOk && TryInstallVerifiedMidHook(
        0x140872DDCULL,
        0x140872B20ULL,
        0x140873429ULL,
        [](SafetyHookContext& ctx) {
            if (ctx.r15 == 0) {
                return;
            }
            auto* wheelSim = *reinterpret_cast<fb::ClientRaceWheelComponentSimulation**>(ctx.r15 + 0x338);
            if (wheelSim != nullptr && *reinterpret_cast<void* const*>(wheelSim) != nullptr) {
                _mm_storeu_ps(ctx.xmm0.f32, wheelSim->contactPosition().simdValue);
            }
        },
        g_fxContactPosMidHook,
        "ClientFxComponent::contactPosition");

    if (!normalOk || !posOk) {
        if (normalOk) {
            g_fxContactNormalMidHook->reset();
        }
        ru::mem::PatchBytes(0x14154E9E0, &expectedNoop, sizeof(uintptr_t));
        ru::mem::PatchBytes(0x14154E958, &expectedFalse, sizeof(uintptr_t));
    }
}

} // namespace

void ApplyWheelAndFxInterpolation() {
    if (!ru::Config::Get().enableVehicleAndCamera) {
        ru::log::Info("WheelAndFxInterpolation: skipped (EnableVehicleAndCamera=false).");
        return;
    }

    ApplyWheelNfsPatches();
    ApplyRaceLightPatches();
    ApplyFxComponentPatches();

    ru::log::Info("WheelAndFxInterpolation: applied null-guarded WheelNFS, ClientRaceLightComponent, and ClientFxComponent hooks.");
}

} // namespace ru::interp
