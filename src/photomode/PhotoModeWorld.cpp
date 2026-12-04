// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeWorld.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "frostbite/Types.h"
#include "interpolation/DriverAndAero.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::photomode {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Vtables, TypeInfos & Prologues
// ============================================================================

constexpr uintptr_t kGlobalClientEntityWorldPtr   = 0x141D0C330ULL; // ClientEntityWorld*
constexpr uintptr_t kGlobalVemPtr                 = 0x141D3BA10ULL; // VisualEnvironmentManager*
constexpr uintptr_t kGlobalTodGlobalTimeUpdater   = 0x141D87630ULL; // SimpleUpdaterWithAutoDelete* (Pass 0)
constexpr uintptr_t kGlobalWeatherQueryUpdater    = 0x141DA9998ULL; // WeatherQueryEntityUpdater* (Pass 0)
constexpr uintptr_t kGlobalLocalPlayerVehiclePtr  = 0x141D89B58ULL; // ClientRaceVehicleEntity*

// TypeInfos:
constexpr uintptr_t kTiClientTodGlobalTimeEntity  = 0x141FA19B0ULL;
constexpr uintptr_t kTiWeatherGlobalEntity        = 0x141FEC380ULL;

// Verified component/entity vtables:
constexpr uintptr_t kVtClientTodGlobalTimeEntity  = 0x1415232B0ULL;
constexpr uintptr_t kVtWeatherGlobalEntity        = 0x1415E5B60ULL;
constexpr uintptr_t kVtClientAnimatedDriverComp   = 0x14154E3C0ULL;
constexpr uintptr_t kVtClientRaceLightComp        = 0x141541170ULL;
constexpr uintptr_t kVtClientAnimationComp        = 0x14154E620ULL;
constexpr uintptr_t kVtClientMeshComp             = 0x141456E00ULL;

// Callable native Frostbite helpers (verified in world_cam_re.md):
constexpr uintptr_t kAddrEntityIteratorFirst      = 0x14021ACD0ULL; // void* (world, typeInfo) [rcx=world, rdx=ti]
constexpr uintptr_t kAddrVemSetDirty              = 0x1406D2DA0ULL; // leaf: vem+0x2750 = 1
constexpr uintptr_t kAddrTodGlobalPostQueryUpdate = 0x14077BD10ULL; // (updater, updateInfo*, query*)
constexpr uintptr_t kAddrWeatherQueryPostUpdate   = 0x140A54840ULL; // (updater, updateInfo*, query*)
constexpr uintptr_t kAddrCacheDataCallListeners   = 0x140150CB0ULL; // (cacheData*, bool firstWrite)
constexpr uintptr_t kAddrMeshModelRemoveFromRend  = 0x1402A6B30ULL; // (meshModel*)
constexpr uintptr_t kAddrMeshModelAddToRend       = 0x14029CF80ULL; // (meshModel*)
constexpr uintptr_t kAddrMeshModelSetTransform    = 0x1402A98C0ULL; // (meshModel*, LinearTransform*, float)
constexpr uintptr_t kAddrClientMeshUpdateModel    = 0x140362790ULL; // (meshComp*, float)
constexpr uintptr_t kAddrDriverUpdateRuntimeParam = 0x140872630ULL; // (driverComp*)
constexpr uintptr_t kAddrProxyWriterFloatAssign   = 0x1407B7270ULL; // (writer*, const float*)
constexpr uintptr_t kAddrProxyWriterVec4Assign    = 0x1407B7340ULL; // (writer*, const Vec4*)
constexpr uintptr_t kAddrCompFireEventOn          = 0x14081E4B0ULL; // (comp*, uint32 eventHash)
constexpr uintptr_t kAddrCompFireEventOff         = 0x1402554A0ULL; // (comp*, uint32 eventHash)
constexpr uintptr_t kAddrSubCompFireEventOff      = 0x1408E2370ULL; // (subComp*, uint32 eventHash)

// Verified component light event hashes (0x140821E0F..0x140822238):
constexpr uint32_t kEvHeadlightsOn   = 0x8FE87A7FU;
constexpr uint32_t kEvHeadlightsOff  = 0x426BE4E7U;
constexpr uint32_t kEvBrakeLightsOn  = 0x575CC1E7U;
constexpr uint32_t kEvBrakeLightsOff = 0x31315D7FU;
constexpr uint32_t kEvHazardsOn1     = 0x5C690F7DU;
constexpr uint32_t kEvHazardsOn2     = 0x7C714006U;
constexpr uint32_t kEvHazardsOff1    = 0x0A8ED0A5U;
constexpr uint32_t kEvHazardsOff2    = 0xB631FC7EU;

// Inline hook targets (.pdata + 16-byte unpacked prologues verified in world_cam_re.md §5):
constexpr uintptr_t kAddrDriverPostPhysSync    = 0x14086CA90ULL;
constexpr uintptr_t kAddrDriverPostPhysSyncEnd = 0x14086CB99ULL;
constexpr uint8_t   kPrologueDriverPostPhysSync[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x8B,
    0xD9, 0x48, 0x8B, 0x0D, 0xB8, 0x95, 0x49, 0x01
};

constexpr uintptr_t kAddrLightPostPhysSync     = 0x1408215D0ULL;
constexpr uintptr_t kAddrLightPostPhysSyncEnd  = 0x14082160DULL;
constexpr uint8_t   kPrologueLightPostPhysSync[16] = {
    0x40, 0x55, 0x53, 0x57, 0x48, 0x8D, 0x6C, 0x24,
    0x80, 0x48, 0x81, 0xEC, 0x80, 0x01, 0x00, 0x00
};

// Entity / component member offsets:
constexpr size_t kOffEntityComponentCollection = 0x038ULL;
constexpr size_t kOffTodGlobalCurrentTime      = 0x058ULL; // float (0..24)
constexpr size_t kOffTodGlobalOverrideActive   = 0x05CULL; // u8
constexpr size_t kOffWeatherRain               = 0x040ULL; // float
constexpr size_t kOffWeatherSnow               = 0x044ULL; // float
constexpr size_t kOffWeatherWetness            = 0x048ULL; // float
constexpr size_t kOffWeatherPropRain           = 0x050ULL; // CacheData*
constexpr size_t kOffWeatherPropSnow           = 0x058ULL; // CacheData*
constexpr size_t kOffWeatherPropWetness        = 0x060ULL; // CacheData*
constexpr size_t kOffDriverWeakEntitySlot      = 0x238ULL; // WeakPtr<Entity> slot ptr
constexpr size_t kOffMeshCompCollection        = 0x008ULL; // ComponentCollection*
constexpr size_t kOffMeshCompIndex             = 0x018ULL; // uint8 component index
constexpr size_t kOffMeshCompModel             = 0x038ULL; // MeshModel*
constexpr size_t kOffMeshModelRenderHandle     = 0x030ULL; // uint16 (0xFFFF == hidden)

