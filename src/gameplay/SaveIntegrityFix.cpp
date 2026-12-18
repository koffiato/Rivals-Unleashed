// SPDX-License-Identifier: MIT
#include "gameplay/SaveIntegrityFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <type_traits>
#include <vector>

namespace ru::gameplay {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 Win32MemoryCardManager / VFS / MemoryArena addresses:
// - Win32MemoryCardManager (sizeof = 0x110, vtable 0x1414FB900, MessageListener subobject +0x90):
//   +0x98: EA::Thread::Thread m_saveThread (ThreadDynamicData*)
//   +0xA0: eastl::string m_saveName
//   +0xC0: SaveBuf m_headerBuf  { void* ptr; uint32_t size; }
//   +0xD0: SaveBuf m_bodyBuf    { void* ptr; uint32_t size; }
//   +0xE0: SaveBuf m_profileBuf { void* ptr; uint32_t size; }
//   +0xF0: uint32_t m_saveRequestId
//   +0xF4: uint32_t m_saveErrorCode (0 = OK, 1 = Failed)
//   +0xF8: uint8_t  m_isSaving
constexpr uintptr_t kAddrMemCardDtor               = 0x140664D40ULL;
constexpr uintptr_t kEndMemCardDtor                = 0x140664DD1ULL;
constexpr uintptr_t kAddrMemCardEntryExists        = 0x140665BF0ULL;
constexpr uintptr_t kEndMemCardEntryExists         = 0x140665C83ULL;
constexpr uintptr_t kAddrComputeSaveCrc32          = 0x140665CB0ULL;
constexpr uintptr_t kAddrMemCardReadHeaderAndBody  = 0x140667570ULL;
constexpr uintptr_t kEndMemCardReadHeaderAndBody   = 0x1406676EBULL;
constexpr uintptr_t kAddrMemCardOnMessage          = 0x140667BC0ULL;
constexpr uintptr_t kEndMemCardOnMessage           = 0x140668397ULL;
constexpr uintptr_t kAddrMemCardWriteHeaderAndBody = 0x140668AB0ULL;
constexpr uintptr_t kEndMemCardWriteHeaderAndBody  = 0x140668BF6ULL;
constexpr uintptr_t kAddrMemCardWriteProfileBlob   = 0x140668C00ULL;
constexpr uintptr_t kEndMemCardWriteProfileBlob    = 0x140668CCAULL;
constexpr uintptr_t kAddrMemCardUpdate             = 0x140669380ULL;
constexpr uintptr_t kEndMemCardUpdate              = 0x140669497ULL;

constexpr uintptr_t kAddrGlobalMemoryArena         = 0x141C833B0ULL;
constexpr uintptr_t kAddrMemoryArenaAlloc          = 0x140146020ULL;
constexpr uintptr_t kAddrMemoryArenaFree           = 0x140146AD0ULL;
constexpr uintptr_t kAddrGetVfs                    = 0x14016BB30ULL;
constexpr uintptr_t kAddrVfsResolve                = 0x140184160ULL;
constexpr uintptr_t kAddrStringBuilderDtor         = 0x14013B500ULL;
constexpr uintptr_t kAddrEastlFree                 = 0x140135D00ULL;
constexpr uintptr_t kAddrEaThreadGetStatus         = 0x1401B3130ULL;
constexpr uintptr_t kVtableNativeFileSystem        = 0x1413F8640ULL;

constexpr uint8_t kSigMemCardDtor[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x48, 0x83,
    0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
};
constexpr uint8_t kSigMemCardEntryExists[16] = {
    0x40, 0x53, 0x48, 0x81, 0xEC, 0x30, 0x04, 0x00,
    0x00, 0x48, 0x8B, 0x05, 0x80, 0x35, 0x3B, 0x01,
};
constexpr uint8_t kSigComputeSaveCrc32[16] = {
    0x44, 0x8B, 0xC2, 0x48, 0x8B, 0xD1, 0xB9, 0x78,
    0x56, 0x34, 0x12, 0xE9, 0x90, 0x05, 0x6A, 0x00,
};
constexpr uint8_t kSigMemCardReadHeaderAndBody[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x81, 0xEC, 0x50, 0x04, 0x00, 0x00, 0x48,
};
constexpr uint8_t kSigMemCardOnMessage[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24,
};
constexpr uint8_t kSigMemCardWriteHeaderAndBody[16] = {
    0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xEC,
    0x40, 0x04, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24,
};
constexpr uint8_t kSigMemCardWriteProfileBlob[16] = {
    0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81, 0xEC, 0x40,
    0x02, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24, 0x28,
};
constexpr uint8_t kSigMemCardUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81, 0xEC, 0x90,
    0x00, 0x00, 0x00, 0x48, 0xC7, 0x40, 0x88, 0xFE,
};
constexpr uint8_t kSigMemoryArenaAlloc[16] = {
    0x8B, 0x41, 0x08, 0x4C, 0x8B, 0xD2, 0xFF, 0xC8,
    0x83, 0xF8, 0x0A, 0x77, 0x6A, 0x48, 0x8D, 0x15,
};
constexpr uint8_t kSigMemoryArenaFree[16] = {
    0xF6, 0x41, 0x0C, 0x01, 0x4C, 0x8B, 0xC9, 0x0F,
    0x85, 0x97, 0x00, 0x00, 0x00, 0x48, 0x85, 0xD2,
};
constexpr uint8_t kSigGetVfs[8] = {
    0x48, 0x8B, 0x05, 0xA9, 0xA5, 0x88, 0x01, 0xC3,
};
constexpr uint8_t kSigVfsResolve[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xB0,
};
constexpr uint8_t kSigEaThreadGetStatus[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9,
};

constexpr ptrdiff_t kOffListenerSubobject   = 0x90;
constexpr ptrdiff_t kOffSaveThread          = 0x98;
constexpr ptrdiff_t kOffHeaderBuf           = 0xC0;
constexpr ptrdiff_t kOffBodyBuf             = 0xD0;
constexpr ptrdiff_t kOffProfileBuf          = 0xE0;
constexpr ptrdiff_t kOffSaveErrorCode       = 0xF4;
constexpr ptrdiff_t kOffIsSaving            = 0xF8;

constexpr uint32_t kMsgCategoryMemoryCard   = 0x4DF6DB30u;
constexpr uint32_t kMsgTypeEnumerate        = 0x6F831E99u;
constexpr uint32_t kMsgTypeSave             = 0xD191BB6Fu;
constexpr uint32_t kMsgTypeLoad             = 0xC885A348u;

constexpr uint32_t kSaveCrc32Seed           = 0x12345678u;
constexpr uint32_t kMaxSaveFileBytes        = 64u * 1024u * 1024u;
constexpr DWORD    kSaveThreadJoinTimeoutMs = 5000u;
constexpr size_t   kMaxDrainIterations      = 32u;

struct SaveBuf {
    void*    ptr;
    uint32_t size;
    uint32_t pad;
};
static_assert(sizeof(SaveBuf) == 16);

struct QueuedSaveRequest {
    uint32_t    requestId   = 0;
    std::string slotName;
    void*       headerPtr   = nullptr;
    uint64_t    headerSize  = 0;
    void*       bodyPtr     = nullptr;
    uint64_t    bodySize    = 0;
    void*       profilePtr  = nullptr;
    uint64_t    profileSize = 0;
};

using FnMemCardDtor               = void(__fastcall*)(void* self);
using FnMemCardEntryExists        = bool(__fastcall*)(void* self, const char* slotName);
using FnComputeSaveCrc32          = uint32_t(__fastcall*)(const void* data, uint32_t len);
using FnMemCardReadHeaderAndBody  = bool(__fastcall*)(
    void* self,
    const char* slotName,
    void** outHeaderPtr,
    uint32_t* outHeaderSize,
    void** outBodyPtr,
    uint32_t* outBodySize);
