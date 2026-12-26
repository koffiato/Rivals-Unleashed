// SPDX-License-Identifier: MIT
#include "profiler/HookProfiler.h"
#include "profiler/ProfilerHostClient.h"

#include "core/Callbacks.h"
#include "core/Logger.h"

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

namespace ru::profiler {
namespace {

constexpr size_t kMaxMidSlots   = 384u;
constexpr size_t kMaxHookRecs   = 512u;

#pragma warning(push)
#pragma warning(disable: 4324)
struct alignas(64) MidSlot {
    std::atomic<uintptr_t>     target{0};
    std::atomic<void*>         origDetour{nullptr};
    const char*                label         = nullptr;
    bool                       emitTracyZone = true;
    char                       shortName[64]{};
    tracy::SourceLocationData  srcLoc{};
    std::atomic<uint64_t>      totalCalls{0};
    std::atomic<uint64_t>      frameCalls{0};
    std::atomic<uint64_t>      frameTicks{0};
    std::atomic<uint64_t>      peakTicks{0};
};
#pragma warning(pop)

// Per-particle / per-emitter worker loop mid-hooks fire tens of millions of times per capture;
// keep call counters for HUD/CSV summaries while skipping QPC and Tracy zone emission.
bool IsUltraHotWorkerMidTarget(uintptr_t target) noexcept {
    switch (target) {
        case 0x1401D8E6FULL: // ribbon lifetime update age
        case 0x1401DC7A0ULL: // ribbon simulate EfNormTime clamp
        case 0x1401EAF9DULL: // ribbon builder variant 1 EfNormTime clamp
        case 0x1401EFB33ULL: // ribbon builder variant 2 EfNormTime clamp
        case 0x140209BE1ULL: // emitter postStep lifetime frame count
        case 0x1401DDE34ULL: // ribbon bbox EMA
        case 0x1401E3DF4ULL: // quad bbox EMA
        case 0x1401EA1FEULL: // mesh bbox EMA
        case 0x1401DD1A1ULL: // ribbon turbulence white noise
        case 0x1401E31C3ULL: // quad turbulence white noise
        case 0x1401E92DDULL: // mesh turbulence white noise
        case 0x140204599ULL: // emitter quad motion stretch dispatch
            return true;
        default:
            return false;
    }
}

MidSlot             g_midSlots[kMaxMidSlots]{};
std::atomic<size_t> g_midSlotCount{0};
std::atomic<bool>   g_loggedOverflow{false};

SRWLOCK             g_hookRecLock = SRWLOCK_INIT;
InstalledHookRecord g_hookRecs[kMaxHookRecs]{};
size_t              g_hookRecCount = 0;

void UpdateAtomicMax(std::atomic<uint64_t>& dst, uint64_t val) noexcept {
    uint64_t cur = dst.load(std::memory_order_relaxed);
    while (val > cur && !dst.compare_exchange_weak(cur, val, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

void FormatShortName(char* out, size_t cap, uintptr_t target, const char* label) noexcept {
    if (out == nullptr || cap == 0) {
        return;
    }
    if (label != nullptr && label[0] != '\0') {
        std::snprintf(out, cap, "RU:%s", label);
    } else {
        std::snprintf(out, cap, "RU:0x%llX", static_cast<unsigned long long>(target));
    }
    out[cap - 1] = '\0';
}

template <size_t I>
void MidHookTrampoline(SafetyHookContext& ctx) {
    MidSlot& slot = g_midSlots[I];
    auto* orig = reinterpret_cast<safetyhook::MidHookFn>(slot.origDetour.load(std::memory_order_acquire));
    if (orig == nullptr) {
        return;
    }
    if (!slot.emitTracyZone) {
        orig(ctx);
        slot.totalCalls.fetch_add(1u, std::memory_order_relaxed);
        slot.frameCalls.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    const int64_t t0 = QueryQpcNow();
    {
        tracy::ScopedZone ___tracy_ru_mid(&slot.srcLoc, 0, tracy::IsProfilerStarted());
        orig(ctx);
    }
    const int64_t dt = QueryQpcNow() - t0;
    const uint64_t ticks = (dt > 0) ? static_cast<uint64_t>(dt) : 0u;
    slot.totalCalls.fetch_add(1u, std::memory_order_relaxed);
    slot.frameCalls.fetch_add(1u, std::memory_order_relaxed);
    slot.frameTicks.fetch_add(ticks, std::memory_order_relaxed);
    UpdateAtomicMax(slot.peakTicks, ticks);
}

template <size_t... Is>
constexpr auto MakeTrampolineTable(std::index_sequence<Is...>) noexcept {
    return std::array<safetyhook::MidHookFn, sizeof...(Is)>{ &MidHookTrampoline<Is>... };
}

constexpr auto kMidTrampolines = MakeTrampolineTable(std::make_index_sequence<kMaxMidSlots>{});

void* WrapMidHookBridge(uintptr_t target, void* origDetour, const char* label) noexcept {
    return WrapMidHook(target, origDetour, label);
}

void RecordHookBridge(uint8_t kind, uintptr_t target, const char* label) noexcept {
    RecordInstalledHook(kind, target, label);
}

} // namespace

void RegisterHookProfilerCallbacks() noexcept {
    if (const auto* api = GetActiveProfilerHostApi()) {
        if (api->setMidHookWrapCallback != nullptr) {
            api->setMidHookWrapCallback(&WrapMidHookBridge);
        }
        if (api->setHookRecordCallback != nullptr) {
            api->setHookRecordCallback(&RecordHookBridge);
        }
        return;
    }
    ru::events::SetMidHookWrapCallback(&WrapMidHookBridge);
    ru::events::SetHookRecordCallback(&RecordHookBridge);
}

void* WrapMidHook(uintptr_t target, void* origDetour, const char* label) noexcept {
    if (target == 0 || origDetour == nullptr) {
        return origDetour;
    }
    const size_t idx = g_midSlotCount.fetch_add(1u, std::memory_order_acq_rel);
    if (idx >= kMaxMidSlots) {
        g_midSlotCount.store(kMaxMidSlots, std::memory_order_release);
        if (!g_loggedOverflow.exchange(true, std::memory_order_relaxed)) {
            ru::log::Warn("HookProfiler: mid-hook wrapper table full (%zu slots); leaving remaining hooks unwrapped.",
                          kMaxMidSlots);
        }
        return origDetour;
    }
    MidSlot& slot = g_midSlots[idx];
    slot.label = (label != nullptr) ? label : "";
    slot.emitTracyZone = !IsUltraHotWorkerMidTarget(target);
    FormatShortName(slot.shortName, sizeof(slot.shortName), target, slot.label);
    slot.srcLoc = tracy::SourceLocationData{
        slot.shortName,
        "RU_MidHook",
        __FILE__,
        static_cast<uint32_t>(__LINE__),
        0
    };
    slot.origDetour.store(origDetour, std::memory_order_release);
    slot.target.store(target, std::memory_order_release);
    return reinterpret_cast<void*>(kMidTrampolines[idx]);
}

void RecordInstalledHook(uint8_t kind, uintptr_t target, const char* label) noexcept {
    if (target == 0) {
        return;
    }
    AcquireSRWLockExclusive(&g_hookRecLock);
    for (size_t i = 0; i < g_hookRecCount; ++i) {
        if (g_hookRecs[i].target == target && g_hookRecs[i].kind == kind) {
            ReleaseSRWLockExclusive(&g_hookRecLock);
            return;
        }
    }
    if (g_hookRecCount < kMaxHookRecs) {
        g_hookRecs[g_hookRecCount++] = InstalledHookRecord{
            kind,
            target,
            (label != nullptr) ? label : "",
        };
    }
    ReleaseSRWLockExclusive(&g_hookRecLock);
}

bool IsRuHookedTarget(uintptr_t target) noexcept {
    if (target == 0) {
        return false;
    }
    bool found = false;
    AcquireSRWLockShared(&g_hookRecLock);
    for (size_t i = 0; i < g_hookRecCount; ++i) {
        if (g_hookRecs[i].target == target) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_hookRecLock);
    return found;
}

size_t GetMidHookSlotCount() noexcept {
    const size_t n = g_midSlotCount.load(std::memory_order_acquire);
    return (n > kMaxMidSlots) ? kMaxMidSlots : n;
}

size_t CopyInstalledHooks(InstalledHookRecord* out, size_t maxCount) noexcept {
    if (out == nullptr || maxCount == 0) {
        return 0;
    }
    AcquireSRWLockShared(&g_hookRecLock);
    const size_t n = (g_hookRecCount < maxCount) ? g_hookRecCount : maxCount;
    for (size_t i = 0; i < n; ++i) {
        out[i] = g_hookRecs[i];
    }
    ReleaseSRWLockShared(&g_hookRecLock);
    return n;
}

void ConsumeFrameMidHookSummary(
    MidHookStatSnapshot* outTop,
    size_t maxCount,
    size_t& outTopCount,
    uint64_t& outTotalCalls,
    double& outTotalMs,
    size_t& outActiveHooks) noexcept {
    outTopCount    = 0;
    outTotalCalls  = 0;
    outTotalMs     = 0.0;
    outActiveHooks = 0;

    const double qpcToMs = QueryQpcFrequencyInvMs();
    const size_t count   = GetMidHookSlotCount();
    MidHookStatSnapshot all[kMaxMidSlots]{};
    size_t active = 0;

    for (size_t i = 0; i < count; ++i) {
        MidSlot& slot = g_midSlots[i];
        const uint64_t calls = slot.frameCalls.exchange(0u, std::memory_order_relaxed);
        const uint64_t ticks = slot.frameTicks.exchange(0u, std::memory_order_relaxed);
        const uint64_t peak  = slot.peakTicks.load(std::memory_order_relaxed);
        if (calls == 0 && ticks == 0) {
            continue;
        }
        const double ms = static_cast<double>(ticks) * qpcToMs;
        outTotalCalls += calls;
        outTotalMs    += ms;
        all[active++] = MidHookStatSnapshot{
            slot.label ? slot.label : "",
            slot.target.load(std::memory_order_relaxed),
            slot.totalCalls.load(std::memory_order_relaxed),
            calls,
            ms,
            static_cast<double>(peak) * qpcToMs,
        };
    }

    outActiveHooks = active;
    if (outTop == nullptr || maxCount == 0 || active == 0) {
        return;
    }

    std::sort(all, all + active, [](const MidHookStatSnapshot& a, const MidHookStatSnapshot& b) {
        return a.frameMs > b.frameMs;
    });
    const size_t n = (active < maxCount) ? active : maxCount;
    for (size_t i = 0; i < n; ++i) {
        outTop[i] = all[i];
    }
    outTopCount = n;
}

} // namespace ru::profiler
