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
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"
#include "interpolation/VehicleInterpolation.h"
#include "safetyhook.hpp"

namespace ru::interp {

namespace {

constexpr uintptr_t kFnReturnFalse                  = 0x14030A0B0ULL;
constexpr uintptr_t kFnReturnTrue                   = 0x140759840ULL;
constexpr uintptr_t kFnNoopStub                     = 0x140169F90ULL;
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

// Body chunks of EmitterQuadRenderer::buildVerticesPerPixel (0x1401EA2D0) & buildVerticesPerVertex (0x1401EEE50)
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

// ClientFxComponentProxy::updateTurboAndAccessoryEffects (rcx = ClientFxComponentProxy*, rbx = [rcx+0xB8] ClientFxComponent*)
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
ru::NoDestruct<SafetyHookMid> g_wheelSteerSmoothMidHook{};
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

// RaceVehicle::updateWheelVisuals (.pdata 0x14058BD99..0x14058C01B):
// Both front wheels (r14d == 0 FL, 1 FR) share a single smoothing float [rdi+0x29C] with
// fixed 0.65/0.35 IIR weights (no dt scaling), giving FR 65% more turn than FL on step inputs.
constexpr uintptr_t kAddrWheelSteerFnBegin      = 0x14058BD99ULL;
constexpr uintptr_t kAddrWheelSteerFnEnd        = 0x14058C01BULL;
constexpr uintptr_t kAddrWheelSteerSmoothSite   = 0x14058BF2AULL;
constexpr uintptr_t kAddrWheelSteerSmoothResume = 0x14058BF49ULL;

struct WheelSteerState {
    uintptr_t vehicle{0};
    uintptr_t wheel[2]{0, 0};
    float     prevSteer[2]{0.0f, 0.0f};
    uint32_t  lastEpoch[2]{0, 0};
};

SRWLOCK         g_wheelSteerLock  = SRWLOCK_INIT;
WheelSteerState g_wheelSteerTable[16]{};
uint32_t        g_wheelSteerEpoch = 0u;

void ResetWheelSteerTable() noexcept {
    AcquireSRWLockExclusive(&g_wheelSteerLock);
    std::memset(g_wheelSteerTable, 0, sizeof(g_wheelSteerTable));
    g_wheelSteerEpoch = 0u;
    ReleaseSRWLockExclusive(&g_wheelSteerLock);
}

void OnWheelSteerSmoothMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
    const uint32_t wheelIdx = static_cast<uint32_t>(ctx.r14 & 0xFFFFFFFFULL);
    if (wheelIdx >= 2u || ctx.rdi == 0ULL || ctx.rbx == 0ULL) {
        return;
    }
    const float rawSteer = ctx.xmm6.f32[0];
    if (!std::isfinite(rawSteer)) {
        return;
    }
    const float dt = ctx.xmm11.f32[0];
    const float decay = (std::isfinite(dt) && dt >= 0.0f)
        ? std::pow(0.65f, fb::clamp(dt * 30.0f, 0.0f, 4.0f))
        : 0.65f;

    float smoothed = rawSteer;
    AcquireSRWLockExclusive(&g_wheelSteerLock);
    if (wheelIdx == 0u) {
        ++g_wheelSteerEpoch;
    }
    const uint32_t epoch = g_wheelSteerEpoch;

    size_t slotIdx = 16u;
    size_t emptyIdx = 16u;
    size_t oldestIdx = 0u;
    uint32_t oldestAge = 0u;
    for (size_t i = 0u; i < 16u; ++i) {
        if (g_wheelSteerTable[i].vehicle == ctx.rdi) {
            slotIdx = i;
            break;
        }
        if (g_wheelSteerTable[i].vehicle == 0ULL) {
            if (emptyIdx >= 16u) {
                emptyIdx = i;
            }
        } else {
            const uint32_t newest = (std::max)(g_wheelSteerTable[i].lastEpoch[0], g_wheelSteerTable[i].lastEpoch[1]);
            const uint32_t age = epoch - newest;
            if (age >= oldestAge) {
                oldestAge = age;
                oldestIdx = i;
            }
        }
    }
    if (slotIdx >= 16u) {
        slotIdx = (emptyIdx < 16u) ? emptyIdx : oldestIdx;
        g_wheelSteerTable[slotIdx] = WheelSteerState{};
        g_wheelSteerTable[slotIdx].vehicle = ctx.rdi;
    }

    auto& entry = g_wheelSteerTable[slotIdx];
    const uint32_t age = epoch - entry.lastEpoch[wheelIdx];
    const bool hasValidPrev =
        (entry.wheel[wheelIdx] == ctx.rbx) &&
        (age <= 64u) &&
        std::isfinite(entry.prevSteer[wheelIdx]);
    const float prev = hasValidPrev ? entry.prevSteer[wheelIdx] : rawSteer;
    smoothed = prev * decay + rawSteer * (1.0f - decay);
    entry.wheel[wheelIdx]     = ctx.rbx;
    entry.prevSteer[wheelIdx] = smoothed;
    entry.lastEpoch[wheelIdx] = epoch;
    ReleaseSRWLockExclusive(&g_wheelSteerLock);

    ctx.xmm6.f32[0] = smoothed;
    ctx.rip = kAddrWheelSteerSmoothResume;
}

bool TryInstallVerifiedMidHook(
    uintptr_t targetAddr,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    safetyhook::MidHookFn callback,
    ru::NoDestruct<SafetyHookMid>& outHook,
    const char* label) {
    if (!ru::mem::IsMemoryReadable(targetAddr, 16) ||
        !ru::hooks::VerifyFunctionPdataContaining(targetAddr, expectedBegin, expectedEnd, label, true)) {
        ru::log::Warn("WheelAndFxInterpolation: %s (0x%llX) failed .pdata verification; skipping.",
                      label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    ru::hooks::HookTransaction tx;
    if (!tx.AddMid(outHook, targetAddr, callback, label)) {
        return false;
    }
    tx.Commit();
    return true;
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

    // 4. Fix RaceVehicle::updateWheelVisuals (0x14058BF2A) shared FL/FR smoothing state and dt scaling.
    {
        static constexpr uint8_t kSigWheelSteerSmooth[16] = {
            0xF3, 0x0F, 0x10, 0x8F, 0x9C, 0x02, 0x00, 0x00, // movss  xmm1, dword ptr [rdi + 0x29c]
            0x0F, 0x28, 0xC6,                               // movaps xmm0, xmm6
            0xF3, 0x41, 0x0F, 0x59, 0xC2,                   // mulss  xmm0, xmm10
        };
        static constexpr uint8_t kSigWheelSteerResume[4] = {
            0x80, 0x7F, 0x0D, 0x00,                         // cmp byte ptr [rdi + 0xd], 0
        };
        const bool pdataOk = ru::hooks::VerifyFunctionPdataContaining(
            kAddrWheelSteerSmoothSite,
            kAddrWheelSteerFnBegin,
            kAddrWheelSteerFnEnd,
            "RaceVehicle::updateWheelVisuals",
            true);
        const bool resumeOk =
            ru::mem::IsMemoryReadable(kAddrWheelSteerSmoothResume, sizeof(kSigWheelSteerResume)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrWheelSteerSmoothResume),
                kSigWheelSteerResume,
                sizeof(kSigWheelSteerResume)) == 0;
        if (pdataOk && resumeOk) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeVehicleFxCalls, 200);
            if (tx.AddMidVerified(
                    g_wheelSteerSmoothMidHook,
                    kAddrWheelSteerSmoothSite,
                    kSigWheelSteerSmooth,
                    sizeof(kSigWheelSteerSmooth),
                    &OnWheelSteerSmoothMid,
                    "RaceVehicle::updateWheelVisuals(FL/FR steer smoothing)")) {
                tx.Commit();
                ru::log::Info("WheelAndFxInterpolation: installed per-wheel FL/FR steer smoothing fix at 0x%llX.",
                              static_cast<unsigned long long>(kAddrWheelSteerSmoothSite));
            } else {
                tx.Rollback();
                ru::log::Warn("WheelAndFxInterpolation: failed to install FL/FR steer smoothing fix.");
            }
        } else {
            ru::log::Warn("WheelAndFxInterpolation: .pdata or resume mismatch for RaceVehicle::updateWheelVisuals.");
        }
    }
}

