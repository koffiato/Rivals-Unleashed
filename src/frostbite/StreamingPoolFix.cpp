// SPDX-License-Identifier: MIT
#include "frostbite/StreamingPoolFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::frostbite {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 TextureStreamingManager addresses:
// - TextureStreamingManager::registerCompartmentTextures   : 0x1405AE4B0..0x1405AE7CF
//   - Slot watermark bump (streamed highWater / static lowWater): 0x1405AE5F6 (24B clear to 0x1405AE60E)
//   - Skip-texture loop tail                                     : 0x1405AE78C
//   - Pending upload queue fixed_vector push (+0xA80C0..+0xA80D0): 0x1405AE76E (26B clear to 0x1405AE788)
// - TextureStreamingManager::unregisterCompartmentTextures : 0x1405B0890..0x1405B0AFD
//   - Texture handle unpack (ax -> r10d & 0x7FFF)                : 0x1405B0919 (clear to 0x1405B099D)
//   - Skip-texture loop tail                                     : 0x1405B0AC2
// - Frostbite mutex lock / unlock (RtlEnter/LeaveCriticalSection): 0x140162FC0 / 0x140164890
constexpr uintptr_t kAddrTsmRegisterBegin    = 0x1405AE4B0ULL;
constexpr uintptr_t kAddrTsmRegisterEnd      = 0x1405AE7CFULL;
constexpr uintptr_t kAddrTsmAllocSlotSite    = 0x1405AE5F6ULL;
constexpr uintptr_t kAddrTsmRegisterSkip     = 0x1405AE78CULL;
constexpr uintptr_t kAddrTsmPendingPushSite  = 0x1405AE76EULL;
constexpr uintptr_t kAddrTsmPendingPushSkip  = 0x1405AE788ULL;

constexpr uintptr_t kAddrTsmUnregisterBegin  = 0x1405B0890ULL;
constexpr uintptr_t kAddrTsmUnregisterEnd    = 0x1405B0AFDULL;
constexpr uintptr_t kAddrTsmUnregHandleSite  = 0x1405B0919ULL;
constexpr uintptr_t kAddrTsmUnregSkip        = 0x1405B0AC2ULL;

constexpr uintptr_t kAddrMutexLock           = 0x140162FC0ULL;
constexpr uintptr_t kAddrMutexUnlock         = 0x140164890ULL;

// Verified NFS14.exe v1.4.0.0 x64 MeshStreamingManager addresses:
// - MeshStreamingManager::registerCompartmentMeshes : 0x1405D6CD0..0x1405D7081
//   - m_meshSlots (+0x50/+0x58/+0x60, 2,048 x 0x150B) push     : 0x1405D6DDD (35B clear to 0x1405D6E00)
//   - Skip-mesh loop tail                                       : 0x1405D7037
//   - m_pendingStreamIn (+0xC4208/+0xC4210/+0xC4218) push #1    : 0x1405D6E3E (26B clear to 0x1405D6E58)
// - MeshStreamingManager::sub_1405D6B60 body chunk  : 0x1405D6BB1..0x1405D6CAE
//   - m_pendingStreamIn (+0xC4208/+0xC4210/+0xC4218) push #2    : 0x1405D6C69 (27B clear to 0x1405D6C84)
constexpr uintptr_t kAddrMsmRegisterBegin    = 0x1405D6CD0ULL;
constexpr uintptr_t kAddrMsmRegisterEnd      = 0x1405D7081ULL;
constexpr uintptr_t kAddrMsmSlotPushSite     = 0x1405D6DDDULL;
constexpr uintptr_t kAddrMsmSlotPushSkip     = 0x1405D7037ULL;
constexpr uintptr_t kAddrMsmPendingPush1Site = 0x1405D6E3EULL;
constexpr uintptr_t kAddrMsmPendingPush1Skip = 0x1405D6E58ULL;

constexpr uintptr_t kAddrMsmSubBodyBegin     = 0x1405D6BB1ULL;
constexpr uintptr_t kAddrMsmSubBodyEnd       = 0x1405D6CAEULL;
constexpr uintptr_t kAddrMsmPendingPush2Site = 0x1405D6C69ULL;
constexpr uintptr_t kAddrMsmPendingPush2Skip = 0x1405D6C84ULL;

