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

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace ru::frostbite {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 CasBundleCache / BundleFileSystem / SubStream / NativeFile addresses:
// - CasBundleCache::getOrSynthesizeBundle  : 0x14018B850..0x14018BF17 (locks [cache+0x10] CS, 10-slot ring)
// - CasBundleCache::getPrimaryBundleBuffer : 0x14018B7C0..0x14018B844 (unlocked slot+0x18 read + cursor reset)
// - CasBundleCache::getDeltaBundleBuffer   : 0x14018C690..0x14018C722 (unlocked slot+0x20 read + cursor reset)
// - CasBundleBuffer::dtor                  : 0x140184F00..0x140184F75 (vt[0] of 0x1413FFB70)
// - BundleFileSystem::getFileSize          : 0x14018BF20..0x14018BF8A
// - BundleFileSystem::openFile             : 0x14018C8D0..0x14018C969
// - SubStream::ctor1                       : 0x14015FDE0..0x14015FE76 (self, inner, offset, size)
// - SubStream::ctor2                       : 0x14015FE80..0x14015FF1A (self, inner, offset, size, ownsInner)
// - SubStream::dtor                        : 0x1401608C0..0x140160935 (vt[0] of 0x1413F8D70)
// - SubStream::vt[1] (read)                : 0x1413F8D78 -> 0x14018F800
// - SubStream::vt[2] (getRemaining)        : 0x1413F8D80 -> 0x140163130
// - SubStream::vt[3] (skip)                : 0x1413F8D88 -> 0x140166D10
// - SubStream::vt[5] (setPosition)         : 0x1413F8D98 -> 0x140166BB0
// - SubStream::vt[6] (getPosition)         : 0x1413F8DA0 -> 0x140163720
// - NativeFile::vt[1] (read)               : 0x1413F86A8 -> 0x1401651B0 (vt 0x1413F86A0)
// - NativeFile::vt[3] (skip)               : 0x1413F86B8 -> 0x140166DB0
// - NativeFile::vt[5] (setPosition)        : 0x1413F86C8 -> 0x140166CB0
// - NativeFile::vt[6] (getPosition)        : 0x1413F86D0 -> 0x1401637D0
// - kAddrMutexLock / Unlock                : 0x140162FC0 (RtlEnterCriticalSection) / 0x140164890 (RtlLeaveCriticalSection)
constexpr uintptr_t kAddrGetOrSynthesize        = 0x14018B850ULL;
constexpr uintptr_t kAddrGetOrSynthesizeEnd     = 0x14018BF17ULL;
constexpr uintptr_t kAddrGetPrimaryBuf          = 0x14018B7C0ULL;
constexpr uintptr_t kAddrGetPrimaryBufEnd       = 0x14018B844ULL;
constexpr uintptr_t kAddrGetDeltaBuf            = 0x14018C690ULL;
constexpr uintptr_t kAddrGetDeltaBufEnd         = 0x14018C722ULL;
constexpr uintptr_t kAddrCasBundleBufDtor       = 0x140184F00ULL;
constexpr uintptr_t kAddrCasBundleBufDtorEnd    = 0x140184F75ULL;
constexpr uintptr_t kAddrBundleFsGetFileSize    = 0x14018BF20ULL;
constexpr uintptr_t kAddrBundleFsGetFileSizeEnd = 0x14018BF8AULL;
constexpr uintptr_t kAddrBundleFsOpenFile       = 0x14018C8D0ULL;
constexpr uintptr_t kAddrBundleFsOpenFileEnd    = 0x14018C969ULL;
constexpr uintptr_t kAddrSubStreamCtor1         = 0x14015FDE0ULL;
constexpr uintptr_t kAddrSubStreamCtor1End      = 0x14015FE76ULL;
constexpr uintptr_t kAddrSubStreamCtor2         = 0x14015FE80ULL;
constexpr uintptr_t kAddrSubStreamCtor2End      = 0x14015FF1AULL;
constexpr uintptr_t kAddrSubStreamDtor          = 0x1401608C0ULL;
constexpr uintptr_t kAddrSubStreamDtorEnd       = 0x140160935ULL;

constexpr uintptr_t kAddrSubStreamVtable        = 0x1413F8D70ULL;
constexpr uintptr_t kAddrSubStreamVtReadSlot    = 0x1413F8D78ULL; // vt[1] -> 0x14018F800
constexpr uintptr_t kAddrSubStreamVtGetRemSlot  = 0x1413F8D80ULL; // vt[2] -> 0x140163130
constexpr uintptr_t kAddrSubStreamVtSkipSlot    = 0x1413F8D88ULL; // vt[3] -> 0x140166D10
constexpr uintptr_t kAddrSubStreamVtSetPosSlot  = 0x1413F8D98ULL; // vt[5] -> 0x140166BB0
constexpr uintptr_t kAddrSubStreamVtGetPosSlot  = 0x1413F8DA0ULL; // vt[6] -> 0x140163720
constexpr uintptr_t kExpectedSubStreamRead      = 0x14018F800ULL;
constexpr uintptr_t kExpectedSubStreamGetRem    = 0x140163130ULL;
constexpr uintptr_t kExpectedSubStreamSkip      = 0x140166D10ULL;
constexpr uintptr_t kExpectedSubStreamSetPos    = 0x140166BB0ULL;
constexpr uintptr_t kExpectedSubStreamGetPos    = 0x140163720ULL;

constexpr uintptr_t kAddrNativeFileVtable       = 0x1413F86A0ULL;
constexpr uintptr_t kAddrNativeFileVtDtorSlot   = 0x1413F86A0ULL; // vt[0] -> 0x140160A80
constexpr uintptr_t kAddrNativeFileVtReadSlot   = 0x1413F86A8ULL; // vt[1] -> 0x1401651B0
constexpr uintptr_t kAddrNativeFileVtSkipSlot   = 0x1413F86B8ULL; // vt[3] -> 0x140166DB0
constexpr uintptr_t kAddrNativeFileVtSetPosSlot = 0x1413F86C8ULL; // vt[5] -> 0x140166CB0
constexpr uintptr_t kAddrNativeFileVtGetPosSlot = 0x1413F86D0ULL; // vt[6] -> 0x1401637D0
constexpr uintptr_t kExpectedNativeFileDtor     = 0x140160A80ULL;
constexpr uintptr_t kExpectedNativeFileRead     = 0x1401651B0ULL;
constexpr uintptr_t kExpectedNativeFileSkip     = 0x140166DB0ULL;
constexpr uintptr_t kExpectedNativeFileSetPos   = 0x140166CB0ULL;
constexpr uintptr_t kExpectedNativeFileGetPos   = 0x1401637D0ULL;

constexpr uintptr_t kAddrMutexLock              = 0x140162FC0ULL;
constexpr uintptr_t kAddrMutexUnlock            = 0x140164890ULL;

constexpr size_t   kOffStreamAccessMode         = 0x08ULL;
constexpr size_t   kOffCacheMutex               = 0x10ULL;
constexpr size_t   kOffSlotPrimaryBuf           = 0x18ULL;
constexpr size_t   kOffSlotDeltaBuf             = 0x20ULL;
constexpr size_t   kOffBufTotalSize             = 0x220ULL;
constexpr size_t   kOffBufRemaining             = 0x228ULL;
constexpr size_t   kOffBufSegBegin              = 0x230ULL;
constexpr size_t   kOffBufSegEnd                = 0x238ULL;
constexpr size_t   kOffBufSegIdx                = 0x250ULL;
constexpr size_t   kOffBufSegOff                = 0x258ULL;
constexpr size_t   kOffSubStreamInner           = 0xF8ULL;
constexpr size_t   kOffSubStreamOffset          = 0x100ULL;
constexpr size_t   kOffSubStreamSize            = 0x108ULL;
constexpr size_t   kOffNativeFileHandle         = 0xF8ULL;
constexpr size_t   kOffNativeFileRem            = 0x100ULL;
constexpr size_t   kOffNativeFileSize           = 0x108ULL;
constexpr uint32_t kMaxSubStreamNesting         = 8u;
constexpr uint64_t kMinMappedFileSize           = 1ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxSingleMappedFileSize     = 4ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxTotalMappedBytes         = 16ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr uint32_t kMaxMappedFiles              = 128u;
constexpr uint64_t kMinPrefetchBytes            = 64ULL * 1024ULL;
constexpr uint64_t kMaxPrefetchBytes            = 32ULL * 1024ULL * 1024ULL;
constexpr size_t   kMaxBatchPrefetchRanges      = 16u;

static_assert(sizeof(uintptr_t) == sizeof(uint64_t));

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
    std::atomic<uint64_t> logicalPos{0ULL};

    explicit SubStreamCursorEntry(void* inBuf) noexcept : buf(inBuf) {}
};

