// SPDX-License-Identifier: MIT
#include "interpolation/WheelAndFxInterpolation.h"

#include <cstddef>
#include <cstdint>

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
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

SafetyHookMid g_wheelGetStateMidHook{};
SafetyHookMid g_wheelRotationMidHook{};
SafetyHookMid g_wheelContactPosMidHook{};
SafetyHookMid g_lightBodyTransformMidHook{};
SafetyHookMid g_fxContactNormalMidHook{};
SafetyHookMid g_fxContactPosMidHook{};

void __fastcall hkRaceLightOnFrameInterpolationUpdate(
    ClientRaceLightComponentLayout* self,
    const fb::EntityUpdateInfo& /*updateInfo*/) {
    if (self == nullptr || self->m_vehicleComponent == nullptr) {
        return;
    }

    fb::LinearTransform interpBody;
    if (TryGetVehicleInterpolatedBodyTransform(self->m_vehicleComponent, interpBody)) {
        if (interpBody != self->m_bodyTransform.get()) {
            self->m_bodyTransform = interpBody;
        }
    }
}

void ApplyWheelNfsPatches() {
    // 1. Replace tire patch local position with computed contact position in fb::WheelNFS::getState.
    g_wheelGetStateMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x14057A4B9),
        [](SafetyHookContext& ctx) {
            if (ctx.rbx == 0) {
                return;
            }
            using ComputeContactPosFn = fb::Vec3&(__fastcall*)(void* wheel, fb::Vec3& retstr, float yPos);
            auto computeContactPos = reinterpret_cast<ComputeContactPosFn>(kFnWheelComputeContactPosition);

            auto& tirePatchLocalPos = *reinterpret_cast<fb::Vec3*>(&ctx.xmm1.f32[0]);
            fb::Vec3 contactPos;
            computeContactPos(reinterpret_cast<void*>(ctx.rbx), contactPos, tirePatchLocalPos.y);
            tirePatchLocalPos = contactPos;
        });

    // 2. Slerp wheel spin rotation alongside steering orientation in fb::WheelNFS::getFrameInterpolationState.
    g_wheelRotationMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x140579150),
        [](SafetyHookContext& ctx) {
            if (ctx.r8 == 0 || ctx.r9 == 0) {
                return;
            }
            const float factor = fb::clamp(ctx.xmm11.f32[0], 0.0f, 1.0f);
            const auto& prevRotation = *reinterpret_cast<const fb::Quat*>(ctx.r8 + 0x30);
            const auto& currRotation = *reinterpret_cast<const fb::Quat*>(ctx.r9 + 0x30);
            *reinterpret_cast<fb::Quat*>(&ctx.xmm9.f32[0]) = fb::slerp(prevRotation, currRotation, factor);
        });

    // 3. NOP redundant uninterpolated contact call at 0x1405794EC (8 bytes) and lerp contact position at 0x1405794F8.
    constexpr uint8_t kNop8[8] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    ru::mem::PatchBytes(0x1405794EC, kNop8, sizeof(kNop8));

    g_wheelContactPosMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x1405794F8),
        [](SafetyHookContext& ctx) {
            if (ctx.rdi == 0 || ctx.rbx == 0) {
                return;
            }
            const float factor = fb::clamp(ctx.xmm11.f32[0], 0.0f, 1.0f);
            const auto& prevContactPos = *reinterpret_cast<const fb::Vec*>(ctx.rdi + 0x60);
            const auto& currContactPos = *reinterpret_cast<const fb::Vec*>(ctx.rbx + 0x60);
            *reinterpret_cast<fb::Vec*>(&ctx.xmm0.f32[0]) = fb::VecLerp(prevContactPos, currContactPos, factor);
        });
}

void ApplyRaceLightPatches() {
    g_lightBodyTransformMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x140821686),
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
        });

    const uintptr_t expectedFalse = kFnReturnFalse;
    const uintptr_t patchedTrue   = kFnReturnTrue;
    ru::mem::PatchBytesVerified(
        0x141541268,
        &expectedFalse,
        &patchedTrue,
        sizeof(uintptr_t),
        "ClientRaceLightComponent::componentFrameInterpolationUpdateRequired");

    const uintptr_t expectedNoop  = kFnNoopStub;
    const uintptr_t patchedLightFn = reinterpret_cast<uintptr_t>(&hkRaceLightOnFrameInterpolationUpdate);
    ru::mem::PatchBytesVerified(
        0x1415412F0,
        &expectedNoop,
        &patchedLightFn,
        sizeof(uintptr_t),
        "ClientRaceLightComponent::onFrameInterpolationUpdate");
}

void ApplyFxComponentPatches() {
    const uintptr_t expectedFalse = kFnReturnFalse;
    const uintptr_t patchedTrue   = kFnReturnTrue;
    ru::mem::PatchBytesVerified(
        0x14154E958,
        &expectedFalse,
        &patchedTrue,
        sizeof(uintptr_t),
        "ClientFxComponent::componentFrameInterpolationUpdateRequired");

    const uintptr_t expectedNoop = kFnNoopStub;
    const uintptr_t patchedFxFn  = kFnFxOnPostPhysicsUpdateSync;
    ru::mem::PatchBytesVerified(
        0x14154E9E0,
        &expectedNoop,
        &patchedFxFn,
        sizeof(uintptr_t),
        "ClientFxComponent::onFrameInterpolationUpdate");

    g_fxContactNormalMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x140872D05),
        [](SafetyHookContext& ctx) {
            if (ctx.r15 == 0 || ctx.rbp == 0) {
                return;
            }
            auto* wheelSim = *reinterpret_cast<fb::ClientRaceWheelComponentSimulation**>(ctx.r15 + 0x338);
            if (wheelSim != nullptr && *reinterpret_cast<void* const*>(wheelSim) != nullptr) {
                *reinterpret_cast<fb::Vec*>(ctx.rbp - 0x40) = wheelSim->contactNormal();
            }
        });

    g_fxContactPosMidHook = safetyhook::create_mid(
        reinterpret_cast<void*>(0x140872DDC),
        [](SafetyHookContext& ctx) {
            if (ctx.r15 == 0) {
                return;
            }
            auto* wheelSim = *reinterpret_cast<fb::ClientRaceWheelComponentSimulation**>(ctx.r15 + 0x338);
            if (wheelSim != nullptr && *reinterpret_cast<void* const*>(wheelSim) != nullptr) {
                *reinterpret_cast<fb::Vec*>(&ctx.xmm0.f32[0]) = wheelSim->contactPosition();
            }
        });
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