// ClientRaceLightComponent offsets (0x141541170, size 0x350):
constexpr size_t kOffLightSubCompBegin         = 0x038ULL;
constexpr size_t kOffLightSubCompEnd           = 0x040ULL;
constexpr size_t kOffLightCopComponent         = 0x188ULL; // non-null on Cop vehicles
constexpr size_t kOffLightTailBrakeWriter      = 0x190ULL; // ProxyPropertyWriter<float> (value at +0x18)
constexpr size_t kOffLightMainWriter           = 0x1C0ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20)
constexpr size_t kOffLightBlinkersWriter       = 0x200ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20)
constexpr size_t kOffLightSirensWriter         = 0x240ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20)
constexpr size_t kOffLightOnOffWriter          = 0x280ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20)
constexpr size_t kOffLightFlagHeadlights       = 0x338ULL; // u8
constexpr size_t kOffLightFlagBrakeLights      = 0x339ULL; // u8
constexpr size_t kOffLightFlagHazardsA         = 0x33DULL; // u8
constexpr size_t kOffLightFlagHazardsB         = 0x33EULL; // u8
constexpr size_t kOffLightFlagReverse          = 0x343ULL; // u8

// ClientAnimationComponent backing floats (+0x2C8..+0x2E4):
constexpr size_t kOffAnimAeroBackingFloats     = 0x2C8ULL; // float[8]

// ============================================================================
// Snapshots & Persistent State (Zero thread_local, NoDestruct hooks)
// ============================================================================

struct TodSnapshot {
    bool    valid = false;
    float   currentTime = 12.0f;
    uint8_t overrideActive = 0;
};

struct WeatherSnapshot {
    bool  valid = false;
    float rain = 0.0f;
    float snow = 0.0f;
    float wetness = 0.0f;
};

struct LightSnapshot {
    bool      valid = false;
    uintptr_t vehicleAddr = 0;
    uintptr_t lightCompAddr = 0;
    float     tailBrakeIntensity = 0.0f;
    float     carLightsMain[4]{};
    float     carLightsBlinkers[4]{};
    float     sirens[4]{};
    float     onOff[4]{};
    uint8_t   flagHeadlights = 0;
    uint8_t   flagBrakeLights = 0;
    uint8_t   flagHazardsA = 0;
    uint8_t   flagHazardsB = 0;
    uint8_t   flagReverse = 0;
};

struct AeroSnapshot {
    bool      valid = false;
    uintptr_t animCompAddr = 0;
    float     values[8]{};
};

struct HiddenMeshEntry {
    void* meshComp = nullptr;
    void* meshModel = nullptr;
};

static constexpr int kMaxHiddenDriverMeshes = 16;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::NoDestruct<SafetyHookInline> g_hookDriverPostPhysSync{};
ru::NoDestruct<SafetyHookInline> g_hookLightPostPhysSync{};

SRWLOCK g_worldLock = SRWLOCK_INIT;
std::atomic<bool> g_worldHooksInstalled{false};
std::atomic<bool> g_worldActive{false};
std::atomic<int>  g_worldActiveHookCalls{0};
std::atomic<bool> g_showDriverDesired{true};
std::atomic<bool> g_anyLightOverrideActive{false};
std::atomic<uintptr_t> g_stagedLightCompAddr{0};

// Protected by g_worldLock:
TodSnapshot         g_todSnap{};
WeatherSnapshot     g_weatherSnap{};
LightSnapshot       g_lightSnap{};
AeroSnapshot        g_aeroSnap{};
PhotoModeWorldState g_lastAppliedState{};
bool                g_hasLastAppliedState = false;
bool                g_todWasOverridden = false;
bool                g_weatherWasOverridden = false;
bool                g_lightsWereOverridden = false;
bool                g_aeroWasOverridden = false;
HiddenMeshEntry     g_hiddenDriverMeshes[kMaxHiddenDriverMeshes]{};
int                 g_hiddenDriverMeshCount = 0;
uintptr_t           g_hiddenDriverEntityAddr = 0;

struct WorldHookCallGuard {
    WorldHookCallGuard() noexcept {
        g_worldActiveHookCalls.fetch_add(1, std::memory_order_acq_rel);
    }
    ~WorldHookCallGuard() noexcept {
        g_worldActiveHookCalls.fetch_sub(1, std::memory_order_acq_rel);
    }
    WorldHookCallGuard(const WorldHookCallGuard&) = delete;
    WorldHookCallGuard& operator=(const WorldHookCallGuard&) = delete;
};

constexpr bool IsPlausiblePtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

bool VerifyFunctionPdataAndPrologue(
    uintptr_t fnStart,
    uintptr_t expectedMinEnd,
    const uint8_t expectedPrologue[16],
    const char* name) noexcept {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(static_cast<DWORD64>(fnStart), &imageBase, nullptr);
    if (!rf || imageBase == 0) {
        ru::log::Error("PhotoModeWorld: .pdata missing for %s @ 0x%llX.", name, static_cast<unsigned long long>(fnStart));
        return false;
    }
    const uintptr_t actualStart = static_cast<uintptr_t>(imageBase) + rf->BeginAddress;
    const uintptr_t actualEnd   = static_cast<uintptr_t>(imageBase) + rf->EndAddress;
    if (actualStart != fnStart || actualEnd < expectedMinEnd) {
        ru::log::Error(
            "PhotoModeWorld: .pdata mismatch for %s (got 0x%llX..0x%llX, expected 0x%llX..>=0x%llX).",
            name,
            static_cast<unsigned long long>(actualStart),
            static_cast<unsigned long long>(actualEnd),
            static_cast<unsigned long long>(fnStart),
            static_cast<unsigned long long>(expectedMinEnd));
        return false;
    }
    if (!ru::mem::IsMemoryReadable(fnStart, 16) ||
        std::memcmp(reinterpret_cast<const void*>(fnStart), expectedPrologue, 16) != 0) {
        ru::log::Error("PhotoModeWorld: 16-byte prologue mismatch for %s @ 0x%llX.", name, static_cast<unsigned long long>(fnStart));
        return false;
    }
    return true;
}

// ============================================================================
// SEH-Guarded Leaf Engine Helpers (Trivially Destructible Locals Only)
// ============================================================================

using FnEntityIteratorFirst    = void*(__fastcall*)(void* entityWorld, const void* typeInfo);
using FnVemSetDirty            = void(__fastcall*)(void* vem);
using FnUpdaterPostQueryUpdate = void(__fastcall*)(void* updater, const fb::UpdateInfo* updateInfo, void* queryResult);
using FnCacheDataCallListeners = void(__fastcall*)(void* cacheData, bool firstWrite);
using FnMeshModelVoid          = void(__fastcall*)(void* meshModel);
using FnMeshModelSetTransform  = void(__fastcall*)(void* meshModel, const fb::LinearTransform* tx, float interp);
using FnClientMeshUpdateModel  = void(__fastcall*)(void* meshComp, float interp);
using FnDriverUpdateRuntime    = void(__fastcall*)(void* driverComp);
using FnProxyWriterFloatAssign = void(__fastcall*)(void* writer, const float* value);
using FnProxyWriterVec4Assign  = void(__fastcall*)(void* writer, const float* value4);
using FnCompFireEvent          = void(__fastcall*)(void* comp, uint32_t eventHash);