struct FileSubStreamCursorEntry {
    void*                 outerInner = nullptr;
    HANDLE                hFile      = nullptr;
    uint64_t              baseOffset = 0ULL;
    uint64_t              subSize    = 0ULL;
    std::atomic<uint64_t> pos{0ULL};

    FileSubStreamCursorEntry(void* inOuterInner, HANDLE inFile, uint64_t inBase, uint64_t inSize) noexcept
        : outerInner(inOuterInner), hFile(inFile), baseOffset(inBase), subSize(inSize) {}
};

struct PendingVfsFrame {
    DWORD tid       = 0u;
    void* pinnedBuf = nullptr;
};

struct FileIdentityKey {
    uint32_t volSerial = 0u;
    uint32_t idxHigh   = 0u;
    uint32_t idxLow    = 0u;
    uint64_t fileSize  = 0ULL;

    bool operator==(const FileIdentityKey& rhs) const noexcept {
        return volSerial == rhs.volSerial &&
               idxHigh == rhs.idxHigh &&
               idxLow == rhs.idxLow &&
               fileSize == rhs.fileSize;
    }
};

struct FileIdentityKeyHash {
    size_t operator()(const FileIdentityKey& k) const noexcept {
        uint64_t h = (static_cast<uint64_t>(k.volSerial) << 32u) ^ k.fileSize;
        h ^= (static_cast<uint64_t>(k.idxHigh) << 32u) | static_cast<uint64_t>(k.idxLow);
        h ^= h >> 30u;
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 27u;
        h *= 0x94D049BB133111EBULL;
        h ^= h >> 31u;
        return static_cast<size_t>(h);
    }
};

struct MappedFileView {
    const uint8_t* base = nullptr;
    uint64_t       size = 0ULL;
};

using FnPrefetchVirtualMemory = BOOL(WINAPI*)(HANDLE, ULONG_PTR, PWIN32_MEMORY_RANGE_ENTRY, ULONG);
using FnNativeFileDtor        = void*(__fastcall*)(void* self, uint32_t deleteFlags);

using FnMutexOp          = void(__fastcall*)(void*);
using FnGetOrSynthesize  = uint8_t*(__fastcall*)(void* cacheSelf, uint32_t hash, void* entry, void* superBundle);
using FnCasBufDtor       = void*(__fastcall*)(void* buf, uint32_t flags);
using FnSubStreamRead    = int32_t(__fastcall*)(void* self, void* dst, uint64_t count);
using FnSubStreamGetRem  = int64_t(__fastcall*)(void* self);
using FnSubStreamSkip    = void(__fastcall*)(void* self, int64_t count);
using FnSubStreamSetPos  = void(__fastcall*)(void* self, uint64_t pos);
using FnSubStreamGetPos  = int64_t(__fastcall*)(void* self);
using FnNativeFileRead   = uint32_t(__fastcall*)(void* self, void* dst, uint64_t count);
using FnNativeFileSkip   = void(__fastcall*)(void* self, int64_t delta);
using FnNativeFileSetPos = int64_t(__fastcall*)(void* self, int64_t pos);
using FnNativeFileGetPos = int64_t(__fastcall*)(void* self);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_getPrimaryHook{};
ru::NoDestruct<SafetyHookInline> g_getDeltaHook{};
ru::NoDestruct<SafetyHookInline> g_casBufDtorHook{};
ru::NoDestruct<SafetyHookInline> g_openFileHook{};
ru::NoDestruct<SafetyHookInline> g_getFileSizeHook{};
ru::NoDestruct<SafetyHookInline> g_subStreamCtor1Hook{};
ru::NoDestruct<SafetyHookInline> g_subStreamCtor2Hook{};
ru::NoDestruct<SafetyHookInline> g_subStreamDtorHook{};

std::atomic<FnSubStreamRead>    g_origSubStreamRead{nullptr};
std::atomic<FnSubStreamGetRem>  g_origSubStreamGetRem{nullptr};
std::atomic<FnSubStreamSkip>    g_origSubStreamSkip{nullptr};
std::atomic<FnSubStreamSetPos>  g_origSubStreamSetPos{nullptr};
std::atomic<FnSubStreamGetPos>  g_origSubStreamGetPos{nullptr};
std::atomic<FnNativeFileDtor>   g_origNativeFileDtor{nullptr};
std::atomic<FnNativeFileRead>   g_origNativeFileRead{nullptr};
std::atomic<FnNativeFileSkip>   g_origNativeFileSkip{nullptr};
std::atomic<FnNativeFileSetPos> g_origNativeFileSetPos{nullptr};
std::atomic<FnNativeFileGetPos> g_origNativeFileGetPos{nullptr};
std::atomic<FnPrefetchVirtualMemory> g_prefetchVirtualMemory{nullptr};

std::atomic<uint32_t> g_activeCasCalls{0u};
std::atomic<uint32_t> g_deferredEvictCount{0u};

// Lock hierarchy: CasBundleCache::m_mutex ([cache+0x10]) -> g_casLock.
// g_subStreamLock, g_fileSubStreamLock, and g_mapLock are independent leaf locks.
// Never call CasBundleBuffer::dtor, ReadFile, mapping APIs, PrefetchVirtualMemory, or Frostbite mutexes while holding any of these locks.
SRWLOCK                                                                        g_casLock           = SRWLOCK_INIT;
SRWLOCK                                                                        g_subStreamLock     = SRWLOCK_INIT;
SRWLOCK                                                                        g_fileSubStreamLock = SRWLOCK_INIT;
SRWLOCK                                                                        g_mapLock           = SRWLOCK_INIT;
std::atomic<size_t>                                                            g_bufRefCount{0u};
std::atomic<size_t>                                                            g_subStreamCount{0u};
std::atomic<size_t>                                                            g_fileSubStreamCount{0u};
ru::NoDestruct<std::vector<BufferRefEntry>>                                    g_bufRefs{};
ru::NoDestruct<std::unordered_map<void*, SubStreamCursorEntry>>                g_subStreams{};
ru::NoDestruct<std::unordered_map<void*, FileSubStreamCursorEntry>>            g_fileSubStreams{};
ru::NoDestruct<std::vector<PendingVfsFrame>>                                   g_pendingFrames{};
// Append-only for process lifetime so const MappedFileView* stays valid unlocked during reads.
ru::NoDestruct<std::unordered_map<FileIdentityKey, MappedFileView, FileIdentityKeyHash>> g_fileIdViews{};
ru::NoDestruct<std::unordered_map<HANDLE, const MappedFileView*>>              g_handleViewMap{};
uint64_t                                                                       g_totalMappedBytes = 0ULL;
uint32_t                                                                       g_mappedFileCount  = 0u;

thread_local uint32_t tl_inSubStreamCtorDepth = 0u;
thread_local void*    tl_suppressedNativeObj  = nullptr;
thread_local int64_t  tl_suppressedNativePos  = 0;

uint64_t ClampAddSigned(uint64_t cur, int64_t delta, uint64_t maxVal) noexcept {
    if (delta >= 0) {
        const uint64_t add = static_cast<uint64_t>(delta);
        return (add >= maxVal || cur >= maxVal - add) ? maxVal : (cur + add);
    }
    // Avoid signed negation overflow on INT64_MIN.
    const uint64_t sub = static_cast<uint64_t>(-(delta + 1)) + 1ULL;
    return (sub >= cur) ? 0ULL : (cur - sub);
}