using FnMemCardOnMessage          = void(__fastcall*)(void* listener, const void* msg);
using FnMemCardWriteHeaderAndBody = bool(__fastcall*)(
    void* self,
    const char* slotName,
    const SaveBuf* headerBuf,
    const SaveBuf* bodyBuf);
using FnMemCardWriteProfileBlob   = bool(__fastcall*)(
    void* self,
    const char* slotName,
    const SaveBuf* profileBuf);
using FnMemCardUpdate             = void(__fastcall*)(void* self);

using FnMemoryArenaAlloc          = void*(__fastcall*)(void* arena, size_t size, size_t align);
using FnMemoryArenaFree           = void(__fastcall*)(void* arena, void* ptr);
using FnGetVfs                    = void*(__fastcall*)();
using FnVfsResolve                = void(__fastcall*)(
    void* outResolved,
    void* mountTree,
    const char* path,
    uint32_t mode,
    uint32_t trailingSlash);
using FnStringBuilderDtor         = void(__fastcall*)(void* sb);
using FnEastlFree                 = void(__fastcall*)(void* alloc, void* ptr, size_t bytes);
using FnEaThreadGetStatus         = int(__fastcall*)(void* eaThread, intptr_t* outRetVal);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_dtorHook{};
ru::NoDestruct<SafetyHookInline> g_entryExistsHook{};
ru::NoDestruct<SafetyHookInline> g_readHeaderAndBodyHook{};
ru::NoDestruct<SafetyHookInline> g_onMessageHook{};
ru::NoDestruct<SafetyHookInline> g_writeHeaderAndBodyHook{};
ru::NoDestruct<SafetyHookInline> g_writeProfileBlobHook{};
ru::NoDestruct<SafetyHookInline> g_updateHook{};

SRWLOCK g_queueLock = SRWLOCK_INIT;
SRWLOCK g_ioLock    = SRWLOCK_INIT;
ru::NoDestruct<std::deque<QueuedSaveRequest>> g_pendingSaves{};
static_assert(std::is_trivially_destructible_v<decltype(g_pendingSaves)>);

std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_inDrain{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<size_t>   g_pendingSaveCount{0};
std::atomic<bool>     g_vfsHelpersVerified{false};
std::atomic<bool>     g_arenaHelpersVerified{false};
std::atomic<bool>     g_threadHelpersVerified{false};

struct ScopedHookCall {
    ScopedHookCall() noexcept { g_activeHookCalls.fetch_add(1u, std::memory_order_acq_rel); }
    ~ScopedHookCall() noexcept { g_activeHookCalls.fetch_sub(1u, std::memory_order_acq_rel); }
};

struct ScopedIoWriteLock {
    ScopedIoWriteLock() noexcept { AcquireSRWLockExclusive(&g_ioLock); }
    ~ScopedIoWriteLock() noexcept { ReleaseSRWLockExclusive(&g_ioLock); }
};

constexpr std::array<uint32_t, 256> BuildCrc32Table() noexcept {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(c & 1u));
            c = (c >> 1) ^ (0xEDB88320u & mask);
        }
        table[i] = c;
    }
    return table;
}

constexpr std::array<uint32_t, 256> kCrc32Table = BuildCrc32Table();

// Standard IEEE 802.3 CRC32 (matches zlib::crc32(0x12345678, data, len) at 0x140665CB0 bit-for-bit).
uint32_t ComputeSaveCrc32Local(const void* data, size_t len) noexcept {
    uint32_t crc = kSaveCrc32Seed ^ 0xFFFFFFFFu;
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        crc = kCrc32Table[(crc ^ bytes[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

bool VerifyCrc32Blob(const void* data, size_t totalSize, uint32_t* outStored = nullptr, uint32_t* outCalc = nullptr) noexcept {
    if (!data || totalSize < 4u) {
        if (outStored) *outStored = 0u;
        if (outCalc) *outCalc = 0u;
        return false;
    }
    uint32_t stored = 0u;
    std::memcpy(&stored, data, sizeof(stored));
    const uint32_t calc = ComputeSaveCrc32Local(static_cast<const uint8_t*>(data) + 4u, totalSize - 4u);
    if (outStored) *outStored = stored;
    if (outCalc) *outCalc = calc;
    return stored == calc;
}

void* AllocFrostbiteSaveBuffer(size_t size) noexcept {
    if (!g_arenaHelpersVerified.load(std::memory_order_acquire) || size == 0) {
        return nullptr;
    }
    const auto allocFn = reinterpret_cast<FnMemoryArenaAlloc>(kAddrMemoryArenaAlloc);
    return allocFn(reinterpret_cast<void*>(kAddrGlobalMemoryArena), size, 0x10u);
}

void FreeFrostbiteSaveBuffer(void* ptr) noexcept {
    if (!ptr || !g_arenaHelpersVerified.load(std::memory_order_acquire)) {
        return;
    }
    const auto freeFn = reinterpret_cast<FnMemoryArenaFree>(kAddrMemoryArenaFree);
    freeFn(reinterpret_cast<void*>(kAddrGlobalMemoryArena), ptr);
}

bool IsValidSlotName(const char* slotName) noexcept {
    if (!slotName || slotName[0] == '\0') {
        return false;
    }
    size_t len = 0;
    for (; slotName[len] != '\0'; ++len) {
        const char ch = slotName[len];
        if (ch == '/' || ch == '\\' || ch == ':' || len >= 200u) {
            return false;
        }
    }
    return len > 0;
}

// Resolves a Frostbite VFS path (e.g. "/user/profile/settings/PROFILEOPTIONS") through the live
// VirtualFileSystem mount tree to the exact Win32 UTF-16 path used by NativeFileSystem.
bool ResolveVfsToNativePath(const char* vfsPath, uint32_t openMode, std::wstring& outPath) {
    outPath.clear();
    if (!vfsPath || vfsPath[0] == '\0' || !g_vfsHelpersVerified.load(std::memory_order_acquire)) {
        return false;
    }

    const auto getVfs = reinterpret_cast<FnGetVfs>(kAddrGetVfs);
    void* vfs = getVfs();
    if (!vfs) {
        return false;
    }
    void* mountTree = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(vfs) + 0x10);
    if (!mountTree) {
        return false;
    }

    // VfsResolvedPath layout verified from 0x140189EA0 (0x510 bytes):
    //   +0x000: IFileSystemBackend* backend
    //   +0x008: StringBuilder sb1
    //   +0x220: StringBuilder sb2
    //   +0x438: vecBegin, +0x448: vecCap, +0x450: allocator, +0x458: inlineBufPtr
    //   +0x4F0: uint8_t resolvedOk
    //   +0x4F8: const char* relPathCStr
    alignas(16) uint8_t resolved[0x520]{};
    const auto resolveFn = reinterpret_cast<FnVfsResolve>(kAddrVfsResolve);
    resolveFn(resolved, mountTree, vfsPath, openMode, 0u);

    bool ok = false;
    const uint8_t resolvedOk = resolved[0x4F0];
    void* backend = *reinterpret_cast<void**>(resolved + 0x000);
    const char* relPath = *reinterpret_cast<const char**>(resolved + 0x4F8);

    if (resolvedOk != 0 && backend != nullptr && relPath != nullptr && relPath[0] != '\0') {
        const uintptr_t backendVtable = *reinterpret_cast<const uintptr_t*>(backend);
        if (backendVtable == kVtableNativeFileSystem) {
            const wchar_t* rootBegin =
                *reinterpret_cast<const wchar_t* const*>(reinterpret_cast<const uint8_t*>(backend) + 0x78);

            // Convert ASCII/UTF-8 relative path to UTF-16 and normalize '/' -> '\\'.
            const int reqChars = MultiByteToWideChar(CP_UTF8, 0, relPath, -1, nullptr, 0);
            std::wstring relW;
            if (reqChars > 1) {
                relW.resize(static_cast<size_t>(reqChars - 1));
                MultiByteToWideChar(CP_UTF8, 0, relPath, -1, relW.data(), reqChars);
            } else {
                for (const char* p = relPath; *p != '\0'; ++p) {
                    relW.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
                }
            }
            for (wchar_t& wc : relW) {
                if (wc == L'/') {
                    wc = L'\\';
                }
            }

            const bool isAbsDrive = (relW.size() >= 2u && relW[1] == L':');
            if (isAbsDrive) {
                outPath = std::move(relW);
                ok = true;
            } else if (rootBegin != nullptr && rootBegin[0] != L'\0') {
                outPath = rootBegin;
                for (wchar_t& wc : outPath) {
                    if (wc == L'/') {
                        wc = L'\\';
                    }
                }
                const bool rootSlash = !outPath.empty() && outPath.back() == L'\\';
                const bool relSlash  = !relW.empty() && relW.front() == L'\\';
                if (rootSlash && relSlash) {
                    outPath.append(relW.data() + 1u, relW.size() - 1u);
                } else if (!rootSlash && !relSlash) {
                    outPath.push_back(L'\\');
                    outPath.append(relW);
                } else {
                    outPath.append(relW);
                }
                ok = true;
            }
        }
    }

    // Mirror 0x140189F62..0x140189FAE exact teardown of VfsResolvedPath.
    void* vecBegin = *reinterpret_cast<void**>(resolved + 0x438);
    void* inlineBuf = *reinterpret_cast<void**>(resolved + 0x458);
    if (vecBegin != nullptr && vecBegin != inlineBuf) {
        const uintptr_t vecCap = *reinterpret_cast<const uintptr_t*>(resolved + 0x448);
        const size_t bytes = static_cast<size_t>((vecCap - reinterpret_cast<uintptr_t>(vecBegin)) & ~static_cast<uintptr_t>(0xFu));
        const auto eastlFree = reinterpret_cast<FnEastlFree>(kAddrEastlFree);
        eastlFree(resolved + 0x450, vecBegin, bytes);
    }
    const auto sbDtor = reinterpret_cast<FnStringBuilderDtor>(kAddrStringBuilderDtor);
    sbDtor(resolved + 0x220);
    sbDtor(resolved + 0x008);

    return ok;
}

bool EnsureParentDirectoryExistsW(const std::wstring& filePath) {
    const size_t slash = filePath.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash == 0) {
        return true;
    }
    std::wstring dir = filePath.substr(0, slash);
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true;
    }

    size_t pos = 0;
    if (dir.size() >= 3u && dir[1] == L':' && dir[2] == L'\\') {
        pos = 3u;
    }
    while (pos <= dir.size()) {
        const size_t next = dir.find(L'\\', pos);
        const std::wstring sub = (next == std::wstring::npos) ? dir : dir.substr(0, next);
        if (!sub.empty() && !(sub.size() == 2u && sub[1] == L':')) {
            if (!CreateDirectoryW(sub.c_str(), nullptr)) {
                const DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS) {
                    return false;
                }
            }
        }
        if (next == std::wstring::npos) {
            break;
        }
        pos = next + 1u;
    }
    return true;
}