void ApplyRaceLightPatches() {
    TryInstallVerifiedMidHook(
        0x140821686ULL,
        0x14082160DULL,
        0x140821DF7ULL,
        [](SafetyHookContext& ctx) {
            ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeLightCalls);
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

// Targeted ClientFxComponent::onFrameInterpolationUpdate replacement:
// Refreshes m_bodyTransform (+0x5C0), active steady-state ClientFxComponentProxy transforms (0x140870AF0),
// and wheel-surface emitter anchor transforms (0x140872B20) at render FPS WITHOUT double-stepping
// ClientFxComponent::updateStates (+0x600 at 2.0x), running per-frame EntityIterator weather queries,
// or clearing one-shot event trigger flags (+0x617..+0x619) / PrevActive latches (+0x60F..+0x616).
bool CopyFxBodyTransformAndCheckFarSeh(void* self, void*& outVehicleEntity, bool& outTooFar, bool& outCanUpdateProxies) noexcept {
    outVehicleEntity    = nullptr;
    outTooFar           = true;
    outCanUpdateProxies = false;
    const auto selfAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return false;
    }
    __try {
        const uintptr_t raceVehComp = *reinterpret_cast<const uintptr_t*>(selfAddr + 0x198ULL);
        if (!ru::seh::IsPlausibleUserPtr(raceVehComp)) {
            return false;
        }
        const uintptr_t spatialBuf = *reinterpret_cast<const uintptr_t*>(raceVehComp + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(spatialBuf)) {
            return false;
        }
        const uint8_t compIdx = *reinterpret_cast<const uint8_t*>(raceVehComp + 0x18ULL);
        const uint8_t c9      = *reinterpret_cast<const uint8_t*>(spatialBuf + 9ULL);
        const uint8_t c10     = *reinterpret_cast<const uint8_t*>(spatialBuf + 10ULL);
        const uint32_t packed = *reinterpret_cast<const uint32_t*>(spatialBuf + 0x14ULL + static_cast<size_t>(compIdx) * 0x10ULL) >> 18U;
        const size_t vecIdx   = (static_cast<int8_t>(packed & 0xFFU) == -1)
            ? (static_cast<size_t>(c10) * 4U + 1U + static_cast<size_t>(c9))
            : (static_cast<size_t>(c9) + 5U + (static_cast<size_t>(c10) + static_cast<size_t>(packed & 0xFFU)) * 4U);

        const auto* srcMat = reinterpret_cast<const uint8_t*>(spatialBuf + vecIdx * 0x10ULL);
        auto* dstMat       = reinterpret_cast<uint8_t*>(selfAddr + 0x5C0ULL);
        std::memcpy(dstMat, srcMat, 64U);

        if (*reinterpret_cast<const uint8_t*>(raceVehComp + 0x75CULL) != 0U) {
            return false;
        }

        using GetOwnerEntityFn = void*(__fastcall*)(void*);
        void* vehEnt = reinterpret_cast<GetOwnerEntityFn>(0x1403ADC00ULL)(reinterpret_cast<void*>(raceVehComp));
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vehEnt))) {
            return false;
        }
        outVehicleEntity = vehEnt;

        // Match 0x14086D060's 150 m (22500.0 sq) distance cull against local player vehicle.
        outTooFar = false;
        const uintptr_t localVeh = *reinterpret_cast<const uintptr_t*>(0x141D89B58ULL);
        if (ru::seh::IsPlausibleUserPtr(localVeh)) {
            const uintptr_t localBuf = *reinterpret_cast<const uintptr_t*>(localVeh + 0x38ULL);
            if (ru::seh::IsPlausibleUserPtr(localBuf)) {
                const uint8_t l9  = *reinterpret_cast<const uint8_t*>(localBuf + 9ULL);
                const uint8_t l10 = *reinterpret_cast<const uint8_t*>(localBuf + 10ULL);
                const auto* lp    = reinterpret_cast<const float*>(
                    localBuf + (static_cast<size_t>(l9) + (static_cast<size_t>(l10) + 1U) * 4U) * 0x10ULL);
                const auto* bp    = reinterpret_cast<const float*>(selfAddr + 0x5F0ULL);
                const float dx = lp[0] - bp[0];
                const float dy = lp[1] - bp[1];
                const float dz = lp[2] - bp[2];
                if ((dx * dx + dy * dy + dz * dz) > 22500.0f) {
                    outTooFar = true;
                }
            }
        }

        const uint8_t fxEnabled = *reinterpret_cast<const uint8_t*>(selfAddr + 0x190ULL);
        const uintptr_t vehState = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(vehEnt) + 0x3E8ULL);
        if (fxEnabled != 0U && ru::seh::IsPlausibleUserPtr(vehState) &&
            *reinterpret_cast<const int32_t*>(vehState + 0x120ULL) != 5) {
            // Only refresh proxy transforms when all 8 active flags (+0x607..+0x60E) match their
            // PrevActive latches (+0x60F..+0x616) and no one-shot backfire event flags (+0x617..+0x619)
            // are pending, so sim-tick transitions and one-shot backfires are left solely to slot 44.
            uint64_t activeFlags = 0;
            uint64_t prevFlags   = 0;
            std::memcpy(&activeFlags, reinterpret_cast<const void*>(selfAddr + 0x607ULL), sizeof(uint64_t));
            std::memcpy(&prevFlags,   reinterpret_cast<const void*>(selfAddr + 0x60FULL), sizeof(uint64_t));
            const uint8_t oneShot0 = *reinterpret_cast<const uint8_t*>(selfAddr + 0x617ULL);
            const uint8_t oneShot1 = *reinterpret_cast<const uint8_t*>(selfAddr + 0x618ULL);
            const uint8_t oneShot2 = *reinterpret_cast<const uint8_t*>(selfAddr + 0x619ULL);
            outCanUpdateProxies = (activeFlags == prevFlags) &&
                                  (oneShot0 == 0U) && (oneShot1 == 0U) && (oneShot2 == 0U);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outVehicleEntity    = nullptr;
        outTooFar           = true;
        outCanUpdateProxies = false;
        return false;
    }
}

void __fastcall hkFxOnFrameInterpolationUpdate(void* self, const fb::EntityUpdateInfo& /*info*/) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVehicleFxCalls);
    void* vehicleEntity     = nullptr;
    bool tooFar             = true;
    bool canUpdateProxies   = false;
    if (!CopyFxBodyTransformAndCheckFarSeh(self, vehicleEntity, tooFar, canUpdateProxies)) {
        return;
    }

    if (canUpdateProxies) {
        const auto selfAddr = reinterpret_cast<uintptr_t>(self);
        uintptr_t beginPtr = 0;
        uintptr_t endPtr   = 0;
        if (ru::seh::SafeReadPtr(selfAddr + 0x38ULL, beginPtr) &&
            ru::seh::SafeReadPtr(selfAddr + 0x40ULL, endPtr) &&
            ru::seh::IsPlausibleUserPtr(beginPtr) &&
            endPtr >= beginPtr && ((endPtr - beginPtr) & 0xFULL) == 0ULL &&
            (endPtr - beginPtr) <= 64U * 16U) {
            // ClientFxComponentProxy::update (0x140870AF0) takes (proxy*, bool tooFar);
            // passing garbage in DL trips `test r13b, r13b; jne 0x140871bbe` and skips exhaust/NOS/turbo FX.
            using ProxyUpdateFn = void(__fastcall*)(void*, uint8_t);
            auto proxyUpdate = reinterpret_cast<ProxyUpdateFn>(0x140870AF0ULL);
            const uint8_t tooFarArg = tooFar ? 1U : 0U;
            for (uintptr_t it = beginPtr; it != endPtr; it += 16ULL) {
                uintptr_t proxyPtr = 0;
                if (ru::seh::SafeReadPtr(it, proxyPtr) && ru::seh::IsPlausibleUserPtr(proxyPtr)) {
                    proxyUpdate(reinterpret_cast<void*>(proxyPtr), tooFarArg);
                }
            }
        }
    }

    if (!tooFar && vehicleEntity != nullptr) {
        using UpdateWheelSurfaceFxFn = void(__fastcall*)(void*, void*);
        reinterpret_cast<UpdateWheelSurfaceFxFn>(0x140872B20ULL)(self, vehicleEntity);
    }
}

