// SPDX-License-Identifier: MIT
#include "frostbite/ShaderSystemFix.h"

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
#include <vector>

namespace ru::frostbite {
namespace {

constexpr uintptr_t kAddrUpdateSurfaceSolutionsBegin = 0x14060B010ULL;
constexpr uintptr_t kAddrUpdateSurfaceSolutionsEnd   = 0x14060B0B5ULL;
constexpr uintptr_t kAddrPruneUnusedDbsBegin         = 0x140608980ULL;
constexpr uintptr_t kAddrPruneUnusedDbsEnd           = 0x140608997ULL;
constexpr uintptr_t kAddrCreateSurfaceByNameBegin    = 0x140601E90ULL;
constexpr uintptr_t kAddrCreateSurfaceByNameEnd      = 0x140602008ULL;
constexpr uintptr_t kAddrRemoveSurfaceShaderBegin    = 0x1406088D0ULL;
constexpr uintptr_t kAddrRemoveSurfaceShaderEnd      = 0x140608974ULL;
constexpr uintptr_t kAddrBuildSurfaceSolutionsBegin  = 0x14060BAF0ULL;
constexpr uintptr_t kAddrBuildSurfaceSolutionsEnd    = 0x14060BF7DULL;
constexpr uintptr_t kAddrMutexLock                   = 0x140162FC0ULL;
constexpr uintptr_t kAddrMutexUnlock                 = 0x140164890ULL;

constexpr size_t   kOffDatabasesBegin    = 0x018ULL;
constexpr size_t   kOffDatabasesEnd      = 0x020ULL;
constexpr size_t   kOffSurfaceTreeHeader = 0x040ULL;
constexpr size_t   kOffSurfaceTreeRoot   = 0x050ULL;
constexpr size_t   kOffSurfaceTreeCount  = 0x058ULL;
constexpr size_t   kOffSurfacesValid     = 0x098ULL;
constexpr size_t   kOffGeometriesValid   = 0x099ULL;
constexpr size_t   kOffShaderSysMutex    = 0x190ULL;

constexpr size_t   kOffDbBuckets         = 0x018ULL;
constexpr size_t   kOffDbBucketCount     = 0x020ULL;
constexpr size_t   kOffDbNodeNext        = 0x090ULL;
constexpr size_t   kOffSurfaceNameHash   = 0x010ULL;

constexpr size_t   kOffRbRight           = 0x000ULL;
constexpr size_t   kOffRbLeft            = 0x008ULL;
constexpr size_t   kOffRbKey             = 0x018ULL;
constexpr size_t   kOffRbValue           = 0x020ULL;

constexpr uint32_t kMaxDbBuckets         = 0x100000u;
constexpr uint32_t kMaxDbNodes           = 0x100000u;
constexpr uint32_t kMaxRbDepth           = 64u;

using FnBuildSurfaceSolutions = void(__fastcall*)(void* shaderSystem, void* surfaceShader);
using FnMutexOp               = void(__fastcall*)(void* mutex);
using FnDbAddRef              = int32_t(__fastcall*)(void* db);
using FnDbRelease             = int32_t(__fastcall*)(void* db);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_updateSolutionsHook{};
ru::NoDestruct<SafetyHookInline> g_pruneDbsHook{};
ru::NoDestruct<SafetyHookInline> g_createByNameHook{};
ru::NoDestruct<SafetyHookInline> g_removeShaderHook{};
std::atomic<uint32_t>            g_activeShaderSysCalls{0u};

// All tracking state below is guarded by ShaderSystem::m_mutex (recursive CRITICAL_SECTION at +0x190).
uintptr_t                             g_trackedShaderSys    = 0ULL;
bool                                  g_initialized         = false;
bool                                  g_forceFullRebuild    = false;
uint32_t                              g_trackedSurfaceCount = 0u;
ru::NoDestruct<std::vector<uintptr_t>> g_trackedDbs{};
ru::NoDestruct<std::vector<uint32_t>>  g_dirtyHashes{};

class ScopedShaderSystemLock {
public:
    explicit ScopedShaderSystemLock(void* shaderSystem) noexcept {
        if (shaderSystem != nullptr && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(shaderSystem))) {
            m_mutex = static_cast<uint8_t*>(shaderSystem) + kOffShaderSysMutex;
            reinterpret_cast<FnMutexOp>(kAddrMutexLock)(m_mutex);
        }
    }
    ~ScopedShaderSystemLock() noexcept {
        if (m_mutex != nullptr) {
            reinterpret_cast<FnMutexOp>(kAddrMutexUnlock)(m_mutex);
        }
    }
    ScopedShaderSystemLock(const ScopedShaderSystemLock&) = delete;
    ScopedShaderSystemLock& operator=(const ScopedShaderSystemLock&) = delete;

private:
    void* m_mutex = nullptr;
};

void ResetTrackingState() noexcept {
    g_trackedShaderSys    = 0ULL;
    g_initialized         = false;
    g_forceFullRebuild    = false;
    g_trackedSurfaceCount = 0u;
    g_trackedDbs->clear();
    g_dirtyHashes->clear();
}

bool ContainsDb(const std::vector<uintptr_t>& vec, uintptr_t dbAddr) noexcept {
    return std::find(vec.begin(), vec.end(), dbAddr) != vec.end();
}

bool ContainsDbRange(const uintptr_t* begin, const uintptr_t* end, uintptr_t dbAddr) noexcept {
    return std::find(begin, end, dbAddr) != end;
}

bool ReadLiveDbSlice(uintptr_t selfAddr, const uintptr_t*& outBegin, const uintptr_t*& outEnd) noexcept {
    uintptr_t begPtr = 0ULL;
    uintptr_t endPtr = 0ULL;
    if (!ru::seh::SafeReadPtr(selfAddr + kOffDatabasesBegin, begPtr) ||
        !ru::seh::SafeReadPtr(selfAddr + kOffDatabasesEnd, endPtr) ||
        endPtr < begPtr) {
        return false;
    }
    const uintptr_t span = endPtr - begPtr;
    if ((span % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    if (span > 0u && !ru::seh::IsPlausibleUserPtr(begPtr)) {
        return false;
    }
    outBegin = reinterpret_cast<const uintptr_t*>(begPtr);
    outEnd   = reinterpret_cast<const uintptr_t*>(endPtr);
    return true;
}

bool CollectDatabaseSurfaceHashes(uintptr_t dbAddr, std::vector<uint32_t>& outHashes) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(dbAddr)) {
        return false;
    }
    uintptr_t bucketsPtr = 0ULL;
    uint32_t  bucketCount = 0u;
    if (!ru::seh::SafeReadPtr(dbAddr + kOffDbBuckets, bucketsPtr) ||
        !ru::seh::SafeReadU32(dbAddr + kOffDbBucketCount, bucketCount) ||
        bucketCount > kMaxDbBuckets) {
        return false;
    }
    if (bucketCount == 0u) {
        return true;
    }
    if (!ru::seh::IsPlausibleUserPtr(bucketsPtr)) {
        return false;
    }

    uint32_t visited = 0u;
    for (uint32_t b = 0u; b < bucketCount; ++b) {
        uintptr_t node = 0ULL;
        if (!ru::seh::SafeReadPtr(bucketsPtr + static_cast<size_t>(b) * sizeof(uintptr_t), node)) {
            return false;
        }
        while (node != 0ULL) {
            if (++visited > kMaxDbNodes || !ru::seh::IsPlausibleUserPtr(node)) {
                return false;
            }
            uint32_t nameHash = 0u;
            uintptr_t nextNode = 0ULL;
            if (!ru::seh::SafeReadU32(node, nameHash) ||
                !ru::seh::SafeReadPtr(node + kOffDbNodeNext, nextNode)) {
                return false;
            }
            outHashes.push_back(nameHash);
            node = nextNode;
        }
    }
    return true;
}

void* FindSurfaceShaderByHash(uintptr_t selfAddr, uint32_t key) noexcept {
    const uintptr_t header = selfAddr + kOffSurfaceTreeHeader;
    uintptr_t rootRaw = 0ULL;
    if (!ru::seh::SafeReadPtr(selfAddr + kOffSurfaceTreeRoot, rootRaw)) {
        return nullptr;
    }
    uintptr_t node = rootRaw & ~1ULL;
    uintptr_t best = header;

    for (uint32_t depth = 0u; depth < kMaxRbDepth && node != 0ULL; ++depth) {
        if (!ru::seh::IsPlausibleUserPtr(node)) {
            return nullptr;
        }
        uint32_t nodeKey = 0u;
        if (!ru::seh::SafeReadU32(node + kOffRbKey, nodeKey)) {
            return nullptr;
        }
        uintptr_t next = 0ULL;
        if (nodeKey < key) {
            if (!ru::seh::SafeReadPtr(node + kOffRbRight, next)) {
                return nullptr;
            }
        } else {
            best = node;
            if (!ru::seh::SafeReadPtr(node + kOffRbLeft, next)) {
                return nullptr;
            }
        }
        node = next;
    }

    if (best == header || !ru::seh::IsPlausibleUserPtr(best)) {
        return nullptr;
    }
    uint32_t bestKey = 0u;
    uintptr_t shaderPtr = 0ULL;
    if (!ru::seh::SafeReadU32(best + kOffRbKey, bestKey) || bestKey != key) {
        return nullptr;
    }
    if (!ru::seh::SafeReadPtr(best + kOffRbValue, shaderPtr)) {
        return nullptr;
    }
    return reinterpret_cast<void*>(shaderPtr);
}

void* __fastcall Hooked_CreateSurfaceShaderByName(void* self, void* arena, const char* name) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeShaderSysCalls);
    ScopedShaderSystemLock lock(self);

    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    uint32_t before = 0u;
    const bool haveBefore = ru::seh::IsPlausibleUserPtr(selfAddr) &&
                            ru::seh::SafeReadU32(selfAddr + kOffSurfaceTreeCount, before);

    void* shader = g_createByNameHook->call<void*>(self, arena, name);

    uint32_t after = 0u;
    if (haveBefore && g_initialized && g_trackedShaderSys == selfAddr &&
        ru::seh::SafeReadU32(selfAddr + kOffSurfaceTreeCount, after) &&
        after > before) {
        g_trackedSurfaceCount += (after - before);
        uint32_t hash = 0u;
        if (shader != nullptr &&
            ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(shader) + kOffSurfaceNameHash, hash)) {
            g_dirtyHashes->push_back(hash);
        } else {
            g_forceFullRebuild = true;
        }
    }
    return shader;
}