constexpr const wchar_t* kBackupExt = L".backup";

bool IsTransientReadError(DWORD err) noexcept {
    return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION;
}

bool ReadWholeWin32File(const std::wstring& path, std::vector<uint8_t>& outBytes, DWORD* outWin32Err = nullptr) {
    outBytes.clear();
    if (outWin32Err) {
        *outWin32Err = ERROR_SUCCESS;
    }

    HANDLE hFile = INVALID_HANDLE_VALUE;
    DWORD lastErr = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 6; ++attempt) {
        hFile = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            break;
        }
        lastErr = GetLastError();
        if (!IsTransientReadError(lastErr) || attempt == 5) {
            if (outWin32Err) {
                *outWin32Err = lastErr;
            }
            return false;
        }
        Sleep(20u);
    }

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < 0 ||
        static_cast<uint64_t>(fileSize.QuadPart) > kMaxSaveFileBytes) {
        if (outWin32Err) {
            *outWin32Err = (fileSize.QuadPart > static_cast<LONGLONG>(kMaxSaveFileBytes))
                ? ERROR_FILE_TOO_LARGE
                : GetLastError();
        }
        CloseHandle(hFile);
        return false;
    }

    const size_t totalBytes = static_cast<size_t>(fileSize.QuadPart);
    outBytes.resize(totalBytes);
    size_t offset = 0;
    while (offset < totalBytes) {
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(totalBytes - offset, 16u * 1024u * 1024u));
        DWORD bytesRead = 0;
        if (!ReadFile(hFile, outBytes.data() + offset, chunk, &bytesRead, nullptr) || bytesRead == 0) {
            if (outWin32Err) {
                *outWin32Err = GetLastError();
            }
            CloseHandle(hFile);
            outBytes.clear();
            return false;
        }
        offset += bytesRead;
    }

    CloseHandle(hFile);
    return true;
}

// Writes payload to a staging file, verifies every byte written, optionally flushes to disk, and closes handle.
bool WriteAndFlushTempFile(const std::wstring& tmpPath, const void* data, uint32_t size, bool flushToDisk = true) {
    if (!data || size == 0) {
        return false;
    }
    if (!EnsureParentDirectoryExistsW(tmpPath)) {
        log::Error("SaveIntegrityFix: failed to create parent directory for '%s' (err=%lu).",
                   mem::WideToUtf8(tmpPath).c_str(),
                   GetLastError());
        return false;
    }

    HANDLE hFile = CreateFileW(
        tmpPath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        log::Error("SaveIntegrityFix: failed to create staging file '%s' (err=%lu).",
                   mem::WideToUtf8(tmpPath).c_str(),
                   GetLastError());
        return false;
    }

    const auto* src = static_cast<const uint8_t*>(data);
    uint32_t remaining = size;
    while (remaining > 0) {
        const DWORD chunk = (std::min<DWORD>)(remaining, 4u * 1024u * 1024u);
        DWORD written = 0;
        if (!WriteFile(hFile, src, chunk, &written, nullptr) || written == 0) {
            const DWORD err = GetLastError();
            CloseHandle(hFile);
            DeleteFileW(tmpPath.c_str());
            log::Error("SaveIntegrityFix: WriteFile failed for '%s' (%u/%u bytes left, err=%lu).",
                       mem::WideToUtf8(tmpPath).c_str(),
                       remaining,
                       size,
                       err);
            return false;
        }
        src += written;
        remaining -= written;
    }

    if (flushToDisk && !FlushFileBuffers(hFile)) {
        const DWORD err = GetLastError();
        CloseHandle(hFile);
        DeleteFileW(tmpPath.c_str());
        log::Error("SaveIntegrityFix: FlushFileBuffers failed for '%s' (err=%lu).",
                   mem::WideToUtf8(tmpPath).c_str(),
                   err);
        return false;
    }

    CloseHandle(hFile);
    return true;
}

bool MoveFileAtomicWithRetry(const std::wstring& srcPath, const std::wstring& dstPath) {
    // srcPath and dstPath are always siblings in the same save directory; FlushFileBuffers on the
    // staged temp file already ensures payload durability before the atomic NTFS metadata rename.
    constexpr DWORD kFlags = MOVEFILE_REPLACE_EXISTING;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (MoveFileExW(srcPath.c_str(), dstPath.c_str(), kFlags)) {
            return true;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) {
            break;
        }
        // Clear read-only attribute if present on destination and retry briefly for transient AV scans.
        const DWORD attrs = GetFileAttributesW(dstPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0) {
            SetFileAttributesW(dstPath.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
        }
        Sleep(20u);
    }
    return false;
}

