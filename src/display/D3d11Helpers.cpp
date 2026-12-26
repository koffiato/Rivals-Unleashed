// SPDX-License-Identifier: MIT
#include "display/D3d11Helpers.h"

#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ru::display {
namespace {

SRWLOCK      g_compilerLock = SRWLOCK_INIT;
FnD3DCompile g_fnD3DCompile = nullptr;
FnD3DReflect g_fnD3DReflect = nullptr;

uint64_t SplitMix64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

void HashSourceDual64(const char* data, size_t len, uint64_t& outA, uint64_t& outB) noexcept {
    uint64_t a = 14695981039346656037ULL;
    uint64_t b = 0x9E3779B97F4A7C15ULL ^ static_cast<uint64_t>(len);
    const auto* bytes = reinterpret_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        a ^= static_cast<uint64_t>(bytes[i]);
        a *= 1099511628211ULL;
    }
    for (size_t i = len; i > 0; --i) {
        b ^= static_cast<uint64_t>(bytes[i - 1u]);
        b *= 0xBF58476D1CE4E5B9ULL;
    }
    outA = a;
    outB = SplitMix64(b);
}

std::string CanonicalizeDefines(const D3D_SHADER_MACRO* defines) {
    std::string out;
    if (defines == nullptr) {
        return out;
    }
    for (const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m) {
        out.append(m->Name);
        out.push_back('=');
        if (m->Definition != nullptr) {
            out.append(m->Definition);
        }
        out.push_back('\n');
    }
    return out;
}

struct ShaderCacheKey {
    uint64_t    hashA     = 0;
    uint64_t    hashB     = 0;
    size_t      sourceLen = 0;
    uint32_t    flags     = 0;
    std::string entryPoint;
    std::string target;
    std::string definesKey;

    bool operator==(const ShaderCacheKey& o) const noexcept {
        return hashA == o.hashA &&
               hashB == o.hashB &&
               sourceLen == o.sourceLen &&
               flags == o.flags &&
               entryPoint == o.entryPoint &&
               target == o.target &&
               definesKey == o.definesKey;
    }
};

struct ShaderCacheKeyHash {
    size_t operator()(const ShaderCacheKey& k) const noexcept {
        uint64_t h = k.hashA ^ SplitMix64(k.hashB ^ static_cast<uint64_t>(k.sourceLen));
        h ^= SplitMix64(static_cast<uint64_t>(k.flags) + 0x517CC1B727220A95ULL);
        h ^= SplitMix64(static_cast<uint64_t>(std::hash<std::string>{}(k.entryPoint)));
        h ^= SplitMix64(static_cast<uint64_t>(std::hash<std::string>{}(k.target)) + 1ULL);
        if (!k.definesKey.empty()) {
            h ^= SplitMix64(static_cast<uint64_t>(std::hash<std::string>{}(k.definesKey)) + 2ULL);
        }
        return static_cast<size_t>(h);
    }
};

ShaderCacheKey MakeShaderCacheKey(
    const char* source,
    size_t sourceLen,
    const char* entryPoint,
    const char* target,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) {
    ShaderCacheKey key{};
    HashSourceDual64(source, sourceLen, key.hashA, key.hashB);
    key.sourceLen  = sourceLen;
    key.flags      = flags;
    key.entryPoint = entryPoint;
    key.target     = target;
    key.definesKey = CanonicalizeDefines(defines);
    return key;
}

enum class CacheEntryState : uint8_t {
    InProgress,
    Ready,
};

struct CacheEntry {
    CacheEntryState state = CacheEntryState::InProgress;
    ID3DBlob*       blob  = nullptr; // owned reference when Ready
};

struct PrecompileJob {
    ShaderCacheKey key;
    std::string    logTag;
    std::string    source;
    std::string    sourceName;
    std::string    entryPoint;
    std::string    target;
    std::vector<std::pair<std::string, std::string>> defines;
    uint32_t       flags = kD3dCompileOptLevel3;
};

constexpr uint32_t kMaxPrecompileWorkers = 6u;
constexpr uint32_t kShaderDiskCacheMagic = 0x44535552u; // "RUSD"
constexpr uint32_t kShaderDiskCacheVersion = 1u;
constexpr uint32_t kShaderDiskCacheMaxEntries = 2048u;
constexpr uint32_t kShaderDiskCacheMaxBlobBytes = 4u * 1024u * 1024u;
constexpr uint64_t kShaderDiskCacheMaxFileBytes = 64ULL * 1024ULL * 1024ULL;
constexpr uint32_t kShaderDiskCacheMaxStrBytes = 16u * 1024u;

#pragma pack(push, 1)
struct ShaderDiskCacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t compilerStamp;
    uint32_t entryCount;
    uint32_t reserved;
    uint64_t payloadHash;
};

struct ShaderDiskCacheEntryHeader {
    uint64_t hashA;
    uint64_t hashB;
    uint64_t sourceLen;
    uint32_t flags;
    uint16_t entryLen;
    uint16_t targetLen;
    uint32_t definesLen;
    uint32_t blobSize;
};
#pragma pack(pop)
static_assert(sizeof(ShaderDiskCacheHeader) == 32u);
static_assert(sizeof(ShaderDiskCacheEntryHeader) == 40u);

class StaticD3dBlob final : public ID3DBlob {
public:
    explicit StaticD3dBlob(std::vector<uint8_t>&& bytes) noexcept
        : m_bytes(std::move(bytes)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (ppvObject == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3DBlob)) {
            *ppvObject = static_cast<ID3DBlob*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG prev = static_cast<ULONG>(m_refCount.fetch_sub(1u, std::memory_order_acq_rel));
        if (prev == 1u) {
            delete this;
            return 0u;
        }
        return prev - 1u;
    }

    LPVOID STDMETHODCALLTYPE GetBufferPointer() override {
        return m_bytes.empty() ? nullptr : m_bytes.data();
    }

    SIZE_T STDMETHODCALLTYPE GetBufferSize() override {
        return m_bytes.size();
    }

private:
    ~StaticD3dBlob() = default;

    std::atomic<uint32_t> m_refCount{1u};
    std::vector<uint8_t>  m_bytes;
};

