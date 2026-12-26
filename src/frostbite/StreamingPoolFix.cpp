// SPDX-License-Identifier: MIT
#include "frostbite/StreamingPoolFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <windows.h>
#include <dxgi.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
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
// - Budget entry mid-hook:  0x1405F7DBA (`mov [rbp-0x78], r12; lea rax, [rbp-0x68]; mov [rbp-0x70], rax`, 12B;
//   runs right after `mov r14b, 1`, so clearing r14b skips new uploads without dropping queued items)
// - Post-upload checks:     0x1405F7EC6 (op==0) & 0x1405F7F25 (op==1) (`mov rbx, [rsp+0x78]`, 5B each; clears r14b)
constexpr uintptr_t kAddrTsmUploadsBegin         = 0x1405F7D40ULL;
constexpr uintptr_t kAddrTsmUploadsEnd           = 0x1405F8124ULL;
constexpr uintptr_t kAddrTsmUploadsBudgetMid     = 0x1405F7DBAULL;
constexpr uintptr_t kAddrTsmUploadsGateMid       = 0x1405F7E1CULL;
constexpr uintptr_t kAddrTsmUploadsEvictBypassDest = 0x1405F7E25ULL;
constexpr uintptr_t kAddrTsmUploadsBypass1Site   = 0x1405F7E8CULL;
constexpr uintptr_t kAddrTsmUploadsPostCreateMid = 0x1405F7EC6ULL;
constexpr uintptr_t kAddrTsmUploadsBypass2Site   = 0x1405F7EEBULL;
constexpr uintptr_t kAddrTsmUploadsPostUpdateMid = 0x1405F7F25ULL;

constexpr uintptr_t kAddrTsmReqMipBegin              = 0x1405AF770ULL;
constexpr uintptr_t kAddrTsmReqMipEnd                = 0x1405AF9CDULL;
constexpr uintptr_t kAddrTsmReqMipEnqueueMid         = 0x1405AF944ULL;
constexpr size_t    kOffTsmSlotPoolIndex             = 0x3EULL;

// Verified NFS14.exe v1.4.0.0 x64 UI on-demand texture streaming addresses:
// - UIStreamingTextureManager::isAnyTextureLoading (.pdata 0x140662140..0x1406621DF)
//   Sole caller: UIScreenTextureCache::requestStreamingTexture (0x1406572EA).
// - UIScreenTextureCache::update_chunk2 (.pdata 0x1406577D6..0x14065785A)
//   Hardcoded 10-frame eviction check runs at 0x1406577E3; eviction begins at 0x1406577E9.
constexpr uintptr_t kAddrUiStreamIsAnyLoadingBegin   = 0x140662140ULL;
constexpr uintptr_t kAddrUiStreamIsAnyLoadingEnd     = 0x1406621DFULL;
constexpr size_t    kOffUiStreamActiveBuckets        = 0x38ULL;
constexpr size_t    kOffUiStreamActiveBucketCount    = 0x40ULL;
constexpr size_t    kOffUiStreamNodeState            = 0x158ULL;
constexpr size_t    kOffUiStreamNodeNext             = 0x168ULL;
constexpr uint32_t  kUiStreamMaxConcurrentLoads      = 16u;

constexpr uintptr_t kAddrUiTexCacheUpdateChunk2Begin = 0x1406577D6ULL;
constexpr uintptr_t kAddrUiTexCacheUpdateChunk2End   = 0x14065785AULL;
constexpr uintptr_t kAddrUiTexCacheEvictMid          = 0x1406577E9ULL;
constexpr uintptr_t kAddrUiTexCacheSkipTarget        = 0x14065783AULL;
constexpr size_t    kOffUiTexCacheEntryUnusedFrames  = 0x28ULL;
constexpr size_t    kOffUiTexCacheEntryIsLoading     = 0x2CULL;
constexpr size_t    kOffUiTexCacheEntryTexture       = 0x30ULL;
constexpr float     kUiTexCacheGarageTtlSec          = 60.0f;
constexpr float     kUiTexCacheWorldTtlSec           = 15.0f;
constexpr float     kUiTexCacheLoadingTtlSec         = 10.0f;

constexpr uint32_t  kOnDemandPoolBytes               = 32u * 1024u * 1024u;

constexpr uintptr_t kAddrTsmResizePoolBegin      = 0x1405B05C0ULL;
constexpr uintptr_t kAddrTsmResizePoolEnd        = 0x1405B06BBULL;
constexpr uintptr_t kGlobalDx11RenderDevicePtr   = ru::frostbite::kGlobalDx11RenderDevice;
constexpr size_t    kOffDx11DeviceAdapter        = 0x158ULL;
constexpr size_t    kOffTsmSettingsPoolSizeKiB   = 0x2CULL;
constexpr size_t    kOffTsmSettingsHeadroomKiB   = 0x30ULL;

constexpr uintptr_t kAddrMsmPollEntryChunkBegin  = 0x1405DB3DBULL;
constexpr uintptr_t kAddrMsmPollEntryChunkEnd    = 0x1405DB534ULL;
constexpr uintptr_t kAddrMsmPollEntryMid         = 0x1405DB3EFULL;
constexpr uintptr_t kAddrMsmPollCommitChunkBegin = 0x1405DB57DULL;
constexpr uintptr_t kAddrMsmPollCommitChunkEnd   = 0x1405DB689ULL;
constexpr uintptr_t kAddrMsmPollCommitMid        = 0x1405DB57DULL;
constexpr uintptr_t kAddrMsmPollDeferTarget      = 0x1405DB4ACULL;
constexpr uintptr_t kAddrMsmFlushBegin           = 0x1405BD1B0ULL;
constexpr uintptr_t kAddrMsmFlushEnd             = 0x1405BD4D3ULL;
constexpr uintptr_t kAddrMsmFlushPollMid         = 0x1405BD29AULL;
constexpr uintptr_t kAddrMsmFlushDeferTarget     = 0x1405BD2D7ULL;
constexpr uintptr_t kAddrMsmFlushCommitMid       = 0x1405BD2F3ULL;
constexpr size_t    kOffMsmSlotLodCount          = 0xBEULL;
constexpr size_t    kOffMsmSlotLodByteSizeBase   = 0xC8ULL;
constexpr size_t    kOffMsmSlotPendingLodBase    = 0x108ULL;

