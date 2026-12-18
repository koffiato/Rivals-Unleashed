// SPDX-License-Identifier: MIT
#include "frostbite/CasBundleCacheFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace ru::frostbite {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 CasBundleCache / BundleFileSystem / SubStream addresses:
// - CasBundleCache::getOrSynthesizeBundle  : 0x14018B850..0x14018BF17 (locks [cache+0x10] CS, 10-slot ring)
// - CasBundleCache::getPrimaryBundleBuffer : 0x14018B7C0..0x14018B844 (unlocked slot+0x18 read + cursor reset)
// - CasBundleCache::getDeltaBundleBuffer   : 0x14018C690..0x14018C722 (unlocked slot+0x20 read + cursor reset)
// - CasBundleBuffer::dtor                  : 0x140184F00..0x140184F75 (vt[0] of 0x1413FFB70)
// - BundleFileSystem::getFileSize          : 0x14018BF20..0x14018BF8A
// - BundleFileSystem::openFile             : 0x14018C8D0..0x14018C969
// - SubStream::dtor                        : 0x1401608C0..0x140160935 (vt[0] of 0x1413F8D70)
// - SubStream::vt[1] (read)                : 0x1413F8D78 -> 0x14018F800
// - SubStream::vt[3] (skip)                : 0x1413F8D88 -> 0x140166D10
// - kAddrMutexLock / Unlock                : 0x140162FC0 (RtlEnterCriticalSection) / 0x140164890 (RtlLeaveCriticalSection)
constexpr uintptr_t kAddrGetOrSynthesize      = 0x14018B850ULL;
constexpr uintptr_t kAddrGetOrSynthesizeEnd   = 0x14018BF17ULL;
constexpr uintptr_t kAddrGetPrimaryBuf        = 0x14018B7C0ULL;
constexpr uintptr_t kAddrGetPrimaryBufEnd     = 0x14018B844ULL;
constexpr uintptr_t kAddrGetDeltaBuf          = 0x14018C690ULL;
constexpr uintptr_t kAddrGetDeltaBufEnd       = 0x14018C722ULL;
constexpr uintptr_t kAddrCasBundleBufDtor     = 0x140184F00ULL;
constexpr uintptr_t kAddrCasBundleBufDtorEnd  = 0x140184F75ULL;
constexpr uintptr_t kAddrBundleFsGetFileSize  = 0x14018BF20ULL;
constexpr uintptr_t kAddrBundleFsGetFileSizeEnd = 0x14018BF8AULL;
constexpr uintptr_t kAddrBundleFsOpenFile     = 0x14018C8D0ULL;
constexpr uintptr_t kAddrBundleFsOpenFileEnd  = 0x14018C969ULL;
constexpr uintptr_t kAddrSubStreamDtor        = 0x1401608C0ULL;
constexpr uintptr_t kAddrSubStreamDtorEnd     = 0x140160935ULL;

constexpr uintptr_t kAddrSubStreamVtReadSlot  = 0x1413F8D78ULL; // vt[1] -> 0x14018F800
constexpr uintptr_t kAddrSubStreamVtSkipSlot  = 0x1413F8D88ULL; // vt[3] -> 0x140166D10
constexpr uintptr_t kExpectedSubStreamRead    = 0x14018F800ULL;
constexpr uintptr_t kExpectedSubStreamSkip    = 0x140166D10ULL;

constexpr uintptr_t kAddrMutexLock            = 0x140162FC0ULL;
constexpr uintptr_t kAddrMutexUnlock          = 0x140164890ULL;

constexpr size_t kOffCacheMutex               = 0x10ULL;
constexpr size_t kOffSlotPrimaryBuf           = 0x18ULL;
constexpr size_t kOffSlotDeltaBuf             = 0x20ULL;
constexpr size_t kOffBufTotalSize             = 0x220ULL;
constexpr size_t kOffBufRemaining             = 0x228ULL;
constexpr size_t kOffBufSegBegin              = 0x230ULL;
constexpr size_t kOffBufSegEnd                = 0x238ULL;
constexpr size_t kOffBufSegIdx                = 0x250ULL;
constexpr size_t kOffBufSegOff                = 0x258ULL;
constexpr size_t kOffSubStreamInner           = 0xF8ULL;

