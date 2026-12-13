// SPDX-License-Identifier: MIT
#include "gameplay/LoadingFix.h"

#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <intrin.h>

#pragma intrinsic(_ReturnAddress)

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>

namespace ru::gameplay {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Bounds, Offsets & Signatures
// ============================================================================

constexpr uintptr_t kExeScanStart  = 0x140000000ULL;
constexpr uintptr_t kExeScanEnd    = 0x1420BD000ULL;
constexpr uintptr_t kRdataStart    = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd      = 0x1419F0288ULL;
constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

constexpr uintptr_t kMinValidUserAddr = 0x10000ULL;
constexpr uintptr_t kMaxValidUserAddr = 0x00007FFFFFFEFFFFULL;

// 1. CasBundleReadManager::turboLoop / ::pumpLoop (worker job) & ::update (caller)
//    - 0x14017E965 checks dword [0x141CBCDBC] (written via lock xadd in sub_140179150 during cold
//      level loads, but 0 during boot/FrontEnd/Hideout/UiLoadingScreen/StreamingGate/UI-SubLevel
//      transitions), capping CasBundleReadManager::turboLoop (0x14017E870) to 3.0 ms instead of
//      20.0 ms whenever [0x141CBCDBC] == 0.
//    - CasBundleReadManager::pumpLoop (0x14017E750..0x14017E86F) also iterates Shard 1 (Texture,
//      Mesh, Terrain chunk reads) BEFORE Shard 0 (bundle mounts: Pause Menu, HUD, world sectors)
//      using one shared budget timestamp [rdi]. Refreshing [rdi] at 0x14017E83F whenever Shard 0
//      is non-idle ([r14 + 0x1978] > 0 or [r14 + 0x1EA0] != 0, matching ::isIdle @ 0x1401790B0)
//      prevents heavy Shard 1 streaming from starving Shard 0.
constexpr uintptr_t kAddrCasBundlePumpLoop         = 0x14017E750ULL;
constexpr uintptr_t kAddrCasBundlePumpLoopEnd      = 0x14017E86FULL;
constexpr uintptr_t kAddrCasBundlePumpShardEndSite = 0x14017E83FULL; // sub rbx, 0x880; sub r15, 4; dec ebp
constexpr uintptr_t kAddrCasBundleTurboLoop        = 0x14017E870ULL;
constexpr uintptr_t kAddrCasBundleTurboLoopEnd     = 0x14017E91AULL;
constexpr uintptr_t kAddrCasBundleUpdate           = 0x14017E920ULL;
constexpr uintptr_t kAddrCasBundleUpdateEnd        = 0x14017E9E7ULL;

// Verified engine loading / vehicle / SubLevel globals & their code cross-references for turbo-slice gating:
// - 0x140353CA0: `mov rax, [0x141D09F10]; ret` -> UISystem* (+0x6A0 = UiLoadingScreen*; +0x10 = state, +0x14 = wantShown)
// - 0x14033CCF2: `cmp qword ptr [0x141D08BC8], 0` -> StreamingGateUpdater* (non-null while ClientStreamingGateEntity waits)
// - 0x1407C3723: `mov [0x141D89B58], rdi` -> g_LocalPlayerVehicleEntity (non-null while local player vehicle exists)
// - 0x1402BABAF: `mov rax, [0x141D05E80]` -> ClientSubLevelEntityUpdater* (stride-16 active/pending SubLevel stream-ins)
constexpr uintptr_t kAddrGetUiSystemRef            = 0x140353CA0ULL;
constexpr uintptr_t kAddrStreamingGateCheckRef     = 0x14033CCF2ULL;
constexpr uintptr_t kAddrSetLocalPlayerVehRef      = 0x1407C3723ULL;
constexpr uintptr_t kAddrSubLevelUpdaterRef        = 0x1402BABAFULL;

constexpr uintptr_t kGlobalUiSystemPtr             = 0x141D09F10ULL;
constexpr uintptr_t kGlobalStreamingGatePtr        = 0x141D08BC8ULL;
constexpr uintptr_t kGlobalLocalPlayerVehiclePtr   = 0x141D89B58ULL;
constexpr uintptr_t kGlobalClientSubLevelUpdaterPtr = 0x141D05E80ULL;
constexpr size_t    kOffCasShard0QueueCount        = 0x1978ULL; // read @ 0x1401790CA (::isIdle)
constexpr size_t    kOffCasShard0State             = 0x1EA0ULL; // read @ 0x1401790D9 (::isIdle, 0 = idle)

constexpr size_t    kOffUiSysLoadingScreen        = 0x6A0ULL; // read @ 0x140927D31
constexpr size_t    kOffUiLoadingState            = 0x10ULL;  // read @ 0x1407B2336 (2..5 = active load/show)
constexpr size_t    kOffUiLoadingWantShown        = 0x14ULL;  // read @ 0x1407AD3B4 / 0x1407B236C

// 2. fb::Thread::sleep (0x1401341F0 -> 0x1401B4060 -> SleepEx(ms, TRUE)) & 8 verified synchronous
//    bundle-load / compartment-flush polling loops that sleep 5-10 ms (~15.6 ms OS timer quantum)
//    prior to calling ResourceManager::update (0x140179660):
constexpr uintptr_t kAddrThreadSleep    = 0x1401341F0ULL;
constexpr uintptr_t kAddrThreadSleepEnd = 0x14013420AULL;

struct SyncPollCallSite {
    uintptr_t movInsnAddr;
    uintptr_t returnAddr;
    uint8_t   expectedBytes[10];
};

constexpr SyncPollCallSite kSyncPollSites[8] = {
    // Main::initSettings sync bundle load (0x14000AF30..0x14000BD6F)
    {0x14000B590ULL, 0x14000B59AULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x56, 0x8C, 0x12, 0x00}},
    // ResourceManager::flushCompartment (0x140177550..0x140177722)
    {0x1401775B0ULL, 0x1401775BAULL, {0xB9, 0x0A, 0x00, 0x00, 0x00, 0xE8, 0x36, 0xCC, 0xFB, 0xFF}},
    // Client::ctor sync startup/UI bundle load (0x1402752B0..0x140275E16)
    {0x140275C55ULL, 0x140275C5FULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x91, 0xE5, 0xEB, 0xFF}},
    // Client level unload flush (0x140280C10..0x140280D7C)
    {0x140280C43ULL, 0x140280C4DULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0xA3, 0x35, 0xEB, 0xFF}},
    // UIBundleManager::cancelAndUnmountPendingBundle (0x14037CCB0..0x14037CD68)
    {0x14037CCF0ULL, 0x14037CCFAULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0xF6, 0x74, 0xDB, 0xFF}},
    // Server::ctor sync level load (0x1403EC260..0x1403ECB14)
    {0x1403EC671ULL, 0x1403EC67BULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x75, 0x7B, 0xD4, 0xFF}},
    // UiLoadingScreen pre-load compartment flush (0x1407AD0F0..0x1407AD16D)
    {0x1407AD11FULL, 0x1407AD129ULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0xC7, 0x70, 0x98, 0xFF}},
    // UiLoadingScreen %s_UiLoadingSp sync bundle wait (0x1407AD170..0x1407AD304)
    {0x1407AD1E0ULL, 0x1407AD1EAULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x06, 0x70, 0x98, 0xFF}},
};