constexpr uintptr_t kSafetyHookMidRspShift       = sizeof(uintptr_t);
constexpr double    kDrivingDmaBytesPerSec       = 192.0 * 1024.0 * 1024.0;
constexpr int64_t   kDrivingDmaBurstBytes        = 4LL * 1024LL * 1024LL;
constexpr int64_t   kDrivingDmaDebtFloorBytes    = -4LL * 1024LL * 1024LL;
constexpr int64_t   kDrivingDmaMinFrameBytes     = 256LL * 1024LL;
constexpr uint32_t  kDrivingMaxAsyncInFlight     = 6u;
constexpr uint32_t  kDrivingMaxCreatesPerFrame   = 6u;
constexpr uint32_t  kDrivingMsmMaxBytesPerFrame  = 2u * 1024u * 1024u;
constexpr uint32_t  kDrivingMsmMaxSlotsPerFrame  = 12u;
constexpr size_t    kOffTexUploadReqBytes        = 0x248ULL;
constexpr size_t    kOffTexUploadReqOp           = 0x278ULL;

constexpr uintptr_t kGlobalUiSystemPtr           = 0x141D09F10ULL;
constexpr uintptr_t kGlobalStreamingGatePtr      = 0x141D08BC8ULL;
constexpr size_t    kOffStreamingGateBegin       = 0x18ULL;
constexpr size_t    kOffStreamingGateEnd         = 0x20ULL;
constexpr size_t    kMaxStreamingGateEntries     = 64u;
constexpr size_t    kOffUiSysLoadingScreen       = 0x6A0ULL;
constexpr size_t    kOffUiLoadingState           = 0x10ULL;
constexpr size_t    kOffUiLoadingWantShown       = 0x14ULL;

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
ru::NoDestruct<SafetyHookMid>    g_tsmUploadsGateHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmUploadsPostCreateHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmUploadsPostUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmMipStepHook{};
ru::NoDestruct<SafetyHookInline> g_tsmResizePoolHook{};
ru::NoDestruct<SafetyHookMid>    g_msmPollEntryHook{};
ru::NoDestruct<SafetyHookMid>    g_msmPollCommitHook{};
ru::NoDestruct<SafetyHookInline> g_msmFlushHook{};
ru::NoDestruct<SafetyHookMid>    g_msmFlushPollHook{};
ru::NoDestruct<SafetyHookMid>    g_msmFlushCommitHook{};
ru::NoDestruct<SafetyHookMid>    g_tsmReqMipPrioHook{};
ru::NoDestruct<SafetyHookInline> g_uiStreamIsAnyLoadingHook{};
ru::NoDestruct<SafetyHookMid>    g_uiTexCacheEvictHook{};

std::atomic<uint32_t> g_activePoolCalls{0u};
std::atomic<bool>     g_uploadItemIsCancelledUpdate{false};
std::atomic<bool>     g_uploadRestoreZeroR14b{false};
std::atomic<int64_t>  g_qpcFreq{0};
std::atomic<int64_t>  g_uploadBudgetTicks{0};
std::atomic<int64_t>  g_uploadDeadlineQpc{0};
std::atomic<int64_t>  g_uploadLastTickQpc{0};
std::atomic<int64_t>  g_dmaTokenBytes{kDrivingDmaBurstBytes};
std::atomic<int64_t>  g_msmBudgetTicks{0};
std::atomic<int64_t>  g_msmPollDeadlineQpc{0};
std::atomic<uint32_t> g_msmPollCommittedCount{0u};
std::atomic<uint32_t> g_msmPollCommittedBytes{0u};
std::atomic<bool>     g_msmPollBudgetExceeded{false};
std::atomic<int64_t>  g_msmFlushDeadlineQpc{0};
std::atomic<uint32_t> g_msmFlushCommittedCount{0u};
std::atomic<uint32_t> g_msmFlushCommittedBytes{0u};
std::atomic<bool>     g_msmFlushBudgetExceeded{false};
std::atomic<uint32_t> g_lastLoggedPoolMiB{0u};
std::atomic<uint32_t> g_lastLoggedHeadroomMiB{0u};
std::atomic<bool>     g_loggedOnDemandPoolResize{false};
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

int64_t NowQpc() noexcept {
    LARGE_INTEGER now{};
    return QueryPerformanceCounter(&now) ? now.QuadPart : 0;
}

uint64_t QueryDedicatedVramBytesSeh() noexcept {
    __try {
        const uintptr_t devAddr = *reinterpret_cast<const uintptr_t*>(kGlobalDx11RenderDevicePtr);
        if (!ru::seh::IsPlausibleUserPtr(devAddr)) {
            return 0ULL;
        }
        auto* adapter = *reinterpret_cast<IDXGIAdapter* const*>(devAddr + kOffDx11DeviceAdapter);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(adapter))) {
            return 0ULL;
        }
        DXGI_ADAPTER_DESC desc{};
        if (FAILED(adapter->GetDesc(&desc))) {
            return 0ULL;
        }
        return static_cast<uint64_t>(desc.DedicatedVideoMemory);
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return 0ULL;
    }
}

bool __fastcall hkTsmResizeBackendPool(
    void* self,
    void* backendDesc,
    int32_t poolIndex,
    uint32_t poolSizeBytes,
    uint32_t headroomKiB) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    if (poolIndex == 0 && self != nullptr) {
        constexpr uint64_t kOneGiB = 1024ULL * 1024ULL * 1024ULL;
        const uint64_t vramBytes = QueryDedicatedVramBytesSeh();
        const uintptr_t tsmAddr  = reinterpret_cast<uintptr_t>(self);

        uintptr_t settings = 0ULL;
        const bool hasSettings =
            ru::seh::SafeReadPtr(tsmAddr + kOffTsmSettingsPtr, settings) &&
            ru::seh::IsPlausibleUserPtr(settings);

        uint32_t newPoolBytes   = poolSizeBytes;
        uint32_t newHeadroomKiB = headroomKiB;

        // Keep (PoolSize + PoolHeadroomSize) strictly below 2 GiB for signed 32-bit math in TSM::update.
        if (vramBytes >= 6ULL * kOneGiB) {
            constexpr uint32_t kPoolKiB     = 1536u * 1024u;
            constexpr uint32_t kHeadroomKiB = 128u * 1024u;
            newPoolBytes   = kPoolKiB * 1024u;
            newHeadroomKiB = kHeadroomKiB;
            if (hasSettings) {
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(settings + kOffTsmSettingsPoolSizeKiB, kPoolKiB);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(settings + kOffTsmSettingsHeadroomKiB, kHeadroomKiB);
            }
        } else if (vramBytes >= 4ULL * kOneGiB) {
            constexpr uint32_t kPoolKiB     = 1024u * 1024u;
            constexpr uint32_t kHeadroomKiB = 64u * 1024u;
            newPoolBytes   = kPoolKiB * 1024u;
            newHeadroomKiB = kHeadroomKiB;
            if (hasSettings) {
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(settings + kOffTsmSettingsPoolSizeKiB, kPoolKiB);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(settings + kOffTsmSettingsHeadroomKiB, kHeadroomKiB);
            }
        } else {
            uint32_t curPoolKiB = 0u;
            if (hasSettings &&
                ru::seh::SafeReadU32(settings + kOffTsmSettingsPoolSizeKiB, curPoolKiB) &&
                curPoolKiB <= 1900u * 1024u &&
                newHeadroomKiB < 32u * 1024u) {
                newHeadroomKiB = 32u * 1024u;
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(settings + kOffTsmSettingsHeadroomKiB, newHeadroomKiB);
            }
        }

        uint32_t logPoolKiB = newPoolBytes >> 10u;
        if (logPoolKiB == 0u && hasSettings) {
            (void)ru::seh::SafeReadU32(settings + kOffTsmSettingsPoolSizeKiB, logPoolKiB);
        }
        const uint32_t logPoolMiB     = logPoolKiB >> 10u;
        const uint32_t logHeadroomMiB = newHeadroomKiB >> 10u;
        if (g_lastLoggedPoolMiB.exchange(logPoolMiB, std::memory_order_relaxed) != logPoolMiB ||
            g_lastLoggedHeadroomMiB.exchange(logHeadroomMiB, std::memory_order_relaxed) != logHeadroomMiB) {
            log::Info("StreamingPoolFix: resized texture pool 0 (vram=%llu MiB, pool=%u MiB, headroom=%u MiB).",
                      static_cast<unsigned long long>(vramBytes >> 20u),
                      logPoolMiB,
                      logHeadroomMiB);
        }

        return g_tsmResizePoolHook->call<bool>(self, backendDesc, poolIndex, newPoolBytes, newHeadroomKiB);
    }
    if (poolIndex == 2 && self != nullptr &&
        poolSizeBytes > 0u && poolSizeBytes < kOnDemandPoolBytes) {
        if (!g_loggedOnDemandPoolResize.exchange(true, std::memory_order_relaxed)) {
            log::Info("StreamingPoolFix: resized on-demand texture pool 2 (%u KiB -> %u KiB).",
                      poolSizeBytes >> 10u,
                      kOnDemandPoolBytes >> 10u);
        }
        return g_tsmResizePoolHook->call<bool>(self, backendDesc, poolIndex, kOnDemandPoolBytes, headroomKiB);
    }

    return g_tsmResizePoolHook->call<bool>(self, backendDesc, poolIndex, poolSizeBytes, headroomKiB);
}