struct CasSegment {
    uint32_t type;   // 0 = memory pointer, 1 = Win32 file handle
    uint32_t pad;
    uint64_t base;   // memory address (type 0) or file byte offset (type 1)
    uint64_t size;   // u32 (type 0) or u64 (type 1)
    HANDLE   hFile;  // Win32 HANDLE (type 1)
};
static_assert(sizeof(CasSegment) == 0x20u);

struct BufferRefEntry {
    void*    buf     = nullptr;
    uint32_t refs    = 0u;
    bool     evicted = false;
};

struct SubStreamCursorEntry {
    void*                 buf = nullptr;
    std::atomic<uint32_t> segIdx{0u};
    std::atomic<uint64_t> segOff{0ULL};

    explicit SubStreamCursorEntry(void* inBuf) noexcept : buf(inBuf) {}
};

struct PendingVfsFrame {
    DWORD tid       = 0u;
    void* pinnedBuf = nullptr;
};

using FnMutexOp         = void(__fastcall*)(void*);
using FnGetOrSynthesize = uint8_t*(__fastcall*)(void* cacheSelf, uint32_t hash, void* entry, void* superBundle);
using FnCasBufDtor      = void*(__fastcall*)(void* buf, uint32_t flags);
using FnSubStreamRead   = int32_t(__fastcall*)(void* self, void* dst, uint64_t count);
using FnSubStreamSkip   = void(__fastcall*)(void* self, uint64_t count);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_getPrimaryHook{};
ru::NoDestruct<SafetyHookInline> g_getDeltaHook{};
ru::NoDestruct<SafetyHookInline> g_casBufDtorHook{};
ru::NoDestruct<SafetyHookInline> g_openFileHook{};
ru::NoDestruct<SafetyHookInline> g_getFileSizeHook{};
ru::NoDestruct<SafetyHookInline> g_subStreamDtorHook{};

std::atomic<FnSubStreamRead> g_origSubStreamRead{nullptr};
std::atomic<FnSubStreamSkip> g_origSubStreamSkip{nullptr};

std::atomic<uint32_t> g_activeCasCalls{0u};
std::atomic<uint32_t> g_deferredEvictCount{0u};

// Lock hierarchy: CasBundleCache::m_mutex ([cache+0x10]) -> g_casLock.
// g_subStreamLock is completely independent of g_casLock (never nested).
// Never call CasBundleBuffer::dtor, ReadFile, or Frostbite mutexes while holding either lock.
SRWLOCK                                                            g_casLock       = SRWLOCK_INIT;
SRWLOCK                                                            g_subStreamLock = SRWLOCK_INIT;
std::atomic<size_t>                                                g_bufRefCount{0u};
std::atomic<size_t>                                                g_subStreamCount{0u};
ru::NoDestruct<std::vector<BufferRefEntry>>                        g_bufRefs{};
ru::NoDestruct<std::unordered_map<void*, SubStreamCursorEntry>>    g_subStreams{};
ru::NoDestruct<std::vector<PendingVfsFrame>>                       g_pendingFrames{};

uint32_t HashBundleNameLowerDjb2(const char* name) noexcept {
    uint32_t h = 0x1505u;
    if (!name) {
        return h;
    }
    const auto* p = reinterpret_cast<const uint8_t*>(name);
    while (*p != 0u) {
        uint32_t c = *p++;
        if (c >= static_cast<uint32_t>('A') && c <= static_cast<uint32_t>('Z')) {
            c += 0x20u;
        }
        h = c ^ (h * 0x21u);
    }
    return h;
}

void AddRefBufferLocked(void* buf) {
    for (auto& e : *g_bufRefs) {
        if (e.buf == buf) {
            ++e.refs;
            return;
        }
    }
    g_bufRefs->push_back(BufferRefEntry{buf, 1u, false});
    g_bufRefCount.store(g_bufRefs->size(), std::memory_order_release);
}