void ApplyFxComponentPatches() {
    if (!ru::hooks::VerifyFunctionPdata(0x140870AF0ULL, 0x140871C11ULL, "WheelAndFx::FxProxyUpdate", true) ||
        !ru::hooks::VerifyFunctionPdata(0x140872B20ULL, 0x140873429ULL, "WheelAndFx::FxWheelSurface", true)) {
        ru::log::Warn("WheelAndFxInterpolation: ClientFxComponent helper .pdata mismatch; skipping FX VFI.");
        return;
    }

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
    const uintptr_t patchedFxFn  = reinterpret_cast<uintptr_t>(&hkFxOnFrameInterpolationUpdate);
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
        if (normalOk && *g_fxContactNormalMidHook) {
            (void)g_fxContactNormalMidHook->disable();
            if (ru::hooks::DrainActiveCalls(g_activeVehicleFxCalls, 200)) {
                g_fxContactNormalMidHook->reset();
            }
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
        !ru::hooks::VerifyFunctionPdataContaining(targetAddr, expectedBegin, expectedEnd, label, true)) {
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
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrTurboAccessoryFlagCheck,
            kAddrTurboAccessoryFlagFnBegin,
            kAddrTurboAccessoryFlagFnEnd,
            "ClientFxComponent::TurboAccessoryFlagCheck",
            true)) {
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

// ============================================================================
// High-FPS Particle Simulation Fixes (Slice #89 Bugs #2, #3, #4)
// ============================================================================
// - Bug #3: EmitterInstance::postStep (0x140209BE1) increments m_frameCount (+0xF0) by +1 per
//   render frame regardless of dt, cutting off LifetimeFrameCount emitters 2x/4x early.
// - Bug #4: Ribbon (0x1401DDE34), QuadPoint (0x1401E3DF4), and Mesh (0x1401EA1FE) smooth
//   bounding center (+0x90) using raw 0.95/0.05 EMA per render frame instead of powf(0.95, dt*30).
// - Bug #2: PtTurbulance NoiseType==0 (Ribbon 0x1401DD1A1, QuadPoint 0x1401E31C3, Mesh 0x1401E92DD)
//   integrates per-frame white noise with raw dt, shrinking RMS by sqrt(30/FPS); compensate the
//   instant-velocity channel by 1/sqrt(dt*30) while leaving the quantizedDt force channel untouched.

constexpr uintptr_t kAddrEmitterPostStepBegin     = 0x140209BB2ULL;
constexpr uintptr_t kAddrEmitterPostStepEnd       = 0x140209C35ULL;
constexpr uintptr_t kAddrEmitterLifetimeFrameSite = 0x140209BE1ULL;

constexpr uintptr_t kAddrRibbonSimEnd             = 0x1401DDF02ULL;
constexpr uintptr_t kAddrQuadSimBegin             = 0x1401DDF10ULL;
constexpr uintptr_t kAddrQuadSimEnd               = 0x1401E3EC2ULL;
constexpr uintptr_t kAddrMeshSimBegin             = 0x1401E3ED0ULL;
constexpr uintptr_t kAddrMeshSimEnd               = 0x1401EA2CFULL;

constexpr uintptr_t kAddrRibbonBboxEmaSite        = 0x1401DDE34ULL;
constexpr uintptr_t kAddrQuadBboxEmaSite          = 0x1401E3DF4ULL;
constexpr uintptr_t kAddrMeshBboxEmaSite          = 0x1401EA1FEULL;

constexpr uintptr_t kAddrRibbonTurbWhiteSite      = 0x1401DD1A1ULL;
constexpr uintptr_t kAddrRibbonTurbWhiteResume    = 0x1401DD320ULL;
constexpr uintptr_t kAddrQuadTurbWhiteSite        = 0x1401E31C3ULL;
constexpr uintptr_t kAddrQuadTurbWhiteResume      = 0x1401E333CULL;
constexpr uintptr_t kAddrMeshTurbWhiteSite        = 0x1401E92DDULL;
constexpr uintptr_t kAddrMeshTurbWhiteResume      = 0x1401E945FULL;

// EmitterQuadRenderer::dispatchVisibleWorkers (.pdata 0x1402044E8..0x1402047EA):
// EmittableAlignment_MotionStretch (case 0x6a in buildVerticesPerPixel/Vertex) reads
// workerJobData+0x80 (timeScale * realDt) and EmitterView[i]+0x80..+0xBF (prevToCurrCamMatrix)
// exclusively, causing rain/snow/spark streaks to shrink to 30/FPS length at high FPS.
constexpr uintptr_t kAddrMotionStretchFnBegin     = 0x1402044E8ULL;
constexpr uintptr_t kAddrMotionStretchFnEnd       = 0x1402047EAULL;
constexpr uintptr_t kAddrMotionStretchSite        = 0x140204599ULL;
constexpr size_t    kEmitterViewStride            = 0x170ULL;
constexpr size_t    kEmitterViewPrevToCurrOff     = 0x80ULL;
constexpr size_t    kEmitterViewCountOff          = 0xB80ULL;

ru::NoDestruct<SafetyHookMid> g_emitterLifetimeFramesHook{};
ru::NoDestruct<SafetyHookMid> g_ribbonBboxEmaHook{};
ru::NoDestruct<SafetyHookMid> g_quadBboxEmaHook{};
ru::NoDestruct<SafetyHookMid> g_meshBboxEmaHook{};
ru::NoDestruct<SafetyHookMid> g_ribbonTurbWhiteNoiseHook{};
ru::NoDestruct<SafetyHookMid> g_quadTurbWhiteNoiseHook{};
ru::NoDestruct<SafetyHookMid> g_meshTurbWhiteNoiseHook{};
ru::NoDestruct<SafetyHookMid> g_motionStretchDispatchHook{};

bool SafeReadVec4F32(uintptr_t addr, float out[4]) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(addr), 16u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadMat4x4F32(uintptr_t addr, float out[16]) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(addr), 64u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteMat4x4F32(uintptr_t addr, const float in[16]) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        std::memcpy(reinterpret_cast<void*>(addr), in, 64u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ExtrapolateRigidCamMatrix(uintptr_t matAddr, float factor) noexcept {
    float m[16]{};
    if (!SafeReadMat4x4F32(matAddr, m)) {
        return;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i])) {
            return;
        }
    }

    // Validate 3x3 upper-left rotation rows are orthonormal with positive determinant.
    const float r0Sq = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
    const float r1Sq = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
    const float r2Sq = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
    if (r0Sq < 0.95f || r0Sq > 1.05f ||
        r1Sq < 0.95f || r1Sq > 1.05f ||
        r2Sq < 0.95f || r2Sq > 1.05f) {
        return;
    }
    const float det =
        m[0] * (m[5] * m[10] - m[6] * m[9]) -
        m[1] * (m[4] * m[10] - m[6] * m[8]) +
        m[2] * (m[4] * m[9]  - m[5] * m[8]);
    if (det < 0.90f || det > 1.10f) {
        return;
    }

    // Camera-cut guard on 1-frame translation (row 3: m[12..14]).
    const float tSq = m[12] * m[12] + m[13] * m[13] + m[14] * m[14];
    if (tSq > 25.0f) { // > 5 m in one frame -> cut/teleport
        return;
    }

    // Extract unit quaternion (qw >= 0) from 3x3 rotation matrix R.
    // Because trace > 2.8 for all small per-frame rotations (theta <= 0.35 rad),
    // trace > 0 holds cleanly; reject large single-frame jumps as camera cuts.
    const float trace = m[0] + m[5] + m[10];
    if (trace < 2.75f) { // cos(theta) = (trace - 1) / 2 < 0.875 => theta > ~29 deg -> cut
        return;
    }
    const float s = 2.0f * std::sqrt((std::max)(1.0f + trace, 1e-6f));
    float qw = 0.25f * s;
    float qx = (m[9] - m[6]) / s;
    float qy = (m[2] - m[8]) / s;
    float qz = (m[4] - m[1]) / s;
    const float qLen = std::sqrt(qw * qw + qx * qx + qy * qy + qz * qz);
    if (qLen < 1e-6f) {
        return;
    }
    qw /= qLen;
    qx /= qLen;
    qy /= qLen;
    qz /= qLen;

    const float sinHalf = std::sqrt(qx * qx + qy * qy + qz * qz);
    const float halfAngle = std::atan2(sinHalf, qw);
    const float theta = 2.0f * halfAngle;
    if (theta > 0.35f) { // > ~20 deg in one frame -> camera cut
        return;
    }
    if (theta < 1e-5f && tSq < 1e-10f) {
        return; // static camera / identity
    }

    if (sinHalf > 1e-6f) {
        const float scaledTheta = (std::min)(theta * factor, 0.60f);
        const float newHalf = 0.5f * scaledTheta;
        const float newCos  = std::cos(newHalf);
        const float newSin  = std::sin(newHalf) / sinHalf;
        const float nx = qx * newSin;
        const float ny = qy * newSin;
        const float nz = qz * newSin;

        const float xx = nx * nx;
        const float yy = ny * ny;
        const float zz = nz * nz;
        const float xy = nx * ny;
        const float xz = nx * nz;
        const float yz = ny * nz;
        const float wx = newCos * nx;
        const float wy = newCos * ny;
        const float wz = newCos * nz;

        // Exact inverse of the Shepperd extraction above (preserves R^k regardless of row/col convention).
        m[0]  = 1.0f - 2.0f * (yy + zz);
        m[1]  = 2.0f * (xy - wz);
        m[2]  = 2.0f * (xz + wy);
        m[4]  = 2.0f * (xy + wz);
        m[5]  = 1.0f - 2.0f * (xx + zz);
        m[6]  = 2.0f * (yz - wx);
        m[8]  = 2.0f * (xz - wy);
        m[9]  = 2.0f * (yz + wx);
        m[10] = 1.0f - 2.0f * (xx + yy);
    }

    m[12] *= factor;
    m[13] *= factor;
    m[14] *= factor;

    (void)SafeWriteMat4x4F32(matAddr, m);
}

void OnMotionStretchDispatchMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);
    if (ctx.rcx == 0ULL || ctx.r15 == 0ULL || ctx.rdi == 0ULL) {
        return;
    }
    float realDt = 0.0f;
    float timeScale = 0.0f;
    if (!ru::seh::SafeReadF32(ctx.rcx + 0x210ULL, realDt) ||
        !ru::seh::SafeReadF32(ctx.r15 + 0x3A18ULL, timeScale)) {
        return;
    }
    if (!std::isfinite(realDt) || !std::isfinite(timeScale) ||
        timeScale <= 1e-4f || realDt <= 1e-4f || realDt >= kReferenceTick30Hz) {
        return;
    }
    const float factor = fb::clamp(kReferenceTick30Hz / realDt, 1.0f, 12.0f);
    if (factor <= 1.001f) {
        return;
    }
    ctx.xmm7.f32[0] = (timeScale * realDt) * factor;

    uint8_t viewCount = 0u;
    if (ru::seh::SafeReadU8(ctx.rdi + kEmitterViewCountOff, viewCount)) {
        const uint32_t count = (std::min)(static_cast<uint32_t>(viewCount), 8u);
        for (uint32_t i = 0u; i < count; ++i) {
            const uintptr_t matAddr = ctx.rdi + (static_cast<uintptr_t>(i) * kEmitterViewStride) + kEmitterViewPrevToCurrOff;
            ExtrapolateRigidCamMatrix(matAddr, factor);
        }
    }
}

bool TryReadEmitterParamsDt(uintptr_t rbpAddr, size_t paramsRbpOff, float& outDt) noexcept {
    uintptr_t paramsPtr = 0ULL;
    float dt = 0.0f;
    if (!ru::seh::SafeReadPtr(rbpAddr + paramsRbpOff, paramsPtr) ||
        !ru::seh::SafeReadF32(paramsPtr + 0x04ULL, dt) ||
        !std::isfinite(dt) || dt < 0.0f) {
        return false;
    }
    outDt = dt;
    return true;
}

void OnEmitterLifetimeFrameCountMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);
    uint32_t lifetimeFrames = 0u;
    uintptr_t maxFrames     = 0u;
    if (!ru::seh::SafeReadU32(ctx.rdi + 0x48ULL, lifetimeFrames) ||
        !ru::seh::SafeReadPtr(ctx.rbx + 0xE8ULL, maxFrames) ||
        (lifetimeFrames == 0u && maxFrames == 0u)) {
        return;
    }
    float timeScale = 0.0f;
    if (!ru::seh::SafeReadF32(ctx.rdi + 0x44ULL, timeScale) ||
        !std::isfinite(timeScale) || timeScale <= 0.0f) {
        return;
    }
    const double mTime = ctx.xmm0.f64[0];
    if (!std::isfinite(mTime) || mTime < 0.0) {
        return;
    }
    const uint64_t frameEquiv30Hz =
        std::max<uint64_t>(1u, static_cast<uint64_t>(std::floor(mTime * 30.0 + 1e-4)));
    (void)ru::seh::WriteFieldSafeNoProtect<uint64_t>(ctx.rbx + 0xF0ULL, frameEquiv30Hz);
}

template <size_t ParamsRbpOff>
void OnEmitterBboxEmaMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);
    float dt = 0.0f;
    if (!TryReadEmitterParamsDt(ctx.rbp, ParamsRbpOff, dt)) {
        return;
    }
    const float retain = std::pow(0.95f, fb::clamp(dt * 30.0f, 0.0f, 4.0f));
    ctx.xmm1.f32[0] = retain;
    ctx.xmm0.f32[0] = 1.0f - retain;
}

template <size_t ParamsRbpOff, size_t EvalRbpOff, bool UseXmm9Eval, size_t IntRbpOff, size_t QDtRbpOff, size_t InstVelRbpOff, uintptr_t ResumeAddr>
void OnTurbulanceWhiteNoiseMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRibbonCalls);
    float dt = 0.0f;
    if (!TryReadEmitterParamsDt(ctx.rbp, ParamsRbpOff, dt)) {
        return;
    }
    float evalV[4]{};
    float intV[4]{};
    float qDtV[4]{};
    float instV[4]{};
    if constexpr (UseXmm9Eval) {
        for (int i = 0; i < 4; ++i) {
            evalV[i] = ctx.xmm9.f32[i];
        }
    } else {
        if (!SafeReadVec4F32(ctx.rbp + EvalRbpOff, evalV)) {
            return;
        }
    }
    if (!SafeReadVec4F32(ctx.rbp + IntRbpOff, intV) ||
        !SafeReadVec4F32(ctx.rbp + QDtRbpOff, qDtV) ||
        !SafeReadVec4F32(ctx.rbp + InstVelRbpOff, instV)) {
        return;
    }

    // QuadPoint hooks right before `movss xmm4, xmm0` so lane 0 still lives in xmm0.
    float noiseV[4]{
        UseXmm9Eval ? ctx.xmm0.f32[0] : ctx.xmm4.f32[0],
        ctx.xmm4.f32[1],
        ctx.xmm4.f32[2],
        ctx.xmm4.f32[3],
    };

    const float rmsScale = 1.0f / std::sqrt(fb::clamp(dt * 30.0f, 0.05f, 4.0f));
    for (int i = 0; i < 4; ++i) {
        const float f = noiseV[i] * evalV[i] * intV[i];
        ctx.xmm10.f32[i] += f * instV[i] * rmsScale;
        const float forceScaled = f * qDtV[i];
        ctx.xmm4.f32[i] = forceScaled;
        const float forceOut = (ctx.xmm11.f32[i] - instV[i]) * forceScaled;
        ctx.xmm0.f32[i] = forceOut;
        ctx.xmm15.f32[i] += forceOut;
    }
    ctx.rip = ResumeAddr;
}

void ApplyHighFpsParticleFixes() {
    static constexpr uint8_t kSigLifetimeFrame[7] = {
        0x80, 0xBF, 0x08, 0x01, 0x00, 0x00, 0x00, // cmp byte ptr [rdi + 0x108], 0
    };
    static constexpr uint8_t kSigRibbonBboxEma[8] = {
        0x0F, 0x58, 0x57, 0x40,                   // addps xmm2, xmmword ptr [rdi + 0x40]
        0x0F, 0xC6, 0xC9, 0x00,                   // shufps xmm1, xmm1, 0
    };
    static constexpr uint8_t kSigQuadMeshBboxEma[8] = {
        0x0F, 0x58, 0x57, 0x50,                   // addps xmm2, xmmword ptr [rdi + 0x50]
        0x0F, 0xC6, 0xC9, 0x00,                   // shufps xmm1, xmm1, 0
    };
    static constexpr uint8_t kSigRibbonTurbWhite[12] = {
        0x0F, 0x59, 0xA5, 0xD0, 0x00, 0x00, 0x00, // mulps xmm4, xmmword ptr [rbp + 0xd0]
        0xE9, 0x48, 0x01, 0x00, 0x00,             // jmp 0x1401dd2f5
    };
    static constexpr uint8_t kSigQuadTurbWhite[9] = {
        0xF3, 0x0F, 0x10, 0xE0,                   // movss xmm4, xmm0
        0xE9, 0x41, 0x01, 0x00, 0x00,             // jmp 0x1401e330d
    };
    static constexpr uint8_t kSigMeshTurbWhite[9] = {
        0x0F, 0x59, 0x65, 0x20,                   // mulps xmm4, xmmword ptr [rbp + 0x20]
        0xE9, 0x4E, 0x01, 0x00, 0x00,             // jmp 0x1401e9434
    };
    static constexpr uint8_t kSigMotionStretchDispatch[10] = {
        0x0F, 0x5F, 0xF0,                         // maxps xmm6, xmm0
        0x44, 0x39, 0xA7, 0xB8, 0x0B, 0x00, 0x00, // cmp dword ptr [rdi + 0xbb8], r12d
    };

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeRibbonCalls, 200);

    const bool lifetimeOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_emitterLifetimeFramesHook, kAddrEmitterLifetimeFrameSite,
        kAddrEmitterPostStepBegin, kAddrEmitterPostStepEnd,
        kSigLifetimeFrame, sizeof(kSigLifetimeFrame),
        &OnEmitterLifetimeFrameCountMid, "EmitterInstance::postStep(LifetimeFrameCount)");

    const bool ribbonEmaOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_ribbonBboxEmaHook, kAddrRibbonBboxEmaSite,
        kAddrRibbonSimulateFnBegin, kAddrRibbonSimEnd,
        kSigRibbonBboxEma, sizeof(kSigRibbonBboxEma),
        &OnEmitterBboxEmaMid<0x280>, "EmitterInstance::simulateRibbon(bboxEma)");

    const bool quadEmaOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_quadBboxEmaHook, kAddrQuadBboxEmaSite,
        kAddrQuadSimBegin, kAddrQuadSimEnd,
        kSigQuadMeshBboxEma, sizeof(kSigQuadMeshBboxEma),
        &OnEmitterBboxEmaMid<0x1E0>, "EmitterInstance::simulateQuad(bboxEma)");

    const bool meshEmaOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_meshBboxEmaHook, kAddrMeshBboxEmaSite,
        kAddrMeshSimBegin, kAddrMeshSimEnd,
        kSigQuadMeshBboxEma, sizeof(kSigQuadMeshBboxEma),
        &OnEmitterBboxEmaMid<0x2A0>, "EmitterInstance::simulateMesh(bboxEma)");

    const bool ribbonTurbOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_ribbonTurbWhiteNoiseHook, kAddrRibbonTurbWhiteSite,
        kAddrRibbonSimulateFnBegin, kAddrRibbonSimEnd,
        kSigRibbonTurbWhite, sizeof(kSigRibbonTurbWhite),
        &OnTurbulanceWhiteNoiseMid<0x280, 0xD0, false, 0xB90, 0x40, 0xBB0, kAddrRibbonTurbWhiteResume>,
        "EmitterInstance::simulateRibbon(PtTurbulanceNoise0)");

    const bool quadTurbOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_quadTurbWhiteNoiseHook, kAddrQuadTurbWhiteSite,
        kAddrQuadSimBegin, kAddrQuadSimEnd,
        kSigQuadTurbWhite, sizeof(kSigQuadTurbWhite),
        &OnTurbulanceWhiteNoiseMid<0x1E0, 0x0, true, 0xAE0, 0x0, 0xB10, kAddrQuadTurbWhiteResume>,
        "EmitterInstance::simulateQuad(PtTurbulanceNoise0)");

    const bool meshTurbOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_meshTurbWhiteNoiseHook, kAddrMeshTurbWhiteSite,
        kAddrMeshSimBegin, kAddrMeshSimEnd,
        kSigMeshTurbWhite, sizeof(kSigMeshTurbWhite),
        &OnTurbulanceWhiteNoiseMid<0x2A0, 0x20, false, 0xB10, 0x40, 0xB30, kAddrMeshTurbWhiteResume>,
        "EmitterInstance::simulateMesh(PtTurbulanceNoise0)");

    const bool motionStretchOk = TryAddPdataVerifiedRibbonMidHook(
        tx, g_motionStretchDispatchHook, kAddrMotionStretchSite,
        kAddrMotionStretchFnBegin, kAddrMotionStretchFnEnd,
        kSigMotionStretchDispatch, sizeof(kSigMotionStretchDispatch),
        &OnMotionStretchDispatchMid,
        "EmitterQuadRenderer::dispatchVisibleWorkers(MotionStretch)");

    tx.Commit();
    ru::log::Info(
        "WheelAndFxInterpolation: high-FPS particle fixes installed (lifetimeFrames=%d, bboxEma=%d/%d/%d, turbNoise0=%d/%d/%d, motionStretch=%d).",
        lifetimeOk ? 1 : 0,
        ribbonEmaOk ? 1 : 0, quadEmaOk ? 1 : 0, meshEmaOk ? 1 : 0,
        ribbonTurbOk ? 1 : 0, quadTurbOk ? 1 : 0, meshTurbOk ? 1 : 0,
        motionStretchOk ? 1 : 0);
}

