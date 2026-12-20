// SPDX-License-Identifier: MIT
#include "frostbite/RendererParticleFix.h"

#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "gameplay/LoadingFix.h"
#include "gameplay/SinglePlayerPauseFix.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::frostbite {
namespace {

// ============================================================================
// 1. fb::GenericEntityRenderer::collectDrawLists (0x1406A82F0..0x1406A8470)
//    Vanilla gathers non-NULL view draw lists into a fixed 256-entry (4096 B)
//    stack array [rsp+0x50..rsp+0x1050) without checking against mpCapacity
//    ([rsp+0x40]), smashing the stack cookie and saved registers past 256
//    draw lists across active views. It also passes LinearAllocator::alloc's
//    return value directly to memcpy without a NULL check on frame-arena OOM.
//    Two-pass count + direct fill into the LinearAllocator buffer removes the
//    256-entry limit completely with zero heap allocations and full OOM safety.
// ============================================================================

constexpr uintptr_t kAddrGenericCollectDrawLists    = 0x1406A82F0ULL;
constexpr uintptr_t kAddrGenericCollectDrawListsEnd = 0x1406A8470ULL;
constexpr uintptr_t kAddrLinearAllocatorAlloc       = 0x140146190ULL;
constexpr uintptr_t kAddrDrawListsTagString         = 0x1415006C0ULL; // "genericEntityDrawLists"

constexpr uint8_t kSigGenericCollectDrawLists[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0xB8, 0x60,
    0x10, 0x00, 0x00, 0xE8, 0x00, 0x38, 0x66, 0x00,
};

constexpr uint8_t kSigLinearAllocatorAlloc[16] = {
    0x8B, 0x41, 0x0C, 0x41, 0x8D, 0x50, 0xFF, 0x03,
    0xD0, 0xFF, 0xC8, 0xF7, 0xD0, 0x23, 0xD0, 0x44,
};

struct GenericDrawListEntry {
    uint32_t key0;
    uint32_t key1;
    uint64_t drawListPtr;
};
static_assert(sizeof(GenericDrawListEntry) == 16u);
static_assert(std::is_trivially_copyable_v<GenericDrawListEntry>);

using LinearAllocFn = void* (__fastcall*)(void* arena, const char* tag, uint32_t byteSize);

// ============================================================================
// 2. EmitterInstance::simulate PtTurbulance Multi-Threaded Global Data Race
//    Parallel emitter job threads (Ribbon 0x1401DB47E, QuadPoint 0x1401E15DA,
//    Mesh 0x1401E7668) write startOctave, octaves, persistence, and normFactor
//    directly into process-global 0x1419F93F8..0x1419F9404 without locking
//    while other worker threads evaluate PerlinNoise3D::sample (0x1401D7370)
//    against that same 16-byte struct. Base octave evaluator 0x1401D7490 uses
//    only a RIP-relative .rdata table and ignores its this pointer, so giving
//    each worker thread its own OS TLS (TlsAlloc, zero .tls section) 16-byte
//    PerlinNoiseParams slot eliminates the race with zero lock contention.
// ============================================================================

constexpr uintptr_t kAddrGlobalPerlinNoise      = 0x1419F93F8ULL;
constexpr uintptr_t kAddrPerlinNoiseSample      = 0x1401D7370ULL;
constexpr uintptr_t kAddrPerlinNoiseSampleEnd   = 0x1401D73C1ULL;

constexpr uintptr_t kAddrRibbonSimBegin         = 0x1401D7D30ULL;
constexpr uintptr_t kAddrRibbonSimEnd           = 0x1401DDF02ULL;
constexpr uintptr_t kAddrRibbonPtTurbSite       = 0x1401DB47EULL;
constexpr uintptr_t kAddrRibbonPtTurbResume     = 0x1401DB4EEULL;

constexpr uintptr_t kAddrQuadSimBegin           = 0x1401DDF10ULL;
constexpr uintptr_t kAddrQuadSimEnd             = 0x1401E3EC2ULL;
constexpr uintptr_t kAddrQuadPtTurbSite         = 0x1401E15DAULL;
constexpr uintptr_t kAddrQuadPtTurbResume       = 0x1401E164BULL;

constexpr uintptr_t kAddrMeshSimBegin           = 0x1401E3ED0ULL;
constexpr uintptr_t kAddrMeshSimEnd             = 0x1401EA2CFULL;
constexpr uintptr_t kAddrMeshPtTurbSite         = 0x1401E7668ULL;
constexpr uintptr_t kAddrMeshPtTurbResume       = 0x1401E76D9ULL;

constexpr uint8_t kSigPerlinNoiseSample[16] = {
    0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x20, 0x56,
    0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x70, 0x45,
};

constexpr uint8_t kSigRibbonPtTurb[14] = {
    0x0F, 0x57, 0xC9, 0x0F, 0x28, 0xC2, 0xF3, 0x0F,
    0x11, 0x15, 0x74, 0xDF, 0x81, 0x01,
};

constexpr uint8_t kSigQuadPtTurb[19] = {
    0x0F, 0x57, 0xC9, 0x0F, 0x28, 0xC2, 0xB8, 0x01,
    0x00, 0x00, 0x00, 0xF3, 0x0F, 0x11, 0x15, 0x13,
    0x7E, 0x81, 0x01,
};

constexpr uint8_t kSigMeshPtTurb[19] = {
    0x0F, 0x57, 0xC9, 0x0F, 0x28, 0xC2, 0xB8, 0x01,
    0x00, 0x00, 0x00, 0xF3, 0x0F, 0x11, 0x15, 0x85,
    0x1D, 0x81, 0x01,
};

struct PerlinNoiseParams {
    uint32_t startOctave;
    uint32_t octaves;
    float    persistence;
    float    normFactor;
};
static_assert(sizeof(PerlinNoiseParams) == 16u);
static_assert(std::is_trivially_copyable_v<PerlinNoiseParams>);

// Cache-line isolated per-thread turbulence parameter slot.
struct alignas(64) TurbTlsSlot {
    PerlinNoiseParams params{1u, 5u, 0.5f, 0.5079365f};
    uint8_t           pad[48]{};
};
static_assert(sizeof(TurbTlsSlot) == 64u);

// Cache-line striped active-call counters cover the entire hkPerlinNoiseSample body
// (including g_turbTlsIndex / TlsGetValue) without cross-core atomic contention.
struct alignas(64) PaddedActiveCounter {
    std::atomic<uint32_t> count{0u};
    uint8_t               pad[60]{};
};
static_assert(sizeof(PaddedActiveCounter) == 64u);

constexpr uint32_t kTurbPoolSlots       = 256u;
constexpr uint32_t kPerlinStripeCount   = 16u;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline> g_collectDrawListsHook{};
ru::NoDestruct<SafetyHookInline> g_perlinSampleHook{};
ru::NoDestruct<SafetyHookMid>    g_ribbonPtTurbHook{};
ru::NoDestruct<SafetyHookMid>    g_quadPtTurbHook{};
ru::NoDestruct<SafetyHookMid>    g_meshPtTurbHook{};

// ============================================================================
// 3. VFX-05: fb::LightEffectEntity::update (0x14032A860..0x14032A9B7, Pass 2 PostFrame)
//    - 0x14032A8E2 (`subss xmm1, xmm4`): looping wrap subtracts BOTH StartDelay and Lifetime,
//      making (elapsed - StartDelay) negative on the same frame and calling setVisible(0)
//      (1-frame blink-off / permanent invisible light when StartDelay > 0).
//    - 0x14032A983..0x14032A98E (`lcgRandomRange`): draws fresh random intensity every render
//      frame, strobing emergency/fire/spark point lights 2x/4x/8x faster at 60/120/240 FPS.
// ============================================================================
constexpr uintptr_t kAddrLightEffectUpdBegin     = 0x14032A860ULL;
constexpr uintptr_t kAddrLightEffectUpdEnd       = 0x14032A9B7ULL;
constexpr uintptr_t kAddrLightEffectWrapSubSite  = 0x14032A8E2ULL;
constexpr uintptr_t kAddrLightEffectRandSite     = 0x14032A983ULL;
constexpr uintptr_t kAddrLightEffectRandResume   = 0x14032A98FULL;
constexpr uintptr_t kAddrLightEffectRngState     = 0x141D07F18ULL;
constexpr uintptr_t kAddrLcgRandomRange          = 0x1401573A0ULL;

constexpr uint8_t kSigLightEffectWrapSub[4] = {
    0xF3, 0x0F, 0x5C, 0xCC, // subss xmm1, xmm4
};
constexpr uint8_t kNopLightEffectWrapSub[4] = {
    0x0F, 0x1F, 0x40, 0x00, // 4-byte NOP
};
constexpr uint8_t kSigLightEffectRand[12] = {
    0x48, 0x8D, 0x0D, 0x8E, 0xD5, 0x9D, 0x01, // lea rcx, [0x141D07F18]
    0xE8, 0x11, 0xCA, 0xE2, 0xFF,             // call fb::lcgRandomRange
};

struct LightFlickerSlot {
    uintptr_t entity      = 0ULL;
    float     prevElapsed = 0.0f;
    float     accumSec    = 0.0f;
    float     sample      = 1.0f;
    uint32_t  lastUse     = 0u;
};
constexpr size_t kLightFlickerSlots = 256u;
SRWLOCK          g_lightFlickerLock = SRWLOCK_INIT;
LightFlickerSlot g_lightFlickerCache[kLightFlickerSlots]{};
uint32_t         g_lightFlickerSeq = 0u;

ru::NoDestruct<SafetyHookMid> g_lightEffectRandHook{};
std::atomic<bool>             g_lightEffectWrapPatched{false};

// ============================================================================
// 4. VFX-08 / STUT-02: DeferredMemberCreator (0x140271930), DeferredMemberDestroyer
//    (0x140271A30 / chunk1 0x140271A4C), and ClientStaticModelGroupEntity onEvent
//    (0x14026CF80) / onPropertyChanged (0x140271C80) capacity guards.
//    - Audit ruling on DeferredMemberDestroyer::flushEntity (0x14026D6C0):
//      Only reached via ClientStaticModelGroupEntity::flushDeferredDestroy (0x14026FE50)
//      when EntityManager::m_isFlushingAll (+0x2C) is set by EntityManager::shutdown
//      (0x140219040), which loops synchronously until all queued entities clear bit 0x100
//      and are freed. During live driving m_isFlushingAll == 0, so flushEntity stays
//      synchronous on level unload to avoid dangling entity teardown.
//    - Shared cross-updater frame budget & overshoot amortization across Creator +
//      Destroyer prevents both queues from stacking two multi-ms single-item overshoots
//      on the same sublevel-crossing frame (capped <= 2 deferred frames for guaranteed
//      forward progress; uncapped during loading windows and <= 60 FPS vanilla parity).
//    - Capacity guards on onEvent (0x14026D052) and onPropertyChanged (0x140271D10)
//      prevent infinite loops when memberIdx >= m_members.capacity().
// ============================================================================
constexpr uintptr_t kAddrDestrCreatorBegin          = 0x140271930ULL;
constexpr uintptr_t kAddrDestrCreatorEnd            = 0x140271A27ULL;
constexpr uintptr_t kAddrDestrCreatorBudgetSite     = 0x140271960ULL;
constexpr uintptr_t kAddrDestrDestroyerEntry        = 0x140271A30ULL;
constexpr uintptr_t kAddrDestrDestroyerEntryEnd     = 0x140271A4CULL;
constexpr uintptr_t kAddrDestrDestroyerBegin        = 0x140271A4CULL;
constexpr uintptr_t kAddrDestrDestroyerEnd          = 0x140271B4AULL;
constexpr uintptr_t kAddrDestrDestroyerBudgetSite   = 0x140271A79ULL;

constexpr uintptr_t kAddrStaticModelOnEventBegin    = 0x14026CF80ULL;
constexpr uintptr_t kAddrStaticModelOnEventEnd      = 0x14026D4CDULL;
constexpr uintptr_t kAddrStaticModelOnEventLoop     = 0x14026D052ULL;
constexpr uintptr_t kAddrStaticModelOnEventExit     = 0x14026D4A6ULL;

constexpr uintptr_t kAddrStaticModelOnPropBegin     = 0x140271C80ULL;
constexpr uintptr_t kAddrStaticModelOnPropEnd       = 0x140271DB1ULL;
constexpr uintptr_t kAddrStaticModelOnPropLoop      = 0x140271D10ULL;
constexpr uintptr_t kAddrStaticModelOnPropExit      = 0x140271D98ULL;

constexpr uintptr_t kOffStaticModelMembersBegin     = 0x0118ULL;
constexpr uintptr_t kOffStaticModelMembersEnd       = 0x0120ULL;
constexpr uintptr_t kOffStaticModelMembersCap       = 0x0128ULL;
constexpr uintptr_t kStrideStaticModelMember        = 0x0128ULL;

constexpr uint8_t kSigDestrCreatorPrologue[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kSigDestrDestroyerPrologue[16] = {
    0x40, 0x55, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41,
    0x38, 0x48, 0x8B, 0xE9, 0x83, 0xF8, 0x01, 0x7D,
};
constexpr uint8_t kSigDestrCreatorBudget[8] = {
    0xF3, 0x0F, 0x10, 0x0D, 0xF0, 0x1E, 0x19, 0x01, // movss xmm1, [0x141403858]
};
constexpr uint8_t kSigDestrDestroyerBudget[8] = {
    0xF3, 0x0F, 0x10, 0x0D, 0xD7, 0x1D, 0x19, 0x01, // movss xmm1, [0x141403858]
};
constexpr uint8_t kSigStaticModelOnEventLoop[8] = {
    0x49, 0x8B, 0xCF, 0xE8, 0x66, 0xF0, 0xFF, 0xFF, // mov rcx, r15; call createNextDeferredMember
};
constexpr uint8_t kSigStaticModelOnEventExit[12] = {
    0x48, 0x8B, 0x4D, 0x00, 0x48, 0x33, 0xCC, 0xE8, 0xEE, 0xE0, 0xA9, 0x00,
};
constexpr uint8_t kSigStaticModelOnPropLoop[8] = {
    0x48, 0x8B, 0xCF, 0xE8, 0xA8, 0xA3, 0xFF, 0xFF, // mov rcx, rdi; call createNextDeferredMember
};
constexpr uint8_t kSigStaticModelOnPropExit[15] = {
    0x48, 0x8B, 0x5C, 0x24, 0x40, 0x48, 0x8B, 0x6C,
    0x24, 0x48, 0x48, 0x8B, 0x74, 0x24, 0x50,
};

constexpr uint32_t kMaxDeferredStarveFrames = 2u;

ru::NoDestruct<SafetyHookInline> g_destrCreatorUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_destrDestroyerUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_destrCreatorBudgetHook{};
ru::NoDestruct<SafetyHookMid>    g_destrDestroyerBudgetHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelOnEventLoopHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelOnPropLoopHook{};
ru::NoDestruct<SafetyHookMid>    g_lightUnspawnGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_lensFlareUnspawnGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelGroupMeshGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_shaderParamsSlotGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_effectPoolSlotGuardHook{};
ru::NoDestruct<SafetyHookInline> g_dynModelOnTransformHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelScaleFlagHook{};
std::atomic<uint32_t>            g_activeVfxMiscCalls{0u};
std::atomic<bool>                g_meshModelSetTransformVerified{false};

// WLD-07: ClientDynamicModelEntity::onTransformChanged omits MeshModel::setTransform,
// and ClientStaticModelEntity::ctor omits abs() when checking scale != 1.0f.
constexpr uintptr_t kAddrMeshModelSetTransformBegin = 0x1402A98C0ULL;
constexpr uintptr_t kAddrMeshModelSetTransformEnd   = 0x1402A98F2ULL;
constexpr uint8_t   kSigMeshModelSetTransform[12]   = {
    0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0xC2, 0x0F, 0xB7, 0x51, 0x30, 0xB8,
};
using MeshModelSetTransformFn = void(__fastcall*)(void* meshModel, const void* linearTransform, float scale);

constexpr uintptr_t kAddrDynModelOnTransformBegin   = 0x140274730ULL;
constexpr uintptr_t kAddrDynModelOnTransformEnd     = 0x140274807ULL;
constexpr uint8_t   kSigDynModelOnTransform[16]     = {
    0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x08, 0x49,
    0x89, 0x73, 0x10, 0x57, 0x48, 0x81, 0xEC, 0xA0,
};

constexpr uintptr_t kAddrStaticModelCtorBegin       = 0x140266D50ULL;
constexpr uintptr_t kAddrStaticModelCtorEnd         = 0x1402670BDULL;
constexpr uintptr_t kAddrStaticModelScaleSite       = 0x140266DAEULL;
constexpr uint8_t   kSigStaticModelScale[12]        = {
    0x0F, 0x2F, 0x05, 0xCF, 0x6E, 0x16, 0x01, 0x76, 0x07, 0x81, 0x4B, 0x18,
};

// WLD-06: ShaderParamsComponentCreator::create 16-slot overflow & NULL guard,
// and EffectManager::getOrCreatePoolSlot empty-pool NULL guard.
constexpr uintptr_t kAddrShaderParamsBegin        = 0x14031E1F0ULL;
constexpr uintptr_t kAddrShaderParamsEnd          = 0x14031E36FULL;
constexpr uintptr_t kAddrShaderParamsSite         = 0x14031E311ULL;
constexpr uintptr_t kAddrShaderParamsSkip         = 0x14031E32BULL;
constexpr uint8_t   kSigShaderParams[14]          = {
    0x8B, 0x87, 0x00, 0x02, 0x00, 0x00,
    0x4C, 0x89, 0xBC, 0xC7, 0x60, 0x01, 0x00, 0x00,
};

constexpr uintptr_t kAddrEffectPoolBegin          = 0x140320380ULL;
constexpr uintptr_t kAddrEffectPoolEnd            = 0x140320B65ULL;
constexpr uintptr_t kAddrEffectPoolSite           = 0x140320A8FULL;
constexpr uintptr_t kAddrEffectPoolSkip           = 0x140320B39ULL;
constexpr uint8_t   kSigEffectPool[8]             = {
    0x48, 0x8B, 0x37, 0x48, 0x85, 0xF6, 0x74, 0x26,
};

// Guard unchecked NULL / expired weak-pointer dereferences during light/flare unspawn and StaticModelGroup teardown.
constexpr uintptr_t kAddrLightUnspawnBegin        = 0x140336000ULL;
constexpr uintptr_t kAddrLightUnspawnEnd          = 0x140336049ULL;
constexpr uintptr_t kAddrLightUnspawnDeref        = 0x140336023ULL;
constexpr uintptr_t kAddrLightUnspawnSkip         = 0x14033602CULL;
constexpr uint8_t   kSigLightUnspawnDeref[9]      = {
    0x48, 0x8B, 0x51, 0x20, 0xE8, 0xE4, 0x63, 0xEE, 0xFF, // mov rdx, [rcx+0x20]; call 0x14021c410
};

constexpr uintptr_t kAddrLensFlareUnspawnBegin    = 0x140335FB0ULL;
constexpr uintptr_t kAddrLensFlareUnspawnEnd      = 0x140335FF9ULL;
constexpr uintptr_t kAddrLensFlareUnspawnDeref    = 0x140335FD3ULL;
constexpr uintptr_t kAddrLensFlareUnspawnSkip     = 0x140335FDCULL;
constexpr uint8_t   kSigLensFlareUnspawnDeref[9]  = {
    0x48, 0x8B, 0x51, 0x20, 0xE8, 0x34, 0x64, 0xEE, 0xFF, // mov rdx, [rcx+0x20]; call 0x14021c410
};

constexpr uintptr_t kAddrSmGroupDestroyBegin      = 0x14026C2D0ULL;
constexpr uintptr_t kAddrSmGroupDestroyEnd        = 0x14026C62DULL;
constexpr uintptr_t kAddrSmGroupMeshDeref         = 0x14026C4DDULL;
constexpr uintptr_t kAddrSmGroupMeshSkip          = 0x14026C513ULL;
constexpr uint8_t   kSigSmGroupMeshDeref[13]      = {
    0x49, 0x8B, 0x47, 0x18, 0x48, 0x8B, 0x48, 0x48,
    0x48, 0x8B, 0x01, 0xFF, 0x10,
};

// STUT-17: DecalManager::flushDeferredDestroys (0x1405B2C10..0x1405B2D41) performs O(N^2)
// sorted-vector memmove erases under exclusive SRWLOCK. Replace with O(N + D log D) sort + compaction.
constexpr uintptr_t kAddrDecalFlushBegin          = 0x1405B2C10ULL;
constexpr uintptr_t kAddrDecalFlushEnd            = 0x1405B2D41ULL;
constexpr uintptr_t kAddrDecalLockExcl            = 0x140131200ULL;
constexpr uintptr_t kAddrDecalUnlockExcl          = 0x140131460ULL;
constexpr uintptr_t kAddrDecalBucketDtor          = 0x14059A870ULL;
constexpr uintptr_t kAddrDecalArenaFree           = 0x140146AD0ULL;
constexpr uint8_t   kSigDecalFlushProlog[16]      = {
    0x41, 0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
ru::NoDestruct<SafetyHookInline> g_decalFlushHook{};

void __fastcall Hooked_DecalFlushDeferredDestroys(uintptr_t self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (!self || !seh::IsPlausibleUserPtr(self)) {
        return;
    }
    using LockFn   = void(__fastcall*)(void*, void*);
    using UnlockFn = void(__fastcall*)(void*);
    using DtorFn   = void(__fastcall*)(uintptr_t);
    using FreeFn   = void(__fastcall*)(uintptr_t, uintptr_t);

    alignas(16) uint8_t lockGuard[16]{};
    reinterpret_cast<LockFn>(kAddrDecalLockExcl)(lockGuard, reinterpret_cast<void*>(self + 0x100ULL));

    auto* deferredBegin = *reinterpret_cast<uintptr_t**>(self + 0xD8ULL);
    auto* deferredEnd   = *reinterpret_cast<uintptr_t**>(self + 0xE0ULL);
    if (deferredBegin != nullptr && deferredEnd > deferredBegin) {
        const size_t deferredCount = static_cast<size_t>(deferredEnd - deferredBegin);
        std::sort(deferredBegin, deferredEnd);

        auto* activeBegin = *reinterpret_cast<uintptr_t**>(self + 0xB0ULL);
        auto* activeEnd   = *reinterpret_cast<uintptr_t**>(self + 0xB8ULL);
        if (activeBegin != nullptr && activeEnd > activeBegin) {
            auto* writePtr = activeBegin;
            auto* readPtr  = activeBegin;
            auto* defPtr   = deferredBegin;
            while (readPtr < activeEnd) {
                while (defPtr < deferredEnd && *defPtr < *readPtr) {
                    ++defPtr;
                }
                if (defPtr < deferredEnd && *defPtr == *readPtr) {
                    ++defPtr;
                } else {
                    *writePtr++ = *readPtr;
                }
                ++readPtr;
            }
            *reinterpret_cast<uintptr_t**>(self + 0xB8ULL) = writePtr;
        }

        const uintptr_t arena = *reinterpret_cast<const uintptr_t*>(self + 0x58ULL);
        for (size_t i = 0u; i < deferredCount; ++i) {
            const uintptr_t obj = deferredBegin[i];
            if (obj != 0u) {
                reinterpret_cast<DtorFn>(kAddrDecalBucketDtor)(obj);
                reinterpret_cast<FreeFn>(kAddrDecalArenaFree)(arena, obj);
            }
        }
        *reinterpret_cast<uintptr_t**>(self + 0xE0ULL) = deferredBegin;
    }

    reinterpret_cast<UnlockFn>(kAddrDecalUnlockExcl)(lockGuard);
}

void OnLightUnspawnDerefGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (ctx.rcx == 0u || !seh::IsPlausibleUserPtr(ctx.rcx)) {
        ctx.rip = kAddrLightUnspawnSkip;
    }
}

void OnLensFlareUnspawnDerefGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (ctx.rcx == 0u || !seh::IsPlausibleUserPtr(ctx.rcx)) {
        ctx.rip = kAddrLensFlareUnspawnSkip;
    }
}

void OnSmGroupMeshDerefGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    uintptr_t data = 0u;
    uintptr_t mesh = 0u;
    if (!seh::SafeReadPtr(ctx.r15 + 0x18ULL, data) || data == 0u ||
        !seh::SafeReadPtr(data + 0x48ULL, mesh) || mesh == 0u) {
        ctx.rip = kAddrSmGroupMeshSkip;
    }
}

void OnShaderParamsSlotGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    uint32_t count = 0u;
    if (!seh::IsPlausibleUserPtr(ctx.rdi) ||
        !seh::SafeReadU32(ctx.rdi + 0x200ULL, count) ||
        count >= 16u) {
        ctx.rip = kAddrShaderParamsSkip;
    }
}

void OnEffectPoolSlotGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (ctx.rdi == 0u || !seh::IsPlausibleUserPtr(ctx.rdi)) {
        ctx.rip = kAddrEffectPoolSkip;
    }
}

uintptr_t ReadEntityCurrentWorldTransformPtr(uintptr_t entityAddr) noexcept {
    // Match ClientStaticModelEntity::onTransformChanged (0x140274847..0x14027486F) and
    // ClientDynamicModelEntity::getTransform (0x14044DB10..0x14044DB2D):
    // world LinearTransform lives in m_transformSpace ([entity+0x38]) at
    // ((idxA * 4 + 1 + idx9) << 4), whereas rdx passed to onTransformChanged is oldTransform.
    uintptr_t transformSpace = 0u;
    uint8_t   idx9           = 0u;
    uint8_t   idxA           = 0u;
    if (!seh::SafeReadPtr(entityAddr + 0x38ULL, transformSpace) ||
        !seh::IsPlausibleUserPtr(transformSpace) ||
        !seh::SafeReadU8(transformSpace + 0x09ULL, idx9) ||
        !seh::SafeReadU8(transformSpace + 0x0AULL, idxA)) {
        return 0u;
    }
    const uintptr_t offset =
        (static_cast<uintptr_t>(idxA) * 4ULL + 1ULL + static_cast<uintptr_t>(idx9)) << 4;
    const uintptr_t worldXformPtr = transformSpace + offset;
    return seh::IsPlausibleUserPtr(worldXformPtr) ? worldXformPtr : 0u;
}