void ReleaseCasBundleBuffer(void* buf) {
    if (!buf) {
        return;
    }
    bool destroyNow = false;
    AcquireSRWLockExclusive(&g_casLock);
    for (size_t i = 0; i < g_bufRefs->size(); ++i) {
        auto& e = (*g_bufRefs)[i];
        if (e.buf == buf) {
            if (e.refs > 0u) {
                --e.refs;
            }
            if (e.refs == 0u) {
                destroyNow = e.evicted;
                e = g_bufRefs->back();
                g_bufRefs->pop_back();
                g_bufRefCount.store(g_bufRefs->size(), std::memory_order_release);
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_casLock);

    if (destroyNow) {
        if (*g_casBufDtorHook) {
            g_casBufDtorHook->call<void*>(buf, 1u);
        } else {
            reinterpret_cast<FnCasBufDtor>(kAddrCasBundleBufDtor)(buf, 1u);
        }
    }
}

void PushPendingVfsFrame(DWORD tid) {
    AcquireSRWLockExclusive(&g_casLock);
    g_pendingFrames->push_back(PendingVfsFrame{tid, nullptr});
    ReleaseSRWLockExclusive(&g_casLock);
}

void* PopPendingVfsFrame(DWORD tid) {
    void* pinned = nullptr;
    AcquireSRWLockExclusive(&g_casLock);
    for (size_t i = g_pendingFrames->size(); i > 0; --i) {
        const size_t idx = i - 1u;
        if ((*g_pendingFrames)[idx].tid == tid) {
            pinned = (*g_pendingFrames)[idx].pinnedBuf;
            g_pendingFrames->erase(g_pendingFrames->begin() + static_cast<ptrdiff_t>(idx));
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_casLock);
    return pinned;
}

void* LookupAndPinBundleBuffer(void* cacheSelf, const char* name, void* entry, void* superBundle, size_t slotBufOffset) {
    if (!cacheSelf) {
        return nullptr;
    }
    const auto lockFn   = reinterpret_cast<FnMutexOp>(kAddrMutexLock);
    const auto unlockFn = reinterpret_cast<FnMutexOp>(kAddrMutexUnlock);
    const auto synthFn  = reinterpret_cast<FnGetOrSynthesize>(kAddrGetOrSynthesize);

    const uint32_t hash = HashBundleNameLowerDjb2(name);
    void* const mutex   = reinterpret_cast<uint8_t*>(cacheSelf) + kOffCacheMutex;

    // CasBundleCache::m_mutex is a reentrant Windows CRITICAL_SECTION. Holding it across
    // getOrSynthesizeBundle keeps the slot pinned until we read [slot+offset] and bump refcount.
    lockFn(mutex);
    uint8_t* const slot = synthFn(cacheSelf, hash, entry, superBundle);
    void* buf           = nullptr;
    void* prevPinToDrop = nullptr;
    if (slot) {
        buf = *reinterpret_cast<void* const*>(slot + slotBufOffset);
        if (buf) {
            // Initialize remaining = totalSize once after synthesis (never stomp live read cursors).
            const uint64_t totalSize = *reinterpret_cast<const uint64_t*>(reinterpret_cast<const uint8_t*>(buf) + kOffBufTotalSize);
            auto* remPtr             = reinterpret_cast<uint64_t*>(reinterpret_cast<uint8_t*>(buf) + kOffBufRemaining);
            if (*remPtr != totalSize) {
                *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(buf) + kOffBufSegIdx) = 0u;
                *reinterpret_cast<uint64_t*>(reinterpret_cast<uint8_t*>(buf) + kOffBufSegOff) = 0ULL;
                *remPtr                                                                       = totalSize;
            }

            const DWORD tid = GetCurrentThreadId();
            AcquireSRWLockExclusive(&g_casLock);
            for (size_t i = g_pendingFrames->size(); i > 0; --i) {
                auto& frame = (*g_pendingFrames)[i - 1u];
                if (frame.tid == tid) {
                    prevPinToDrop   = frame.pinnedBuf;
                    frame.pinnedBuf = buf;
                    AddRefBufferLocked(buf);
                    break;
                }
            }
            ReleaseSRWLockExclusive(&g_casLock);
        }
    }
    unlockFn(mutex);

    if (prevPinToDrop) {
        ReleaseCasBundleBuffer(prevPinToDrop);
    }
    return buf;
}

void* __fastcall hkGetPrimaryBundleBuffer(void* cacheSelf, const char* name, void* entry, void* superBundle) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    return LookupAndPinBundleBuffer(cacheSelf, name, entry, superBundle, kOffSlotPrimaryBuf);
}

void* __fastcall hkGetDeltaBundleBuffer(void* cacheSelf, const char* name, void* entry, void* superBundle) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    return LookupAndPinBundleBuffer(cacheSelf, name, entry, superBundle, kOffSlotDeltaBuf);
}