// 3. UiLoadingScreen::show (0x1407AD390) & UiLoadingScreen::hide (0x1407AE6B0)
//    - Both accept bool immediate (dl). When immediate == false, [self + 0xC8] is set to 0.3f
//      (0x3E99999A = 300 ms = 9 frames @ vanilla 30 FPS each, 600 ms / 18 frames total) at
//      0x1407AD44F and 0x1407AE76F, holding State 4 and State 6 (and deferring synchronous
//      %s_UiLoadingSp unmount 300 ms into live gameplay).
constexpr uintptr_t kAddrUiLoadingShow      = 0x1407AD390ULL;
constexpr uintptr_t kAddrUiLoadingShowEnd   = 0x1407AD47CULL;
constexpr uintptr_t kAddrUiLoadingShowTimer = 0x1407AD44FULL;

constexpr uintptr_t kAddrUiLoadingHide      = 0x1407AE6B0ULL;
constexpr uintptr_t kAddrUiLoadingHideEnd   = 0x1407AE79CULL;
constexpr uintptr_t kAddrUiLoadingHideTimer = 0x1407AE76FULL;

// 4. SettingsManager (*0x141CACD28, getContainer = 0x14016FAC0) & streaming settings containers:
//    - TextureStreamingSettings (ClassInfo 0x141F8A000, vft 0x1414D6270, cached @ *0x141D03678):
//      MaxPendingLoadCount (+0x44, Uint32, stock 4 = 120 tex/s @ vanilla 30 FPS [4.2-6.7s pure
//      frame-cap wait for 500-800 textures] -> 64 = 1,920 tex/s @ 30 FPS [0.26-0.42s];
//      fixed_vector<void*, 8192> @ +0x88080)
//      MaxPendingUnloadCount (+0x48, Uint32, stock 4 -> 64; fixed_vector<void*, 8192> @ +0x980A0)
//    - MeshStreamingSettings (ClassInfo 0x141F8D4F0, vft 0x1414E1C20, cached @ *0x141D03670):
//      MaxPendingLoadCount (+0x3C, Uint32, stock 4 = 120 meshes/s @ 30 FPS -> 16 = 480 meshes/s @
//      30 FPS; MUST NOT exceed 16 due to inline fixed_vector<uint16_t, 16> [0x20 bytes] @
//      MeshStreamingManager+0xB4168!)
constexpr uintptr_t kSettingsManagerSingleton     = 0x141CACD28ULL;
constexpr uintptr_t kAddrSettingsGetContainer     = 0x14016FAC0ULL;
constexpr uintptr_t kGlobalTextureStreamingSetPtr = 0x141D03678ULL;
constexpr uintptr_t kGlobalMeshStreamingSetPtr    = 0x141D03670ULL;

constexpr uintptr_t kClassInfoTextureStreamSet    = 0x141F8A000ULL;
constexpr uintptr_t kClassInfoMeshStreamSet       = 0x141F8D4F0ULL;

constexpr uintptr_t kVtableTextureStreamSet       = 0x1414D6270ULL;
constexpr uintptr_t kVtableMeshStreamSet          = 0x1414E1C20ULL;

constexpr size_t kFallbackOffTexMaxPendingLoad    = 0x44ULL;
constexpr size_t kFallbackOffTexMaxPendingUnload  = 0x48ULL;
constexpr size_t kFallbackOffMeshMaxPendingLoad   = 0x3CULL;

constexpr uint32_t kTargetTexturePendingLoads     = 64U;
constexpr uint32_t kMaxSafeTexturePendingLoads    = 256U; // <= 3.1% of 8,192-slot fixed_vector
constexpr uint32_t kTargetMeshPendingLoads        = 16U;
constexpr uint32_t kMaxSafeMeshPendingLoads       = 16U;  // Exact capacity of 16-uint16_t fixed_vector!