void MarkVemDirtySeh() noexcept {
    __try {
        const uintptr_t vem = *reinterpret_cast<const uintptr_t*>(kGlobalVemPtr);
        if (IsPlausiblePtr(vem)) {
            auto setDirty = reinterpret_cast<FnVemSetDirty>(kAddrVemSetDirty);
            setDirty(reinterpret_cast<void*>(vem));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

uint8_t* FindTodGlobalTimeEntitySeh() noexcept {
    __try {
        // Fast path: iterate ClientTimeOfDayGlobalTimeEntityUpdater->m_instances (+0x18..+0x20).
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodGlobalTimeUpdater);
        if (IsPlausiblePtr(updater)) {
            const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) &&
                end > begin && (end - begin) <= 64) {
                void* inst = begin[0];
                if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(inst)) &&
                    *reinterpret_cast<const uintptr_t*>(inst) == kVtClientTodGlobalTimeEntity) {
                    return static_cast<uint8_t*>(inst);
                }
            }
        }
        // Fallback: EntityIterator::first(clientEntityWorld, TI::ClientTimeOfDayGlobalTimeEntity).
        const uintptr_t world = *reinterpret_cast<const uintptr_t*>(kGlobalClientEntityWorldPtr);
        if (!IsPlausiblePtr(world)) {
            return nullptr;
        }
        auto iterFirst = reinterpret_cast<FnEntityIteratorFirst>(kAddrEntityIteratorFirst);
        void* node = iterFirst(
            reinterpret_cast<void*>(world),
            reinterpret_cast<const void*>(kTiClientTodGlobalTimeEntity));
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(node)) ||
            reinterpret_cast<uintptr_t>(node) <= 0x48ULL) {
            return nullptr;
        }
        auto* entity = static_cast<uint8_t*>(node) - 0x48;
        if (*reinterpret_cast<const uintptr_t*>(entity) == kVtClientTodGlobalTimeEntity) {
            return entity;
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

uint8_t* FindWeatherGlobalEntitySeh() noexcept {
    __try {
        const uintptr_t world = *reinterpret_cast<const uintptr_t*>(kGlobalClientEntityWorldPtr);
        if (!IsPlausiblePtr(world)) {
            return nullptr;
        }
        auto iterFirst = reinterpret_cast<FnEntityIteratorFirst>(kAddrEntityIteratorFirst);
        void* node = iterFirst(
            reinterpret_cast<void*>(world),
            reinterpret_cast<const void*>(kTiWeatherGlobalEntity));
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(node)) ||
            reinterpret_cast<uintptr_t>(node) <= 0x30ULL) {
            return nullptr;
        }
        auto* entity = static_cast<uint8_t*>(node) - 0x30;
        if (*reinterpret_cast<const uintptr_t*>(entity) == kVtWeatherGlobalEntity) {
            return entity;
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void* FindComponentByVtableSeh(void* entity, uintptr_t expectedVtable) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(entity))) {
        return nullptr;
    }
    __try {
        auto* col = *reinterpret_cast<uint8_t* const*>(
            static_cast<const uint8_t*>(entity) + kOffEntityComponentCollection);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(col))) {
            return nullptr;
        }
        const uint8_t count = col[0x08];
        for (uint8_t i = 0; i < count; ++i) {
            const uint8_t* entry = col + 0x10 + static_cast<size_t>(i) * 0x10;
            void* comp = *reinterpret_cast<void* const*>(entry + 0x08);
            if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(comp))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(comp) == expectedVtable) {
                return comp;
            }
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void* GetLocalPlayerVehicleSeh() noexcept {
    __try {
        const uintptr_t car = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        return IsPlausiblePtr(car) ? reinterpret_cast<void*>(car) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// --- Time of Day SEH helpers ---

bool ReadTodSeh(uint8_t* todGlobal, float* outTime, uint8_t* outOverride) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(todGlobal))) {
        return false;
    }
    __try {
        float t = 12.0f;
        std::memcpy(&t, todGlobal + kOffTodGlobalCurrentTime, sizeof(float));
        if (!std::isfinite(t)) {
            return false;
        }
        if (outTime) *outTime = t;
        if (outOverride) *outOverride = todGlobal[kOffTodGlobalOverrideActive];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void WriteAndPumpTodSeh(uint8_t* todGlobal, float hours, uint8_t overrideActive) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(todGlobal))) {
        return;
    }
    __try {
        std::memcpy(todGlobal + kOffTodGlobalCurrentTime, &hours, sizeof(float));
        todGlobal[kOffTodGlobalOverrideActive] = overrideActive;

        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodGlobalTimeUpdater);
        if (IsPlausiblePtr(updater)) {
            fb::UpdateInfo ui{};
            ui.deltaTime = 0.0f;
            ui.interpolationFactor = 1.0f;
            auto pump = reinterpret_cast<FnUpdaterPostQueryUpdate>(kAddrTodGlobalPostQueryUpdate);
            pump(reinterpret_cast<void*>(updater), &ui, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// --- Weather SEH helpers ---

bool ReadWeatherSeh(uint8_t* weatherEnt, float* outRain, float* outSnow, float* outWetness) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(weatherEnt))) {
        return false;
    }
    __try {
        float r = 0.0f, s = 0.0f, w = 0.0f;
        std::memcpy(&r, weatherEnt + kOffWeatherRain,    sizeof(float));
        std::memcpy(&s, weatherEnt + kOffWeatherSnow,    sizeof(float));
        std::memcpy(&w, weatherEnt + kOffWeatherWetness, sizeof(float));
        if (!std::isfinite(r) || !std::isfinite(s) || !std::isfinite(w)) {
            return false;
        }
        if (outRain) *outRain = r;
        if (outSnow) *outSnow = s;
        if (outWetness) *outWetness = w;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void PublishWeatherFloatProp(uint8_t* weatherEnt, size_t propOffset, float val) noexcept {
    auto* cachePtr = *reinterpret_cast<uintptr_t* const*>(weatherEnt + propOffset);
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(cachePtr))) {
        return;
    }
    const uintptr_t raw = *cachePtr;
    const uintptr_t valAddr = raw & ~3ULL;
    if (!IsPlausiblePtr(valAddr)) {
        return;
    }
    *cachePtr = raw | 3ULL;
    *reinterpret_cast<float*>(valAddr) = val;
    const bool firstWrite = ((~raw) & 1ULL) != 0;
    auto callListeners = reinterpret_cast<FnCacheDataCallListeners>(kAddrCacheDataCallListeners);
    callListeners(cachePtr, firstWrite);
}