uint64_t ComputeFnv1a64(const uint8_t* data, size_t len) noexcept {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

uint64_t ComputeD3dCompilerStamp() noexcept {
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (sysLen == 0u || sysLen >= MAX_PATH) {
        return 0ULL;
    }

    static constexpr const wchar_t* kCompilerDlls[] = {
        L"d3dcompiler_47.dll",
        L"d3dcompiler_46.dll",
        L"d3dcompiler_43.dll",
    };

    for (size_t idx = 0; idx < 3u; ++idx) {
        std::wstring path(sysDir, sysLen);
        if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
            path.push_back(L'\\');
        }
        path.append(kCompilerDlls[idx]);

        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
            const uint64_t fileSize =
                (static_cast<uint64_t>(info.nFileSizeHigh) << 32) |
                static_cast<uint64_t>(info.nFileSizeLow);
            const uint64_t writeTime =
                (static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                static_cast<uint64_t>(info.ftLastWriteTime.dwLowDateTime);
            uint64_t stamp = SplitMix64(fileSize ^ (static_cast<uint64_t>(idx) + 1ULL));
            stamp ^= SplitMix64(writeTime + static_cast<uint64_t>(sizeof(void*)));
            return (stamp != 0ULL) ? stamp : 1ULL;
        }
    }
    return 0ULL;
}

const wchar_t* GetDefaultShaderCacheFileName() noexcept {
    HMODULE selfMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetDefaultShaderCacheFileName),
            &selfMod) &&
        selfMod != nullptr) {
        wchar_t modPath[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(selfMod, modPath, static_cast<DWORD>(std::size(modPath)));
        if (len > 0u && len < std::size(modPath)) {
            constexpr wchar_t kProfilerSuffix[] = L"RivalsProfiler.asi";
            constexpr size_t kSuffixLen = (sizeof(kProfilerSuffix) / sizeof(wchar_t)) - 1u;
            if (len >= kSuffixLen) {
                const wchar_t* tail = modPath + (len - kSuffixLen);
                if (_wcsicmp(tail, kProfilerSuffix) == 0 &&
                    (len == kSuffixLen || tail[-1] == L'\\' || tail[-1] == L'/')) {
                    return L"RivalsProfiler.shadercache";
                }
            }
        }
    }
    return L"RivalsUnleashed.shadercache";
}

std::wstring BuildShaderCachePathInModuleDir() {
    HMODULE selfMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&BuildShaderCachePathInModuleDir),
            &selfMod) ||
        selfMod == nullptr) {
        return {};
    }

    wchar_t modPath[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(selfMod, modPath, static_cast<DWORD>(std::size(modPath)));
    if (len == 0u || len >= std::size(modPath)) {
        return {};
    }

    std::wstring path(modPath, len);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    const size_t dot = path.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > slash + 1u) {
        path.resize(dot);
        path.append(L".shadercache");
    } else {
        path.resize(slash + 1u);
        path.append(GetDefaultShaderCacheFileName());
    }
    return path;
}

std::wstring BuildShaderCachePathInTempDir() {
    wchar_t tempDir[MAX_PATH * 2]{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir);
    if (len == 0u || len >= std::size(tempDir)) {
        return {};
    }
    std::wstring path(tempDir, len);
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
        path.push_back(L'\\');
    }
    path.append(GetDefaultShaderCacheFileName());
    return path;
}

bool ReadFileExactBytes(HANDLE hFile, void* dst, size_t bytes) noexcept {
    auto* out = static_cast<uint8_t*>(dst);
    size_t offset = 0u;
    while (offset < bytes) {
        const size_t rem = bytes - offset;
        const DWORD chunk = (rem > (16u * 1024u * 1024u))
                                ? static_cast<DWORD>(16u * 1024u * 1024u)
                                : static_cast<DWORD>(rem);
        DWORD readBytes = 0u;
        if (!ReadFile(hFile, out + offset, chunk, &readBytes, nullptr) || readBytes == 0u) {
            return false;
        }
        offset += static_cast<size_t>(readBytes);
    }
    return true;
}

bool WriteFileExactBytes(HANDLE hFile, const void* src, size_t bytes) noexcept {
    const auto* in = static_cast<const uint8_t*>(src);
    size_t offset = 0u;
    while (offset < bytes) {
        const size_t rem = bytes - offset;
        const DWORD chunk = (rem > (16u * 1024u * 1024u))
                                ? static_cast<DWORD>(16u * 1024u * 1024u)
                                : static_cast<DWORD>(rem);
        DWORD written = 0u;
        if (!WriteFile(hFile, in + offset, chunk, &written, nullptr) || written != chunk) {
            return false;
        }
        offset += static_cast<size_t>(written);
    }
    return true;
}

struct ShaderCacheState {
    SRWLOCK            lock         = SRWLOCK_INIT;
    SRWLOCK            diskSaveLock = SRWLOCK_INIT;
    CONDITION_VARIABLE cv           = CONDITION_VARIABLE_INIT;
    std::unordered_map<ShaderCacheKey, CacheEntry, ShaderCacheKeyHash> cache;
    std::unordered_set<ShaderCacheKey, ShaderCacheKeyHash>             queuedKeys;
    std::deque<PrecompileJob> highQueue;
    std::deque<PrecompileJob> lowQueue;
    uint32_t                  activeWorkers      = 0u;
    uint32_t                  busyWorkers        = 0u;
    uint32_t                  maxWorkers         = 1u;
    uint32_t                  batchWorkersPeak   = 0u;
    uint32_t                  batchCompiledCount = 0u;
    uint64_t                  compilerStamp      = 0ULL;
    bool                      diskDirty          = false;
    bool                      saveWarned         = false;
    std::wstring              diskCachePath;
};

