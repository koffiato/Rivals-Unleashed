// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeWorld.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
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

constexpr uintptr_t kGlobalClientEntityWorldPtr   = 0x141D0C330ULL; // ClientEntityWorld* (ToD / Weather entities)
constexpr uintptr_t kGlobalClientGameWorldPtr     = 0x141CF8F08ULL; // ClientGameWorld* (ClientRaceVehicleEntity)
constexpr uintptr_t kGlobalVemPtr                 = 0x141D3BA10ULL; // VisualEnvironmentManager*
constexpr uintptr_t kGlobalTodGlobalTimeUpdater   = 0x141D87630ULL; // SimpleUpdaterWithAutoDelete* (Pass 0)
constexpr uintptr_t kGlobalTodEntityUpdater       = 0x141D87638ULL; // SimpleUpdaterWithAutoDelete* (Pass 2)
constexpr uintptr_t kGlobalWeatherQueryUpdater    = 0x141DA9998ULL; // WeatherQueryEntityUpdater* (Pass 0)
constexpr uintptr_t kGlobalLocalPlayerVehiclePtr  = 0x141D89B58ULL; // ClientRaceVehicleEntity*

// TypeInfos:
constexpr uintptr_t kTiClientTodGlobalTimeEntity  = 0x141FA19B0ULL;
constexpr uintptr_t kTiClientTodEntity            = 0x141FA1A50ULL;
constexpr uintptr_t kTiWeatherGlobalEntity        = 0x141FEC380ULL;
constexpr uintptr_t kTiClientRaceVehicleEntity    = 0x141FA41F0ULL;

// Verified component/entity vtables:
constexpr uintptr_t kVtClientTodGlobalTimeEntity  = 0x1415232B0ULL;
constexpr uintptr_t kVtClientTodEntity            = 0x1415231B0ULL;
constexpr uintptr_t kVtWeatherGlobalEntity        = 0x1415E5B60ULL;
constexpr uintptr_t kVtClientRaceVehicleEntity    = 0x14152E290ULL;
constexpr uintptr_t kVtClientAnimatedDriverComp   = 0x14154E3C0ULL;
constexpr uintptr_t kVtClientRaceLightComp        = 0x141541170ULL;
constexpr uintptr_t kVtClientAnimationComp        = 0x14154E620ULL;
constexpr uintptr_t kVtClientFxComp               = 0x14154E860ULL;
constexpr uintptr_t kVtClientAntAnimatableComp    = 0x1414362E0ULL; // MeshModel** vector at +0x528..+0x530, active flag +0x4F0
constexpr uintptr_t kVtClientStaticModelEntity    = 0x141429250ULL; // sizeof=0x180, visFlags +0x102 (bit 4 = hidden), MeshModel* +0xE0
constexpr uintptr_t kVtClientLadderEntity         = 0x1414294A0ULL; // Subclass of ClientStaticModelEntity (+0x102 bit 4)

// Callable native Frostbite helpers (100% verified in world_cam_re.md):
// CRITICAL ABI: EntityIterator::first takes (TypeInfo* rcx, EntityWorld* rdx)!
//   0x14021ACD0: movsxd rax, dword [rdx+0x28]; add rax, 6; add rax, rax; mov rax, [rcx+rax*8]; ret
constexpr uintptr_t kAddrEntityIteratorFirst      = 0x14021ACD0ULL; // void* (typeInfo, entityWorld)
constexpr uintptr_t kAddrVemSetDirty              = 0x1406D2DA0ULL; // leaf: vem+0x2750 = 1
constexpr uintptr_t kAddrTodGlobalPostQueryUpdate = 0x14077BD10ULL; // (updater, updateInfo*, query*)
constexpr uintptr_t kAddrTodFindKeyframeIndices   = 0x140778900ULL; // (todEnt*, float hours, uint32* outPrev, uint32* outNext)
constexpr uintptr_t kAddrTodLoadBundle            = 0x1407799C0ULL; // uint32_t (todEnt*, entry*)
constexpr uintptr_t kAddrTodUnloadBundle          = 0x14077D9C0ULL; // void (todEnt*, entry*)
constexpr uintptr_t kAddrTodCheckLoadedEntry      = 0x14077B7D0ULL; // void (todEnt*, entry*)
constexpr uintptr_t kAddrTodOnBundleLoaded        = 0x14077B570ULL; // void (todEnt*, entry*)
constexpr uintptr_t kAddrSyncTodGroupsAndWeather  = 0x14077E170ULL; // uint32_t (float todHours, uint32 stage)
constexpr uintptr_t kAddrWeatherQueryPostUpdate   = 0x140A54840ULL; // (updater, updateInfo*, query*)
constexpr uintptr_t kAddrClientFxUpdateWeather    = 0x140872A50ULL; // void (ClientFxComponent*)
constexpr uintptr_t kAddrCacheDataCallListeners   = 0x140150CB0ULL; // (cacheData*, bool firstWrite)
constexpr uintptr_t kAddrSpatialEntitySetRender   = 0x14024DD00ULL; // void (SpatialEntity*, bool renderable) -> SpatialEntity::updateFlags (0x14024CB50)
constexpr uintptr_t kAddrAntAnimSetActive         = 0x1402CA9D0ULL; // void (ClientAntAnimatableComponent*, bool active)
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

// Inline hook targets (.pdata + 16-byte unpacked prologues verified against NFS14.exe):
constexpr uintptr_t kAddrTodEntityUpdate          = 0x14077DCF0ULL;
constexpr uintptr_t kAddrTodEntityUpdateEnd       = 0x14077DD0AULL;
constexpr uint8_t   kPrologueTodEntityUpdate[16]  = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83,
    0xEC, 0x40, 0x80, 0x79, 0x6C, 0x00, 0x48, 0x8B
};

constexpr uintptr_t kAddrTodEntityBlendVE         = 0x140775F50ULL;
constexpr uintptr_t kAddrTodEntityBlendVEEnd      = 0x140775FADULL;
constexpr uint8_t   kPrologueTodEntityBlendVE[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x4C, 0x8B,
    0x89, 0xB8, 0x00, 0x00, 0x00, 0x8B, 0xC2, 0x4C
};

constexpr uintptr_t kAddrWeatherOnPropChanged     = 0x140A54B20ULL;
constexpr uintptr_t kAddrWeatherOnPropChangedEnd  = 0x140A54C74ULL;
constexpr uint8_t   kPrologueWeatherOnPropChanged[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x81,
    0xEC, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xDA
};

constexpr uintptr_t kAddrDriverPostPhysSync       = 0x14086CA90ULL;
constexpr uintptr_t kAddrDriverPostPhysSyncEnd    = 0x14086CB99ULL;
constexpr uint8_t   kPrologueDriverPostPhysSync[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x8B,
    0xD9, 0x48, 0x8B, 0x0D, 0xB8, 0x95, 0x49, 0x01
};

constexpr uintptr_t kAddrLightPostPhysSync        = 0x1408215D0ULL;
constexpr uintptr_t kAddrLightPostPhysSyncEnd     = 0x14082160DULL;
constexpr uint8_t   kPrologueLightPostPhysSync[16] = {
    0x40, 0x55, 0x53, 0x57, 0x48, 0x8D, 0x6C, 0x24,
    0x80, 0x48, 0x81, 0xEC, 0x80, 0x01, 0x00, 0x00
};

// Entity / component member offsets:
constexpr size_t kOffEntityComponentCollection = 0x038ULL;
constexpr size_t kOffTodGlobalCurrentTime      = 0x058ULL; // float (0..24)
constexpr size_t kOffTodGlobalOverrideActive   = 0x05CULL; // u8 (NEVER set to 1 — triggers buggy setOverrideTime!)

// ClientTimeOfDayEntity offsets (0x1415231B0, size 0xE0):
constexpr size_t kOffTodEntPendingLoad         = 0x04CULL; // u8
constexpr size_t kOffTodEntPendingUnload       = 0x054ULL; // u8
constexpr size_t kOffTodEntPriorityA           = 0x064ULL; // u32
constexpr size_t kOffTodEntEnabled             = 0x06CULL; // u8
constexpr size_t kOffTodEntCurrentTime         = 0x070ULL; // float
constexpr size_t kOffTodEntLastTime            = 0x074ULL; // float
constexpr size_t kOffTodEntOverrideFlag        = 0x078ULL; // u8
constexpr size_t kOffTodEntVisibility          = 0x07CULL; // float
constexpr size_t kOffTodEntPrevIdx             = 0x08CULL; // u32
constexpr size_t kOffTodEntNextIdx             = 0x090ULL; // u32
constexpr size_t kOffTodEntDirtyIndices        = 0x09DULL; // u8
constexpr size_t kOffTodEntEntriesBegin        = 0x0B8ULL; // entry* (stride 0x50)
constexpr size_t kOffTodEntEntriesEnd          = 0x0C0ULL; // entry*
constexpr size_t kOffTodEntOutputTimeProp      = 0x0D8ULL; // CacheData*
constexpr size_t kTodEntryStride               = 0x050ULL;
constexpr size_t kOffTodEntryBundlePtr         = 0x008ULL; // BlueprintBundle* (deref'd by onBundleLoaded 0x14077B57A!)
constexpr size_t kOffTodEntryEntityBus         = 0x010ULL; // non-null when bundle is resident in BBM
constexpr size_t kOffTodEntryState             = 0x020ULL; // u32: 0=unloaded, 1=loading, 2=loaded
constexpr size_t kOffTodEntryVeHandle          = 0x028ULL; // VisualEnvironment wrapper* ([+0x08]+0x80 = VE state)

// WeatherGlobalEntity offsets (0x1415E5B60, size 0x68):
constexpr size_t kOffWeatherRain               = 0x040ULL; // float
constexpr size_t kOffWeatherSnow               = 0x044ULL; // float
constexpr size_t kOffWeatherWetness            = 0x048ULL; // float
constexpr size_t kOffWeatherPropRain           = 0x050ULL; // CacheData*
constexpr size_t kOffWeatherPropSnow           = 0x058ULL; // CacheData*
constexpr size_t kOffWeatherPropWetness        = 0x060ULL; // CacheData*

// VisualEnvironmentManager::m_activeState (vem + 0x1150) & GPU Wetness / PlanarReflection offsets
// (100% verified in VisualEnvironmentManager::updateStates 0x1406F3F60, PlanarReflectionState::blend
//  0x141332DD0, WorldRenderer::setupViewShaderParams 0x1406F20C0..0x1406F2647, and renderPlanarReflection 0x1406DC5E0):
constexpr size_t   kOffVemActiveState               = 0x1150ULL; // VisualEnvironmentState inside VEM
constexpr size_t   kOffVeOutdoorSunColor            = 0x0000ULL; // Vec4 (OutdoorLightState::SunColor)
constexpr size_t   kOffVeOutdoorSkyColor            = 0x0010ULL; // Vec4 (OutdoorLightState::SkyColor)
constexpr size_t   kOffVeOutdoorGroundColor         = 0x0020ULL; // Vec4 (OutdoorLightState::GroundColor)
constexpr size_t   kOffVeShaderParams               = 0x09A0ULL; // ShaderParamsEntry[16], stride 0x30 (ends at 0xCA0)
constexpr size_t   kVeShaderParamStride             = 0x0030ULL; // +0x00 Vec4 Value, +0x18 const char* ParameterName
constexpr size_t   kOffVeShaderParamName            = 0x0018ULL; // const char* (hashed via djb2_ci @ 0x1405A9230)
constexpr size_t   kOffVeShaderParamCount           = 0x0EF8ULL; // uint32_t count (0..16)
constexpr uint32_t kMaxVeShaderParams               = 16U;
constexpr size_t   kOffVePlanarReflection           = 0x0CA0ULL; // PlanarReflectionState (0x58 bytes)
constexpr size_t   kOffPlanarKeyColor               = 0x0000ULL; // Vec4 KeyColorReflection
constexpr size_t   kOffPlanarSkyColor               = 0x0010ULL; // Vec4 SkyColorReflection
constexpr size_t   kOffPlanarGroundColor            = 0x0020ULL; // Vec4 GroundColorReflection
constexpr size_t   kOffPlanarVertDev                = 0x0044ULL; // float VerticalDeviation
constexpr size_t   kOffPlanarHorizDev               = 0x004CULL; // float HorizontalDeviation
constexpr size_t   kOffPlanarEnable                 = 0x0050ULL; // uint8 Enable
constexpr size_t   kOffPlanarTerrainEnable          = 0x0051ULL; // uint8 TerrainReflectionsEnable
constexpr size_t   kOffPlanarSkyEnable              = 0x0052ULL; // uint8 SkyRenderEnable
constexpr size_t   kOffPlanarOverrideOutdoorColors  = 0x0053ULL; // uint8 OverideOutdoorLightColors