void WriteAndPumpWeatherSeh(uint8_t* weatherEnt, float rain, float snow, float wetness) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(weatherEnt))) {
        return;
    }
    __try {
        std::memcpy(weatherEnt + kOffWeatherRain,    &rain,    sizeof(float));
        std::memcpy(weatherEnt + kOffWeatherSnow,    &snow,    sizeof(float));
        std::memcpy(weatherEnt + kOffWeatherWetness, &wetness, sizeof(float));

        PublishWeatherFloatProp(weatherEnt, kOffWeatherPropRain,    rain);
        PublishWeatherFloatProp(weatherEnt, kOffWeatherPropSnow,    snow);
        PublishWeatherFloatProp(weatherEnt, kOffWeatherPropWetness, wetness);

        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalWeatherQueryUpdater);
        if (IsPlausiblePtr(updater)) {
            fb::UpdateInfo ui{};
            ui.deltaTime = 0.0f;
            ui.interpolationFactor = 1.0f;
            auto pump = reinterpret_cast<FnUpdaterPostQueryUpdate>(kAddrWeatherQueryPostUpdate);
            pump(reinterpret_cast<void*>(updater), &ui, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// --- Driver Visibility SEH helpers ---

void* GetDriverEntityFromCarSeh(void* car) noexcept {
    void* driverComp = FindComponentByVtableSeh(car, kVtClientAnimatedDriverComp);
    if (driverComp == nullptr) {
        return nullptr;
    }
    __try {
        const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(driverComp) + kOffDriverWeakEntitySlot);
        if (!IsPlausiblePtr(weakSlot)) {
            return nullptr;
        }
        const uintptr_t weakToken = *reinterpret_cast<const uintptr_t*>(weakSlot);
        if (weakToken < 8ULL || !IsPlausiblePtr(weakToken - 8ULL)) {
            return nullptr;
        }
        return reinterpret_cast<void*>(weakToken - 8ULL);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

int HideDriverMeshesSeh(void* driverEntity, HiddenMeshEntry outEntries[kMaxHiddenDriverMeshes]) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(driverEntity))) {
        return 0;
    }
    int count = 0;
    __try {
        auto* col = *reinterpret_cast<uint8_t* const*>(
            static_cast<const uint8_t*>(driverEntity) + kOffEntityComponentCollection);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(col))) {
            return 0;
        }
        const uint8_t compCount = col[0x08];
        auto removeFromRenderer = reinterpret_cast<FnMeshModelVoid>(kAddrMeshModelRemoveFromRend);
        for (uint8_t i = 0; i < compCount && count < kMaxHiddenDriverMeshes; ++i) {
            const uint8_t* entry = col + 0x10 + static_cast<size_t>(i) * 0x10;
            void* comp = *reinterpret_cast<void* const*>(entry + 0x08);
            if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(comp))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(comp) != kVtClientMeshComp) {
                continue;
            }
            void* meshModel = *reinterpret_cast<void* const*>(
                static_cast<const uint8_t*>(comp) + kOffMeshCompModel);
            if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(meshModel))) {
                continue;
            }
            const uint16_t handle = *reinterpret_cast<const uint16_t*>(
                static_cast<const uint8_t*>(meshModel) + kOffMeshModelRenderHandle);
            if (handle != 0xFFFFu) {
                removeFromRenderer(meshModel);
                outEntries[count].meshComp  = comp;
                outEntries[count].meshModel = meshModel;
                ++count;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}

void RestoreDriverMeshesSeh(
    void* currentDriverEntity,
    const HiddenMeshEntry entries[kMaxHiddenDriverMeshes],
    int count) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(currentDriverEntity)) || count <= 0) {
        return;
    }
    __try {
        auto addToRenderer = reinterpret_cast<FnMeshModelVoid>(kAddrMeshModelAddToRend);
        auto setTransform  = reinterpret_cast<FnMeshModelSetTransform>(kAddrMeshModelSetTransform);
        auto updateMesh    = reinterpret_cast<FnClientMeshUpdateModel>(kAddrClientMeshUpdateModel);

        // Re-verify each hidden meshComp still belongs to currentDriverEntity's ComponentCollection
        // before re-adding (prevents UAF if the driver entity was recreated/destroyed).
        auto* col = *reinterpret_cast<uint8_t* const*>(
            static_cast<const uint8_t*>(currentDriverEntity) + kOffEntityComponentCollection);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(col))) {
            return;
        }
        const uint8_t compCount = col[0x08];
        for (int idx = 0; idx < count; ++idx) {
            void* targetComp  = entries[idx].meshComp;
            void* targetModel = entries[idx].meshModel;
            if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(targetComp)) ||
                !IsPlausiblePtr(reinterpret_cast<uintptr_t>(targetModel))) {
                continue;
            }
            bool stillPresent = false;
            for (uint8_t i = 0; i < compCount; ++i) {
                void* comp = *reinterpret_cast<void* const*>(col + 0x10 + static_cast<size_t>(i) * 0x10 + 0x08);
                if (comp == targetComp &&
                    *reinterpret_cast<const uintptr_t*>(comp) == kVtClientMeshComp &&
                    *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(comp) + kOffMeshCompModel) == targetModel) {
                    stillPresent = true;
                    break;
                }
            }
            if (!stillPresent) {
                continue;
            }

            const uint16_t handle = *reinterpret_cast<const uint16_t*>(
                static_cast<const uint8_t*>(targetModel) + kOffMeshModelRenderHandle);
            if (handle == 0xFFFFu) {
                addToRenderer(targetModel);

                // Compute exact worldTransform slot from ComponentCollection (verified @ 0x14036584F..0x1403658A3).
                auto* meshBytes = static_cast<uint8_t*>(targetComp);
                auto* mcCol = *reinterpret_cast<uint8_t* const*>(meshBytes + kOffMeshCompCollection);
                if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(mcCol))) {
                    const uint8_t compIdx        = meshBytes[kOffMeshCompIndex];
                    const uint32_t packed        = *reinterpret_cast<const uint32_t*>(mcCol + static_cast<size_t>(compIdx) * 16u + 0x14u);
                    const uint8_t txIdx          = static_cast<uint8_t>(packed >> 18);
                    const uint8_t offsetCount    = mcCol[0x09];
                    const uint8_t transformCount = mcCol[0x0A];
                    const size_t qwordOff16 = (txIdx != 0xFFu)
                        ? (static_cast<size_t>(offsetCount) + 5u + (static_cast<size_t>(transformCount) + txIdx) * 4u)
                        : (static_cast<size_t>(transformCount) * 4u + 1u + static_cast<size_t>(offsetCount));
                    const auto* worldTx = reinterpret_cast<const fb::LinearTransform*>(mcCol + (qwordOff16 << 4));
                    setTransform(targetModel, worldTx, 1.0f);
                }
                updateMesh(targetComp, 1.0f);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// --- Vehicle Lights & Sirens SEH helpers ---

void FireLightOffWithSubComps(uint8_t* comp, uint32_t eventHash) noexcept {
    auto fireOff    = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOff);
    auto fireSubOff = reinterpret_cast<FnCompFireEvent>(kAddrSubCompFireEventOff);
    fireOff(comp, eventHash);

    auto* begin = *reinterpret_cast<uint8_t* const*>(comp + kOffLightSubCompBegin);
    auto* end   = *reinterpret_cast<uint8_t* const*>(comp + kOffLightSubCompEnd);
    if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) &&
        end > begin && ((end - begin) % 0x10) == 0 && ((end - begin) / 0x10) <= 64) {
        for (uint8_t* it = begin; it < end; it += 0x10) {
            if (it[0x08] != 0) {
                void* sub = *reinterpret_cast<void* const*>(it);
                if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(sub))) {
                    fireSubOff(sub, eventHash);
                }
            }
        }
    }
}

