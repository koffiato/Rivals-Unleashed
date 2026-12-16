// SPDX-License-Identifier: MIT
#include "frostbite/RendererParticleFix.h"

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
    if (*g_ribbonPtTurbHook)     (void)g_ribbonPtTurbHook->disable();
    if (*g_quadPtTurbHook)       (void)g_quadPtTurbHook->disable();
    if (*g_meshPtTurbHook)       (void)g_meshPtTurbHook->disable();
    if (*g_perlinSampleHook)     (void)g_perlinSampleHook->disable();
    if (*g_collectDrawListsHook) (void)g_collectDrawListsHook->disable();

    const bool collectDrained   = hooks::DrainActiveCalls(g_activeCollectCalls, 250);
    const bool turbSetupDrained = hooks::DrainActiveCalls(g_activeTurbSetupCalls, 250);
    bool perlinDrained = true;
    for (uint32_t i = 0u; i < kPerlinStripeCount; ++i) {
        if (!hooks::DrainActiveCalls(g_perlinSampleStripes[i].count, 250)) {
            perlinDrained = false;
        }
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