bool IsEngineLoadingGateActive() noexcept {
    uintptr_t gatePtr = 0ULL;
    if (ru::state::IsScreenFadeActiveCached() &&
        ru::seh::SafeReadPtr(kGlobalStreamingGatePtr, gatePtr) &&
        ru::seh::IsPlausibleUserPtr(gatePtr)) {
        uintptr_t gateBeg = 0ULL;
        uintptr_t gateEnd = 0ULL;
        if (ru::seh::SafeReadPtr(gatePtr + kOffStreamingGateBegin, gateBeg) &&
            ru::seh::SafeReadPtr(gatePtr + kOffStreamingGateEnd, gateEnd)) {
            const uintptr_t span = (gateEnd > gateBeg) ? (gateEnd - gateBeg) : 0ULL;
            if (span > 0ULL &&
                (span & 7ULL) == 0ULL &&
                span <= kMaxStreamingGateEntries * sizeof(uintptr_t)) {
                return true;
            }
        }
    }
    uintptr_t uiSys = 0ULL;
    uintptr_t uiLoad = 0ULL;
    if (ru::seh::SafeReadPtr(kGlobalUiSystemPtr, uiSys) &&
        ru::seh::IsPlausibleUserPtr(uiSys) &&
        ru::seh::SafeReadPtr(uiSys + kOffUiSysLoadingScreen, uiLoad) &&
        ru::seh::IsPlausibleUserPtr(uiLoad)) {
        uint32_t state = 0u;
        uint8_t wantShown = 0u;
        if (ru::seh::SafeReadU32(uiLoad + kOffUiLoadingState, state) &&
            ru::seh::SafeReadU8(uiLoad + kOffUiLoadingWantShown, wantShown)) {
            if (wantShown != 0u || (state >= 2u && state <= 5u)) {
                return true;
            }
        }
    }
    return false;
}

bool ShouldPaceDrivingStreaming() noexcept {
    return !ru::state::IsLoadingBurstWindowActive() &&
           !IsEngineLoadingGateActive() &&
           ru::state::IsUiContextStateReady() &&
           !ru::state::IsScreenFadeActiveCached() &&
           !ru::state::IsInGarageOrHideout() &&
           !ru::state::IsDrivingMenuOpen() &&
           !ru::state::IsSimulationPaused();
}

bool IsCancelledOrFailedUploadRequestSeh(uintptr_t reqAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reqAddr)) {
        return false;
    }
    __try {
        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(reqAddr);
        if (!ru::seh::IsPlausibleUserPtr(vtbl)) {
            return false;
        }
        const uintptr_t fnAddr = *reinterpret_cast<const uintptr_t*>(vtbl + 0x10ULL);
        if (!ru::seh::IsPlausibleUserPtr(fnAddr)) {
            return false;
        }
        using FnIsCancelledOrFailed = uint8_t(__fastcall*)(void*);
        return reinterpret_cast<FnIsCancelledOrFailed>(fnAddr)(reinterpret_cast<void*>(reqAddr)) != 0u;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return false;
    }
}

void OnTsmUploadsBudgetMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    g_uploadItemIsCancelledUpdate.store(false, std::memory_order_relaxed);
    g_uploadRestoreZeroR14b.store(false, std::memory_order_relaxed);

    const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
    const int64_t now = NowQpc();
    if (!ShouldPaceDrivingStreaming()) {
        // Use the engine's unlimited sentinels (0 bytes, 0 creates) outside active driving so
        // loading screens, Garage, and Menus remain completely unthrottled.
        ctx.r13 = 0ULL;
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x48ULL, 0u);
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x30ULL, 0u);
        g_dmaTokenBytes.store(kDrivingDmaBurstBytes, std::memory_order_relaxed);
        g_uploadLastTickQpc.store(now, std::memory_order_relaxed);
        g_uploadDeadlineQpc.store(0, std::memory_order_relaxed);
        return;
    }

    int64_t tokens = g_dmaTokenBytes.load(std::memory_order_relaxed);
    const int64_t freq = g_qpcFreq.load(std::memory_order_relaxed);
    const int64_t prev = g_uploadLastTickQpc.exchange(now, std::memory_order_relaxed);
    if (prev > 0 && now > prev && freq > 0) {
        const double dt = (std::clamp)(
            static_cast<double>(now - prev) / static_cast<double>(freq),
            0.0,
            0.1);
        const int64_t refill = static_cast<int64_t>(std::llround(dt * kDrivingDmaBytesPerSec));
        tokens = (std::min)(kDrivingDmaBurstBytes, tokens + refill);
        g_dmaTokenBytes.store(tokens, std::memory_order_relaxed);
    }

    const uint32_t inFlight = ru::state::GetDxAsyncInFlightCount();
    if (inFlight >= kDrivingMaxAsyncInFlight || tokens <= 0) {
        // Clearing r14b re-queues all pending requests for next frame without dropping any textures.
        ctx.r14 &= ~0xFFULL;
        g_uploadDeadlineQpc.store(0, std::memory_order_relaxed);
        return;
    }

    const uint32_t frameByteCap = static_cast<uint32_t>(
        (std::clamp)(tokens, kDrivingDmaMinFrameBytes, kDrivingDmaBurstBytes));
    const uint32_t slotsLeft = kDrivingMaxAsyncInFlight - inFlight;
    const uint32_t frameCreateCap = (slotsLeft < kDrivingMaxCreatesPerFrame)
        ? slotsLeft
        : kDrivingMaxCreatesPerFrame;

    ctx.r13 = frameByteCap;
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x48ULL, frameByteCap);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x30ULL, frameCreateCap);

    const int64_t budgetTicks = g_uploadBudgetTicks.load(std::memory_order_relaxed);
    g_uploadDeadlineQpc.store((budgetTicks > 0 && now > 0) ? (now + budgetTicks) : 0, std::memory_order_relaxed);
}

void OnTsmUploadsGateMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    g_uploadItemIsCancelledUpdate.store(false, std::memory_order_relaxed);
    g_uploadRestoreZeroR14b.store(false, std::memory_order_relaxed);

    if (!ShouldPaceDrivingStreaming() || !ru::seh::IsPlausibleUserPtr(ctx.rdi)) {
        return;
    }

    uint32_t op = 0u;
    if (!ru::seh::SafeReadU32(ctx.rdi + kOffTexUploadReqOp, op) || (op != 0u && op != 1u)) {
        return;
    }

    if (!IsCancelledOrFailedUploadRequestSeh(ctx.rdi)) {
        return;
    }

    g_uploadItemIsCancelledUpdate.store(true, std::memory_order_relaxed);
    if (op == 1u && (ctx.r14 & 0xFFULL) == 0ULL) {
        // Let cancelled/eviction op==1 requests release staging buffers immediately
        // without re-enabling r14b for subsequent texture creates.
        g_uploadRestoreZeroR14b.store(true, std::memory_order_relaxed);
        ctx.rip = kAddrTsmUploadsEvictBypassDest;
    }
}

void CheckTsmUploadsTimeBudget(SafetyHookContext& ctx, bool debitTokens) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    if (!ShouldPaceDrivingStreaming()) {
        return;
    }

    int64_t newTokens = g_dmaTokenBytes.load(std::memory_order_relaxed);
    if (debitTokens) {
        uint32_t reqBytes = 0u;
        if (ru::seh::IsPlausibleUserPtr(ctx.rdi) &&
            ru::seh::SafeReadU32(ctx.rdi + kOffTexUploadReqBytes, reqBytes) &&
            reqBytes > 0u) {
            newTokens = (std::max)(kDrivingDmaDebtFloorBytes, newTokens - static_cast<int64_t>(reqBytes));
            g_dmaTokenBytes.store(newTokens, std::memory_order_relaxed);
        }
    }

    if ((ctx.r14 & 0xFFULL) == 0ULL) {
        return;
    }
    const uint32_t inFlight = ru::state::GetDxAsyncInFlightCount();
    const int64_t deadline  = g_uploadDeadlineQpc.load(std::memory_order_relaxed);
    if (inFlight >= kDrivingMaxAsyncInFlight ||
        newTokens <= 0 ||
        (deadline > 0 && NowQpc() >= deadline)) {
        // Clearing r14b keeps scanning and re-queueing remaining items without dropping textures.
        ctx.r14 &= ~0xFFULL;
    }
}

void OnMsmPollEntryMid(SafetyHookContext&) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    g_msmPollCommittedCount.store(0u, std::memory_order_relaxed);
    g_msmPollCommittedBytes.store(0u, std::memory_order_relaxed);
    g_msmPollBudgetExceeded.store(false, std::memory_order_relaxed);
    if (ShouldPaceDrivingStreaming()) {
        const int64_t budgetTicks = g_msmBudgetTicks.load(std::memory_order_relaxed);
        const int64_t now = NowQpc();
        g_msmPollDeadlineQpc.store((budgetTicks > 0 && now > 0) ? (now + budgetTicks) : 0, std::memory_order_relaxed);
    } else {
        g_msmPollDeadlineQpc.store(0, std::memory_order_relaxed);
    }
}

void OnMsmPollCommitGateMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    // Skip pacing outside active driving or when cancelling (r14b != 0).
    if (!ShouldPaceDrivingStreaming() || (ctx.r14 & 0xFFULL) != 0ULL) {
        return;
    }

    if (g_msmPollBudgetExceeded.load(std::memory_order_relaxed)) {
        ctx.rip = kAddrMsmPollDeferTarget;
        return;
    }

    const uint32_t committedCount = g_msmPollCommittedCount.load(std::memory_order_relaxed);
    if (committedCount >= 1u) {
        const uint32_t committedBytes = g_msmPollCommittedBytes.load(std::memory_order_relaxed);
        const int64_t deadline = g_msmPollDeadlineQpc.load(std::memory_order_relaxed);
        if ((deadline > 0 && NowQpc() >= deadline) || committedBytes >= kDrivingMsmMaxBytesPerFrame) {
            g_msmPollBudgetExceeded.store(true, std::memory_order_relaxed);
            ctx.rip = kAddrMsmPollDeferTarget;
            return;
        }
    }

    g_msmPollCommittedCount.store(committedCount + 1u, std::memory_order_relaxed);
    const uint32_t lodIdx = static_cast<uint32_t>(ctx.rbp & 0xFFFFFFFFULL);
    if (lodIdx < 6u && ru::seh::IsPlausibleUserPtr(ctx.rdi)) {
        uint32_t sizeA = 0u;
        uint32_t sizeB = 0u;
        uint32_t lodBytes = 0u;
        if (ru::seh::SafeReadU32(ctx.rdi + kOffMsmSlotLodByteSizeBase + static_cast<size_t>(lodIdx) * 8ULL, sizeA)) {
            lodBytes += sizeA;
        }
        if (ru::seh::SafeReadU32(ctx.rdi + kOffMsmSlotLodByteSizeBase + 4ULL + static_cast<size_t>(lodIdx) * 8ULL, sizeB)) {
            lodBytes += sizeB;
        }
        if (lodBytes > 0u) {
            g_msmPollCommittedBytes.fetch_add(lodBytes, std::memory_order_relaxed);
        }
    }
}

