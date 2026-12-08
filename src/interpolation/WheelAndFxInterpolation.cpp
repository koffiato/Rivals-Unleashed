// SPDX-License-Identifier: MIT
#include "interpolation/WheelAndFxInterpolation.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "core/Config.h"
#include "core/HookTransaction.h"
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

constexpr uint8_t   kExpectedContactCall[8]         = {0xE8, 0x3F, 0xDE, 0xFF, 0xFF, 0x0F, 0x28, 0x00};
constexpr uint8_t   kNop8[8]                        = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};

constexpr uintptr_t kAddrSpawnRibbonRateDist        = 0x140206250ULL;
constexpr uintptr_t kAddrSpawnRibbonRateDistEnd     = 0x14020634CULL;
constexpr uint8_t   kSigSpawnRibbonRateDist[16]     = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};

constexpr uintptr_t kAddrRibbonSimulateFnBegin      = 0x1401D7D30ULL;
constexpr uintptr_t kAddrRibbonSimulateFnEnd        = 0x1401DDF02ULL;
constexpr uintptr_t kAddrRibbonSimulateUpdateAge    = 0x1401D8E6FULL;
constexpr uint8_t   kSigRibbonSimulateUpdateAge[12] = {
    0x41, 0x0F, 0x2F, 0xF1, 0xF3, 0x0F, 0x11, 0x74, 0x24, 0x58, 0x76, 0x12,
};
constexpr uintptr_t kAddrRibbonSimulateNormTime     = 0x1401DC7A0ULL;
constexpr uint8_t   kSigRibbonSimulateNormTime[12]  = {
    0x0F, 0x29, 0x4D, 0x00, 0x0F, 0x29, 0x85, 0x40, 0x01, 0x00, 0x00, 0x41,
};

constexpr uintptr_t kAddrRibbonBuilder1FnBegin      = 0x1401EA399ULL;
constexpr uintptr_t kAddrRibbonBuilder1FnEnd        = 0x1401EED31ULL;
constexpr uintptr_t kAddrRibbonBuilder1NormTime     = 0x1401EAF9DULL;
constexpr uint8_t   kSigRibbonBuilder1NormTime[12]  = {
    0x0F, 0xC6, 0xC0, 0x00, 0x0F, 0x29, 0x85, 0xC0, 0x06, 0x00, 0x00, 0x66,
};

constexpr uintptr_t kAddrRibbonBuilder2FnBegin      = 0x1401EEF16ULL;
constexpr uintptr_t kAddrRibbonBuilder2FnEnd        = 0x1401F332EULL;
constexpr uintptr_t kAddrRibbonBuilder2NormTime     = 0x1401EFB33ULL;
constexpr uint8_t   kSigRibbonBuilder2NormTime[12]  = {
    0x0F, 0xC6, 0xC0, 0x00, 0x0F, 0x29, 0x85, 0x90, 0x06, 0x00, 0x00, 0x66,
};

constexpr uint32_t  kEmittableTypeRibbon            = 0x12Cu;
constexpr float     kReferenceTick30Hz              = 1.0f / 30.0f;

constexpr uintptr_t kAddrTurboAccessoryFlagFnBegin  = 0x140872010ULL;
constexpr uintptr_t kAddrTurboAccessoryFlagFnEnd    = 0x140872630ULL;
constexpr uintptr_t kAddrTurboAccessoryFlagCheck    = 0x14087236CULL;
constexpr uint8_t   kExpectedTurboAccessoryFlagBytes[16] = {
    0x80, 0xBB, 0x09, 0x06, 0x00, 0x00, 0x00, 0x74,
    0x17, 0x80, 0xBB, 0x11, 0x06, 0x00, 0x00, 0x00,
};
constexpr uint8_t   kPatchedTurboAccessoryFlagBytes[16] = {
    0x80, 0xBB, 0x0A, 0x06, 0x00, 0x00, 0x00, 0x74,
    0x17, 0x80, 0xBB, 0x12, 0x06, 0x00, 0x00, 0x00,
};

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
ru::NoDestruct<SafetyHookInline> g_spawnRibbonRateDistHook{};
ru::NoDestruct<SafetyHookMid> g_ribbonLifetimeMidHook{};
ru::NoDestruct<SafetyHookMid> g_ribbonSimNormTimeMidHook{};
ru::NoDestruct<SafetyHookMid> g_ribbonBuild1NormTimeMidHook{};
ru::NoDestruct<SafetyHookMid> g_ribbonBuild2NormTimeMidHook{};
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