bool LoadShaderCacheFromFile(
    const std::wstring& path,
    uint64_t expectedStamp,
    std::unordered_map<ShaderCacheKey, CacheEntry, ShaderCacheKeyHash>& outCache,
    uint32_t& outLoadedCount) {
    outLoadedCount = 0u;
    if (path.empty() || expectedStamp == 0ULL) {
        return false;
    }

    HANDLE hFile = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSizeLi{};
    if (!GetFileSizeEx(hFile, &fileSizeLi) ||
        fileSizeLi.QuadPart < static_cast<LONGLONG>(sizeof(ShaderDiskCacheHeader)) ||
        static_cast<uint64_t>(fileSizeLi.QuadPart) > kShaderDiskCacheMaxFileBytes) {
        CloseHandle(hFile);
        return false;
    }

    ShaderDiskCacheHeader hdr{};
    if (!ReadFileExactBytes(hFile, &hdr, sizeof(hdr)) ||
        hdr.magic != kShaderDiskCacheMagic ||
        hdr.version != kShaderDiskCacheVersion ||
        hdr.compilerStamp != expectedStamp ||
        hdr.entryCount == 0u ||
        hdr.entryCount > kShaderDiskCacheMaxEntries) {
        CloseHandle(hFile);
        return false;
    }

    const size_t payloadSize = static_cast<size_t>(fileSizeLi.QuadPart) - sizeof(hdr);
    std::vector<uint8_t> payload(payloadSize);
    if (payloadSize > 0u && !ReadFileExactBytes(hFile, payload.data(), payloadSize)) {
        CloseHandle(hFile);
        return false;
    }
    CloseHandle(hFile);

    if (ComputeFnv1a64(payload.data(), payload.size()) != hdr.payloadHash) {
        return false;
    }

    std::vector<std::pair<ShaderCacheKey, ID3DBlob*>> parsed;
    parsed.reserve(hdr.entryCount);

    auto cleanupParsed = [&parsed]() noexcept {
        for (auto& kv : parsed) {
            SafeRelease(kv.second);
        }
        parsed.clear();
    };

    size_t cursor = 0u;
    for (uint32_t i = 0u; i < hdr.entryCount; ++i) {
        if (payload.size() - cursor < sizeof(ShaderDiskCacheEntryHeader)) {
            cleanupParsed();
            return false;
        }
        ShaderDiskCacheEntryHeader eh{};
        std::memcpy(&eh, payload.data() + cursor, sizeof(eh));
        cursor += sizeof(eh);

        if (eh.entryLen == 0u ||
            eh.targetLen == 0u ||
            eh.definesLen > kShaderDiskCacheMaxStrBytes ||
            eh.blobSize == 0u ||
            eh.blobSize > kShaderDiskCacheMaxBlobBytes) {
            cleanupParsed();
            return false;
        }

        const size_t entryBytes =
            static_cast<size_t>(eh.entryLen) +
            static_cast<size_t>(eh.targetLen) +
            static_cast<size_t>(eh.definesLen) +
            static_cast<size_t>(eh.blobSize);
        if (payload.size() - cursor < entryBytes) {
            cleanupParsed();
            return false;
        }

        ShaderCacheKey key{};
        key.hashA     = eh.hashA;
        key.hashB     = eh.hashB;
        key.sourceLen = static_cast<size_t>(eh.sourceLen);
        key.flags     = eh.flags;

        key.entryPoint.assign(reinterpret_cast<const char*>(payload.data() + cursor), eh.entryLen);
        cursor += eh.entryLen;
        key.target.assign(reinterpret_cast<const char*>(payload.data() + cursor), eh.targetLen);
        cursor += eh.targetLen;
        if (eh.definesLen > 0u) {
            key.definesKey.assign(reinterpret_cast<const char*>(payload.data() + cursor), eh.definesLen);
            cursor += eh.definesLen;
        }

        std::vector<uint8_t> blobBytes(eh.blobSize);
        std::memcpy(blobBytes.data(), payload.data() + cursor, eh.blobSize);
        cursor += eh.blobSize;

        ID3DBlob* blob = new (std::nothrow) StaticD3dBlob(std::move(blobBytes));
        if (blob == nullptr) {
            cleanupParsed();
            return false;
        }
        parsed.emplace_back(std::move(key), blob);
    }

    if (cursor != payload.size()) {
        cleanupParsed();
        return false;
    }

    for (auto& kv : parsed) {
        auto it = outCache.find(kv.first);
        if (it == outCache.end()) {
            outCache.emplace(std::move(kv.first), CacheEntry{CacheEntryState::Ready, kv.second});
            kv.second = nullptr;
            ++outLoadedCount;
        } else {
            SafeRelease(kv.second);
        }
    }
    return outLoadedCount > 0u;
}

void LoadShaderCacheAtInit(ShaderCacheState* state) noexcept {
    if (state == nullptr || state->compilerStamp == 0ULL) {
        return;
    }

    LARGE_INTEGER freq{};
    LARGE_INTEGER t0{};
    LARGE_INTEGER t1{};
    (void)QueryPerformanceFrequency(&freq);
    (void)QueryPerformanceCounter(&t0);

    try {
        const std::wstring modPath = BuildShaderCachePathInModuleDir();
        uint32_t loaded = 0u;
        bool ok = false;
        if (!modPath.empty()) {
            state->diskCachePath = modPath;
            ok = LoadShaderCacheFromFile(modPath, state->compilerStamp, state->cache, loaded);
        }
        if (!ok) {
            const std::wstring tempPath = BuildShaderCachePathInTempDir();
            if (!tempPath.empty() && tempPath != modPath) {
                if (LoadShaderCacheFromFile(tempPath, state->compilerStamp, state->cache, loaded)) {
                    state->diskCachePath = tempPath;
                    ok = true;
                }
            }
        }
        if (ok && loaded > 0u) {
            (void)QueryPerformanceCounter(&t1);
            const double ms = (freq.QuadPart > 0)
                                  ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                                     static_cast<double>(freq.QuadPart))
                                  : 0.0;
            log::Info("D3d11Helpers: loaded %u cached DXBC shader(s) from disk (%.2f ms).", loaded, ms);
        }
    } catch (...) {
        // Non-fatal: missing or unreadable cache simply falls back to HLSL compilation.
    }
}

