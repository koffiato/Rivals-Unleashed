// SPDX-License-Identifier: MIT
#include "display/D3d11Helpers.h"

#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ru::display {
namespace {

using FnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

SRWLOCK      g_compilerLock = SRWLOCK_INIT;
FnD3DCompile g_fnD3DCompile = nullptr;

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

struct ShaderCacheState {
    SRWLOCK            lock = SRWLOCK_INIT;
    CONDITION_VARIABLE cv   = CONDITION_VARIABLE_INIT;
    std::unordered_map<ShaderCacheKey, CacheEntry, ShaderCacheKeyHash> cache;
    std::unordered_set<ShaderCacheKey, ShaderCacheKeyHash>             queuedKeys;
    std::deque<PrecompileJob> highQueue;
    std::deque<PrecompileJob> lowQueue;
    uint32_t                  activeWorkers      = 0u;
    uint32_t                  busyWorkers        = 0u;
    uint32_t                  maxWorkers         = 1u;
    uint32_t                  batchWorkersPeak   = 0u;
    uint32_t                  batchCompiledCount = 0u;
};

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
            g_cacheState.store(state, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&g_stateInitLock);
    return state;
}

FnD3DCompile ResolveD3DCompile(const char* logTag) noexcept {
    AcquireSRWLockShared(&g_compilerLock);
    FnD3DCompile fn = g_fnD3DCompile;
    ReleaseSRWLockShared(&g_compilerLock);
    if (fn != nullptr) {
        return fn;
    }

    AcquireSRWLockExclusive(&g_compilerLock);
    if (g_fnD3DCompile != nullptr) {
        fn = g_fnD3DCompile;
        ReleaseSRWLockExclusive(&g_compilerLock);
        return fn;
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
            auto resolved = reinterpret_cast<FnD3DCompile>(GetProcAddress(mod, "D3DCompile"));
            if (resolved != nullptr) {
                // Intentionally keep the compiler module loaded for process lifetime so
                // subsystem shutdown under DLL_PROCESS_DETACH never calls FreeLibrary.
                g_fnD3DCompile = resolved;
                ReleaseSRWLockExclusive(&g_compilerLock);
                return resolved;
            }
            if (loadedHere) {
                FreeLibrary(mod);
            }
        }
    }

    ReleaseSRWLockExclusive(&g_compilerLock);
    log::Error("%s: unable to locate D3DCompile in d3dcompiler_47/46/43.dll (err=%lu).",
               (logTag != nullptr) ? logTag : "D3d11Helpers",
               GetLastError());
    return nullptr;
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
            entry.blob  = blob;
            entry.state = CacheEntryState::Ready;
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
    return 0;
}

} // namespace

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

    AcquireSRWLockExclusive(&state->lock);
    if (ok && compiledBlob != nullptr) {
        CacheEntry& entry = state->cache[key];
        SafeRelease(entry.blob);
        entry.blob = compiledBlob;
        entry.blob->AddRef(); // cache owns one reference; caller receives compiledBlob
        entry.state = CacheEntryState::Ready;
        outBlob     = compiledBlob;
    } else {
        SafeRelease(compiledBlob);
        state->cache.erase(key);
    }
    WakeAllConditionVariable(&state->cv);
    ReleaseSRWLockExclusive(&state->lock);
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

} // namespace ru::display