std::atomic<uint32_t> g_activeRibbonCalls{0};
std::atomic<uint32_t> g_activeLightCalls{0};
std::atomic<uint32_t> g_activeVehicleFxCalls{0};
std::atomic<bool>     g_turboAccessoryPatched{false};
std::atomic<bool>     g_wheelContactNopPatched{false};
std::atomic<bool>     g_raceLightVtablePatched{false};
std::atomic<bool>     g_fxVtablePatched{false};
std::atomic<bool>     g_vehicleFxPatchesApplied{false};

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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeLightCalls);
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
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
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

    // 2. Interpolate wheel spin rotation using unwrapped scalar spin angle (WheelState +0x28 / WheelNFS +0xC4)
    //    around the WheelNFS spin axis (+0x228; note +0x22C is steering axis). Avoids shortest-arc fb::slerp
    //    reversal above ~115 km/h (DeltaTheta > pi rad per 30 Hz tick) and guards against WheelNFS::reset
    //    (0x140580FF0) / Havok idle-wake stale prevState mismatches.
    constexpr uint8_t kExpectedWheelRotationBytes[7] = {0x48, 0x63, 0x81, 0x2C, 0x02, 0x00, 0x00};
    if (ru::hooks::VerifyPrologueBytes(
            0x140579150ULL,
            kExpectedWheelRotationBytes,
            sizeof(kExpectedWheelRotationBytes),
            "WheelNFS::getFrameInterpolationState(rot)")) {
        TryInstallVerifiedMidHook(
            0x140579150ULL,
            0x1405790F0ULL,
            0x140579562ULL,
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
                if (ctx.rcx == 0 || ctx.r8 == 0 || ctx.r9 == 0) {
                    return;
                }
                const float factor     = fb::clamp(ctx.xmm11.f32[0], 0.0f, 1.0f);
                const int32_t spinAxis = *reinterpret_cast<const int32_t*>(ctx.rcx + 0x228);
                const float prevAngle  = *reinterpret_cast<const float*>(ctx.r8 + 0x28);
                const float currAngle  = *reinterpret_cast<const float*>(ctx.r9 + 0x28);
                const float currAngVel = *reinterpret_cast<const float*>(ctx.r9 + 0x48);

                if (spinAxis >= 0 && spinAxis <= 2 &&
                    std::isfinite(prevAngle) && std::isfinite(currAngle) && std::isfinite(currAngVel)) {
                    const float rawDelta = currAngle - prevAngle;
                    const float maxStep  = std::fabs(currAngVel) * kReferenceTick30Hz;
                    const bool isResetOrStale =
                        (std::fabs(rawDelta) > maxStep * 1.25f + 0.15f) ||
                        (std::fabs(rawDelta) > 0.25f && (rawDelta * currAngVel) < -0.05f);
                    const double effectiveDelta = static_cast<double>(
                        isResetOrStale ? (currAngVel * kReferenceTick30Hz) : rawDelta);
                    const double interpAngle =
                        static_cast<double>(currAngle) - effectiveDelta * static_cast<double>(1.0f - factor);
                    const double halfAngle = interpAngle * 0.5;
                    alignas(16) float q[4] = {0.0f, 0.0f, 0.0f, static_cast<float>(std::cos(halfAngle))};
                    q[spinAxis] = static_cast<float>(std::sin(halfAngle));
                    _mm_storeu_ps(ctx.xmm9.f32, _mm_load_ps(q));
                    return;
                }

                const fb::Quat prevRotation(_mm_loadu_ps(reinterpret_cast<const float*>(ctx.r8 + 0x30)));
                const fb::Quat currRotation(_mm_loadu_ps(reinterpret_cast<const float*>(ctx.r9 + 0x30)));
                _mm_storeu_ps(ctx.xmm9.f32, fb::slerp(prevRotation, currRotation, factor).vec.simdValue);
            },
            g_wheelRotationMidHook,
            "WheelNFS::getFrameInterpolationState(rot)");
    }

    // 3. NOP redundant uninterpolated contact call at 0x1405794EC (8 bytes) and lerp contact position at 0x1405794F8.
    if (ru::mem::PatchBytesVerified(
            0x1405794ECULL,
            kExpectedContactCall,
            kNop8,
            sizeof(kNop8),
            "WheelNFS::getFrameInterpolationState(nopContactCall)")) {
        if (TryInstallVerifiedMidHook(
                0x1405794F8ULL,
                0x1405790F0ULL,
                0x140579562ULL,
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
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
            g_wheelContactNopPatched.store(true, std::memory_order_release);
        } else {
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
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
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
        return;
    }

    g_raceLightVtablePatched.store(true, std::memory_order_release);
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
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
            if (ctx.r15 == 0 || ctx.rbp == 0) {
                return;
            }
            auto* wheelSim = *reinterpret_cast<fb::ClientRaceWheelComponentSimulation**>(ctx.r15 + 0x338);
            if (wheelSim != nullptr && *reinterpret_cast<void* const*>(wheelSim) != nullptr) {
                const fb::Vec normal = wheelSim->contactNormal();
                *reinterpret_cast<fb::Vec*>(ctx.rbp - 0x40) = normal;
                _mm_storeu_ps(ctx.xmm5.f32, normal);
            }
        },
        g_fxContactNormalMidHook,
        "ClientFxComponent::contactNormal");

    const bool posOk = normalOk && TryInstallVerifiedMidHook(
        0x140872DDCULL,
        0x140872B20ULL,
        0x140873429ULL,
        [](SafetyHookContext& ctx) {
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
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
        return;
    }

    g_fxVtablePatched.store(true, std::memory_order_release);
}