void __fastcall Hooked_RemoveSurfaceShader(void* self, void* shader) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeShaderSysCalls);
    ScopedShaderSystemLock lock(self);

    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    uint32_t before = 0u;
    const bool haveBefore = ru::seh::IsPlausibleUserPtr(selfAddr) &&
                            ru::seh::SafeReadU32(selfAddr + kOffSurfaceTreeCount, before);

    g_removeShaderHook->call<void>(self, shader);

    uint32_t after = 0u;
    if (haveBefore && g_initialized && g_trackedShaderSys == selfAddr &&
        ru::seh::SafeReadU32(selfAddr + kOffSurfaceTreeCount, after) &&
        after < before) {
        const uint32_t removed = before - after;
        g_trackedSurfaceCount = (g_trackedSurfaceCount >= removed) ? (g_trackedSurfaceCount - removed) : 0u;
    }
}

void __fastcall Hooked_PruneUnusedDatabases(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeShaderSysCalls);
    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return;
    }

    // Collect final releases while holding m_mutex, then invoke release() outside the lock so
    // DxShaderDatabase::unloadResources cannot invert lock order with TextureManager or DX11.
    struct PendingDbRelease {
        void*       db      = nullptr;
        FnDbRelease release = nullptr;
    };
    std::vector<PendingDbRelease> toRelease;

    {
        // Hold m_mutex while scanning/mutating m_databases to prevent races with worker-thread addDatabase.
        ScopedShaderSystemLock lock(self);

        uintptr_t* beginPtr = nullptr;
        uintptr_t* endPtr   = nullptr;
        if (!ru::seh::SafeReadPtr(selfAddr + kOffDatabasesBegin, reinterpret_cast<uintptr_t&>(beginPtr)) ||
            !ru::seh::SafeReadPtr(selfAddr + kOffDatabasesEnd, reinterpret_cast<uintptr_t&>(endPtr)) ||
            endPtr < beginPtr) {
            return;
        }

        uintptr_t* cur = beginPtr;
        while (cur < endPtr) {
            const uintptr_t dbAddr = *cur;
            if (!ru::seh::IsPlausibleUserPtr(dbAddr)) {
                ++cur;
                continue;
            }
            uintptr_t vtbl = 0ULL;
            if (!ru::seh::SafeReadPtr(dbAddr, vtbl) || !ru::seh::IsPlausibleUserPtr(vtbl)) {
                ++cur;
                continue;
            }
            auto* dbObj  = reinterpret_cast<void*>(dbAddr);
            auto addRef  = *reinterpret_cast<FnDbAddRef*>(vtbl + 0x08ULL);
            auto release = *reinterpret_cast<FnDbRelease*>(vtbl + 0x10ULL);
            if (!addRef || !release) {
                ++cur;
                continue;
            }

            (void)addRef(dbObj);
            const int32_t refs = release(dbObj);
            if (refs == 1) {
                if (g_initialized && g_trackedShaderSys == selfAddr) {
                    if (!CollectDatabaseSurfaceHashes(dbAddr, *g_dirtyHashes)) {
                        g_forceFullRebuild = true;
                    }
                    auto it = std::find(g_trackedDbs->begin(), g_trackedDbs->end(), dbAddr);
                    if (it != g_trackedDbs->end()) {
                        g_trackedDbs->erase(it);
                    }
                }

                *reinterpret_cast<uint8_t*>(selfAddr + kOffSurfacesValid)   = 0u;
                *reinterpret_cast<uint8_t*>(selfAddr + kOffGeometriesValid) = 0u;
                toRelease.push_back({ dbObj, release });

                uintptr_t* next = cur + 1;
                if (next < endPtr) {
                    std::memmove(cur, next, static_cast<size_t>(endPtr - next) * sizeof(uintptr_t));
                }
                --endPtr;
                *reinterpret_cast<uintptr_t**>(selfAddr + kOffDatabasesEnd) = endPtr;
            } else {
                ++cur;
            }
        }

        if (g_initialized && g_trackedShaderSys == selfAddr) {
            uint32_t surfaceCount = 0u;
            if (beginPtr == endPtr &&
                ru::seh::SafeReadU32(selfAddr + kOffSurfaceTreeCount, surfaceCount) &&
                surfaceCount == 0u) {
                ResetTrackingState();
            }
        }
    }

    for (const PendingDbRelease& entry : toRelease) {
        (void)entry.release(entry.db);
    }
}