bool SafeCopyFromMappedView(uint8_t* dst, const uint8_t* src, size_t count) noexcept {
    __try {
        std::memcpy(dst, src, count);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

void CacheIneligibleHandle(HANDLE hFile) {
    AcquireSRWLockExclusive(&g_mapLock);
    (*g_handleViewMap)[hFile] = nullptr;
    ReleaseSRWLockExclusive(&g_mapLock);
}

const MappedFileView* GetOrCreateMappedView(HANDLE hFile) noexcept {
    if (hFile == nullptr || hFile == INVALID_HANDLE_VALUE) {
        return nullptr;
    }

    AcquireSRWLockShared(&g_mapLock);
    if (const auto it = g_handleViewMap->find(hFile); it != g_handleViewMap->end()) {
        const MappedFileView* const cached = it->second;
        ReleaseSRWLockShared(&g_mapLock);
        return cached;
    }
    ReleaseSRWLockShared(&g_mapLock);

    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(hFile, &fi) || (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        CacheIneligibleHandle(hFile);
        return nullptr;
    }

    const uint64_t fileSize = (static_cast<uint64_t>(fi.nFileSizeHigh) << 32u) | static_cast<uint64_t>(fi.nFileSizeLow);
    if (fileSize < kMinMappedFileSize || fileSize > kMaxSingleMappedFileSize) {
        CacheIneligibleHandle(hFile);
        return nullptr;
    }

    const FileIdentityKey key{ fi.dwVolumeSerialNumber, fi.nFileIndexHigh, fi.nFileIndexLow, fileSize };
    AcquireSRWLockExclusive(&g_mapLock);
    if (const auto it = g_fileIdViews->find(key); it != g_fileIdViews->end()) {
        const MappedFileView* const view = &it->second;
        (*g_handleViewMap)[hFile] = view;
        ReleaseSRWLockExclusive(&g_mapLock);
        return view;
    }
    if (g_mappedFileCount >= kMaxMappedFiles || fileSize > (kMaxTotalMappedBytes - g_totalMappedBytes)) {
        (*g_handleViewMap)[hFile] = nullptr;
        ReleaseSRWLockExclusive(&g_mapLock);
        return nullptr;
    }
    ReleaseSRWLockExclusive(&g_mapLock);

    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0u, 0u, nullptr);
    if (hMap == nullptr) {
        CacheIneligibleHandle(hFile);
        return nullptr;
    }
    void* const viewBase = MapViewOfFile(hMap, FILE_MAP_READ, 0u, 0u, 0u);
    CloseHandle(hMap);
    if (viewBase == nullptr) {
        CacheIneligibleHandle(hFile);
        return nullptr;
    }

    bool     inserted    = false;
    uint32_t mappedCount = 0u;
    const MappedFileView* result = nullptr;
    AcquireSRWLockExclusive(&g_mapLock);
    if (auto [it, wasInserted] = g_fileIdViews->try_emplace(key, MappedFileView{ static_cast<const uint8_t*>(viewBase), fileSize }); true) {
        inserted = wasInserted;
        if (inserted) {
            ++g_mappedFileCount;
            g_totalMappedBytes += fileSize;
            mappedCount = g_mappedFileCount;
        }
        result = &it->second;
        (*g_handleViewMap)[hFile] = result;
    }
    ReleaseSRWLockExclusive(&g_mapLock);

    if (!inserted) {
        UnmapViewOfFile(viewBase);
    } else if (mappedCount <= 16u) {
        log::Info("CasBundleCacheFix: mapped read-only archive view #%u (%.1f MiB).",
                  mappedCount,
                  static_cast<double>(fileSize) / (1024.0 * 1024.0));
    }
    return result;
}

void PrefetchHandleRange(HANDLE hFile, uint64_t offset, uint64_t length) noexcept {
    const FnPrefetchVirtualMemory prefetchFn = g_prefetchVirtualMemory.load(std::memory_order_acquire);
    if (prefetchFn == nullptr || length < kMinPrefetchBytes) {
        return;
    }
    const MappedFileView* const view = GetOrCreateMappedView(hFile);
    if (view == nullptr || view->base == nullptr || offset >= view->size) {
        return;
    }
    const uint64_t avail   = view->size - offset;
    const uint64_t prefLen = std::min(std::min(length, avail), kMaxPrefetchBytes);
    if (prefLen == 0ULL) {
        return;
    }
    WIN32_MEMORY_RANGE_ENTRY entry{};
    entry.VirtualAddress = const_cast<uint8_t*>(view->base + offset);
    entry.NumberOfBytes  = static_cast<SIZE_T>(prefLen);
    (void)prefetchFn(GetCurrentProcess(), 1u, &entry, 0u);
}

void PrefetchCasBundleBuffer(void* casBuf) noexcept {
    const FnPrefetchVirtualMemory prefetchFn = g_prefetchVirtualMemory.load(std::memory_order_acquire);
    if (prefetchFn == nullptr || casBuf == nullptr) {
        return;
    }
    uintptr_t segBeginRaw = 0;
    uintptr_t segEndRaw   = 0;
    const auto bufBase = reinterpret_cast<uintptr_t>(casBuf);
    if (!ru::seh::SafeReadPtr(bufBase + kOffBufSegBegin, segBeginRaw) ||
        !ru::seh::SafeReadPtr(bufBase + kOffBufSegEnd, segEndRaw) ||
        segBeginRaw == 0 || segEndRaw <= segBeginRaw) {
        return;
    }

    const auto* segBegin = reinterpret_cast<const CasSegment*>(segBeginRaw);
    const auto* segEnd   = reinterpret_cast<const CasSegment*>(segEndRaw);
    const size_t segCount = static_cast<size_t>(segEnd - segBegin);

    WIN32_MEMORY_RANGE_ENTRY ranges[kMaxBatchPrefetchRanges]{};
    ULONG    rangeCount = 0u;
    uint64_t totalBytes = 0ULL;

    for (size_t i = 0; i < segCount && rangeCount < kMaxBatchPrefetchRanges && totalBytes < kMaxPrefetchBytes; ++i) {
        const CasSegment& seg = segBegin[i];
        if (seg.type != 1u || seg.size < kMinPrefetchBytes) {
            continue;
        }
        const MappedFileView* const view = GetOrCreateMappedView(seg.hFile);
        if (view == nullptr || view->base == nullptr || seg.base >= view->size) {
            continue;
        }
        const uint64_t avail  = view->size - seg.base;
        const uint64_t budget = kMaxPrefetchBytes - totalBytes;
        const uint64_t len    = std::min(std::min(seg.size, avail), budget);
        if (len == 0ULL) {
            continue;
        }
        ranges[rangeCount].VirtualAddress = const_cast<uint8_t*>(view->base + seg.base);
        ranges[rangeCount].NumberOfBytes  = static_cast<SIZE_T>(len);
        ++rangeCount;
        totalBytes += len;
    }

    if (rangeCount > 0u) {
        (void)prefetchFn(GetCurrentProcess(), rangeCount, ranges, 0u);
    }
}

// Reads from a cached read-only file mapping when eligible, falling back to
// explicit-offset ReadFile on unmapped files or STATUS_IN_PAGE_ERROR.
// On a synchronous handle, starting a read at or past EOF returns FALSE with
// ERROR_HANDLE_EOF (unlike lpOverlapped == NULL, which returns TRUE and 0 bytes).
uint32_t ReadWin32HandleAtOffset(HANDLE hFile, uint64_t filePos, uint8_t* dst, uint64_t count, uint64_t& outBytesRead) noexcept {
    outBytesRead = 0ULL;
    if (count == 0ULL) {
        return 0u;
    }
    if (dst != nullptr) {
        const MappedFileView* const view = GetOrCreateMappedView(hFile);
        if (view != nullptr && view->base != nullptr) {
            if (filePos >= view->size) {
                outBytesRead = 0ULL;
                return 0u;
            }
            const uint64_t avail  = view->size - filePos;
            const uint64_t toCopy = (count < avail) ? count : avail;
            if (toCopy <= static_cast<uint64_t>(SIZE_MAX) &&
                SafeCopyFromMappedView(dst, view->base + filePos, static_cast<size_t>(toCopy))) {
                outBytesRead = toCopy;
                return 0u;
            }
        }
    }
    while (outBytesRead < count) {
        const uint64_t rem   = count - outBytesRead;
        const DWORD    chunk = (rem > 0x40000000ULL) ? 0x40000000UL : static_cast<DWORD>(rem);
        OVERLAPPED     ov{};
        ov.Offset            = static_cast<DWORD>(filePos & 0xFFFFFFFFULL);
        ov.OffsetHigh        = static_cast<DWORD>(filePos >> 32u);
        DWORD bytesRead      = 0u;
        BOOL  ok             = ReadFile(hFile, dst ? (dst + outBytesRead) : nullptr, chunk, &bytesRead, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                ok = GetOverlappedResult(hFile, &ov, &bytesRead, TRUE);
                if (!ok) {
                    err = GetLastError();
                }
            }
            if (!ok) {
                if (err == ERROR_HANDLE_EOF) {
                    break;
                }
                return (err != 0u) ? static_cast<uint32_t>(err) : static_cast<uint32_t>(ERROR_READ_FAULT);
            }
        }
        if (bytesRead == 0u) {
            break;
        }
        outBytesRead += bytesRead;
        filePos += bytesRead;
    }
    return 0u;
}