// ============================================================================
// Tire Skidmark DecalRibbonEntity Head Interpolation (ContactTrailManagerEntity)
// ============================================================================
// ClientRaceEngineComponent::vfunc_44 (0x140821570, 30 Hz PostPhysics) pushes raw tick-N
// wheel contact transforms from WheelNFS::vt[+0x128] (0x1402DF2D0 -> WheelNFS+0x1A0) straight
// into ContactTrailManagerEntity::addTrailPoint (0x140750960) -> DecalRibbonEntity::pushPoint
// (0x1406A7680). Because visual vehicles & wheels interpolate from tick N-1 to N over each
// 33.3 ms step, newly stamped skidmarks project up to v/30 meters ahead of the tires at high
// drift speeds (e.g. 2.8 m at 300 km/h).
//
// Fix: keep permanent DecalRibbonEntity history committed at 30 Hz up to tick N-1 (preserving
// the native 480-local / 240-remote point cap and trail lengths), and drive each active trail's
// single live head point to lerp(P_{N-1}, P_N, interpolationFactor) on UpdatePass_PostFrame
// inside ContactTrailManagerEntityUpdater::update (0x140751CE0), popping and restoring exact
// ribbon state (+0xA8 vertsEnd, +0xC8 pointsEnd, +0xE0/+0xF0 AABB, +0x100 UV accumLength)
// before every update or permanent commit.
constexpr uintptr_t kAddrContactTrailAddPoint        = 0x140750960ULL;
constexpr uintptr_t kAddrContactTrailAddPointEnd     = 0x140750999ULL;
constexpr uintptr_t kAddrDecalRibbonPushPoint        = 0x1406A7680ULL;
constexpr uintptr_t kAddrDecalRibbonPushPointEnd     = 0x1406A7715ULL;

constexpr uintptr_t kSlotContactTrailDtor            = 0x141517C70ULL; // ContactTrailManagerEntity::vt[8]
constexpr uintptr_t kExpectedContactTrailDtor        = 0x140750550ULL;
constexpr uintptr_t kSlotContactTrailOnDeinit        = 0x141517CB0ULL; // ContactTrailManagerEntity::vt[16]
constexpr uintptr_t kExpectedContactTrailOnDeinit    = 0x140751970ULL;
constexpr uintptr_t kSlotContactTrailUpdaterUpdate   = 0x141517D30ULL; // ContactTrailManagerEntityUpdater::vt[2]
constexpr uintptr_t kExpectedContactTrailUpdaterUpd  = 0x140751CE0ULL;

constexpr uint8_t kSigContactTrailAddPoint[16] = {
    0x83, 0xFA, 0xFF, 0x0F, 0x84, 0x99, 0x00, 0x00,
    0x00, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0xC2,
};

constexpr size_t kContactTrailMaxSlots               = 128u;
constexpr size_t kOffContactTrailMgrFlags            = 0x18ULL;
constexpr size_t kOffContactTrailMgrSlotsBegin       = 0x48ULL;
constexpr size_t kOffContactTrailMgrSlotsEnd         = 0x50ULL;
constexpr size_t kOffContactTrailUpdEntriesBegin     = 0x18ULL;
constexpr size_t kOffContactTrailUpdEntriesEnd       = 0x20ULL;
constexpr size_t kContactTrailUpdEntryStride         = 0x10ULL;

constexpr size_t kOffDecalRibbonVertsBegin           = 0xA0ULL;
constexpr size_t kOffDecalRibbonVertsEnd             = 0xA8ULL;
constexpr size_t kOffDecalRibbonPointsBegin          = 0xC0ULL;
constexpr size_t kOffDecalRibbonPointsEnd            = 0xC8ULL;
constexpr size_t kOffDecalRibbonAabbMin              = 0xE0ULL;
constexpr size_t kOffDecalRibbonAabbMax              = 0xF0ULL;
constexpr size_t kOffDecalRibbonAccumLen             = 0x100ULL;
constexpr size_t kDecalRibbonVertexStride            = 0x20ULL;
constexpr size_t kDecalRibbonPointStride             = 0x50ULL;

struct alignas(16) ContactTrailPoint {
    fb::LinearTransform transform; // +0x00..+0x3F (16B aligned for movaps in 0x1406A7680)
    void* decalData;               // +0x40..+0x47
    float alpha;                   // +0x48..+0x4B
    float width;                   // +0x4C..+0x4F
};
static_assert(sizeof(ContactTrailPoint) == kDecalRibbonPointStride, "Wrong ContactTrailPoint size");
static_assert(alignof(ContactTrailPoint) == 16, "ContactTrailPoint must be 16-byte aligned");

struct ContactTrailNativeSlot {
    float    age;      // +0x00
    uint32_t pad04;    // +0x04
    void*    ribbon;   // +0x08 (DecalRibbonEntity*)
    int32_t  handle;   // +0x10
    uint8_t  isPlayer; // +0x14
    uint8_t  pad15[3]; // +0x15
};
static_assert(sizeof(ContactTrailNativeSlot) == 0x18, "Wrong ContactTrailNativeSlot size");

struct ContactTrailSlotInterp {
    ContactTrailPoint prevPt{};        // 0x00..0x4F (80B)
    ContactTrailPoint currPt{};        // 0x50..0x9F (80B)
    float    savedAabbMin[4]{};        // 0xA0..0xAF (16B)
    float    savedAabbMax[4]{};        // 0xB0..0xBF (16B)
    void*    ribbon                    = nullptr; // 0xC0..0xC7
    size_t   savedPointCount           = 0;       // 0xC8..0xCF
    size_t   savedVertCount            = 0;       // 0xD0..0xD7
    int32_t  handle                    = -1;      // 0xD8..0xDB
    float    lastInterpT               = 0.0f;    // 0xDC..0xDF
    float    savedAccumLen             = 0.0f;    // 0xE0..0xE3
    bool     isLocalPlayer             = false;   // 0xE4
    bool     hasCommitted              = false;   // 0xE5
    bool     hasPending                = false;   // 0xE6
    bool     tempHeadActive            = false;   // 0xE7
    bool     pushedThisTick            = false;   // 0xE8
    bool     hasSeenPostFrameAfterPush = false;   // 0xE9
    uint8_t  pad[6]{};                            // 0xEA..0xEF (exact 16B multiple)
};
static_assert(sizeof(ContactTrailSlotInterp) == 0xF0, "Unexpected ContactTrailSlotInterp size");