void __fastcall Hooked_UpdateSurfaceSolutions(void* self, uint64_t unusedArg2) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeShaderSysCalls);
    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        g_updateSolutionsHook->call<void>(self, unusedArg2);
        return;
    }

    ScopedShaderSystemLock lock(self);

    uint8_t surfacesValid = 0u;
    if (!ru::seh::SafeReadU8(selfAddr + kOffSurfacesValid, surfacesValid)) {
        g_updateSolutionsHook->call<void>(self, unusedArg2);
        return;
    }

    if (surfacesValid == 0u) {
        const uintptr_t* liveBeg = nullptr;
        const uintptr_t* liveEnd = nullptr;
        uint32_t curSurfaceCount = 0u;
        const bool haveLive = ReadLiveDbSlice(selfAddr, liveBeg, liveEnd) &&
                              ru::seh::SafeReadU32(selfAddr + kOffSurfaceTreeCount, curSurfaceCount);

        bool needFull = !haveLive ||
                        !g_initialized ||
                        g_trackedShaderSys != selfAddr ||
                        g_forceFullRebuild ||
                        (curSurfaceCount != g_trackedSurfaceCount);

        if (!needFull) {
            for (uintptr_t trackedDb : *g_trackedDbs) {
                if (!ContainsDbRange(liveBeg, liveEnd, trackedDb)) {
                    needFull = true;
                    break;
                }
            }
        }

        if (!needFull) {
            for (const uintptr_t* it = liveBeg; it < liveEnd; ++it) {
                if (!ContainsDb(*g_trackedDbs, *it)) {
                    if (!CollectDatabaseSurfaceHashes(*it, *g_dirtyHashes)) {
                        needFull = true;
                        break;
                    }
                }
            }
        }

        if (needFull) {
            g_updateSolutionsHook->call<void>(self, unusedArg2);
            const uintptr_t* postBeg = nullptr;
            const uintptr_t* postEnd = nullptr;
            uint32_t postCount = 0u;
            if (ReadLiveDbSlice(selfAddr, postBeg, postEnd) &&
                ru::seh::SafeReadU32(selfAddr + kOffSurfaceTreeCount, postCount)) {
                g_trackedShaderSys    = selfAddr;
                g_initialized         = true;
                g_forceFullRebuild    = false;
                g_trackedSurfaceCount = postCount;
                g_trackedDbs->assign(postBeg, postEnd);
                g_dirtyHashes->clear();
            } else {
                ResetTrackingState();
            }
        } else {
            g_trackedDbs->assign(liveBeg, liveEnd);
            if (!g_dirtyHashes->empty()) {
                std::sort(g_dirtyHashes->begin(), g_dirtyHashes->end());
                g_dirtyHashes->erase(
                    std::unique(g_dirtyHashes->begin(), g_dirtyHashes->end()),
                    g_dirtyHashes->end());

                auto buildSolutions = reinterpret_cast<FnBuildSurfaceSolutions>(kAddrBuildSurfaceSolutionsBegin);
                for (uint32_t hash : *g_dirtyHashes) {
                    if (void* shader = FindSurfaceShaderByHash(selfAddr, hash)) {
                        buildSolutions(self, shader);
                    }
                }
                g_dirtyHashes->clear();
            }
            *reinterpret_cast<uint8_t*>(selfAddr + kOffSurfacesValid) = 1u;
        }
    }

    uint8_t geomValid = 0u;
    if (ru::seh::SafeReadU8(selfAddr + kOffGeometriesValid, geomValid) && geomValid == 0u) {
        *reinterpret_cast<uint8_t*>(selfAddr + kOffGeometriesValid) = 1u;
    }
}

} // namespace

void InstallShaderSystemFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kSigUpdateSurfaceSolutions[16] = {
        0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
        0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
    };
    static constexpr uint8_t kSigPruneUnusedDbs[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x18, 0x57, 0x48, 0x83,
        0xEC, 0x20, 0x48, 0x8B, 0x79, 0x18, 0x48, 0x8B,
    };
    static constexpr uint8_t kSigCreateSurfaceByName[16] = {
        0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41,
        0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48,
    };
    static constexpr uint8_t kSigRemoveSurfaceShader[16] = {
        0x40, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC,
        0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF,
    };
    static constexpr uint8_t kSigBuildSurfaceSolutions[16] = {
        0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
        0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24,
    };
    static constexpr uint8_t kSigMutexLock[6] = {
        0x48, 0xFF, 0x25, 0xE1, 0x71, 0x24,
    };
    static constexpr uint8_t kSigMutexUnlock[6] = {
        0x48, 0xFF, 0x25, 0x19, 0x59, 0x24,
    };

    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrBuildSurfaceSolutionsBegin,
            kAddrBuildSurfaceSolutionsEnd,
            kSigBuildSurfaceSolutions,
            sizeof(kSigBuildSurfaceSolutions),
            "DxShaderSystem::buildSurfaceSolutions",
            true) ||
        !ru::hooks::VerifyPrologueBytes(kAddrMutexLock, kSigMutexLock, sizeof(kSigMutexLock), "MutexLock") ||
        !ru::hooks::VerifyPrologueBytes(kAddrMutexUnlock, kSigMutexUnlock, sizeof(kSigMutexUnlock), "MutexUnlock")) {
        log::Warn("ShaderSystemFix: callee verification failed; hooks not installed.");
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeShaderSysCalls, 200);
    const bool ok =
        tx.AddInlineVerified(
            g_createByNameHook,
            kAddrCreateSurfaceByNameBegin,
            kAddrCreateSurfaceByNameEnd,
            kSigCreateSurfaceByName,
            sizeof(kSigCreateSurfaceByName),
            reinterpret_cast<void*>(&Hooked_CreateSurfaceShaderByName),
            "ShaderSystem::createSurfaceShaderByName",
            true) &&
        tx.AddInlineVerified(
            g_removeShaderHook,
            kAddrRemoveSurfaceShaderBegin,
            kAddrRemoveSurfaceShaderEnd,
            kSigRemoveSurfaceShader,
            sizeof(kSigRemoveSurfaceShader),
            reinterpret_cast<void*>(&Hooked_RemoveSurfaceShader),
            "ShaderSystem::removeSurfaceShader",
            true) &&
        tx.AddInlineVerified(
            g_pruneDbsHook,
            kAddrPruneUnusedDbsBegin,
            kAddrPruneUnusedDbsEnd,
            kSigPruneUnusedDbs,
            sizeof(kSigPruneUnusedDbs),
            reinterpret_cast<void*>(&Hooked_PruneUnusedDatabases),
            "ShaderSystem::pruneUnusedDatabases",
            true) &&
        tx.AddInlineVerified(
            g_updateSolutionsHook,
            kAddrUpdateSurfaceSolutionsBegin,
            kAddrUpdateSurfaceSolutionsEnd,
            kSigUpdateSurfaceSolutions,
            sizeof(kSigUpdateSurfaceSolutions),
            reinterpret_cast<void*>(&Hooked_UpdateSurfaceSolutions),
            "ShaderSystem::updateSurfaceSolutions",
            true);

    if (ok) {
        tx.Commit();
        log::Info("ShaderSystemFix: incremental surface solution updates and mutex-safe pruneUnusedDatabases armed.");
    } else {
        tx.Rollback();
        ResetTrackingState();
        log::Warn("ShaderSystemFix: hook verification failed; rolled back.");
    }
}

} // namespace ru::frostbite