// Verified NFS14.exe v1.4.0.0 x64 TextureStreamingManager::processPendingUploads (.pdata 0x1405F7D40..0x1405F8124):
// - Both live sync upload branches skip `add r15d, [rdi+0x248]` whenever `[rdi+0x270] == NULL`
//   (always true for sync creates), disabling MaxFrameTextureCreateSize (+0x4C) completely:
//     - Site 1 (op==0 create): 0x1405F7E8C (`cmp qword ptr [rdi+0x270], 0; je +0x0C`, 10B)
//     - Site 2 (op==1 update): 0x1405F7EEB (`cmp qword ptr [rdi+0x270], 0; je -0x53`, 10B)
// - Budget entry mid-hook:  0x1405F7DB1 (`xor r15d, r15d; xor r12d, r12d`, 6B; r13d = maxBytes, [rsp+0x30] = maxCount)
// - Post-upload QPC checks: 0x1405F7EC6 (op==0) & 0x1405F7F25 (op==1) (`mov rbx, [rsp+0x78]`, 5B each; clears r14b on deadline)
constexpr uintptr_t kAddrTsmUploadsBegin         = 0x1405F7D40ULL;
constexpr uintptr_t kAddrTsmUploadsEnd           = 0x1405F8124ULL;
constexpr uintptr_t kAddrTsmUploadsBudgetMid     = 0x1405F7DB1ULL;
constexpr uintptr_t kAddrTsmUploadsBypass1Site   = 0x1405F7E8CULL;
constexpr uintptr_t kAddrTsmUploadsPostCreateMid = 0x1405F7EC6ULL;
constexpr uintptr_t kAddrTsmUploadsBypass2Site   = 0x1405F7EEBULL;
constexpr uintptr_t kAddrTsmUploadsPostUpdateMid = 0x1405F7F25ULL;

constexpr uintptr_t kSafetyHookMidRspShift       = sizeof(uintptr_t);
constexpr uint32_t  kDrivingMaxTextureCreates    = 16u;
constexpr uint32_t  kDrivingMaxTextureBytes      = 16384u * 1024u; // 16 MiB/frame driving budget (QPC deadline guards spikes)

// Verified NFS14.exe v1.4.0.0 x64 TextureStreamingManager::update chunk 6 (.pdata 0x1405AFF54..0x1405B0218):
// Stock advances textures by only m_currentLoadedMipCount + 1 per request, turning a 4-mip jump
// into 4 separate chunk reads and uploads. Site 0x1405B0087 (`lea ebx, [r15+r12]; cmp ebx, [rsi+0xAC15C]`)
// sits right after computing the byte cost of +1 mip and before the budget check / eviction loop.
constexpr uintptr_t kAddrTsmUpdateChunk6Begin    = 0x1405AFF54ULL;
constexpr uintptr_t kAddrTsmUpdateChunk6End      = 0x1405B0218ULL;
constexpr uintptr_t kAddrTsmMipStepMid           = 0x1405B0087ULL;
constexpr uintptr_t kAddrTsmMipStepSkip          = 0x1405B01C4ULL;
constexpr uint8_t   kSigTsmMipStepMid[10] = {
    0x43, 0x8D, 0x1C, 0x27,             // lea ebx, [r15 + r12]
    0x3B, 0x9E, 0x5C, 0xC1, 0x0A, 0x00, // cmp ebx, dword ptr [rsi + 0xAC15C]
};

constexpr uint8_t kExpectedUploadsBypass1[10] = {
    0x48, 0x83, 0xBF, 0x70, 0x02, 0x00, 0x00, 0x00, // cmp qword ptr [rdi+0x270], 0
    0x74, 0x0C,                                     // je 0x1405F7EA2
};
constexpr uint8_t kExpectedUploadsBypass2[10] = {
    0x48, 0x83, 0xBF, 0x70, 0x02, 0x00, 0x00, 0x00, // cmp qword ptr [rdi+0x270], 0
    0x74, 0xAD,                                     // je 0x1405F7EA2
};
constexpr uint8_t kNop10[10] = {
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
};

constexpr size_t   kOffMsmSlotsEnd           = 0x58ULL;
constexpr size_t   kOffMsmSlotsCap           = 0x60ULL;
constexpr size_t   kMsmSlotStride            = 0x150ULL;
constexpr size_t   kOffMsmPendingEnd         = 0xC4210ULL;
constexpr size_t   kOffMsmPendingCap         = 0xC4218ULL;