bool IsReadOnlySeekableNativeFile(const void* self, HANDLE& outHandle, int64_t& outRem, int64_t& outSize) noexcept {
    if (!self) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(self);
    uint32_t mode   = 0u;
    if (!ru::seh::SafeReadU32(base + kOffStreamAccessMode, mode) || (mode & 0x7u) != 0x5u) {
        return false;
    }
    uintptr_t hRaw = 0;
    if (!ru::seh::SafeReadPtr(base + kOffNativeFileHandle, hRaw)) {
        return false;
    }
    const auto hFile = reinterpret_cast<HANDLE>(hRaw);
    if (hFile == nullptr || hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    uint64_t remU  = 0ULL;
    uint64_t sizeU = 0ULL;
    if (!ru::seh::SafeReadU64(base + kOffNativeFileRem, remU) || !ru::seh::SafeReadU64(base + kOffNativeFileSize, sizeU)) {
        return false;
    }
    const auto rem  = static_cast<int64_t>(remU);
    const auto size = static_cast<int64_t>(sizeU);
    if (size < 0 || rem < 0 || rem > size) {
        return false;
    }
    outHandle = hFile;
    outRem    = rem;
    outSize   = size;
    return true;
}

bool ResolveRootNativeFileSubStream(
    const void* subSelf,
    void*&      outOuterInner,
    HANDLE&     outHandle,
    uint64_t&   outBaseOffset,
    uint64_t&   outSubSize) noexcept {
    if (!subSelf) {
        return false;
    }
    uintptr_t cur          = reinterpret_cast<uintptr_t>(subSelf);
    uint64_t  accumOffset  = 0ULL;
    void*     outerInner   = nullptr;
    uint64_t  outerSubSize = 0ULL;
    uint32_t  depth        = 0u;

    while (depth < kMaxSubStreamNesting) {
        uintptr_t vt = 0;
        if (!ru::seh::SafeReadPtr(cur, vt) || vt != kAddrSubStreamVtable) {
            break;
        }
        uintptr_t inner = 0;
        uint64_t  off   = 0ULL;
        uint64_t  len   = 0ULL;
        if (!ru::seh::SafeReadPtr(cur + kOffSubStreamInner, inner) ||
            !ru::seh::SafeReadU64(cur + kOffSubStreamOffset, off) ||
            !ru::seh::SafeReadU64(cur + kOffSubStreamSize, len)) {
            return false;
        }
        if (inner == 0 || static_cast<int64_t>(off) < 0 || off > (UINT64_MAX - accumOffset)) {
            return false;
        }
        if (depth == 0u) {
            if (static_cast<int64_t>(len) < 0) {
                return false;
            }
            outerInner   = reinterpret_cast<void*>(inner);
            outerSubSize = len;
        }
        accumOffset += off;
        cur = inner;
        ++depth;
    }

    if (depth == 0u || cur == 0) {
        return false;
    }
    uintptr_t rootVt = 0;
    if (!ru::seh::SafeReadPtr(cur, rootVt) || rootVt != kAddrNativeFileVtable) {
        return false;
    }
    HANDLE  hFile    = nullptr;
    int64_t rem      = 0;
    int64_t fileSize = 0;
    if (!IsReadOnlySeekableNativeFile(reinterpret_cast<const void*>(cur), hFile, rem, fileSize)) {
        return false;
    }
    if (accumOffset > static_cast<uint64_t>(fileSize)) {
        return false;
    }
    outOuterInner = outerInner;
    outHandle     = hFile;
    outBaseOffset = accumOffset;
    outSubSize    = outerSubSize;
    return true;
}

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
                    it->second.logicalPos.store(0ULL, std::memory_order_relaxed);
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
        } else {
            PrefetchCasBundleBuffer(pinned);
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

bool RegisterOrEraseFileSubStream(void* subSelf) {
    void* staleCasBuf = nullptr;
    if (subSelf && g_subStreamCount.load(std::memory_order_acquire) != 0u) {
        AcquireSRWLockExclusive(&g_subStreamLock);
        if (const auto it = g_subStreams->find(subSelf); it != g_subStreams->end()) {
            staleCasBuf = it->second.buf;
            g_subStreams->erase(it);
            g_subStreamCount.store(g_subStreams->size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_subStreamLock);
    }

    void*      outerInner = nullptr;
    HANDLE     hFile      = nullptr;
    uint64_t   baseOffset = 0ULL;
    uint64_t   subSize    = 0ULL;
    const bool tracked    = ResolveRootNativeFileSubStream(subSelf, outerInner, hFile, baseOffset, subSize);
    if (tracked) {
        AcquireSRWLockExclusive(&g_fileSubStreamLock);
        auto [it, inserted] = g_fileSubStreams->try_emplace(subSelf, outerInner, hFile, baseOffset, subSize);
        if (!inserted) {
            it->second.outerInner = outerInner;
            it->second.hFile      = hFile;
            it->second.baseOffset = baseOffset;
            it->second.subSize    = subSize;
            it->second.pos.store(0ULL, std::memory_order_relaxed);
        }
        g_fileSubStreamCount.store(g_fileSubStreams->size(), std::memory_order_release);
        ReleaseSRWLockExclusive(&g_fileSubStreamLock);
    } else if (subSelf && g_fileSubStreamCount.load(std::memory_order_acquire) != 0u) {
        AcquireSRWLockExclusive(&g_fileSubStreamLock);
        if (const auto it = g_fileSubStreams->find(subSelf); it != g_fileSubStreams->end()) {
            g_fileSubStreams->erase(it);
            g_fileSubStreamCount.store(g_fileSubStreams->size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_fileSubStreamLock);
    }

    if (staleCasBuf) {
        ReleaseCasBundleBuffer(staleCasBuf);
    }
    if (tracked) {
        PrefetchHandleRange(hFile, baseOffset, subSize);
    }
    return tracked;
}

int64_t __fastcall hkNativeFileSetPos(void* self, int64_t pos);

void* __fastcall hkSubStreamCtor1(void* self, void* inner, uint64_t offset, uint64_t size) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    void* const   prevSuppressedObj = tl_suppressedNativeObj;
    const int64_t prevSuppressedPos = tl_suppressedNativePos;
    tl_suppressedNativeObj          = nullptr;
    tl_suppressedNativePos          = 0;
    ++tl_inSubStreamCtorDepth;

    void* const ret = g_subStreamCtor1Hook->call<void*>(self, inner, offset, size);

    --tl_inSubStreamCtorDepth;
    void* const   suppressedObj = tl_suppressedNativeObj;
    const int64_t suppressedPos = tl_suppressedNativePos;
    tl_suppressedNativeObj      = prevSuppressedObj;
    tl_suppressedNativePos      = prevSuppressedPos;

    const bool tracked = (ret != nullptr) ? RegisterOrEraseFileSubStream(ret) : false;
    if (!tracked && suppressedObj != nullptr) {
        if (tl_inSubStreamCtorDepth == 0u) {
            (void)hkNativeFileSetPos(suppressedObj, suppressedPos);
        } else {
            tl_suppressedNativeObj = suppressedObj;
            tl_suppressedNativePos = suppressedPos;
        }
    }
    return ret;
}

void* __fastcall hkSubStreamCtor2(void* self, void* inner, uint64_t offset, uint64_t size, uint8_t ownsInner) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    void* const   prevSuppressedObj = tl_suppressedNativeObj;
    const int64_t prevSuppressedPos = tl_suppressedNativePos;
    tl_suppressedNativeObj          = nullptr;
    tl_suppressedNativePos          = 0;
    ++tl_inSubStreamCtorDepth;

    void* const ret = g_subStreamCtor2Hook->call<void*>(self, inner, offset, size, ownsInner);

    --tl_inSubStreamCtorDepth;
    void* const   suppressedObj = tl_suppressedNativeObj;
    const int64_t suppressedPos = tl_suppressedNativePos;
    tl_suppressedNativeObj      = prevSuppressedObj;
    tl_suppressedNativePos      = prevSuppressedPos;

    const bool tracked = (ret != nullptr) ? RegisterOrEraseFileSubStream(ret) : false;
    if (!tracked && suppressedObj != nullptr) {
        if (tl_inSubStreamCtorDepth == 0u) {
            (void)hkNativeFileSetPos(suppressedObj, suppressedPos);
        } else {
            tl_suppressedNativeObj = suppressedObj;
            tl_suppressedNativePos = suppressedPos;
        }
    }
    return ret;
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
    if (subSelf && g_fileSubStreamCount.load(std::memory_order_acquire) != 0u) {
        AcquireSRWLockExclusive(&g_fileSubStreamLock);
        if (const auto it = g_fileSubStreams->find(subSelf); it != g_fileSubStreams->end()) {
            g_fileSubStreams->erase(it);
            g_fileSubStreamCount.store(g_fileSubStreams->size(), std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_fileSubStreamLock);
    }

    void* const ret = g_subStreamDtorHook->call<void*>(subSelf, flags);
    if (bufToRelease) {
        ReleaseCasBundleBuffer(bufToRelease);
    }
    return ret;
}

int32_t ReadOrSkipCasBuffer(
    void*     buf,
    uint32_t& segIdx,
    uint64_t& segOff,
    uint8_t*  dst,
    uint64_t  remaining,
    uint64_t* outAdvanced = nullptr) noexcept {
    if (outAdvanced) {
        *outAdvanced = 0ULL;
    }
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
                const uint64_t toRead = (remaining < avail) ? remaining : avail;
                uint64_t       got    = 0ULL;
                const uint32_t err    = ReadWin32HandleAtOffset(seg.hFile, seg.base + segOff, dst, toRead, got);
                if (err != 0u || got != toRead) {
                    segOff += got;
                    if (outAdvanced) {
                        *outAdvanced += got;
                    }
                    return -1;
                }
                dst += got;
            }
        }

        if (avail >= remaining) {
            segOff += remaining;
            if (outAdvanced) {
                *outAdvanced += remaining;
            }
            return 0;
        }
        ++segIdx;
        segOff = 0ULL;
        if (outAdvanced) {
            *outAdvanced += avail;
        }
        remaining -= avail;
    }
    return 0;
}