struct ContactTrailManagerState {
    ContactTrailSlotInterp slots[kContactTrailMaxSlots]{};
};

using FnContactTrailAddPoint      = void(__fastcall*)(void* mgr, int32_t handle, const ContactTrailPoint* pt, uint8_t isLocalPlayer);
using FnDecalRibbonPushPoint      = void(__fastcall*)(void* ribbon, const ContactTrailPoint* pt);
using FnContactTrailDtor          = void*(__fastcall*)(void* self, uintptr_t flags);
using FnContactTrailOnDeinit      = void(__fastcall*)(void* self, const void* info);
using FnContactTrailUpdaterUpdate = void(__fastcall*)(void* self, const fb::UpdateInfo* info);

ru::NoDestruct<SafetyHookInline> g_contactTrailAddPointHook{};
ru::NoDestruct<ru::SideTable<void, ContactTrailManagerState>> g_contactTrailMgrStates{};
static_assert(std::is_trivially_destructible_v<decltype(g_contactTrailMgrStates)>);

std::atomic<FnContactTrailDtor>          g_origContactTrailDtor{nullptr};
std::atomic<FnContactTrailOnDeinit>      g_origContactTrailOnDeinit{nullptr};
std::atomic<FnContactTrailUpdaterUpdate> g_origContactTrailUpdaterUpdate{nullptr};
std::atomic<uint32_t>                    g_activeContactTrailCalls{0};
std::atomic<bool>                        g_contactTrailHooksInstalled{false};

bool TryGetContactTrailSlot(void* mgr, int32_t handle, ContactTrailNativeSlot*& outSlot, size_t& outIdx) noexcept {
    outSlot = nullptr;
    outIdx  = 0;
    if (handle < 0 || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(mgr))) {
        return false;
    }
    const size_t idx = static_cast<size_t>(handle) & (kContactTrailMaxSlots - 1u);
    const auto mgrAddr = reinterpret_cast<uintptr_t>(mgr);
    uintptr_t slotsBegin = 0;
    uintptr_t slotsEnd   = 0;
    if (!ru::seh::SafeReadPtr(mgrAddr + kOffContactTrailMgrSlotsBegin, slotsBegin) ||
        !ru::seh::SafeReadPtr(mgrAddr + kOffContactTrailMgrSlotsEnd, slotsEnd) ||
        !ru::seh::IsPlausibleUserPtr(slotsBegin) ||
        slotsEnd < slotsBegin) {
        return false;
    }
    const size_t slotCount = (slotsEnd - slotsBegin) / sizeof(ContactTrailNativeSlot);
    if (idx >= slotCount || slotCount > kContactTrailMaxSlots) {
        return false;
    }
    auto* const slot = reinterpret_cast<ContactTrailNativeSlot*>(slotsBegin + idx * sizeof(ContactTrailNativeSlot));
    if (slot->handle != handle || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(slot->ribbon))) {
        return false;
    }
    outSlot = slot;
    outIdx  = idx;
    return true;
}

bool TryGetRibbonCounts(void* ribbon, uintptr_t& outPtsBegin, size_t& outPtCount, uintptr_t& outVertsBegin, size_t& outVertCount) noexcept {
    const auto ribAddr = reinterpret_cast<uintptr_t>(ribbon);
    uintptr_t ptsEnd = 0;
    uintptr_t vertsEnd = 0;
    if (!ru::seh::IsPlausibleUserPtr(ribAddr) ||
        !ru::seh::SafeReadPtr(ribAddr + kOffDecalRibbonPointsBegin, outPtsBegin) ||
        !ru::seh::SafeReadPtr(ribAddr + kOffDecalRibbonPointsEnd, ptsEnd) ||
        !ru::seh::SafeReadPtr(ribAddr + kOffDecalRibbonVertsBegin, outVertsBegin) ||
        !ru::seh::SafeReadPtr(ribAddr + kOffDecalRibbonVertsEnd, vertsEnd) ||
        ptsEnd < outPtsBegin || vertsEnd < outVertsBegin) {
        return false;
    }
    const size_t ptsBytes   = ptsEnd - outPtsBegin;
    const size_t vertsBytes = vertsEnd - outVertsBegin;
    if ((ptsBytes % kDecalRibbonPointStride) != 0u || (vertsBytes % kDecalRibbonVertexStride) != 0u) {
        return false;
    }
    outPtCount   = ptsBytes / kDecalRibbonPointStride;
    outVertCount = vertsBytes / kDecalRibbonVertexStride;
    return true;
}

void PopTempTrailHead(ContactTrailSlotInterp& st, void* ribbon) noexcept {
    if (!st.tempHeadActive) {
        return;
    }
    st.tempHeadActive = false;
    if (!ribbon || ribbon != st.ribbon) {
        return;
    }
    uintptr_t ptsBegin = 0, vertsBegin = 0;
    size_t ptCount = 0, vertCount = 0;
    if (!TryGetRibbonCounts(ribbon, ptsBegin, ptCount, vertsBegin, vertCount)) {
        return;
    }
    if (ptCount != st.savedPointCount + 1u || vertCount < st.savedVertCount) {
        return;
    }
    const auto ribAddr = reinterpret_cast<uintptr_t>(ribbon);
    *reinterpret_cast<uintptr_t*>(ribAddr + kOffDecalRibbonPointsEnd) =
        ptsBegin + st.savedPointCount * kDecalRibbonPointStride;
    *reinterpret_cast<uintptr_t*>(ribAddr + kOffDecalRibbonVertsEnd) =
        vertsBegin + st.savedVertCount * kDecalRibbonVertexStride;
    *reinterpret_cast<float*>(ribAddr + kOffDecalRibbonAccumLen) = st.savedAccumLen;
    std::memcpy(reinterpret_cast<void*>(ribAddr + kOffDecalRibbonAabbMin), st.savedAabbMin, sizeof(st.savedAabbMin));
    std::memcpy(reinterpret_cast<void*>(ribAddr + kOffDecalRibbonAabbMax), st.savedAabbMax, sizeof(st.savedAabbMax));
}

bool PushTempTrailHead(ContactTrailSlotInterp& st, void* ribbon, const ContactTrailPoint& interpPt) noexcept {
    uintptr_t ptsBegin = 0, vertsBegin = 0;
    size_t ptCount = 0, vertCount = 0;
    if (!TryGetRibbonCounts(ribbon, ptsBegin, ptCount, vertsBegin, vertCount)) {
        return false;
    }
    const auto ribAddr = reinterpret_cast<uintptr_t>(ribbon);
    st.savedPointCount = ptCount;
    st.savedVertCount  = vertCount;
    st.savedAccumLen   = *reinterpret_cast<const float*>(ribAddr + kOffDecalRibbonAccumLen);
    std::memcpy(st.savedAabbMin, reinterpret_cast<const void*>(ribAddr + kOffDecalRibbonAabbMin), sizeof(st.savedAabbMin));
    std::memcpy(st.savedAabbMax, reinterpret_cast<const void*>(ribAddr + kOffDecalRibbonAabbMax), sizeof(st.savedAabbMax));

    auto pushPoint = reinterpret_cast<FnDecalRibbonPushPoint>(kAddrDecalRibbonPushPoint);
    pushPoint(ribbon, &interpPt);

    uintptr_t newPtsBegin = 0, newVertsBegin = 0;
    size_t newPtCount = 0, newVertCount = 0;
    if (TryGetRibbonCounts(ribbon, newPtsBegin, newPtCount, newVertsBegin, newVertCount) &&
        newPtCount == st.savedPointCount + 1u) {
        st.tempHeadActive = true;
        return true;
    }
    return false;
}

bool IsContactTrailPointFinite(const ContactTrailPoint& pt) noexcept {
    const auto& t = pt.transform;
    return std::isfinite(t.trans.x) && std::isfinite(t.trans.y) && std::isfinite(t.trans.z) &&
           std::isfinite(t.left.x) && std::isfinite(t.left.y) && std::isfinite(t.left.z) &&
           std::isfinite(t.up.x) && std::isfinite(t.up.y) && std::isfinite(t.up.z) &&
           std::isfinite(t.forward.x) && std::isfinite(t.forward.y) && std::isfinite(t.forward.z) &&
           std::isfinite(pt.alpha) && std::isfinite(pt.width);
}

ContactTrailPoint LerpContactTrailPoint(const ContactTrailPoint& a, const ContactTrailPoint& b, float t) noexcept {
    ContactTrailPoint out{};
    const fb::Vec pos = fb::VecLerp(a.transform.trans, b.transform.trans, t);
    const fb::Quat rotA(a.transform);
    const fb::Quat rotB(b.transform);
    const fb::Quat rot = fb::slerp(rotA, rotB, t);
    out.transform = fb::LinearTransform(rot, fb::Vec3(pos));
    out.transform.trans.simdValue.m128_u32[3] = b.transform.trans.simdValue.m128_u32[3];
    out.decalData = b.decalData;
    out.alpha     = fb::lerp(a.alpha, b.alpha, t);
    out.width     = fb::lerp(a.width, b.width, t);
    return out;
}