// Driver / SpatialEntity visibility offsets (verified in world_cam_re.md §8):
constexpr size_t   kOffDriverWeakEntitySlot      = 0x238ULL; // WeakPtr<Entity> slot ptr (ClientAnimatedDriverComponent)
constexpr size_t   kOffEntityFlags               = 0x018ULL; // uint32 Entity::m_flags (bit 18 = 0x40000 SpatialEntity::Flag_Renderable)
constexpr uint32_t kEntityFlagRenderable         = 0x00040000U;
constexpr size_t   kOffStatModelVisFlags         = 0x102ULL; // uint8 ClientStaticModelEntity visibility flags (bit 4 = 0x10 m_hidden, checked @ 0x14026ECD6)
constexpr uint8_t  kStatModelFlagHidden          = 0x10U;
constexpr size_t   kOffAntAnimActiveFlag         = 0x4F0ULL; // uint8 ClientAntAnimatableComponent::m_active
constexpr size_t   kOffAntAnimMeshVecBegin       = 0x528ULL; // MeshModel** (ClientAntAnimatableComponent)
constexpr size_t   kOffAntAnimMeshVecEnd         = 0x530ULL; // MeshModel** (ClientAntAnimatableComponent)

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
    bool  valid = false;
    float currentTime = 12.0f;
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

struct HiddenDriverEntry {
    void*     driverEntity       = nullptr;
    uintptr_t entityVtable       = 0;
    void*     antAnimComp        = nullptr; // non-null only if ClientAntAnimatableComponent had non-empty MeshDatas
    uint8_t   setStatModelHidden = 0;       // 1 if we set bit 4 (0x10) of [driverEntity + 0x102]
    uint8_t   clearedRenderable  = 0;       // 1 if we called SpatialEntity::setRenderable(driverEntity, false)
    uint8_t   deactivatedAntAnim = 0;       // 1 if we called ClientAntAnimatableComponent::setActive(antAnimComp, false)
    uint8_t   isLocalPlayerCar   = 0;
};

static constexpr int       kMaxHiddenDrivers      = 64;
static constexpr size_t    kMaxTrackedTodEntities = 4;
static constexpr int       kMaxTodRestoreFrames   = 240;
static constexpr ULONGLONG kTodRestoreTimeoutMs   = 5000ULL;

struct TodRepairSlot {
    uintptr_t entityAddr = 0;
    uint64_t  triedMask  = 0;
};

struct TodRestoreSlot {
    uintptr_t entityAddr = 0;
    int       framesLeft = 0;
    bool      active     = false;
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::NoDestruct<SafetyHookInline> g_hookTodEntityUpdate{};
ru::NoDestruct<SafetyHookInline> g_hookTodEntityBlendVE{};
ru::NoDestruct<SafetyHookInline> g_hookWeatherOnPropChanged{};
ru::NoDestruct<SafetyHookInline> g_hookDriverPostPhysSync{};
ru::NoDestruct<SafetyHookInline> g_hookLightPostPhysSync{};

SRWLOCK g_worldLock = SRWLOCK_INIT;
std::atomic<bool> g_worldHooksInstalled{false};
std::atomic<bool> g_worldActive{false};
std::atomic<int>  g_worldActiveHookCalls{0};
std::atomic<bool> g_showDriverDesired{true};
std::atomic<bool> g_anyLightOverrideActive{false};
std::atomic<uintptr_t> g_stagedLightCompAddr{0};

// Atomic ToD / Weather hook control flags (lock-free read inside engine hooks):
std::atomic<bool>      g_todOverrideActive{false};
std::atomic<bool>      g_todRestoring{false};
std::atomic<float>     g_todTargetHours{12.0f};
std::atomic<ULONGLONG> g_todRestoreDeadlineMs{0};
SRWLOCK                g_todRepairLock = SRWLOCK_INIT;
TodRepairSlot          g_todRepairSlots[kMaxTrackedTodEntities]{};
size_t                 g_todRepairNextEvict = 0;
SRWLOCK                g_todRestoreLock = SRWLOCK_INIT;
TodRestoreSlot         g_todRestoreSlots[kMaxTrackedTodEntities]{};
std::atomic<bool>      g_weatherOverrideActive{false};
std::atomic<float>     g_weatherTargetRain{0.0f};
std::atomic<float>     g_weatherTargetWetness{0.0f};
std::atomic<int>       g_wetPlanarClearFrames{0};
std::atomic<float>     g_lastVanillaVeWetness{0.0f};
std::atomic<bool>  g_loggedDriverHideOnce{false};
std::atomic<bool>  g_loggedWeatherApplyOnce{false};
std::atomic<bool>  g_loggedWetVeApplyOnce{false};
std::atomic<bool>  g_loggedTodApplyOnce{false};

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
HiddenDriverEntry   g_hiddenDrivers[kMaxHiddenDrivers]{};
int                 g_hiddenDriverCount = 0;

using WorldHookCallGuard = ru::hooks::ScopedActiveCall<int>;

constexpr bool IsPlausiblePtr(uintptr_t addr) noexcept {
    return ru::seh::IsPlausibleUserPtr(addr);
}

float WrapTodHours(float hours) noexcept {
    if (!std::isfinite(hours)) {
        return 12.0f;
    }
    float wrapped = std::fmod(hours, 24.0f);
    if (wrapped < 0.0f) {
        wrapped += 24.0f;
    }
    // Keep strictly inside [0.0f, 24.0f) so wrap-around edge 24.0f doesn't fall out of bounds.
    if (wrapped >= 23.999f) {
        wrapped = 23.999f;
    }
    return wrapped;
}

bool VerifyFunctionPdataAndPrologue(
    uintptr_t fnStart,
    uintptr_t expectedMinEnd,
    const uint8_t expectedPrologue[16],
    const char* name) noexcept {
    return ru::hooks::VerifyFunctionPdataAndPrologue(fnStart, expectedMinEnd, expectedPrologue, 16, name, false);
}

// ============================================================================
// SEH-Guarded Leaf Engine Helpers (Trivially Destructible Locals Only)
// ============================================================================

using FnEntityIteratorFirst    = void*(__fastcall*)(const void* typeInfo, void* entityWorld);
using FnVemSetDirty            = void(__fastcall*)(void* vem);
using FnUpdaterPostQueryUpdate = void(__fastcall*)(void* updater, const fb::UpdateInfo* updateInfo, void* queryResult);
using FnTodFindKeyframes       = void(__fastcall*)(void* todEnt, float hours, uint32_t* outPrev, uint32_t* outNext);
using FnTodBlendVe             = void(__fastcall*)(void* todEnt, uint32_t prevIdx, uint32_t nextIdx);
using FnTodLoadBundle          = uint32_t(__fastcall*)(void* todEnt, void* entry);
using FnTodEntryVoid           = void(__fastcall*)(void* todEnt, void* entry);
using FnSyncTodGroupsWeather   = uint32_t(__fastcall*)(float todHours, uint32_t stage);
using FnClientFxUpdateWeather  = void(__fastcall*)(void* fxComp);
using FnCacheDataCallListeners = void(__fastcall*)(void* cacheData, bool firstWrite);
using FnSpatialEntitySetRender = void(__fastcall*)(void* spatialEntity, bool renderable);
using FnAntAnimSetActive       = void(__fastcall*)(void* antAnimComp, bool active);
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

void PublishFloatCacheData(void* cacheDataPtr, float val) noexcept {
    auto* cachePtr = static_cast<uintptr_t*>(cacheDataPtr);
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
        // Fallback: EntityIterator::first(TI::ClientTimeOfDayGlobalTimeEntity, clientEntityWorld).
        const uintptr_t world = *reinterpret_cast<const uintptr_t*>(kGlobalClientEntityWorldPtr);
        if (!IsPlausiblePtr(world)) {
            return nullptr;
        }
        auto iterFirst = reinterpret_cast<FnEntityIteratorFirst>(kAddrEntityIteratorFirst);
        void* node = iterFirst(
            reinterpret_cast<const void*>(kTiClientTodGlobalTimeEntity),
            reinterpret_cast<void*>(world));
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

uint8_t* FindFirstTodEntitySeh() noexcept {
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (IsPlausiblePtr(updater)) {
            const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) &&
                end > begin && (end - begin) <= 64) {
                const ptrdiff_t n = end - begin;
                for (ptrdiff_t i = 0; i < n; ++i) {
                    auto* inst = static_cast<uint8_t*>(begin[i]);
                    if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(inst)) &&
                        *reinterpret_cast<const uintptr_t*>(inst) == kVtClientTodEntity &&
                        inst[kOffTodEntEnabled] != 0) {
                        return inst;
                    }
                }
            }
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