void __fastcall Hooked_DynModelOnTransformChanged(void* self, const void* oldTransform, uint8_t flag) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (*g_dynModelOnTransformHook) {
        g_dynModelOnTransformHook->call<void>(self, oldTransform, flag);
    }
    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    if (!g_meshModelSetTransformVerified.load(std::memory_order_acquire) ||
        !seh::IsPlausibleUserPtr(selfAddr)) {
        return;
    }
    uintptr_t meshModel = 0u;
    const uintptr_t curWorldXform = ReadEntityCurrentWorldTransformPtr(selfAddr);
    if (curWorldXform != 0u &&
        seh::SafeReadPtr(selfAddr + 0xA0ULL, meshModel) &&
        seh::IsPlausibleUserPtr(meshModel)) {
        reinterpret_cast<MeshModelSetTransformFn>(kAddrMeshModelSetTransformBegin)(
            reinterpret_cast<void*>(meshModel), reinterpret_cast<const void*>(curWorldXform), 1.0f);
    }
}

void OnStaticModelScaleFlagMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    ctx.xmm0.f32[0] = std::fabs(ctx.xmm0.f32[0]);
}

// Main-thread-only shared pacing state across DeferredMemberCreator & DeferredMemberDestroyer.
double   g_deferredQpcToMs            = 0.0;
double   g_lastDeferredUpdateMs       = 0.0;
uint64_t g_lastDeferredFrameSeq       = 0ULL;
float    g_deferredFrameSpentMs       = 0.0f;
float    g_deferredOvershootDebtMs    = 0.0f;
uint32_t g_creatorStarveFrames        = 0u;
uint32_t g_destroyerStarveFrames      = 0u;
float    g_nextCreatorBudgetTenthMs   = 30.0f;
float    g_nextDestroyerBudgetTenthMs = 50.0f;