bool LookupCasSubStream(void* subSelf, void*& outBuf, uint32_t& outSegIdx, uint64_t& outSegOff, uint64_t& outLogicalPos) {
    outBuf        = nullptr;
    outSegIdx     = 0u;
    outSegOff     = 0ULL;
    outLogicalPos = 0ULL;
    if (!subSelf || g_subStreamCount.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    uintptr_t curInner = 0;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(subSelf) + kOffSubStreamInner, curInner)) {
        return false;
    }
    bool found = false;
    AcquireSRWLockShared(&g_subStreamLock);
    if (const auto it = g_subStreams->find(subSelf);
        it != g_subStreams->end() && curInner == reinterpret_cast<uintptr_t>(it->second.buf)) {
        outBuf        = it->second.buf;
        outSegIdx     = it->second.segIdx.load(std::memory_order_relaxed);
        outSegOff     = it->second.segOff.load(std::memory_order_relaxed);
        outLogicalPos = it->second.logicalPos.load(std::memory_order_relaxed);
        found         = true;
    }
    ReleaseSRWLockShared(&g_subStreamLock);
    return found;
}

bool LookupFileSubStream(void* subSelf, void*& outOuterInner, HANDLE& outHandle, uint64_t& outBaseOffset, uint64_t& outSubSize, uint64_t& outPos) {
    outOuterInner = nullptr;
    outHandle     = nullptr;
    outBaseOffset = 0ULL;
    outSubSize    = 0ULL;
    outPos        = 0ULL;
    if (!subSelf || g_fileSubStreamCount.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    uintptr_t curInner = 0;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(subSelf) + kOffSubStreamInner, curInner)) {
        return false;
    }
    bool found = false;
    AcquireSRWLockShared(&g_fileSubStreamLock);
    if (const auto it = g_fileSubStreams->find(subSelf);
        it != g_fileSubStreams->end() && curInner == reinterpret_cast<uintptr_t>(it->second.outerInner)) {
        outOuterInner = it->second.outerInner;
        outHandle     = it->second.hFile;
        outBaseOffset = it->second.baseOffset;
        outSubSize    = it->second.subSize;
        outPos        = it->second.pos.load(std::memory_order_relaxed);
        found         = true;
    }
    ReleaseSRWLockShared(&g_fileSubStreamLock);
    return found;
}

int32_t __fastcall hkSubStreamRead(void* subSelf, void* dst, uint64_t count) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);

    void*    casBuf        = nullptr;
    uint32_t segIdx        = 0u;
    uint64_t segOff        = 0ULL;
    uint64_t origLogical   = 0ULL;
    if (LookupCasSubStream(subSelf, casBuf, segIdx, segOff, origLogical)) {
        uint64_t      advanced = 0ULL;
        const int32_t res      = ReadOrSkipCasBuffer(casBuf, segIdx, segOff, static_cast<uint8_t*>(dst), count, &advanced);
        if (advanced != 0ULL) {
            AcquireSRWLockShared(&g_subStreamLock);
            if (const auto it = g_subStreams->find(subSelf);
                it != g_subStreams->end() && it->second.buf == casBuf &&
                it->second.logicalPos.load(std::memory_order_relaxed) == origLogical) {
                it->second.segIdx.store(segIdx, std::memory_order_relaxed);
                it->second.segOff.store(segOff, std::memory_order_relaxed);
                it->second.logicalPos.store(origLogical + advanced, std::memory_order_relaxed);
            }
            ReleaseSRWLockShared(&g_subStreamLock);
        }
        return res;
    }

    void*    outerInner = nullptr;
    HANDLE   hFile      = nullptr;
    uint64_t baseOffset = 0ULL;
    uint64_t subSize    = 0ULL;
    uint64_t pos        = 0ULL;
    if (LookupFileSubStream(subSelf, outerInner, hFile, baseOffset, subSize, pos)) {
        if (count == 0ULL || pos >= subSize) {
            return 0;
        }
        const uint64_t avail  = subSize - pos;
        const uint64_t toRead = (count > avail) ? avail : count;
        uint64_t       got    = 0ULL;
        const uint32_t err    = ReadWin32HandleAtOffset(hFile, baseOffset + pos, static_cast<uint8_t*>(dst), toRead, got);
        if (got > 0ULL) {
            const uint64_t nextPos = (pos + got <= subSize) ? (pos + got) : subSize;
            AcquireSRWLockShared(&g_fileSubStreamLock);
            if (const auto it = g_fileSubStreams->find(subSelf);
                it != g_fileSubStreams->end() &&
                it->second.outerInner == outerInner &&
                it->second.hFile == hFile &&
                it->second.baseOffset == baseOffset) {
                it->second.pos.store(nextPos, std::memory_order_relaxed);
            }
            ReleaseSRWLockShared(&g_fileSubStreamLock);
        }
        return static_cast<int32_t>(err);
    }

    if (const FnSubStreamRead orig = g_origSubStreamRead.load(std::memory_order_acquire)) {
        return orig(subSelf, dst, count);
    }
    return -1;
}

int64_t __fastcall hkSubStreamGetRem(void* subSelf) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);

    void*    casBuf     = nullptr;
    uint32_t segIdx     = 0u;
    uint64_t segOff     = 0ULL;
    uint64_t logicalPos = 0ULL;
    if (LookupCasSubStream(subSelf, casBuf, segIdx, segOff, logicalPos)) {
        uint64_t subSize = 0ULL;
        if (ru::seh::SafeReadU64(reinterpret_cast<uintptr_t>(subSelf) + kOffSubStreamSize, subSize)) {
            return static_cast<int64_t>((subSize > logicalPos) ? (subSize - logicalPos) : 0ULL);
        }
        return 0;
    }

    void*    outerInner = nullptr;
    HANDLE   hFile      = nullptr;
    uint64_t baseOffset = 0ULL;
    uint64_t subSize    = 0ULL;
    uint64_t pos        = 0ULL;
    if (LookupFileSubStream(subSelf, outerInner, hFile, baseOffset, subSize, pos)) {
        return static_cast<int64_t>((subSize > pos) ? (subSize - pos) : 0ULL);
    }

    if (const FnSubStreamGetRem orig = g_origSubStreamGetRem.load(std::memory_order_acquire)) {
        return orig(subSelf);
    }
    return 0;
}