bool WriteShaderCachePayloadToFile(
    const std::wstring& path,
    const ShaderDiskCacheHeader& hdr,
    const std::vector<uint8_t>& payload) noexcept {
    if (path.empty()) {
        return false;
    }
    std::wstring tmpPath;
    try {
        tmpPath = path + L"." + std::to_wstring(GetCurrentProcessId()) +
                  L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    } catch (...) {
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
        return false;
    }
    const bool ok =
        WriteFileExactBytes(hFile, &hdr, sizeof(hdr)) &&
        (payload.empty() || WriteFileExactBytes(hFile, payload.data(), payload.size())) &&
        FlushFileBuffers(hFile) != FALSE;
    CloseHandle(hFile);
    if (!ok) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

void SaveShaderCacheToDisk(ShaderCacheState* state) noexcept {
    if (state == nullptr || state->compilerStamp == 0ULL) {
        return;
    }

    struct ExclusiveSrwGuard {
        SRWLOCK* lock;
        explicit ExclusiveSrwGuard(SRWLOCK* l) noexcept : lock(l) { AcquireSRWLockExclusive(lock); }
        ~ExclusiveSrwGuard() noexcept { ReleaseSRWLockExclusive(lock); }
    } saveGuard(&state->diskSaveLock);

    struct SnapshotEntry {
        ShaderCacheKey key;
        ID3DBlob*      blob = nullptr;
    };

    std::vector<SnapshotEntry> snap;
    std::wstring targetPath;
    uint64_t stamp = 0ULL;

    try {
        AcquireSRWLockShared(&state->lock);
        stamp      = state->compilerStamp;
        targetPath = state->diskCachePath;
        snap.reserve(state->cache.size());
        for (const auto& kv : state->cache) {
            if (kv.second.state == CacheEntryState::Ready && kv.second.blob != nullptr) {
                if (snap.size() >= kShaderDiskCacheMaxEntries) {
                    break;
                }
                snap.push_back(SnapshotEntry{kv.first, kv.second.blob});
                snap.back().blob->AddRef();
            }
        }
        ReleaseSRWLockShared(&state->lock);
    } catch (...) {
        ReleaseSRWLockShared(&state->lock);
        for (auto& s : snap) {
            SafeRelease(s.blob);
        }
        return;
    }

    if (snap.empty()) {
        return;
    }

    std::vector<uint8_t> payload;
    uint32_t serializedCount = 0u;
    try {
        payload.reserve(snap.size() * 2048u);
        for (const auto& s : snap) {
            const SIZE_T blobSize = s.blob->GetBufferSize();
            const void*  blobPtr  = s.blob->GetBufferPointer();
            if (blobPtr == nullptr ||
                blobSize == 0u ||
                blobSize > kShaderDiskCacheMaxBlobBytes ||
                s.key.entryPoint.empty() ||
                s.key.target.empty() ||
                s.key.entryPoint.size() > 0xFFFFu ||
                s.key.target.size() > 0xFFFFu ||
                s.key.definesKey.size() > kShaderDiskCacheMaxStrBytes) {
                continue;
            }
            const size_t entryTotal =
                sizeof(ShaderDiskCacheEntryHeader) +
                s.key.entryPoint.size() +
                s.key.target.size() +
                s.key.definesKey.size() +
                blobSize;
            if (sizeof(ShaderDiskCacheHeader) + payload.size() + entryTotal > kShaderDiskCacheMaxFileBytes) {
                break;
            }

            ShaderDiskCacheEntryHeader eh{};
            eh.hashA      = s.key.hashA;
            eh.hashB      = s.key.hashB;
            eh.sourceLen  = static_cast<uint64_t>(s.key.sourceLen);
            eh.flags      = s.key.flags;
            eh.entryLen   = static_cast<uint16_t>(s.key.entryPoint.size());
            eh.targetLen  = static_cast<uint16_t>(s.key.target.size());
            eh.definesLen = static_cast<uint32_t>(s.key.definesKey.size());
            eh.blobSize   = static_cast<uint32_t>(blobSize);

            const size_t oldSize = payload.size();
            payload.resize(oldSize + entryTotal);
            uint8_t* dst = payload.data() + oldSize;
            std::memcpy(dst, &eh, sizeof(eh));
            dst += sizeof(eh);
            std::memcpy(dst, s.key.entryPoint.data(), s.key.entryPoint.size());
            dst += s.key.entryPoint.size();
            std::memcpy(dst, s.key.target.data(), s.key.target.size());
            dst += s.key.target.size();
            if (!s.key.definesKey.empty()) {
                std::memcpy(dst, s.key.definesKey.data(), s.key.definesKey.size());
                dst += s.key.definesKey.size();
            }
            std::memcpy(dst, blobPtr, blobSize);
            ++serializedCount;
        }
    } catch (...) {
        for (auto& s : snap) {
            SafeRelease(s.blob);
        }
        return;
    }

    for (auto& s : snap) {
        SafeRelease(s.blob);
    }

    if (serializedCount == 0u) {
        return;
    }

    ShaderDiskCacheHeader hdr{};
    hdr.magic         = kShaderDiskCacheMagic;
    hdr.version       = kShaderDiskCacheVersion;
    hdr.compilerStamp = stamp;
    hdr.entryCount    = serializedCount;
    hdr.reserved      = 0u;
    hdr.payloadHash   = ComputeFnv1a64(payload.data(), payload.size());

    bool saved = false;
    if (!targetPath.empty() && WriteShaderCachePayloadToFile(targetPath, hdr, payload)) {
        saved = true;
    } else {
        try {
            const std::wstring tempPath = BuildShaderCachePathInTempDir();
            if (!tempPath.empty() && tempPath != targetPath &&
                WriteShaderCachePayloadToFile(tempPath, hdr, payload)) {
                saved = true;
                AcquireSRWLockExclusive(&state->lock);
                state->diskCachePath = tempPath;
                ReleaseSRWLockExclusive(&state->lock);
            }
        } catch (...) {
            saved = false;
        }
    }

    if (saved) {
        log::Debug("D3d11Helpers: saved %u DXBC shader(s) to disk cache (%zu bytes).",
                   serializedCount,
                   sizeof(hdr) + payload.size());
    } else {
        bool logWarn = false;
        AcquireSRWLockExclusive(&state->lock);
        if (!state->saveWarned) {
            state->saveWarned = true;
            logWarn = true;
        }
        ReleaseSRWLockExclusive(&state->lock);
        if (logWarn) {
            log::Warn("D3d11Helpers: failed to persist DXBC shader cache to disk.");
        }
    }
}

SRWLOCK                         g_stateInitLock = SRWLOCK_INIT;
std::atomic<ShaderCacheState*>  g_cacheState{nullptr};

ShaderCacheState* GetOrCreateCacheState() noexcept {
    ShaderCacheState* state = g_cacheState.load(std::memory_order_acquire);
    if (state != nullptr) {
        return state;
    }
    AcquireSRWLockExclusive(&g_stateInitLock);
    state = g_cacheState.load(std::memory_order_relaxed);
    if (state == nullptr) {
        state = new (std::nothrow) ShaderCacheState();
        if (state != nullptr) {
            SYSTEM_INFO si{};
            GetSystemInfo(&si);
            state->maxWorkers = std::clamp(
                static_cast<uint32_t>(si.dwNumberOfProcessors) / 2u,
                1u,
                kMaxPrecompileWorkers);
            state->compilerStamp = ComputeD3dCompilerStamp();
            LoadShaderCacheAtInit(state);
            g_cacheState.store(state, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&g_stateInitLock);
    return state;
}

FnD3DCompile ResolveD3DCompile(const char* logTag) noexcept {
    FnD3DCompile fnCompile = nullptr;
    FnD3DReflect fnReflect = nullptr;
    if (!ResolveD3dCompilerProcs(fnCompile, fnReflect, logTag)) {
        return nullptr;
    }
    return fnCompile;
}

bool CompileHlslUncached(
    const char* tag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags,
    bool logErrors) noexcept {
    outBlob = nullptr;
    const FnD3DCompile fnCompile = ResolveD3DCompile(tag);
    if (fnCompile == nullptr) {
        return false;
    }

    ID3DBlob* errBlob = nullptr;
    const HRESULT hr = fnCompile(
        source,
        sourceLen,
        (sourceName != nullptr) ? sourceName : entryPoint,
        defines,
        nullptr,
        entryPoint,
        target,
        flags,
        0u,
        &outBlob,
        &errBlob);

    if (FAILED(hr) || outBlob == nullptr) {
        if (logErrors) {
            const char* errText = (errBlob != nullptr && errBlob->GetBufferPointer() != nullptr)
                                      ? static_cast<const char*>(errBlob->GetBufferPointer())
                                      : "(no compiler message)";
            log::Error("%s: HLSL compile failed [%s:%s (%s)] hr=0x%08lX: %s",
                       tag,
                       (sourceName != nullptr) ? sourceName : entryPoint,
                       entryPoint,
                       target,
                       static_cast<unsigned long>(hr),
                       errText);
        }
        SafeRelease(errBlob);
        SafeRelease(outBlob);
        return false;
    }

    SafeRelease(errBlob);
    return true;
}

DWORD WINAPI ShaderPrecompileWorkerProc(LPVOID param) {
    auto* state = static_cast<ShaderCacheState*>(param);
    if (state == nullptr) {
        return 0;
    }

    uint32_t localCompiled = 0u;
    uint32_t totalCompiled = 0u;
    uint32_t peakWorkers   = 0u;
    bool     shouldSave    = false;

    for (;;) {
        PrecompileJob job{};
        bool haveJob = false;

        AcquireSRWLockExclusive(&state->lock);
        while (!haveJob) {
            std::deque<PrecompileJob>* srcQueue = nullptr;
            if (!state->highQueue.empty()) {
                srcQueue = &state->highQueue;
            } else if (!state->lowQueue.empty()) {
                srcQueue = &state->lowQueue;
            } else {
                state->batchCompiledCount += localCompiled;
                if (state->activeWorkers > 0u) {
                    --state->activeWorkers;
                }
                if (state->activeWorkers == 0u) {
                    totalCompiled             = state->batchCompiledCount;
                    peakWorkers               = state->batchWorkersPeak;
                    state->batchCompiledCount = 0u;
                    state->batchWorkersPeak   = 0u;
                    if (state->diskDirty) {
                        state->diskDirty = false;
                        shouldSave       = true;
                    }
                }
                break;
            }

            job = std::move(srcQueue->front());
            srcQueue->pop_front();
            state->queuedKeys.erase(job.key);

            if (state->cache.find(job.key) != state->cache.end()) {
                // Already compiled or currently compiling on another thread.
                continue;
            }
            state->cache.emplace(job.key, CacheEntry{CacheEntryState::InProgress, nullptr});
            ++state->busyWorkers;
            haveJob = true;
        }
        ReleaseSRWLockExclusive(&state->lock);

        if (!haveJob) {
            break;
        }

        std::vector<D3D_SHADER_MACRO> macroStorage;
        const D3D_SHADER_MACRO* definesPtr = nullptr;
        if (!job.defines.empty()) {
            macroStorage.reserve(job.defines.size() + 1u);
            for (const auto& kv : job.defines) {
                macroStorage.push_back(D3D_SHADER_MACRO{kv.first.c_str(), kv.second.c_str()});
            }
            macroStorage.push_back(D3D_SHADER_MACRO{nullptr, nullptr});
            definesPtr = macroStorage.data();
        }

        ID3DBlob* blob = nullptr;
        const bool ok = CompileHlslUncached(
            job.logTag.c_str(),
            job.source.data(),
            job.source.size(),
            job.sourceName.c_str(),
            job.entryPoint.c_str(),
            job.target.c_str(),
            blob,
            definesPtr,
            job.flags,
            /*logErrors=*/false);

        AcquireSRWLockExclusive(&state->lock);
        if (state->busyWorkers > 0u) {
            --state->busyWorkers;
        }
        if (ok && blob != nullptr) {
            CacheEntry& entry = state->cache[job.key];
            SafeRelease(entry.blob);
            entry.blob       = blob;
            entry.state      = CacheEntryState::Ready;
            state->diskDirty = true;
            ++localCompiled;
        } else {
            SafeRelease(blob);
            state->cache.erase(job.key);
        }
        WakeAllConditionVariable(&state->cv);
        ReleaseSRWLockExclusive(&state->lock);
    }

    if (totalCompiled > 0u) {
        log::Info("D3d11Helpers: background precompiled %u HLSL shader(s) into DXBC cache (%u worker(s)).",
                  totalCompiled,
                  peakWorkers);
    }
    if (shouldSave) {
        SaveShaderCacheToDisk(state);
    }
    return 0;
}

} // namespace

bool ResolveD3dCompilerProcs(
    FnD3DCompile& outCompile,
    FnD3DReflect& outReflect,
    const char* logTag) noexcept {
    AcquireSRWLockShared(&g_compilerLock);
    outCompile = g_fnD3DCompile;
    outReflect = g_fnD3DReflect;
    ReleaseSRWLockShared(&g_compilerLock);
    if (outCompile != nullptr) {
        return true;
    }

    AcquireSRWLockExclusive(&g_compilerLock);
    if (g_fnD3DCompile != nullptr) {
        outCompile = g_fnD3DCompile;
        outReflect = g_fnD3DReflect;
        ReleaseSRWLockExclusive(&g_compilerLock);
        return true;
    }

    static constexpr const wchar_t* kCompilerDlls[] = {
        L"d3dcompiler_47.dll",
        L"d3dcompiler_46.dll",
        L"d3dcompiler_43.dll",
    };

    for (const wchar_t* dll : kCompilerDlls) {
        HMODULE mod = GetModuleHandleW(dll);
        bool loadedHere = false;
        if (mod == nullptr) {
            mod = LoadLibraryW(dll);
            loadedHere = (mod != nullptr);
        }
        if (mod != nullptr) {
            auto compileFn = reinterpret_cast<FnD3DCompile>(GetProcAddress(mod, "D3DCompile"));
            auto reflectFn = reinterpret_cast<FnD3DReflect>(GetProcAddress(mod, "D3DReflect"));
            if (compileFn != nullptr) {
                // Intentionally keep the compiler module loaded for process lifetime so
                // subsystem shutdown under DLL_PROCESS_DETACH never calls FreeLibrary.
                g_fnD3DCompile = compileFn;
                g_fnD3DReflect = reflectFn;
                outCompile     = compileFn;
                outReflect     = reflectFn;
                ReleaseSRWLockExclusive(&g_compilerLock);
                return true;
            }
            if (loadedHere) {
                FreeLibrary(mod);
            }
        }
    }

    ReleaseSRWLockExclusive(&g_compilerLock);
    outCompile = nullptr;
    outReflect = nullptr;
    log::Error("%s: unable to locate D3DCompile in d3dcompiler_47/46/43.dll (err=%lu).",
               (logTag != nullptr) ? logTag : "D3d11Helpers",
               GetLastError());
    return false;
}

bool CompileHlslShader(
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outBlob = nullptr;
    const char* tag = (logTag != nullptr) ? logTag : "D3d11Helpers";
    if (source == nullptr || sourceLen == 0u || entryPoint == nullptr || target == nullptr) {
        return false;
    }

    ShaderCacheState* state = GetOrCreateCacheState();
    if (state == nullptr) {
        return CompileHlslUncached(tag, source, sourceLen, sourceName, entryPoint, target, outBlob, defines, flags, true);
    }

    ShaderCacheKey key{};
    try {
        key = MakeShaderCacheKey(source, sourceLen, entryPoint, target, defines, flags);
    } catch (...) {
        return CompileHlslUncached(tag, source, sourceLen, sourceName, entryPoint, target, outBlob, defines, flags, true);
    }

    bool needCompile = false;
    AcquireSRWLockExclusive(&state->lock);
    for (;;) {
        auto it = state->cache.find(key);
        if (it != state->cache.end()) {
            if (it->second.state == CacheEntryState::Ready && it->second.blob != nullptr) {
                outBlob = it->second.blob;
                outBlob->AddRef();
                ReleaseSRWLockExclusive(&state->lock);
                return true;
            }
            if (it->second.state == CacheEntryState::InProgress) {
                SleepConditionVariableSRW(&state->cv, &state->lock, INFINITE, 0);
                continue;
            }
            state->cache.erase(it);
        }
        try {
            state->cache.emplace(key, CacheEntry{CacheEntryState::InProgress, nullptr});
            needCompile = true;
        } catch (...) {
            needCompile = false;
        }
        break;
    }
    ReleaseSRWLockExclusive(&state->lock);

    if (!needCompile) {
        return CompileHlslUncached(tag, source, sourceLen, sourceName, entryPoint, target, outBlob, defines, flags, true);
    }

    ID3DBlob* compiledBlob = nullptr;
    const bool ok = CompileHlslUncached(
        tag, source, sourceLen, sourceName, entryPoint, target, compiledBlob, defines, flags, true);

    bool shouldSave = false;
    AcquireSRWLockExclusive(&state->lock);
    if (ok && compiledBlob != nullptr) {
        CacheEntry& entry = state->cache[key];
        SafeRelease(entry.blob);
        entry.blob = compiledBlob;
        entry.blob->AddRef(); // cache owns one reference; caller receives compiledBlob
        entry.state      = CacheEntryState::Ready;
        state->diskDirty = true;
        if (state->activeWorkers == 0u) {
            state->diskDirty = false;
            shouldSave       = true;
        }
        outBlob = compiledBlob;
    } else {
        SafeRelease(compiledBlob);
        state->cache.erase(key);
    }
    WakeAllConditionVariable(&state->cv);
    ReleaseSRWLockExclusive(&state->lock);
    if (shouldSave) {
        SaveShaderCacheToDisk(state);
    }
    return ok;
}

void PrecompileHlslShaderAsync(
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags,
    bool highPriority) noexcept {
    if (source == nullptr || sourceLen == 0u || entryPoint == nullptr || target == nullptr) {
        return;
    }

    ShaderCacheState* state = GetOrCreateCacheState();
    if (state == nullptr) {
        return;
    }

    PrecompileJob job{};
    try {
        job.key        = MakeShaderCacheKey(source, sourceLen, entryPoint, target, defines, flags);
        job.logTag     = (logTag != nullptr) ? logTag : "D3d11Helpers";
        job.source.assign(source, sourceLen);
        job.sourceName = (sourceName != nullptr) ? sourceName : entryPoint;
        job.entryPoint = entryPoint;
        job.target     = target;
        job.flags      = flags;
        if (defines != nullptr) {
            for (const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m) {
                job.defines.emplace_back(m->Name, (m->Definition != nullptr) ? m->Definition : "");
            }
        }
    } catch (...) {
        return;
    }

    bool spawnWorker = false;

    AcquireSRWLockExclusive(&state->lock);
    if (state->cache.find(job.key) == state->cache.end() &&
        state->queuedKeys.find(job.key) == state->queuedKeys.end()) {
        try {
            state->queuedKeys.insert(job.key);
            if (highPriority) {
                state->highQueue.push_back(std::move(job));
            } else {
                state->lowQueue.push_back(std::move(job));
            }
            const size_t pendingJobs = state->highQueue.size() + state->lowQueue.size();
            const size_t startingWorkers = (state->activeWorkers > state->busyWorkers)
                                               ? static_cast<size_t>(state->activeWorkers - state->busyWorkers)
                                               : 0u;
            if (state->activeWorkers < state->maxWorkers && startingWorkers < pendingJobs) {
                ++state->activeWorkers;
                if (state->activeWorkers > state->batchWorkersPeak) {
                    state->batchWorkersPeak = state->activeWorkers;
                }
                spawnWorker = true;
            }
        } catch (...) {
            // Non-fatal: foreground CompileHlslShader will still compile on demand.
        }
    }
    ReleaseSRWLockExclusive(&state->lock);

    if (spawnWorker) {
        // Use normal priority so precompilation finishes during early boot before the
        // first frame touches these shaders. The module is pinned for process lifetime.
        HANDLE hThread = CreateThread(nullptr, 0, &ShaderPrecompileWorkerProc, state, 0, nullptr);
        if (hThread != nullptr) {
            CloseHandle(hThread);
        } else {
            AcquireSRWLockExclusive(&state->lock);
            if (state->activeWorkers > 0u) {
                --state->activeWorkers;
            }
            if (state->activeWorkers == 0u) {
                state->batchCompiledCount = 0u;
                state->batchWorkersPeak   = 0u;
            }
            ReleaseSRWLockExclusive(&state->lock);
        }
    }
}

bool CompileHlslShaderWithPrefix(
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outBlob = nullptr;
    if (body == nullptr || bodyLen == 0u) {
        return false;
    }
    if (prefix == nullptr || prefixLen == 0u) {
        return CompileHlslShader(logTag, body, bodyLen, sourceName, entryPoint, target, outBlob, defines, flags);
    }
    try {
        std::string combined;
        combined.reserve(prefixLen + bodyLen);
        combined.append(prefix, prefixLen);
        combined.append(body, bodyLen);
        return CompileHlslShader(
            logTag, combined.data(), combined.size(), sourceName, entryPoint, target, outBlob, defines, flags);
    } catch (...) {
        return false;
    }
}

void PrecompileHlslShaderWithPrefixAsync(
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags,
    bool highPriority) noexcept {
    if (body == nullptr || bodyLen == 0u) {
        return;
    }
    if (prefix == nullptr || prefixLen == 0u) {
        PrecompileHlslShaderAsync(logTag, body, bodyLen, sourceName, entryPoint, target, defines, flags, highPriority);
        return;
    }
    try {
        std::string combined;
        combined.reserve(prefixLen + bodyLen);
        combined.append(prefix, prefixLen);
        combined.append(body, bodyLen);
        PrecompileHlslShaderAsync(
            logTag, combined.data(), combined.size(), sourceName, entryPoint, target, defines, flags, highPriority);
    } catch (...) {
    }
}

bool CompileAndCreateVertexShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11VertexShader*& outVs,
    ID3DBlob** outBlob,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outVs = nullptr;
    if (outBlob != nullptr) {
        *outBlob = nullptr;
    }
    if (dev == nullptr) {
        return false;
    }
    ID3DBlob* blob = nullptr;
    if (!CompileHlslShader(logTag, source, sourceLen, sourceName, entryPoint, "vs_5_0", blob, defines, flags)) {
        return false;
    }
    const bool ok = SUCCEEDED(dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outVs)) &&
                    (outVs != nullptr);
    if (ok && outBlob != nullptr) {
        *outBlob = blob;
    } else {
        SafeRelease(blob);
    }
    if (!ok) {
        SafeRelease(outVs);
    }
    return ok;
}

