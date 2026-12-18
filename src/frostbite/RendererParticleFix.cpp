// SPDX-License-Identifier: MIT
#include "frostbite/RendererParticleFix.h"

#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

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
// 4. VFX-08: DeferredMemberCreator (0x140271930) & DeferredMemberDestroyer (0x140271A4C)
//    Fixed 3.0 ms + 5.0 ms = 8.0 ms main-thread QPC budgets cause frame spikes at 120-240 FPS
//    (192% of a 4.17 ms frame). Scale budgets proportionally above 60 FPS while preserving
//    exact 3.0/5.0 ms at <= 60 FPS and guaranteeing >= 1 member processed per frame.
// ============================================================================
constexpr uintptr_t kAddrDestrCreatorBegin       = 0x140271930ULL;
constexpr uintptr_t kAddrDestrCreatorEnd         = 0x140271A27ULL;
constexpr uintptr_t kAddrDestrCreatorBudgetSite  = 0x140271960ULL;
constexpr uintptr_t kAddrDestrDestroyerBegin     = 0x140271A4CULL;
constexpr uintptr_t kAddrDestrDestroyerEnd       = 0x140271B4AULL;
constexpr uintptr_t kAddrDestrDestroyerBudgetSite = 0x140271A79ULL;

constexpr uint8_t kSigDestrCreatorBudget[8] = {
    0xF3, 0x0F, 0x10, 0x0D, 0xF0, 0x1E, 0x19, 0x01, // movss xmm1, [0x141403858]
};
constexpr uint8_t kSigDestrDestroyerBudget[8] = {
    0xF3, 0x0F, 0x10, 0x0D, 0xD7, 0x1D, 0x19, 0x01, // movss xmm1, [0x141403858]
};

ru::NoDestruct<SafetyHookMid> g_destrCreatorBudgetHook{};
ru::NoDestruct<SafetyHookMid> g_destrDestroyerBudgetHook{};
std::atomic<uint32_t>         g_activeVfxMiscCalls{0u};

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

void OnDestrCreatorBudgetMid(SafetyHookContext& ctx) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    const float frameMs = engine::GetSmoothedFrameDelta() * 1000.0f;
    if (std::isfinite(frameMs) && frameMs > 0.0f && frameMs < 16.0f) {
        // xmm0 is in tenths of a millisecond (30.0f == 3.0 ms); scale to ~18% of frame time.
        ctx.xmm0.f32[0] = (std::clamp)(frameMs * 1.8f, 7.5f, 30.0f);
    }
}

void OnDestrDestroyerBudgetMid(SafetyHookContext& ctx) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    const float frameMs = engine::GetSmoothedFrameDelta() * 1000.0f;
    if (std::isfinite(frameMs) && frameMs > 0.0f && frameMs < 16.0f) {
        // xmm0 is in tenths of a millisecond (50.0f == 5.0 ms); scale to ~25% of frame time.
        ctx.xmm0.f32[0] = (std::clamp)(frameMs * 2.5f, 10.0f, 50.0f);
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

    // 4. VFX-08: DeferredMemberCreator / DeferredMemberDestroyer high-FPS QPC budget scaling
    bool destrCreateOk  = false;
    bool destrDestroyOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrDestrCreatorBudgetSite, kAddrDestrCreatorBegin, kAddrDestrCreatorEnd, "DeferredMemberCreator::update", true)) {
        ru::hooks::HookTransaction txDc;
        txDc.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txDc.AddMidVerified(
                g_destrCreatorBudgetHook,
                kAddrDestrCreatorBudgetSite,
                kSigDestrCreatorBudget,
                sizeof(kSigDestrCreatorBudget),
                &OnDestrCreatorBudgetMid,
                "DeferredMemberCreator::update")) {
            txDc.Commit();
            destrCreateOk = true;
        }
    }
    if (hooks::VerifyFunctionPdataContaining(
            kAddrDestrDestroyerBudgetSite, kAddrDestrDestroyerBegin, kAddrDestrDestroyerEnd, "DeferredMemberDestroyer::update", true)) {
        ru::hooks::HookTransaction txDd;
        txDd.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txDd.AddMidVerified(
                g_destrDestroyerBudgetHook,
                kAddrDestrDestroyerBudgetSite,
                kSigDestrDestroyerBudget,
                sizeof(kSigDestrDestroyerBudget),
                &OnDestrDestroyerBudgetMid,
                "DeferredMemberDestroyer::update")) {
            txDd.Commit();
            destrDestroyOk = true;
        }
    }

    log::Info(
        "RendererParticleFix: VFX pacing fixes installed (lightWrap=%d, lightFlicker=%d, destrCreateBudget=%d, destrDestroyBudget=%d).",
        lightWrapOk ? 1 : 0, lightRandOk ? 1 : 0, destrCreateOk ? 1 : 0, destrDestroyOk ? 1 : 0);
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
    if (*g_destrDestroyerBudgetHook) (void)g_destrDestroyerBudgetHook->disable();
    if (*g_destrCreatorBudgetHook)   (void)g_destrCreatorBudgetHook->disable();
    if (*g_lightEffectRandHook)      (void)g_lightEffectRandHook->disable();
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
        if (*g_destrDestroyerBudgetHook) g_destrDestroyerBudgetHook->reset();
        if (*g_destrCreatorBudgetHook)   g_destrCreatorBudgetHook->reset();
        if (*g_lightEffectRandHook)      g_lightEffectRandHook->reset();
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