// Atomically updates targetPath.backup from the existing live file only when the existing live file
// is intact (verified CRC32 when expectCrc32 is true, or non-empty when false).
void BackupExistingValidFile(const std::wstring& targetPath, bool expectCrc32) {
    std::vector<uint8_t> existing;
    DWORD err = ERROR_SUCCESS;
    if (!ReadWholeWin32File(targetPath, existing, &err)) {
        return;
    }
    if (existing.empty()) {
        return;
    }
    if (expectCrc32 && !VerifyCrc32Blob(existing.data(), existing.size())) {
        log::Warn("SaveIntegrityFix: skipping .backup overwrite for '%s' because existing live file failed CRC32.",
                  mem::WideToUtf8(targetPath).c_str());
        return;
    }

    const std::wstring bakPath    = targetPath + kBackupExt;
    const std::wstring bakTmpPath = targetPath + L".backup.ru_tmp";
    // Skip synchronous FlushFileBuffers for the secondary .backup copy so autosaves do not stall
    // on extra disk-cache barriers; the live save temp file is still flushed before atomic rename.
    if (!WriteAndFlushTempFile(bakTmpPath, existing.data(), static_cast<uint32_t>(existing.size()), /*flushToDisk=*/false)) {
        return;
    }
    if (!MoveFileAtomicWithRetry(bakTmpPath, bakPath)) {
        DeleteFileW(bakTmpPath.c_str());
        log::Warn("SaveIntegrityFix: failed to update backup '%s' (err=%lu).",
                  mem::WideToUtf8(bakPath).c_str(),
                  GetLastError());
    }
}

bool TryReadVerifiedCrcBackup(const std::wstring& livePath, std::vector<uint8_t>& outBytes, std::wstring& outUsedPath, uint32_t& outCalcCrc) {
    const std::wstring bakPath = livePath + kBackupExt;
    std::vector<uint8_t> bakBytes;
    DWORD bakErr = ERROR_SUCCESS;
    if (!ReadWholeWin32File(bakPath, bakBytes, &bakErr) || bakBytes.size() < 4u) {
        return false;
    }
    uint32_t bakStored = 0u;
    uint32_t bakCalc   = 0u;
    if (VerifyCrc32Blob(bakBytes.data(), bakBytes.size(), &bakStored, &bakCalc)) {
        outBytes    = std::move(bakBytes);
        outUsedPath = bakPath;
        outCalcCrc  = bakCalc;
        return true;
    }
    log::Warn(
        "SaveIntegrityFix: backup '%s' also failed CRC32 (size=%zu, stored=0x%08X, calc=0x%08X).",
        mem::WideToUtf8(bakPath).c_str(),
        bakBytes.size(),
        bakStored,
        bakCalc);
    return false;
}

bool TryReadNonEmptyBackup(const std::wstring& livePath, std::vector<uint8_t>& outBytes, std::wstring& outUsedPath) {
    const std::wstring bakPath = livePath + kBackupExt;
    std::vector<uint8_t> bakBytes;
    if (ReadWholeWin32File(bakPath, bakBytes) && !bakBytes.empty()) {
        outBytes    = std::move(bakBytes);
        outUsedPath = bakPath;
        return true;
    }
    return false;
}

bool CommitStagedFile(const std::wstring& tmpPath, const std::wstring& targetPath, bool expectCrc32) {
    BackupExistingValidFile(targetPath, expectCrc32);
    if (!MoveFileAtomicWithRetry(tmpPath, targetPath)) {
        const DWORD err = GetLastError();
        DeleteFileW(tmpPath.c_str());
        log::Error("SaveIntegrityFix: MoveFileExW failed '%s' -> '%s' (err=%lu); live save preserved.",
                   mem::WideToUtf8(tmpPath).c_str(),
                   mem::WideToUtf8(targetPath).c_str(),
                   err);
        return false;
    }
    return true;
}

bool AtomicWriteSingleFile(const std::wstring& targetPath, const void* data, uint32_t size, bool expectCrc32) {
    if (size == 0) {
        return true;
    }
    if (!data) {
        return false;
    }
    const std::wstring tmpPath = targetPath + L".ru_tmp";
    if (!WriteAndFlushTempFile(tmpPath, data, size)) {
        return false;
    }
    return CommitStagedFile(tmpPath, targetPath, expectCrc32);
}

enum class CrcLoadStatus {
    Ok,
    NotFound,
    CorruptOrError,
};

// Reads a CRC32-protected save file (or recovers from .backup ONLY when the live file
// is genuinely missing or was successfully read and failed truncation/CRC32 validation) into a
// Frostbite MemoryArena (0x141C833B0) buffer with 16-byte alignment.
// Transient/OS read errors on an existing live file (sharing violation, access denied, cloud
// hydration failure, I/O error) are never treated as corruption and never overwrite the live file.
CrcLoadStatus ReadVerifiedCrcFileToArena(
    const std::wstring& livePath,
    void** outArenaPtr,
    uint32_t* outSize) {
    *outArenaPtr = nullptr;
    *outSize     = 0u;

    std::vector<uint8_t> bytes;
    DWORD liveErr = ERROR_SUCCESS;
    const bool liveReadOk = ReadWholeWin32File(livePath, bytes, &liveErr);
    const bool liveMissing = (!liveReadOk && (liveErr == ERROR_FILE_NOT_FOUND || liveErr == ERROR_PATH_NOT_FOUND));

    if (!liveReadOk && !liveMissing) {
        log::Error(
            "SaveIntegrityFix: failed to read existing live save '%s' (err=%lu); refusing to overwrite with backup.",
            mem::WideToUtf8(livePath).c_str(),
            liveErr);
        return CrcLoadStatus::CorruptOrError;
    }

    bool liveValid = false;
    if (liveReadOk && bytes.size() >= 4u) {
        uint32_t storedCrc = 0u;
        uint32_t calcCrc   = 0u;
        liveValid = VerifyCrc32Blob(bytes.data(), bytes.size(), &storedCrc, &calcCrc);
        if (!liveValid) {
            log::Warn(
                "SaveIntegrityFix: CRC32 mismatch in '%s' (size=%zu, stored=0x%08X, calc=0x%08X); checking backup.",
                mem::WideToUtf8(livePath).c_str(),
                bytes.size(),
                storedCrc,
                calcCrc);
        }
    } else if (liveReadOk) {
        log::Warn(
            "SaveIntegrityFix: truncated save file '%s' (size=%zu < 4 bytes); rejecting to prevent underflow crash and checking backup.",
            mem::WideToUtf8(livePath).c_str(),
            bytes.size());
    }

    if (!liveValid) {
        std::vector<uint8_t> bakBytes;
        std::wstring usedBakPath;
        uint32_t bakCalc = 0u;
        if (TryReadVerifiedCrcBackup(livePath, bakBytes, usedBakPath, bakCalc)) {
            log::Warn(
                "SaveIntegrityFix: recovered '%s' from verified backup '%s' (%zu bytes, crc=0x%08X).",
                mem::WideToUtf8(livePath).c_str(),
                mem::WideToUtf8(usedBakPath).c_str(),
                bakBytes.size(),
                bakCalc);
            bytes = std::move(bakBytes);
            liveValid = true;
            // Restore verified backup back to the live path atomically (best-effort).
            const std::wstring restoreTmp = livePath + L".ru_restore";
            if (WriteAndFlushTempFile(restoreTmp, bytes.data(), static_cast<uint32_t>(bytes.size()))) {
                if (!MoveFileAtomicWithRetry(restoreTmp, livePath)) {
                    DeleteFileW(restoreTmp.c_str());
                }
            }
        }
    }

    if (!liveValid) {
        return liveMissing ? CrcLoadStatus::NotFound : CrcLoadStatus::CorruptOrError;
    }

    void* arenaBuf = AllocFrostbiteSaveBuffer(bytes.size());
    if (!arenaBuf) {
        log::Error("SaveIntegrityFix: MemoryArena::alloc(%zu) failed for '%s'.",
                   bytes.size(),
                   mem::WideToUtf8(livePath).c_str());
        return CrcLoadStatus::CorruptOrError;
    }
    std::memcpy(arenaBuf, bytes.data(), bytes.size());
    *outArenaPtr = arenaBuf;
    *outSize     = static_cast<uint32_t>(bytes.size());
    return CrcLoadStatus::Ok;
}