void __fastcall Hook_ContactTrailManager_AddTrailPoint(
    void* mgr,
    int32_t handle,
    const ContactTrailPoint* pt,
    uint8_t isLocalPlayer) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeContactTrailCalls);
    if (!*g_contactTrailAddPointHook) {
        return;
    }
    auto callOrig = [&](const ContactTrailPoint* p, uint8_t isPlayer) {
        g_contactTrailAddPointHook->call<void>(mgr, handle, p, isPlayer);
    };

    ContactTrailNativeSlot* nativeSlot = nullptr;
    size_t slotIdx = 0;
    if (!pt || !IsContactTrailPointFinite(*pt) || !TryGetContactTrailSlot(mgr, handle, nativeSlot, slotIdx)) {
        callOrig(pt, isLocalPlayer);
        return;
    }

    auto mgrState = g_contactTrailMgrStates->GetOrCreateShared(mgr);
    if (!mgrState) {
        callOrig(pt, isLocalPlayer);
        return;
    }

    ContactTrailSlotInterp& st = mgrState->slots[slotIdx];
    if (st.handle != handle || st.ribbon != nativeSlot->ribbon) {
        st = ContactTrailSlotInterp{};
        st.handle = handle;
        st.ribbon = nativeSlot->ribbon;
    } else {
        PopTempTrailHead(st, nativeSlot->ribbon);
    }

    uintptr_t ptsBegin = 0, vertsBegin = 0;
    size_t ptCount = 0, vertCount = 0;
    const bool hasRibbonCounts = TryGetRibbonCounts(nativeSlot->ribbon, ptsBegin, ptCount, vertsBegin, vertCount);

    // First point on a fresh ribbon produces 0 quads (invisible) and anchors the start of the
    // first interpolated segment (including material-transition bridge pushes).
    if (!st.hasCommitted || !hasRibbonCounts || ptCount == 0u) {
        callOrig(pt, isLocalPlayer);
        st.prevPt                    = *pt;
        st.isLocalPlayer             = (isLocalPlayer != 0u);
        st.hasCommitted              = true;
        st.hasPending                = false;
        st.pushedThisTick            = false;
        st.hasSeenPostFrameAfterPush = false;
        return;
    }

    // Commit the previous physics tick's target point permanently before staging the new tick-N target.
    if (st.hasPending) {
        const ContactTrailPoint commitPt = st.currPt;
        const uint8_t commitPlayer = st.isLocalPlayer ? 1u : 0u;
        callOrig(&commitPt, commitPlayer);
        st.prevPt     = commitPt;
        st.hasPending = false;
    }

    // Teleport guard (> 20 m in a single 30 Hz physics tick): commit directly without spanning the gap.
    constexpr float kSkidTeleportDistSq = 400.0f;
    if (st.prevPt.transform.trans.distanceSq(pt->transform.trans) > kSkidTeleportDistSq) {
        callOrig(pt, isLocalPlayer);
        st.prevPt                    = *pt;
        st.isLocalPlayer             = (isLocalPlayer != 0u);
        st.hasPending                = false;
        st.pushedThisTick            = false;
        st.hasSeenPostFrameAfterPush = false;
        return;
    }

    // Keep the native trail alive (matching 0x140750992 `slot->age = 0.0f`) while holding tick-N
    // as the interpolation target for UpdatePass_PostFrame.
    nativeSlot->age              = 0.0f;
    st.currPt                    = *pt;
    st.isLocalPlayer             = (isLocalPlayer != 0u);
    st.hasPending                = true;
    st.pushedThisTick            = true;
    st.hasSeenPostFrameAfterPush = false;
    st.lastInterpT               = 0.0f;
}

void UpdateContactTrailManagerHeads(void* mgr, float interpFactor, float dt) noexcept {
    auto mgrState = g_contactTrailMgrStates->FindShared(mgr);
    if (!mgrState) {
        return;
    }
    const auto mgrAddr = reinterpret_cast<uintptr_t>(mgr);
    uintptr_t slotsBegin = 0;
    uintptr_t slotsEnd   = 0;
    if (!ru::seh::SafeReadPtr(mgrAddr + kOffContactTrailMgrSlotsBegin, slotsBegin) ||
        !ru::seh::SafeReadPtr(mgrAddr + kOffContactTrailMgrSlotsEnd, slotsEnd) ||
        !ru::seh::IsPlausibleUserPtr(slotsBegin) ||
        slotsEnd < slotsBegin) {
        return;
    }
    const size_t slotCount = (std::min)(
        static_cast<size_t>((slotsEnd - slotsBegin) / sizeof(ContactTrailNativeSlot)),
        kContactTrailMaxSlots);
    auto* const nativeSlots = reinterpret_cast<ContactTrailNativeSlot*>(slotsBegin);
    const float t = fb::clamp(interpFactor, 0.0f, 1.0f);

    for (size_t i = 0; i < slotCount; ++i) {
        ContactTrailSlotInterp& st = mgrState->slots[i];
        if (!st.hasPending && !st.tempHeadActive) {
            continue;
        }
        ContactTrailNativeSlot& ns = nativeSlots[i];
        if (ns.handle != st.handle || ns.ribbon != st.ribbon ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(ns.ribbon))) {
            // Native updater aged out, culled, or recycled this slot; discard stale state safely.
            st = ContactTrailSlotInterp{};
            continue;
        }

        if (!st.hasPending) {
            PopTempTrailHead(st, ns.ribbon);
            continue;
        }

        // Detect when a 30 Hz physics tick elapsed without a new push (drift ended, wheel lifted,
        // or surface switched) so the final held tick-N point commits cleanly at the wheel's position.
        const bool wrappedTick = !st.pushedThisTick && st.hasSeenPostFrameAfterPush &&
            (t < st.lastInterpT - 1e-3f || ns.age >= 0.040f || dt >= 0.030f);
        if (wrappedTick) {
            PopTempTrailHead(st, ns.ribbon);
            if (*g_contactTrailAddPointHook) {
                const float savedAge = ns.age;
                const ContactTrailPoint commitPt = st.currPt;
                const uint8_t commitPlayer = st.isLocalPlayer ? 1u : 0u;
                g_contactTrailAddPointHook->call<void>(mgr, st.handle, &commitPt, commitPlayer);
                ns.age = savedAge;
            }
            st.prevPt                    = st.currPt;
            st.hasPending                = false;
            st.hasSeenPostFrameAfterPush = false;
            continue;
        }

        st.pushedThisTick            = false;
        st.hasSeenPostFrameAfterPush = true;
        st.lastInterpT               = t;

        PopTempTrailHead(st, ns.ribbon);
        if (t <= 1e-4f) {
            continue;
        }

        const ContactTrailPoint interpPt = LerpContactTrailPoint(st.prevPt, st.currPt, t);
        if (!IsContactTrailPointFinite(interpPt)) {
            continue;
        }
        // Avoid degenerate zero-length segment (DecalRibbonEntity::pushPoint normalizes delta x up).
        constexpr float kMinHeadDistSq = 1e-4f;
        if (st.prevPt.transform.trans.distanceSq(interpPt.transform.trans) <= kMinHeadDistSq) {
            continue;
        }
        PushTempTrailHead(st, ns.ribbon, interpPt);
    }
}

void __fastcall Hook_ContactTrailUpdater_Update(void* self, const fb::UpdateInfo* info) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeContactTrailCalls);
    if (const auto orig = g_origContactTrailUpdaterUpdate.load(std::memory_order_acquire)) {
        orig(self, info);
    }
    if (!info || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(self)) ||
        ru::engine::IsSimulationPaused() || info->deltaTime <= 1e-6f) {
        return;
    }

    const auto selfAddr = reinterpret_cast<uintptr_t>(self);
    uintptr_t beginAddr = 0;
    uintptr_t endAddr   = 0;
    if (!ru::seh::SafeReadPtr(selfAddr + kOffContactTrailUpdEntriesBegin, beginAddr) ||
        !ru::seh::SafeReadPtr(selfAddr + kOffContactTrailUpdEntriesEnd, endAddr) ||
        !ru::seh::IsPlausibleUserPtr(beginAddr) ||
        !ru::seh::IsPlausibleUserPtr(endAddr) ||
        endAddr < beginAddr) {
        return;
    }
    const size_t bytes = endAddr - beginAddr;
    if ((bytes % kContactTrailUpdEntryStride) != 0u || bytes > 4096u) {
        return;
    }

    for (uintptr_t cur = beginAddr; cur < endAddr; cur += kContactTrailUpdEntryStride) {
        uintptr_t mgrAddr = 0;
        if (!ru::seh::SafeReadPtr(cur, mgrAddr) || !ru::seh::IsPlausibleUserPtr(mgrAddr)) {
            continue;
        }
        uint32_t flags = 0;
        if (!ru::seh::SafeReadU32(mgrAddr + kOffContactTrailMgrFlags, flags) || (flags & 8u) == 0u) {
            continue;
        }
        UpdateContactTrailManagerHeads(reinterpret_cast<void*>(mgrAddr), info->interpolationFactor, info->deltaTime);
    }
}