constexpr size_t   kOffTsmMutex              = 0x10ULL;
constexpr size_t   kOffTsmSlotStride         = 0x40ULL;
constexpr size_t   kOffTsmSlotTotalMips      = 0x38ULL;
constexpr size_t   kOffTsmSlotLoadedMips     = 0x3BULL;
constexpr size_t   kOffTsmSlotWantedMips     = 0x3DULL;
constexpr size_t   kOffTsmHighWater          = 0x80040ULL; // streamed [0, highWater)
constexpr size_t   kOffTsmLowWater           = 0x80044ULL; // static   [lowWater, 0x2000)
constexpr size_t   kOffTsmPendingEnd         = 0xA80C8ULL;
constexpr size_t   kOffTsmPendingCap         = 0xA80D0ULL;
constexpr size_t   kOffTsmSettingsPtr        = 0xAC148ULL;
constexpr size_t   kOffTsmSettingsEnable     = 0x5CULL;
constexpr size_t   kOffTsmSettingsOnlyWanted = 0x61ULL;
constexpr size_t   kOffTsmStreamBudgetBytes  = 0xAC15CULL;
constexpr uint32_t kTsmSlotCap               = 0x2000u;    // 8,192 dual-ended pool slots

using FnMutexOp = void(__fastcall*)(void*);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookMid>    g_tsmAllocHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmPendingPushHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmUnregHandleHook{};
ru::NoDestruct<SafetyHookInline> g_tsmUnregisterHook{};
ru::NoDestruct<SafetyHookMid>    g_msmSlotPushHook{};
ru::NoDestruct<SafetyHookMid>    g_msmPendingPush1Hook{};
ru::NoDestruct<SafetyHookMid>    g_msmPendingPush2Hook{};
ru::NoDestruct<SafetyHookMid>    g_tsmUploadsBudgetHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmUploadsPostCreateHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmUploadsPostUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmMipStepHook{};

std::atomic<uint32_t> g_activePoolCalls{0u};
std::atomic<bool>     g_tsmUploadsPacingArmed{false};
std::atomic<int64_t>  g_uploadBudgetTicks{0};
std::atomic<int64_t>  g_uploadDeadlineQpc{0};
std::atomic<uint32_t> g_tsmCollisionSkipCount{0u};
std::atomic<uint32_t> g_tsmPendingSkipCount{0u};
std::atomic<uint32_t> g_tsmInvalidHandleCount{0u};
std::atomic<uint32_t> g_msmSlotSkipCount{0u};
std::atomic<uint32_t> g_msmPendingSkipCount{0u};

// Caller MUST hold [tsm + kOffTsmMutex].
// Slot index i lives at (tsm + (i + 1) * 0x40); *slot == 0 marks a fully retired free slot.
void CompactTsmWatermarksLocked(uintptr_t tsm) noexcept {
    uint32_t highWater = 0u;
    uint32_t lowWater  = 0u;
    if (!ru::seh::SafeReadU32(tsm + kOffTsmHighWater, highWater) ||
        !ru::seh::SafeReadU32(tsm + kOffTsmLowWater, lowWater)) {
        return;
    }
    if (highWater > kTsmSlotCap || lowWater > kTsmSlotCap || highWater > lowWater) {
        return;
    }

    uint32_t newHigh = highWater;
    while (newHigh > 0u) {
        uintptr_t texPtr = 0;
        const uintptr_t slotAddr = tsm + static_cast<size_t>(newHigh) * kOffTsmSlotStride; // index (newHigh - 1) + 1
        if (!ru::seh::SafeReadPtr(slotAddr, texPtr) || texPtr != 0) {
            break;
        }
        --newHigh;
    }

    uint32_t newLow = lowWater;
    while (newLow < kTsmSlotCap) {
        uintptr_t texPtr = 0;
        const uintptr_t slotAddr = tsm + static_cast<size_t>(newLow + 1u) * kOffTsmSlotStride;
        if (!ru::seh::SafeReadPtr(slotAddr, texPtr) || texPtr != 0) {
            break;
        }
        ++newLow;
    }

    if (newHigh != highWater) {
        *reinterpret_cast<uint32_t*>(tsm + kOffTsmHighWater) = newHigh;
    }
    if (newLow != lowWater) {
        *reinterpret_cast<uint32_t*>(tsm + kOffTsmLowWater) = newLow;
    }
}