void* __fastcall hkCasBundleBufferDtor(void* buf, uint32_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    if (buf && (flags & 1u) != 0u && g_bufRefCount.load(std::memory_order_acquire) != 0u) {
        bool deferDelete = false;
        AcquireSRWLockExclusive(&g_casLock);
        for (auto& e : *g_bufRefs) {
            if (e.buf == buf && e.refs > 0u) {
                e.evicted   = true;
                deferDelete = true;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_casLock);
        if (deferDelete) {
            const uint32_t n = g_deferredEvictCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (n <= 4u) {
                log::Info("CasBundleCacheFix: deferred eviction of pinned CasBundleBuffer %p (#%u).", buf, n);
            }
            return buf;
        }
    }
    return g_casBufDtorHook->call<void*>(buf, flags);
}

void* __fastcall hkBundleFsOpenFile(void* fsSelf, uint32_t mode, void* pathDesc) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    const DWORD tid = GetCurrentThreadId();
    PushPendingVfsFrame(tid);

    void* const stream = g_openFileHook->call<void*>(fsSelf, mode, pathDesc);
    void* const pinned = PopPendingVfsFrame(tid);

    if (pinned) {
        bool transferred    = false;
        void* prevBufToDrop = nullptr;
        if (stream) {
            uintptr_t inner = 0;
            if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(stream) + kOffSubStreamInner, inner) &&
                inner == reinterpret_cast<uintptr_t>(pinned)) {
                AcquireSRWLockExclusive(&g_subStreamLock);
                auto [it, inserted] = g_subStreams->try_emplace(stream, pinned);
                if (!inserted) {
                    prevBufToDrop = it->second.buf;
                    it->second.buf = pinned;
                    it->second.segIdx.store(0u, std::memory_order_relaxed);
                    it->second.segOff.store(0ULL, std::memory_order_relaxed);
                }
                g_subStreamCount.store(g_subStreams->size(), std::memory_order_release);
                ReleaseSRWLockExclusive(&g_subStreamLock);
                transferred = true;
            }
        }
        if (prevBufToDrop) {
            ReleaseCasBundleBuffer(prevBufToDrop);
        }
        if (!transferred) {
            ReleaseCasBundleBuffer(pinned);
        }
    }
    return stream;
}

uint8_t __fastcall hkBundleFsGetFileSize(void* fsSelf, void* pathDesc, uint64_t* outSize) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    const DWORD tid = GetCurrentThreadId();
    PushPendingVfsFrame(tid);

    const uint8_t ok   = g_getFileSizeHook->call<uint8_t>(fsSelf, pathDesc, outSize);
    void* const pinned = PopPendingVfsFrame(tid);
    if (pinned) {
        ReleaseCasBundleBuffer(pinned);
    }
    return ok;
}