int CollectWeatherGlobalEntitiesSeh(uint8_t* outList[16]) noexcept {
    int count = 0;
    __try {
        const uintptr_t world = *reinterpret_cast<const uintptr_t*>(kGlobalClientEntityWorldPtr);
        if (!IsPlausiblePtr(world)) {
            return 0;
        }
        auto iterFirst = reinterpret_cast<FnEntityIteratorFirst>(kAddrEntityIteratorFirst);
        // Verified ABI: RCX = TypeInfo*, RDX = EntityWorld*
        void* node = iterFirst(
            reinterpret_cast<const void*>(kTiWeatherGlobalEntity),
            reinterpret_cast<void*>(world));
        int safety = 0;
        while (IsPlausiblePtr(reinterpret_cast<uintptr_t>(node)) &&
               reinterpret_cast<uintptr_t>(node) > 0x30ULL &&
               count < 16 && safety < 64) {
            ++safety;
            void* nextNode = *reinterpret_cast<void* const*>(node);
            auto* entity = static_cast<uint8_t*>(node) - 0x30;
            if (*reinterpret_cast<const uintptr_t*>(entity) == kVtWeatherGlobalEntity) {
                outList[count++] = entity;
            }
            node = nextNode;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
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

int CollectRaceVehiclesSeh(void* outCars[64]) noexcept {
    int count = 0;
    __try {
        void* localCar = GetLocalPlayerVehicleSeh();
        if (localCar != nullptr) {
            outCars[count++] = localCar;
        }
        const uintptr_t gameWorld = *reinterpret_cast<const uintptr_t*>(kGlobalClientGameWorldPtr);
        if (!IsPlausiblePtr(gameWorld)) {
            return count;
        }
        auto iterFirst = reinterpret_cast<FnEntityIteratorFirst>(kAddrEntityIteratorFirst);
        // Verified @ 0x140756EED..0x140756F75: TI::ClientRaceVehicleEntity, *0x141CF8F08, node - 0x40.
        void* node = iterFirst(
            reinterpret_cast<const void*>(kTiClientRaceVehicleEntity),
            reinterpret_cast<void*>(gameWorld));
        int safety = 0;
        while (IsPlausiblePtr(reinterpret_cast<uintptr_t>(node)) &&
               reinterpret_cast<uintptr_t>(node) > 0x40ULL &&
               count < 64 && safety < 256) {
            ++safety;
            void* nextNode = *reinterpret_cast<void* const*>(node);
            auto* car = static_cast<uint8_t*>(node) - 0x40;
            if (*reinterpret_cast<const uintptr_t*>(car) == kVtClientRaceVehicleEntity &&
                car != localCar) {
                outCars[count++] = car;
            }
            node = nextNode;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}


// ============================================================================
// Time of Day SEH Helpers (NaN-Safe Blend + Zero-Flicker Keyframe Manager)
// ============================================================================

bool ReadTodHoursSeh(float* outTime) noexcept {
    if (outTime == nullptr) {
        return false;
    }
    __try {
        uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
        if (todGlobal != nullptr) {
            float t = 12.0f;
            std::memcpy(&t, todGlobal + kOffTodGlobalCurrentTime, sizeof(float));
            if (std::isfinite(t)) {
                *outTime = WrapTodHours(t);
                return true;
            }
        }
        uint8_t* todEnt = FindFirstTodEntitySeh();
        if (todEnt != nullptr) {
            float t = 12.0f;
            std::memcpy(&t, todEnt + kOffTodEntCurrentTime, sizeof(float));
            if (std::isfinite(t)) {
                *outTime = WrapTodHours(t);
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void WriteTodGlobalTimeOnlySeh(float hours) noexcept {
    __try {
        uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
        if (todGlobal == nullptr) {
            return;
        }
        std::memcpy(todGlobal + kOffTodGlobalCurrentTime, &hours, sizeof(float));
        // CRITICAL: ALWAYS keep m_overrideActive (+0x5C) == 0 so Frostbite's broken
        // ClientTimeOfDayEntity::setOverrideTime (0x14077D530) is NEVER invoked!
        todGlobal[kOffTodGlobalOverrideActive] = 0u;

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

bool FixOneTodVeEntryVisibility(uint8_t* begin, uint32_t idx, float entityVis, bool isPrev) noexcept {
    uint8_t* entry = begin + static_cast<size_t>(idx) * kTodEntryStride;
    auto* veWrapper = *reinterpret_cast<uint8_t* const*>(entry + kOffTodEntryVeHandle);
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(veWrapper))) {
        return false;
    }
    auto* veObj = *reinterpret_cast<uint8_t* const*>(veWrapper + 0x08);
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(veObj))) {
        return false;
    }
    uint8_t* veState = veObj + 0x80;
    float vis = 0.0f;
    std::memcpy(&vis, veState, sizeof(float));
    if (!std::isfinite(vis) || vis < 0.0f || vis > 1.0f) {
        // Continuous limit of 1 - (1 - entityVis) / (1 - nextVis):
        // when entityVis == 1.0f, prevVis -> 1.0f; when entityVis < 1.0f, prevVis -> 0.0f.
        const float fixedVis = isPrev
            ? ((entityVis >= 0.9999f) ? 1.0f : 0.0f)
            : (std::isfinite(vis) ? (std::clamp)(vis, 0.0f, 1.0f) : entityVis);
        std::memcpy(veState, &fixedVis, sizeof(float));
        return true;
    }
    return false;
}

// Fixes Frostbite's 0.0f / 0.0f = -NaN bug in ClientTimeOfDayEntity::blendVE (0x140775F50)
// when m_currentTime == nextEntry.ActivateTime and m_visibility == 1.0f!
void SanitizeTodBlendVeSeh(uint8_t* todEnt, uint32_t prevIdx, uint32_t nextIdx) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return;
    }
    __try {
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (prevIdx >= entryCount || nextIdx >= entryCount) {
            return;
        }

        float entityVis = 1.0f;
        std::memcpy(&entityVis, todEnt + kOffTodEntVisibility, sizeof(float));
        if (!std::isfinite(entityVis)) {
            entityVis = 1.0f;
        }
        entityVis = (std::clamp)(entityVis, 0.0f, 1.0f);

        const bool fixedPrev = FixOneTodVeEntryVisibility(begin, prevIdx, entityVis, true);
        const bool fixedNext = FixOneTodVeEntryVisibility(begin, nextIdx, entityVis, false);
        if (fixedPrev || fixedNext) {
            MarkVemDirtySeh();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void CallOriginalTodBlendVe(uint8_t* todEnt, uint32_t prevIdx, uint32_t nextIdx) noexcept {
    FnTodBlendVe fn = static_cast<bool>(*g_hookTodEntityBlendVE)
        ? g_hookTodEntityBlendVE->original<FnTodBlendVe>()
        : reinterpret_cast<FnTodBlendVe>(kAddrTodEntityBlendVE);
    if (fn != nullptr) {
        fn(todEnt, prevIdx, nextIdx);
    }
}

void DisableTodEntryVe(uint8_t* todEnt, uint8_t* entry) noexcept {
    auto* veWrapper = *reinterpret_cast<uint8_t* const*>(entry + kOffTodEntryVeHandle);
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(veWrapper))) {
        return;
    }
    auto* veObj = *reinterpret_cast<uint8_t* const*>(veWrapper + 0x08);
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(veObj))) {
        return;
    }
    uint8_t* veState = veObj + 0x80;
    const float zero = 0.0f;
    const uint32_t prioA = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntPriorityA);
    std::memcpy(veState + 0x00, &zero, sizeof(float));
    *reinterpret_cast<uint32_t*>(veState + 0x04) = prioA;
    veState[0x09] = 1u; // excluded
    std::memcpy(veState + 0x20, &zero, sizeof(float));
    MarkVemDirtySeh();
}

bool IsTodEntityAliveInUpdaterSeh(uintptr_t entityAddr) noexcept {
    if (!IsPlausiblePtr(entityAddr)) {
        return false;
    }
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (!IsPlausiblePtr(updater)) {
            return false;
        }
        const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 64) {
            return false;
        }
        for (auto* it = begin; it < end; ++it) {
            if (reinterpret_cast<uintptr_t>(*it) == entityAddr) {
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int CollectTodEntitiesSeh(uintptr_t outAddrs[kMaxTrackedTodEntities]) noexcept {
    int count = 0;
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (!IsPlausiblePtr(updater)) {
            return 0;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 64) {
            return 0;
        }
        for (auto* it = begin; it < end && count < static_cast<int>(kMaxTrackedTodEntities); ++it) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(*it);
            if (IsPlausiblePtr(addr)) {
                outAddrs[count++] = addr;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}


void ResetAllTodRepairMasks() noexcept {
    AcquireSRWLockExclusive(&g_todRepairLock);
    for (auto& slot : g_todRepairSlots) {
        slot = TodRepairSlot{};
    }
    g_todRepairNextEvict = 0;
    ReleaseSRWLockExclusive(&g_todRepairLock);
}

void TryRepairResidentTodEntry(uint8_t* todEnt, uint8_t* entry, size_t entryIdx) noexcept {
    if (entryIdx >= 64) {
        return;
    }
    const uintptr_t bundlePtr = *reinterpret_cast<const uintptr_t*>(entry + kOffTodEntryBundlePtr);
    const uintptr_t busPtr    = *reinterpret_cast<const uintptr_t*>(entry + kOffTodEntryEntityBus);
    void* ve = *reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle);
    // CRITICAL: onBundleLoaded (0x14077B570) unconditionally dereferences [entry+0x08]->+0x80!
    if (!IsPlausiblePtr(bundlePtr) || !IsPlausiblePtr(busPtr) || ve != nullptr) {
        return;
    }
    const uintptr_t entAddr = reinterpret_cast<uintptr_t>(todEnt);
    const uint64_t bit = 1ULL << entryIdx;
    bool alreadyTried = false;

    AcquireSRWLockExclusive(&g_todRepairLock);
    TodRepairSlot* targetSlot = nullptr;
    for (auto& sl : g_todRepairSlots) {
        if (sl.entityAddr == entAddr) {
            targetSlot = &sl;
            break;
        }
        if (sl.entityAddr == 0 && targetSlot == nullptr) {
            targetSlot = &sl;
        }
    }
    if (targetSlot == nullptr) {
        targetSlot = &g_todRepairSlots[g_todRepairNextEvict % kMaxTrackedTodEntities];
        ++g_todRepairNextEvict;
    }
    if (targetSlot->entityAddr != entAddr) {
        targetSlot->entityAddr = entAddr;
        targetSlot->triedMask  = 0ULL;
    }
    alreadyTried = (targetSlot->triedMask & bit) != 0ULL;
    targetSlot->triedMask |= bit;
    ReleaseSRWLockExclusive(&g_todRepairLock);

    if (alreadyTried) {
        // Already invoked onBundleLoaded once for this load cycle; never spin-call every frame
        // if createVEFromBundle (0x140777700) early-returned leaving ve == nullptr.
        return;
    }
    auto onBundleLoaded = reinterpret_cast<FnTodEntryVoid>(kAddrTodOnBundleLoaded);
    onBundleLoaded(todEnt, entry);
}

void ClearTodRepairBit(uint8_t* todEnt, size_t entryIdx) noexcept {
    if (entryIdx >= 64) {
        return;
    }
    const uintptr_t entAddr = reinterpret_cast<uintptr_t>(todEnt);
    const uint64_t clearMask = ~(1ULL << entryIdx);
    AcquireSRWLockExclusive(&g_todRepairLock);
    for (auto& sl : g_todRepairSlots) {
        if (sl.entityAddr == entAddr) {
            sl.triedMask &= clearMask;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_todRepairLock);
}

void EnsureTodEntryLoadingOrReady(uint8_t* todEnt, uint8_t* entry, size_t entryIdx) noexcept {
    auto checkLoadedEntry = reinterpret_cast<FnTodEntryVoid>(kAddrTodCheckLoadedEntry);
    auto loadBundle       = reinterpret_cast<FnTodLoadBundle>(kAddrTodLoadBundle);

    const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState);
    void* ve = *reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle);

    if (ve != nullptr && state == 2u) {
        return;
    }
    if (state == 1u) {
        checkLoadedEntry(todEnt, entry);
    }
    // CRITICAL FIX FOR FROSTBITE'S loadBundle BUG (0x140779A8A):
    // If a bundle is already resident in BlueprintBundleManager (bundle != nullptr && bus != nullptr)
    // but its VisualEnvironment entity was never created (ve == nullptr),
    // call ClientTimeOfDayEntity::onBundleLoaded (0x14077B570) at most once for this load cycle.
    TryRepairResidentTodEntry(todEnt, entry, entryIdx);
    if (*reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle) != nullptr) {
        return;
    }
    if (*reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState) == 0u) {
        ClearTodRepairBit(todEnt, entryIdx);
        (void)loadBundle(todEnt, entry);
        TryRepairResidentTodEntry(todEnt, entry, entryIdx);
    }
}

void CleanupStrayLoadingTodBundlesSeh(uint8_t* todEnt) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(todEnt) != kVtClientTodEntity) {
            return;
        }
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (entryCount < 2 || entryCount > 64) {
            return;
        }
        const uint32_t curPrev = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntPrevIdx);
        const uint32_t curNext = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntNextIdx);
        auto unloadBundle = reinterpret_cast<FnTodEntryVoid>(kAddrTodUnloadBundle);
        for (size_t i = 0; i < entryCount; ++i) {
            if (i == curPrev || i == curNext) {
                continue;
            }
            uint8_t* entry = begin + i * kTodEntryStride;
            const bool hasVe  = (*reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle) != nullptr);
            const bool hasBus = (*reinterpret_cast<void* const*>(entry + kOffTodEntryEntityBus) != nullptr);
            const uint32_t st = *reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState);
            if (hasVe) {
                DisableTodEntryVe(todEnt, entry);
            }
            if (hasVe || hasBus || st != 0u) {
                ClearTodRepairBit(todEnt, i);
                unloadBundle(todEnt, entry);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Cleanly scrubs or restores a ClientTimeOfDayEntity without ever invoking Frostbite's
// broken setOverrideTime (0x14077D530).
// Returns: -1 = disabled/invalid (ignored), 0 = still streaming target bundles, 1 = target active!
int RunCleanTodControllerSeh(uint8_t* todEnt, float targetHours) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return -1;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(todEnt) != kVtClientTodEntity) {
            return -1;
        }
        if (todEnt[kOffTodEntEnabled] == 0) {
            return -1;
        }
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return -1;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (entryCount < 2 || entryCount > 64) {
            return -1;
        }

        const float clampedTarget = WrapTodHours(targetHours);

        // 1. Poll any in-flight loading bundles and safely repair resident-but-missing-VE entries once.
        auto checkLoadedEntry = reinterpret_cast<FnTodEntryVoid>(kAddrTodCheckLoadedEntry);
        for (size_t i = 0; i < entryCount; ++i) {
            uint8_t* entry = begin + i * kTodEntryStride;
            if (*reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState) == 1u) {
                checkLoadedEntry(todEnt, entry);
            }
            TryRepairResidentTodEntry(todEnt, entry, i);
        }

        // 2. Find the exact bracketing keyframe indices for clampedTarget.
        uint32_t wantPrev = 0;
        uint32_t wantNext = 1;
        auto findKeyframes = reinterpret_cast<FnTodFindKeyframes>(kAddrTodFindKeyframeIndices);
        findKeyframes(todEnt, clampedTarget, &wantPrev, &wantNext);
        if (wantPrev >= entryCount || wantNext >= entryCount) {
            return -1;
        }

        // 3. Ensure both target keyframes are loaded (or loading).
        uint8_t* wantPrevEntry = begin + static_cast<size_t>(wantPrev) * kTodEntryStride;
        uint8_t* wantNextEntry = begin + static_cast<size_t>(wantNext) * kTodEntryStride;
        EnsureTodEntryLoadingOrReady(todEnt, wantPrevEntry, wantPrev);
        if (wantNext != wantPrev) {
            EnsureTodEntryLoadingOrReady(todEnt, wantNextEntry, wantNext);
        }

        const bool wantReady =
            (*reinterpret_cast<void* const*>(wantPrevEntry + kOffTodEntryVeHandle) != nullptr) &&
            (*reinterpret_cast<void* const*>(wantNextEntry + kOffTodEntryVeHandle) != nullptr);

        if (wantReady) {
            // 4a. Unload any OTHER keyframe bundles once the new pair is 100% ready (zero black frames!).
            auto unloadBundle = reinterpret_cast<FnTodEntryVoid>(kAddrTodUnloadBundle);
            for (size_t i = 0; i < entryCount; ++i) {
                if (i == wantPrev || i == wantNext) {
                    continue;
                }
                uint8_t* entry = begin + i * kTodEntryStride;
                const bool hasVe  = (*reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle) != nullptr);
                const bool hasBus = (*reinterpret_cast<void* const*>(entry + kOffTodEntryEntityBus) != nullptr);
                const uint32_t st = *reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState);
                if (hasVe) {
                    DisableTodEntryVe(todEnt, entry);
                }
                if (hasVe || hasBus || st != 0u) {
                    ClearTodRepairBit(todEnt, i);
                    unloadBundle(todEnt, entry);
                }
            }

            // 4b. Commit clean indices & time and publish schematic output.
            *reinterpret_cast<uint32_t*>(todEnt + kOffTodEntPrevIdx) = wantPrev;
            *reinterpret_cast<uint32_t*>(todEnt + kOffTodEntNextIdx) = wantNext;
            std::memcpy(todEnt + kOffTodEntCurrentTime, &clampedTarget, sizeof(float));
            std::memcpy(todEnt + kOffTodEntLastTime,    &clampedTarget, sizeof(float));
            todEnt[kOffTodEntPendingLoad]   = 0u;
            todEnt[kOffTodEntPendingUnload] = 0u;
            todEnt[kOffTodEntOverrideFlag]  = 0u;
            todEnt[kOffTodEntDirtyIndices]  = 0u;

            void* outProp = *reinterpret_cast<void* const*>(todEnt + kOffTodEntOutputTimeProp);
            if (outProp != nullptr) {
                PublishFloatCacheData(outProp, clampedTarget);
            }

            // Sync ClientTimeOfDayGlobalTimeEntity time while keeping m_overrideActive == 0.
            uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
            if (todGlobal != nullptr) {
                std::memcpy(todGlobal + kOffTodGlobalCurrentTime, &clampedTarget, sizeof(float));
                todGlobal[kOffTodGlobalOverrideActive] = 0u;
            }

            // Call original blendVE + our NaN sanitizer.
            CallOriginalTodBlendVe(todEnt, wantPrev, wantNext);
            SanitizeTodBlendVeSeh(todEnt, wantPrev, wantNext);
            return 1;
        }

        // 4c. Target bundles are still streaming asynchronously from disk:
        // KEEP the currently active loaded pair visible so there is ZERO pitch-black frame!
        const uint32_t curPrev = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntPrevIdx);
        const uint32_t curNext = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntNextIdx);
        if (curPrev < entryCount && curNext < entryCount) {
            uint8_t* curPrevEntry = begin + static_cast<size_t>(curPrev) * kTodEntryStride;
            uint8_t* curNextEntry = begin + static_cast<size_t>(curNext) * kTodEntryStride;
            if (*reinterpret_cast<void* const*>(curPrevEntry + kOffTodEntryVeHandle) != nullptr &&
                *reinterpret_cast<void* const*>(curNextEntry + kOffTodEntryVeHandle) != nullptr) {
                CallOriginalTodBlendVe(todEnt, curPrev, curNext);
                SanitizeTodBlendVeSeh(todEnt, curPrev, curNext);
            }
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// ============================================================================
// Weather & Wet Roads SEH Helpers
// ============================================================================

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

int WriteAndPumpAllWeatherSeh(float rain, float snow, float wetness, float currentTodHours) noexcept {
    uint8_t* list[16]{};
    const int count = CollectWeatherGlobalEntitiesSeh(list);
    if (count <= 0) {
        return 0;
    }
    __try {
        for (int i = 0; i < count; ++i) {
            uint8_t* weatherEnt = list[i];
            std::memcpy(weatherEnt + kOffWeatherRain,    &rain,    sizeof(float));
            std::memcpy(weatherEnt + kOffWeatherSnow,    &snow,    sizeof(float));
            std::memcpy(weatherEnt + kOffWeatherWetness, &wetness, sizeof(float));

            PublishFloatCacheData(*reinterpret_cast<void* const*>(weatherEnt + kOffWeatherPropRain),    rain);
            PublishFloatCacheData(*reinterpret_cast<void* const*>(weatherEnt + kOffWeatherPropSnow),    snow);
            PublishFloatCacheData(*reinterpret_cast<void* const*>(weatherEnt + kOffWeatherPropWetness), wetness);
        }

        // 1. Pump WeatherQueryEntityUpdater (Pass 0) so WeatherQueryEntity schematic outputs refresh immediately while paused.
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalWeatherQueryUpdater);
        if (IsPlausiblePtr(updater)) {
            fb::UpdateInfo ui{};
            ui.deltaTime = 0.0f;
            ui.interpolationFactor = 1.0f;
            auto pump = reinterpret_cast<FnUpdaterPostQueryUpdate>(kAddrWeatherQueryPostUpdate);
            pump(reinterpret_cast<void*>(updater), &ui, nullptr);
        }

        // 2. Immediately run Stage 3 of syncTimeOfDayGroupsAndWeather (0x14077E170) to start/stop
        //    TimeAndWeatherControllable EffectEntity emitters (rain/snow effects) on this very frame!
        auto syncWeatherFx = reinterpret_cast<FnSyncTodGroupsWeather>(kAddrSyncTodGroupsAndWeather);
        (void)syncWeatherFx(WrapTodHours(currentTodHours), 3u);

        // 3. Refresh local player vehicle ClientFxComponent rain/snow parameters immediately while paused.
        void* car = GetLocalPlayerVehicleSeh();
        if (car != nullptr) {
            void* fxComp = FindComponentByVtableSeh(car, kVtClientFxComp);
            if (fxComp != nullptr) {
                auto updateCarWeatherFx = reinterpret_cast<FnClientFxUpdateWeather>(kAddrClientFxUpdateWeather);
                updateCarWeatherFx(fxComp);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}


// ============================================================================
// Live GPU Wetness & Planar Reflection Override (VisualEnvironmentState)
// ============================================================================

struct WetVeDiagStats {
    uint32_t shaderParamCountBefore = 0;
    uint32_t shaderParamCountAfter  = 0;
    uint32_t upsertedCount          = 0;
    uint8_t  planarEnableBefore     = 0;
    uint8_t  planarEnableAfter      = 0;
    uint8_t  planarSkyAfter         = 0;
    uint8_t  planarOverrideAfter    = 0;
    float    reflScale              = 0.0f;
    float    wetness                = 0.0f;
    float    carRainIntensity       = 0.0f;
};

bool AsciiEqualsIgnoreCase(const char* a, const char* b) noexcept {
    if (a == nullptr || b == nullptr) {
        return false;
    }
    for (size_t i = 0; i < 64; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb + ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
        if (ca == '\0') {
            return true;
        }
    }
    return false;
}

bool UpsertVeShaderParamUnchecked(uint8_t* veState, const char* paramName, float value) noexcept {
    uint32_t count = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
    if (count > kMaxVeShaderParams) {
        return false;
    }
    const float vec[4] = { value, value, value, value };
    uint8_t* base = veState + kOffVeShaderParams;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* entry = base + static_cast<size_t>(i) * kVeShaderParamStride;
        const char* existingName = *reinterpret_cast<const char* const*>(entry + kOffVeShaderParamName);
        if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(existingName)) &&
            AsciiEqualsIgnoreCase(existingName, paramName)) {
            std::memcpy(entry, vec, sizeof(vec));
            return true;
        }
    }
    if (count >= kMaxVeShaderParams) {
        return false;
    }
    uint8_t* dst = base + static_cast<size_t>(count) * kVeShaderParamStride;
    std::memset(dst, 0, kVeShaderParamStride);
    std::memcpy(dst, vec, sizeof(vec));
    *reinterpret_cast<const char**>(dst + kOffVeShaderParamName) = paramName;
    *reinterpret_cast<uint32_t*>(veState + kOffVeShaderParamCount) = count + 1U;
    return true;
}