bool CompileAndCreateVertexShaderWithPrefix(
    ID3D11Device* dev,
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11VertexShader*& outVs,
    ID3DBlob** outBlob,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outVs = nullptr;
    if (outBlob != nullptr) {
        *outBlob = nullptr;
    }
    if (dev == nullptr) {
        return false;
    }
    ID3DBlob* blob = nullptr;
    if (!CompileHlslShaderWithPrefix(logTag, prefix, prefixLen, body, bodyLen, sourceName, entryPoint, "vs_5_0", blob, defines, flags)) {
        return false;
    }
    const bool ok = SUCCEEDED(dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outVs)) &&
                    (outVs != nullptr);
    if (ok && outBlob != nullptr) {
        *outBlob = blob;
    } else {
        SafeRelease(blob);
    }
    if (!ok) {
        SafeRelease(outVs);
    }
    return ok;
}

bool CompileAndCreatePixelShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11PixelShader*& outPs,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outPs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    ID3DBlob* blob = nullptr;
    if (!CompileHlslShader(logTag, source, sourceLen, sourceName, entryPoint, "ps_5_0", blob, defines, flags)) {
        return false;
    }
    const bool ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outPs)) &&
                    (outPs != nullptr);
    SafeRelease(blob);
    if (!ok) {
        SafeRelease(outPs);
    }
    return ok;
}