void* __fastcall hkSubStreamDtor(void* subSelf, uint32_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    void* bufToRelease = nullptr;
    if (subSelf && g_subStreamCount.load(std::memory_order_acquire) != 0u) {
        AcquireSRWLockExclusive(&g_subStreamLock);
        if (const auto it = g_subStreams->find(subSelf); it != g_subStreams->end()) {
            bufToRelease = it->second.buf;
            g_subStreams->erase(it);
            g_subStreamCount.store(g_subStreams->size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_subStreamLock);
    }

    void* const ret = g_subStreamDtorHook->call<void*>(subSelf, flags);
    if (bufToRelease) {
        ReleaseCasBundleBuffer(bufToRelease);
    }
    return ret;
}

int32_t ReadOrSkipCasBuffer(void* buf, uint32_t& segIdx, uint64_t& segOff, uint8_t* dst, uint64_t remaining) noexcept {
    if (remaining == 0ULL) {
        return 0;
    }
    const auto* bufBytes  = reinterpret_cast<const uint8_t*>(buf);
    const auto* segBegin  = *reinterpret_cast<const CasSegment* const*>(bufBytes + kOffBufSegBegin);
    const auto* segEnd    = *reinterpret_cast<const CasSegment* const*>(bufBytes + kOffBufSegEnd);
    if (!segBegin || segEnd <= segBegin) {
        return -1;
    }
    const size_t segCount = static_cast<size_t>(segEnd - segBegin);

    while (remaining > 0ULL) {
        if (static_cast<size_t>(segIdx) >= segCount) {
            return -1;
        }
        const CasSegment& seg = segBegin[segIdx];
        uint64_t avail        = 0ULL;

        if (seg.type == 0u) {
            const uint64_t segSize = static_cast<uint64_t>(static_cast<uint32_t>(seg.size));
            avail                  = (segOff < segSize) ? (segSize - segOff) : 0ULL;
            if (dst && avail > 0ULL) {
                const uint64_t chunk = (remaining < avail) ? remaining : avail;
                std::memcpy(dst, reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(seg.base)) + segOff, static_cast<size_t>(chunk));
                dst += chunk;
            }
        } else if (seg.type == 1u) {
            const uint64_t segSize = seg.size;
            avail                  = (segOff < segSize) ? (segSize - segOff) : 0ULL;
            if (dst && avail > 0ULL) {
                uint64_t toRead  = (remaining < avail) ? remaining : avail;
                uint64_t filePos = seg.base + segOff;
                while (toRead > 0ULL) {
                    const DWORD chunk = (toRead > 0x40000000ULL) ? 0x40000000UL : static_cast<DWORD>(toRead);
                    OVERLAPPED ov{};
                    ov.Offset        = static_cast<DWORD>(filePos & 0xFFFFFFFFULL);
                    ov.OffsetHigh    = static_cast<DWORD>(filePos >> 32u);
                    DWORD bytesRead  = 0u;
                    BOOL ok          = ReadFile(seg.hFile, dst, chunk, &bytesRead, &ov);
                    if (!ok && GetLastError() == ERROR_IO_PENDING) {
                        ok = GetOverlappedResult(seg.hFile, &ov, &bytesRead, TRUE);
                    }
                    if (!ok || bytesRead == 0u) {
                        return -1;
                    }
                    dst += bytesRead;
                    filePos += bytesRead;
                    toRead -= bytesRead;
                }
            }
        }

        if (avail >= remaining) {
            segOff += remaining;
            return 0;
        }
        ++segIdx;
        segOff = 0ULL;
        remaining -= avail;
    }
    return 0;
}

int32_t __fastcall hkSubStreamRead(void* subSelf, void* dst, uint64_t count) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    void* buf       = nullptr;
    uint32_t segIdx = 0u;
    uint64_t segOff = 0ULL;

    if (g_subStreamCount.load(std::memory_order_acquire) != 0u) {
        AcquireSRWLockShared(&g_subStreamLock);
        if (const auto it = g_subStreams->find(subSelf); it != g_subStreams->end()) {
            buf    = it->second.buf;
            segIdx = it->second.segIdx.load(std::memory_order_relaxed);
            segOff = it->second.segOff.load(std::memory_order_relaxed);
        }
        ReleaseSRWLockShared(&g_subStreamLock);
    }

    if (!buf) {
        if (const FnSubStreamRead orig = g_origSubStreamRead.load(std::memory_order_acquire)) {
            return orig(subSelf, dst, count);
        }
        return -1;
    }

    const uint32_t origSegIdx = segIdx;
    const uint64_t origSegOff = segOff;
    const int32_t res = ReadOrSkipCasBuffer(buf, segIdx, segOff, static_cast<uint8_t*>(dst), count);

    if (segIdx != origSegIdx || segOff != origSegOff) {
        AcquireSRWLockShared(&g_subStreamLock);
        if (const auto it = g_subStreams->find(subSelf); it != g_subStreams->end()) {
            it->second.segIdx.store(segIdx, std::memory_order_relaxed);
            it->second.segOff.store(segOff, std::memory_order_relaxed);
        }
        ReleaseSRWLockShared(&g_subStreamLock);
    }
    return res;
}