float ReadVanillaVeWetnessUnchecked(const uint8_t* veState) noexcept {
    const uint32_t count = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
    if (count > kMaxVeShaderParams) {
        return 0.0f;
    }
    float bestWet = 0.0f;
    const uint8_t* base = veState + kOffVeShaderParams;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = base + static_cast<size_t>(i) * kVeShaderParamStride;
        const char* name = *reinterpret_cast<const char* const*>(entry + kOffVeShaderParamName);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(name))) {
            continue;
        }
        if (AsciiEqualsIgnoreCase(name, "WetCarAmount") ||
            AsciiEqualsIgnoreCase(name, "WetTerrainAmount") ||
            AsciiEqualsIgnoreCase(name, "Wetness")) {
            float v = 0.0f;
            std::memcpy(&v, entry, sizeof(float));
            if (std::isfinite(v) && v > bestWet) {
                bestWet = v;
            }
        }
    }
    return (std::clamp)(bestWet, 0.0f, 1.0f);
}

// SEH leaf helper called immediately after VisualEnvironmentManager::updateStates (0x1406F3F60).
// Injects live GPU ShaderParams ("Wetness", "RaindropMask", "WetCarAmount", "rainIntensity",
// "WetTerrainAmount") into VisualEnvironmentState::m_shaderParams (+0x9A0/+0xEF8) and modulates
// VisualEnvironmentState::m_planarReflection (+0xCA0) before WorldRenderer copies VEState into RenderView.
bool ApplyWetnessToVeStateSeh(
    uint8_t* vem,
    bool overrideActive,
    float targetWetness,
    float targetRain,
    int* ioClearFrames,
    float* outVanillaWetness,
    WetVeDiagStats* outDiag) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(vem))) {
        return false;
    }
    __try {
        uint8_t* veState = vem + kOffVemActiveState;
        const uint32_t countBefore = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
        if (countBefore > kMaxVeShaderParams) {
            return false;
        }

        if (!overrideActive) {
            if (outVanillaWetness != nullptr) {
                *outVanillaWetness = ReadVanillaVeWetnessUnchecked(veState);
            }
            return false;
        }

        const float w = (std::clamp)(std::isfinite(targetWetness) ? targetWetness : 0.0f, 0.0f, 1.0f);
        const float r = (std::clamp)(std::isfinite(targetRain) ? targetRain : 0.0f, 0.0f, 1.0f);
        // Car paint/glass shaders compute (external_WetCarAmount.x * external_rainIntensity).
        // Road seam/slick/puddle decals read external_Wetness / external_wetness (same djb2_ci hash 0x73E3F188)
        // and external_RaindropMask (0xF9053B0C).
        const float carRainInt   = (w > 0.001f) ? (std::max)(r, w) : 0.0f;
        const float raindropMask = (w > 0.001f) ? (std::max)(r, w * 0.65f) : 0.0f;

        // Static string literals reside in our DLL's read-only .rdata and are hashed (not freed/retained)
        // by WorldRenderer::setupViewShaderParams (0x1406F258A -> 0x1405A9230).
        static constexpr const char kParamWetness[]          = "Wetness";
        static constexpr const char kParamRaindropMask[]     = "RaindropMask";
        static constexpr const char kParamWetCarAmount[]     = "WetCarAmount";
        static constexpr const char kParamRainIntensity[]    = "rainIntensity";
        static constexpr const char kParamWetTerrainAmount[] = "WetTerrainAmount";

        uint32_t upserted = 0;
        if (UpsertVeShaderParamUnchecked(veState, kParamWetness, w))                 ++upserted;
        if (UpsertVeShaderParamUnchecked(veState, kParamRaindropMask, raindropMask)) ++upserted;
        if (UpsertVeShaderParamUnchecked(veState, kParamWetCarAmount, w))            ++upserted;
        if (UpsertVeShaderParamUnchecked(veState, kParamRainIntensity, carRainInt))  ++upserted;
        if (UpsertVeShaderParamUnchecked(veState, kParamWetTerrainAmount, w))        ++upserted;

        // Modulate VisualEnvironmentState::m_planarReflection (+0xCA0) which drives
        // texture_planarReflectionNoBlur/VBlur/HBlur (t8/t9/t10) on all 2,392 wetroad_driveablesurface_* meshes.
        uint8_t* planar = veState + kOffVePlanarReflection;
        const uint8_t enableBefore = planar[kOffPlanarEnable];
        float reflScale = 0.0f;

        if (w <= 0.001f) {
            // Run 2 black-clear frames so WorldRenderer::renderPlanarReflection (0x1406DC619) clears
            // NoBlur/VBlur/HBlur to (0,0,0,0), then disable planar reflection pass cleanly.
            const float zeroVec[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            std::memcpy(planar + kOffPlanarKeyColor,    zeroVec, sizeof(zeroVec));
            std::memcpy(planar + kOffPlanarSkyColor,    zeroVec, sizeof(zeroVec));
            std::memcpy(planar + kOffPlanarGroundColor, zeroVec, sizeof(zeroVec));
            planar[kOffPlanarTerrainEnable]         = 0U;
            planar[kOffPlanarSkyEnable]             = 0U;
            planar[kOffPlanarOverrideOutdoorColors] = 1U;
            if (ioClearFrames != nullptr && *ioClearFrames > 0) {
                --(*ioClearFrames);
                planar[kOffPlanarEnable] = 1U;
            } else {
                planar[kOffPlanarEnable] = 0U;
            }
        } else {
            // Compute base reflection colors using the exact same fallback as WorldRenderer (0x1406CFC43..0x1406CFC87):
            // if vanilla OverideOutdoorLightColors is set, use PlanarReflection colors; otherwise OutdoorLight colors.
            const uint8_t* colorSrc = (planar[kOffPlanarOverrideOutdoorColors] != 0U)
                ? planar
                : veState;
            float keyCol[4]{}, skyCol[4]{}, gndCol[4]{};
            std::memcpy(keyCol, colorSrc + kOffVeOutdoorSunColor,    sizeof(keyCol));
            std::memcpy(skyCol, colorSrc + kOffVeOutdoorSkyColor,    sizeof(skyCol));
            std::memcpy(gndCol, colorSrc + kOffVeOutdoorGroundColor, sizeof(gndCol));

            // Smooth non-linear ramp from subtle damp reflection to rich 1.25x mirror puddles at 100%.
            reflScale = w * (0.35f + 0.90f * w);
            for (int c = 0; c < 3; ++c) {
                keyCol[c] = std::isfinite(keyCol[c]) ? (keyCol[c] * reflScale) : 0.0f;
                skyCol[c] = std::isfinite(skyCol[c]) ? (skyCol[c] * reflScale) : 0.0f;
                gndCol[c] = std::isfinite(gndCol[c]) ? (gndCol[c] * reflScale) : 0.0f;
            }
            std::memcpy(planar + kOffPlanarKeyColor,    keyCol, sizeof(keyCol));
            std::memcpy(planar + kOffPlanarSkyColor,    skyCol, sizeof(skyCol));
            std::memcpy(planar + kOffPlanarGroundColor, gndCol, sizeof(gndCol));

            // Slightly softer reflection blur when damp, crisper mirror reflection at full wetness.
            float vDev = 0.0f, hDev = 0.0f;
            std::memcpy(&vDev, planar + kOffPlanarVertDev,  sizeof(float));
            std::memcpy(&hDev, planar + kOffPlanarHorizDev, sizeof(float));
            const float blurMult = 1.50f - 0.65f * w; // 1.50 (damp) -> 0.85 (mirror wet)
            if (std::isfinite(vDev) && vDev > 0.0f) {
                vDev = (std::clamp)(vDev * blurMult, 0.25f, 32.0f);
                std::memcpy(planar + kOffPlanarVertDev, &vDev, sizeof(float));
            }
            if (std::isfinite(hDev) && hDev > 0.0f) {
                hDev = (std::clamp)(hDev * blurMult, 0.25f, 32.0f);
                std::memcpy(planar + kOffPlanarHorizDev, &hDev, sizeof(float));
            }

            planar[kOffPlanarEnable]                = 1U;
            planar[kOffPlanarTerrainEnable]         = 1U;
            planar[kOffPlanarSkyEnable]             = (w >= 0.15f) ? 1U : 0U;
            planar[kOffPlanarOverrideOutdoorColors] = 1U;
        }

        if (outDiag != nullptr) {
            outDiag->shaderParamCountBefore = countBefore;
            outDiag->shaderParamCountAfter  = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
            outDiag->upsertedCount          = upserted;
            outDiag->planarEnableBefore     = enableBefore;
            outDiag->planarEnableAfter      = planar[kOffPlanarEnable];
            outDiag->planarSkyAfter         = planar[kOffPlanarSkyEnable];
            outDiag->planarOverrideAfter    = planar[kOffPlanarOverrideOutdoorColors];
            outDiag->reflScale              = reflScale;
            outDiag->wetness                = w;
            outDiag->carRainIntensity       = carRainInt;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ============================================================================
// Driver Visibility SEH Helpers (ClientStaticModelEntity::m_hidden + SpatialEntity::setRenderable)
// ============================================================================

struct DriverScanStats {
    int       vehicleCount        = 0;
    int       driverCompCount     = 0;
    int       driverEntityCount   = 0;
    int       localDriverFound    = 0;
    int       localDriverHidden   = 0;
    int       newlyHiddenCount    = 0;
    uintptr_t firstDriverVt       = 0;
    uint8_t   firstVisFlagsBefore = 0;
    uint8_t   firstVisFlagsAfter  = 0;
    uint32_t  firstEntFlagsBefore = 0;
    uint32_t  firstEntFlagsAfter  = 0;
};

int CollectDriverEntitiesFromAllCarsSeh(
    void* outDrivers[32],
    uint8_t outIsLocal[32],
    int* outVehicleCount,
    int* outDriverCompCount,
    int* outLocalDriverFound) noexcept {
    void* localCar = GetLocalPlayerVehicleSeh();
    void* cars[64]{};
    const int carCount = CollectRaceVehiclesSeh(cars);
    if (outVehicleCount) {
        *outVehicleCount = carCount;
    }
    int driverCompCount = 0;
    int driverCount = 0;
    int localFound = 0;

    __try {
        for (int ci = 0; ci < carCount && driverCount < 32; ++ci) {
            auto* car = static_cast<uint8_t*>(cars[ci]);
            if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(car))) {
                continue;
            }
            const bool isLocal = (localCar != nullptr && cars[ci] == localCar);
            auto* col = *reinterpret_cast<uint8_t* const*>(car + kOffEntityComponentCollection);
            if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(col))) {
                continue;
            }
            const uint8_t compCount = col[0x08];
            for (uint8_t i = 0; i < compCount && driverCount < 32; ++i) {
                void* comp = *reinterpret_cast<void* const*>(col + 0x10 + static_cast<size_t>(i) * 0x10 + 0x08);
                if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(comp))) {
                    continue;
                }
                if (*reinterpret_cast<const uintptr_t*>(comp) != kVtClientAnimatedDriverComp) {
                    continue;
                }
                ++driverCompCount;
                const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(
                    static_cast<const uint8_t*>(comp) + kOffDriverWeakEntitySlot);
                if (!IsPlausiblePtr(weakSlot)) {
                    continue;
                }
                const uintptr_t weakToken = *reinterpret_cast<const uintptr_t*>(weakSlot);
                if (weakToken < 8ULL || !IsPlausiblePtr(weakToken - 8ULL)) {
                    continue;
                }
                void* driverEnt = reinterpret_cast<void*>(weakToken - 8ULL);
                if (isLocal) {
                    ++localFound;
                }
                bool duplicate = false;
                for (int d = 0; d < driverCount; ++d) {
                    if (outDrivers[d] == driverEnt) {
                        if (isLocal && outIsLocal != nullptr) {
                            outIsLocal[d] = 1u;
                        }
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    outDrivers[driverCount] = driverEnt;
                    if (outIsLocal != nullptr) {
                        outIsLocal[driverCount] = isLocal ? 1u : 0u;
                    }
                    ++driverCount;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (outDriverCompCount) {
        *outDriverCompCount = driverCompCount;
    }
    if (outLocalDriverFound) {
        *outLocalDriverFound = localFound;
    }
    return driverCount;
}

bool HideSingleDriverEntitySeh(
    uint8_t* driverEnt,
    bool isLocalCar,
    DriverScanStats* ioStats,
    HiddenDriverEntry* outEntry) noexcept {
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(driverEnt)) || outEntry == nullptr) {
        return false;
    }
    __try {
        const uintptr_t entVt = *reinterpret_cast<const uintptr_t*>(driverEnt);
        const bool isStaticModel = (entVt == kVtClientStaticModelEntity || entVt == kVtClientLadderEntity);
        const uint8_t beforeVis = isStaticModel ? driverEnt[kOffStatModelVisFlags] : 0u;
        const uint32_t beforeFlags = *reinterpret_cast<const uint32_t*>(driverEnt + kOffEntityFlags);

        HiddenDriverEntry entry{};
        entry.driverEntity     = driverEnt;
        entry.entityVtable     = entVt;
        entry.isLocalPlayerCar = isLocalCar ? 1u : 0u;

        // 1. Primary path for ClientStaticModelEntity (char_driver.ebx / char_driver_harness.ebx / char_cop.ebx):
        //    Set bit 4 (0x10 = m_hidden) of [driverEnt + 0x102]. Checked at 0x14026ECD6 inside
        //    ClientStaticModelEntity::isVisible (0x14026ECD0), called every render pass by
        //    StaticModelProxy::cullCallback (0x140299BA0 @ 0x140299D0F) for main, shadow, and reflection views!
        if (isStaticModel && (beforeVis & kStatModelFlagHidden) == 0u) {
            driverEnt[kOffStatModelVisFlags] = static_cast<uint8_t>(beforeVis | kStatModelFlagHidden);
            entry.setStatModelHidden = 1u;
        }

        // 2. Native Frostbite SpatialEntity::setRenderable(entity, false) (0x14024DD00 -> 0x14024CB50):
        //    Clears Entity::m_flags bit 18 (0x40000) and unregisters from EntityWorld's spatial render scene
        //    (covers ClientStaticModelEntity AND any non-StaticModelEntity driver such as DynamicModel/Banger).
        if ((beforeFlags & kEntityFlagRenderable) != 0u) {
            auto setRenderable = reinterpret_cast<FnSpatialEntitySetRender>(kAddrSpatialEntitySetRender);
            setRenderable(driverEnt, false);
            entry.clearedRenderable = 1u;
        }

        // 3. Defensive fallback for any driver blueprint whose ClientAntAnimatableComponent (0x1414362E0)
        //    directly owns non-empty MeshDatas (+0x528..+0x530). Standard char_driver has empty MeshDatas
        //    (skinned mesh is on ClientStaticModelEntity+0xE0) so we do NOT deactivate ANT animation there.
        auto* col = *reinterpret_cast<uint8_t* const*>(driverEnt + kOffEntityComponentCollection);
        if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(col))) {
            const uint8_t compCount = col[0x08];
            for (uint8_t i = 0; i < compCount; ++i) {
                void* comp = *reinterpret_cast<void* const*>(col + 0x10 + static_cast<size_t>(i) * 0x10 + 0x08);
                if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(comp)) ||
                    *reinterpret_cast<const uintptr_t*>(comp) != kVtClientAntAnimatableComp) {
                    continue;
                }
                auto* compBytes = static_cast<uint8_t*>(comp);
                auto* vecBegin = *reinterpret_cast<void* const* const*>(compBytes + kOffAntAnimMeshVecBegin);
                auto* vecEnd   = *reinterpret_cast<void* const* const*>(compBytes + kOffAntAnimMeshVecEnd);
                if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(vecBegin)) &&
                    vecEnd > vecBegin && (vecEnd - vecBegin) <= 32 &&
                    compBytes[kOffAntAnimActiveFlag] != 0u) {
                    auto setActive = reinterpret_cast<FnAntAnimSetActive>(kAddrAntAnimSetActive);
                    setActive(comp, false);
                    entry.antAnimComp        = comp;
                    entry.deactivatedAntAnim = 1u;
                }
                break;
            }
        }

        const uint8_t afterVis = isStaticModel ? driverEnt[kOffStatModelVisFlags] : 0u;
        const uint32_t afterFlags = *reinterpret_cast<const uint32_t*>(driverEnt + kOffEntityFlags);

        if (ioStats != nullptr && ioStats->firstDriverVt == 0) {
            ioStats->firstDriverVt       = entVt;
            ioStats->firstVisFlagsBefore = beforeVis;
            ioStats->firstVisFlagsAfter  = afterVis;
            ioStats->firstEntFlagsBefore = beforeFlags;
            ioStats->firstEntFlagsAfter  = afterFlags;
        }

        const bool changed = (entry.setStatModelHidden != 0u) ||
                             (entry.clearedRenderable != 0u) ||
                             (entry.deactivatedAntAnim != 0u);
        if (changed) {
            *outEntry = entry;
            if (isLocalCar && ioStats != nullptr) {
                ++ioStats->localDriverHidden;
            }
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int HideAllDriversSeh(
    HiddenDriverEntry outEntries[kMaxHiddenDrivers],
    DriverScanStats* outStats,
    int maxToHide) noexcept {
    void* drivers[32]{};
    uint8_t isLocal[32]{};
    DriverScanStats stats{};
    stats.driverEntityCount = CollectDriverEntitiesFromAllCarsSeh(
        drivers, isLocal, &stats.vehicleCount, &stats.driverCompCount, &stats.localDriverFound);

    const int limit = (std::min)(maxToHide, kMaxHiddenDrivers);
    int hiddenCount = 0;
    if (limit > 0) {
        for (int di = 0; di < stats.driverEntityCount && hiddenCount < limit; ++di) {
            HiddenDriverEntry entry{};
            if (HideSingleDriverEntitySeh(
                    static_cast<uint8_t*>(drivers[di]),
                    isLocal[di] != 0u,
                    &stats,
                    &entry)) {
                outEntries[hiddenCount++] = entry;
            }
        }
    }
    stats.newlyHiddenCount = hiddenCount;
    if (outStats != nullptr) {
        *outStats = stats;
    }
    return hiddenCount;
}

bool VerifyHiddenDriverStillAlive(
    const HiddenDriverEntry& entry,
    void* const liveDrivers[32],
    int liveDriverCount) noexcept {
    bool driverAlive = false;
    for (int d = 0; d < liveDriverCount; ++d) {
        if (liveDrivers[d] == entry.driverEntity) {
            driverAlive = true;
            break;
        }
    }
    if (!driverAlive || !IsPlausiblePtr(reinterpret_cast<uintptr_t>(entry.driverEntity))) {
        return false;
    }
    const uintptr_t entVt = *reinterpret_cast<const uintptr_t*>(entry.driverEntity);
    return entVt == entry.entityVtable;
}

bool RestoreSingleDriverSeh(
    const HiddenDriverEntry& e,
    void* const liveDrivers[32],
    int liveDriverCount) noexcept {
    __try {
        if (!VerifyHiddenDriverStillAlive(e, liveDrivers, liveDriverCount)) {
            return false;
        }
        auto* driverEnt = static_cast<uint8_t*>(e.driverEntity);
        bool restoredAny = false;

        if (e.setStatModelHidden != 0u &&
            (e.entityVtable == kVtClientStaticModelEntity || e.entityVtable == kVtClientLadderEntity)) {
            driverEnt[kOffStatModelVisFlags] = static_cast<uint8_t>(
                driverEnt[kOffStatModelVisFlags] & static_cast<uint8_t>(~kStatModelFlagHidden));
            restoredAny = true;
        }

        if (e.clearedRenderable != 0u) {
            auto setRenderable = reinterpret_cast<FnSpatialEntitySetRender>(kAddrSpatialEntitySetRender);
            setRenderable(driverEnt, true);
            restoredAny = true;
        }

        if (e.deactivatedAntAnim != 0u && IsPlausiblePtr(reinterpret_cast<uintptr_t>(e.antAnimComp))) {
            auto* col = *reinterpret_cast<uint8_t* const*>(driverEnt + kOffEntityComponentCollection);
            if (IsPlausiblePtr(reinterpret_cast<uintptr_t>(col))) {
                const uint8_t compCount = col[0x08];
                for (uint8_t i = 0; i < compCount; ++i) {
                    void* comp = *reinterpret_cast<void* const*>(col + 0x10 + static_cast<size_t>(i) * 0x10 + 0x08);
                    if (comp == e.antAnimComp &&
                        *reinterpret_cast<const uintptr_t*>(comp) == kVtClientAntAnimatableComp) {
                        auto setActive = reinterpret_cast<FnAntAnimSetActive>(kAddrAntAnimSetActive);
                        setActive(comp, true);
                        restoredAny = true;
                        break;
                    }
                }
            }
        }
        return restoredAny;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int PruneStaleHiddenDriversSeh(
    HiddenDriverEntry entries[kMaxHiddenDrivers],
    int count,
    void* const liveDrivers[32],
    int liveDriverCount) noexcept {
    int kept = 0;
    __try {
        for (int i = 0; i < count && i < kMaxHiddenDrivers; ++i) {
            if (VerifyHiddenDriverStillAlive(entries[i], liveDrivers, liveDriverCount)) {
                if (kept != i) {
                    entries[kept] = entries[i];
                }
                ++kept;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return kept;
    }
    return kept;
}

int RestoreAllDriversSeh(
    const HiddenDriverEntry entries[kMaxHiddenDrivers],
    int count,
    int* outLiveDriverCount) noexcept {
    if (outLiveDriverCount != nullptr) {
        *outLiveDriverCount = 0;
    }
    if (count <= 0) {
        return 0;
    }
    void* liveDrivers[32]{};
    const int liveDriverCount = CollectDriverEntitiesFromAllCarsSeh(
        liveDrivers, nullptr, nullptr, nullptr, nullptr);
    if (outLiveDriverCount != nullptr) {
        *outLiveDriverCount = liveDriverCount;
    }
    if (liveDriverCount <= 0) {
        return 0;
    }

    int restored = 0;
    for (int idx = 0; idx < count; ++idx) {
        if (RestoreSingleDriverSeh(entries[idx], liveDrivers, liveDriverCount)) {
            ++restored;
        }
    }
    return restored;
}

// ============================================================================
// Vehicle Lights & Sirens SEH Helpers
// ============================================================================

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

            if (st->hazardsMode == 1) {
                wantHazards = true;
                blinkers[0] = 1.0f; blinkers[1] = 1.0f; blinkers[2] = 1.0f; blinkers[3] = 1.0f;
            } else if (st->hazardsMode == 2) {
                wantHazards = false;
                blinkers[0] = 0.0f; blinkers[1] = 0.0f; blinkers[2] = 0.0f; blinkers[3] = 0.0f;
            }
            // hazardsMode == 0 (Auto): preserves live vehicle snap->flagHazardsA/B & snap->carLightsBlinkers untouched.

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
            lc[kOffLightFlagHazardsA] = snap->flagHazardsA;
            lc[kOffLightFlagHazardsB] = snap->flagHazardsB;
            lc[kOffLightFlagReverse]  = snap->flagReverse;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ============================================================================
// Active Aero SEH Helpers
// ============================================================================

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

void BeginTodRestore(float origHours) noexcept {
    const float wrapped = WrapTodHours(origHours);
    uintptr_t entAddrs[kMaxTrackedTodEntities]{};
    const int count = CollectTodEntitiesSeh(entAddrs);

    g_todTargetHours.store(wrapped, std::memory_order_release);
    AcquireSRWLockExclusive(&g_todRestoreLock);
    for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
        if (static_cast<int>(i) < count) {
            g_todRestoreSlots[i].entityAddr = entAddrs[i];
            g_todRestoreSlots[i].framesLeft = kMaxTodRestoreFrames;
            g_todRestoreSlots[i].active     = true;
        } else {
            g_todRestoreSlots[i] = TodRestoreSlot{};
        }
    }
    ReleaseSRWLockExclusive(&g_todRestoreLock);

    g_todRestoreDeadlineMs.store(GetTickCount64() + kTodRestoreTimeoutMs, std::memory_order_release);
    ResetAllTodRepairMasks();
    g_todOverrideActive.store(false, std::memory_order_release);
    g_todRestoring.store(count > 0, std::memory_order_release);
    WriteTodGlobalTimeOnlySeh(wrapped);
}

void CancelTodRestore() noexcept {
    g_todRestoring.store(false, std::memory_order_release);
    AcquireSRWLockExclusive(&g_todRestoreLock);
    for (auto& sl : g_todRestoreSlots) {
        sl = TodRestoreSlot{};
    }
    ReleaseSRWLockExclusive(&g_todRestoreLock);
    g_todRestoreDeadlineMs.store(0ULL, std::memory_order_release);
}

// ============================================================================
// Detours
// ============================================================================

void __fastcall Hook_TodEntity_Update(void* self, const fb::UpdateInfo* updateInfo) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    const bool overrideOn = g_todOverrideActive.load(std::memory_order_acquire);
    if (overrideOn) {
        const float target = g_todTargetHours.load(std::memory_order_acquire);
        const int res = RunCleanTodControllerSeh(static_cast<uint8_t*>(self), target);
        if (res >= 0) {
            return;
        }
        g_hookTodEntityUpdate->fastcall<void>(self, updateInfo);
        return;
    }

    if (g_todRestoring.load(std::memory_order_acquire)) {
        const uintptr_t selfAddr   = reinterpret_cast<uintptr_t>(self);
        const ULONGLONG deadlineMs = g_todRestoreDeadlineMs.load(std::memory_order_acquire);
        const bool timedOut        = (deadlineMs != 0ULL && GetTickCount64() >= deadlineMs);

        if (timedOut) {
            bool wasTracked = false;
            AcquireSRWLockShared(&g_todRestoreLock);
            for (const auto& sl : g_todRestoreSlots) {
                if (sl.active && sl.entityAddr == selfAddr) {
                    wasTracked = true;
                    break;
                }
            }
            ReleaseSRWLockShared(&g_todRestoreLock);
            if (wasTracked) {
                CleanupStrayLoadingTodBundlesSeh(static_cast<uint8_t*>(self));
            }
            CancelTodRestore();
            g_hookTodEntityUpdate->fastcall<void>(self, updateInfo);
            return;
        }

        // Snapshot tracked slot states so updater-liveness checks run outside g_todRestoreLock.
        uintptr_t trackedAddrs[kMaxTrackedTodEntities]{};
        bool      trackedActive[kMaxTrackedTodEntities]{};
        AcquireSRWLockShared(&g_todRestoreLock);
        for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
            trackedAddrs[i]  = g_todRestoreSlots[i].entityAddr;
            trackedActive[i] = g_todRestoreSlots[i].active;
        }
        ReleaseSRWLockShared(&g_todRestoreLock);

        bool deadFound = false;
        for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
            if (trackedActive[i] && trackedAddrs[i] != 0ULL && !IsTodEntityAliveInUpdaterSeh(trackedAddrs[i])) {
                trackedActive[i] = false;
                deadFound = true;
            }
        }
        bool selfTracked = false;
        bool anyStillActive = false;
        if (deadFound) {
            AcquireSRWLockExclusive(&g_todRestoreLock);
            for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
                if (!trackedActive[i] && g_todRestoreSlots[i].active &&
                    g_todRestoreSlots[i].entityAddr == trackedAddrs[i]) {
                    g_todRestoreSlots[i].active = false;
                }
                if (g_todRestoreSlots[i].active) {
                    anyStillActive = true;
                    if (g_todRestoreSlots[i].entityAddr == selfAddr) {
                        selfTracked = true;
                    }
                }
            }
            ReleaseSRWLockExclusive(&g_todRestoreLock);
            if (!anyStillActive) {
                CancelTodRestore();
            }
        } else {
            for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
                if (trackedActive[i]) {
                    anyStillActive = true;
                    if (trackedAddrs[i] == selfAddr) {
                        selfTracked = true;
                    }
                }
            }
        }

        if (!selfTracked) {
            // Different (e.g. secondary/disabled or newly loaded level) ToD entity: never hijack it!
            g_hookTodEntityUpdate->fastcall<void>(self, updateInfo);
            return;
        }

        const float target = g_todTargetHours.load(std::memory_order_acquire);
        const int res = RunCleanTodControllerSeh(static_cast<uint8_t*>(self), target);
        auto finishSelfSlot = [&](bool clearDeadAll) {
            bool anyLeft = false;
            AcquireSRWLockExclusive(&g_todRestoreLock);
            for (auto& sl : g_todRestoreSlots) {
                if (sl.active && sl.entityAddr == selfAddr) {
                    sl.active = false;
                } else if (sl.active && !clearDeadAll) {
                    anyLeft = true;
                }
            }
            ReleaseSRWLockExclusive(&g_todRestoreLock);
            if (!anyLeft) {
                g_todRestoring.store(false, std::memory_order_release);
                g_todRestoreDeadlineMs.store(0ULL, std::memory_order_release);
            }
        };

        if (res == 1) {
            finishSelfSlot(false);
            return;
        }
        if (res < 0) {
            // Disabled, entryCount < 2, or SEH fault: deactivate this slot and fall through cleanly.
            finishSelfSlot(false);
            g_hookTodEntityUpdate->fastcall<void>(self, updateInfo);
            return;
        }
        // res == 0 (still streaming target bundles): enforce per-slot frame cap & cleanup stray loading entries.
        bool capReached = false;
        bool anyLeft = false;
        AcquireSRWLockExclusive(&g_todRestoreLock);
        for (auto& sl : g_todRestoreSlots) {
            if (sl.active && sl.entityAddr == selfAddr) {
                if (--sl.framesLeft <= 0) {
                    sl.active = false;
                    capReached = true;
                }
            }
            if (sl.active) {
                anyLeft = true;
            }
        }
        ReleaseSRWLockExclusive(&g_todRestoreLock);
        if (capReached) {
            CleanupStrayLoadingTodBundlesSeh(static_cast<uint8_t*>(self));
        }
        if (!anyLeft) {
            g_todRestoring.store(false, std::memory_order_release);
            g_todRestoreDeadlineMs.store(0ULL, std::memory_order_release);
        }
        return;
    }

    g_hookTodEntityUpdate->fastcall<void>(self, updateInfo);
}