void OnTsmAllocSlot(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uintptr_t tsm = ctx.r14;
    if (!tsm) {
        return;
    }

    const bool isStatic = (ctx.rsi & 0xFFULL) != 0ULL;
    auto isFull = [tsm, isStatic]() noexcept -> bool {
        uint32_t highWater = 0u;
        uint32_t lowWater  = 0u;
        if (!ru::seh::SafeReadU32(tsm + kOffTsmHighWater, highWater) ||
            !ru::seh::SafeReadU32(tsm + kOffTsmLowWater, lowWater)) {
            return true;
        }
        return (highWater >= lowWater) ||
               (lowWater > kTsmSlotCap) ||
               (!isStatic && highWater >= kTsmSlotCap) ||
               (isStatic && lowWater == 0u);
    };

    if (!isFull()) {
        return;
    }

    // Reclaim any trailing empty slots from either end under the already-held m_lock before dropping.
    CompactTsmWatermarksLocked(tsm);
    if (!isFull()) {
        return;
    }

    const uint32_t n = g_tsmCollisionSkipCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 4u) {
        uint32_t hi = 0u;
        uint32_t lo = 0u;
        (void)ru::seh::SafeReadU32(tsm + kOffTsmHighWater, hi);
        (void)ru::seh::SafeReadU32(tsm + kOffTsmLowWater, lo);
        log::Warn("StreamingPoolFix: TextureStreamingManager pool full (high=%u, low=%u, static=%d); skipping registration (#%u).",
                  hi, lo, isStatic ? 1 : 0, n);
    }
    ctx.rip = kAddrTsmRegisterSkip;
}

void OnTsmPendingPush(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uintptr_t tsm = ctx.r14;
    if (!tsm) {
        return;
    }

    uintptr_t mpEnd = 0;
    uintptr_t mpCap = 0;
    if (!ru::seh::SafeReadPtr(tsm + kOffTsmPendingEnd, mpEnd) ||
        !ru::seh::SafeReadPtr(tsm + kOffTsmPendingCap, mpCap)) {
        return;
    }
    if (mpEnd + sizeof(uint16_t) <= mpCap) {
        return;
    }

    const uint32_t n = g_tsmPendingSkipCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 4u) {
        log::Warn("StreamingPoolFix: TextureStreamingManager pending upload queue full; skipping enqueue (#%u).", n);
    }
    ctx.rip = kAddrTsmPendingPushSkip;
}

void OnTsmUnregisterHandle(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uint16_t handle = static_cast<uint16_t>(ctx.rax & 0xFFFFULL);
    const uint32_t index  = static_cast<uint32_t>(handle & 0x7FFFu);
    if (handle != 0xFFFFu && index < kTsmSlotCap) {
        return;
    }

    const uint32_t n = g_tsmInvalidHandleCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 4u) {
        log::Warn("StreamingPoolFix: TextureStreamingManager::unregister skipped invalid handle 0x%04X (#%u).",
                  static_cast<unsigned>(handle), n);
    }
    ctx.rip = kAddrTsmUnregSkip;
}

void __fastcall hkTsmUnregisterCompartmentTextures(void* self, void* arg2, void* arg3, uint32_t count, void* arg5) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    g_tsmUnregisterHook->call<void>(self, arg2, arg3, count, arg5);

    if (!self) {
        return;
    }
    const uintptr_t tsm = reinterpret_cast<uintptr_t>(self);
    uintptr_t settings  = 0;
    uint8_t enabled     = 0u;
    if (!ru::seh::SafeReadPtr(tsm + kOffTsmSettingsPtr, settings) || !settings ||
        !ru::seh::SafeReadU8(settings + kOffTsmSettingsEnable, enabled) || enabled == 0u) {
        return;
    }

    void* const mutex = reinterpret_cast<void*>(tsm + kOffTsmMutex);
    reinterpret_cast<FnMutexOp>(kAddrMutexLock)(mutex);
    CompactTsmWatermarksLocked(tsm);
    reinterpret_cast<FnMutexOp>(kAddrMutexUnlock)(mutex);
}