// Expected unpacked byte signatures
constexpr uint8_t kSigCasBundlePumpShardEnd[13] = {
    0x48, 0x81, 0xEB, 0x80, 0x08, 0x00, 0x00,
    0x49, 0x83, 0xEF, 0x04,
    0xFF, 0xCD,
};
constexpr uint8_t kSigCasBundleTurboLoop[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x30, 0x0F, 0x29, 0x74, 0x24, 0x20, 0x48,
};
constexpr uint8_t kSigCasBundleUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x57, 0x48, 0x81, 0xEC, 0x90, 0x00,
};
constexpr uint8_t kSigGetUiSystemRef[8] = {
    0x48, 0x8B, 0x05, 0x69, 0x62, 0x9B, 0x01, 0xC3,
};
constexpr uint8_t kSigStreamingGateCheckRef[8] = {
    0x48, 0x83, 0x3D, 0xCE, 0xBE, 0x9C, 0x01, 0x00,
};
constexpr uint8_t kSigSetLocalPlayerVehRef[7] = {
    0x48, 0x89, 0x3D, 0x2E, 0x64, 0x5C, 0x01,
};
constexpr uint8_t kSigSubLevelUpdaterRef[7] = {
    0x48, 0x8B, 0x05, 0xCA, 0xB2, 0xA4, 0x01,
};
constexpr uint8_t kSigThreadSleep[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x8B, 0xC1, 0x48, 0x8D,
    0x4C, 0x24, 0x38, 0x48, 0x89, 0x44, 0x24, 0x38,
};
constexpr uint8_t kSigUiLoadingPrologue[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigUiLoadingHoldTimer[10] = {
    0xC7, 0x86, 0xC8, 0x00, 0x00, 0x00, 0x9A, 0x99, 0x99, 0x3E,
};
constexpr uint8_t kSigSettingsGetContainer[5] = {
    0xE9, 0x3B, 0xFF, 0xFF, 0xFF,
};

// ============================================================================
// Hook Function Pointer Typedefs & State
// ============================================================================

using FnSettingsGetCont     = void*(__fastcall*)(void* settingsMgr, const fb::ClassInfo* classInfo);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid>    g_casBundlePumpShardEndMidHook{};
ru::NoDestruct<SafetyHookInline> g_casBundleTurboLoopHook{};
ru::NoDestruct<SafetyHookInline> g_casBundleUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_threadSleepHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingShowHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingHideHook{};

std::atomic<bool>     g_fastLoadingEnabled{false};
std::atomic<bool>     g_hooksInstalled{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<bool>     g_turboGlobalsVerified{false};
std::atomic<bool>     g_subLevelUpdaterVerified{false};
std::atomic<bool>     g_shouldUseTurboSlice{false};
std::atomic<uint8_t>  g_verifiedPollSiteMask{0};

struct ScopedLoadingHookCall {
    ScopedLoadingHookCall() noexcept { g_activeHookCalls.fetch_add(1U, std::memory_order_acq_rel); }
    ~ScopedLoadingHookCall() noexcept { g_activeHookCalls.fetch_sub(1U, std::memory_order_acq_rel); }
};

// Zero-TLS lock-free per-TID burst counters for Hooked_ThreadSleep (avoids implicit .tls directory
// hazards on pre-existing engine/server threads and Wine/Proton ASI loaders).
struct ThreadPollSlot {
    std::atomic<DWORD>    tid;
    std::atomic<uint32_t> count;
};
ThreadPollSlot g_pollSlots[8]{};

struct LoadingReflectionOffsets {
    const fb::ClassInfo* ciTexStream      = nullptr;
    const fb::ClassInfo* ciMeshStream     = nullptr;
    size_t               offTexMaxPendingLoad   = kFallbackOffTexMaxPendingLoad;
    size_t               offTexMaxPendingUnload = kFallbackOffTexMaxPendingUnload;
    size_t               offMeshMaxPendingLoad  = kFallbackOffMeshMaxPendingLoad;
    bool                 canCallGetContainer    = false;
};

LoadingReflectionOffsets g_refl{};
std::once_flag           g_resolveReflOnce;
std::atomic<bool>        g_reflReady{false};
SRWLOCK                  g_settingsSyncLock = SRWLOCK_INIT;
std::atomic<int64_t>     g_nextSettingsSyncQpc{0};
std::atomic<int64_t>     g_qpcFrequency{0};
std::atomic<bool>        g_loggedSettingsBoost{false};

struct SyncApplyResult {
    bool     updatedAny    = false;
    uint32_t prevTexLoad   = 0;
    uint32_t newTexLoad    = 0;
    uint32_t prevTexUnload = 0;
    uint32_t newTexUnload  = 0;
    uint32_t prevMeshLoad  = 0;
    uint32_t newMeshLoad   = 0;
};

// ============================================================================
// .pdata, Hook Rollback & Reflection Verification Helpers
// ============================================================================

constexpr bool IsCanonicalUserPtr(uintptr_t addr) noexcept {
    return addr >= kMinValidUserAddr && addr <= kMaxValidUserAddr;
}

bool IsValidRdataCString(const mem::ReadableRangeCache& cache, const char* str) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(str);
    if (!mem::IsRangeWithin(addr, 2, kRdataStart, kRdataEnd)) {
        return false;
    }
    const size_t maxLen = std::min<size_t>(128, kRdataEnd - addr);
    if (!cache.IsReadable(addr, maxLen) || str[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < maxLen; ++i) {
        const unsigned char c = static_cast<unsigned char>(str[i]);
        if (c == '\0') {
            return i >= 2;
        }
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return false;
}

const char* SafeGetTypeInfoName(const mem::ReadableRangeCache& cache, const fb::TypeInfo* ti) noexcept {
    const auto tiAddr = reinterpret_cast<uintptr_t>(ti);
    const bool inKnownRange =
        mem::IsRangeWithin(tiAddr, sizeof(fb::TypeInfo), kTypeInfoStart, kTypeInfoEnd) ||
        mem::IsRangeWithin(tiAddr, sizeof(fb::TypeInfo), kDataStart, kDataEnd);
    if (!inKnownRange || !cache.IsReadable(tiAddr, sizeof(fb::TypeInfo))) {
        return nullptr;
    }

    const fb::TypeInfo::TypeInfoData* data = ti->getTypeInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    const bool validDataRange =
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kTypeInfoStart, kTypeInfoEnd) ||
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kDataStart, kDataEnd) ||
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kRdataStart, kRdataEnd);
    if (!validDataRange || !cache.IsReadable(dataAddr, sizeof(fb::TypeInfo::TypeInfoData))) {
        return nullptr;
    }
    return IsValidRdataCString(cache, data->name) ? data->name : nullptr;
}

const char* SafeGetClassInfoName(const mem::ReadableRangeCache& cache, const fb::ClassInfo* ci) noexcept {
    const auto ciAddr = reinterpret_cast<uintptr_t>(ci);
    if (!mem::IsRangeWithin(ciAddr, sizeof(fb::ClassInfo), kTypeInfoStart, kTypeInfoEnd) ||
        !cache.IsReadable(ciAddr, sizeof(fb::ClassInfo))) {
        return nullptr;
    }

    const fb::ClassInfoData* data = ci->getClassInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    if (!mem::IsRangeWithin(dataAddr, sizeof(fb::ClassInfoData), kTypeInfoStart, kTypeInfoEnd) ||
        !cache.IsReadable(dataAddr, sizeof(fb::ClassInfoData))) {
        return nullptr;
    }
    return IsValidRdataCString(cache, data->basicInfo.name) ? data->basicInfo.name : nullptr;
}