bool CompileAndCreatePixelShaderWithPrefix(
    ID3D11Device* dev,
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11PixelShader*& outPs,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outPs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    ID3DBlob* blob = nullptr;
    if (!CompileHlslShaderWithPrefix(logTag, prefix, prefixLen, body, bodyLen, sourceName, entryPoint, "ps_5_0", blob, defines, flags)) {
        return false;
    }
    const bool ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outPs)) &&
                    (outPs != nullptr);
    SafeRelease(blob);
    if (!ok) {
        SafeRelease(outPs);
    }
    return ok;
}

bool CompileAndCreateComputeShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11ComputeShader*& outCs,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outCs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    ID3DBlob* blob = nullptr;
    if (!CompileHlslShader(logTag, source, sourceLen, sourceName, entryPoint, "cs_5_0", blob, defines, flags)) {
        return false;
    }
    const bool ok = SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outCs)) &&
                    (outCs != nullptr);
    SafeRelease(blob);
    if (!ok) {
        SafeRelease(outCs);
    }
    return ok;
}

bool CompileAndCreateComputeShaderWithPrefix(
    ID3D11Device* dev,
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11ComputeShader*& outCs,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outCs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    ID3DBlob* blob = nullptr;
    if (!CompileHlslShaderWithPrefix(logTag, prefix, prefixLen, body, bodyLen, sourceName, entryPoint, "cs_5_0", blob, defines, flags)) {
        return false;
    }
    const bool ok = SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outCs)) &&
                    (outCs != nullptr);
    SafeRelease(blob);
    if (!ok) {
        SafeRelease(outCs);
    }
    return ok;
}