std::atomic<uint32_t> g_activeCollectCalls{0u};
std::atomic<uint32_t> g_activeTurbSetupCalls{0u};
PaddedActiveCounter   g_perlinSampleStripes[kPerlinStripeCount]{};
std::atomic<uint32_t> g_overflowSavedCount{0u};
std::atomic<bool>     g_linearAllocVerified{false};
std::atomic<DWORD>    g_turbTlsIndex{TLS_OUT_OF_INDEXES};
std::atomic<uint32_t> g_turbPoolNext{0u};
TurbTlsSlot           g_turbPool[kTurbPoolSlots]{};

void __fastcall hkGenericEntityCollectDrawLists(void* /*self*/, void* ctxPtr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCollectCalls);
    if (!ctxPtr || !g_linearAllocVerified.load(std::memory_order_acquire)) {
        if (*g_collectDrawListsHook) {
            g_collectDrawListsHook->call<void>(nullptr, ctxPtr);
        }
        return;
    }

    const uintptr_t rdi = reinterpret_cast<uintptr_t>(ctxPtr);
    uintptr_t viewsBegin = 0u;
    uintptr_t viewsEnd   = 0u;
    uintptr_t outStruct  = 0u;
    uintptr_t renderer   = 0u;
    uintptr_t arena      = 0u;
    if (!ru::seh::SafeReadPtr(rdi + 0x14C0ULL, viewsBegin) ||
        !ru::seh::SafeReadPtr(rdi + 0x14C8ULL, viewsEnd) ||
        !ru::seh::SafeReadPtr(rdi + 0x08ULL, outStruct) ||
        !ru::seh::SafeReadPtr(rdi + 0x00ULL, renderer) ||
        !ru::seh::IsPlausibleUserPtr(outStruct) ||
        !ru::seh::IsPlausibleUserPtr(renderer) ||
        !ru::seh::SafeReadPtr(renderer + 0x200ULL, arena) ||
        !ru::seh::IsPlausibleUserPtr(arena)) {
        return;
    }

    const uint32_t viewCount = (viewsEnd >= viewsBegin && ru::seh::IsPlausibleUserPtr(viewsBegin))
        ? static_cast<uint32_t>(static_cast<int32_t>((static_cast<int64_t>(viewsEnd) - static_cast<int64_t>(viewsBegin)) >> 6))
        : 0u;

    // Pass 1: count non-NULL draw lists across all views without touching the stack.
    uint32_t totalCount = 0u;
    for (uint32_t v = 0u; v < viewCount; ++v) {
        const uintptr_t viewPtr = viewsBegin + (static_cast<uintptr_t>(v) << 6);
        uint32_t listCount = 0u;
        uintptr_t listBase = 0u;
        if (!ru::seh::SafeReadU32(viewPtr + 0x28ULL, listCount) || listCount == 0u) {
            continue;
        }
        if (!ru::seh::SafeReadPtr(viewPtr + 0x30ULL, listBase) || !ru::seh::IsPlausibleUserPtr(listBase)) {
            continue;
        }
        for (uint32_t i = 0u; i < listCount; ++i) {
            const uintptr_t entryAddr = listBase + static_cast<uintptr_t>(i) * 0x28ULL;
            uintptr_t drawListPtr = 0u;
            if (ru::seh::SafeReadPtr(entryAddr + 0x20ULL, drawListPtr) && drawListPtr != 0u) {
                if (totalCount < 0x00FFFFFFu) {
                    ++totalCount;
                }
            }
        }
    }

    if (totalCount > 256u) {
        const uint32_t hits = g_overflowSavedCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (hits == 1u || (hits & 63u) == 0u) {
            log::Warn("RendererParticleFix: prevented GenericEntityRenderer::collectDrawLists stack overflow (%u draw lists > 256).",
                      totalCount);
        }
    }

    const auto linearAlloc = reinterpret_cast<LinearAllocFn>(kAddrLinearAllocatorAlloc);
    const uint32_t byteSize = (totalCount << 4) & 0xFFFFFFF0u;
    void* alloc = linearAlloc(
        reinterpret_cast<void*>(arena),
        reinterpret_cast<const char*>(kAddrDrawListsTagString),
        byteSize);

    if (!alloc) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(outStruct + 0x00ULL, 0u);
        (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(outStruct + 0x08ULL, 0ULL);
        return;
    }

    // Pass 2: write entries directly into the LinearAllocator output buffer.
    auto* dst = static_cast<GenericDrawListEntry*>(alloc);
    uint32_t written = 0u;
    for (uint32_t v = 0u; v < viewCount && written < totalCount; ++v) {
        const uintptr_t viewPtr = viewsBegin + (static_cast<uintptr_t>(v) << 6);
        uint32_t listCount = 0u;
        uintptr_t listBase = 0u;
        if (!ru::seh::SafeReadU32(viewPtr + 0x28ULL, listCount) || listCount == 0u) {
            continue;
        }
        if (!ru::seh::SafeReadPtr(viewPtr + 0x30ULL, listBase) || !ru::seh::IsPlausibleUserPtr(listBase)) {
            continue;
        }
        for (uint32_t i = 0u; i < listCount && written < totalCount; ++i) {
            const uintptr_t entryAddr = listBase + static_cast<uintptr_t>(i) * 0x28ULL;
            uintptr_t drawListPtr = 0u;
            if (!ru::seh::SafeReadPtr(entryAddr + 0x20ULL, drawListPtr) || drawListPtr == 0u) {
                continue;
            }
            uint32_t key0 = 0u;
            uint32_t key1 = 0u;
            (void)ru::seh::SafeReadU32(entryAddr + 0x00ULL, key0);
            (void)ru::seh::SafeReadU32(entryAddr + 0x10ULL, key1);
            dst[written].key0        = key0;
            dst[written].key1        = key1;
            dst[written].drawListPtr = static_cast<uint64_t>(drawListPtr);
            ++written;
        }
    }

    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(outStruct + 0x00ULL, written);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(outStruct + 0x08ULL, reinterpret_cast<uintptr_t>(alloc));
}

TurbTlsSlot* GetOrAssignTurbTlsSlot() noexcept {
    const DWORD tlsIdx = g_turbTlsIndex.load(std::memory_order_acquire);
    if (tlsIdx == TLS_OUT_OF_INDEXES) {
        return nullptr;
    }
    if (void* existing = TlsGetValue(tlsIdx)) {
        return static_cast<TurbTlsSlot*>(existing);
    }
    const uint32_t idx = g_turbPoolNext.fetch_add(1u, std::memory_order_relaxed);
    if (idx >= kTurbPoolSlots) {
        return nullptr;
    }
    TurbTlsSlot* slot = &g_turbPool[idx];
    TlsSetValue(tlsIdx, slot);
    return slot;
}

float ComputeTurbulenceNormFactor(uint32_t octaves, float persistence) noexcept {
    const float octPlusOne = static_cast<float>(octaves) + 1.0f;
    if (!std::isfinite(persistence)) {
        return 1.0f / octPlusOne;
    }
    if (std::fabs(persistence - 1.0f) < 1e-6f) {
        return 1.0f / octPlusOne;
    }
    const float pPow = std::pow(persistence, octPlusOne);
    const float denom = 1.0f - pPow;
    if (!std::isfinite(denom) || std::fabs(denom) < 1e-6f) {
        return 1.0f / octPlusOne;
    }
    const float norm = (1.0f - persistence) / denom;
    return std::isfinite(norm) ? norm : (1.0f / octPlusOne);
}

void UpdateThreadTurbulenceParams(SafetyHookContext& ctx, uintptr_t resumeRip) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTurbSetupCalls);
    TurbTlsSlot* slot = GetOrAssignTurbTlsSlot();
    if (!slot) {
        // Pool exhausted (>256 distinct emitter threads); fall back to vanilla path.
        return;
    }

    const uint32_t octaves    = static_cast<uint32_t>(ctx.rcx & 0xFFFFFFFFULL);
    const float    persistence = ctx.xmm2.f32[0];
    slot->params.startOctave  = 1u;
    slot->params.octaves      = octaves;
    slot->params.persistence  = std::isfinite(persistence) ? persistence : 0.5f;
    slot->params.normFactor   = ComputeTurbulenceNormFactor(octaves, slot->params.persistence);
    ctx.rip                   = resumeRip;
}

void OnRibbonPtTurbulanceMid(SafetyHookContext& ctx) {
    UpdateThreadTurbulenceParams(ctx, kAddrRibbonPtTurbResume);
}

void OnQuadPtTurbulanceMid(SafetyHookContext& ctx) {
    UpdateThreadTurbulenceParams(ctx, kAddrQuadPtTurbResume);
}

void OnMeshPtTurbulanceMid(SafetyHookContext& ctx) {
    UpdateThreadTurbulenceParams(ctx, kAddrMeshPtTurbResume);
}