void __fastcall Hook_ContactTrailManager_OnDeinit(void* self, const void* info) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeContactTrailCalls);
    g_contactTrailMgrStates->Erase(self);
    if (const auto orig = g_origContactTrailOnDeinit.load(std::memory_order_acquire)) {
        orig(self, info);
    }
}

void* __fastcall Hook_ContactTrailManager_Dtor(void* self, uintptr_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeContactTrailCalls);
    g_contactTrailMgrStates->Erase(self);
    const auto orig = g_origContactTrailDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

void ApplyContactTrailSkidMarkInterpolation() {
    if (!ru::mem::IsMemoryReadable(kSlotContactTrailDtor, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kSlotContactTrailDtor) != kExpectedContactTrailDtor ||
        !ru::mem::IsMemoryReadable(kSlotContactTrailOnDeinit, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kSlotContactTrailOnDeinit) != kExpectedContactTrailOnDeinit ||
        !ru::mem::IsMemoryReadable(kSlotContactTrailUpdaterUpdate, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kSlotContactTrailUpdaterUpdate) != kExpectedContactTrailUpdaterUpd ||
        !ru::hooks::VerifyFunctionPdata(kAddrDecalRibbonPushPoint, kAddrDecalRibbonPushPointEnd, "DecalRibbonEntity::pushPoint", true)) {
        ru::log::Warn("WheelAndFxInterpolation: ContactTrailManagerEntity vtable/pdata check failed; skipping tire skidmark interpolation.");
        return;
    }

    void* origDtor   = reinterpret_cast<void*>(kExpectedContactTrailDtor);
    void* origDeinit = reinterpret_cast<void*>(kExpectedContactTrailOnDeinit);
    void* origUpdate = reinterpret_cast<void*>(kExpectedContactTrailUpdaterUpd);
    g_origContactTrailDtor.store(reinterpret_cast<FnContactTrailDtor>(origDtor), std::memory_order_release);
    g_origContactTrailOnDeinit.store(reinterpret_cast<FnContactTrailOnDeinit>(origDeinit), std::memory_order_release);
    g_origContactTrailUpdaterUpdate.store(reinterpret_cast<FnContactTrailUpdaterUpdate>(origUpdate), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeContactTrailCalls, 200);
    const bool ok =
        tx.AddInlineVerified(
            g_contactTrailAddPointHook,
            kAddrContactTrailAddPoint,
            kAddrContactTrailAddPointEnd,
            kSigContactTrailAddPoint,
            sizeof(kSigContactTrailAddPoint),
            reinterpret_cast<void*>(&Hook_ContactTrailManager_AddTrailPoint),
            "ContactTrailManagerEntity::addTrailPoint",
            true) &&
        tx.AddVtablePatch(
            kSlotContactTrailUpdaterUpdate,
            reinterpret_cast<void*>(&Hook_ContactTrailUpdater_Update),
            &origUpdate,
            "ContactTrailManagerEntityUpdater::update") &&
        tx.AddVtablePatch(
            kSlotContactTrailOnDeinit,
            reinterpret_cast<void*>(&Hook_ContactTrailManager_OnDeinit),
            &origDeinit,
            "ContactTrailManagerEntity::onDeinit") &&
        tx.AddVtablePatch(
            kSlotContactTrailDtor,
            reinterpret_cast<void*>(&Hook_ContactTrailManager_Dtor),
            &origDtor,
            "ContactTrailManagerEntity::dtor");

    if (!ok) {
        tx.Rollback();
        g_origContactTrailDtor.store(nullptr, std::memory_order_release);
        g_origContactTrailOnDeinit.store(nullptr, std::memory_order_release);
        g_origContactTrailUpdaterUpdate.store(nullptr, std::memory_order_release);
        ru::log::Warn("WheelAndFxInterpolation: ContactTrailManagerEntity hook installation failed; rolled back.");
        return;
    }

    tx.Commit();
    g_origContactTrailDtor.store(reinterpret_cast<FnContactTrailDtor>(origDtor), std::memory_order_release);
    g_origContactTrailOnDeinit.store(reinterpret_cast<FnContactTrailOnDeinit>(origDeinit), std::memory_order_release);
    g_origContactTrailUpdaterUpdate.store(reinterpret_cast<FnContactTrailUpdaterUpdate>(origUpdate), std::memory_order_release);
    g_contactTrailHooksInstalled.store(true, std::memory_order_release);
    ru::log::Info("WheelAndFxInterpolation: ContactTrailManagerEntity tire skidmark head interpolation installed.");
}

} // namespace

void ApplyWheelAndFxInterpolation() {
    ApplyEmitterRibbonPatches();
    ApplyHighFpsParticleFixes();

    ApplyWheelNfsPatches();
    ApplyRaceLightPatches();
    ApplyFxComponentPatches();
    ApplyContactTrailSkidMarkInterpolation();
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
        const uintptr_t patchedFxFn   = reinterpret_cast<uintptr_t>(&hkFxOnFrameInterpolationUpdate);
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
    if (*g_emitterLifetimeFramesHook) {
        g_emitterLifetimeFramesHook->disable();
    }
    if (*g_ribbonBboxEmaHook) {
        g_ribbonBboxEmaHook->disable();
    }
    if (*g_quadBboxEmaHook) {
        g_quadBboxEmaHook->disable();
    }
    if (*g_meshBboxEmaHook) {
        g_meshBboxEmaHook->disable();
    }
    if (*g_ribbonTurbWhiteNoiseHook) {
        g_ribbonTurbWhiteNoiseHook->disable();
    }
    if (*g_quadTurbWhiteNoiseHook) {
        g_quadTurbWhiteNoiseHook->disable();
    }
    if (*g_meshTurbWhiteNoiseHook) {
        g_meshTurbWhiteNoiseHook->disable();
    }
    if (*g_motionStretchDispatchHook) {
        g_motionStretchDispatchHook->disable();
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
        if (*g_wheelSteerSmoothMidHook) {
            g_wheelSteerSmoothMidHook->disable();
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

    const bool hadContactTrail = g_contactTrailHooksInstalled.exchange(false, std::memory_order_acq_rel);
    if (hadContactTrail) {
        if (*g_contactTrailAddPointHook) {
            g_contactTrailAddPointHook->disable();
        }
        if (const auto orig = g_origContactTrailUpdaterUpdate.load(std::memory_order_acquire)) {
            ru::mem::PatchVtableSlot(kSlotContactTrailUpdaterUpdate, reinterpret_cast<void*>(orig), nullptr);
        }
        if (const auto orig = g_origContactTrailOnDeinit.load(std::memory_order_acquire)) {
            ru::mem::PatchVtableSlot(kSlotContactTrailOnDeinit, reinterpret_cast<void*>(orig), nullptr);
        }
        if (const auto orig = g_origContactTrailDtor.load(std::memory_order_acquire)) {
            ru::mem::PatchVtableSlot(kSlotContactTrailDtor, reinterpret_cast<void*>(orig), nullptr);
        }
    }

    const bool ribbonDrained       = ru::hooks::DrainActiveCalls(g_activeRibbonCalls, 200);
    const bool lightDrained        = ru::hooks::DrainActiveCalls(g_activeLightCalls, 200);
    const bool vehicleFxDrained    = ru::hooks::DrainActiveCalls(g_activeVehicleFxCalls, 200);
    const bool contactTrailDrained = !hadContactTrail || ru::hooks::DrainActiveCalls(g_activeContactTrailCalls, 200);

    if (hadContactTrail && contactTrailDrained) {
        if (*g_contactTrailAddPointHook) {
            g_contactTrailAddPointHook->reset();
        }
        g_origContactTrailUpdaterUpdate.store(nullptr, std::memory_order_release);
        g_origContactTrailOnDeinit.store(nullptr, std::memory_order_release);
        g_origContactTrailDtor.store(nullptr, std::memory_order_release);
        g_contactTrailMgrStates->Clear();
    }

    if (ribbonDrained) {
        g_spawnRibbonRateDistHook->reset();
        g_ribbonLifetimeMidHook->reset();
        g_ribbonSimNormTimeMidHook->reset();
        g_ribbonBuild1NormTimeMidHook->reset();
        g_ribbonBuild2NormTimeMidHook->reset();
        g_emitterLifetimeFramesHook->reset();
        g_ribbonBboxEmaHook->reset();
        g_quadBboxEmaHook->reset();
        g_meshBboxEmaHook->reset();
        g_ribbonTurbWhiteNoiseHook->reset();
        g_quadTurbWhiteNoiseHook->reset();
        g_meshTurbWhiteNoiseHook->reset();
        g_motionStretchDispatchHook->reset();
    }

    if (hadVehicleFx) {
        if (vehicleFxDrained) {
            g_wheelGetStateMidHook->reset();
            g_wheelRotationMidHook->reset();
            g_wheelContactPosMidHook->reset();
            g_wheelSteerSmoothMidHook->reset();
            g_fxContactNormalMidHook->reset();
            g_fxContactPosMidHook->reset();
            ResetWheelSteerTable();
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