bool SnapshotLightsSeh(void* car, LightSnapshot* out) noexcept {
    void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
    if (lightComp == nullptr || out == nullptr) {
        return false;
    }
    __try {
        auto* lc = static_cast<uint8_t*>(lightComp);
        out->vehicleAddr        = reinterpret_cast<uintptr_t>(car);
        out->lightCompAddr      = reinterpret_cast<uintptr_t>(lightComp);
        std::memcpy(&out->tailBrakeIntensity, lc + kOffLightTailBrakeWriter + 0x18u, sizeof(float));
        std::memcpy(out->carLightsMain,       lc + kOffLightMainWriter      + 0x20u, 16);
        std::memcpy(out->carLightsBlinkers,   lc + kOffLightBlinkersWriter  + 0x20u, 16);
        std::memcpy(out->sirens,              lc + kOffLightSirensWriter    + 0x20u, 16);
        std::memcpy(out->onOff,               lc + kOffLightOnOffWriter     + 0x20u, 16);
        out->flagHeadlights  = lc[kOffLightFlagHeadlights];
        out->flagBrakeLights = lc[kOffLightFlagBrakeLights];
        out->flagHazardsA    = lc[kOffLightFlagHazardsA];
        out->flagHazardsB    = lc[kOffLightFlagHazardsB];
        out->flagReverse     = lc[kOffLightFlagReverse];
        out->valid = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->valid = false;
        return false;
    }
}

void ApplyLightsToCompSeh(
    uint8_t* lc,
    const LightSnapshot* snap,
    const PhotoModeWorldState* st,
    bool restoreOnly) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(lc)) || snap == nullptr || !snap->valid) {
        return;
    }
    __try {
        auto writeFloat = reinterpret_cast<FnProxyWriterFloatAssign>(kAddrProxyWriterFloatAssign);
        auto writeVec4  = reinterpret_cast<FnProxyWriterVec4Assign>(kAddrProxyWriterVec4Assign);
        auto fireOn     = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);

        float tailBrake = snap->tailBrakeIntensity;
        alignas(16) float mainLights[4];
        alignas(16) float blinkers[4];
        alignas(16) float sirens[4];
        alignas(16) float onOff[4];
        std::memcpy(mainLights, snap->carLightsMain,     16);
        std::memcpy(blinkers,   snap->carLightsBlinkers, 16);
        std::memcpy(sirens,     snap->sirens,            16);
        std::memcpy(onOff,      snap->onOff,             16);

        bool wantHeadlights = (snap->flagHeadlights != 0);
        bool wantBrakes     = (snap->flagBrakeLights != 0);
        bool wantHazards    = (snap->flagHazardsA != 0 || snap->flagHazardsB != 0);

        if (!restoreOnly && st != nullptr) {
            if (st->headlightsMode == 1) {
                wantHeadlights = true;
                mainLights[0] = 1.0f;
            } else if (st->headlightsMode == 2) {
                wantHeadlights = false;
                mainLights[0] = 0.0f;
            }

            if (st->brakeLightsMode == 1) {
                wantBrakes = true;
                mainLights[1] = 1.0f;
                tailBrake = 2.0f; // Full brake intensity (verified @ 0x1413CDCB0)
            } else if (st->brakeLightsMode == 2) {
                wantBrakes = false;
                mainLights[1] = 0.0f;
                tailBrake = 0.0f;
            }

            if (st->hazardsOn) {
                wantHazards = true;
                blinkers[0] = 1.0f; blinkers[1] = 1.0f; blinkers[2] = 1.0f; blinkers[3] = 1.0f;
            } else {
                wantHazards = false;
                blinkers[0] = 0.0f; blinkers[1] = 0.0f; blinkers[2] = 0.0f; blinkers[3] = 0.0f;
            }

            const bool isCop = (*reinterpret_cast<void* const*>(lc + kOffLightCopComponent) != nullptr);
            if (isCop) {
                if (st->sirensMode == 1) {
                    sirens[0] = 1.0f; sirens[1] = 1.0f; sirens[2] = 1.0f; sirens[3] = 1.0f;
                    onOff[0]  = 1.0f; onOff[1]  = 1.0f; onOff[2]  = 1.0f; onOff[3]  = 1.0f;
                } else if (st->sirensMode == 2) {
                    sirens[0] = 0.0f; sirens[1] = 0.0f; sirens[2] = 0.0f; sirens[3] = 0.0f;
                    onOff[0]  = 0.0f; onOff[1]  = 0.0f; onOff[2]  = 0.0f; onOff[3]  = 0.0f;
                }
            }
        }

        // Synchronously push emissive shader parameters via ProxyPropertyWriters.
        writeFloat(lc + kOffLightTailBrakeWriter, &tailBrake);
        writeVec4(lc + kOffLightMainWriter,       mainLights);
        writeVec4(lc + kOffLightBlinkersWriter,   blinkers);
        writeVec4(lc + kOffLightSirensWriter,     sirens);
        writeVec4(lc + kOffLightOnOffWriter,      onOff);

        // Toggle dynamic ClientSpotLightEntity / point light component events cleanly.
        if (wantHeadlights && lc[kOffLightFlagHeadlights] == 0) {
            fireOn(lc, kEvHeadlightsOn);
            lc[kOffLightFlagHeadlights] = 1u;
        } else if (!wantHeadlights && lc[kOffLightFlagHeadlights] != 0) {
            FireLightOffWithSubComps(lc, kEvHeadlightsOff);
            lc[kOffLightFlagHeadlights] = 0u;
        }

        if (wantBrakes && lc[kOffLightFlagBrakeLights] == 0) {
            fireOn(lc, kEvBrakeLightsOn);
            lc[kOffLightFlagBrakeLights] = 1u;
        } else if (!wantBrakes && lc[kOffLightFlagBrakeLights] != 0) {
            FireLightOffWithSubComps(lc, kEvBrakeLightsOff);
            lc[kOffLightFlagBrakeLights] = 0u;
        }

        const bool curHazards = (lc[kOffLightFlagHazardsA] != 0 || lc[kOffLightFlagHazardsB] != 0);
        if (wantHazards && !curHazards) {
            fireOn(lc, kEvHazardsOn1);
            fireOn(lc, kEvHazardsOn2);
            lc[kOffLightFlagHazardsA] = 1u;
            lc[kOffLightFlagHazardsB] = 1u;
        } else if (!wantHazards && curHazards) {
            fireOn(lc, kEvHazardsOff1);
            fireOn(lc, kEvHazardsOff2);
            lc[kOffLightFlagHazardsA] = 0u;
            lc[kOffLightFlagHazardsB] = 0u;
        }

        if (restoreOnly) {
            lc[kOffLightFlagReverse] = snap->flagReverse;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// --- Active Aero SEH helpers ---

bool SnapshotAeroSeh(void* car, AeroSnapshot* out) noexcept {
    void* animComp = FindComponentByVtableSeh(car, kVtClientAnimationComp);
    if (animComp == nullptr || out == nullptr) {
        return false;
    }
    __try {
        out->animCompAddr = reinterpret_cast<uintptr_t>(animComp);
        std::memcpy(
            out->values,
            static_cast<const uint8_t*>(animComp) + kOffAnimAeroBackingFloats,
            sizeof(out->values));
        out->valid = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->valid = false;
        return false;
    }
}

void ApplyAeroValuesSeh(void* animComp, const float values[8], bool overrideActive) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(animComp))) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(animComp) != kVtClientAnimationComp) {
            return;
        }
        ru::interp::SetActiveAeroPhotoModeOverride(animComp, overrideActive);
        ru::interp::SyncActiveAeroHistory(animComp, values);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool CheckIsCopVehicleSeh(void* car) noexcept {
    void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
    if (lightComp == nullptr) {
        return false;
    }
    __try {
        return *reinterpret_cast<void* const*>(
            static_cast<const uint8_t*>(lightComp) + kOffLightCopComponent) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryDriverKeepAliveWhilePhotoModeSeh(void* driverComp) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(driverComp))) {
        return false;
    }
    __try {
        const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(driverComp) + kOffDriverWeakEntitySlot);
        if (IsPlausiblePtr(weakSlot) && *reinterpret_cast<const uintptr_t*>(weakSlot) != 0) {
            // Driver is already spawned: keep runtime parameters updated without running the
            // 15.8m camera distance-cull branch so telephoto Photo Mode shots never hide the driver.
            auto updateRuntime = reinterpret_cast<FnDriverUpdateRuntime>(kAddrDriverUpdateRuntimeParam);
            updateRuntime(driverComp);
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ============================================================================
// Detours
// ============================================================================

void __fastcall Hook_Driver_OnPostPhysicsUpdateSync(
    void* self,
    const fb::UpdateInfo* updateInfo,
    void* player) {
    WorldHookCallGuard guard;

    if (g_worldActive.load(std::memory_order_acquire)) {
        if (!g_showDriverDesired.load(std::memory_order_acquire)) {
            // Suppress driver spawn/cull while user explicitly hid the driver.
            return;
        }
        // When Drivers == ON in unpaused/live Photo Mode, prevent >15.8m telephoto distance culling
        // on already-spawned drivers.
        if (TryDriverKeepAliveWhilePhotoModeSeh(self)) {
            return;
        }
    }

    g_hookDriverPostPhysSync->fastcall<void>(self, updateInfo, player);
}

void __fastcall Hook_Light_OnPostPhysicsUpdateSync(
    void* self,
    const fb::UpdateInfo* updateInfo,
    void* player) {
    WorldHookCallGuard guard;

    if (g_worldActive.load(std::memory_order_acquire) &&
        g_anyLightOverrideActive.load(std::memory_order_acquire) &&
        reinterpret_cast<uintptr_t>(self) == g_stagedLightCompAddr.load(std::memory_order_acquire)) {
        // Skip physics-driven light overwriting on our staged player vehicle during unpaused/step ticks.
        return;
    }

    g_hookLightPostPhysSync->fastcall<void>(self, updateInfo, player);
}

} // namespace