void __fastcall hkSubStreamSkip(void* subSelf, int64_t delta) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);

    if (subSelf && g_subStreamCount.load(std::memory_order_acquire) != 0u) {
        uintptr_t curInner = 0;
        if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(subSelf) + kOffSubStreamInner, curInner)) {
            AcquireSRWLockShared(&g_subStreamLock);
            if (const auto it = g_subStreams->find(subSelf);
                it != g_subStreams->end() && curInner == reinterpret_cast<uintptr_t>(it->second.buf)) {
                if (delta > 0) {
                    uint32_t segIdx   = it->second.segIdx.load(std::memory_order_relaxed);
                    uint64_t segOff   = it->second.segOff.load(std::memory_order_relaxed);
                    uint64_t advanced = 0ULL;
                    // Skip performs pure in-memory cursor arithmetic (no ReadFile I/O).
                    (void)ReadOrSkipCasBuffer(it->second.buf, segIdx, segOff, nullptr, static_cast<uint64_t>(delta), &advanced);
                    it->second.segIdx.store(segIdx, std::memory_order_relaxed);
                    it->second.segOff.store(segOff, std::memory_order_relaxed);
                    it->second.logicalPos.store(it->second.logicalPos.load(std::memory_order_relaxed) + advanced, std::memory_order_relaxed);
                } else if (delta < 0) {
                    const uint64_t curPos = it->second.logicalPos.load(std::memory_order_relaxed);
                    const uint64_t target = ClampAddSigned(curPos, delta, UINT64_MAX);
                    uint32_t       segIdx = 0u;
                    uint64_t       segOff = 0ULL;
                    uint64_t       adv    = 0ULL;
                    (void)ReadOrSkipCasBuffer(it->second.buf, segIdx, segOff, nullptr, target, &adv);
                    it->second.segIdx.store(segIdx, std::memory_order_relaxed);
                    it->second.segOff.store(segOff, std::memory_order_relaxed);
                    it->second.logicalPos.store(adv, std::memory_order_relaxed);
                }
                ReleaseSRWLockShared(&g_subStreamLock);
                return;
            }
            ReleaseSRWLockShared(&g_subStreamLock);
        }
    }

    if (subSelf && g_fileSubStreamCount.load(std::memory_order_acquire) != 0u) {
        uintptr_t curInner = 0;
        if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(subSelf) + kOffSubStreamInner, curInner)) {
            AcquireSRWLockShared(&g_fileSubStreamLock);
            if (const auto it = g_fileSubStreams->find(subSelf);
                it != g_fileSubStreams->end() && curInner == reinterpret_cast<uintptr_t>(it->second.outerInner)) {
                const uint64_t curPos = it->second.pos.load(std::memory_order_relaxed);
                const uint64_t newPos = ClampAddSigned(curPos, delta, it->second.subSize);
                it->second.pos.store(newPos, std::memory_order_relaxed);
                ReleaseSRWLockShared(&g_fileSubStreamLock);
                return;
            }
            ReleaseSRWLockShared(&g_fileSubStreamLock);
        }
    }

    if (const FnSubStreamSkip orig = g_origSubStreamSkip.load(std::memory_order_acquire)) {
        orig(subSelf, delta);
    }
}

void __fastcall hkSubStreamSetPos(void* subSelf, uint64_t newPos) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);

    if (subSelf && g_subStreamCount.load(std::memory_order_acquire) != 0u) {
        uintptr_t curInner = 0;
        if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(subSelf) + kOffSubStreamInner, curInner)) {
            AcquireSRWLockShared(&g_subStreamLock);
            if (const auto it = g_subStreams->find(subSelf);
                it != g_subStreams->end() && curInner == reinterpret_cast<uintptr_t>(it->second.buf)) {
                uint32_t segIdx = 0u;
                uint64_t segOff = 0ULL;
                uint64_t adv    = 0ULL;
                (void)ReadOrSkipCasBuffer(it->second.buf, segIdx, segOff, nullptr, newPos, &adv);
                it->second.segIdx.store(segIdx, std::memory_order_relaxed);
                it->second.segOff.store(segOff, std::memory_order_relaxed);
                it->second.logicalPos.store(adv, std::memory_order_relaxed);
                ReleaseSRWLockShared(&g_subStreamLock);
                return;
            }
            ReleaseSRWLockShared(&g_subStreamLock);
        }
    }

    if (subSelf && g_fileSubStreamCount.load(std::memory_order_acquire) != 0u) {
        uintptr_t curInner = 0;
        if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(subSelf) + kOffSubStreamInner, curInner)) {
            AcquireSRWLockShared(&g_fileSubStreamLock);
            if (const auto it = g_fileSubStreams->find(subSelf);
                it != g_fileSubStreams->end() && curInner == reinterpret_cast<uintptr_t>(it->second.outerInner)) {
                const uint64_t clamped = (newPos > it->second.subSize) ? it->second.subSize : newPos;
                it->second.pos.store(clamped, std::memory_order_relaxed);
                ReleaseSRWLockShared(&g_fileSubStreamLock);
                return;
            }
            ReleaseSRWLockShared(&g_fileSubStreamLock);
        }
    }

    if (const FnSubStreamSetPos orig = g_origSubStreamSetPos.load(std::memory_order_acquire)) {
        orig(subSelf, newPos);
    }
}

int64_t __fastcall hkSubStreamGetPos(void* subSelf) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);

    void*    casBuf     = nullptr;
    uint32_t segIdx     = 0u;
    uint64_t segOff     = 0ULL;
    uint64_t logicalPos = 0ULL;
    if (LookupCasSubStream(subSelf, casBuf, segIdx, segOff, logicalPos)) {
        return static_cast<int64_t>(logicalPos);
    }

    void*    outerInner = nullptr;
    HANDLE   hFile      = nullptr;
    uint64_t baseOffset = 0ULL;
    uint64_t subSize    = 0ULL;
    uint64_t pos        = 0ULL;
    if (LookupFileSubStream(subSelf, outerInner, hFile, baseOffset, subSize, pos)) {
        return static_cast<int64_t>(pos);
    }

    if (const FnSubStreamGetPos orig = g_origSubStreamGetPos.load(std::memory_order_acquire)) {
        return orig(subSelf);
    }
    return 0;
}

void* __fastcall hkNativeFileDtor(void* self, uint32_t deleteFlags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    if (self != nullptr) {
        uintptr_t hRaw = 0;
        if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(self) + kOffNativeFileHandle, hRaw)) {
            const auto hFile = reinterpret_cast<HANDLE>(hRaw);
            if (hFile != nullptr && hFile != INVALID_HANDLE_VALUE) {
                AcquireSRWLockExclusive(&g_mapLock);
                g_handleViewMap->erase(hFile);
                ReleaseSRWLockExclusive(&g_mapLock);
            }
        }
    }

    if (const FnNativeFileDtor orig = g_origNativeFileDtor.load(std::memory_order_acquire)) {
        return orig(self, deleteFlags);
    }
    return self;
}

uint32_t __fastcall hkNativeFileRead(void* self, void* dst, uint64_t count) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    HANDLE  hFile = nullptr;
    int64_t rem   = 0;
    int64_t size  = 0;
    if (IsReadOnlySeekableNativeFile(self, hFile, rem, size)) {
        if (count == 0ULL) {
            return 0u;
        }
        const uint64_t filePos   = static_cast<uint64_t>(size - rem);
        uint64_t       bytesRead = 0ULL;
        const uint32_t err       = ReadWin32HandleAtOffset(hFile, filePos, static_cast<uint8_t*>(dst), count, bytesRead);
        if (err == 0u) {
            const int64_t newRem = (bytesRead >= static_cast<uint64_t>(rem)) ? 0LL : (rem - static_cast<int64_t>(bytesRead));
            *reinterpret_cast<int64_t*>(reinterpret_cast<uint8_t*>(self) + kOffNativeFileRem) = newRem;
        }
        return err;
    }

    if (const FnNativeFileRead orig = g_origNativeFileRead.load(std::memory_order_acquire)) {
        return orig(self, dst, count);
    }
    return ERROR_READ_FAULT;
}