bool CreateDynamicConstantBuffer(
    ID3D11Device* dev,
    uint32_t byteWidth,
    ID3D11Buffer*& outBuf) noexcept {
    outBuf = nullptr;
    if (dev == nullptr || byteWidth == 0u) {
        return false;
    }
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth      = (byteWidth + 15u) & ~15u;
    desc.Usage          = D3D11_USAGE_DYNAMIC;
    desc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&desc, nullptr, &outBuf)) && (outBuf != nullptr);
}

bool CreateTex2dRtSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11RenderTargetView*& outRtv,
    ID3D11ShaderResourceView*& outSrv,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* srvDesc) noexcept {
    outTex = nullptr;
    outRtv = nullptr;
    outSrv = nullptr;
    if (dev == nullptr || width == 0u || height == 0u) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = format;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) ||
        FAILED(dev->CreateRenderTargetView(outTex, nullptr, &outRtv)) ||
        FAILED(dev->CreateShaderResourceView(outTex, srvDesc, &outSrv))) {
        SafeRelease(outSrv);
        SafeRelease(outRtv);
        SafeRelease(outTex);
        return false;
    }
    return true;
}

bool CreateTex2dUavSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11UnorderedAccessView*& outUav,
    ID3D11ShaderResourceView*& outSrv,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* srvDesc,
    const D3D11_UNORDERED_ACCESS_VIEW_DESC* uavDesc) noexcept {
    outTex = nullptr;
    outUav = nullptr;
    outSrv = nullptr;
    if (dev == nullptr || width == 0u || height == 0u) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = format;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) ||
        FAILED(dev->CreateUnorderedAccessView(outTex, uavDesc, &outUav)) ||
        FAILED(dev->CreateShaderResourceView(outTex, srvDesc, &outSrv))) {
        SafeRelease(outSrv);
        SafeRelease(outUav);
        SafeRelease(outTex);
        return false;
    }
    return true;
}