size_t FindVerifiedFieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* expectedClassName,
    const char* fieldName,
    const char* expectedTypeName) noexcept {
    const char* cname = SafeGetClassInfoName(cache, ci);
    if (!cname || std::strcmp(cname, expectedClassName) != 0) {
        return 0;
    }

    const fb::ClassInfoData* data = ci->getClassInfoData();
    const fb::u16 totalSize       = data->basicInfo.totalSize;
    const fb::u8 count            = data->basicInfo.fieldCount;
    const fb::FieldInfoData* flds = data->fields;
    const auto fieldsAddr         = reinterpret_cast<uintptr_t>(flds);

    if (count == 0 || !flds) {
        return 0;
    }

    const size_t span = static_cast<size_t>(count) * sizeof(fb::FieldInfoData);
    if (!mem::IsRangeWithin(fieldsAddr, span, kFieldInfStart, kFieldInfEnd) ||
        !cache.IsReadable(fieldsAddr, span)) {
        return 0;
    }

    for (fb::u8 i = 0; i < count; ++i) {
        const char* fname = flds[i].name;
        if (!IsValidRdataCString(cache, fname) || std::strcmp(fname, fieldName) != 0) {
            continue;
        }
        const size_t off = static_cast<size_t>(flds[i].fieldOffset);
        if (off < sizeof(fb::DataContainer) || (totalSize > 0 && off >= totalSize)) {
            continue;
        }
        if (expectedTypeName != nullptr && flds[i].fieldTypePtr != nullptr) {
            const char* ftype = SafeGetTypeInfoName(cache, flds[i].fieldTypePtr);
            if (!ftype || std::strcmp(ftype, expectedTypeName) != 0) {
                continue;
            }
        }
        return off;
    }
    return 0;
}

void PopulateLoadingReflectionBody(const mem::ReadableRangeCache* cache) noexcept {
    const auto* ciTex  = reinterpret_cast<const fb::ClassInfo*>(kClassInfoTextureStreamSet);
    const auto* ciMesh = reinterpret_cast<const fb::ClassInfo*>(kClassInfoMeshStreamSet);

    size_t offTexLoad = FindVerifiedFieldOffset(
        *cache, ciTex, "TextureStreamingSettings", "MaxPendingLoadCount", "Uint32");
    if (offTexLoad == 0) {
        offTexLoad = FindVerifiedFieldOffset(
            *cache, ciTex, "TextureStreamingSettings", "MaxPendingLoadCount", "Int32");
    }
    size_t offTexUnload = FindVerifiedFieldOffset(
        *cache, ciTex, "TextureStreamingSettings", "MaxPendingUnloadCount", "Uint32");
    if (offTexUnload == 0) {
        offTexUnload = FindVerifiedFieldOffset(
            *cache, ciTex, "TextureStreamingSettings", "MaxPendingUnloadCount", "Int32");
    }
    if (offTexLoad != 0 && offTexUnload != 0) {
        g_refl.ciTexStream            = ciTex;
        g_refl.offTexMaxPendingLoad   = offTexLoad;
        g_refl.offTexMaxPendingUnload = offTexUnload;
    }

    size_t offMeshLoad = FindVerifiedFieldOffset(
        *cache, ciMesh, "MeshStreamingSettings", "MaxPendingLoadCount", "Uint32");
    if (offMeshLoad == 0) {
        offMeshLoad = FindVerifiedFieldOffset(
            *cache, ciMesh, "MeshStreamingSettings", "MaxPendingLoadCount", "Int32");
    }
    if (offMeshLoad != 0) {
        g_refl.ciMeshStream          = ciMesh;
        g_refl.offMeshMaxPendingLoad = offMeshLoad;
    }

    if (cache->IsReadable(kAddrSettingsGetContainer, sizeof(kSigSettingsGetContainer)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrSettingsGetContainer),
            kSigSettingsGetContainer,
            sizeof(kSigSettingsGetContainer)) == 0) {
        g_refl.canCallGetContainer = true;
    }
}