bool HasValidCrcFileOrBackup(const std::wstring& livePath) {
    std::vector<uint8_t> bytes;
    if (ReadWholeWin32File(livePath, bytes) && bytes.size() >= 4u && VerifyCrc32Blob(bytes.data(), bytes.size())) {
        return true;
    }
    std::wstring usedBakPath;
    uint32_t bakCalc = 0u;
    return TryReadVerifiedCrcBackup(livePath, bytes, usedBakPath, bakCalc);
}

bool WaitForActiveSaveThread(void* memCardMgr) noexcept {
    if (!memCardMgr || !g_threadHelpersVerified.load(std::memory_order_acquire)) {
        return false;
    }
    auto* eaThread = reinterpret_cast<uint8_t*>(memCardMgr) + kOffSaveThread;
    const auto getStatus = reinterpret_cast<FnEaThreadGetStatus>(kAddrEaThreadGetStatus);

    const ULONGLONG deadline = GetTickCount64() + kSaveThreadJoinTimeoutMs;
    for (;;) {
        const int st = getStatus(eaThread, nullptr);
        // 0 = no thread handle / idle, 2 = exited cleanly, 1 = still running.
        if (st != 1) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            log::Warn("SaveIntegrityFix: timed out waiting %lu ms for SaveThread exit.",
                      static_cast<unsigned long>(kSaveThreadJoinTimeoutMs));
            return false;
        }
        Sleep(1u);
    }
}