// ============================================================================
// Public Helpers & Lifecycle API
// ============================================================================

const char* GetLightModeLabel(int mode) noexcept {
    switch (mode) {
        case 1:  return "On";
        case 2:  return "Off";
        default: return "Auto";
    }
}

const char* GetAeroModeLabel(int mode) noexcept {
    switch (mode) {
        case 1:  return "Retracted";
        case 2:  return "Deployed";
        case 3:  return "Airbrake Full";
        default: return "Auto";
    }
}

bool TryReadCurrentTimeOfDayHours(float& outHours) noexcept {
    uint8_t* tod = FindTodGlobalTimeEntitySeh();
    if (tod == nullptr) {
        return false;
    }
    float t = 12.0f;
    if (!ReadTodSeh(tod, &t, nullptr)) {
        return false;
    }
    outHours = std::fmod(t, 24.0f);
    if (outHours < 0.0f) {
        outHours += 24.0f;
    }
    return true;
}

bool TryReadCurrentWeather(float& outRain, float& outSnow, float& outWetness) noexcept {
    uint8_t* weather = FindWeatherGlobalEntitySeh();
    if (weather == nullptr) {
        return false;
    }
    return ReadWeatherSeh(weather, &outRain, &outSnow, &outWetness);
}

bool IsPlayerVehicleCop() noexcept {
    void* car = GetLocalPlayerVehicleSeh();
    return car != nullptr && CheckIsCopVehicleSeh(car);
}

void InstallPhotoModeWorld() noexcept {
    if (g_worldHooksInstalled.load(std::memory_order_acquire)) {
        return;
    }

    auto installOne = [](
        ru::NoDestruct<SafetyHookInline>& slot,
        uintptr_t addr,
        uintptr_t minEnd,
        const uint8_t prologue[16],
        void* detour,
        const char* label) -> bool {
        if (!VerifyFunctionPdataAndPrologue(addr, minEnd, prologue, label)) {
            return false;
        }
        auto res = safetyhook::InlineHook::create(reinterpret_cast<void*>(addr), detour);
        if (!res) {
            ru::log::Error("PhotoModeWorld: SafetyHookInline failed for %s @ 0x%llX.",
                           label, static_cast<unsigned long long>(addr));
            return false;
        }
        *slot = std::move(*res);
        return true;
    };

    const bool okDriver = installOne(
        g_hookDriverPostPhysSync, kAddrDriverPostPhysSync, kAddrDriverPostPhysSyncEnd,
        kPrologueDriverPostPhysSync, reinterpret_cast<void*>(&Hook_Driver_OnPostPhysicsUpdateSync),
        "ClientAnimatedDriverComponent::onPostPhysicsUpdateSync");
    const bool okLight = installOne(
        g_hookLightPostPhysSync, kAddrLightPostPhysSync, kAddrLightPostPhysSyncEnd,
        kPrologueLightPostPhysSync, reinterpret_cast<void*>(&Hook_Light_OnPostPhysicsUpdateSync),
        "ClientRaceLightComponent::onPostPhysicsUpdateSync");

    g_worldHooksInstalled.store(true, std::memory_order_release);
    ru::log::Info("PhotoModeWorld: installed hooks (driver=%d light=%d).",
                  okDriver ? 1 : 0, okLight ? 1 : 0);
}