bool PopulateLoadingReflectionSeh(const mem::ReadableRangeCache* cache) noexcept {
    __try {
        PopulateLoadingReflectionBody(cache);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void EnsureLoadingReflectionResolved() {
    std::call_once(g_resolveReflOnce, []() {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            g_qpcFrequency.store(freq.QuadPart, std::memory_order_release);
        }

        mem::ReadableRangeCache cache;
        cache.Build(kExeScanStart, kExeScanEnd);
        if (!PopulateLoadingReflectionSeh(&cache)) {
            log::Warn("LoadingFix: SEH caught exception during reflection verification; skipping settings sync.");
            return;
        }
        g_reflReady.store(true, std::memory_order_release);
    });
}

bool ApplyLoadingStreamingSettingsSeh(SyncApplyResult* outResult) noexcept {
    __try {
        void* settingsMgr = *reinterpret_cast<void* const*>(kSettingsManagerSingleton);
        const bool validMgr = IsCanonicalUserPtr(reinterpret_cast<uintptr_t>(settingsMgr));
        const auto getContainer = reinterpret_cast<FnSettingsGetCont>(kAddrSettingsGetContainer);

        // 1. TextureStreamingSettings::MaxPendingLoadCount / MaxPendingUnloadCount (4 -> 64)
        uintptr_t texAddr = *reinterpret_cast<const uintptr_t*>(kGlobalTextureStreamingSetPtr);
        if (!IsCanonicalUserPtr(texAddr) && validMgr && g_refl.canCallGetContainer && g_refl.ciTexStream != nullptr) {
            texAddr = reinterpret_cast<uintptr_t>(getContainer(settingsMgr, g_refl.ciTexStream));
        }
        if (IsCanonicalUserPtr(texAddr) &&
            *reinterpret_cast<const uintptr_t*>(texAddr) == kVtableTextureStreamSet) {
            auto* maxLoad   = reinterpret_cast<uint32_t*>(texAddr + g_refl.offTexMaxPendingLoad);
            auto* maxUnload = reinterpret_cast<uint32_t*>(texAddr + g_refl.offTexMaxPendingUnload);
            const uint32_t curLoad    = *maxLoad;
            const uint32_t curUnload  = *maxUnload;
            const uint32_t nextLoad   = std::clamp(std::max(curLoad, kTargetTexturePendingLoads), 4U, kMaxSafeTexturePendingLoads);
            const uint32_t nextUnload = std::clamp(std::max(curUnload, kTargetTexturePendingLoads), 4U, kMaxSafeTexturePendingLoads);
            if (curLoad != nextLoad || curUnload != nextUnload) {
                *maxLoad   = nextLoad;
                *maxUnload = nextUnload;
                outResult->prevTexLoad   = curLoad;
                outResult->newTexLoad    = nextLoad;
                outResult->prevTexUnload = curUnload;
                outResult->newTexUnload  = nextUnload;
                outResult->updatedAny    = true;
            }
        }

        // 2. MeshStreamingSettings::MaxPendingLoadCount (4 -> 16, strictly clamped <= 16!)
        uintptr_t meshAddr = *reinterpret_cast<const uintptr_t*>(kGlobalMeshStreamingSetPtr);
        if (!IsCanonicalUserPtr(meshAddr) && validMgr && g_refl.canCallGetContainer && g_refl.ciMeshStream != nullptr) {
            meshAddr = reinterpret_cast<uintptr_t>(getContainer(settingsMgr, g_refl.ciMeshStream));
        }
        if (IsCanonicalUserPtr(meshAddr) &&
            *reinterpret_cast<const uintptr_t*>(meshAddr) == kVtableMeshStreamSet) {
            auto* maxMeshLoad = reinterpret_cast<uint32_t*>(meshAddr + g_refl.offMeshMaxPendingLoad);
            const uint32_t curMesh  = *maxMeshLoad;
            const uint32_t nextMesh = std::clamp(std::max(curMesh, kTargetMeshPendingLoads), 4U, kMaxSafeMeshPendingLoads);
            if (curMesh != nextMesh) {
                *maxMeshLoad = nextMesh;
                outResult->prevMeshLoad = curMesh;
                outResult->newMeshLoad  = nextMesh;
                outResult->updatedAny   = true;
            }
        }

        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void SyncLoadingSettingsThrottled() {
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }

    EnsureLoadingReflectionResolved();
    if (!g_reflReady.load(std::memory_order_acquire)) {
        return;
    }

    const int64_t freq = g_qpcFrequency.load(std::memory_order_acquire);
    LARGE_INTEGER now{};
    if (freq > 0 && QueryPerformanceCounter(&now)) {
        int64_t nextAllowed = g_nextSettingsSyncQpc.load(std::memory_order_relaxed);
        if (now.QuadPart < nextAllowed) {
            return;
        }
        if (!g_nextSettingsSyncQpc.compare_exchange_strong(
                nextAllowed,
                now.QuadPart + (freq / 2),
                std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
            return;
        }
    }

    if (!TryAcquireSRWLockExclusive(&g_settingsSyncLock)) {
        return;
    }
    SyncApplyResult res{};
    const bool ok = ApplyLoadingStreamingSettingsSeh(&res);
    ReleaseSRWLockExclusive(&g_settingsSyncLock);

    if (ok && res.updatedAny && !g_loggedSettingsBoost.exchange(true, std::memory_order_relaxed)) {
        log::Info(
            "LoadingFix: Applied streaming settings "
            "(TexPendingLoad=%u->%u, TexPendingUnload=%u->%u, MeshPendingLoad=%u->%u [cap 16]).",
            res.prevTexLoad,
            res.newTexLoad,
            res.prevTexUnload,
            res.newTexUnload,
            res.prevMeshLoad,
            res.newMeshLoad);
    }
}

// ============================================================================
// Turbo-Slice Gating & Runtime Detours
// ============================================================================

bool ContainsAsciiIgnoreCaseBounded(const char* haystack, const char* needle, size_t maxHaystackLen = 192u) noexcept {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    const auto toLower = [](unsigned char c) noexcept -> unsigned char {
        return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
    };
    const size_t needleLen = std::strlen(needle);
    for (size_t i = 0; i < maxHaystackLen && haystack[i] != '\0'; ++i) {
        bool match = true;
        for (size_t j = 0; j < needleLen; ++j) {
            if (i + j >= maxHaystackLen || haystack[i + j] == '\0' ||
                toLower(static_cast<unsigned char>(haystack[i + j])) !=
                    toLower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool IsUiSubLevelEntityMounting(uintptr_t ent) noexcept {
    if (!IsCanonicalUserPtr(ent)) {
        return false;
    }
    // ClientSubLevelEntity: +0xE8 = streamInRequested (uint8), +0x68 = loadedSubLevelPtr (0 while mounting),
    // +0x28 = SubWorldReferenceObjectData* -> +0x80 = BundleName (const char*).
    if (*reinterpret_cast<const uint8_t*>(ent + 0xE8ULL) == 0u ||
        *reinterpret_cast<const uintptr_t*>(ent + 0x68ULL) != 0ULL) {
        return false;
    }
    const uintptr_t data = *reinterpret_cast<const uintptr_t*>(ent + 0x28ULL);
    if (!IsCanonicalUserPtr(data)) {
        return false;
    }
    const char* bundleName = *reinterpret_cast<const char* const*>(data + 0x80ULL);
    if (!IsCanonicalUserPtr(reinterpret_cast<uintptr_t>(bundleName))) {
        return false;
    }
    return ContainsAsciiIgnoreCaseBounded(bundleName, "UINavigating") ||
           ContainsAsciiIgnoreCaseBounded(bundleName, "UIDrivingAs");
}

bool HasPendingUiSubLevelMount() noexcept {
    if (!g_subLevelUpdaterVerified.load(std::memory_order_acquire)) {
        return false;
    }
    const uintptr_t upd = *reinterpret_cast<const uintptr_t*>(kGlobalClientSubLevelUpdaterPtr);
    if (!IsCanonicalUserPtr(upd)) {
        return false;
    }

    // Active stride-16 vector: [upd + 0x18 .. +0x20) -> { ClientSubLevelEntity* ent; uint16 interval; uint16 ctr; u32 }
    const uintptr_t activeBeg = *reinterpret_cast<const uintptr_t*>(upd + 0x18ULL);
    const uintptr_t activeEnd = *reinterpret_cast<const uintptr_t*>(upd + 0x20ULL);
    if (activeEnd > activeBeg && ((activeEnd - activeBeg) & 0xFULL) == 0ULL && IsCanonicalUserPtr(activeBeg)) {
        const size_t count = std::min<size_t>((activeEnd - activeBeg) / 16u, 256u);
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t ent = *reinterpret_cast<const uintptr_t*>(activeBeg + i * 16ULL);
            if (IsUiSubLevelEntityMounting(ent)) {
                return true;
            }
        }
    }

    // Pending stride-16 register/unregister vector: [upd + 0x38 .. +0x40) -> { ent; u16 interval; u16; int32 op (1=add) }
    const uintptr_t pendBeg = *reinterpret_cast<const uintptr_t*>(upd + 0x38ULL);
    const uintptr_t pendEnd = *reinterpret_cast<const uintptr_t*>(upd + 0x40ULL);
    if (pendEnd > pendBeg && ((pendEnd - pendBeg) & 0xFULL) == 0ULL && IsCanonicalUserPtr(pendBeg)) {
        const size_t count = std::min<size_t>((pendEnd - pendBeg) / 16u, 256u);
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t slot = pendBeg + i * 16ULL;
            if (*reinterpret_cast<const int32_t*>(slot + 0x0CULL) == 1) {
                const uintptr_t ent = *reinterpret_cast<const uintptr_t*>(slot);
                if (IsUiSubLevelEntityMounting(ent)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool EvaluateShouldUseTurboSliceSeh(bool* outShouldTurbo) noexcept {
    __try {
        bool uiLoadingActive = false;
        const uintptr_t uiSys = *reinterpret_cast<const uintptr_t*>(kGlobalUiSystemPtr);
        if (IsCanonicalUserPtr(uiSys)) {
            const uintptr_t uiLoad = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysLoadingScreen);
            if (IsCanonicalUserPtr(uiLoad)) {
                const uint32_t state     = *reinterpret_cast<const uint32_t*>(uiLoad + kOffUiLoadingState);
                const uint8_t  wantShown = *reinterpret_cast<const uint8_t*>(uiLoad + kOffUiLoadingWantShown);
                // States 2..5 cover mounting %s_UiLoadingSp, creating Scaleform, showing, and shown;
                // excludes 1 (idle), 6 (hiding), and 7 (unmounting).
                uiLoadingActive = (wantShown != 0U) || (state >= 2U && state <= 5U);
            }
        }

        const uintptr_t gatePtr = *reinterpret_cast<const uintptr_t*>(kGlobalStreamingGatePtr);
        const bool streamingGateActive = IsCanonicalUserPtr(gatePtr);

        if (uiLoadingActive || streamingGateActive || HasPendingUiSubLevelMount()) {
            // Keep 20.0 ms turbo slice active across cold loads, seamless open-world transitions,
            // and on-demand Pause Menu / Driving HUD SubLevel mounts so pressing Pause never stalls
            // behind world/texture/mesh streaming.
            *outShouldTurbo = true;
            return true;
        }

        const uintptr_t localVeh = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        const bool localPlayerVehiclePresent = IsCanonicalUserPtr(localVeh);

        // During boot, FrontEnd, or Hideout garage (no live local player vehicle and no active 30 Hz
        // sim tick), use 20.0 ms turbo; during live driving, use stock 3.0 ms even if
        // cfg.enableVehicleAndCamera == false.
        *outShouldTurbo = (!localPlayerVehiclePresent && !engine::IsGameplaySimActive());
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outShouldTurbo = false;
        return false;
    }
}

void OnCasBundlePumpShardEndMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }
    // Right before ebp decrements from 1 (Shard 1: Texture/Mesh/Terrain chunk reads) to 0
    // (Shard 0: bundle mounts such as Pause Menu / HUD / world SubLevels), refresh the budget
    // start timestamp [rdi] = -QPC whenever Shard 0 is non-idle ([r14 + 0x1978] > 0 queued or
    // [r14 + 0x1EA0] != 0 mid-mount, matching CasBundleReadManager::isIdle @ 0x1401790B0) so
    // heavy Shard 1 streaming cannot exhaust the shared 3.0 ms slice and starve Shard 0.
    if (ctx.rbp != 1ULL || !IsCanonicalUserPtr(ctx.rdi) || !IsCanonicalUserPtr(ctx.r14)) {
        return;
    }
    int32_t shard0Queued = 0;
    int32_t shard0State  = 0;
    const bool okQueued  = ru::seh::SafeReadI32(ctx.r14 + kOffCasShard0QueueCount, shard0Queued);
    const bool okState   = ru::seh::SafeReadI32(ctx.r14 + kOffCasShard0State, shard0State);
    if ((!okQueued || shard0Queued <= 0) && (!okState || shard0State == 0)) {
        return;
    }
    LARGE_INTEGER now{};
    if (QueryPerformanceCounter(&now)) {
        const int64_t negNow = -now.QuadPart;
        (void)ru::seh::WriteFieldSafeNoProtect<int64_t>(ctx.rdi, negNow);
    }
}

void RefreshTurboSliceDecision() noexcept {
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !g_turboGlobalsVerified.load(std::memory_order_acquire)) {
        g_shouldUseTurboSlice.store(false, std::memory_order_release);
        return;
    }
    bool shouldTurbo = false;
    EvaluateShouldUseTurboSliceSeh(&shouldTurbo);
    g_shouldUseTurboSlice.store(shouldTurbo, std::memory_order_release);
}

void __fastcall Hooked_CasBundleUpdate(void* self) {
    ScopedLoadingHookCall activeGuard;
    SyncLoadingSettingsThrottled();
    // Compute turbo-slice decision right before CasBundleReadManager::update schedules turboLoop
    // (0x14017E9A6 -> 0x14070F7D0) so the worker job reads a pure acquire-atomic bool.
    RefreshTurboSliceDecision();
    if (*g_casBundleUpdateHook) {
        g_casBundleUpdateHook->call<void>(self);
    }
}

void __fastcall Hooked_CasBundleTurboLoop(void* self, uint64_t isTurbo) {
    ScopedLoadingHookCall activeGuard;
    uint64_t effectiveTurbo = isTurbo;
    if (g_shouldUseTurboSlice.load(std::memory_order_acquire)) {
        effectiveTurbo = 1ULL;
    }
    if (*g_casBundleTurboLoopHook) {
        g_casBundleTurboLoopHook->call<void>(self, effectiveTurbo);
    }
}

bool IsVerifiedSyncBundlePollCaller(uintptr_t retAddr) noexcept {
    const uint8_t mask = g_verifiedPollSiteMask.load(std::memory_order_relaxed);
    if (mask == 0) {
        return false;
    }
    for (size_t i = 0; i < 8; ++i) {
        if ((mask & static_cast<uint8_t>(1U << i)) != 0 && kSyncPollSites[i].returnAddr == retAddr) {
            return true;
        }
    }
    return false;
}

uint32_t NextSyncPollCountForCurrentThread() noexcept {
    const DWORD tid = GetCurrentThreadId();
    const size_t startIdx = (static_cast<size_t>(tid >> 2U) * 2654435761ULL) & 7ULL;
    for (size_t probe = 0; probe < 8; ++probe) {
        const size_t idx = (startIdx + probe) & 7ULL;
        DWORD slotTid = g_pollSlots[idx].tid.load(std::memory_order_relaxed);
        if (slotTid == tid) {
            return g_pollSlots[idx].count.fetch_add(1U, std::memory_order_relaxed) + 1U;
        }
        if (slotTid == 0U) {
            DWORD expected = 0U;
            if (g_pollSlots[idx].tid.compare_exchange_weak(
                    expected, tid, std::memory_order_relaxed, std::memory_order_relaxed) ||
                expected == tid) {
                return g_pollSlots[idx].count.fetch_add(1U, std::memory_order_relaxed) + 1U;
            }
        }
    }
    g_pollSlots[startIdx].tid.store(tid, std::memory_order_relaxed);
    return g_pollSlots[startIdx].count.fetch_add(1U, std::memory_order_relaxed) + 1U;
}

void __fastcall Hooked_ThreadSleep(uint32_t milliseconds) {
    ScopedLoadingHookCall activeGuard;
    if (g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        const auto retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
        if (IsVerifiedSyncBundlePollCaller(retAddr)) {
            // Preserve alertable APC delivery (matching 0x1401B406F: SleepEx(ms, TRUE)) while
            // avoiding 5-15.6 ms OS timer-quantum stalls between synchronous ResourceManager pumps.
            // Every 32nd consecutive poll on the same thread sleeps 1 ms so slow mechanical HDDs
            // never spin a core at 100%.
            const uint32_t pollCount = NextSyncPollCountForCurrentThread();
            if ((pollCount & 31U) == 0U) {
                SleepEx(1, TRUE);
            } else {
                SleepEx(0, TRUE);
                if (!SwitchToThread()) {
                    YieldProcessor();
                }
            }
            return;
        }
    }
    if (*g_threadSleepHook) {
        g_threadSleepHook->call<void>(milliseconds);
    }
}

bool __fastcall Hooked_UiLoadingShow(void* self, bool immediate) {
    ScopedLoadingHookCall activeGuard;
    if (g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        // Force ShowImmediate ([self + 0xC8] = 0.0f): getOverlayAlpha (0x1407AE010) renders 100%
        // opaque on frame 1 and OnShown (0x1407B2E71) still waits for Scaleform visual readiness
        // ([self + 0x118] == 1), removing the extra 300 ms State 4 timer wait.
        immediate = true;
    }
    return (*g_uiLoadingShowHook) ? g_uiLoadingShowHook->call<bool>(self, immediate) : false;
}

bool __fastcall Hooked_UiLoadingHide(void* self, bool immediate) {
    ScopedLoadingHookCall activeGuard;
    if (g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        // Force HideImmediate ([self + 0xC8] = 0.0f): removes the 300 ms post-load State 6 hold
        // after StreamingGateMgr has already finished and prevents %s_UiLoadingSp from unmounting
        // synchronously 300 ms into live gameplay.
        immediate = true;
    }
    return (*g_uiLoadingHideHook) ? g_uiLoadingHideHook->call<bool>(self, immediate) : false;
}

} // namespace

void InstallLoadingFixes(bool fastLoading) {
    g_fastLoadingEnabled.store(fastLoading, std::memory_order_release);

    if (!fastLoading) {
        log::Info("LoadingFix: FastLoading is disabled; skipping loading speedups.");
        return;
    }

    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    if (g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    int installedGroupCount = 0;

    // ------------------------------------------------------------------------
    // Group A: CasBundleReadManager worker turbo-slice + streaming settings sync
    // ------------------------------------------------------------------------
    const bool turboGlobalsOk =
        mem::IsMemoryReadable(kAddrGetUiSystemRef, sizeof(kSigGetUiSystemRef)) &&
        mem::IsMemoryReadable(kAddrStreamingGateCheckRef, sizeof(kSigStreamingGateCheckRef)) &&
        mem::IsMemoryReadable(kAddrSetLocalPlayerVehRef, sizeof(kSigSetLocalPlayerVehRef)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrGetUiSystemRef), kSigGetUiSystemRef, sizeof(kSigGetUiSystemRef)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrStreamingGateCheckRef), kSigStreamingGateCheckRef, sizeof(kSigStreamingGateCheckRef)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrSetLocalPlayerVehRef), kSigSetLocalPlayerVehRef, sizeof(kSigSetLocalPlayerVehRef)) == 0;
    g_turboGlobalsVerified.store(turboGlobalsOk, std::memory_order_release);

    const bool subLevelUpdaterOk =
        mem::IsMemoryReadable(kAddrSubLevelUpdaterRef, sizeof(kSigSubLevelUpdaterRef)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrSubLevelUpdaterRef),
            kSigSubLevelUpdaterRef,
            sizeof(kSigSubLevelUpdaterRef)) == 0;
    g_subLevelUpdaterVerified.store(subLevelUpdaterOk, std::memory_order_release);

    const bool pumpLoopOk =
        ru::hooks::VerifyFunctionPdata(kAddrCasBundlePumpLoop, kAddrCasBundlePumpLoopEnd, "LoadingFix(CasBundlePumpLoop)", true) &&
        mem::IsMemoryReadable(kAddrCasBundlePumpShardEndSite, sizeof(kSigCasBundlePumpShardEnd)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrCasBundlePumpShardEndSite),
            kSigCasBundlePumpShardEnd,
            sizeof(kSigCasBundlePumpShardEnd)) == 0;

    if (turboGlobalsOk &&
        ru::hooks::VerifyFunctionPdata(kAddrCasBundleTurboLoop, kAddrCasBundleTurboLoopEnd, "LoadingFix(CasBundleTurboLoop)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrCasBundleUpdate, kAddrCasBundleUpdateEnd, "LoadingFix(CasBundleUpdate)", true) &&
        mem::IsMemoryReadable(kAddrCasBundleTurboLoop, sizeof(kSigCasBundleTurboLoop)) &&
        mem::IsMemoryReadable(kAddrCasBundleUpdate, sizeof(kSigCasBundleUpdate)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrCasBundleTurboLoop), kSigCasBundleTurboLoop, sizeof(kSigCasBundleTurboLoop)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrCasBundleUpdate), kSigCasBundleUpdate, sizeof(kSigCasBundleUpdate)) == 0) {
        ru::hooks::HookTransaction txA;
        txA.SetDrainCounter(&g_activeHookCalls, 200);
        if (txA.AddInline(
                g_casBundleTurboLoopHook,
                kAddrCasBundleTurboLoop,
                reinterpret_cast<void*>(&Hooked_CasBundleTurboLoop),
                "LoadingFix(CasBundleTurboLoop)") &&
            txA.AddInline(
                g_casBundleUpdateHook,
                kAddrCasBundleUpdate,
                reinterpret_cast<void*>(&Hooked_CasBundleUpdate),
                "LoadingFix(CasBundleUpdate)") &&
            (!pumpLoopOk || txA.AddMid(
                g_casBundlePumpShardEndMidHook,
                kAddrCasBundlePumpShardEndSite,
                &OnCasBundlePumpShardEndMid,
                "LoadingFix(CasBundlePumpShardBudget)"))) {
            txA.Commit();
            ++installedGroupCount;
            SyncLoadingSettingsThrottled();
            RefreshTurboSliceDecision();
        } else {
            log::Warn("LoadingFix: Failed to hook CasBundleReadManager; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: CasBundleReadManager .pdata or signature mismatch; skipping turbo worker speedup.");
    }

    // ------------------------------------------------------------------------
    // Group B: Synchronous bundle-load Thread::sleep(5/10) OS quantum unstall
    // ------------------------------------------------------------------------
    uint8_t validPollMask  = 0;
    size_t  validPollCount = 0;
    for (size_t i = 0; i < 8; ++i) {
        if (mem::IsMemoryReadable(kSyncPollSites[i].movInsnAddr, sizeof(kSyncPollSites[i].expectedBytes)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kSyncPollSites[i].movInsnAddr),
                kSyncPollSites[i].expectedBytes,
                sizeof(kSyncPollSites[i].expectedBytes)) == 0) {
            validPollMask = static_cast<uint8_t>(validPollMask | static_cast<uint8_t>(1U << i));
            ++validPollCount;
        }
    }
    g_verifiedPollSiteMask.store(validPollMask, std::memory_order_release);

    if (validPollMask != 0 &&
        ru::hooks::VerifyFunctionPdata(kAddrThreadSleep, kAddrThreadSleepEnd, "LoadingFix(Thread::sleep)", true) &&
        mem::IsMemoryReadable(kAddrThreadSleep, sizeof(kSigThreadSleep)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrThreadSleep), kSigThreadSleep, sizeof(kSigThreadSleep)) == 0) {
        ru::hooks::HookTransaction txB;
        txB.SetDrainCounter(&g_activeHookCalls, 200);
        if (txB.AddInline(
                g_threadSleepHook,
                kAddrThreadSleep,
                reinterpret_cast<void*>(&Hooked_ThreadSleep),
                "LoadingFix(Thread::sleep)")) {
            txB.Commit();
            ++installedGroupCount;
        } else {
            log::Warn("LoadingFix: Failed to hook Thread::sleep at 0x%llX.",
                      static_cast<unsigned long long>(kAddrThreadSleep));
        }
    } else {
        log::Warn("LoadingFix: Thread::sleep or sync-poll signature mismatch (sites=%zu/8); skipping poll speedup.",
                  validPollCount);
    }

    // ------------------------------------------------------------------------
    // Group C: UiLoadingScreen::show / ::hide 300 ms artificial hold removal
    // ------------------------------------------------------------------------
    if (ru::hooks::VerifyFunctionPdata(kAddrUiLoadingShow, kAddrUiLoadingShowEnd, "LoadingFix(UiLoadingScreen::show)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrUiLoadingHide, kAddrUiLoadingHideEnd, "LoadingFix(UiLoadingScreen::hide)", true) &&
        mem::IsMemoryReadable(kAddrUiLoadingShow, kAddrUiLoadingShowEnd - kAddrUiLoadingShow) &&
        mem::IsMemoryReadable(kAddrUiLoadingHide, kAddrUiLoadingHideEnd - kAddrUiLoadingHide) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingShow), kSigUiLoadingPrologue, sizeof(kSigUiLoadingPrologue)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingHide), kSigUiLoadingPrologue, sizeof(kSigUiLoadingPrologue)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingShowTimer), kSigUiLoadingHoldTimer, sizeof(kSigUiLoadingHoldTimer)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrUiLoadingHideTimer), kSigUiLoadingHoldTimer, sizeof(kSigUiLoadingHoldTimer)) == 0) {
        ru::hooks::HookTransaction txC;
        txC.SetDrainCounter(&g_activeHookCalls, 200);
        if (txC.AddInline(
                g_uiLoadingShowHook,
                kAddrUiLoadingShow,
                reinterpret_cast<void*>(&Hooked_UiLoadingShow),
                "LoadingFix(UiLoadingScreen::show)") &&
            txC.AddInline(
                g_uiLoadingHideHook,
                kAddrUiLoadingHide,
                reinterpret_cast<void*>(&Hooked_UiLoadingHide),
                "LoadingFix(UiLoadingScreen::hide)")) {
            txC.Commit();
            ++installedGroupCount;
        } else {
            log::Warn("LoadingFix: Failed to hook UiLoadingScreen show/hide; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: UiLoadingScreen .pdata or hold-timer signature mismatch; skipping hold removal.");
    }

    if (installedGroupCount == 0) {
        g_hooksInstalled.store(false, std::memory_order_release);
    }

    log::Info(
        "LoadingFix: Installed %d/3 fast-loading hook groups (CasTurbo=0x%llX, ShardBudget=%d, UiSubLevel=%d, SyncSleep=0x%llX [%zu/8 sites], UiHold=0x%llX/0x%llX).",
        installedGroupCount,
        static_cast<unsigned long long>(kAddrCasBundleTurboLoop),
        static_cast<bool>(*g_casBundlePumpShardEndMidHook) ? 1 : 0,
        subLevelUpdaterOk ? 1 : 0,
        static_cast<unsigned long long>(kAddrThreadSleep),
        validPollCount,
        static_cast<unsigned long long>(kAddrUiLoadingShow),
        static_cast<unsigned long long>(kAddrUiLoadingHide));
}

void ShutdownLoadingFixes() {
    g_fastLoadingEnabled.store(false, std::memory_order_release);
    if (!g_hooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    ru::NoDestruct<SafetyHookInline>* const kHooks[5] = {
        &g_uiLoadingHideHook,
        &g_uiLoadingShowHook,
        &g_threadSleepHook,
        &g_casBundleUpdateHook,
        &g_casBundleTurboLoopHook,
    };
    for (auto* hook : kHooks) {
        if (*hook && **hook) {
            (*hook)->disable();
        }
    }
    if (*g_casBundlePumpShardEndMidHook) {
        g_casBundlePumpShardEndMidHook->disable();
    }

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        for (auto* hook : kHooks) {
            if (*hook && **hook) {
                (*hook)->reset();
            }
        }
        if (*g_casBundlePumpShardEndMidHook) {
            g_casBundlePumpShardEndMidHook->reset();
        }
    }
}

} // namespace ru::gameplay
