// SPDX-License-Identifier: MIT
#include "frostbite/PathfindingFix.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>
#include <MinHook.h>
#pragma warning(push, 0)
#include <Zydis.h>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <vector>

namespace ru::pathfinding {
namespace {

// Verified BabelFlux NavPower (bfxSystem / bfxSpace) & RacePathfinding addresses in NFS14.exe v1.4.0.0 x64:
// - 0x140A67310..0x140A675A5: RacePathfinding deferred-unload consumer on "AI Worker Thread"
//   - 0x140A67498: E8 93 63 64 00 -> call 0x1410AD830 (bfxSystem::RemoveResource), ret 0x140A6749D
// - 0x1410AD160..0x1410AD3C1: bfxCoreSystem::AddResource(core /*RCX*/, space /*RDX*/, imagePtr /*R8*/, offset /*R9*/)
// - 0x1410AD3D0..0x1410AD4EA: bfxSpace::AddResource(spaceHandle /*RCX*/, imagePtr /*RDX*/, offsetParams /*R8*/) -> bfxResourceNode*
//   - 0x1410AD490: E8 CB FC FF FF -> call 0x1410AD160
// - 0x1410AD830..0x1410AD871: bfxSystem::RemoveResource(const bfxResourceHandle& /*RCX*/)
//   - 0x1410AD86C: E9 0F 00 00 00 -> jmp 0x1410AD880 (tail-call!)
// - 0x1410AD880..0x1410AD933: bfxSpace::RemoveResource(spaceHandle /*RCX*/, const bfxResourceHandle& /*RDX*/)
//   - 0x1410AD8E9: E8 52 00 00 00 -> call 0x1410AD940
// - 0x1410AD940..0x1410ADA36: bfxSpace::RemoveResourceByPtr(spaceHandle /*RCX*/, imagePtr /*RDX*/)
//   - 0x1410AD9ED: E8 4E 00 00 00 -> call 0x1410ADA40
// - 0x1410ADA40..0x1410ADB91: bfxCoreSystem::RemoveResource(core /*RCX*/, space /*RDX*/, imagePtr /*R8*/)
//   - 0x1410ADAA5: E8 F6 49 01 00 -> call 0x1410C24A0 (.bfx section header reader, faults @ 0x1410C2566 if VirtualFree'd)
// - 0x141536F70: ClientRacePathfindingSystemEntity vtable (0x141536EF0) slot[16] (onDeinit = 0x1407DB190)
// - 0x141CE2570: fb::Thread descriptor for "AI Worker Thread" (+0x08 = tid, +0x0C = isRunning)

constexpr uintptr_t kExeImageBase                   = 0x140000000ULL;
constexpr uintptr_t kExeImageEnd                    = 0x142100000ULL;

constexpr uintptr_t kAddrAiWorkerConsumer           = 0x140A67310ULL;
constexpr uintptr_t kEndAiWorkerConsumer            = 0x140A675A5ULL;
constexpr uintptr_t kAddrAiWorkerRemoveCall         = 0x140A67498ULL;

constexpr uintptr_t kAddrBfxCoreAddResource         = 0x1410AD160ULL;
constexpr uintptr_t kEndBfxCoreAddResource          = 0x1410AD3C1ULL;

constexpr uintptr_t kAddrBfxSpaceAddResource        = 0x1410AD3D0ULL;
constexpr uintptr_t kEndBfxSpaceAddResource         = 0x1410AD4EAULL;
constexpr uintptr_t kAddrBfxSpaceAddCoreCall        = 0x1410AD490ULL;

constexpr uintptr_t kAddrBfxDefaultRemoveResource   = 0x1410AD830ULL;
constexpr uintptr_t kEndBfxDefaultRemoveResource    = 0x1410AD871ULL;

constexpr uintptr_t kAddrBfxSpaceRemoveResource     = 0x1410AD880ULL;
constexpr uintptr_t kEndBfxSpaceRemoveResource      = 0x1410AD933ULL;
constexpr uintptr_t kAddrBfxSpaceRemoveByPtrCall    = 0x1410AD8E9ULL;

constexpr uintptr_t kAddrBfxSpaceRemoveByPtr        = 0x1410AD940ULL;
constexpr uintptr_t kEndBfxSpaceRemoveByPtr         = 0x1410ADA36ULL;
constexpr uintptr_t kAddrBfxSpaceRemoveCoreCall     = 0x1410AD9EDULL;

constexpr uintptr_t kAddrBfxCoreRemoveResource      = 0x1410ADA40ULL;
constexpr uintptr_t kEndBfxCoreRemoveResource       = 0x1410ADB91ULL;
constexpr uintptr_t kAddrBfxCoreRemoveHeaderCall    = 0x1410ADAA5ULL;

constexpr uintptr_t kAddrBfxHeaderReader            = 0x1410C24A0ULL;
constexpr uintptr_t kAddrBfxHeaderCrashSite         = 0x1410C2566ULL;

constexpr uintptr_t kVtableSlotSystemEntityDeinit   = 0x141536F70ULL;
constexpr uintptr_t kExpectedSystemEntityDeinit     = 0x1407DB190ULL;
constexpr uintptr_t kAddrAiWorkerThreadGlobal       = 0x141CE2570ULL;

constexpr uintptr_t kMinValidUserAddr               = 0x10000ULL;
constexpr uintptr_t kMaxValidUserAddr               = 0x00007FFFFFFEFFFFULL;
constexpr uint32_t  kMaxBfxPayloadBytes             = 64U * 1024U * 1024U; // 64 MB upper sanity bound
constexpr uint32_t  kExpectedBfxHeaderVersion       = 2U;
constexpr uint32_t  kBadArgumentSentinel            = 0xBADBADBAU;
constexpr size_t    kBfxHeaderBytes                 = 0x18ULL;
constexpr size_t    kShadowAlignment                = 64ULL;

using FnBfxSpaceAddResource    = void*(__fastcall*)(void* spaceHandle, const void* imagePtr, const void* offsetParams);
using FnBfxSpaceRemoveResource = void(__fastcall*)(void* spaceHandle, const void* resourceHandle);
using FnBfxSpaceRemoveByPtr    = void(__fastcall*)(void* spaceHandle, const void* imagePtr);
using FnEntityOnDeinit         = void(__fastcall*)(void* self, const void* deinitInfo);

FnBfxSpaceAddResource    g_origBfxSpaceAddResource    = nullptr;
FnBfxSpaceRemoveResource g_origBfxSpaceRemoveResource = nullptr;
FnBfxSpaceRemoveByPtr    g_origBfxSpaceRemoveByPtr    = nullptr;
FnEntityOnDeinit         g_origSystemOnDeinit         = nullptr;

std::atomic<bool>     g_installed{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<uint64_t> g_clonedAddCount{0};
std::atomic<uint64_t> g_skippedAddCount{0};
std::atomic<uint64_t> g_skippedRemoveCount{0};

struct ScopedHookCall {
    ScopedHookCall() noexcept { g_activeHookCalls.fetch_add(1, std::memory_order_acq_rel); }
    ~ScopedHookCall() noexcept { g_activeHookCalls.fetch_sub(1, std::memory_order_acq_rel); }
};

struct ShadowBfxEntry {
    void*     shadowBuf    = nullptr;
    uintptr_t origImagePtr = 0;
    uintptr_t resourceNode = 0;
    size_t    totalBytes   = 0;
};

SRWLOCK g_shadowLock = SRWLOCK_INIT;
ru::NoDestruct<std::vector<ShadowBfxEntry>> g_activeShadows{};
static_assert(std::is_trivially_destructible_v<decltype(g_activeShadows)>);

constexpr bool IsCanonicalUserPtr(uintptr_t addr) noexcept {
    return addr >= kMinValidUserAddr && addr <= kMaxValidUserAddr;
}

constexpr bool IsInsideExeImage(uintptr_t addr) noexcept {
    return addr >= kExeImageBase && addr < kExeImageEnd;
}

// Zero-syscall SEH validation of a BabelFlux NavPower .bfx ResourceHeader (0x18 bytes):
// Verified from bfxCoreSystem::AddResource (0x1410AD1E2..0x1410AD266) & sub_1410C2580:
//   +0x00: uint32_t endianFlag    (0 = native LE, != 0 = big-endian; != 0xBADBADBA)
//   +0x04: uint32_t headerVersion (must equal 2)
//   +0x08: uint32_t payloadSize   (0 < payloadSize <= 64 MB; total = payloadSize + 0x18)
//   +0x0C: uint32_t checksum
//   +0x10: uint32_t flags         (bit 0 = inUse/usedPreviously; must be 0 prior to AddResource)
bool SafeValidateBfxImageSeh(const void* rawPtr, size_t& outTotalBytes) noexcept {
    outTotalBytes = 0;
    const auto addr = reinterpret_cast<uintptr_t>(rawPtr);
    if (!IsCanonicalUserPtr(addr) || (addr & 0x3ULL) != 0) {
        return false;
    }

    __try {
        const uint32_t endianFlag = *reinterpret_cast<const volatile uint32_t*>(addr + 0x00ULL);
        uint32_t headerVersion    = *reinterpret_cast<const volatile uint32_t*>(addr + 0x04ULL);
        uint32_t payloadSize      = *reinterpret_cast<const volatile uint32_t*>(addr + 0x08ULL);
        uint32_t headerFlags      = *reinterpret_cast<const volatile uint32_t*>(addr + 0x10ULL);
        (void)*reinterpret_cast<const volatile uint8_t*>(addr + kBfxHeaderBytes - 1ULL);

        if (endianFlag == kBadArgumentSentinel || _byteswap_ulong(endianFlag) == kBadArgumentSentinel) {
            return false;
        }
        if (endianFlag != 0) {
            headerVersion = _byteswap_ulong(headerVersion);
            payloadSize   = _byteswap_ulong(payloadSize);
            headerFlags   = _byteswap_ulong(headerFlags);
        }
        if (headerVersion != kExpectedBfxHeaderVersion ||
            payloadSize == 0 ||
            payloadSize > kMaxBfxPayloadBytes ||
            (headerFlags & 1U) != 0) {
            return false;
        }

        const size_t totalBytes = static_cast<size_t>(payloadSize) + kBfxHeaderBytes;
        if (addr > kMaxValidUserAddr - totalBytes) {
            return false;
        }

        for (size_t off = 0; off < totalBytes; off += 0x1000ULL) {
            (void)*reinterpret_cast<const volatile uint8_t*>(addr + off);
        }
        (void)*reinterpret_cast<const volatile uint8_t*>(addr + totalBytes - 1ULL);

        outTotalBytes = totalBytes;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outTotalBytes = 0;
        return false;
    }
}

bool SafeCopyBytesSeh(void* dst, const void* src, size_t len) noexcept {
    if (!dst || !src || len == 0) {
        return false;
    }
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeIsReadableRangeSeh(uintptr_t addr, size_t len) noexcept {
    if (!IsCanonicalUserPtr(addr) || len == 0 || addr > kMaxValidUserAddr - len) {
        return false;
    }
    __try {
        for (size_t off = 0; off < len; off += 0x1000ULL) {
            (void)*reinterpret_cast<const volatile uint8_t*>(addr + off);
        }
        (void)*reinterpret_cast<const volatile uint8_t*>(addr + len - 1ULL);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeIsAiWorkerRunningSeh() noexcept {
    __try {
        const uint32_t running = *reinterpret_cast<const volatile uint32_t*>(kAddrAiWorkerThreadGlobal + 0x0CULL);
        return running != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

bool InvokeOrigSpaceAddResourceSeh(
    void* spaceHandle,
    const void* imagePtr,
    const void* offsetParams,
    void** outNode) noexcept {
    *outNode = nullptr;
    __try {
        *outNode = g_origBfxSpaceAddResource(spaceHandle, imagePtr, offsetParams);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outNode = nullptr;
        return false;
    }
}

bool InvokeOrigSpaceRemoveResourceSeh(void* spaceHandle, const void* resourceHandle) noexcept {
    __try {
        g_origBfxSpaceRemoveResource(spaceHandle, resourceHandle);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool InvokeOrigSpaceRemoveByPtrSeh(void* spaceHandle, const void* imagePtr) noexcept {
    __try {
        g_origBfxSpaceRemoveByPtr(spaceHandle, imagePtr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* __fastcall Hooked_BfxSpaceAddResource(
    void* spaceHandle,
    const void* imagePtr,
    const void* offsetParams) {
    ScopedHookCall activeGuard;
    size_t totalBytes = 0;
    if (!SafeValidateBfxImageSeh(imagePtr, totalBytes)) {
        const uint64_t count = g_skippedAddCount.fetch_add(1, std::memory_order_relaxed) + 1;
        log::Warn(
            "PathfindingFix: rejected stale/invalid NavMesh .bfx image %p in bfxSpace::AddResource (skippedAdd=#%llu).",
            imagePtr,
            static_cast<unsigned long long>(count));
        // Returning nullptr sets ref->m_node = nullptr; bfxSpace::RemoveResource (0x1410AD8DD)
        // natively checks `test rdx, rdx; je unlock` and treats null nodes as a safe no-op.
        return nullptr;
    }

    // Clone the .bfx image onto a persistent 64-byte-aligned heap buffer outside Frostbite's
    // streamed ResourceCompartment virtual address arenas (0x146..0x184+ GB). NavPower mutates
    // and links NavGraph sections in-place and re-reads the .bfx header inside RemoveResource on
    // "AI Worker Thread" after high-FPS render frames may have already VirtualFree'd the compartment.
    void* shadowBuf = _aligned_malloc(totalBytes, kShadowAlignment);
    if (!shadowBuf || !SafeCopyBytesSeh(shadowBuf, imagePtr, totalBytes)) {
        if (shadowBuf) {
            _aligned_free(shadowBuf);
        }
        const uint64_t count = g_skippedAddCount.fetch_add(1, std::memory_order_relaxed) + 1;
        log::Warn(
            "PathfindingFix: NavMesh .bfx image %p (%zu bytes) became unreadable during shadow copy (#%llu).",
            imagePtr,
            totalBytes,
            static_cast<unsigned long long>(count));
        return nullptr;
    }

    // Pre-register the shadow entry BEFORE calling orig AddResource so an AI Worker thread
    // triggered before AddResource returns can still match/free it cleanly.
    AcquireSRWLockExclusive(&g_shadowLock);
    g_activeShadows->push_back(ShadowBfxEntry{
        shadowBuf,
        reinterpret_cast<uintptr_t>(imagePtr),
        0,
        totalBytes,
    });
    ReleaseSRWLockExclusive(&g_shadowLock);

    void* retNode = nullptr;
    const bool ok = InvokeOrigSpaceAddResourceSeh(spaceHandle, shadowBuf, offsetParams, &retNode);
    if (!ok || retNode == nullptr) {
        if (!ok) {
            log::Warn("PathfindingFix: caught exception inside bfxSpace::AddResource (orig=%p); recovered cleanly.", imagePtr);
        }
        bool erasedHere = false;
        AcquireSRWLockExclusive(&g_shadowLock);
        for (size_t idx = g_activeShadows->size(); idx > 0; --idx) {
            if ((*g_activeShadows)[idx - 1].shadowBuf == shadowBuf) {
                g_activeShadows->erase(g_activeShadows->begin() + static_cast<std::ptrdiff_t>(idx - 1));
                erasedHere = true;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_shadowLock);
        if (erasedHere) {
            _aligned_free(shadowBuf);
        }
        return nullptr;
    }

    AcquireSRWLockExclusive(&g_shadowLock);
    for (size_t idx = g_activeShadows->size(); idx > 0; --idx) {
        if ((*g_activeShadows)[idx - 1].shadowBuf == shadowBuf) {
            (*g_activeShadows)[idx - 1].resourceNode = reinterpret_cast<uintptr_t>(retNode);
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_shadowLock);

    g_clonedAddCount.fetch_add(1, std::memory_order_relaxed);
    return retNode;
}

void __fastcall Hooked_BfxSpaceRemoveResourceByPtr(void* spaceHandle, const void* imagePtr) {
    ScopedHookCall activeGuard;
    const auto inAddr          = reinterpret_cast<uintptr_t>(imagePtr);
    const void* effectiveImage = imagePtr;
    void* shadowToFree         = nullptr;
    uintptr_t origForLog       = inAddr;

    AcquireSRWLockExclusive(&g_shadowLock);
    // Pass 1: match exact shadow buffer pointer first so a recycled VA from an older
    // VirtualFree'd compartment's origImagePtr can never shadow a live shadowBuf.
    size_t matchIdx = g_activeShadows->size();
    if (inAddr != 0) {
        for (size_t idx = 0; idx < g_activeShadows->size(); ++idx) {
            if (inAddr == reinterpret_cast<uintptr_t>((*g_activeShadows)[idx].shadowBuf)) {
                matchIdx = idx;
                break;
            }
        }
        // Pass 2: fallback match against origImagePtr if caller bypassed bfxResourceNode::m_imagePtr.
        if (matchIdx == g_activeShadows->size()) {
            for (size_t idx = 0; idx < g_activeShadows->size(); ++idx) {
                if (inAddr == (*g_activeShadows)[idx].origImagePtr) {
                    matchIdx = idx;
                    break;
                }
            }
        }
    }
    if (matchIdx < g_activeShadows->size()) {
        const ShadowBfxEntry& entry = (*g_activeShadows)[matchIdx];
        effectiveImage = entry.shadowBuf;
        shadowToFree   = entry.shadowBuf;
        origForLog     = entry.origImagePtr;
        g_activeShadows->erase(g_activeShadows->begin() + static_cast<std::ptrdiff_t>(matchIdx));
    }
    ReleaseSRWLockExclusive(&g_shadowLock);

    if (shadowToFree == nullptr) {
        const auto checkAddr = reinterpret_cast<uintptr_t>(effectiveImage);
        if (checkAddr == 0 ||
            (!IsInsideExeImage(checkAddr) && !SafeIsReadableRangeSeh(checkAddr, kBfxHeaderBytes))) {
            const uint64_t count = g_skippedRemoveCount.fetch_add(1, std::memory_order_relaxed) + 1;
            log::Warn(
                "PathfindingFix: skipped RemoveResourceByPtr for unmapped NavMesh .bfx %p (skippedRemove=#%llu).",
                effectiveImage,
                static_cast<unsigned long long>(count));
            return;
        }
    }

    if (!InvokeOrigSpaceRemoveByPtrSeh(spaceHandle, effectiveImage)) {
        log::Warn(
            "PathfindingFix: caught exception inside bfxSpace::RemoveResourceByPtr (orig=%p, shadow=%p); recovered cleanly.",
            reinterpret_cast<const void*>(origForLog),
            effectiveImage);
    }

    // Free the shadow .bfx buffer ONLY after bfxCoreSystem::RemoveResource & bfxPlanner have
    // completely unlinked all NavGraph islands/links and destroyed the bfxResourceNode.
    if (shadowToFree != nullptr) {
        _aligned_free(shadowToFree);
    }
}

void __fastcall Hooked_BfxSpaceRemoveResource(void* spaceHandle, const void* resourceHandle) {
    ScopedHookCall activeGuard;
    if (!InvokeOrigSpaceRemoveResourceSeh(spaceHandle, resourceHandle)) {
        log::Warn(
            "PathfindingFix: caught exception inside bfxSpace::RemoveResource (handle=%p); recovered cleanly.",
            resourceHandle);
    }
}

void __fastcall Hooked_SystemEntityOnDeinit(void* self, const void* deinitInfo) {
    ScopedHookCall activeGuard;
    if (g_origSystemOnDeinit) {
        g_origSystemOnDeinit(self, deinitInfo);
    }

    if (!SafeIsAiWorkerRunningSeh()) {
        std::vector<void*> toFree;
        AcquireSRWLockExclusive(&g_shadowLock);
        toFree.reserve(g_activeShadows->size());
        for (const ShadowBfxEntry& e : *g_activeShadows) {
            if (e.shadowBuf != nullptr) {
                toFree.push_back(e.shadowBuf);
            }
        }
        g_activeShadows->clear();
        ReleaseSRWLockExclusive(&g_shadowLock);

        for (void* buf : toFree) {
            _aligned_free(buf);
        }
    }
}

bool VerifyPdataBounds(uintptr_t expectedStart, uintptr_t expectedEnd) noexcept {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(expectedStart, &imageBase, nullptr);
    if (!rf) {
        return false;
    }
    return (imageBase + rf->BeginAddress) == expectedStart &&
           (imageBase + rf->EndAddress) == expectedEnd;
}

uintptr_t FollowTailJumpsZydis(const ZydisDecoder& decoder, uintptr_t targetAddr, unsigned maxHops) noexcept {
    uintptr_t cur = targetAddr;
    for (unsigned hop = 0; hop < maxHops && IsInsideExeImage(cur); ++hop) {
        // Walk short/trivial wrapper functions (like 0x1410AD830..0x1410AD871 ending in `jmp 0x1410AD880`,
        // even if an early-exit error branch inside the function ends in `ret`) as well as direct `jmp` thunks.
        DWORD64 imageBase = 0;
        const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(cur, &imageBase, nullptr);
        const bool hasShortPdata =
            rf != nullptr &&
            (imageBase + rf->BeginAddress) == cur &&
            (rf->EndAddress - rf->BeginAddress) <= 0x80U;
        const uintptr_t scanEnd = hasShortPdata
            ? (imageBase + rf->EndAddress)
            : (cur + 16ULL);

        uintptr_t p = cur;
        uintptr_t nextTarget = 0;
        while (p < scanEnd) {
            ZydisDecodedInstruction ix{};
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, reinterpret_cast<const void*>(p), scanEnd - p, &ix, ops))) {
                break;
            }
            if (ix.mnemonic == ZYDIS_MNEMONIC_INT3) {
                break;
            }
            if (ix.mnemonic == ZYDIS_MNEMONIC_JMP &&
                ix.operand_count_visible >= 1 &&
                ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                ZyanU64 jmpAbs = 0;
                if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&ix, &ops[0], p, &jmpAbs))) {
                    const auto candidate = static_cast<uintptr_t>(jmpAbs);
                    if (!hasShortPdata || candidate < cur || candidate >= scanEnd) {
                        nextTarget = candidate;
                        break;
                    }
                } else if (!hasShortPdata) {
                    break;
                }
            } else if (!hasShortPdata &&
                       (ix.meta.category == ZYDIS_CATEGORY_RET ||
                        ix.meta.category == ZYDIS_CATEGORY_COND_BR ||
                        ix.mnemonic == ZYDIS_MNEMONIC_JMP)) {
                break;
            }
            p += ix.length;
        }
        if (nextTarget == 0 || nextTarget == cur) {
            break;
        }
        cur = nextTarget;
    }
    return cur;
}

bool VerifyCallSiteZydis(uintptr_t callAddr, uintptr_t expectedTarget) noexcept {
    ZydisDecoder decoder{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
        return false;
    }

    ZydisDecodedInstruction ix{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, reinterpret_cast<const void*>(callAddr), 16, &ix, ops)) ||
        ix.meta.category != ZYDIS_CATEGORY_CALL) {
        return false;
    }

    if (ix.operand_count_visible >= 1 && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        ZyanU64 targetAbs = 0;
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&ix, &ops[0], callAddr, &targetAbs))) {
            return false;
        }
        if (static_cast<uintptr_t>(targetAbs) == expectedTarget) {
            return true;
        }
        return FollowTailJumpsZydis(decoder, static_cast<uintptr_t>(targetAbs), 2) == expectedTarget;
    }

    return false;
}

} // namespace

void InstallPathfindingFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!mem::IsMemoryReadable(kAddrBfxCoreAddResource, 0xA40) ||
        !mem::IsMemoryReadable(kAddrAiWorkerConsumer, 0x2A0) ||
        !mem::IsMemoryReadable(kAddrBfxHeaderReader, 0x100)) {
        g_installed.store(false, std::memory_order_release);
        log::Error("PathfindingFix: NavPower / RacePathfinding code pages are not readable.");
        return;
    }