void __fastcall Hook_TodEntity_BlendVE(void* self, uint32_t prevIdx, uint32_t nextIdx) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    g_hookTodEntityBlendVE->fastcall<void>(self, prevIdx, nextIdx);
    SanitizeTodBlendVeSeh(static_cast<uint8_t*>(self), prevIdx, nextIdx);
}

void __fastcall Hook_Weather_OnPropertyChanged(void* self, const void* propNotification) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    if (g_worldActive.load(std::memory_order_acquire) &&
        g_weatherOverrideActive.load(std::memory_order_acquire)) {
        // Suppress dynamic weather schematic overwrites while Photo Mode weather override is active.
        return;
    }
    g_hookWeatherOnPropChanged->fastcall<void>(self, propNotification);
}

void __fastcall Hook_Driver_OnPostPhysicsUpdateSync(
    void* self,
    const fb::UpdateInfo* updateInfo,
    void* player) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    if (g_worldActive.load(std::memory_order_acquire)) {
        if (!g_showDriverDesired.load(std::memory_order_acquire)) {
            // Suppress driver spawn/cull while user explicitly hid drivers.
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
    WorldHookCallGuard guard(g_worldActiveHookCalls);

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
    if (g_todRestoring.load(std::memory_order_acquire)) {
        outHours = WrapTodHours(g_todTargetHours.load(std::memory_order_acquire));
        return true;
    }
    return ReadTodHoursSeh(&outHours);
}

bool TryReadCurrentWeather(float& outRain, float& outSnow, float& outWetness) noexcept {
    uint8_t* list[16]{};
    const bool hasEntity = (CollectWeatherGlobalEntitiesSeh(list) > 0) &&
                           ReadWeatherSeh(list[0], &outRain, &outSnow, &outWetness);
    if (!hasEntity) {
        outRain = 0.0f;
        outSnow = 0.0f;
        outWetness = 0.0f;
    }
    // In vanilla NFS Rivals, WeatherGlobalEntity::m_wetness (+0x48) is often 0.0 even on wet
    // Forest/Mountain regions where VisualEnvironment ShaderParams (WetCarAmount/WetTerrainAmount) are 1.0.
    const float liveVeWet = g_lastVanillaVeWetness.load(std::memory_order_acquire);
    if (std::isfinite(liveVeWet) && liveVeWet > outWetness) {
        outWetness = (std::clamp)(liveVeWet, 0.0f, 1.0f);
    }
    return hasEntity || (liveVeWet > 0.0f);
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

    const bool okTodUpd = installOne(
        g_hookTodEntityUpdate, kAddrTodEntityUpdate, kAddrTodEntityUpdateEnd,
        kPrologueTodEntityUpdate, reinterpret_cast<void*>(&Hook_TodEntity_Update),
        "ClientTimeOfDayEntity::update");
    const bool okTodBlend = installOne(
        g_hookTodEntityBlendVE, kAddrTodEntityBlendVE, kAddrTodEntityBlendVEEnd,
        kPrologueTodEntityBlendVE, reinterpret_cast<void*>(&Hook_TodEntity_BlendVE),
        "ClientTimeOfDayEntity::blendVE");
    const bool okWeather = installOne(
        g_hookWeatherOnPropChanged, kAddrWeatherOnPropChanged, kAddrWeatherOnPropChangedEnd,
        kPrologueWeatherOnPropChanged, reinterpret_cast<void*>(&Hook_Weather_OnPropertyChanged),
        "WeatherGlobalEntity::onPropertyChanged");
    const bool okDriver = installOne(
        g_hookDriverPostPhysSync, kAddrDriverPostPhysSync, kAddrDriverPostPhysSyncEnd,
        kPrologueDriverPostPhysSync, reinterpret_cast<void*>(&Hook_Driver_OnPostPhysicsUpdateSync),
        "ClientAnimatedDriverComponent::onPostPhysicsUpdateSync");
    const bool okLight = installOne(
        g_hookLightPostPhysSync, kAddrLightPostPhysSync, kAddrLightPostPhysSyncEnd,
        kPrologueLightPostPhysSync, reinterpret_cast<void*>(&Hook_Light_OnPostPhysicsUpdateSync),
        "ClientRaceLightComponent::onPostPhysicsUpdateSync");

    g_worldHooksInstalled.store(true, std::memory_order_release);
    ru::log::Info("PhotoModeWorld: installed hooks (todUpd=%d todBlend=%d weather=%d driver=%d light=%d).",
                  okTodUpd ? 1 : 0, okTodBlend ? 1 : 0, okWeather ? 1 : 0,
                  okDriver ? 1 : 0, okLight ? 1 : 0);
}

void OnVemUpdateStatesPostHook(void* vem) noexcept {
    if (!g_worldHooksInstalled.load(std::memory_order_acquire) || vem == nullptr) {
        return;
    }
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    const bool overrideActive =
        g_worldActive.load(std::memory_order_acquire) &&
        g_weatherOverrideActive.load(std::memory_order_acquire);

    float vanillaWet = 0.0f;
    WetVeDiagStats diag{};
    int clearFrames = g_wetPlanarClearFrames.load(std::memory_order_acquire);
    const int clearFramesBefore = clearFrames;

    const bool applied = ApplyWetnessToVeStateSeh(
        static_cast<uint8_t*>(vem),
        overrideActive,
        g_weatherTargetWetness.load(std::memory_order_acquire),
        g_weatherTargetRain.load(std::memory_order_acquire),
        &clearFrames,
        &vanillaWet,
        &diag);

    if (!overrideActive) {
        g_lastVanillaVeWetness.store(vanillaWet, std::memory_order_release);
    } else if (applied) {
        if (clearFrames != clearFramesBefore) {
            g_wetPlanarClearFrames.store(clearFrames, std::memory_order_release);
        }
        if (!g_loggedWetVeApplyOnce.exchange(true, std::memory_order_acq_rel)) {
            ru::log::Info(
                "PhotoModeWorld: Live GPU Wetness active (VEM ShaderParams %u->%u [upserted=%u: Wetness/RaindropMask/WetCarAmount/rainIntensity/WetTerrainAmount], wet=%.2f, carRain=%.2f, planarEn=%u->%u, sky=%u, ovrCol=%u, reflScale=%.2f).",
                diag.shaderParamCountBefore,
                diag.shaderParamCountAfter,
                diag.upsertedCount,
                static_cast<double>(diag.wetness),
                static_cast<double>(diag.carRainIntensity),
                static_cast<unsigned>(diag.planarEnableBefore),
                static_cast<unsigned>(diag.planarEnableAfter),
                static_cast<unsigned>(diag.planarSkyAfter),
                static_cast<unsigned>(diag.planarOverrideAfter),
                static_cast<double>(diag.reflScale));
        }
    }
}

void ShutdownPhotoModeWorld() noexcept {
    if (g_worldActive.load(std::memory_order_acquire)) {
        OnPhotoModeExitWorld();
    }
    g_todOverrideActive.store(false, std::memory_order_release);
    CancelTodRestore();
    ResetAllTodRepairMasks();
    g_weatherOverrideActive.store(false, std::memory_order_release);
    g_wetPlanarClearFrames.store(0, std::memory_order_release);
    MarkVemDirtySeh();

    if (!g_worldHooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_hookLightPostPhysSync->reset();
    g_hookDriverPostPhysSync->reset();
    g_hookWeatherOnPropChanged->reset();
    g_hookTodEntityBlendVE->reset();
    g_hookTodEntityUpdate->reset();

    (void)ru::hooks::DrainActiveCalls(g_worldActiveHookCalls, 200);
}

void OnPhotoModeEnterWorld() noexcept {
    // If a previous exit's ToD bundle restore is still finishing within deadline on a live entity,
    // preserve its original pre-Photo-Mode hour.
    const ULONGLONG prevDeadline = g_todRestoreDeadlineMs.load(std::memory_order_acquire);
    const bool withinDeadline = (prevDeadline == 0ULL) || (GetTickCount64() < prevDeadline);
    bool wasRestoringTod = false;
    if (g_todRestoring.exchange(false, std::memory_order_acq_rel) && withinDeadline) {
        uintptr_t trackedAddrs[kMaxTrackedTodEntities]{};
        int trackedCount = 0;
        AcquireSRWLockShared(&g_todRestoreLock);
        for (const auto& sl : g_todRestoreSlots) {
            if (sl.active && sl.entityAddr != 0ULL) {
                trackedAddrs[trackedCount++] = sl.entityAddr;
            }
        }
        ReleaseSRWLockShared(&g_todRestoreLock);
        for (int i = 0; i < trackedCount; ++i) {
            if (IsTodEntityAliveInUpdaterSeh(trackedAddrs[i])) {
                wasRestoringTod = true;
                break;
            }
        }
    }
    const float restoreTodHour = g_todTargetHours.load(std::memory_order_acquire);
    CancelTodRestore();
    ResetAllTodRepairMasks();

    float liveTodHours = 12.0f;
    const bool hasTod = wasRestoringTod ? true : ReadTodHoursSeh(&liveTodHours);
    if (wasRestoringTod) {
        liveTodHours = WrapTodHours(restoreTodHour);
    }

    uint8_t* weatherList[16]{};
    const int weatherCount = CollectWeatherGlobalEntitiesSeh(weatherList);
    void* car = GetLocalPlayerVehicleSeh();

    AcquireSRWLockExclusive(&g_worldLock);
    g_todSnap = TodSnapshot{};
    if (hasTod) {
        g_todSnap.valid       = true;
        g_todSnap.currentTime = liveTodHours;
    }

    g_weatherSnap = WeatherSnapshot{};
    if (weatherCount > 0 &&
        ReadWeatherSeh(weatherList[0], &g_weatherSnap.rain, &g_weatherSnap.snow, &g_weatherSnap.wetness)) {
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
    g_todWasOverridden      = wasRestoringTod;
    g_weatherWasOverridden  = false;
    g_lightsWereOverridden  = false;
    g_aeroWasOverridden     = false;
    g_hiddenDriverCount     = 0;
    ReleaseSRWLockExclusive(&g_worldLock);

    g_todOverrideActive.store(false, std::memory_order_release);
    g_weatherOverrideActive.store(false, std::memory_order_release);
    g_wetPlanarClearFrames.store(0, std::memory_order_release);
    g_showDriverDesired.store(true, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_stagedLightCompAddr.store(g_lightSnap.valid ? g_lightSnap.lightCompAddr : 0ULL, std::memory_order_release);
    g_loggedDriverHideOnce.store(false, std::memory_order_release);
    g_loggedWeatherApplyOnce.store(false, std::memory_order_release);
    g_loggedWetVeApplyOnce.store(false, std::memory_order_release);
    g_loggedTodApplyOnce.store(false, std::memory_order_release);
    g_worldActive.store(true, std::memory_order_release);
}

void OnPhotoModeExitWorld() noexcept {
    g_worldActive.store(false, std::memory_order_release);
    g_showDriverDesired.store(true, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_stagedLightCompAddr.store(0ULL, std::memory_order_release);
    g_weatherOverrideActive.store(false, std::memory_order_release);
    g_wetPlanarClearFrames.store(0, std::memory_order_release);

    TodSnapshot     todCopy{};
    WeatherSnapshot weatherCopy{};
    LightSnapshot   lightCopy{};
    AeroSnapshot      aeroCopy{};
    HiddenDriverEntry hiddenCopy[kMaxHiddenDrivers]{};
    int               hiddenCount = 0;
    bool              restoreTod = false;
    bool              restoreWeather = false;
    bool              restoreLights = false;
    bool              restoreAero = false;

    const bool todRestoreInFlight = g_todRestoring.load(std::memory_order_acquire);

    AcquireSRWLockExclusive(&g_worldLock);
    todCopy        = g_todSnap;
    weatherCopy    = g_weatherSnap;
    lightCopy      = g_lightSnap;
    aeroCopy       = g_aeroSnap;
    restoreTod     = (g_todWasOverridden || todRestoreInFlight) && g_todSnap.valid;
    restoreWeather = g_weatherWasOverridden && g_weatherSnap.valid;
    restoreLights  = g_lightsWereOverridden && g_lightSnap.valid;
    restoreAero    = g_aeroWasOverridden && g_aeroSnap.valid;
    hiddenCount    = g_hiddenDriverCount;
    if (hiddenCount > 0) {
        std::memcpy(hiddenCopy, g_hiddenDrivers, static_cast<size_t>(hiddenCount) * sizeof(HiddenDriverEntry));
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
    g_hiddenDriverCount     = 0;
    ReleaseSRWLockExclusive(&g_worldLock);

    // 1. Always restore all hidden drivers on exit!
    if (hiddenCount > 0) {
        int liveDriverCount = 0;
        const int restored = RestoreAllDriversSeh(hiddenCopy, hiddenCount, &liveDriverCount);
        ru::log::Info("PhotoModeWorld: Drivers restored on exit (restored=%d/%d, liveDrivers=%d).",
                      restored, hiddenCount, liveDriverCount);
    }

    // 2. Restore Active Aero override & snapshotted wing state.
    void* car = GetLocalPlayerVehicleSeh();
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

    // 4. Restore Weather & Wetness (WeatherGlobalEntity + VEM ShaderParams/PlanarReflection).
    bool dirtyVem = false;
    const float restoreHour = todCopy.valid ? todCopy.currentTime : 12.0f;
    if (restoreWeather) {
        (void)WriteAndPumpAllWeatherSeh(weatherCopy.rain, weatherCopy.snow, weatherCopy.wetness, restoreHour);
        dirtyVem = true;
    } else if (g_loggedWetVeApplyOnce.load(std::memory_order_acquire)) {
        // Ensure VEM recomputes vanilla ShaderParams/PlanarReflection even if WeatherGlobalEntity snapshot was absent.
        dirtyVem = true;
    }

    // 5. Restore Time of Day cleanly via our zero-flicker keyframe controller!
    //    Hook_TodEntity_Update keeps running RunCleanTodControllerSeh until original
    //    (origPrev, origNext) VE bundles are loaded & active, then seamlessly hands back to vanilla.
    if (restoreTod) {
        BeginTodRestore(todCopy.currentTime);
        dirtyVem = true;
    } else {
        g_todOverrideActive.store(false, std::memory_order_release);
        CancelTodRestore();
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
    bool            weatherWasOverridden = false;
    bool            lightsWereOverridden = false;
    bool            aeroWasOverridden    = false;

    AcquireSRWLockShared(&g_worldLock);
    prev                 = g_lastAppliedState;
    hasPrev              = g_hasLastAppliedState;
    todSnap              = g_todSnap;
    weatherSnap          = g_weatherSnap;
    lightSnap            = g_lightSnap;
    aeroSnap             = g_aeroSnap;
    weatherWasOverridden = g_weatherWasOverridden;
    lightsWereOverridden = g_lightsWereOverridden;
    aeroWasOverridden    = g_aeroWasOverridden;
    ReleaseSRWLockShared(&g_worldLock);

    bool needVemDirty = false;

    // ------------------------------------------------------------------------
    // 1. Time of Day (0..24h) — Driven cleanly by Hook_TodEntity_Update
    // ------------------------------------------------------------------------
    const float clampedTod = WrapTodHours(state.todHours);
    const bool todChanged = !hasPrev ||
                            (state.overrideTod != prev.overrideTod) ||
                            (state.overrideTod && std::fabs(clampedTod - prev.todHours) > 1e-3f);
    if (todChanged) {
        if (state.overrideTod) {
            g_todTargetHours.store(clampedTod, std::memory_order_release);
            CancelTodRestore();
            g_todOverrideActive.store(true, std::memory_order_release);
            WriteTodGlobalTimeOnlySeh(clampedTod);
            AcquireSRWLockExclusive(&g_worldLock);
            g_todWasOverridden = true;
            ReleaseSRWLockExclusive(&g_worldLock);
            needVemDirty = true;
            if (!g_loggedTodApplyOnce.exchange(true, std::memory_order_acq_rel)) {
                ru::log::Info("PhotoModeWorld: ToD override active (target=%.2fh, orig=%.2fh).",
                              static_cast<double>(clampedTod),
                              static_cast<double>(todSnap.valid ? todSnap.currentTime : -1.0f));
            }
        } else if (todSnap.valid && g_todOverrideActive.load(std::memory_order_acquire)) {
            BeginTodRestore(todSnap.currentTime);
            AcquireSRWLockExclusive(&g_worldLock);
            g_todWasOverridden = false;
            ReleaseSRWLockExclusive(&g_worldLock);
            needVemDirty = true;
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
        const float activeTod = state.overrideTod ? clampedTod : (todSnap.valid ? todSnap.currentTime : 12.0f);
        if (state.overrideWeather) {
            if (!weatherSnap.valid) {
                uint8_t* weatherList[16]{};
                if (CollectWeatherGlobalEntitiesSeh(weatherList) > 0 &&
                    ReadWeatherSeh(weatherList[0], &weatherSnap.rain, &weatherSnap.snow, &weatherSnap.wetness)) {
                    weatherSnap.valid = true;
                    AcquireSRWLockExclusive(&g_worldLock);
                    if (!g_weatherSnap.valid) {
                        g_weatherSnap = weatherSnap;
                    }
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            const bool wasDry = hasPrev && prev.overrideWeather && (prev.wetness <= 0.001f);
            const bool isDry  = (cWet <= 0.001f);
            if (isDry && !wasDry) {
                g_wetPlanarClearFrames.store(2, std::memory_order_release);
            } else if (!isDry) {
                g_wetPlanarClearFrames.store(0, std::memory_order_release);
            }
            g_weatherTargetRain.store(cRain, std::memory_order_release);
            g_weatherTargetWetness.store(cWet, std::memory_order_release);
            g_weatherOverrideActive.store(true, std::memory_order_release);
            const int updated = WriteAndPumpAllWeatherSeh(cRain, cSnow, cWet, activeTod);
            AcquireSRWLockExclusive(&g_worldLock);
            g_weatherWasOverridden = true;
            ReleaseSRWLockExclusive(&g_worldLock);
            needVemDirty = true;
            if (!g_loggedWeatherApplyOnce.exchange(true, std::memory_order_acq_rel)) {
                ru::log::Info("PhotoModeWorld: Weather override applied (entities=%d, rain=%.2f, snow=%.2f, wet=%.2f; VEM ShaderParams + PlanarReflection hooked).",
                              updated, static_cast<double>(cRain),
                              static_cast<double>(cSnow), static_cast<double>(cWet));
            }
        } else {
            g_weatherOverrideActive.store(false, std::memory_order_release);
            g_wetPlanarClearFrames.store(0, std::memory_order_release);
            g_loggedWetVeApplyOnce.store(false, std::memory_order_release);
            if (weatherWasOverridden) {
                if (weatherSnap.valid) {
                    (void)WriteAndPumpAllWeatherSeh(weatherSnap.rain, weatherSnap.snow, weatherSnap.wetness, activeTod);
                }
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

    // ------------------------------------------------------------------------
    // 3. Drivers Toggle (Instant Hide/Show While Paused, Preserves Exact Pose)
    // ------------------------------------------------------------------------
    const bool driverToggleChanged = !hasPrev || (state.showDriver != prev.showDriver);
    g_showDriverDesired.store(state.showDriver, std::memory_order_release);
    if (!state.showDriver) {
        void* liveDrivers[32]{};
        const int liveDriverCount = CollectDriverEntitiesFromAllCarsSeh(
            liveDrivers, nullptr, nullptr, nullptr, nullptr);

        AcquireSRWLockExclusive(&g_worldLock);
        g_hiddenDriverCount = PruneStaleHiddenDriversSeh(
            g_hiddenDrivers, g_hiddenDriverCount, liveDrivers, liveDriverCount);
        const int remainingCap = kMaxHiddenDrivers - g_hiddenDriverCount;
        ReleaseSRWLockExclusive(&g_worldLock);

        HiddenDriverEntry newlyHidden[kMaxHiddenDrivers]{};
        DriverScanStats stats{};
        const int newlyCount = HideAllDriversSeh(newlyHidden, &stats, remainingCap);
        int totalHiddenCount = 0;
        if (newlyCount > 0) {
            AcquireSRWLockExclusive(&g_worldLock);
            for (int i = 0; i < newlyCount; ++i) {
                bool merged = false;
                for (int j = 0; j < g_hiddenDriverCount; ++j) {
                    if (g_hiddenDrivers[j].driverEntity == newlyHidden[i].driverEntity) {
                        g_hiddenDrivers[j].entityVtable       = newlyHidden[i].entityVtable;
                        g_hiddenDrivers[j].setStatModelHidden |= newlyHidden[i].setStatModelHidden;
                        g_hiddenDrivers[j].clearedRenderable  |= newlyHidden[i].clearedRenderable;
                        g_hiddenDrivers[j].deactivatedAntAnim |= newlyHidden[i].deactivatedAntAnim;
                        if (newlyHidden[i].antAnimComp != nullptr) {
                            g_hiddenDrivers[j].antAnimComp = newlyHidden[i].antAnimComp;
                        }
                        g_hiddenDrivers[j].isLocalPlayerCar |= newlyHidden[i].isLocalPlayerCar;
                        merged = true;
                        break;
                    }
                }
                if (!merged && g_hiddenDriverCount < kMaxHiddenDrivers) {
                    g_hiddenDrivers[g_hiddenDriverCount++] = newlyHidden[i];
                }
            }
            totalHiddenCount = g_hiddenDriverCount;
            ReleaseSRWLockExclusive(&g_worldLock);
        } else {
            AcquireSRWLockShared(&g_worldLock);
            totalHiddenCount = g_hiddenDriverCount;
            ReleaseSRWLockShared(&g_worldLock);
        }
        if (driverToggleChanged || (!g_loggedDriverHideOnce.load(std::memory_order_acquire) && newlyCount > 0)) {
            g_loggedDriverHideOnce.store(true, std::memory_order_release);
            ru::log::Info(
                "PhotoModeWorld: Drivers hidden (vehicles=%d, driverComps=%d, driverEntities=%d, localFound=%d, localHidden=%d, newlyHidden=%d, totalHidden=%d, firstVt=0x%llX, visFlags=0x%02X->0x%02X, entFlags=0x%08X->0x%08X).",
                stats.vehicleCount,
                stats.driverCompCount,
                stats.driverEntityCount,
                stats.localDriverFound,
                stats.localDriverHidden,
                newlyCount,
                totalHiddenCount,
                static_cast<unsigned long long>(stats.firstDriverVt),
                static_cast<unsigned>(stats.firstVisFlagsBefore),
                static_cast<unsigned>(stats.firstVisFlagsAfter),
                stats.firstEntFlagsBefore,
                stats.firstEntFlagsAfter);
        }
    } else {
        HiddenDriverEntry toRestore[kMaxHiddenDrivers]{};
        int restoreCount = 0;
        AcquireSRWLockExclusive(&g_worldLock);
        restoreCount = g_hiddenDriverCount;
        if (restoreCount > 0) {
            std::memcpy(toRestore, g_hiddenDrivers, static_cast<size_t>(restoreCount) * sizeof(HiddenDriverEntry));
            g_hiddenDriverCount = 0;
        }
        ReleaseSRWLockExclusive(&g_worldLock);
        if (restoreCount > 0) {
            int liveDriverCount = 0;
            const int restored = RestoreAllDriversSeh(toRestore, restoreCount, &liveDriverCount);
            ru::log::Info(
                "PhotoModeWorld: Drivers shown (restored=%d/%d, liveDrivers=%d).",
                restored,
                restoreCount,
                liveDriverCount);
        } else if (driverToggleChanged && hasPrev) {
            ru::log::Info("PhotoModeWorld: Drivers shown (no hidden drivers tracked).");
        }
        if (driverToggleChanged) {
            g_loggedDriverHideOnce.store(false, std::memory_order_release);
        }
    }

    void* car = GetLocalPlayerVehicleSeh();

    // ------------------------------------------------------------------------
    // 4. Vehicle Lights & Sirens
    // ------------------------------------------------------------------------
    const bool anyLightOverride = (state.headlightsMode != 0) ||
                                  (state.brakeLightsMode != 0) ||
                                  (state.hazardsMode != 0) ||
                                  (state.sirensMode != 0);
    g_anyLightOverrideActive.store(anyLightOverride, std::memory_order_release);

    const bool lightsChanged = !hasPrev ||
                               (state.headlightsMode  != prev.headlightsMode) ||
                               (state.brakeLightsMode != prev.brakeLightsMode) ||
                               (state.hazardsMode     != prev.hazardsMode) ||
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
                } else if (lightsWereOverridden) {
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
                if (aeroWasOverridden) {
                    if (aeroSnap.valid) {
                        ApplyAeroValuesSeh(animComp, aeroSnap.values, false);
                    } else {
                        ru::interp::SetActiveAeroPhotoModeOverride(animComp, false);
                    }
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_aeroWasOverridden = false;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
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
    g_lastAppliedState          = state;
    g_lastAppliedState.todHours = clampedTod;
    g_lastAppliedState.rain     = cRain;
    g_lastAppliedState.snow     = cSnow;
    g_lastAppliedState.wetness  = cWet;
    g_hasLastAppliedState       = true;
    ReleaseSRWLockExclusive(&g_worldLock);
}

} // namespace ru::photomode