void __fastcall hkPerlinNoiseSample(const void* self, const float* pos, float* outVal) {
    const uint32_t stripeIdx = (GetCurrentThreadId() >> 2u) & (kPerlinStripeCount - 1u);
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_perlinSampleStripes[stripeIdx].count);

    TurbTlsSlot* slot = nullptr;
    if (self == reinterpret_cast<const void*>(kAddrGlobalPerlinNoise)) {
        const DWORD tlsIdx = g_turbTlsIndex.load(std::memory_order_acquire);
        if (tlsIdx != TLS_OUT_OF_INDEXES) {
            slot = static_cast<TurbTlsSlot*>(TlsGetValue(tlsIdx));
        }
    }

    if (slot) {
        g_perlinSampleHook->call<void>(&slot->params, pos, outVal);
        return;
    }

    g_perlinSampleHook->call<void>(self, pos, outVal);
}

void OnLightEffectRandMid(SafetyHookContext& ctx) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    const float minInt = ctx.xmm1.f32[0];
    const float maxInt = ctx.xmm2.f32[0];
    if (!std::isfinite(minInt) || !std::isfinite(maxInt)) {
        return;
    }
    if (std::fabs(maxInt - minInt) <= 1e-6f) {
        ctx.xmm0.f32[0] = minInt;
        ctx.rip         = kAddrLightEffectRandResume;
        return;
    }

    using LcgRangeFn = float(__fastcall*)(void*, float, float);
    auto lcgRange = reinterpret_cast<LcgRangeFn>(kAddrLcgRandomRange);

    const float frameDt = engine::GetSmoothedFrameDelta();
    // At <= 30 FPS, draw a fresh sample every frame for exact 1:1 vanilla parity.
    if (!std::isfinite(frameDt) || frameDt >= (1.0f / 30.0f) - 1e-4f) {
        ctx.xmm0.f32[0] = lcgRange(reinterpret_cast<void*>(kAddrLightEffectRngState), minInt, maxInt);
        ctx.rip         = kAddrLightEffectRandResume;
        return;
    }

    const uintptr_t entity = ctx.rdi;
    float elapsed  = 0.0f;
    float lifetime = 0.0f;
    (void)seh::SafeReadF32(entity + 0xF0ULL, elapsed);
    if (seh::IsPlausibleUserPtr(ctx.rbx)) {
        (void)seh::SafeReadF32(ctx.rbx + 0xD8ULL, lifetime);
    }

    constexpr float kPeriod30Hz = 1.0f / 30.0f;
    float outSample = minInt;

    AcquireSRWLockExclusive(&g_lightFlickerLock);
    LightFlickerSlot* slot  = nullptr;
    LightFlickerSlot* empty = nullptr;
    LightFlickerSlot* lru   = &g_lightFlickerCache[0];
    for (LightFlickerSlot& cand : g_lightFlickerCache) {
        if (cand.entity == entity) {
            slot = &cand;
            break;
        }
        if (!empty && cand.entity == 0ULL) {
            empty = &cand;
        }
        if (cand.lastUse < lru->lastUse) {
            lru = &cand;
        }
    }
    if (!slot) {
        slot = empty ? empty : lru;
    }
    const uint32_t seq = ++g_lightFlickerSeq;
    if (slot->entity != entity) {
        slot->entity      = entity;
        slot->prevElapsed = elapsed;
        slot->accumSec    = 0.0f;
        slot->sample      = lcgRange(reinterpret_cast<void*>(kAddrLightEffectRngState), minInt, maxInt);
        slot->lastUse     = seq;
        outSample         = slot->sample;
    } else {
        float dt = elapsed - slot->prevElapsed;
        if (dt < 0.0f && std::isfinite(lifetime) && lifetime > 0.0f) {
            dt += lifetime;
        }
        if (!std::isfinite(dt) || dt <= 0.0f || dt > 0.25f) {
            dt = frameDt;
        }
        slot->prevElapsed = elapsed;
        slot->accumSec   += dt;
        slot->lastUse     = seq;
        if (slot->accumSec >= kPeriod30Hz) {
            slot->accumSec = std::fmod(slot->accumSec, kPeriod30Hz);
            slot->sample   = lcgRange(reinterpret_cast<void*>(kAddrLightEffectRngState), minInt, maxInt);
        }
        outSample = (std::clamp)(slot->sample, (std::min)(minInt, maxInt), (std::max)(minInt, maxInt));
    }
    ReleaseSRWLockExclusive(&g_lightFlickerLock);

    ctx.xmm0.f32[0] = outSample;
    ctx.rip         = kAddrLightEffectRandResume;
}

double QueryNowMs() noexcept {
    if (g_deferredQpcToMs <= 0.0) {
        return 0.0;
    }
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    return static_cast<double>(qpc.QuadPart) * g_deferredQpcToMs;
}

bool CanStaticModelGrowToMember(uintptr_t entityAddr, uint32_t memberIdx) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    uintptr_t vecBeg = 0u;
    uintptr_t vecEnd = 0u;
    uintptr_t vecCap = 0u;
    if (!ru::seh::SafeReadPtr(entityAddr + kOffStaticModelMembersBegin, vecBeg) ||
        !ru::seh::SafeReadPtr(entityAddr + kOffStaticModelMembersEnd, vecEnd) ||
        !ru::seh::SafeReadPtr(entityAddr + kOffStaticModelMembersCap, vecCap) ||
        vecEnd < vecBeg ||
        vecCap < vecEnd) {
        return false;
    }
    const size_t size = (vecEnd - vecBeg) / kStrideStaticModelMember;
    const size_t cap  = (vecCap - vecBeg) / kStrideStaticModelMember;
    return (static_cast<size_t>(memberIdx) < cap) && (size < cap);
}

void OnStaticModelOnEventLoopMid(SafetyHookContext& ctx) noexcept {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    const uint32_t memberIdx = static_cast<uint32_t>(ctx.rbx & 0xFFFFFFFFULL);
    if (!CanStaticModelGrowToMember(ctx.r15, memberIdx)) {
        ctx.rip = kAddrStaticModelOnEventExit;
    }
}

void OnStaticModelOnPropLoopMid(SafetyHookContext& ctx) noexcept {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    const uint32_t memberIdx = static_cast<uint32_t>(ctx.rbp & 0xFFFFFFFFULL);
    if (!CanStaticModelGrowToMember(ctx.rdi, memberIdx)) {
        ctx.rip = kAddrStaticModelOnPropExit;
    }
}

bool HasDeferredQueueItems(void* updaterPtr) noexcept {
    const auto base = reinterpret_cast<uintptr_t>(updaterPtr);
    if (!ru::seh::IsPlausibleUserPtr(base)) {
        return false;
    }
    uintptr_t headNext = 0u;
    if (!ru::seh::SafeReadPtr(base + 0x18ULL, headNext)) {
        return false;
    }
    return headNext != (base + 0x18ULL);
}

void RunPacedDeferredUpdater(
    void* self,
    const void* info,
    SafetyHookInline& hook,
    bool isCreator) noexcept {
    const float frameMs = engine::GetSmoothedFrameDelta() * 1000.0f;
    const bool loadingOrVanillaCadence =
        !engine::IsGameplaySimActive() ||
        gameplay::IsLoadingBurstWindowActive() ||
        !std::isfinite(frameMs) ||
        frameMs <= 0.0f ||
        frameMs >= 16.0f ||
        g_deferredQpcToMs <= 0.0;

    if (loadingOrVanillaCadence) {
        g_deferredOvershootDebtMs    = 0.0f;
        g_deferredFrameSpentMs       = 0.0f;
        g_lastDeferredFrameSeq       = gameplay::GetMainFrameSequence();
        g_lastDeferredUpdateMs       = 0.0;
        g_creatorStarveFrames        = 0u;
        g_destroyerStarveFrames      = 0u;
        g_nextCreatorBudgetTenthMs   = 30.0f;
        g_nextDestroyerBudgetTenthMs = 50.0f;
        if (hook) {
            hook.call<void>(self, info);
        }
        return;
    }

    const float combinedMs = (std::clamp)(frameMs * 0.20f, 0.8f, 3.0f);
    const uint64_t curFrameSeq = gameplay::GetMainFrameSequence();
    const double nowMs = QueryNowMs();
    if (curFrameSeq != 0ULL) {
        if (g_lastDeferredFrameSeq == 0ULL || curFrameSeq > g_lastDeferredFrameSeq) {
            const uint64_t framesElapsed = (g_lastDeferredFrameSeq == 0ULL)
                ? 4ULL
                : (std::min<uint64_t>)(curFrameSeq - g_lastDeferredFrameSeq, 4ULL);
            g_deferredOvershootDebtMs = (std::max)(
                0.0f,
                g_deferredOvershootDebtMs - combinedMs * static_cast<float>(framesElapsed));
            g_deferredFrameSpentMs = 0.0f;
            g_lastDeferredFrameSeq = curFrameSeq;
        }
    } else if (g_lastDeferredUpdateMs <= 0.0 ||
               nowMs < g_lastDeferredUpdateMs ||
               (nowMs - g_lastDeferredUpdateMs) > static_cast<double>(frameMs) * 0.55) {
        const float framesElapsed = (g_lastDeferredUpdateMs <= 0.0 || nowMs < g_lastDeferredUpdateMs)
            ? 4.0f
            : (std::clamp)(static_cast<float>((nowMs - g_lastDeferredUpdateMs) / static_cast<double>(frameMs)), 1.0f, 4.0f);
        g_deferredOvershootDebtMs = (std::max)(0.0f, g_deferredOvershootDebtMs - combinedMs * framesElapsed);
        g_deferredFrameSpentMs    = 0.0f;
    }

    if (!HasDeferredQueueItems(self)) {
        g_lastDeferredUpdateMs = nowMs;
        if (hook) {
            hook.call<void>(self, info);
        }
        return;
    }

    if (!isCreator) {
        // Respect vanilla DeferredMemberDestroyer's initial 1-frame delay counter (+0x38 < 1).
        int32_t delayCounter = 0;
        if (ru::seh::SafeReadI32(reinterpret_cast<uintptr_t>(self) + 0x38ULL, delayCounter) &&
            delayCounter < 1) {
            g_lastDeferredUpdateMs = nowMs;
            if (hook) {
                hook.call<void>(self, info);
            }
            return;
        }
    }

    uint32_t& starveFrames = isCreator ? g_creatorStarveFrames : g_destroyerStarveFrames;
    const float remainingMs = combinedMs - g_deferredFrameSpentMs - g_deferredOvershootDebtMs;
    if (remainingMs <= 0.15f && starveFrames < kMaxDeferredStarveFrames) {
        ++starveFrames;
        g_lastDeferredUpdateMs = nowMs;
        return;
    }

    starveFrames = 0u;
    const float maxSliceMs = isCreator ? 1.5f : 2.0f;
    const float sliceMs    = (std::clamp)(remainingMs, 0.4f, maxSliceMs);
    if (isCreator) {
        g_nextCreatorBudgetTenthMs = sliceMs * 10.0f;
    } else {
        g_nextDestroyerBudgetTenthMs = sliceMs * 10.0f;
    }

    const double t0 = QueryNowMs();
    if (hook) {
        hook.call<void>(self, info);
    }
    const double t1        = QueryNowMs();
    const float  elapsedMs = (t1 > t0) ? static_cast<float>(t1 - t0) : 0.0f;
    g_lastDeferredUpdateMs = t1;

    g_deferredFrameSpentMs += elapsedMs;
    if (elapsedMs > sliceMs) {
        const float overshoot = elapsedMs - sliceMs;
        g_deferredOvershootDebtMs = (std::min)(g_deferredOvershootDebtMs + overshoot, combinedMs * 2.0f);
    }
}