void __fastcall hkNativeFileSkip(void* self, int64_t delta) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    HANDLE  hFile = nullptr;
    int64_t rem   = 0;
    int64_t size  = 0;
    if (IsReadOnlySeekableNativeFile(self, hFile, rem, size)) {
        const uint64_t curPos = static_cast<uint64_t>(size - rem);
        const uint64_t newPos = ClampAddSigned(curPos, delta, static_cast<uint64_t>(size));
        *reinterpret_cast<int64_t*>(reinterpret_cast<uint8_t*>(self) + kOffNativeFileRem) = size - static_cast<int64_t>(newPos);
        return;
    }

    if (const FnNativeFileSkip orig = g_origNativeFileSkip.load(std::memory_order_acquire)) {
        orig(self, delta);
    }
}

int64_t __fastcall hkNativeFileSetPos(void* self, int64_t pos) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    HANDLE  hFile = nullptr;
    int64_t rem   = 0;
    int64_t size  = 0;
    if (IsReadOnlySeekableNativeFile(self, hFile, rem, size) && pos >= 0 && pos <= size) {
        if (tl_inSubStreamCtorDepth > 0u) {
            tl_suppressedNativeObj = self;
            tl_suppressedNativePos = pos;
            return size - pos;
        }
        *reinterpret_cast<int64_t*>(reinterpret_cast<uint8_t*>(self) + kOffNativeFileRem) = size - pos;
        return size - pos;
    }

    if (const FnNativeFileSetPos orig = g_origNativeFileSetPos.load(std::memory_order_acquire)) {
        return orig(self, pos);
    }
    return 0;
}