bool CreateTex2dSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11ShaderResourceView*& outSrv) noexcept {
    outTex = nullptr;
    outSrv = nullptr;
    if (dev == nullptr || width == 0u || height == 0u) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = format;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) ||
        FAILED(dev->CreateShaderResourceView(outTex, nullptr, &outSrv))) {
        SafeRelease(outSrv);
        SafeRelease(outTex);
        return false;
    }
    return true;
}

bool QueryTexture2DDesc(ID3D11Resource* res, D3D11_TEXTURE2D_DESC& outDesc) noexcept {
    outDesc = D3D11_TEXTURE2D_DESC{};
    if (res == nullptr) {
        return false;
    }
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        return false;
    }
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) || tex == nullptr) {
        SafeRelease(tex);
        return false;
    }
    tex->GetDesc(&outDesc);
    tex->Release();
    return true;
}

bool CreateClampSampler(
    ID3D11Device* dev,
    bool linear,
    ID3D11SamplerState*& outSamp) noexcept {
    outSamp = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    return SUCCEEDED(dev->CreateSamplerState(&sd, &outSamp)) && (outSamp != nullptr);
}

bool CreateDepthStencilState(
    ID3D11Device* dev,
    bool depthEnable,
    D3D11_DEPTH_WRITE_MASK writeMask,
    D3D11_COMPARISON_FUNC func,
    ID3D11DepthStencilState*& outDss) noexcept {
    outDss = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable    = depthEnable ? TRUE : FALSE;
    dd.DepthWriteMask = writeMask;
    dd.DepthFunc      = func;
    return SUCCEEDED(dev->CreateDepthStencilState(&dd, &outDss)) && (outDss != nullptr);
}

bool CreateOpaqueBlendState(
    ID3D11Device* dev,
    ID3D11BlendState*& outBs,
    uint32_t rtCount) noexcept {
    outBs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_BLEND_DESC bd{};
    const uint32_t count = (rtCount > 8u) ? 8u : rtCount;
    for (uint32_t i = 0u; i < count; ++i) {
        bd.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    }
    return SUCCEEDED(dev->CreateBlendState(&bd, &outBs)) && (outBs != nullptr);
}

bool CreateCullNoneRasterizerState(
    ID3D11Device* dev,
    bool depthClipEnable,
    ID3D11RasterizerState*& outRs,
    int depthBias,
    float depthBiasClamp,
    float slopeScaledDepthBias) noexcept {
    outRs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode             = D3D11_FILL_SOLID;
    rd.CullMode             = D3D11_CULL_NONE;
    rd.DepthBias            = depthBias;
    rd.DepthBiasClamp       = depthBiasClamp;
    rd.SlopeScaledDepthBias = slopeScaledDepthBias;
    rd.DepthClipEnable      = depthClipEnable ? TRUE : FALSE;
    return SUCCEEDED(dev->CreateRasterizerState(&rd, &outRs)) && (outRs != nullptr);
}

bool FullscreenPassStates::Create(ID3D11Device* dev, bool depthClipEnable) noexcept {
    Release();
    if (!CreateCullNoneRasterizerState(dev, depthClipEnable, rs) ||
        !CreateDepthStencilState(dev, false, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS, dss) ||
        !CreateOpaqueBlendState(dev, bs, 1u)) {
        Release();
        return false;
    }
    return true;
}

void FullscreenPassStates::Release() noexcept {
    SafeRelease(bs);
    SafeRelease(dss);
    SafeRelease(rs);
}

void MulMat4d(const double A[4][4], const double B[4][4], double C[4][4]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            C[r][c] = A[r][0] * B[0][c] +
                      A[r][1] * B[1][c] +
                      A[r][2] * B[2][c] +
                      A[r][3] * B[3][c];
        }
    }
}

bool InvertMat4d(const double inM[4][4], double outInv[4][4]) noexcept {
    double aug[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            aug[r][c]     = inM[r][c];
            aug[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }

    for (int col = 0; col < 4; ++col) {
        int pivotRow = col;
        double maxAbs = std::fabs(aug[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            const double v = std::fabs(aug[r][col]);
            if (v > maxAbs) {
                maxAbs = v;
                pivotRow = r;
            }
        }
        if (!(maxAbs > 1e-12) || !std::isfinite(maxAbs)) {
            return false;
        }
        if (pivotRow != col) {
            for (int c = 0; c < 8; ++c) {
                std::swap(aug[col][c], aug[pivotRow][c]);
            }
        }
        const double invPivot = 1.0 / aug[col][col];
        for (int c = 0; c < 8; ++c) {
            aug[col][c] *= invPivot;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == col) {
                continue;
            }
            const double factor = aug[r][col];
            if (factor != 0.0) {
                for (int c = 0; c < 8; ++c) {
                    aug[r][c] -= factor * aug[col][c];
                }
            }
        }
    }

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (!std::isfinite(aug[r][c + 4])) {
                return false;
            }
            outInv[r][c] = aug[r][c + 4];
        }
    }
    return true;
}

} // namespace ru::display