void __fastcall Hooked_DeferredMemberCreatorUpdate(void* self, const void* info) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    RunPacedDeferredUpdater(self, info, *g_destrCreatorUpdateHook, true);
}

void __fastcall Hooked_DeferredMemberDestroyerUpdate(void* self, const void* info) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    RunPacedDeferredUpdater(self, info, *g_destrDestroyerUpdateHook, false);
}

void OnDestrCreatorBudgetMid(SafetyHookContext& ctx) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (std::isfinite(g_nextCreatorBudgetTenthMs) && g_nextCreatorBudgetTenthMs > 0.0f) {
        ctx.xmm0.f32[0] = (std::clamp)(g_nextCreatorBudgetTenthMs, 4.0f, 30.0f);
    }
}

void OnDestrDestroyerBudgetMid(SafetyHookContext& ctx) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (std::isfinite(g_nextDestroyerBudgetTenthMs) && g_nextDestroyerBudgetTenthMs > 0.0f) {
        ctx.xmm0.f32[0] = (std::clamp)(g_nextDestroyerBudgetTenthMs, 4.0f, 50.0f);
    }
}

void InstallVfxPacingFixes() {
    // 3. VFX-05: LightEffectEntity looping StartDelay double-subtract & high-FPS strobe fix
    bool lightWrapOk = false;
    bool lightRandOk = false;
    if (hooks::VerifyFunctionPdata(kAddrLightEffectUpdBegin, kAddrLightEffectUpdEnd, "LightEffectEntity::update", true)) {
        if (mem::PatchBytesVerified(
                kAddrLightEffectWrapSubSite,
                kSigLightEffectWrapSub,
                kNopLightEffectWrapSub,
                sizeof(kSigLightEffectWrapSub),
                "LightEffectEntity::update(loopWrap)")) {
            g_lightEffectWrapPatched.store(true, std::memory_order_release);
            lightWrapOk = true;
        }
        ru::hooks::HookTransaction txLight;
        txLight.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txLight.AddMidVerified(
                g_lightEffectRandHook,
                kAddrLightEffectRandSite,
                kSigLightEffectRand,
                sizeof(kSigLightEffectRand),
                &OnLightEffectRandMid,
                "LightEffectEntity::update(flicker30Hz)")) {
            txLight.Commit();
            lightRandOk = true;
        }
    }

    // 4. VFX-08 / STUT-02: Shared DeferredMemberCreator/Destroyer pacing + capacity loop guards
    LARGE_INTEGER qpcFreq{};
    if (QueryPerformanceFrequency(&qpcFreq) && qpcFreq.QuadPart > 0) {
        g_deferredQpcToMs = 1000.0 / static_cast<double>(qpcFreq.QuadPart);
    } else {
        g_deferredQpcToMs = 0.0;
    }
    g_lastDeferredUpdateMs       = 0.0;
    g_lastDeferredFrameSeq       = 0ULL;
    g_deferredFrameSpentMs       = 0.0f;
    g_deferredOvershootDebtMs    = 0.0f;
    g_creatorStarveFrames        = 0u;
    g_destroyerStarveFrames      = 0u;
    g_nextCreatorBudgetTenthMs   = 30.0f;
    g_nextDestroyerBudgetTenthMs = 50.0f;

    bool destrCreateOk  = false;
    bool destrDestroyOk = false;
    bool memberLoopGuardOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrDestrCreatorBudgetSite, kAddrDestrCreatorBegin, kAddrDestrCreatorEnd, "DeferredMemberCreator::update", true)) {
        ru::hooks::HookTransaction txDc;
        txDc.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txDc.AddInlineVerified(
                g_destrCreatorUpdateHook,
                kAddrDestrCreatorBegin,
                kAddrDestrCreatorEnd,
                kSigDestrCreatorPrologue,
                sizeof(kSigDestrCreatorPrologue),
                reinterpret_cast<void*>(&Hooked_DeferredMemberCreatorUpdate),
                "DeferredMemberCreator::update(pace)",
                true) &&
            txDc.AddMidVerified(
                g_destrCreatorBudgetHook,
                kAddrDestrCreatorBudgetSite,
                kSigDestrCreatorBudget,
                sizeof(kSigDestrCreatorBudget),
                &OnDestrCreatorBudgetMid,
                "DeferredMemberCreator::update(budget)")) {
            txDc.Commit();
            destrCreateOk = true;
        }
    }
    if (hooks::VerifyFunctionPdataContaining(
            kAddrDestrDestroyerBudgetSite, kAddrDestrDestroyerBegin, kAddrDestrDestroyerEnd, "DeferredMemberDestroyer::update", true)) {
        ru::hooks::HookTransaction txDd;
        txDd.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txDd.AddInlineVerified(
                g_destrDestroyerUpdateHook,
                kAddrDestrDestroyerEntry,
                kAddrDestrDestroyerEntryEnd,
                kSigDestrDestroyerPrologue,
                sizeof(kSigDestrDestroyerPrologue),
                reinterpret_cast<void*>(&Hooked_DeferredMemberDestroyerUpdate),
                "DeferredMemberDestroyer::update(pace)",
                true) &&
            txDd.AddMidVerified(
                g_destrDestroyerBudgetHook,
                kAddrDestrDestroyerBudgetSite,
                kSigDestrDestroyerBudget,
                sizeof(kSigDestrDestroyerBudget),
                &OnDestrDestroyerBudgetMid,
                "DeferredMemberDestroyer::update(budget)")) {
            txDd.Commit();
            destrDestroyOk = true;
        }
    }

    const bool loopGuardTargetsOk =
        hooks::VerifyFunctionPdataContaining(
            kAddrStaticModelOnEventLoop, kAddrStaticModelOnEventBegin, kAddrStaticModelOnEventEnd, "ClientStaticModelGroupEntity::onEvent", true) &&
        hooks::VerifyFunctionPdataContaining(
            kAddrStaticModelOnPropLoop, kAddrStaticModelOnPropBegin, kAddrStaticModelOnPropEnd, "ClientStaticModelGroupEntity::onPropertyChanged", true) &&
        mem::IsMemoryReadable(kAddrStaticModelOnEventExit, sizeof(kSigStaticModelOnEventExit)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrStaticModelOnEventExit), kSigStaticModelOnEventExit, sizeof(kSigStaticModelOnEventExit)) == 0 &&
        mem::IsMemoryReadable(kAddrStaticModelOnPropExit, sizeof(kSigStaticModelOnPropExit)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrStaticModelOnPropExit), kSigStaticModelOnPropExit, sizeof(kSigStaticModelOnPropExit)) == 0;

    if (loopGuardTargetsOk) {
        ru::hooks::HookTransaction txLoop;
        txLoop.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txLoop.AddMidVerified(
                g_staticModelOnEventLoopHook,
                kAddrStaticModelOnEventLoop,
                kSigStaticModelOnEventLoop,
                sizeof(kSigStaticModelOnEventLoop),
                &OnStaticModelOnEventLoopMid,
                "ClientStaticModelGroupEntity::onEvent(capGuard)") &&
            txLoop.AddMidVerified(
                g_staticModelOnPropLoopHook,
                kAddrStaticModelOnPropLoop,
                kSigStaticModelOnPropLoop,
                sizeof(kSigStaticModelOnPropLoop),
                &OnStaticModelOnPropLoopMid,
                "ClientStaticModelGroupEntity::onPropertyChanged(capGuard)")) {
            txLoop.Commit();
            memberLoopGuardOk = true;
        }
    }

    log::Info(
        "RendererParticleFix: VFX & DeferredMember pacing fixes installed (lightWrap=%d, lightFlicker=%d, destrCreate=%d, destrDestroy=%d, memberCapGuards=%d).",
        lightWrapOk ? 1 : 0, lightRandOk ? 1 : 0, destrCreateOk ? 1 : 0, destrDestroyOk ? 1 : 0, memberLoopGuardOk ? 1 : 0);
}

} // namespace