bool PopPendingSave(QueuedSaveRequest& outReq) {
    if (g_pendingSaveCount.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    AcquireSRWLockExclusive(&g_queueLock);
    if (g_pendingSaves->empty()) {
        g_pendingSaveCount.store(0u, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_queueLock);
        return false;
    }
    outReq = std::move(g_pendingSaves->front());
    g_pendingSaves->pop_front();
    g_pendingSaveCount.store(g_pendingSaves->size(), std::memory_order_release);
    ReleaseSRWLockExclusive(&g_queueLock);
    return true;
}

bool HasPendingSaves() noexcept {
    return g_pendingSaveCount.load(std::memory_order_acquire) != 0u;
}

// Forward declarations for synchronous fallback during destructor/thread-creation failure.
bool __fastcall Hooked_WriteHeaderAndBody(void* self, const char* slotName, const SaveBuf* headerBuf, const SaveBuf* bodyBuf);
bool __fastcall Hooked_WriteProfileBlob(void* self, const char* slotName, const SaveBuf* profileBuf);

void HandleNullSaveThreadFallback(void* memCardMgr, const char* slotPtr) {
    if (!memCardMgr) {
        return;
    }
    auto* mgrBytes = static_cast<uint8_t*>(memCardMgr);
    if (*(mgrBytes + kOffIsSaving) == 0 ||
        *reinterpret_cast<void* const*>(mgrBytes + kOffSaveThread) != nullptr) {
        return;
    }
    log::Error("SaveIntegrityFix: SaveThread creation returned null; executing save synchronously.");
    auto* hdr  = reinterpret_cast<SaveBuf*>(mgrBytes + kOffHeaderBuf);
    auto* body = reinterpret_cast<SaveBuf*>(mgrBytes + kOffBodyBuf);
    auto* prof = reinterpret_cast<SaveBuf*>(mgrBytes + kOffProfileBuf);
    bool ok = Hooked_WriteHeaderAndBody(memCardMgr, slotPtr, hdr, body);
    if (ok && prof->size > 0) {
        ok = Hooked_WriteProfileBlob(memCardMgr, slotPtr, prof);
    }
    *reinterpret_cast<uint32_t*>(mgrBytes + kOffSaveErrorCode) = ok ? 0u : 1u;
    FreeFrostbiteSaveBuffer(hdr->ptr);
    FreeFrostbiteSaveBuffer(body->ptr);
    FreeFrostbiteSaveBuffer(prof->ptr);
    hdr->ptr = nullptr;
    hdr->size = 0;
    body->ptr = nullptr;
    body->size = 0;
    prof->ptr = nullptr;
    prof->size = 0;
    *(mgrBytes + kOffIsSaving) = 0u;
}

bool DispatchQueuedSaveToVanilla(void* memCardMgr, const QueuedSaveRequest& req) {
    const auto origOnMessage = g_onMessageHook->original<FnMemCardOnMessage>();
    if (!origOnMessage || !memCardMgr) {
        return false;
    }

    // Win32MemoryCardManager::onMessage (0x140667F1F..0x1406681BE) reads ONLY these exact fields
    // from MemoryCardSaveMessageBase: +0x08 (category), +0x0C (type), +0x28 (requestId),
    // +0x30 (const char* slotName), +0xA0/+0xA8 (header), +0xB0/+0xB8 (body), +0xC0/+0xC8 (profile).
    alignas(16) uint8_t synthMsg[0xD8]{};
    *reinterpret_cast<uint32_t*>(synthMsg + 0x08)    = kMsgCategoryMemoryCard;
    *reinterpret_cast<uint32_t*>(synthMsg + 0x0C)    = kMsgTypeSave;
    *reinterpret_cast<uint32_t*>(synthMsg + 0x28)    = req.requestId;
    *reinterpret_cast<const char**>(synthMsg + 0x30) = req.slotName.c_str();
    *reinterpret_cast<void**>(synthMsg + 0xA0)       = req.headerPtr;
    *reinterpret_cast<uint64_t*>(synthMsg + 0xA8)    = req.headerSize;
    *reinterpret_cast<void**>(synthMsg + 0xB0)       = req.bodyPtr;
    *reinterpret_cast<uint64_t*>(synthMsg + 0xB8)    = req.bodySize;
    *reinterpret_cast<void**>(synthMsg + 0xC0)       = req.profilePtr;
    *reinterpret_cast<uint64_t*>(synthMsg + 0xC8)    = req.profileSize;

    void* listener = reinterpret_cast<uint8_t*>(memCardMgr) + kOffListenerSubobject;
    origOnMessage(listener, synthMsg);
    HandleNullSaveThreadFallback(memCardMgr, req.slotName.c_str());
    return true;
}

void ExecuteSaveRequestSynchronously(void* memCardMgr, const QueuedSaveRequest& req) {
    SaveBuf header{req.headerPtr, static_cast<uint32_t>(req.headerSize), 0u};
    SaveBuf body{req.bodyPtr, static_cast<uint32_t>(req.bodySize), 0u};
    SaveBuf profile{req.profilePtr, static_cast<uint32_t>(req.profileSize), 0u};

    bool ok = Hooked_WriteHeaderAndBody(memCardMgr, req.slotName.c_str(), &header, &body);
    if (ok && profile.size > 0) {
        ok = Hooked_WriteProfileBlob(memCardMgr, req.slotName.c_str(), &profile);
    }
    log::Info("SaveIntegrityFix: flushed queued save id=%u slot='%s' synchronously during teardown (ok=%d).",
              req.requestId,
              req.slotName.c_str(),
              ok ? 1 : 0);

    FreeFrostbiteSaveBuffer(req.headerPtr);
    FreeFrostbiteSaveBuffer(req.bodyPtr);
    FreeFrostbiteSaveBuffer(req.profilePtr);
}

void DrainActiveAndQueuedSaves(void* memCardMgr, bool forDestructor) {
    if (!memCardMgr) {
        return;
    }
    auto* base = reinterpret_cast<uint8_t*>(memCardMgr);
    if (*(base + kOffIsSaving) == 0 && g_pendingSaveCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    if (g_inDrain.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const auto origUpdate = g_updateHook->original<FnMemCardUpdate>();

    for (size_t iter = 0; iter < kMaxDrainIterations; ++iter) {
        const bool isSaving = (*(base + kOffIsSaving) != 0);
        if (isSaving) {
            const bool threadIdle = WaitForActiveSaveThread(memCardMgr);
            if (forDestructor) {
                if (!threadIdle) {
                    log::Warn("SaveIntegrityFix: SaveThread still active during destructor drain; leaving active buffers intact.");
                    break;
                }
                auto* hdr  = reinterpret_cast<SaveBuf*>(base + kOffHeaderBuf);
                auto* body = reinterpret_cast<SaveBuf*>(base + kOffBodyBuf);
                auto* prof = reinterpret_cast<SaveBuf*>(base + kOffProfileBuf);
                FreeFrostbiteSaveBuffer(hdr->ptr);
                FreeFrostbiteSaveBuffer(body->ptr);
                FreeFrostbiteSaveBuffer(prof->ptr);
                hdr->ptr = nullptr;
                hdr->size = 0;
                body->ptr = nullptr;
                body->size = 0;
                prof->ptr = nullptr;
                prof->size = 0;
                *(base + kOffIsSaving) = 0u;
            } else if (origUpdate) {
                origUpdate(memCardMgr);
            }
        }

        if (*(base + kOffIsSaving) != 0) {
            // Still saving (e.g., SaveThread never exited or BeginFunc failed with null handle):
            // avoid spinning forever.
            break;
        }

        QueuedSaveRequest nextReq{};
        if (!PopPendingSave(nextReq)) {
            break;
        }

        if (forDestructor) {
            ExecuteSaveRequestSynchronously(memCardMgr, nextReq);
        } else {
            DispatchQueuedSaveToVanilla(memCardMgr, nextReq);
        }
    }

    g_inDrain.store(false, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Detours
// ---------------------------------------------------------------------------

bool __fastcall Hooked_WriteHeaderAndBody(
    void* self,
    const char* slotName,
    const SaveBuf* headerBuf,
    const SaveBuf* bodyBuf) {
    ScopedHookCall activeGuard;

    const auto orig = g_writeHeaderAndBodyHook->original<FnMemCardWriteHeaderAndBody>();
    if (!IsValidSlotName(slotName) || !headerBuf || !bodyBuf) {
        return orig ? orig(self, slotName, headerBuf, bodyBuf) : false;
    }

    char vfsHeader[512]{};
    char vfsBody[512]{};
    std::snprintf(vfsHeader, sizeof(vfsHeader), "/user/profile/settings/%s_header", slotName);
    std::snprintf(vfsBody, sizeof(vfsBody), "/user/profile/settings/%s", slotName);

    std::wstring headerPath;
    std::wstring bodyPath;
    const bool haveHeaderPath = (headerBuf->size == 0) || ResolveVfsToNativePath(vfsHeader, 6u, headerPath);
    const bool haveBodyPath   = (bodyBuf->size == 0)   || ResolveVfsToNativePath(vfsBody, 6u, bodyPath);

    if (!haveHeaderPath || !haveBodyPath) {
        // Non-native VFS fallback: still call vanilla if both resolve through VFS.
        return orig ? orig(self, slotName, headerBuf, bodyBuf) : false;
    }

    ScopedIoWriteLock ioLock;

    const bool writeHeader = (headerBuf->size > 0);
    const bool writeBody   = (bodyBuf->size > 0);
    const std::wstring headerTmp = headerPath + L".ru_tmp";
    const std::wstring bodyTmp   = bodyPath + L".ru_tmp";

    // Stage BOTH files to .ru_tmp and FlushFileBuffers BEFORE touching either live save.
    // Eliminates vanilla's header-failure destructive body truncation (0x140668B74..0x140668BB7)
    // and ignores-partial-write bugs (0x140668B49, 0x140668BA8).
    if (writeHeader) {
        if (!WriteAndFlushTempFile(headerTmp, headerBuf->ptr, headerBuf->size)) {
            return false;
        }
    }
    if (writeBody) {
        if (!WriteAndFlushTempFile(bodyTmp, bodyBuf->ptr, bodyBuf->size)) {
            if (writeHeader) {
                DeleteFileW(headerTmp.c_str());
            }
            return false;
        }
    }

    if (writeHeader) {
        if (!CommitStagedFile(headerTmp, headerPath, /*expectCrc32=*/true)) {
            if (writeBody) {
                DeleteFileW(bodyTmp.c_str());
            }
            return false;
        }
    }
    if (writeBody) {
        if (!CommitStagedFile(bodyTmp, bodyPath, /*expectCrc32=*/true)) {
            return false;
        }
    }

    return true;
}

bool __fastcall Hooked_WriteProfileBlob(
    void* self,
    const char* slotName,
    const SaveBuf* profileBuf) {
    ScopedHookCall activeGuard;

    const auto orig = g_writeProfileBlobHook->original<FnMemCardWriteProfileBlob>();
    if (!profileBuf || profileBuf->size == 0) {
        return true;
    }
    if (!IsValidSlotName(slotName)) {
        return orig ? orig(self, slotName, profileBuf) : false;
    }

    char vfsProfile[512]{};
    std::snprintf(vfsProfile, sizeof(vfsProfile), "/user/profile/settings/%s_profile", slotName);

    std::wstring profilePath;
    if (!ResolveVfsToNativePath(vfsProfile, 6u, profilePath)) {
        return orig ? orig(self, slotName, profileBuf) : false;
    }

    ScopedIoWriteLock ioLock;
    return AtomicWriteSingleFile(profilePath, profileBuf->ptr, profileBuf->size, /*expectCrc32=*/false);
}

bool __fastcall Hooked_ReadHeaderAndBody(
    void* self,
    const char* slotName,
    void** outHeaderPtr,
    uint32_t* outHeaderSize,
    void** outBodyPtr,
    uint32_t* outBodySize) {
    ScopedHookCall activeGuard;

    const auto orig = g_readHeaderAndBodyHook->original<FnMemCardReadHeaderAndBody>();
    if (!outHeaderPtr || !outHeaderSize || !outBodyPtr || !outBodySize) {
        return orig ? orig(self, slotName, outHeaderPtr, outHeaderSize, outBodyPtr, outBodySize) : false;
    }

    *outHeaderPtr  = nullptr;
    *outHeaderSize = 0u;
    *outBodyPtr    = nullptr;
    *outBodySize   = 0u;

    if (!IsValidSlotName(slotName) || !g_arenaHelpersVerified.load(std::memory_order_acquire)) {
        return orig ? orig(self, slotName, outHeaderPtr, outHeaderSize, outBodyPtr, outBodySize) : false;
    }

    // Ensure no active/queued save races this load.
    DrainActiveAndQueuedSaves(self, /*forDestructor=*/false);

    char vfsHeader[512]{};
    char vfsBody[512]{};
    char vfsProfile[512]{};
    std::snprintf(vfsHeader, sizeof(vfsHeader), "/user/profile/settings/%s_header", slotName);
    std::snprintf(vfsBody, sizeof(vfsBody), "/user/profile/settings/%s", slotName);
    std::snprintf(vfsProfile, sizeof(vfsProfile), "/user/profile/settings/%s_profile", slotName);

    std::wstring headerPath;
    std::wstring bodyPath;
    if (!ResolveVfsToNativePath(vfsHeader, 5u, headerPath) ||
        !ResolveVfsToNativePath(vfsBody, 5u, bodyPath)) {
        return orig ? orig(self, slotName, outHeaderPtr, outHeaderSize, outBodyPtr, outBodySize) : false;
    }

    ScopedIoWriteLock ioLock;

    // Header is optional (SAVEDATA_GAME has no _header file), but if present it MUST be >=4 bytes
    // and pass CRC32 (or recover from .backup).
    const CrcLoadStatus hdrStatus = ReadVerifiedCrcFileToArena(headerPath, outHeaderPtr, outHeaderSize);
    if (hdrStatus == CrcLoadStatus::CorruptOrError) {
        log::Error("SaveIntegrityFix: rejecting load for '%s' due to unrecoverable _header corruption.", slotName);
        return false;
    }

    // Body is required, MUST be >=4 bytes and pass CRC32 (or recover from .backup).
    const CrcLoadStatus bodyStatus = ReadVerifiedCrcFileToArena(bodyPath, outBodyPtr, outBodySize);
    if (bodyStatus != CrcLoadStatus::Ok) {
        if (*outHeaderPtr) {
            FreeFrostbiteSaveBuffer(*outHeaderPtr);
            *outHeaderPtr  = nullptr;
            *outHeaderSize = 0u;
        }
        if (bodyStatus == CrcLoadStatus::CorruptOrError) {
            log::Error("SaveIntegrityFix: rejecting load for '%s' due to unrecoverable body corruption.", slotName);
        }
        return false;
    }

    // Best-effort backup recovery for optional _profile file before Win32MemoryCardManager::onMessage reads it.
    // Only recover when _profile is genuinely missing or was read as 0 bytes; never overwrite on transient read errors.
    std::wstring profilePath;
    if (ResolveVfsToNativePath(vfsProfile, 5u, profilePath)) {
        std::vector<uint8_t> profLive;
        DWORD profErr = ERROR_SUCCESS;
        const bool profReadOk  = ReadWholeWin32File(profilePath, profLive, &profErr);
        const bool profMissing = (!profReadOk && (profErr == ERROR_FILE_NOT_FOUND || profErr == ERROR_PATH_NOT_FOUND));
        if (!profReadOk && !profMissing) {
            log::Warn("SaveIntegrityFix: failed to read existing '%s_profile' (err=%lu); leaving untouched.",
                      slotName,
                      profErr);
        } else if (profMissing || profLive.empty()) {
            std::vector<uint8_t> profBak;
            std::wstring usedBakPath;
            if (TryReadNonEmptyBackup(profilePath, profBak, usedBakPath)) {
                const std::wstring restoreTmp = profilePath + L".ru_restore";
                if (WriteAndFlushTempFile(restoreTmp, profBak.data(), static_cast<uint32_t>(profBak.size()))) {
                    if (MoveFileAtomicWithRetry(restoreTmp, profilePath)) {
                        log::Warn("SaveIntegrityFix: recovered missing/empty '%s_profile' from '%s' (%zu bytes).",
                                  slotName,
                                  mem::WideToUtf8(usedBakPath).c_str(),
                                  profBak.size());
                    } else {
                        DeleteFileW(restoreTmp.c_str());
                    }
                }
            }
        }
    }

    return true;
}

bool __fastcall Hooked_EntryExists(void* self, const char* slotName) {
    ScopedHookCall activeGuard;

    if (self) {
        DrainActiveAndQueuedSaves(self, /*forDestructor=*/false);
    }

    const auto orig = g_entryExistsHook->original<FnMemCardEntryExists>();
    if (orig && orig(self, slotName)) {
        return true;
    }

    // If live save was wiped/missing after a crash, report exists=true when a verified .backup can recover it.
    if (IsValidSlotName(slotName)) {
        char vfsBody[512]{};
        std::snprintf(vfsBody, sizeof(vfsBody), "/user/profile/settings/%s", slotName);
        std::wstring bodyPath;
        if (ResolveVfsToNativePath(vfsBody, 5u, bodyPath)) {
            ScopedIoWriteLock ioLock;
            if (HasValidCrcFileOrBackup(bodyPath)) {
                return true;
            }
        }
    }
    return false;
}

void __fastcall Hooked_OnMessage(void* listener, const void* msg) {
    ScopedHookCall activeGuard;

    const auto orig = g_onMessageHook->original<FnMemCardOnMessage>();
    if (!listener || !msg) {
        if (orig) {
            orig(listener, msg);
        }
        return;
    }

    const auto* msgBytes = static_cast<const uint8_t*>(msg);
    const uint32_t category = *reinterpret_cast<const uint32_t*>(msgBytes + 0x08);
    if (category != kMsgCategoryMemoryCard) {
        if (orig) {
            orig(listener, msg);
        }
        return;
    }

    void* memCardMgr = reinterpret_cast<uint8_t*>(listener) - kOffListenerSubobject;
    auto* mgrBytes = static_cast<uint8_t*>(memCardMgr);
    const uint32_t msgType = *reinterpret_cast<const uint32_t*>(msgBytes + 0x0C);

    if (msgType == kMsgTypeSave) {
        const bool isSaving = (*(mgrBytes + kOffIsSaving) != 0);
        if (isSaving || HasPendingSaves()) {
            const char* slotPtr = *reinterpret_cast<const char* const*>(msgBytes + 0x30);
            QueuedSaveRequest req{};
            req.requestId   = *reinterpret_cast<const uint32_t*>(msgBytes + 0x28);
            req.slotName    = slotPtr ? slotPtr : "";
            req.headerPtr   = *reinterpret_cast<void* const*>(msgBytes + 0xA0);
            req.headerSize  = *reinterpret_cast<const uint64_t*>(msgBytes + 0xA8);
            req.bodyPtr     = *reinterpret_cast<void* const*>(msgBytes + 0xB0);
            req.bodySize    = *reinterpret_cast<const uint64_t*>(msgBytes + 0xB8);
            req.profilePtr  = *reinterpret_cast<void* const*>(msgBytes + 0xC0);
            req.profileSize = *reinterpret_cast<const uint64_t*>(msgBytes + 0xC8);

            size_t depth = 0;
            AcquireSRWLockExclusive(&g_queueLock);
            g_pendingSaves->push_back(std::move(req));
            depth = g_pendingSaves->size();
            g_pendingSaveCount.store(depth, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_queueLock);

            log::Info(
                "SaveIntegrityFix: queued overlapping save request id=%u slot='%s' while SaveThread active (queue=%zu).",
                *reinterpret_cast<const uint32_t*>(msgBytes + 0x28),
                slotPtr ? slotPtr : "<null>",
                depth);
            return;
        }

        if (orig) {
            orig(listener, msg);
        }

        const char* slotPtr = *reinterpret_cast<const char* const*>(msgBytes + 0x30);
        HandleNullSaveThreadFallback(memCardMgr, slotPtr);
        return;
    }

    if (msgType == kMsgTypeLoad || msgType == kMsgTypeEnumerate) {
        DrainActiveAndQueuedSaves(memCardMgr, /*forDestructor=*/false);
    }

    if (orig) {
        orig(listener, msg);
    }
}

void __fastcall Hooked_Update(void* self) {
    ScopedHookCall activeGuard;

    const auto orig = g_updateHook->original<FnMemCardUpdate>();
    if (orig) {
        orig(self);
    }

    if (!self) {
        return;
    }
    auto* mgrBytes = static_cast<uint8_t*>(self);
    if (*(mgrBytes + kOffIsSaving) == 0 && !g_inDrain.load(std::memory_order_acquire)) {
        QueuedSaveRequest nextReq{};
        if (PopPendingSave(nextReq)) {
            log::Info("SaveIntegrityFix: dispatching queued save request id=%u slot='%s'.",
                      nextReq.requestId,
                      nextReq.slotName.c_str());
            DispatchQueuedSaveToVanilla(self, nextReq);
        }
    }
}

void __fastcall Hooked_Dtor(void* self) {
    ScopedHookCall activeGuard;

    if (self) {
        DrainActiveAndQueuedSaves(self, /*forDestructor=*/true);
    }

    const auto orig = g_dtorHook->original<FnMemCardDtor>();
    if (orig) {
        orig(self);
    }
}

bool VerifyBytesAt(uintptr_t addr, const uint8_t* expected, size_t size, const char* label) {
    if (!mem::IsMemoryReadable(addr, size)) {
        log::Warn("SaveIntegrityFix: %s @ 0x%llX is not readable.",
                  label,
                  static_cast<unsigned long long>(addr));
        return false;
    }
    if (std::memcmp(reinterpret_cast<const void*>(addr), expected, size) != 0) {
        log::Warn("SaveIntegrityFix: %s @ 0x%llX signature mismatch.",
                  label,
                  static_cast<unsigned long long>(addr));
        return false;
    }
    return true;
}

} // namespace

void InstallSaveIntegrityFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // Verify helper signatures and cross-check local CRC32 against retail computeSaveCrc32 (0x140665CB0).
    const bool okCrc = VerifyBytesAt(kAddrComputeSaveCrc32, kSigComputeSaveCrc32, sizeof(kSigComputeSaveCrc32), "computeSaveCrc32");
    if (okCrc) {
        constexpr char kTestVec[] = "RIVALS_UNLEASHED_CRC_CHECK";
        const auto gameCrc = reinterpret_cast<FnComputeSaveCrc32>(kAddrComputeSaveCrc32)(
            kTestVec,
            static_cast<uint32_t>(sizeof(kTestVec) - 1u));
        const uint32_t localCrc = ComputeSaveCrc32Local(kTestVec, sizeof(kTestVec) - 1u);
        if (gameCrc != localCrc) {
            log::Error("SaveIntegrityFix: local CRC32 (0x%08X) != retail CRC32 (0x%08X); aborting install.",
                       localCrc,
                       gameCrc);
            g_installed.store(false, std::memory_order_release);
            return;
        }
    }

    const bool okArena =
        VerifyBytesAt(kAddrMemoryArenaAlloc, kSigMemoryArenaAlloc, sizeof(kSigMemoryArenaAlloc), "MemoryArena::alloc") &&
        VerifyBytesAt(kAddrMemoryArenaFree, kSigMemoryArenaFree, sizeof(kSigMemoryArenaFree), "MemoryArena::free");
    g_arenaHelpersVerified.store(okArena, std::memory_order_release);

    const bool okVfs =
        VerifyBytesAt(kAddrGetVfs, kSigGetVfs, sizeof(kSigGetVfs), "getVfs") &&
        VerifyBytesAt(kAddrVfsResolve, kSigVfsResolve, sizeof(kSigVfsResolve), "VfsResolvedPath::resolve");
    g_vfsHelpersVerified.store(okVfs, std::memory_order_release);

    const bool okThread = VerifyBytesAt(
        kAddrEaThreadGetStatus,
        kSigEaThreadGetStatus,
        sizeof(kSigEaThreadGetStatus),
        "EA::Thread::Thread::GetStatus");
    g_threadHelpersVerified.store(okThread, std::memory_order_release);

    if (!okArena || !okVfs || !okThread) {
        log::Warn("SaveIntegrityFix: helper verification incomplete (arena=%d, vfs=%d, thread=%d); skipping hooks.",
                  okArena ? 1 : 0,
                  okVfs ? 1 : 0,
                  okThread ? 1 : 0);
        g_installed.store(false, std::memory_order_release);
        return;
    }

    hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    const bool armed =
        tx.AddInlineVerified(g_writeHeaderAndBodyHook, kAddrMemCardWriteHeaderAndBody, kEndMemCardWriteHeaderAndBody, kSigMemCardWriteHeaderAndBody, sizeof(kSigMemCardWriteHeaderAndBody), reinterpret_cast<void*>(&Hooked_WriteHeaderAndBody), "Win32MemoryCardManager::writeHeaderAndBody", true) &&
        tx.AddInlineVerified(g_writeProfileBlobHook, kAddrMemCardWriteProfileBlob, kEndMemCardWriteProfileBlob, kSigMemCardWriteProfileBlob, sizeof(kSigMemCardWriteProfileBlob), reinterpret_cast<void*>(&Hooked_WriteProfileBlob), "Win32MemoryCardManager::writeProfileBlob", true) &&
        tx.AddInlineVerified(g_readHeaderAndBodyHook, kAddrMemCardReadHeaderAndBody, kEndMemCardReadHeaderAndBody, kSigMemCardReadHeaderAndBody, sizeof(kSigMemCardReadHeaderAndBody), reinterpret_cast<void*>(&Hooked_ReadHeaderAndBody), "Win32MemoryCardManager::readHeaderAndBody", true) &&
        tx.AddInlineVerified(g_entryExistsHook, kAddrMemCardEntryExists, kEndMemCardEntryExists, kSigMemCardEntryExists, sizeof(kSigMemCardEntryExists), reinterpret_cast<void*>(&Hooked_EntryExists), "Win32MemoryCardManager::entryExists", true) &&
        tx.AddInlineVerified(g_onMessageHook, kAddrMemCardOnMessage, kEndMemCardOnMessage, kSigMemCardOnMessage, sizeof(kSigMemCardOnMessage), reinterpret_cast<void*>(&Hooked_OnMessage), "Win32MemoryCardManager::onMessage", true) &&
        tx.AddInlineVerified(g_updateHook, kAddrMemCardUpdate, kEndMemCardUpdate, kSigMemCardUpdate, sizeof(kSigMemCardUpdate), reinterpret_cast<void*>(&Hooked_Update), "Win32MemoryCardManager::update", true) &&
        tx.AddInlineVerified(g_dtorHook, kAddrMemCardDtor, kEndMemCardDtor, kSigMemCardDtor, sizeof(kSigMemCardDtor), reinterpret_cast<void*>(&Hooked_Dtor), "Win32MemoryCardManager::dtor", true);

    if (!armed) {
        log::Error("SaveIntegrityFix: failed to arm all Win32MemoryCardManager hooks; rolled back.");
        g_installed.store(false, std::memory_order_release);
        return;
    }

    tx.Commit();
    log::Info("SaveIntegrityFix: armed atomic saves (.ru_tmp/.backup), CRC32 load validation, concurrent save queue, and SaveThread sync hooks.");
}

void ShutdownSaveIntegrityFix(bool inDllMain) {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    ru::NoDestruct<SafetyHookInline>* const kHooks[] = {
        &g_onMessageHook,
        &g_updateHook,
        &g_dtorHook,
        &g_entryExistsHook,
        &g_readHeaderAndBodyHook,
        &g_writeHeaderAndBodyHook,
        &g_writeProfileBlobHook,
    };
    for (auto* hook : kHooks) {
        if (hook && **hook) {
            (*hook)->disable();
        }
    }

    // Never block on active-call drains or call Frostbite's MemoryArena::free under LdrpLoaderLock.
    if (inDllMain) {
        return;
    }

    if (hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        for (auto* hook : kHooks) {
            if (hook && **hook) {
                (*hook)->reset();
            }
        }
    }

    // Free any remaining queued save buffers on unexpected detach.
    AcquireSRWLockExclusive(&g_queueLock);
    while (!g_pendingSaves->empty()) {
        QueuedSaveRequest req = std::move(g_pendingSaves->front());
        g_pendingSaves->pop_front();
        FreeFrostbiteSaveBuffer(req.headerPtr);
        FreeFrostbiteSaveBuffer(req.bodyPtr);
        FreeFrostbiteSaveBuffer(req.profilePtr);
    }
    g_pendingSaveCount.store(0u, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_queueLock);
}

} // namespace ru::gameplay