void ShutdownPhotoModeWorld() noexcept {
    if (g_worldActive.load(std::memory_order_acquire)) {
        OnPhotoModeExitWorld();
    }

    if (!g_worldHooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_hookLightPostPhysSync->reset();
    g_hookDriverPostPhysSync->reset();

    for (int spin = 0; spin < 200 && g_worldActiveHookCalls.load(std::memory_order_acquire) > 0; ++spin) {
        Sleep(1);
    }
}

void OnPhotoModeEnterWorld() noexcept {
    uint8_t* tod     = FindTodGlobalTimeEntitySeh();
    uint8_t* weather = FindWeatherGlobalEntitySeh();
    void*    car     = GetLocalPlayerVehicleSeh();

    AcquireSRWLockExclusive(&g_worldLock);
    g_todSnap = TodSnapshot{};
    if (tod != nullptr && ReadTodSeh(tod, &g_todSnap.currentTime, &g_todSnap.overrideActive)) {
        g_todSnap.valid = true;
    }

    g_weatherSnap = WeatherSnapshot{};
    if (weather != nullptr && ReadWeatherSeh(weather, &g_weatherSnap.rain, &g_weatherSnap.snow, &g_weatherSnap.wetness)) {
        g_weatherSnap.valid = true;
    }

    g_lightSnap = LightSnapshot{};
    if (car != nullptr) {
        SnapshotLightsSeh(car, &g_lightSnap);
    }

    g_aeroSnap = AeroSnapshot{};
    if (car != nullptr) {
        SnapshotAeroSeh(car, &g_aeroSnap);
    }

    g_hasLastAppliedState   = false;
    g_todWasOverridden      = false;
    g_weatherWasOverridden  = false;
    g_lightsWereOverridden  = false;
    g_aeroWasOverridden     = false;
    g_hiddenDriverMeshCount = 0;
    g_hiddenDriverEntityAddr = 0;
    ReleaseSRWLockExclusive(&g_worldLock);

    g_showDriverDesired.store(true, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_stagedLightCompAddr.store(g_lightSnap.valid ? g_lightSnap.lightCompAddr : 0ULL, std::memory_order_release);
    g_worldActive.store(true, std::memory_order_release);
}

void OnPhotoModeExitWorld() noexcept {
    g_worldActive.store(false, std::memory_order_release);
    g_showDriverDesired.store(true, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_stagedLightCompAddr.store(0ULL, std::memory_order_release);

    TodSnapshot     todCopy{};
    WeatherSnapshot weatherCopy{};
    LightSnapshot   lightCopy{};
    AeroSnapshot    aeroCopy{};
    HiddenMeshEntry hiddenCopy[kMaxHiddenDriverMeshes]{};
    int             hiddenCount = 0;
    bool            restoreTod = false;
    bool            restoreWeather = false;
    bool            restoreLights = false;
    bool            restoreAero = false;

    AcquireSRWLockExclusive(&g_worldLock);
    todCopy        = g_todSnap;
    weatherCopy    = g_weatherSnap;
    lightCopy      = g_lightSnap;
    aeroCopy       = g_aeroSnap;
    restoreTod     = g_todWasOverridden && g_todSnap.valid;
    restoreWeather = g_weatherWasOverridden && g_weatherSnap.valid;
    restoreLights  = g_lightsWereOverridden && g_lightSnap.valid;
    restoreAero    = g_aeroWasOverridden && g_aeroSnap.valid;
    hiddenCount    = g_hiddenDriverMeshCount;
    if (hiddenCount > 0) {
        std::memcpy(hiddenCopy, g_hiddenDriverMeshes, static_cast<size_t>(hiddenCount) * sizeof(HiddenMeshEntry));
    }

    g_todSnap.valid         = false;
    g_weatherSnap.valid     = false;
    g_lightSnap.valid       = false;
    g_aeroSnap.valid        = false;
    g_hasLastAppliedState   = false;
    g_todWasOverridden      = false;
    g_weatherWasOverridden  = false;
    g_lightsWereOverridden  = false;
    g_aeroWasOverridden     = false;
    g_hiddenDriverMeshCount = 0;
    g_hiddenDriverEntityAddr = 0;
    ReleaseSRWLockExclusive(&g_worldLock);

    // 1. Always restore hidden driver meshes on exit!
    void* car = GetLocalPlayerVehicleSeh();
    if (hiddenCount > 0 && car != nullptr) {
        void* driverEnt = GetDriverEntityFromCarSeh(car);
        if (driverEnt != nullptr) {
            RestoreDriverMeshesSeh(driverEnt, hiddenCopy, hiddenCount);
        }
    }

    // 2. Restore Active Aero override & snapshotted wing state.
    ru::interp::SetActiveAeroPhotoModeOverride(nullptr, false);
    if (restoreAero && car != nullptr) {
        void* animComp = FindComponentByVtableSeh(car, kVtClientAnimationComp);
        if (animComp != nullptr && reinterpret_cast<uintptr_t>(animComp) == aeroCopy.animCompAddr) {
            ApplyAeroValuesSeh(animComp, aeroCopy.values, false);
        }
    }

    // 3. Restore Vehicle Lights & Sirens.
    if (restoreLights && car != nullptr) {
        void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
        if (lightComp != nullptr && reinterpret_cast<uintptr_t>(lightComp) == lightCopy.lightCompAddr) {
            ApplyLightsToCompSeh(static_cast<uint8_t*>(lightComp), &lightCopy, nullptr, true);
        }
    }

    // 4. Restore Weather & Wetness.
    bool dirtyVem = false;
    if (restoreWeather) {
        uint8_t* weather = FindWeatherGlobalEntitySeh();
        if (weather != nullptr) {
            WriteAndPumpWeatherSeh(weather, weatherCopy.rain, weatherCopy.snow, weatherCopy.wetness);
            dirtyVem = true;
        }
    }

    // 5. Restore Time of Day.
    if (restoreTod) {
        uint8_t* tod = FindTodGlobalTimeEntitySeh();
        if (tod != nullptr) {
            WriteAndPumpTodSeh(tod, todCopy.currentTime, todCopy.overrideActive);
            dirtyVem = true;
        }
    }

    if (dirtyVem) {
        MarkVemDirtySeh();
    }
}

void ApplyPhotoModeWorld(const PhotoModeWorldState& state) noexcept {
    if (!g_worldActive.load(std::memory_order_acquire)) {
        return;
    }

    PhotoModeWorldState prev{};
    bool hasPrev = false;
    TodSnapshot     todSnap{};
    WeatherSnapshot weatherSnap{};
    LightSnapshot   lightSnap{};
    AeroSnapshot    aeroSnap{};

    AcquireSRWLockShared(&g_worldLock);
    prev        = g_lastAppliedState;
    hasPrev     = g_hasLastAppliedState;
    todSnap     = g_todSnap;
    weatherSnap = g_weatherSnap;
    lightSnap   = g_lightSnap;
    aeroSnap    = g_aeroSnap;
    ReleaseSRWLockShared(&g_worldLock);

    bool needVemDirty = false;

    // ------------------------------------------------------------------------
    // 1. Time of Day (0..24h)
    // ------------------------------------------------------------------------
    const float clampedTod = std::fmod((std::max)(0.0f, state.todHours), 24.0f);
    const bool todChanged = !hasPrev ||
                            (state.overrideTod != prev.overrideTod) ||
                            (state.overrideTod && std::fabs(clampedTod - prev.todHours) > 1e-3f);
    if (todChanged) {
        uint8_t* tod = FindTodGlobalTimeEntitySeh();
        if (tod != nullptr) {
            if (state.overrideTod) {
                WriteAndPumpTodSeh(tod, clampedTod, 1u);
                AcquireSRWLockExclusive(&g_worldLock);
                g_todWasOverridden = true;
                ReleaseSRWLockExclusive(&g_worldLock);
                needVemDirty = true;
            } else if (todSnap.valid) {
                WriteAndPumpTodSeh(tod, todSnap.currentTime, todSnap.overrideActive);
                AcquireSRWLockExclusive(&g_worldLock);
                g_todWasOverridden = false;
                ReleaseSRWLockExclusive(&g_worldLock);
                needVemDirty = true;
            }
        }
    }

    // ------------------------------------------------------------------------
    // 2. Weather & Wet Roads (Rain / Snow / Wetness)
    // ------------------------------------------------------------------------
    const float cRain = (std::clamp)(state.rain,    0.0f, 1.0f);
    const float cSnow = (std::clamp)(state.snow,    0.0f, 1.0f);
    const float cWet  = (std::clamp)(state.wetness, 0.0f, 1.0f);
    const bool weatherChanged = !hasPrev ||
                                (state.overrideWeather != prev.overrideWeather) ||
                                (state.overrideWeather &&
                                 (std::fabs(cRain - prev.rain) > 1e-3f ||
                                  std::fabs(cSnow - prev.snow) > 1e-3f ||
                                  std::fabs(cWet  - prev.wetness) > 1e-3f));
    if (weatherChanged) {
        uint8_t* weather = FindWeatherGlobalEntitySeh();
        if (weather != nullptr) {
            if (state.overrideWeather) {
                WriteAndPumpWeatherSeh(weather, cRain, cSnow, cWet);
                AcquireSRWLockExclusive(&g_worldLock);
                g_weatherWasOverridden = true;
                ReleaseSRWLockExclusive(&g_worldLock);
                needVemDirty = true;
            } else if (weatherSnap.valid) {
                WriteAndPumpWeatherSeh(weather, weatherSnap.rain, weatherSnap.snow, weatherSnap.wetness);
                AcquireSRWLockExclusive(&g_worldLock);
                g_weatherWasOverridden = false;
                ReleaseSRWLockExclusive(&g_worldLock);
                needVemDirty = true;
            }
        }
    }

    if (needVemDirty) {
        MarkVemDirtySeh();
    }

    void* car = GetLocalPlayerVehicleSeh();

    // ------------------------------------------------------------------------
    // 3. Drivers Toggle (Instant Hide/Show While Paused, Preserves Exact Pose)
    // ------------------------------------------------------------------------
    g_showDriverDesired.store(state.showDriver, std::memory_order_release);
    if (car != nullptr) {
        void* driverEnt = GetDriverEntityFromCarSeh(car);
        if (!state.showDriver) {
            if (driverEnt != nullptr) {
                HiddenMeshEntry newlyHidden[kMaxHiddenDriverMeshes]{};
                const int newlyCount = HideDriverMeshesSeh(driverEnt, newlyHidden);
                if (newlyCount > 0) {
                    AcquireSRWLockExclusive(&g_worldLock);
                    if (g_hiddenDriverEntityAddr != reinterpret_cast<uintptr_t>(driverEnt)) {
                        g_hiddenDriverMeshCount  = 0;
                        g_hiddenDriverEntityAddr = reinterpret_cast<uintptr_t>(driverEnt);
                    }
                    for (int i = 0; i < newlyCount && g_hiddenDriverMeshCount < kMaxHiddenDriverMeshes; ++i) {
                        g_hiddenDriverMeshes[g_hiddenDriverMeshCount++] = newlyHidden[i];
                    }
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
        } else {
            HiddenMeshEntry toRestore[kMaxHiddenDriverMeshes]{};
            int restoreCount = 0;
            AcquireSRWLockExclusive(&g_worldLock);
            restoreCount = g_hiddenDriverMeshCount;
            if (restoreCount > 0) {
                std::memcpy(toRestore, g_hiddenDriverMeshes, static_cast<size_t>(restoreCount) * sizeof(HiddenMeshEntry));
                g_hiddenDriverMeshCount  = 0;
                g_hiddenDriverEntityAddr = 0;
            }
            ReleaseSRWLockExclusive(&g_worldLock);
            if (restoreCount > 0 && driverEnt != nullptr) {
                RestoreDriverMeshesSeh(driverEnt, toRestore, restoreCount);
            }
        }
    }

    // ------------------------------------------------------------------------
    // 4. Vehicle Lights & Sirens
    // ------------------------------------------------------------------------
    const bool anyLightOverride = (state.headlightsMode != 0) ||
                                  (state.brakeLightsMode != 0) ||
                                  state.hazardsOn ||
                                  (state.sirensMode != 0);
    g_anyLightOverrideActive.store(anyLightOverride, std::memory_order_release);

    const bool lightsChanged = !hasPrev ||
                               (state.headlightsMode  != prev.headlightsMode) ||
                               (state.brakeLightsMode != prev.brakeLightsMode) ||
                               (state.hazardsOn       != prev.hazardsOn) ||
                               (state.sirensMode      != prev.sirensMode);
    if (lightsChanged && car != nullptr) {
        void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
        if (lightComp != nullptr) {
            if (!lightSnap.valid || lightSnap.lightCompAddr != reinterpret_cast<uintptr_t>(lightComp)) {
                if (SnapshotLightsSeh(car, &lightSnap)) {
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightSnap = lightSnap;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            g_stagedLightCompAddr.store(reinterpret_cast<uintptr_t>(lightComp), std::memory_order_release);
            if (lightSnap.valid) {
                if (anyLightOverride) {
                    ApplyLightsToCompSeh(static_cast<uint8_t*>(lightComp), &lightSnap, &state, false);
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightsWereOverridden = true;
                    ReleaseSRWLockExclusive(&g_worldLock);
                } else {
                    ApplyLightsToCompSeh(static_cast<uint8_t*>(lightComp), &lightSnap, nullptr, true);
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightsWereOverridden = false;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // 5. Active Aero / Spoiler Staging
    // ------------------------------------------------------------------------
    const bool aeroChanged = !hasPrev || (state.aeroMode != prev.aeroMode);
    if (aeroChanged && car != nullptr) {
        void* animComp = FindComponentByVtableSeh(car, kVtClientAnimationComp);
        if (animComp != nullptr) {
            if (!aeroSnap.valid || aeroSnap.animCompAddr != reinterpret_cast<uintptr_t>(animComp)) {
                if (SnapshotAeroSeh(car, &aeroSnap)) {
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_aeroSnap = aeroSnap;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            if (state.aeroMode == 0) {
                if (aeroSnap.valid) {
                    ApplyAeroValuesSeh(animComp, aeroSnap.values, false);
                } else {
                    ru::interp::SetActiveAeroPhotoModeOverride(animComp, false);
                }
                AcquireSRWLockExclusive(&g_worldLock);
                g_aeroWasOverridden = false;
                ReleaseSRWLockExclusive(&g_worldLock);
            } else {
                float vals[8]{};
                if (state.aeroMode == 1) {
                    // Retracted: all 8 channels 0.0f
                } else if (state.aeroMode == 2) {
                    // Deployed (High-Speed Wing Up): highSpeed=1, airbrake=0, combined=1
                    vals[0] = 1.0f; // highSpeedWingMovement
                    vals[1] = 1.0f; // highSpeedWingMovementSimple
                    vals[2] = 0.0f; // airbrakeMovement
                    vals[3] = 0.0f; // airbrakeMovementSimple
                    vals[4] = 1.0f; // airbrakeSimplePlusHighSpeedSimple
                    vals[5] = 1.0f; // airbrakeSimplePlusHighSpeed
                    vals[6] = 1.0f; // airbrakePlusHighSpeedSimple
                    vals[7] = 1.0f; // airbrakePlusHighSpeed
                } else {
                    // Airbrake Full: all 8 channels 1.0f
                    for (float& v : vals) {
                        v = 1.0f;
                    }
                }
                ApplyAeroValuesSeh(animComp, vals, true);
                AcquireSRWLockExclusive(&g_worldLock);
                g_aeroWasOverridden = true;
                ReleaseSRWLockExclusive(&g_worldLock);
            }
        }
    }

    AcquireSRWLockExclusive(&g_worldLock);
    g_lastAppliedState    = state;
    g_lastAppliedState.todHours = clampedTod;
    g_lastAppliedState.rain     = cRain;
    g_lastAppliedState.snow     = cSnow;
    g_lastAppliedState.wetness  = cWet;
    g_hasLastAppliedState = true;
    ReleaseSRWLockExclusive(&g_worldLock);
}

} // namespace ru::photomode