void InstallRendererParticleFixes() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // 1. GenericEntityRenderer::collectDrawLists stack overflow & OOM guard
    if (mem::IsMemoryReadable(kAddrLinearAllocatorAlloc, sizeof(kSigLinearAllocatorAlloc)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrLinearAllocatorAlloc),
                    kSigLinearAllocatorAlloc,
                    sizeof(kSigLinearAllocatorAlloc)) == 0) {
        g_linearAllocVerified.store(true, std::memory_order_release);
        ru::hooks::HookTransaction txCollect;
        txCollect.SetDrainCounter(&g_activeCollectCalls, 200);
        if (txCollect.AddInlineVerified(
                g_collectDrawListsHook,
                kAddrGenericCollectDrawLists,
                kAddrGenericCollectDrawListsEnd,
                kSigGenericCollectDrawLists,
                sizeof(kSigGenericCollectDrawLists),
                reinterpret_cast<void*>(&hkGenericEntityCollectDrawLists),
                "GenericEntityRenderer::collectDrawLists",
                true)) {
            txCollect.Commit();
            log::Info("RendererParticleFix: installed GenericEntityRenderer::collectDrawLists dynamic staging fix.");
        }
    } else {
        log::Warn("RendererParticleFix: LinearAllocator::alloc signature mismatch; collectDrawLists fix skipped.");
    }

    // 3 & 4. LightEffectEntity (VFX-05) & Destruction QPC budget scaling (VFX-08)
    InstallVfxPacingFixes();

    // 2. PtTurbulance per-thread PerlinNoiseParams isolation (eliminates MT race on 0x1419F93F8..0x1419F9404)
    const DWORD tlsIdx = TlsAlloc();
    if (tlsIdx == TLS_OUT_OF_INDEXES) {
        log::Warn("RendererParticleFix: TlsAlloc failed; PtTurbulance MT race fix skipped.");
        return;
    }
    g_turbTlsIndex.store(tlsIdx, std::memory_order_release);

    const bool pdataOk =
        hooks::VerifyFunctionPdataContaining(kAddrRibbonPtTurbSite, kAddrRibbonSimBegin, kAddrRibbonSimEnd, "PtTurbulance(Ribbon)", true) &&
        hooks::VerifyFunctionPdataContaining(kAddrQuadPtTurbSite, kAddrQuadSimBegin, kAddrQuadSimEnd, "PtTurbulance(QuadPoint)", true) &&
        hooks::VerifyFunctionPdataContaining(kAddrMeshPtTurbSite, kAddrMeshSimBegin, kAddrMeshSimEnd, "PtTurbulance(Mesh)", true);

    if (!pdataOk) {
        g_turbTlsIndex.store(TLS_OUT_OF_INDEXES, std::memory_order_release);
        TlsFree(tlsIdx);
        log::Warn("RendererParticleFix: PtTurbulance .pdata verification failed; MT race fix skipped.");
        return;
    }

    bool turbOk = false;
    {
        // Install the 3 PtTurbulance mid-hooks (tracked by g_activeTurbSetupCalls) BEFORE
        // PerlinNoise3D::sample so any rollback only unwinds hooks covered by txTurb's drain counter.
        ru::hooks::HookTransaction txTurb;
        txTurb.SetDrainCounter(&g_activeTurbSetupCalls, 200);
        turbOk =
            txTurb.AddMidVerified(
                g_ribbonPtTurbHook,
                kAddrRibbonPtTurbSite,
                kSigRibbonPtTurb,
                sizeof(kSigRibbonPtTurb),
                &OnRibbonPtTurbulanceMid,
                "EmitterInstance::simulate(Ribbon PtTurbulance)") &&
            txTurb.AddMidVerified(
                g_quadPtTurbHook,
                kAddrQuadPtTurbSite,
                kSigQuadPtTurb,
                sizeof(kSigQuadPtTurb),
                &OnQuadPtTurbulanceMid,
                "EmitterInstance::simulate(QuadPoint PtTurbulance)") &&
            txTurb.AddMidVerified(
                g_meshPtTurbHook,
                kAddrMeshPtTurbSite,
                kSigMeshPtTurb,
                sizeof(kSigMeshPtTurb),
                &OnMeshPtTurbulanceMid,
                "EmitterInstance::simulate(Mesh PtTurbulance)") &&
            txTurb.AddInlineVerified(
                g_perlinSampleHook,
                kAddrPerlinNoiseSample,
                kAddrPerlinNoiseSampleEnd,
                kSigPerlinNoiseSample,
                sizeof(kSigPerlinNoiseSample),
                reinterpret_cast<void*>(&hkPerlinNoiseSample),
                "PerlinNoise3D::sample",
                true);

        if (turbOk) {
            txTurb.Commit();
        }
    }

    if (turbOk) {
        log::Info("RendererParticleFix: installed PtTurbulance per-thread noise isolation (Ribbon/QuadPoint/Mesh + PerlinNoise3D::sample).");
    } else {
        const bool setupDrained = hooks::DrainActiveCalls(g_activeTurbSetupCalls, 250);
        bool perlinDrained = true;
        for (uint32_t i = 0u; i < kPerlinStripeCount; ++i) {
            if (!hooks::DrainActiveCalls(g_perlinSampleStripes[i].count, 250)) {
                perlinDrained = false;
            }
        }
        if (setupDrained && perlinDrained) {
            const DWORD idxToFree = g_turbTlsIndex.exchange(TLS_OUT_OF_INDEXES, std::memory_order_acq_rel);
            if (idxToFree != TLS_OUT_OF_INDEXES) {
                TlsFree(idxToFree);
            }
        }
        log::Warn("RendererParticleFix: PtTurbulance hook transaction rolled back.");
    }

    // Guard NULL / expired weak-pointer dereferences on light/flare unspawn and StaticModelGroup teardown.
    auto installWld02 = [](
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t site,
        uintptr_t begin,
        uintptr_t end,
        const uint8_t* sig,
        size_t sigLen,
        safetyhook::MidHookFn fn,
        const char* label) -> bool {
        if (!hooks::VerifyFunctionPdataContaining(site, begin, end, label, true)) {
            return false;
        }
        hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (tx.AddMidVerified(slot, site, sig, sigLen, fn, label)) {
            tx.Commit();
            return true;
        }
        return false;
    };
    const bool okLight = installWld02(
        g_lightUnspawnGuardHook, kAddrLightUnspawnDeref, kAddrLightUnspawnBegin, kAddrLightUnspawnEnd,
        kSigLightUnspawnDeref, sizeof(kSigLightUnspawnDeref), &OnLightUnspawnDerefGuardMid, "ClientLightComponent::onUnspawn(NullGuard)");
    const bool okFlare = installWld02(
        g_lensFlareUnspawnGuardHook, kAddrLensFlareUnspawnDeref, kAddrLensFlareUnspawnBegin, kAddrLensFlareUnspawnEnd,
        kSigLensFlareUnspawnDeref, sizeof(kSigLensFlareUnspawnDeref), &OnLensFlareUnspawnDerefGuardMid, "ClientLensFlareComponent::onUnspawn(NullGuard)");
    const bool okSmGrp = installWld02(
        g_staticModelGroupMeshGuardHook, kAddrSmGroupMeshDeref, kAddrSmGroupDestroyBegin, kAddrSmGroupDestroyEnd,
        kSigSmGroupMeshDeref, sizeof(kSigSmGroupMeshDeref), &OnSmGroupMeshDerefGuardMid, "ClientStaticModelGroupMember::destroyRenderInstances(NullGuard)");
    log::Info("RendererParticleFix: unspawn NULL guards installed (light=%d, flare=%d, smGroup=%d).",
              okLight ? 1 : 0, okFlare ? 1 : 0, okSmGrp ? 1 : 0);

    // WLD-06: guard ShaderParamsComponentCreator::create 16-slot overflow and EffectManager empty pool.
    const bool okShaderParams = installWld02(
        g_shaderParamsSlotGuardHook, kAddrShaderParamsSite, kAddrShaderParamsBegin, kAddrShaderParamsEnd,
        kSigShaderParams, sizeof(kSigShaderParams), &OnShaderParamsSlotGuardMid, "ShaderParamsComponentCreator::create(SlotGuard)");
    const bool okEffectPool = installWld02(
        g_effectPoolSlotGuardHook, kAddrEffectPoolSite, kAddrEffectPoolBegin, kAddrEffectPoolEnd,
        kSigEffectPool, sizeof(kSigEffectPool), &OnEffectPoolSlotGuardMid, "EffectManager::getOrCreatePoolSlot(EmptyGuard)");
    log::Info("RendererParticleFix (WLD-06): installed (shaderParams=%d, effectPool=%d).",
              okShaderParams ? 1 : 0, okEffectPool ? 1 : 0);

    // WLD-07: sync MeshModel transform on ClientDynamicModelEntity::onTransformChanged and
    // apply fabs() on ClientStaticModelEntity::ctor scale-deviation flag check.
    const bool setXformOk = hooks::VerifyFunctionPdataAndPrologue(
        kAddrMeshModelSetTransformBegin, kAddrMeshModelSetTransformEnd,
        kSigMeshModelSetTransform, sizeof(kSigMeshModelSetTransform),
        "MeshModel::setTransform");
    g_meshModelSetTransformVerified.store(setXformOk, std::memory_order_release);

    bool dynModelOk = false;
    if (setXformOk &&
        hooks::VerifyFunctionPdataAndPrologue(
            kAddrDynModelOnTransformBegin, kAddrDynModelOnTransformEnd,
            kSigDynModelOnTransform, sizeof(kSigDynModelOnTransform),
            "ClientDynamicModelEntity::onTransformChanged")) {
        hooks::HookTransaction dynTx;
        dynTx.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (dynTx.AddInlineVerified(
                g_dynModelOnTransformHook,
                kAddrDynModelOnTransformBegin,
                kAddrDynModelOnTransformEnd,
                kSigDynModelOnTransform,
                sizeof(kSigDynModelOnTransform),
                reinterpret_cast<void*>(&Hooked_DynModelOnTransformChanged),
                "ClientDynamicModelEntity::onTransformChanged(SyncMesh)",
                true)) {
            dynTx.Commit();
            dynModelOk = true;
        }
    }

    const bool staticScaleOk = installWld02(
        g_staticModelScaleFlagHook, kAddrStaticModelScaleSite, kAddrStaticModelCtorBegin, kAddrStaticModelCtorEnd,
        kSigStaticModelScale, sizeof(kSigStaticModelScale), &OnStaticModelScaleFlagMid, "ClientStaticModelEntity::ctor(AbsScale)");
    log::Info("RendererParticleFix (WLD-07): installed (dynModelSync=%d, staticScaleAbs=%d).",
              dynModelOk ? 1 : 0, staticScaleOk ? 1 : 0);

    // STUT-17: replace O(N^2) DecalManager::flushDeferredDestroys erase loop with O(N + D log D) compaction.
    bool decalFlushOk = false;
    if (hooks::VerifyFunctionPdataAndPrologue(
            kAddrDecalFlushBegin, kAddrDecalFlushEnd, kSigDecalFlushProlog, sizeof(kSigDecalFlushProlog),
            "DecalManager::flushDeferredDestroys")) {
        hooks::HookTransaction decalTx;
        decalTx.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (decalTx.AddInlineVerified(
                g_decalFlushHook,
                kAddrDecalFlushBegin,
                kAddrDecalFlushEnd,
                kSigDecalFlushProlog,
                sizeof(kSigDecalFlushProlog),
                reinterpret_cast<void*>(&Hooked_DecalFlushDeferredDestroys),
                "DecalManager::flushDeferredDestroys(LinearCompact)",
                true)) {
            decalTx.Commit();
            decalFlushOk = true;
        }
    }
    log::Info("RendererParticleFix (STUT-17): DecalManager::flushDeferredDestroys linear compaction installed=%d.",
              decalFlushOk ? 1 : 0);
}