uint8_t __fastcall hkMsmFlushPendingMeshReads(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    g_msmFlushCommittedCount.store(0u, std::memory_order_relaxed);
    g_msmFlushCommittedBytes.store(0u, std::memory_order_relaxed);
    g_msmFlushBudgetExceeded.store(false, std::memory_order_relaxed);
    if (ShouldPaceDrivingStreaming()) {
        const int64_t budgetTicks = g_msmBudgetTicks.load(std::memory_order_relaxed);
        const int64_t now = NowQpc();
        g_msmFlushDeadlineQpc.store((budgetTicks > 0 && now > 0) ? (now + budgetTicks) : 0, std::memory_order_relaxed);
    } else {
        g_msmFlushDeadlineQpc.store(0, std::memory_order_relaxed);
    }
    return g_msmFlushHook->call<uint8_t>(self);
}

void OnMsmFlushPollShortCircuitMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    if (ShouldPaceDrivingStreaming() &&
        g_msmFlushBudgetExceeded.load(std::memory_order_relaxed)) {
        ctx.rip = kAddrMsmFlushDeferTarget;
    }
}

void OnMsmFlushCommitGateMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    if (!ShouldPaceDrivingStreaming()) {
        return;
    }

    if (g_msmFlushBudgetExceeded.load(std::memory_order_relaxed)) {
        ctx.rip = kAddrMsmFlushDeferTarget;
        return;
    }

    const uint32_t committedCount = g_msmFlushCommittedCount.load(std::memory_order_relaxed);
    if (committedCount >= 1u) {
        const uint32_t committedBytes = g_msmFlushCommittedBytes.load(std::memory_order_relaxed);
        const int64_t deadline = g_msmFlushDeadlineQpc.load(std::memory_order_relaxed);
        if ((deadline > 0 && NowQpc() >= deadline) ||
            committedBytes >= kDrivingMsmMaxBytesPerFrame ||
            committedCount >= kDrivingMsmMaxSlotsPerFrame) {
            g_msmFlushBudgetExceeded.store(true, std::memory_order_relaxed);
            ctx.rip = kAddrMsmFlushDeferTarget;
            return;
        }
    }

    const uintptr_t slotPtr = ctx.r14;
    uint8_t lodCount = 0u;
    uint32_t pendingLods = 0u;
    uint32_t slotBytes = 0u;
    if (ru::seh::IsPlausibleUserPtr(slotPtr) &&
        ru::seh::SafeReadU8(slotPtr + kOffMsmSlotLodCount, lodCount)) {
        const uint32_t maxLods = (std::min<uint32_t>)(lodCount, 6u);
        for (uint32_t i = 0u; i < maxLods; ++i) {
            uintptr_t pendingPtr = 0ULL;
            if (ru::seh::SafeReadPtr(slotPtr + kOffMsmSlotPendingLodBase + static_cast<size_t>(i) * 8ULL, pendingPtr) &&
                pendingPtr != 0ULL) {
                ++pendingLods;
                uint32_t sizeA = 0u;
                uint32_t sizeB = 0u;
                if (ru::seh::SafeReadU32(slotPtr + kOffMsmSlotLodByteSizeBase + static_cast<size_t>(i) * 8ULL, sizeA)) {
                    slotBytes += sizeA;
                }
                if (ru::seh::SafeReadU32(slotPtr + kOffMsmSlotLodByteSizeBase + 4ULL + static_cast<size_t>(i) * 8ULL, sizeB)) {
                    slotBytes += sizeB;
                }
            }
        }
    }
    if (pendingLods > 0u) {
        g_msmFlushCommittedCount.store(committedCount + 1u, std::memory_order_relaxed);
        if (slotBytes > 0u) {
            g_msmFlushCommittedBytes.fetch_add(slotBytes, std::memory_order_relaxed);
        }
    }
}

void OnTsmUploadsPostItem(SafetyHookContext& ctx) noexcept {
    const bool wasCancelled = g_uploadItemIsCancelledUpdate.exchange(false, std::memory_order_relaxed);
    const bool restoreZero  = g_uploadRestoreZeroR14b.exchange(false, std::memory_order_relaxed);
    if (wasCancelled) {
        const uint32_t curCreates = static_cast<uint32_t>(ctx.r12);
        if (curCreates > 0u) {
            ctx.r12 = static_cast<uintptr_t>(curCreates - 1u);
        }
        const uint32_t byteCap = static_cast<uint32_t>(ctx.r13);
        if (byteCap != 0u && ru::seh::IsPlausibleUserPtr(ctx.rdi)) {
            uint32_t reqBytes = 0u;
            if (ru::seh::SafeReadU32(ctx.rdi + kOffTexUploadReqBytes, reqBytes) && reqBytes > 0u) {
                const uint32_t curBytes = static_cast<uint32_t>(ctx.r15);
                ctx.r15 = static_cast<uintptr_t>((curBytes >= reqBytes) ? (curBytes - reqBytes) : 0u);
            }
        }
        if (restoreZero) {
            ctx.r14 &= ~0xFFULL;
        } else {
            uint32_t createCap = 0u;
            (void)ru::seh::SafeReadU32(ctx.rsp + kSafetyHookMidRspShift + 0x30ULL, createCap);
            const uint32_t newCreates = static_cast<uint32_t>(ctx.r12);
            const uint32_t newBytes   = static_cast<uint32_t>(ctx.r15);
            const bool canContinue =
                (createCap == 0u || newCreates < createCap) &&
                (byteCap == 0u || newBytes < byteCap);
            ctx.r14 = (ctx.r14 & ~0xFFULL) | (canContinue ? 1ULL : 0ULL);
        }
    } else if (restoreZero) {
        ctx.r14 &= ~0xFFULL;
    }
    CheckTsmUploadsTimeBudget(ctx, !wasCancelled);
}

void OnTsmUploadsPostCreateMid(SafetyHookContext& ctx) noexcept {
    OnTsmUploadsPostItem(ctx);
}