    if (!VerifyPdataBounds(kAddrAiWorkerConsumer, kEndAiWorkerConsumer) ||
        !VerifyPdataBounds(kAddrBfxCoreAddResource, kEndBfxCoreAddResource) ||
        !VerifyPdataBounds(kAddrBfxSpaceAddResource, kEndBfxSpaceAddResource) ||
        !VerifyPdataBounds(kAddrBfxDefaultRemoveResource, kEndBfxDefaultRemoveResource) ||
        !VerifyPdataBounds(kAddrBfxSpaceRemoveResource, kEndBfxSpaceRemoveResource) ||
        !VerifyPdataBounds(kAddrBfxSpaceRemoveByPtr, kEndBfxSpaceRemoveByPtr) ||
        !VerifyPdataBounds(kAddrBfxCoreRemoveResource, kEndBfxCoreRemoveResource)) {
        g_installed.store(false, std::memory_order_release);
        log::Warn("PathfindingFix: .pdata function bounds mismatch; skipping hook.");
        return;
    }

    // Verify unpacked leaf signature at 0x1410C2566:
    // 41 8B 42 08 (mov eax, [r10+8]) | 83 C0 18 (add eax, 0x18) | 41 89 41 08 | 49 8B C1 | C3
    static constexpr uint8_t kExpectedLeafSig[15] = {
        0x41, 0x8B, 0x42, 0x08, 0x83, 0xC0, 0x18, 0x41, 0x89, 0x41, 0x08, 0x49, 0x8B, 0xC1, 0xC3
    };
    if (std::memcmp(reinterpret_cast<const void*>(kAddrBfxHeaderCrashSite), kExpectedLeafSig, sizeof(kExpectedLeafSig)) != 0) {
        g_installed.store(false, std::memory_order_release);
        log::Warn("PathfindingFix: leaf header-reader signature mismatch at 0x%llX; skipping hook.",
            static_cast<unsigned long long>(kAddrBfxHeaderCrashSite));
        return;
    }