struct RibbonDistInputs {
    const uint8_t* pool;
    uint32_t       maxCount;
    uint32_t       freeSlots;
    double         time;
    float          totalDist;
    float          prevTotalDist;
    float          lastRibbonDist;
    float          lastSpawnDir[4];
    float          moveDir[4];
    float          spawnRate;
    float          minCosAngle;
    uint32_t       angleSpawnCount;
};

// Pure-SEH readers isolated from C++ destructors so /W4 C2712 cannot trigger.
bool TryReadRibbonDistInputsSeh(
    const uint8_t* emitter,
    const uint8_t* moveDir,
    const uint8_t* state,
    RibbonDistInputs& out) noexcept {
    __try {
        if (emitter == nullptr || moveDir == nullptr || state == nullptr) {
            return false;
        }
        const uint8_t* pool = *reinterpret_cast<const uint8_t* const*>(emitter + 0xE0);
        if (pool == nullptr) {
            return false;
        }

        out.pool            = pool;
        out.maxCount        = *reinterpret_cast<const uint32_t*>(pool + 0x08);
        out.freeSlots       = *reinterpret_cast<const uint32_t*>(pool + 0x10);
        out.time            = *reinterpret_cast<const double*>(emitter + 0xF8);
        out.totalDist       = *reinterpret_cast<const float*>(emitter + 0x100);
        out.prevTotalDist   = *reinterpret_cast<const float*>(emitter + 0x104);
        out.lastRibbonDist  = *reinterpret_cast<const float*>(emitter + 0x10C);
        std::memcpy(out.lastSpawnDir, emitter + 0x120, sizeof(out.lastSpawnDir));
        std::memcpy(out.moveDir, moveDir, sizeof(out.moveDir));
        out.angleSpawnCount = *reinterpret_cast<const uint32_t*>(state + 0x00);
        out.spawnRate       = *reinterpret_cast<const float*>(state + 0x08);
        out.minCosAngle     = *reinterpret_cast<const float*>(state + 0x0C);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryReadRibbonSimTimingSeh(
    uintptr_t emitterAddr,
    uintptr_t rbpAddr,
    float& outScaledDt,
    float& outTimeScale) noexcept {
    __try {
        if (rbpAddr == 0 || emitterAddr == 0) {
            return false;
        }
        const uint8_t* tpl = *reinterpret_cast<const uint8_t* const*>(emitterAddr + 0x198);
        if (tpl == nullptr) {
            return false;
        }
        const uint8_t* tplData = *reinterpret_cast<const uint8_t* const*>(tpl + 0x08);
        if (tplData == nullptr) {
            return false;
        }
        if (*reinterpret_cast<const uint32_t*>(tplData + 0x4C) != kEmittableTypeRibbon) {
            return false;
        }
        const float scaledDt = *reinterpret_cast<const float*>(rbpAddr - 0x78);
        if (!std::isfinite(scaledDt)) {
            return false;
        }
        outScaledDt = scaledDt;
        outTimeScale = 1.0f;
        const float ts = *reinterpret_cast<const float*>(tplData + 0x44);
        if (std::isfinite(ts) && ts > 0.0f && ts < 1000.0f) {
            outTimeScale = ts;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsRibbonBuilderTemplateSeh(uintptr_t rbxAddr) noexcept {
    __try {
        if (rbxAddr == 0) {
            return false;
        }
        return *reinterpret_cast<const uint32_t*>(rbxAddr + 0x538) == kEmittableTypeRibbon;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint32_t __fastcall hkSpawnRibbonRateDist(void* emitterPtr, const void* moveDirPtr, void* statePtr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);

    auto* emitterBytes = static_cast<uint8_t*>(emitterPtr);
    const auto* moveDirBytes = static_cast<const uint8_t*>(moveDirPtr);
    auto* stateBytes = static_cast<uint8_t*>(statePtr);

    RibbonDistInputs in{};
    if (!TryReadRibbonDistInputsSeh(emitterBytes, moveDirBytes, stateBytes, in) ||
        !std::isfinite(in.spawnRate) ||
        !std::isfinite(in.totalDist) ||
        !std::isfinite(in.prevTotalDist) ||
        !std::isfinite(in.lastRibbonDist) ||
        !std::isfinite(in.minCosAngle) ||
        !std::isfinite(in.moveDir[0]) || !std::isfinite(in.moveDir[1]) || !std::isfinite(in.moveDir[2]) ||
        !std::isfinite(in.lastSpawnDir[0]) || !std::isfinite(in.lastSpawnDir[1]) || !std::isfinite(in.lastSpawnDir[2])) {
        return g_spawnRibbonRateDistHook->call<uint32_t>(emitterPtr, moveDirPtr, statePtr);
    }

    // Engage rate throttling only under real ring-buffer pool pressure so short-lived
    // speed-scaled ribbons retain their full authored vertex density.
    float effectiveRate = fb::clamp(in.spawnRate, 0.0f, 10000.0f);
    if (effectiveRate > 0.0f && in.maxCount > 8u) {
        const uint32_t reserveSlots = in.maxCount / 4u;
        if (in.freeSlots < reserveSlots) {
            const float rawScale =
                static_cast<float>(in.freeSlots) / static_cast<float>(reserveSlots);
            const float pressureScale = fb::clamp(rawScale, 0.05f, 1.0f);
            effectiveRate = (std::max)(0.5f, effectiveRate * pressureScale);
            *reinterpret_cast<float*>(stateBytes + 0x08) = effectiveRate;
        }
    }

    // Clamp stale m_lastRibbonDistance so newly spawned segments always start inside [prevPos, curPos].
    float lastRibbonDist = in.lastRibbonDist;
    if (effectiveRate > 0.0f) {
        const float step = 1.0f / effectiveRate;
        const float minValidLastDist = in.prevTotalDist - step * 0.999f;
        if (lastRibbonDist < minValidLastDist || in.totalDist < lastRibbonDist) {
            lastRibbonDist = (in.totalDist < lastRibbonDist) ? in.prevTotalDist : minValidLastDist;
            *reinterpret_cast<float*>(emitterBytes + 0x10C) = lastRibbonDist;
        }
    }

    // Engine bug at 0x1402062A6 called floorf(totalDist - lastRibbonDist) * spawnRate,
    // dropping to 0 spawns whenever frame distance < 1.0 m at >60 FPS. Multiply before floorf.
    uint32_t distCount = 0u;
    if (effectiveRate > 0.0f) {
        const float deltaDist = (std::max)(0.0f, in.totalDist - lastRibbonDist);
        const float rawCount = std::floor(deltaDist * effectiveRate);
        if (std::isfinite(rawCount) && rawCount > 0.0f) {
            distCount = static_cast<uint32_t>((std::min)(rawCount, 256.0f));
        }
    }
    *reinterpret_cast<uint32_t*>(stateBytes + 0x04) = distCount;

    const float lenSq =
        in.moveDir[0] * in.moveDir[0] +
        in.moveDir[1] * in.moveDir[1] +
        in.moveDir[2] * in.moveDir[2];
    const float dot =
        in.moveDir[0] * in.lastSpawnDir[0] +
        in.moveDir[1] * in.lastSpawnDir[1] +
        in.moveDir[2] * in.lastSpawnDir[2];

    uint32_t angleCount = in.angleSpawnCount;
    if (lenSq > 1e-6f && in.minCosAngle < 0.999999f && distCount == 0u && dot <= in.minCosAngle) {
        ++angleCount;
        *reinterpret_cast<uint32_t*>(stateBytes + 0x00) = angleCount;
    }

    if (angleCount > 0u || distCount > 0u) {
        std::memcpy(emitterBytes + 0x120, in.moveDir, sizeof(in.moveDir));
    }

    const uint32_t isFirst = (in.time == 0.0 && in.maxCount == in.freeSlots) ? 1u : 0u;
    return distCount + angleCount + isFirst;
}

void ClampBuilderRibbonNormTime(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);
    if (IsRibbonBuilderTemplateSeh(ctx.rbx)) {
        const float v = ctx.xmm0.f32[0];
        ctx.xmm0.f32[0] = std::isfinite(v) ? fb::clamp(v, 0.0f, 1.0f) : 1.0f;
    }
}

bool TryAddPdataVerifiedRibbonMidHook(
    ru::hooks::HookTransaction& tx,
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t targetAddr,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    const uint8_t* expectedBytes,
    size_t expectedLen,
    safetyhook::MidHookFn detour,
    const char* label) {
    if (!ru::mem::IsMemoryReadable(targetAddr, expectedLen) ||
        !VerifyPdataBoundsContaining(targetAddr, expectedBegin, expectedEnd)) {
        ru::log::Warn("WheelAndFxInterpolation: %s (0x%llX) failed .pdata verification; skipping.",
                      label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    return tx.AddMidVerified(slot, targetAddr, expectedBytes, expectedLen, detour, label);
}

void ApplyEmitterRibbonPatches() {
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeRibbonCalls, 200);

    const bool ribbonOk = tx.AddInlineVerified(
        g_spawnRibbonRateDistHook,
        kAddrSpawnRibbonRateDist,
        kAddrSpawnRibbonRateDistEnd,
        kSigSpawnRibbonRateDist,
        sizeof(kSigSpawnRibbonRateDist),
        reinterpret_cast<void*>(&hkSpawnRibbonRateDist),
        "Emitter::SpawnRibbonRate_dist",
        true);

    // Clamp EfNormTime ([rbp+0x140] -> [rbp+0x1050]) without touching raw culling age in [rbp+0x800]/[r14+0x70].
    const bool simNormOk = TryAddPdataVerifiedRibbonMidHook(
        tx,
        g_ribbonSimNormTimeMidHook,
        kAddrRibbonSimulateNormTime,
        kAddrRibbonSimulateFnBegin,
        kAddrRibbonSimulateFnEnd,
        kSigRibbonSimulateNormTime,
        sizeof(kSigRibbonSimulateNormTime),
        [](SafetyHookContext& ctx) {
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);
            for (int i = 0; i < 4; ++i) {
                const float v = ctx.xmm0.f32[i];
                ctx.xmm0.f32[i] = std::isfinite(v) ? fb::clamp(v, 0.0f, 1.0f) : 1.0f;
            }
        },
        "EmitterInstance::simulate(ribbonEfNormTimeClamp)");

    const bool build1NormOk = TryAddPdataVerifiedRibbonMidHook(
        tx,
        g_ribbonBuild1NormTimeMidHook,
        kAddrRibbonBuilder1NormTime,
        kAddrRibbonBuilder1FnBegin,
        kAddrRibbonBuilder1FnEnd,
        kSigRibbonBuilder1NormTime,
        sizeof(kSigRibbonBuilder1NormTime),
        &ClampBuilderRibbonNormTime,
        "RibbonBuilder::variant1(EfNormTimeClamp)");

    const bool build2NormOk = TryAddPdataVerifiedRibbonMidHook(
        tx,
        g_ribbonBuild2NormTimeMidHook,
        kAddrRibbonBuilder2NormTime,
        kAddrRibbonBuilder2FnBegin,
        kAddrRibbonBuilder2FnEnd,
        kSigRibbonBuilder2NormTime,
        sizeof(kSigRibbonBuilder2NormTime),
        &ClampBuilderRibbonNormTime,
        "RibbonBuilder::variant2(EfNormTimeClamp)");

    // Only extend ribbon UpdateAgeData lifetime when ALL THREE EfNormTime clamp hooks succeeded
    // so normalized alpha never exceeds 1.0 during shader/ribbon builds.
    const bool allNormOk = simNormOk && build1NormOk && build2NormOk;
    const bool lifetimeOk = allNormOk && TryAddPdataVerifiedRibbonMidHook(
        tx,
        g_ribbonLifetimeMidHook,
        kAddrRibbonSimulateUpdateAge,
        kAddrRibbonSimulateFnBegin,
        kAddrRibbonSimulateFnEnd,
        kSigRibbonSimulateUpdateAge,
        sizeof(kSigRibbonSimulateUpdateAge),
        [](SafetyHookContext& ctx) {
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);
            const float actualLifetime = ctx.xmm6.f32[0];
            float scaledDt = 0.0f;
            float timeScale = 1.0f;
            if (std::isfinite(actualLifetime) && actualLifetime > 0.0f &&
                TryReadRibbonSimTimingSeh(ctx.rdi, ctx.rbp, scaledDt, timeScale)) {
                const float refDt = kReferenceTick30Hz * timeScale;
                if (scaledDt > 1e-5f && scaledDt < refDt && actualLifetime > scaledDt) {
                    const float taper = fb::clamp((actualLifetime - scaledDt) / (refDt - scaledDt), 0.0f, 1.0f);
                    ctx.xmm6.f32[0] = actualLifetime + (refDt - scaledDt) * taper;
                }
            }
        },
        "EmitterInstance::simulate(ribbonLifetime30Hz)");

    bool turboFlagOk = false;
    if (ru::mem::IsMemoryReadable(kAddrTurboAccessoryFlagCheck, sizeof(kExpectedTurboAccessoryFlagBytes)) &&
        VerifyPdataBoundsContaining(kAddrTurboAccessoryFlagCheck, kAddrTurboAccessoryFlagFnBegin, kAddrTurboAccessoryFlagFnEnd)) {
        turboFlagOk = tx.AddBytePatchVerified(
            kAddrTurboAccessoryFlagCheck,
            kExpectedTurboAccessoryFlagBytes,
            kPatchedTurboAccessoryFlagBytes,
            sizeof(kExpectedTurboAccessoryFlagBytes),
            "ClientFxComponent::TurboAccessoryFlagCheck");
    } else {
        ru::log::Warn("WheelAndFxInterpolation: ClientFxComponent::TurboAccessoryFlagCheck failed .pdata check; skipping.");
    }

    if (!ribbonOk && !lifetimeOk && !simNormOk && !build1NormOk && !build2NormOk && !turboFlagOk) {
        ru::log::Warn("WheelAndFxInterpolation: emitter ribbon and Turbo accessory patches skipped.");
        return;
    }

    g_turboAccessoryPatched.store(turboFlagOk, std::memory_order_release);
    tx.Commit();
    ru::log::Info(
        "WheelAndFxInterpolation: applied ribbonSpawnRate (%s), lifetime30Hz (%s), normTimeClamp (%s/%s/%s), and TurboAccessoryActive (%s) fixes.",
        ribbonOk ? "OK" : "SKIPPED",
        lifetimeOk ? "OK" : "SKIPPED",
        simNormOk ? "OK" : "SKIPPED",
        build1NormOk ? "OK" : "SKIPPED",
        build2NormOk ? "OK" : "SKIPPED",
        turboFlagOk ? "OK" : "SKIPPED");
}

} // namespace

void ApplyWheelAndFxInterpolation() {
    ApplyEmitterRibbonPatches();

    if (!ru::Config::Get().enableVehicleAndCamera) {
        ru::log::Info("WheelAndFxInterpolation: vehicle/FX sync skipped (EnableVehicleAndCamera=false).");
        return;
    }

    ApplyWheelNfsPatches();
    ApplyRaceLightPatches();
    ApplyFxComponentPatches();
    g_vehicleFxPatchesApplied.store(true, std::memory_order_release);

    ru::log::Info("WheelAndFxInterpolation: applied null-guarded WheelNFS, ClientRaceLightComponent, and ClientFxComponent hooks.");
}

void ShutdownWheelAndFxInterpolation() {
    if (g_raceLightVtablePatched.exchange(false, std::memory_order_acq_rel)) {
        const uintptr_t patchedLightFn = reinterpret_cast<uintptr_t>(&hkRaceLightOnFrameInterpolationUpdate);
        const uintptr_t expectedNoop   = kFnNoopStub;
        const uintptr_t patchedTrue    = kFnReturnTrue;
        const uintptr_t expectedFalse  = kFnReturnFalse;
        ru::mem::PatchBytesVerified(
            0x1415412F0,
            &patchedLightFn,
            &expectedNoop,
            sizeof(uintptr_t),
            "ClientRaceLightComponent::onFrameInterpolationUpdate(revert)");
        ru::mem::PatchBytesVerified(
            0x141541268,
            &patchedTrue,
            &expectedFalse,
            sizeof(uintptr_t),
            "ClientRaceLightComponent::componentFrameInterpolationUpdateRequired(revert)");
    }

    if (g_fxVtablePatched.exchange(false, std::memory_order_acq_rel)) {
        const uintptr_t patchedFxFn   = kFnFxOnPostPhysicsUpdateSync;
        const uintptr_t expectedNoop  = kFnNoopStub;
        const uintptr_t patchedTrue   = kFnReturnTrue;
        const uintptr_t expectedFalse = kFnReturnFalse;
        ru::mem::PatchBytesVerified(
            0x14154E9E0,
            &patchedFxFn,
            &expectedNoop,
            sizeof(uintptr_t),
            "ClientFxComponent::onFrameInterpolationUpdate(revert)");
        ru::mem::PatchBytesVerified(
            0x14154E958,
            &patchedTrue,
            &expectedFalse,
            sizeof(uintptr_t),
            "ClientFxComponent::componentFrameInterpolationUpdateRequired(revert)");
    }

    if (*g_spawnRibbonRateDistHook) {
        g_spawnRibbonRateDistHook->disable();
    }
    if (*g_ribbonLifetimeMidHook) {
        g_ribbonLifetimeMidHook->disable();
    }
    if (*g_ribbonSimNormTimeMidHook) {
        g_ribbonSimNormTimeMidHook->disable();
    }
    if (*g_ribbonBuild1NormTimeMidHook) {
        g_ribbonBuild1NormTimeMidHook->disable();
    }
    if (*g_ribbonBuild2NormTimeMidHook) {
        g_ribbonBuild2NormTimeMidHook->disable();
    }
    if (g_turboAccessoryPatched.exchange(false, std::memory_order_acq_rel)) {
        ru::mem::PatchBytesVerified(
            kAddrTurboAccessoryFlagCheck,
            kPatchedTurboAccessoryFlagBytes,
            kExpectedTurboAccessoryFlagBytes,
            sizeof(kExpectedTurboAccessoryFlagBytes),
            "ClientFxComponent::TurboAccessoryFlagCheck(revert)");
    }

    const bool hadVehicleFx = g_vehicleFxPatchesApplied.exchange(false, std::memory_order_acq_rel);
    if (hadVehicleFx) {
        if (*g_wheelGetStateMidHook) {
            g_wheelGetStateMidHook->disable();
        }
        if (*g_wheelRotationMidHook) {
            g_wheelRotationMidHook->disable();
        }
        if (*g_wheelContactPosMidHook) {
            g_wheelContactPosMidHook->disable();
        }
        if (*g_lightBodyTransformMidHook) {
            g_lightBodyTransformMidHook->disable();
        }
        if (*g_fxContactNormalMidHook) {
            g_fxContactNormalMidHook->disable();
        }
        if (*g_fxContactPosMidHook) {
            g_fxContactPosMidHook->disable();
        }
    }

    const bool ribbonDrained    = ru::hooks::DrainActiveCalls(g_activeRibbonCalls, 200);
    const bool lightDrained     = ru::hooks::DrainActiveCalls(g_activeLightCalls, 200);
    const bool vehicleFxDrained = ru::hooks::DrainActiveCalls(g_activeVehicleFxCalls, 200);

    if (ribbonDrained) {
        g_spawnRibbonRateDistHook->reset();
        g_ribbonLifetimeMidHook->reset();
        g_ribbonSimNormTimeMidHook->reset();
        g_ribbonBuild1NormTimeMidHook->reset();
        g_ribbonBuild2NormTimeMidHook->reset();
    }

    if (hadVehicleFx) {
        if (vehicleFxDrained) {
            g_wheelGetStateMidHook->reset();
            g_wheelRotationMidHook->reset();
            g_wheelContactPosMidHook->reset();
            g_fxContactNormalMidHook->reset();
            g_fxContactPosMidHook->reset();
        }
        if (lightDrained) {
            g_lightBodyTransformMidHook->reset();
        }
    }

    if (g_wheelContactNopPatched.exchange(false, std::memory_order_acq_rel)) {
        ru::mem::PatchBytesVerified(
            0x1405794ECULL,
            kNop8,
            kExpectedContactCall,
            sizeof(kExpectedContactCall),
            "WheelNFS::getFrameInterpolationState(restoreContactCall)");
    }
}

} // namespace ru::interp