int64_t __fastcall hkNativeFileGetPos(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCasCalls);
    HANDLE  hFile = nullptr;
    int64_t rem   = 0;
    int64_t size  = 0;
    if (IsReadOnlySeekableNativeFile(self, hFile, rem, size)) {
        return size - rem;
    }

    if (const FnNativeFileGetPos orig = g_origNativeFileGetPos.load(std::memory_order_acquire)) {
        return orig(self);
    }
    return 0;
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
    static constexpr uint8_t kSigSubStreamCtor[16] = {
        0x48, 0x89, 0x4C, 0x24, 0x08, 0x41, 0x56, 0x48,
        0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20,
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

    uintptr_t vtSubRead   = 0;
    uintptr_t vtSubGetRem = 0;
    uintptr_t vtSubSkip   = 0;
    uintptr_t vtSubSetPos = 0;
    uintptr_t vtSubGetPos = 0;
    if (!ru::seh::SafeReadPtr(kAddrSubStreamVtReadSlot, vtSubRead) || vtSubRead != kExpectedSubStreamRead ||
        !ru::seh::SafeReadPtr(kAddrSubStreamVtGetRemSlot, vtSubGetRem) || vtSubGetRem != kExpectedSubStreamGetRem ||
        !ru::seh::SafeReadPtr(kAddrSubStreamVtSkipSlot, vtSubSkip) || vtSubSkip != kExpectedSubStreamSkip ||
        !ru::seh::SafeReadPtr(kAddrSubStreamVtSetPosSlot, vtSubSetPos) || vtSubSetPos != kExpectedSubStreamSetPos ||
        !ru::seh::SafeReadPtr(kAddrSubStreamVtGetPosSlot, vtSubGetPos) || vtSubGetPos != kExpectedSubStreamGetPos) {
        log::Warn("CasBundleCacheFix: SubStream vtable mismatch (read=0x%llX, rem=0x%llX, skip=0x%llX, set=0x%llX, get=0x%llX); hooks not installed.",
                  static_cast<unsigned long long>(vtSubRead),
                  static_cast<unsigned long long>(vtSubGetRem),
                  static_cast<unsigned long long>(vtSubSkip),
                  static_cast<unsigned long long>(vtSubSetPos),
                  static_cast<unsigned long long>(vtSubGetPos));
        return;
    }

    uintptr_t vtNatDtor   = 0;
    uintptr_t vtNatRead   = 0;
    uintptr_t vtNatSkip   = 0;
    uintptr_t vtNatSetPos = 0;
    uintptr_t vtNatGetPos = 0;
    if (!ru::seh::SafeReadPtr(kAddrNativeFileVtDtorSlot, vtNatDtor) || vtNatDtor != kExpectedNativeFileDtor ||
        !ru::seh::SafeReadPtr(kAddrNativeFileVtReadSlot, vtNatRead) || vtNatRead != kExpectedNativeFileRead ||
        !ru::seh::SafeReadPtr(kAddrNativeFileVtSkipSlot, vtNatSkip) || vtNatSkip != kExpectedNativeFileSkip ||
        !ru::seh::SafeReadPtr(kAddrNativeFileVtSetPosSlot, vtNatSetPos) || vtNatSetPos != kExpectedNativeFileSetPos ||
        !ru::seh::SafeReadPtr(kAddrNativeFileVtGetPosSlot, vtNatGetPos) || vtNatGetPos != kExpectedNativeFileGetPos) {
        log::Warn("CasBundleCacheFix: NativeFile vtable mismatch (dtor=0x%llX, read=0x%llX, skip=0x%llX, set=0x%llX, get=0x%llX); hooks not installed.",
                  static_cast<unsigned long long>(vtNatDtor),
                  static_cast<unsigned long long>(vtNatRead),
                  static_cast<unsigned long long>(vtNatSkip),
                  static_cast<unsigned long long>(vtNatSetPos),
                  static_cast<unsigned long long>(vtNatGetPos));
        return;
    }

    if (!ru::hooks::VerifyFunctionPdata(kAddrGetOrSynthesize, kAddrGetOrSynthesizeEnd, "CasBundleCache::getOrSynthesizeBundle", true)) {
        return;
    }

    g_bufRefs->reserve(32u);
    g_subStreams->reserve(64u);
    g_fileSubStreams->reserve(128u);
    g_pendingFrames->reserve(16u);
    g_fileIdViews->reserve(32u);
    g_handleViewMap->reserve(64u);

    if (const HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
        g_prefetchVirtualMemory.store(
            reinterpret_cast<FnPrefetchVirtualMemory>(GetProcAddress(k32, "PrefetchVirtualMemory")),
            std::memory_order_release);
    }

    // Pre-populate original function pointers before publishing vtable detours so concurrent
    // streaming threads never observe nullptr in the window between InterlockedExchangePointer and store.
    void* origSubRead   = reinterpret_cast<void*>(kExpectedSubStreamRead);
    void* origSubGetRem = reinterpret_cast<void*>(kExpectedSubStreamGetRem);
    void* origSubSkip   = reinterpret_cast<void*>(kExpectedSubStreamSkip);
    void* origSubSetPos = reinterpret_cast<void*>(kExpectedSubStreamSetPos);
    void* origSubGetPos = reinterpret_cast<void*>(kExpectedSubStreamGetPos);
    void* origNatDtor   = reinterpret_cast<void*>(kExpectedNativeFileDtor);
    void* origNatRead   = reinterpret_cast<void*>(kExpectedNativeFileRead);
    void* origNatSkip   = reinterpret_cast<void*>(kExpectedNativeFileSkip);
    void* origNatSetPos = reinterpret_cast<void*>(kExpectedNativeFileSetPos);
    void* origNatGetPos = reinterpret_cast<void*>(kExpectedNativeFileGetPos);

    g_origSubStreamRead.store(reinterpret_cast<FnSubStreamRead>(origSubRead), std::memory_order_release);
    g_origSubStreamGetRem.store(reinterpret_cast<FnSubStreamGetRem>(origSubGetRem), std::memory_order_release);
    g_origSubStreamSkip.store(reinterpret_cast<FnSubStreamSkip>(origSubSkip), std::memory_order_release);
    g_origSubStreamSetPos.store(reinterpret_cast<FnSubStreamSetPos>(origSubSetPos), std::memory_order_release);
    g_origSubStreamGetPos.store(reinterpret_cast<FnSubStreamGetPos>(origSubGetPos), std::memory_order_release);
    g_origNativeFileDtor.store(reinterpret_cast<FnNativeFileDtor>(origNatDtor), std::memory_order_release);
    g_origNativeFileRead.store(reinterpret_cast<FnNativeFileRead>(origNatRead), std::memory_order_release);
    g_origNativeFileSkip.store(reinterpret_cast<FnNativeFileSkip>(origNatSkip), std::memory_order_release);
    g_origNativeFileSetPos.store(reinterpret_cast<FnNativeFileSetPos>(origNatSetPos), std::memory_order_release);
    g_origNativeFileGetPos.store(reinterpret_cast<FnNativeFileGetPos>(origNatGetPos), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCasCalls, 200);

    const bool ok =
        tx.AddVtablePatch(kAddrSubStreamVtReadSlot, reinterpret_cast<void*>(&hkSubStreamRead), &origSubRead, "SubStream::read") &&
        tx.AddVtablePatch(kAddrSubStreamVtGetRemSlot, reinterpret_cast<void*>(&hkSubStreamGetRem), &origSubGetRem, "SubStream::getRemaining") &&
        tx.AddVtablePatch(kAddrSubStreamVtSkipSlot, reinterpret_cast<void*>(&hkSubStreamSkip), &origSubSkip, "SubStream::skip") &&
        tx.AddVtablePatch(kAddrSubStreamVtSetPosSlot, reinterpret_cast<void*>(&hkSubStreamSetPos), &origSubSetPos, "SubStream::setPosition") &&
        tx.AddVtablePatch(kAddrSubStreamVtGetPosSlot, reinterpret_cast<void*>(&hkSubStreamGetPos), &origSubGetPos, "SubStream::getPosition") &&
        tx.AddVtablePatch(kAddrNativeFileVtDtorSlot, reinterpret_cast<void*>(&hkNativeFileDtor), &origNatDtor, "NativeFile::dtor") &&
        tx.AddVtablePatch(kAddrNativeFileVtReadSlot, reinterpret_cast<void*>(&hkNativeFileRead), &origNatRead, "NativeFile::read") &&
        tx.AddVtablePatch(kAddrNativeFileVtSkipSlot, reinterpret_cast<void*>(&hkNativeFileSkip), &origNatSkip, "NativeFile::skip") &&
        tx.AddVtablePatch(kAddrNativeFileVtSetPosSlot, reinterpret_cast<void*>(&hkNativeFileSetPos), &origNatSetPos, "NativeFile::setPosition") &&
        tx.AddVtablePatch(kAddrNativeFileVtGetPosSlot, reinterpret_cast<void*>(&hkNativeFileGetPos), &origNatGetPos, "NativeFile::getPosition") &&
        tx.AddInlineVerified(g_subStreamCtor1Hook, kAddrSubStreamCtor1, kAddrSubStreamCtor1End, kSigSubStreamCtor, sizeof(kSigSubStreamCtor), reinterpret_cast<void*>(&hkSubStreamCtor1), "SubStream::ctor1", true) &&
        tx.AddInlineVerified(g_subStreamCtor2Hook, kAddrSubStreamCtor2, kAddrSubStreamCtor2End, kSigSubStreamCtor, sizeof(kSigSubStreamCtor), reinterpret_cast<void*>(&hkSubStreamCtor2), "SubStream::ctor2", true) &&
        tx.AddInlineVerified(g_subStreamDtorHook, kAddrSubStreamDtor, kAddrSubStreamDtorEnd, kSigDtor19, sizeof(kSigDtor19), reinterpret_cast<void*>(&hkSubStreamDtor), "SubStream::dtor", true) &&
        tx.AddInlineVerified(g_casBufDtorHook, kAddrCasBundleBufDtor, kAddrCasBundleBufDtorEnd, kSigDtor19, sizeof(kSigDtor19), reinterpret_cast<void*>(&hkCasBundleBufferDtor), "CasBundleBuffer::dtor", true) &&
        tx.AddInlineVerified(g_getPrimaryHook, kAddrGetPrimaryBuf, kAddrGetPrimaryBufEnd, kSigGetBundleBuf, sizeof(kSigGetBundleBuf), reinterpret_cast<void*>(&hkGetPrimaryBundleBuffer), "CasBundleCache::getPrimary", true) &&
        tx.AddInlineVerified(g_getDeltaHook, kAddrGetDeltaBuf, kAddrGetDeltaBufEnd, kSigGetBundleBuf, sizeof(kSigGetBundleBuf), reinterpret_cast<void*>(&hkGetDeltaBundleBuffer), "CasBundleCache::getDelta", true) &&
        tx.AddInlineVerified(g_openFileHook, kAddrBundleFsOpenFile, kAddrBundleFsOpenFileEnd, kSigOpenFile, sizeof(kSigOpenFile), reinterpret_cast<void*>(&hkBundleFsOpenFile), "BundleFileSystem::openFile", true) &&
        tx.AddInlineVerified(g_getFileSizeHook, kAddrBundleFsGetFileSize, kAddrBundleFsGetFileSizeEnd, kSigGetFileSize, sizeof(kSigGetFileSize), reinterpret_cast<void*>(&hkBundleFsGetFileSize), "BundleFileSystem::getFileSize", true);

    if (ok) {
        tx.Commit();
        if (origSubRead != nullptr) {
            g_origSubStreamRead.store(reinterpret_cast<FnSubStreamRead>(origSubRead), std::memory_order_release);
        }
        if (origSubGetRem != nullptr) {
            g_origSubStreamGetRem.store(reinterpret_cast<FnSubStreamGetRem>(origSubGetRem), std::memory_order_release);
        }
        if (origSubSkip != nullptr) {
            g_origSubStreamSkip.store(reinterpret_cast<FnSubStreamSkip>(origSubSkip), std::memory_order_release);
        }
        if (origSubSetPos != nullptr) {
            g_origSubStreamSetPos.store(reinterpret_cast<FnSubStreamSetPos>(origSubSetPos), std::memory_order_release);
        }
        if (origSubGetPos != nullptr) {
            g_origSubStreamGetPos.store(reinterpret_cast<FnSubStreamGetPos>(origSubGetPos), std::memory_order_release);
        }
        if (origNatDtor != nullptr) {
            g_origNativeFileDtor.store(reinterpret_cast<FnNativeFileDtor>(origNatDtor), std::memory_order_release);
        }
        if (origNatRead != nullptr) {
            g_origNativeFileRead.store(reinterpret_cast<FnNativeFileRead>(origNatRead), std::memory_order_release);
        }
        if (origNatSkip != nullptr) {
            g_origNativeFileSkip.store(reinterpret_cast<FnNativeFileSkip>(origNatSkip), std::memory_order_release);
        }
        if (origNatSetPos != nullptr) {
            g_origNativeFileSetPos.store(reinterpret_cast<FnNativeFileSetPos>(origNatSetPos), std::memory_order_release);
        }
        if (origNatGetPos != nullptr) {
            g_origNativeFileGetPos.store(reinterpret_cast<FnNativeFileGetPos>(origNatGetPos), std::memory_order_release);
        }
        log::Info("CasBundleCacheFix: armed (refcounted CAS eviction deferral + isolated SubStream/NativeFile offset I/O + mapped read-only archive views%s).",
                  g_prefetchVirtualMemory.load(std::memory_order_acquire) != nullptr ? " + PrefetchVirtualMemory" : "");
    } else {
        tx.Rollback();
        if (g_activeCasCalls.load(std::memory_order_acquire) == 0u) {
            g_origSubStreamRead.store(nullptr, std::memory_order_release);
            g_origSubStreamGetRem.store(nullptr, std::memory_order_release);
            g_origSubStreamSkip.store(nullptr, std::memory_order_release);
            g_origSubStreamSetPos.store(nullptr, std::memory_order_release);
            g_origSubStreamGetPos.store(nullptr, std::memory_order_release);
            g_origNativeFileDtor.store(nullptr, std::memory_order_release);
            g_origNativeFileRead.store(nullptr, std::memory_order_release);
            g_origNativeFileSkip.store(nullptr, std::memory_order_release);
            g_origNativeFileSetPos.store(nullptr, std::memory_order_release);
            g_origNativeFileGetPos.store(nullptr, std::memory_order_release);
        }
        log::Warn("CasBundleCacheFix: verification or hook install failed; rolled back.");
    }
}

} // namespace ru::frostbite