    if (!VerifyCallSiteZydis(kAddrAiWorkerRemoveCall, kAddrBfxSpaceRemoveResource) ||
        !VerifyCallSiteZydis(kAddrBfxSpaceAddCoreCall, kAddrBfxCoreAddResource) ||
        !VerifyCallSiteZydis(kAddrBfxSpaceRemoveByPtrCall, kAddrBfxSpaceRemoveByPtr) ||
        !VerifyCallSiteZydis(kAddrBfxSpaceRemoveCoreCall, kAddrBfxCoreRemoveResource) ||
        !VerifyCallSiteZydis(kAddrBfxCoreRemoveHeaderCall, kAddrBfxHeaderReader)) {
        g_installed.store(false, std::memory_order_release);
        log::Warn("PathfindingFix: Zydis call-chain verification failed; skipping hook.");
        return;
    }

    AcquireSRWLockExclusive(&g_shadowLock);
    g_activeShadows->reserve(64);
    ReleaseSRWLockExclusive(&g_shadowLock);

    const MH_STATUS stAdd = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource),
        reinterpret_cast<LPVOID>(&Hooked_BfxSpaceAddResource),
        reinterpret_cast<LPVOID*>(&g_origBfxSpaceAddResource));
    if (stAdd != MH_OK) {
        g_installed.store(false, std::memory_order_release);
        log::Error("PathfindingFix: MH_CreateHook(AddResource) failed (%d).", static_cast<int>(stAdd));
        return;
    }

    const MH_STATUS stRemoveByPtr = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveByPtr),
        reinterpret_cast<LPVOID>(&Hooked_BfxSpaceRemoveResourceByPtr),
        reinterpret_cast<LPVOID*>(&g_origBfxSpaceRemoveByPtr));
    if (stRemoveByPtr != MH_OK) {
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource));
        g_origBfxSpaceAddResource = nullptr;
        g_installed.store(false, std::memory_order_release);
        log::Error("PathfindingFix: MH_CreateHook(RemoveByPtr) failed (%d).", static_cast<int>(stRemoveByPtr));
        return;
    }

    const MH_STATUS stRemoveHandle = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveResource),
        reinterpret_cast<LPVOID>(&Hooked_BfxSpaceRemoveResource),
        reinterpret_cast<LPVOID*>(&g_origBfxSpaceRemoveResource));
    if (stRemoveHandle != MH_OK) {
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveByPtr));
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource));
        g_origBfxSpaceRemoveByPtr = nullptr;
        g_origBfxSpaceAddResource = nullptr;
        g_installed.store(false, std::memory_order_release);
        log::Error("PathfindingFix: MH_CreateHook(RemoveResource) failed (%d).", static_cast<int>(stRemoveHandle));
        return;
    }

    const MH_STATUS enAdd = MH_EnableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource));
    const MH_STATUS enRemoveByPtr = (enAdd == MH_OK)
        ? MH_EnableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveByPtr))
        : MH_ERROR_NOT_CREATED;
    const MH_STATUS enRemoveHandle = (enAdd == MH_OK && enRemoveByPtr == MH_OK)
        ? MH_EnableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveResource))
        : MH_ERROR_NOT_CREATED;

    if (enAdd != MH_OK || enRemoveByPtr != MH_OK || enRemoveHandle != MH_OK) {
        if (enRemoveByPtr == MH_OK) {
            MH_DisableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveByPtr));
        }
        if (enAdd == MH_OK) {
            MH_DisableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource));
        }
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveResource));
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveByPtr));
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource));
        g_origBfxSpaceRemoveResource = nullptr;
        g_origBfxSpaceRemoveByPtr    = nullptr;
        g_origBfxSpaceAddResource    = nullptr;
        g_installed.store(false, std::memory_order_release);
        log::Error(
            "PathfindingFix: MH_EnableHook failed (Add=%d, RemoveByPtr=%d, RemoveHandle=%d); rolled back.",
            static_cast<int>(enAdd),
            static_cast<int>(enRemoveByPtr),
            static_cast<int>(enRemoveHandle));
        return;
    }

    if (mem::IsMemoryReadable(kVtableSlotSystemEntityDeinit, sizeof(void*))) {
        const uintptr_t curSlot = *reinterpret_cast<const uintptr_t*>(kVtableSlotSystemEntityDeinit);
        if (curSlot == kExpectedSystemEntityDeinit) {
            void* orig = nullptr;
            if (mem::PatchVtableSlot(
                    kVtableSlotSystemEntityDeinit,
                    reinterpret_cast<void*>(&Hooked_SystemEntityOnDeinit),
                    &orig)) {
                g_origSystemOnDeinit = reinterpret_cast<FnEntityOnDeinit>(orig);
            }
        }
    }

    log::Info(
        "PathfindingFix: installed NavPower .bfx shadow-lifetime hooks (Add=0x%llX, RemoveByPtr=0x%llX, RemoveHandle=0x%llX).",
        static_cast<unsigned long long>(kAddrBfxSpaceAddResource),
        static_cast<unsigned long long>(kAddrBfxSpaceRemoveByPtr),
        static_cast<unsigned long long>(kAddrBfxSpaceRemoveResource));
}

void ShutdownPathfindingFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (g_origSystemOnDeinit != nullptr) {
        mem::PatchVtableSlot(
            kVtableSlotSystemEntityDeinit,
            reinterpret_cast<void*>(g_origSystemOnDeinit),
            nullptr);
    }

    MH_DisableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveResource));
    MH_DisableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveByPtr));
    MH_DisableHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource));

    for (int i = 0; i < 2000 && g_activeHookCalls.load(std::memory_order_acquire) > 0; ++i) {
        Sleep(1);
    }

    MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveResource));
    MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceRemoveByPtr));
    MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrBfxSpaceAddResource));

    g_origBfxSpaceRemoveResource = nullptr;
    g_origBfxSpaceRemoveByPtr    = nullptr;
    g_origBfxSpaceAddResource    = nullptr;
    g_origSystemOnDeinit         = nullptr;
}

} // namespace ru::pathfinding