void OnTsmUploadsPostUpdateMid(SafetyHookContext& ctx) noexcept {
    OnTsmUploadsPostItem(ctx);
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
    if (!ru::seh::SafeReadU16(pairPtr + 0x04ULL, slotIdx) || slotIdx >= kTsmSlotCap) {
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
    // Reserve 25% of pool budget for wanted approach textures while letting opportunistic fills keep foliage sharp.
    const uint64_t softCap = (static_cast<uint64_t>(budget) * 3ULL) / 4ULL;
    const uint64_t effectiveLimit = isOpportunistic ? softCap : static_cast<uint64_t>(budget);
    if (isOpportunistic &&
        (static_cast<uint64_t>(used) >= effectiveLimit ||
         static_cast<uint64_t>(used) + firstStepBytes > effectiveLimit)) {
        ctx.rip = kAddrTsmMipStepSkip;
        return;
    }

    if (static_cast<uint64_t>(used) >= effectiveLimit) {
        return;
    }

    const uint8_t goal = (onlyWanted == 0u)
        ? totalMips
        : ((wantedMips < totalMips) ? wantedMips : totalMips);
    if (totalMips == 0u || totalMips > 16u || goal <= curMips + 1u) {
        return;
    }

    uint16_t sliceCount = 0u;
    if (!ru::seh::SafeReadU16(texDesc + 0x16ULL, sliceCount) || sliceCount == 0u) {
        return;
    }

    uint64_t accBytes = firstStepBytes;
    if (static_cast<uint64_t>(used) + accBytes > effectiveLimit) {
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
        const uint64_t stepLimit = (onlyWanted == 0u && m > static_cast<uint32_t>(wantedMips))
            ? softCap
            : static_cast<uint64_t>(budget);
        const uint64_t addBytes = static_cast<uint64_t>(mipSize) * static_cast<uint64_t>(sliceCount);
        if (static_cast<uint64_t>(used) + accBytes + addBytes > stepLimit) {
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

void OnTsmReqMipEnqueueMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    // Only route chunk stream loads (isUnload == 0) for Pool 2 (on-demand UI) to high-priority queue 1.
    if ((ctx.r15 & 0xFFFFFFFFULL) != 0ULL) {
        return;
    }
    if (!ru::seh::IsPlausibleUserPtr(ctx.rdi)) {
        return;
    }
    uint8_t poolIndex = 0u;
    if (ru::seh::SafeReadU8(ctx.rdi + kOffTsmSlotPoolIndex, poolIndex) && poolIndex == 2u) {
        ctx.r9 = 1ULL;
    }
}

bool CountUiStreamingLoadsLockedSeh(uintptr_t mgrAddr, uint32_t& outCount) noexcept {
    outCount = 0u;
    __try {
        const uintptr_t bucketsPtr = *reinterpret_cast<const uintptr_t*>(mgrAddr + kOffUiStreamActiveBuckets);
        const uint32_t bucketCount = *reinterpret_cast<const uint32_t*>(mgrAddr + kOffUiStreamActiveBucketCount);
        if (!ru::seh::IsPlausibleUserPtr(bucketsPtr) || bucketCount == 0u || bucketCount > 65536u) {
            return false;
        }
        const uintptr_t endSentinel =
            *reinterpret_cast<const uintptr_t*>(bucketsPtr + static_cast<size_t>(bucketCount) * sizeof(uintptr_t));
        uint32_t count = 0u;
        uint32_t steps = 0u;
        for (uint32_t b = 0u; b < bucketCount; ++b) {
            uintptr_t node = *reinterpret_cast<const uintptr_t*>(bucketsPtr + static_cast<size_t>(b) * sizeof(uintptr_t));
            while (node != 0ULL && node != endSentinel) {
                if (steps >= 4096u || !ru::seh::IsPlausibleUserPtr(node)) {
                    return false;
                }
                if (*reinterpret_cast<const int32_t*>(node + kOffUiStreamNodeState) == 3) {
                    ++count;
                    if (count >= kUiStreamMaxConcurrentLoads) {
                        outCount = count;
                        return true;
                    }
                }
                node = *reinterpret_cast<const uintptr_t*>(node + kOffUiStreamNodeNext);
                ++steps;
            }
        }
        outCount = count;
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return false;
    }
}

uint8_t __fastcall hkUiStreamIsAnyTextureLoading(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uintptr_t mgrAddr = reinterpret_cast<uintptr_t>(self);
    if (!self || !ru::seh::IsPlausibleUserPtr(mgrAddr)) {
        return g_uiStreamIsAnyLoadingHook->call<uint8_t>(self);
    }

    // Lock/unlock outside __try so SEH unwind never skips releasing the critical section.
    reinterpret_cast<FnMutexOp>(kAddrMutexLock)(self);
    uint32_t loadingCount = 0u;
    const bool ok = CountUiStreamingLoadsLockedSeh(mgrAddr, loadingCount);
    reinterpret_cast<FnMutexOp>(kAddrMutexUnlock)(self);

    if (!ok) {
        return g_uiStreamIsAnyLoadingHook->call<uint8_t>(self);
    }
    return (loadingCount >= kUiStreamMaxConcurrentLoads) ? 1u : 0u;
}

void OnUiTexCacheEvictMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePoolCalls);
    const uintptr_t entry = ctx.rbx;
    if (!ru::seh::IsPlausibleUserPtr(entry)) {
        return;
    }

    uintptr_t texPtr = 0ULL;
    uint8_t isLoading = 0u;
    uint32_t unusedFrames = 0u;
    if (!ru::seh::SafeReadPtr(entry + kOffUiTexCacheEntryTexture, texPtr) ||
        !ru::seh::SafeReadU8(entry + kOffUiTexCacheEntryIsLoading, isLoading) ||
        !ru::seh::SafeReadU32(entry + kOffUiTexCacheEntryUnusedFrames, unusedFrames)) {
        return;
    }

    if (texPtr == 0ULL && isLoading == 0u) {
        ctx.rip = kAddrUiTexCacheSkipTarget;
        return;
    }

    const float dt = ru::state::GetSmoothedFrameDelta();
    uint32_t ttlFrames = 0u;
    if (texPtr == 0ULL) {
        ttlFrames = static_cast<uint32_t>(std::clamp<long>(std::lround(kUiTexCacheLoadingTtlSec / dt), 300L, 2400L));
    } else if (ru::state::IsInGarageOrHideout()) {
        ttlFrames = static_cast<uint32_t>(std::clamp<long>(std::lround(kUiTexCacheGarageTtlSec / dt), 1800L, 14400L));
    } else {
        ttlFrames = static_cast<uint32_t>(std::clamp<long>(std::lround(kUiTexCacheWorldTtlSec / dt), 450L, 3600L));
    }

    if (unusedFrames <= ttlFrames) {
        ctx.rip = kAddrUiTexCacheSkipTarget;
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

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcFreq.store(freq.QuadPart, std::memory_order_release);
        // 1.0 ms render-thread fallback deadline during live driving.
        g_uploadBudgetTicks.store(freq.QuadPart / 1000LL, std::memory_order_release);
        // 0.75 ms per-frame mesh LOD commit budget during live driving (>= 1 LOD guaranteed).
        g_msmBudgetTicks.store((freq.QuadPart * 3LL) / 4000LL, std::memory_order_release);
    }

    // VRAM-aware Pool 0 sizing (only affects streamed pool 0, stays < 2 GiB combined).
    static constexpr uint8_t kSigTsmResizePool[16] = {
        0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x56, 0x57,
        0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30,
    };
    if (ru::hooks::VerifyFunctionPdata(kAddrTsmResizePoolBegin, kAddrTsmResizePoolEnd, "TSM::resizeBackendPool", true)) {
        ru::hooks::HookTransaction resizeTx;
        resizeTx.SetDrainCounter(&g_activePoolCalls, 200);
        if (resizeTx.AddInlineVerified(
                g_tsmResizePoolHook,
                kAddrTsmResizePoolBegin,
                kAddrTsmResizePoolEnd,
                kSigTsmResizePool,
                sizeof(kSigTsmResizePool),
                reinterpret_cast<void*>(&hkTsmResizeBackendPool),
                "TSM::resizeBackendPool",
                true)) {
            resizeTx.Commit();
            log::Info("StreamingPoolFix: VRAM-aware texture pool 0 sizing armed.");
        } else {
            resizeTx.Rollback();
            log::Warn("StreamingPoolFix: resizeBackendPool verification failed; rolled back.");
        }
    }

    // Pace texture uploads during driving via FPS-independent DMA token bucket + async backlog cap,
    // while keeping full burst throughput during loading screens.
    static constexpr uint8_t kSigTsmUploadsBudget[12] = {
        0x4C, 0x89, 0x65, 0x88,       // mov qword ptr [rbp-0x78], r12
        0x48, 0x8D, 0x45, 0x98,       // lea rax, [rbp-0x68]
        0x48, 0x89, 0x45, 0x90,       // mov qword ptr [rbp-0x70], rax
    };
    static constexpr uint8_t kSigTsmUploadsGate[9] = {
        0x45, 0x84, 0xF6,                   // test r14b, r14b
        0x0F, 0x84, 0x6E, 0x01, 0x00, 0x00, // je 0x1405F7F93
    };
    static constexpr uint8_t kSigTsmUploadsPost[10] = {
        0x48, 0x8B, 0x5C, 0x24, 0x78, // mov rbx, [rsp+0x78]
        0x48, 0x8B, 0x74, 0x24, 0x70, // mov rsi, [rsp+0x70]
    };

    if (ru::hooks::VerifyFunctionPdata(kAddrTsmUploadsBegin, kAddrTsmUploadsEnd, "TSM::processPendingUploads", true)) {
        ru::hooks::HookTransaction uploadTx;
        uploadTx.SetDrainCounter(&g_activePoolCalls, 200);
        const bool uploadOk =
            uploadTx.AddBytePatchVerified(kAddrTsmUploadsBypass1Site, kExpectedUploadsBypass1, kNop10, sizeof(kNop10), "TSM::syncSizeBypassCreate") &&
            uploadTx.AddBytePatchVerified(kAddrTsmUploadsBypass2Site, kExpectedUploadsBypass2, kNop10, sizeof(kNop10), "TSM::syncSizeBypassUpdate") &&
            uploadTx.AddMidVerified(g_tsmUploadsBudgetHook, kAddrTsmUploadsBudgetMid, kSigTsmUploadsBudget, sizeof(kSigTsmUploadsBudget), &OnTsmUploadsBudgetMid, "TSM::uploadBudgetEntry") &&
            uploadTx.AddMidVerified(g_tsmUploadsGateHook, kAddrTsmUploadsGateMid, kSigTsmUploadsGate, sizeof(kSigTsmUploadsGate), &OnTsmUploadsGateMid, "TSM::uploadEvictGate") &&
            uploadTx.AddMidVerified(g_tsmUploadsPostCreateHook, kAddrTsmUploadsPostCreateMid, kSigTsmUploadsPost, sizeof(kSigTsmUploadsPost), &OnTsmUploadsPostCreateMid, "TSM::uploadBudgetPostCreate") &&
            uploadTx.AddMidVerified(g_tsmUploadsPostUpdateHook, kAddrTsmUploadsPostUpdateMid, kSigTsmUploadsPost, sizeof(kSigTsmUploadsPost), &OnTsmUploadsPostUpdateMid, "TSM::uploadBudgetPostUpdate");

        if (uploadOk) {
            uploadTx.Commit();
            log::Info("StreamingPoolFix: DMA token-bucket + async backlog backpressure armed (load=unlimited, driving=192 MiB/s, burst=4 MiB, maxInFlight=%u, 1.0 ms).",
                      kDrivingMaxAsyncInFlight);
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
            log::Info("StreamingPoolFix: direct-to-wanted mip stepping + 75%% opportunistic soft cap armed at 0x%llX.",
                      static_cast<unsigned long long>(kAddrTsmMipStepMid));
        } else {
            mipTx.Rollback();
            log::Warn("StreamingPoolFix: direct-to-wanted mip hook verification failed; rolled back.");
        }
    }

    // Pace burst mesh LOD commits in MeshStreamingManager::pollCompletedReads during driving.
    static constexpr uint8_t kSigMsmPollEntry[10] = {
        0x41, 0xB9, 0xFE, 0xFF, 0x00, 0x00, // mov r9d, 0xFFFE
        0x4D, 0x89, 0x7B, 0xD8,             // mov qword ptr [r11-0x28], r15
    };
    static constexpr uint8_t kSigMsmPollCommit[11] = {
        0x83, 0x7B, 0x08, 0x00,             // cmp dword ptr [rbx+8], 0
        0x4C, 0x8B, 0xB6, 0x20, 0x56, 0x0C, 0x00, // mov r14, qword ptr [rsi+0xC5620]
    };
    if (ru::hooks::VerifyFunctionPdataContaining(kAddrMsmPollEntryMid, kAddrMsmPollEntryChunkBegin, kAddrMsmPollEntryChunkEnd, "MSM::pollCompletedReads(Entry)", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrMsmPollCommitMid, kAddrMsmPollCommitChunkBegin, kAddrMsmPollCommitChunkEnd, "MSM::pollCompletedReads(Commit)", true)) {
        ru::hooks::HookTransaction msmTx;
        msmTx.SetDrainCounter(&g_activePoolCalls, 200);
        if (msmTx.AddMidVerified(g_msmPollEntryHook, kAddrMsmPollEntryMid, kSigMsmPollEntry, sizeof(kSigMsmPollEntry), &OnMsmPollEntryMid, "MSM::pollEntry") &&
            msmTx.AddMidVerified(g_msmPollCommitHook, kAddrMsmPollCommitMid, kSigMsmPollCommit, sizeof(kSigMsmPollCommit), &OnMsmPollCommitGateMid, "MSM::pollCommitGate")) {
            msmTx.Commit();
            log::Info("StreamingPoolFix: mesh LOD commit pacing armed (load=unlimited, driving=0.75 ms / 2 MiB, >=1 LOD).");
        } else {
            msmTx.Rollback();
            log::Warn("StreamingPoolFix: pollCompletedReads pacing verification failed; rolled back.");
        }
    }

    // Pace burst mesh buffer commits in MeshStreamingManager::flushPendingMeshReads on the render thread.
    static constexpr uint8_t kSigMsmFlushProlog[16] = {
        0x40, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
        0x41, 0x57, 0xB8, 0x90, 0x10, 0x00, 0x00, 0xE8,
    };
    static constexpr uint8_t kSigMsmFlushPoll[16] = {
        0x41, 0x0F, 0xB6, 0xBE, 0xC0, 0x00, 0x00, 0x00, // movzx edi, byte ptr [r14+0xC0]
        0x41, 0x0F, 0xB6, 0xB6, 0xBE, 0x00, 0x00, 0x00, // movzx esi, byte ptr [r14+0xBE]
    };
    static constexpr uint8_t kSigMsmFlushCommit[13] = {
        0x45, 0x0F, 0xB6, 0xA6, 0xBF, 0x00, 0x00, 0x00, // movzx r12d, byte ptr [r14+0xBF]
        0xC6, 0x44, 0x24, 0x20, 0x01,                   // mov byte ptr [rsp+0x20], 1
    };
    static constexpr uint8_t kSigMsmFlushDefer[16] = {
        0x48, 0x8B, 0x44, 0x24, 0x68, 0x48, 0x83, 0x44,
        0x24, 0x68, 0x02, 0x48, 0x85, 0xC0, 0x0F, 0x84,
    };
    if (ru::hooks::VerifyFunctionPdata(kAddrMsmFlushBegin, kAddrMsmFlushEnd, "MSM::flushPendingMeshReads", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrMsmFlushDeferTarget, kSigMsmFlushDefer, sizeof(kSigMsmFlushDefer), "MSM::flushDeferTarget")) {
        ru::hooks::HookTransaction flushTx;
        flushTx.SetDrainCounter(&g_activePoolCalls, 200);
        if (flushTx.AddInlineVerified(
                g_msmFlushHook,
                kAddrMsmFlushBegin,
                kAddrMsmFlushEnd,
                kSigMsmFlushProlog,
                sizeof(kSigMsmFlushProlog),
                reinterpret_cast<void*>(&hkMsmFlushPendingMeshReads),
                "MSM::flushPendingMeshReads",
                true) &&
            flushTx.AddMidVerified(
                g_msmFlushPollHook,
                kAddrMsmFlushPollMid,
                kSigMsmFlushPoll,
                sizeof(kSigMsmFlushPoll),
                &OnMsmFlushPollShortCircuitMid,
                "MSM::flushPollShortCircuit") &&
            flushTx.AddMidVerified(
                g_msmFlushCommitHook,
                kAddrMsmFlushCommitMid,
                kSigMsmFlushCommit,
                sizeof(kSigMsmFlushCommit),
                &OnMsmFlushCommitGateMid,
                "MSM::flushCommitGate")) {
            flushTx.Commit();
            log::Info("StreamingPoolFix: render-thread mesh flush pacing armed (load=unlimited, driving=0.75 ms / 2 MiB / %u slots, >=1 slot).",
                      kDrivingMsmMaxSlotsPerFrame);
        } else {
            flushTx.Rollback();
            log::Warn("StreamingPoolFix: flushPendingMeshReads pacing verification failed; rolled back.");
        }
    }

    // Improve UI on-demand thumbnail streaming: route Pool 2 chunk loads to Shard 1 Queue 1,
    // allow up to 16 concurrent UI streaming loads, and use FPS-independent cache eviction TTLs.
    static constexpr uint8_t kSigTsmReqMipEnqueue[11] = {
        0x45, 0x8B, 0xC4,                         // mov r8d, r12d
        0x41, 0x8B, 0xD7,                         // mov edx, r15d
        0x48, 0x89, 0x44, 0x24, 0x20,             // mov qword ptr [rsp+0x20], rax
    };
    static constexpr uint8_t kSigUiStreamIsAnyLoading[16] = {
        0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
        0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
    };
    static constexpr uint8_t kSigUiTexCacheEvictMid[7] = {
        0x48, 0x8B, 0x4B, 0x30,                   // mov rcx, [rbx+0x30]
        0x48, 0x85, 0xC9,                         // test rcx, rcx
    };
    static constexpr uint8_t kSigUiTexCacheSkipTarget[9] = {
        0x48, 0x8B, 0x5B, 0x40,                   // mov rbx, [rbx+0x40]
        0x48, 0x85, 0xDB,                         // test rbx, rbx
        0x75, 0x0D,                               // jne +0x0D
    };
    if (ru::hooks::VerifyFunctionPdata(kAddrTsmReqMipBegin, kAddrTsmReqMipEnd, "TSM::requestMipLevelChange", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrUiStreamIsAnyLoadingBegin, kAddrUiStreamIsAnyLoadingEnd, "UIStreamingTexMgr::isAnyLoading", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrUiTexCacheEvictMid, kAddrUiTexCacheUpdateChunk2Begin, kAddrUiTexCacheUpdateChunk2End, "UIScreenTexCache::update_chunk2", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrUiTexCacheSkipTarget, kSigUiTexCacheSkipTarget, sizeof(kSigUiTexCacheSkipTarget), "UIScreenTexCache::evictSkipTarget")) {
        ru::hooks::HookTransaction uiStreamTx;
        uiStreamTx.SetDrainCounter(&g_activePoolCalls, 200);
        const bool uiOk =
            uiStreamTx.AddMidVerified(
                g_tsmReqMipPrioHook,
                kAddrTsmReqMipEnqueueMid,
                kSigTsmReqMipEnqueue,
                sizeof(kSigTsmReqMipEnqueue),
                &OnTsmReqMipEnqueueMid,
                "TSM::onDemandHighPrioQueue") &&
            uiStreamTx.AddInlineVerified(
                g_uiStreamIsAnyLoadingHook,
                kAddrUiStreamIsAnyLoadingBegin,
                kAddrUiStreamIsAnyLoadingEnd,
                kSigUiStreamIsAnyLoading,
                sizeof(kSigUiStreamIsAnyLoading),
                reinterpret_cast<void*>(&hkUiStreamIsAnyTextureLoading),
                "UIStreamingTexMgr::isAnyLoading",
                true) &&
            uiStreamTx.AddMidVerified(
                g_uiTexCacheEvictHook,
                kAddrUiTexCacheEvictMid,
                kSigUiTexCacheEvictMid,
                sizeof(kSigUiTexCacheEvictMid),
                &OnUiTexCacheEvictMid,
                "UIScreenTexCache::evictTtl");
        if (uiOk) {
            uiStreamTx.Commit();
            log::Info("StreamingPoolFix: UI on-demand texture streaming fixes armed (pool2->Shard1Q1, maxConcurrent=%u, cacheTtl=60s garage / 15s world, loadGuard=10s).",
                      kUiStreamMaxConcurrentLoads);
        } else {
            uiStreamTx.Rollback();
            log::Warn("StreamingPoolFix: UI on-demand texture streaming verification failed; rolled back.");
        }
    }
}

} // namespace ru::frostbite