void ShutdownRendererParticleFixes() {
    if (g_lightEffectWrapPatched.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytesVerified(
            kAddrLightEffectWrapSubSite,
            kNopLightEffectWrapSub,
            kSigLightEffectWrapSub,
            sizeof(kSigLightEffectWrapSub),
            "LightEffectEntity::update(restoreLoopWrap)");
    }
    if (*g_decalFlushHook)                (void)g_decalFlushHook->disable();
    if (*g_staticModelScaleFlagHook)      (void)g_staticModelScaleFlagHook->disable();
    if (*g_dynModelOnTransformHook)       (void)g_dynModelOnTransformHook->disable();
    if (*g_effectPoolSlotGuardHook)       (void)g_effectPoolSlotGuardHook->disable();
    if (*g_shaderParamsSlotGuardHook)     (void)g_shaderParamsSlotGuardHook->disable();
    if (*g_staticModelGroupMeshGuardHook) (void)g_staticModelGroupMeshGuardHook->disable();
    if (*g_lensFlareUnspawnGuardHook)     (void)g_lensFlareUnspawnGuardHook->disable();
    if (*g_lightUnspawnGuardHook)         (void)g_lightUnspawnGuardHook->disable();
    if (*g_staticModelOnPropLoopHook)     (void)g_staticModelOnPropLoopHook->disable();
    if (*g_staticModelOnEventLoopHook) (void)g_staticModelOnEventLoopHook->disable();
    if (*g_destrDestroyerBudgetHook)   (void)g_destrDestroyerBudgetHook->disable();
    if (*g_destrDestroyerUpdateHook)   (void)g_destrDestroyerUpdateHook->disable();
    if (*g_destrCreatorBudgetHook)     (void)g_destrCreatorBudgetHook->disable();
    if (*g_destrCreatorUpdateHook)     (void)g_destrCreatorUpdateHook->disable();
    if (*g_lightEffectRandHook)        (void)g_lightEffectRandHook->disable();
    if (*g_ribbonPtTurbHook)         (void)g_ribbonPtTurbHook->disable();
    if (*g_quadPtTurbHook)           (void)g_quadPtTurbHook->disable();
    if (*g_meshPtTurbHook)           (void)g_meshPtTurbHook->disable();
    if (*g_perlinSampleHook)         (void)g_perlinSampleHook->disable();
    if (*g_collectDrawListsHook)     (void)g_collectDrawListsHook->disable();

    const bool vfxMiscDrained   = hooks::DrainActiveCalls(g_activeVfxMiscCalls, 250);
    const bool collectDrained   = hooks::DrainActiveCalls(g_activeCollectCalls, 250);
    const bool turbSetupDrained = hooks::DrainActiveCalls(g_activeTurbSetupCalls, 250);
    bool perlinDrained = true;
    for (uint32_t i = 0u; i < kPerlinStripeCount; ++i) {
        if (!hooks::DrainActiveCalls(g_perlinSampleStripes[i].count, 250)) {
            perlinDrained = false;
        }
    }

    if (vfxMiscDrained) {
        if (*g_decalFlushHook)                g_decalFlushHook->reset();
        if (*g_staticModelScaleFlagHook)      g_staticModelScaleFlagHook->reset();
        if (*g_dynModelOnTransformHook)       g_dynModelOnTransformHook->reset();
        if (*g_effectPoolSlotGuardHook)       g_effectPoolSlotGuardHook->reset();
        g_meshModelSetTransformVerified.store(false, std::memory_order_release);
        if (*g_shaderParamsSlotGuardHook)     g_shaderParamsSlotGuardHook->reset();
        if (*g_staticModelGroupMeshGuardHook) g_staticModelGroupMeshGuardHook->reset();
        if (*g_lensFlareUnspawnGuardHook)     g_lensFlareUnspawnGuardHook->reset();
        if (*g_lightUnspawnGuardHook)         g_lightUnspawnGuardHook->reset();
        if (*g_staticModelOnPropLoopHook)     g_staticModelOnPropLoopHook->reset();
        if (*g_staticModelOnEventLoopHook) g_staticModelOnEventLoopHook->reset();
        if (*g_destrDestroyerBudgetHook)   g_destrDestroyerBudgetHook->reset();
        if (*g_destrDestroyerUpdateHook)   g_destrDestroyerUpdateHook->reset();
        if (*g_destrCreatorBudgetHook)     g_destrCreatorBudgetHook->reset();
        if (*g_destrCreatorUpdateHook)     g_destrCreatorUpdateHook->reset();
        if (*g_lightEffectRandHook)        g_lightEffectRandHook->reset();
    } else {
        log::Warn("RendererParticleFix: VFX pacing drain timed out; retaining disabled trampolines.");
    }

    if (collectDrained) {
        if (*g_collectDrawListsHook) g_collectDrawListsHook->reset();
        g_linearAllocVerified.store(false, std::memory_order_release);
    } else {
        log::Warn("RendererParticleFix: collectDrawLists drain timed out; retaining disabled trampoline.");
    }

    if (turbSetupDrained) {
        if (*g_ribbonPtTurbHook) g_ribbonPtTurbHook->reset();
        if (*g_quadPtTurbHook)   g_quadPtTurbHook->reset();
        if (*g_meshPtTurbHook)   g_meshPtTurbHook->reset();
    } else {
        log::Warn("RendererParticleFix: PtTurbulance setup drain timed out; retaining disabled trampolines.");
    }

    if (perlinDrained) {
        if (*g_perlinSampleHook) g_perlinSampleHook->reset();
    } else {
        log::Warn("RendererParticleFix: PerlinNoise3D::sample drain timed out; retaining disabled trampoline.");
    }

    if (turbSetupDrained && perlinDrained) {
        const DWORD tlsIdx = g_turbTlsIndex.exchange(TLS_OUT_OF_INDEXES, std::memory_order_acq_rel);
        if (tlsIdx != TLS_OUT_OF_INDEXES) {
            TlsFree(tlsIdx);
        }
    }
}

} // namespace ru::frostbite