void OnMsmSlotPush(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uintptr_t msm = ctx.rsi;
    if (!msm) {
        return;
    }

    uintptr_t mpEnd = 0;
    uintptr_t mpCap = 0;
    if (!ru::seh::SafeReadPtr(msm + kOffMsmSlotsEnd, mpEnd) ||
        !ru::seh::SafeReadPtr(msm + kOffMsmSlotsCap, mpCap)) {
        return;
    }
    if (mpEnd + kMsmSlotStride <= mpCap) {
        return;
    }

    const uint32_t n = g_msmSlotSkipCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 4u) {
        log::Warn("StreamingPoolFix: MeshStreamingManager m_meshSlots (2048) full; skipping mesh registration (#%u).", n);
    }
    ctx.rip = kAddrMsmSlotPushSkip;
}

void GuardMsmPendingStreamInPush(SafetyHookContext& ctx, uintptr_t skipTarget, const char* siteName) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uintptr_t msm = ctx.rsi;
    if (!msm) {
        return;
    }

    uintptr_t mpEnd = 0;
    uintptr_t mpCap = 0;
    if (!ru::seh::SafeReadPtr(msm + kOffMsmPendingEnd, mpEnd) ||
        !ru::seh::SafeReadPtr(msm + kOffMsmPendingCap, mpCap)) {
        return;
    }
    if (mpEnd + sizeof(uint16_t) <= mpCap) {
        return;
    }

    const uint32_t n = g_msmPendingSkipCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= 4u) {
        log::Warn("StreamingPoolFix: MeshStreamingManager m_pendingStreamIn (2048) full at %s; skipping enqueue (#%u).",
                  siteName, n);
    }
    ctx.rip = skipTarget;
}

void OnMsmPendingPush1(SafetyHookContext& ctx) {
    GuardMsmPendingStreamInPush(ctx, kAddrMsmPendingPush1Skip, "registerCompartmentMeshes");
}

void OnMsmPendingPush2(SafetyHookContext& ctx) {
    GuardMsmPendingStreamInPush(ctx, kAddrMsmPendingPush2Skip, "sub_1405D6B60");
}

void OnTsmUploadsBudgetMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
    if (ru::state::IsLoadingBurstWindowActive()) {
        // Use the engine's unlimited sentinels (0 bytes, 0 creates) during loading bursts so
        // NOPping the sync byte-budget bypass never throttles loading screens or Leave Garage.
        ctx.r13 = 0ULL;
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x48ULL, 0u);
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x30ULL, 0u);
        g_uploadDeadlineQpc.store(0, std::memory_order_relaxed);
        return;
    }

    ctx.r13 = kDrivingMaxTextureBytes;
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x48ULL, kDrivingMaxTextureBytes);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x30ULL, kDrivingMaxTextureCreates);

    const int64_t budgetTicks = g_uploadBudgetTicks.load(std::memory_order_relaxed);
    if (budgetTicks > 0) {
        LARGE_INTEGER now{};
        if (QueryPerformanceCounter(&now)) {
            g_uploadDeadlineQpc.store(now.QuadPart + budgetTicks, std::memory_order_relaxed);
            return;
        }
    }
    g_uploadDeadlineQpc.store(0, std::memory_order_relaxed);
}

void CheckTsmUploadsTimeBudget(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    if ((ctx.r14 & 0xFFULL) == 0ULL) {
        return;
    }
    const int64_t deadline = g_uploadDeadlineQpc.load(std::memory_order_relaxed);
    if (deadline <= 0) {
        return;
    }
    LARGE_INTEGER now{};
    if (QueryPerformanceCounter(&now) && now.QuadPart >= deadline) {
        // Clearing r14b lets processPendingUploads keep scanning and re-queueing remaining items
        // into the next-frame vector without dropping any pending textures.
        ctx.r14 &= ~0xFFULL;
    }
}

void OnTsmUploadsPostCreateMid(SafetyHookContext& ctx) noexcept {
    CheckTsmUploadsTimeBudget(ctx);
}

void OnTsmUploadsPostUpdateMid(SafetyHookContext& ctx) noexcept {
    CheckTsmUploadsTimeBudget(ctx);
}

bool SafeReadU16Local(uintptr_t addr, uint16_t& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr) || addr > (0x00007FFFFFFEFFFFULL - sizeof(uint16_t))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint16_t*>(addr);
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return false;
    }
}

void OnTsmMipStepMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    // Skip the over-budget drain path (r13b != 0).
    if ((ctx.r13 & 0xFFULL) != 0ULL) {
        return;
    }

    const uintptr_t tsm     = ctx.rsi;
    const uintptr_t pairPtr = ctx.r14;
    const uintptr_t texDesc = ctx.rax;
    if (!ru::seh::IsPlausibleUserPtr(tsm) ||
        !ru::seh::IsPlausibleUserPtr(pairPtr) ||
        !ru::seh::IsPlausibleUserPtr(texDesc)) {
        return;
    }

    uint16_t slotIdx = 0u;
    if (!SafeReadU16Local(pairPtr + 0x04ULL, slotIdx) || slotIdx >= kTsmSlotCap) {
        return;
    }

    uint32_t budget = 0u;
    if (!ru::seh::SafeReadU32(tsm + kOffTsmStreamBudgetBytes, budget)) {
        return;
    }
    const uint32_t used = static_cast<uint32_t>(ctx.r15);

    const uintptr_t slotAddr = tsm + 0x40ULL + static_cast<size_t>(slotIdx) * kOffTsmSlotStride;
    uint8_t totalMips  = 0u;
    uint8_t curMips    = 0u;
    uint8_t wantedMips = 0u;
    if (!ru::seh::SafeReadU8(slotAddr + kOffTsmSlotTotalMips, totalMips) ||
        !ru::seh::SafeReadU8(slotAddr + kOffTsmSlotLoadedMips, curMips) ||
        !ru::seh::SafeReadU8(slotAddr + kOffTsmSlotWantedMips, wantedMips)) {
        return;
    }

    uint8_t onlyWanted = 1u;
    uintptr_t settings = 0ULL;
    if (ru::seh::SafeReadPtr(tsm + kOffTsmSettingsPtr, settings) &&
        ru::seh::IsPlausibleUserPtr(settings)) {
        (void)ru::seh::SafeReadU8(settings + kOffTsmSettingsOnlyWanted, onlyWanted);
    }

    const uint64_t firstStepBytes = static_cast<uint32_t>(ctx.r12);
    const bool isOpportunistic = (onlyWanted == 0u && curMips >= wantedMips);
    if (isOpportunistic && (used >= budget || static_cast<uint64_t>(used) + firstStepBytes > budget)) {
        // Opportunistic spare-pool prefill must never evict resident textures once budget is full.
        ctx.rip = kAddrTsmMipStepSkip;
        return;
    }

    if (used >= budget) {
        return;
    }

    const uint8_t goal = (onlyWanted == 0u)
        ? totalMips
        : ((wantedMips < totalMips) ? wantedMips : totalMips);
    if (totalMips == 0u || totalMips > 16u || goal <= curMips + 1u) {
        return;
    }

    uint16_t sliceCount = 0u;
    if (!SafeReadU16Local(texDesc + 0x16ULL, sliceCount) || sliceCount == 0u) {
        return;
    }

    uint64_t accBytes = firstStepBytes;
    if (static_cast<uint64_t>(used) + accBytes > budget) {
        return;
    }

    uint8_t bestTarget = static_cast<uint8_t>(curMips + 1u);
    for (uint32_t m = static_cast<uint32_t>(curMips) + 2u; m <= static_cast<uint32_t>(goal); ++m) {
        const uint32_t mipIdx = static_cast<uint32_t>(totalMips) - m;
        if (mipIdx >= 16u) {
            break;
        }
        uint32_t mipSize = 0u;
        if (!ru::seh::SafeReadU32(texDesc + 0x2CULL + static_cast<size_t>(mipIdx) * 4u, mipSize)) {
            break;
        }
        const uint64_t addBytes = static_cast<uint64_t>(mipSize) * static_cast<uint64_t>(sliceCount);
        if (static_cast<uint64_t>(used) + accBytes + addBytes > budget) {
            break;
        }
        accBytes += addBytes;
        bestTarget = static_cast<uint8_t>(m);
    }

    if (bestTarget > static_cast<uint8_t>(curMips + 1u) && accBytes <= 0xFFFFFFFFULL) {
        const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
        ctx.rdi = (ctx.rdi & ~0xFFULL) | static_cast<uint64_t>(bestTarget);
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(origRsp + 0x31ULL, bestTarget);
        ctx.r12 = accBytes;
    }
}

} // namespace

void InstallStreamingPoolFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kSigTsmAlloc[15] = {
        0x40, 0x84, 0xF6, 0x75, 0x13, 0x41, 0x8B, 0xAE,
        0x40, 0x00, 0x08, 0x00, 0x8D, 0x45, 0x01,
    };
    static constexpr uint8_t kSigTsmPendingPush[18] = {
        0x49, 0x8B, 0x8E, 0xC8, 0x80, 0x0A, 0x00,
        0x48, 0x8D, 0x41, 0x02,
        0x49, 0x89, 0x86, 0xC8, 0x80, 0x0A, 0x00,
    };
    static constexpr uint8_t kSigTsmUnregHandle[16] = {
        0x44, 0x0F, 0xB7, 0xD0, 0x41, 0x8B, 0xF2, 0x81,
        0xE6, 0xFF, 0x7F, 0x00, 0x00, 0x48, 0xFF, 0xC6,
    };
    static constexpr uint8_t kSigTsmUnregister[16] = {
        0x4C, 0x89, 0x44, 0x24, 0x18, 0x55, 0x56, 0x57,
        0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    };
    static constexpr uint8_t kSigMsmSlotPush[12] = {
        0x48, 0x81, 0x46, 0x58, 0x50, 0x01, 0x00, 0x00,
        0x48, 0x8B, 0x7E, 0x58,
    };
    static constexpr uint8_t kSigMsmPendingPush[18] = {
        0x48, 0x8B, 0x8E, 0x10, 0x42, 0x0C, 0x00,
        0x48, 0x8D, 0x41, 0x02,
        0x48, 0x89, 0x86, 0x10, 0x42, 0x0C, 0x00,
    };

    if (!ru::hooks::VerifyFunctionPdata(kAddrTsmRegisterBegin, kAddrTsmRegisterEnd, "TSM::registerCompartmentTextures", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrMsmRegisterBegin, kAddrMsmRegisterEnd, "MSM::registerCompartmentMeshes", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrMsmSubBodyBegin, kAddrMsmSubBodyEnd, "MSM::sub_1405D6B60", true)) {
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activePoolCalls, 200);

    const bool ok =
        tx.AddMidVerified(g_tsmAllocHook, kAddrTsmAllocSlotSite, kSigTsmAlloc, sizeof(kSigTsmAlloc), &OnTsmAllocSlot, "TSM::registerSlotBound") &&
        tx.AddMidVerified(g_tsmPendingPushHook, kAddrTsmPendingPushSite, kSigTsmPendingPush, sizeof(kSigTsmPendingPush), &OnTsmPendingPush, "TSM::registerPendingBound") &&
        tx.AddMidVerified(g_tsmUnregHandleHook, kAddrTsmUnregHandleSite, kSigTsmUnregHandle, sizeof(kSigTsmUnregHandle), &OnTsmUnregisterHandle, "TSM::unregisterHandleGuard") &&
        tx.AddInlineVerified(g_tsmUnregisterHook, kAddrTsmUnregisterBegin, kAddrTsmUnregisterEnd, kSigTsmUnregister, sizeof(kSigTsmUnregister), reinterpret_cast<void*>(&hkTsmUnregisterCompartmentTextures), "TSM::unregisterCompact", true) &&
        tx.AddMidVerified(g_msmSlotPushHook, kAddrMsmSlotPushSite, kSigMsmSlotPush, sizeof(kSigMsmSlotPush), &OnMsmSlotPush, "MSM::meshSlotsBound") &&
        tx.AddMidVerified(g_msmPendingPush1Hook, kAddrMsmPendingPush1Site, kSigMsmPendingPush, sizeof(kSigMsmPendingPush), &OnMsmPendingPush1, "MSM::pendingStreamInBound1") &&
        tx.AddMidVerified(g_msmPendingPush2Hook, kAddrMsmPendingPush2Site, kSigMsmPendingPush, sizeof(kSigMsmPendingPush), &OnMsmPendingPush2, "MSM::pendingStreamInBound2");

    if (ok) {
        tx.Commit();
        log::Info("StreamingPoolFix: armed (TSM 8192-slot guard/compaction + MSM 2048-slot/pendingStreamIn guards).");
    } else {
        tx.Rollback();
        log::Warn("StreamingPoolFix: verification or hook install failed; rolled back.");
    }

    // Pace synchronous render-thread texture creates during driving while keeping full burst
    // throughput during loading screens, and fix the sync byte-budget bypass at 0x1405F7E8C/EEB.
    static constexpr uint8_t kSigTsmUploadsBudget[6] = {
        0x45, 0x33, 0xFF, // xor r15d, r15d
        0x45, 0x33, 0xE4, // xor r12d, r12d
    };
    static constexpr uint8_t kSigTsmUploadsPost[10] = {
        0x48, 0x8B, 0x5C, 0x24, 0x78, // mov rbx, [rsp+0x78]
        0x48, 0x8B, 0x74, 0x24, 0x70, // mov rsi, [rsp+0x70]
    };

    if (ru::hooks::VerifyFunctionPdata(kAddrTsmUploadsBegin, kAddrTsmUploadsEnd, "TSM::processPendingUploads", true)) {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            // 1.5 ms per-frame render-thread upload cap during live driving (>= 1 upload always runs).
            g_uploadBudgetTicks.store((freq.QuadPart * 3LL) / 2000LL, std::memory_order_release);
        }

        ru::hooks::HookTransaction uploadTx;
        uploadTx.SetDrainCounter(&g_activePoolCalls, 200);
        const bool uploadOk =
            uploadTx.AddBytePatchVerified(kAddrTsmUploadsBypass1Site, kExpectedUploadsBypass1, kNop10, sizeof(kNop10), "TSM::syncSizeBypassCreate") &&
            uploadTx.AddBytePatchVerified(kAddrTsmUploadsBypass2Site, kExpectedUploadsBypass2, kNop10, sizeof(kNop10), "TSM::syncSizeBypassUpdate") &&
            uploadTx.AddMidVerified(g_tsmUploadsBudgetHook, kAddrTsmUploadsBudgetMid, kSigTsmUploadsBudget, sizeof(kSigTsmUploadsBudget), &OnTsmUploadsBudgetMid, "TSM::uploadBudgetEntry") &&
            uploadTx.AddMidVerified(g_tsmUploadsPostCreateHook, kAddrTsmUploadsPostCreateMid, kSigTsmUploadsPost, sizeof(kSigTsmUploadsPost), &OnTsmUploadsPostCreateMid, "TSM::uploadBudgetPostCreate") &&
            uploadTx.AddMidVerified(g_tsmUploadsPostUpdateHook, kAddrTsmUploadsPostUpdateMid, kSigTsmUploadsPost, sizeof(kSigTsmUploadsPost), &OnTsmUploadsPostUpdateMid, "TSM::uploadBudgetPostUpdate");

        if (uploadOk) {
            uploadTx.Commit();
            g_tsmUploadsPacingArmed.store(true, std::memory_order_release);
            log::Info("StreamingPoolFix: sync texture-upload byte budget restored + pacing armed (load=unlimited, driving=%u/f, 16 MiB/f, 1.5 ms).",
                      kDrivingMaxTextureCreates);
        } else {
            uploadTx.Rollback();
            log::Warn("StreamingPoolFix: processPendingUploads pacing verification failed; rolled back.");
        }
    }

    if (ru::hooks::VerifyFunctionPdata(kAddrTsmUpdateChunk6Begin, kAddrTsmUpdateChunk6End, "TSM::updateChunk6", true)) {
        ru::hooks::HookTransaction mipTx;
        mipTx.SetDrainCounter(&g_activePoolCalls, 200);
        if (mipTx.AddMidVerified(g_tsmMipStepHook, kAddrTsmMipStepMid, kSigTsmMipStepMid, sizeof(kSigTsmMipStepMid), &OnTsmMipStepMid, "TSM::directMipJump")) {
            mipTx.Commit();
            log::Info("StreamingPoolFix: direct-to-wanted mip stepping armed at 0x%llX.",
                      static_cast<unsigned long long>(kAddrTsmMipStepMid));
        } else {
            mipTx.Rollback();
            log::Warn("StreamingPoolFix: direct-to-wanted mip hook verification failed; rolled back.");
        }
    }
}

} // namespace ru::frostbite