void __fastcall hkSubStreamSkip(void* subSelf, uint64_t count) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    if (g_subStreamCount.load(std::memory_order_acquire) != 0u) {
        AcquireSRWLockShared(&g_subStreamLock);
        if (const auto it = g_subStreams->find(subSelf); it != g_subStreams->end()) {
            uint32_t segIdx = it->second.segIdx.load(std::memory_order_relaxed);
            uint64_t segOff = it->second.segOff.load(std::memory_order_relaxed);
            // Skip performs pure in-memory cursor arithmetic (no ReadFile I/O), so complete under one shared lock.
            (void)ReadOrSkipCasBuffer(it->second.buf, segIdx, segOff, nullptr, count);
            it->second.segIdx.store(segIdx, std::memory_order_relaxed);
            it->second.segOff.store(segOff, std::memory_order_relaxed);
            ReleaseSRWLockShared(&g_subStreamLock);
            return;
        }
        ReleaseSRWLockShared(&g_subStreamLock);
    }

    if (const FnSubStreamSkip orig = g_origSubStreamSkip.load(std::memory_order_acquire)) {
        orig(subSelf, count);
    }
}

} // namespace

void InstallCasBundleCacheFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kSigGetBundleBuf[19] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x44, 0x0F, 0xB6, 0x12,
        0x48, 0x8B, 0xDA, 0x41, 0xBB, 0x05, 0x15, 0x00, 0x00,
    };
    static constexpr uint8_t kSigDtor19[19] = {
        0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30,
        0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
    };
    static constexpr uint8_t kSigOpenFile[15] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44, 0x24,
        0x20, 0xFE, 0xFF, 0xFF, 0xFF,
    };
    static constexpr uint8_t kSigGetFileSize[12] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x12, 0x49, 0x8B, 0xD8,
    };

    uintptr_t vtRead = 0;
    uintptr_t vtSkip = 0;
    if (!ru::seh::SafeReadPtr(kAddrSubStreamVtReadSlot, vtRead) || vtRead != kExpectedSubStreamRead ||
        !ru::seh::SafeReadPtr(kAddrSubStreamVtSkipSlot, vtSkip) || vtSkip != kExpectedSubStreamSkip) {
        log::Warn("CasBundleCacheFix: SubStream vtable mismatch (read=0x%llX, skip=0x%llX); hooks not installed.",
                  static_cast<unsigned long long>(vtRead),
                  static_cast<unsigned long long>(vtSkip));
        return;
    }

    if (!ru::hooks::VerifyFunctionPdata(kAddrGetOrSynthesize, kAddrGetOrSynthesizeEnd, "CasBundleCache::getOrSynthesizeBundle", true)) {
        return;
    }

    g_bufRefs->reserve(32u);
    g_subStreams->reserve(64u);
    g_pendingFrames->reserve(16u);

    // Pre-populate original function pointers before publishing vtable detours so concurrent
    // streaming threads never observe nullptr in the window between InterlockedExchangePointer and store.
    void* origRead = reinterpret_cast<void*>(kExpectedSubStreamRead);
    void* origSkip = reinterpret_cast<void*>(kExpectedSubStreamSkip);
    g_origSubStreamRead.store(reinterpret_cast<FnSubStreamRead>(origRead), std::memory_order_release);
    g_origSubStreamSkip.store(reinterpret_cast<FnSubStreamSkip>(origSkip), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCasCalls, 200);

    const bool ok =
        tx.AddVtablePatch(kAddrSubStreamVtReadSlot, reinterpret_cast<void*>(&hkSubStreamRead), &origRead, "SubStream::read") &&
        tx.AddVtablePatch(kAddrSubStreamVtSkipSlot, reinterpret_cast<void*>(&hkSubStreamSkip), &origSkip, "SubStream::skip") &&
        tx.AddInlineVerified(g_subStreamDtorHook, kAddrSubStreamDtor, kAddrSubStreamDtorEnd, kSigDtor19, sizeof(kSigDtor19), reinterpret_cast<void*>(&hkSubStreamDtor), "SubStream::dtor", true) &&
        tx.AddInlineVerified(g_casBufDtorHook, kAddrCasBundleBufDtor, kAddrCasBundleBufDtorEnd, kSigDtor19, sizeof(kSigDtor19), reinterpret_cast<void*>(&hkCasBundleBufferDtor), "CasBundleBuffer::dtor", true) &&
        tx.AddInlineVerified(g_getPrimaryHook, kAddrGetPrimaryBuf, kAddrGetPrimaryBufEnd, kSigGetBundleBuf, sizeof(kSigGetBundleBuf), reinterpret_cast<void*>(&hkGetPrimaryBundleBuffer), "CasBundleCache::getPrimary", true) &&
        tx.AddInlineVerified(g_getDeltaHook, kAddrGetDeltaBuf, kAddrGetDeltaBufEnd, kSigGetBundleBuf, sizeof(kSigGetBundleBuf), reinterpret_cast<void*>(&hkGetDeltaBundleBuffer), "CasBundleCache::getDelta", true) &&
        tx.AddInlineVerified(g_openFileHook, kAddrBundleFsOpenFile, kAddrBundleFsOpenFileEnd, kSigOpenFile, sizeof(kSigOpenFile), reinterpret_cast<void*>(&hkBundleFsOpenFile), "BundleFileSystem::openFile", true) &&
        tx.AddInlineVerified(g_getFileSizeHook, kAddrBundleFsGetFileSize, kAddrBundleFsGetFileSizeEnd, kSigGetFileSize, sizeof(kSigGetFileSize), reinterpret_cast<void*>(&hkBundleFsGetFileSize), "BundleFileSystem::getFileSize", true);

    if (ok) {
        tx.Commit();
        if (origRead != nullptr) {
            g_origSubStreamRead.store(reinterpret_cast<FnSubStreamRead>(origRead), std::memory_order_release);
        }
        if (origSkip != nullptr) {
            g_origSubStreamSkip.store(reinterpret_cast<FnSubStreamSkip>(origSkip), std::memory_order_release);
        }
        log::Info("CasBundleCacheFix: armed (refcounted eviction deferral + isolated per-SubStream CAS cursors).");
    } else {
        tx.Rollback();
        if (g_activeCasCalls.load(std::memory_order_acquire) == 0u) {
            g_origSubStreamRead.store(nullptr, std::memory_order_release);
            g_origSubStreamSkip.store(nullptr, std::memory_order_release);
        }
        log::Warn("CasBundleCacheFix: verification or hook install failed; rolled back.");
    }
}

void ShutdownCasBundleCacheFix() {
    if (*g_getFileSizeHook) {
        g_getFileSizeHook->disable();
    }
    if (*g_openFileHook) {
        g_openFileHook->disable();
    }
    if (*g_getDeltaHook) {
        g_getDeltaHook->disable();
    }
    if (*g_getPrimaryHook) {
        g_getPrimaryHook->disable();
    }
    if (*g_casBufDtorHook) {
        g_casBufDtorHook->disable();
    }
    if (*g_subStreamDtorHook) {
        g_subStreamDtorHook->disable();
    }
    if (const FnSubStreamSkip origSkip = g_origSubStreamSkip.load(std::memory_order_acquire)) {
        (void)mem::PatchVtableSlot(kAddrSubStreamVtSkipSlot, reinterpret_cast<void*>(origSkip), nullptr);
    }
    if (const FnSubStreamRead origRead = g_origSubStreamRead.load(std::memory_order_acquire)) {
        (void)mem::PatchVtableSlot(kAddrSubStreamVtReadSlot, reinterpret_cast<void*>(origRead), nullptr);
    }

    if (ru::hooks::DrainActiveCalls(g_activeCasCalls, 200)) {
        g_getFileSizeHook->reset();
        g_openFileHook->reset();
        g_getDeltaHook->reset();
        g_getPrimaryHook->reset();
        g_casBufDtorHook->reset();
        g_subStreamDtorHook->reset();
        g_origSubStreamSkip.store(nullptr, std::memory_order_release);
        g_origSubStreamRead.store(nullptr, std::memory_order_release);
    } else {
        log::Warn("CasBundleCacheFix: shutdown drain timed out; retaining disabled hooks.");
    }
}

} // namespace ru::frostbite
