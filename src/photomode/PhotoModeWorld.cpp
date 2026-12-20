// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeWorld.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"
#include "gameplay/SinglePlayerPauseFix.h"
#include "interpolation/DriverAndAero.h"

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
constexpr uintptr_t kGlobalVemPtr                 = 0x141D3BA10ULL; // VisualEnvironmentManager*
constexpr uintptr_t kGlobalTodGlobalTimeUpdater   = 0x141D87630ULL; // SimpleUpdaterWithAutoDelete* (Pass 0)
constexpr uintptr_t kGlobalTodEntityUpdater       = 0x141D87638ULL; // SimpleUpdaterWithAutoDelete* (Pass 2)
constexpr uintptr_t kGlobalWeatherQueryUpdater    = 0x141DA9998ULL; // WeatherQueryEntityUpdater* (Pass 0)
constexpr uintptr_t kGlobalLocalPlayerVehiclePtr  = 0x141D89B58ULL; // ClientRaceVehicleEntity*
constexpr uintptr_t kGlobalClientSeqUpdaters      = 0x141CF5370ULL; // SequenceEntityUpdater*[9] (UpdatePass 0..8; cars use Pass 2 PostFrame)
constexpr uintptr_t kGlobalClientTimelineUpdaters = 0x141CF64D0ULL; // TimelineEntityUpdater*[9] (Realm_Client=0, UpdatePass 0..8; ToD sun/moon timeline uses Pass 6)
constexpr uintptr_t kGlobalClientValTrackUpdater  = 0x141DB1430ULL; // ValueTrackingEntityUpdater* (Realm_Client, Pass 1 PostSim; Pagani Huayra)

// TypeInfos:
constexpr uintptr_t kTiWeatherGlobalEntity        = 0x141FEC380ULL;
constexpr uintptr_t kTiFloat32                    = 0x141F2F2A8ULL;
constexpr uintptr_t kTiClientRaceVehicleEntity    = 0x141FA41F0ULL; // classId @ +0x28 (verified via 0x1407BF7E0)

// Verified component/entity vtables:
constexpr uintptr_t kVtClientRaceVehicleEntity    = 0x14152E290ULL;
constexpr uintptr_t kVtClientTodGlobalTimeEntity  = 0x1415232B0ULL;
constexpr uintptr_t kVtClientTodEntity            = 0x1415231B0ULL;
constexpr uintptr_t kVtWeatherGlobalEntity        = 0x1415E5B60ULL;
constexpr uintptr_t kVtClientAnimatedDriverComp   = 0x14154E3C0ULL;
constexpr uintptr_t kVtClientRaceLightComp        = 0x141541170ULL;
constexpr uintptr_t kVtClientAnimationComp        = 0x14154E620ULL;
constexpr uintptr_t kVtClientFxComp               = 0x14154E860ULL;
constexpr uintptr_t kVtClientStaticModelEntity    = 0x141429250ULL; // sizeof=0x180, visFlags +0x102 (bit 4 = hidden), MeshModel* +0xE0
constexpr uintptr_t kVtClientLadderEntity         = 0x1414294A0ULL; // Subclass of ClientStaticModelEntity (+0x102 bit 4)
constexpr uintptr_t kVtSequenceEntity             = 0x14141C760ULL; // Active aero TransformPartPropertyTrack evaluator (ExternalTime @ +0x58)
constexpr uintptr_t kVtTimelineEntity             = 0x1414217C0ULL; // TimelineEntity (m_rootTrack @ +0x48)
constexpr uintptr_t kVtTimeline                   = 0x141421750ULL; // Root Timeline track (children vector @ +0x20..+0x28)
constexpr uintptr_t kVtFloatTrack                 = 0x1414239B0ULL; // FloatTrack / IPropertyTrack<float> (data @ +0x48, curveEvaluator @ +0x80)
constexpr uintptr_t kVtFloatTrackData             = 0x141425350ULL; // FloatTrackData (SourcePinId @ +0x28, CurveData* @ +0x30)
constexpr uintptr_t kVtValueTrackingEntity        = 0x141602930ULL; // Pagani Huayra aero flap tracker (m_currentValue @ +0x30, outCache @ +0x38)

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
constexpr uintptr_t kAddrDriverUpdateRuntimeParam = 0x140872630ULL; // (driverComp*)
constexpr uintptr_t kAddrProxyWriterFloatAssign   = 0x1407B7270ULL; // (writer*, const float*)
constexpr uintptr_t kAddrProxyWriterVec4Assign    = 0x1407B7340ULL; // (writer*, const Vec4*)
constexpr uintptr_t kAddrCompFireEventOn          = 0x14081E4B0ULL; // (comp*, uint32 eventHash)
constexpr uintptr_t kAddrCompFireEventOff         = 0x1402554A0ULL; // (comp*, uint32 eventHash)
constexpr uintptr_t kAddrSubCompFireEventOff      = 0x1408E2370ULL; // (subComp*, uint32 eventHash)
constexpr uintptr_t kAddrSeqUpdateSingle          = 0x140241120ULL; // void (SequenceEntity*, float targetTime, float curTime, bool fireEvents)
constexpr uintptr_t kAddrSeqUpdateSingleEnd       = 0x140241421ULL;
constexpr uintptr_t kAddrFloatTrackEvaluate       = 0x14025EED0ULL; // float (CurveEvaluator*, float time) (pure curve math, no entity bus side effects)
constexpr uintptr_t kAddrFloatTrackEvaluateEnd    = 0x14025F219ULL;
constexpr uintptr_t kAddrGetBusInfo               = 0x14023B600ULL; // void (EntityBus*, void* outBusInfo24)
constexpr uintptr_t kAddrGetBusInfoEnd            = 0x14023B64AULL;
constexpr uintptr_t kAddrValTrackGetTargetProp    = 0x141384620ULL; // void* (ValueTrackingEntityData*, void* outPropRef16, const void* busInfo)
constexpr uintptr_t kAddrValTrackGetTargetPropEnd = 0x141384667ULL;
constexpr uintptr_t kAddrPropGetPtr               = 0x140156620ULL; // const void* (void* propRef, const void* typeInfo) (leaf)

constexpr uint8_t kPrologueSeqUpdateSingle[16] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41,
    0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x00
};
constexpr uint8_t kPrologueFloatTrackEvaluate[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x57,
    0x48, 0x83, 0xEC, 0x70, 0x4C, 0x63, 0x51, 0x08
};
constexpr uint8_t kPrologueGetBusInfo[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41,
    0x14, 0x48, 0x8B, 0xDA, 0xC1, 0xE8, 0x1A, 0x83
};
constexpr uint8_t kPrologueValTrackGetTargetProp[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x33, 0xC0,
    0x4D, 0x8B, 0xD0, 0x48, 0x8B, 0xDA, 0x48, 0x89
};
constexpr uint8_t kProloguePropGetPtr[16] = {
    0x48, 0x8B, 0x01, 0x48, 0x85, 0xC0, 0x74, 0x11,
    0x48, 0x8B, 0x00, 0x48, 0x85, 0xC0, 0x74, 0x09
};

// Verified component light event hashes (ClientRaceLightComponent::postPhysicsSync 0x1408215D0
// + LghtPrfb_VehicleLights EBX):
constexpr uint32_t kEvHeadlightsOn         = 0x8FE87A7FU; // HeadLights_Start (+0x338)
constexpr uint32_t kEvHeadlightsOff        = 0x426BE4E7U; // HeadLights_Stop (+0x338, FireLightOffWithSubComps)
constexpr uint32_t kEvTailLightsOn         = 0x575CC1E7U; // TailLights_Start (+0x339)
constexpr uint32_t kEvTailLightsOff        = 0x31315D7FU; // TailLights_Stop (+0x339, FireLightOffWithSubComps)
constexpr uint32_t kEvBrakeLightsOn        = 0x6239AE68U; // BrakeLights_Start (+0x33A)
constexpr uint32_t kEvBrakeLightsLeftOn    = 0x989F722CU; // BrakeLights_Left_Start (+0x33A)
constexpr uint32_t kEvBrakeLightsRightOn   = 0xBC255037U; // BrakeLights_Right_Start (+0x33A)
constexpr uint32_t kEvBrakeLightsOff       = 0xD46E5950U; // BrakeLights_Stop (+0x33A)
constexpr uint32_t kEvBrakeLightsLeftOff   = 0xBECE8614U; // BrakeLights_Left_Stop (+0x33A)
constexpr uint32_t kEvBrakeLightsRightOff  = 0x62CAD52FU; // BrakeLights_Right_Stop (+0x33A)
constexpr uint32_t kEvReverseFlareLeftOn   = 0x5C690F7DU; // Reverse_Flare_Left_Start (+0x33D)
constexpr uint32_t kEvReverseFlareRightOn  = 0x7C714006U; // Reverse_Flare_Right_Start (+0x33E)
constexpr uint32_t kEvReverseFlareLeftOff  = 0x0A8ED0A5U; // Reverse_Flare_Left_Stop (+0x33D)
constexpr uint32_t kEvReverseFlareRightOff = 0xB631FC7EU; // Reverse_Flare_Right_Stop (+0x33E)
constexpr uint32_t kEvSirenBarOn[4]        = { 0xF8B6AC2EU, 0xF8B70A86U, 0x35B9BF23U, 0x35B9F4CBU }; // +0x33F..+0x342
constexpr uint32_t kEvSirenBarOff[4]       = { 0x63D83936U, 0x63D7D19EU, 0x450BBC5BU, 0x450B8EF3U }; // +0x33F..+0x342
constexpr uint32_t kEvSirenBlinkerROn      = 0xE8DC503EU; // Siren_Blinker_R_Start (+0x343)
constexpr uint32_t kEvSirenBlinkerROff     = 0x070E6F46U; // Siren_Blinker_R_Stop (+0x343)
constexpr uint32_t kEvSirenBlinkerLOn      = 0x39DDC520U; // Siren_Blinker_L_Start (+0x344)
constexpr uint32_t kEvSirenBlinkerLOff     = 0x3FD06A98U; // Siren_Blinker_L_Stop (+0x344)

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

// Player-car culling bypass hooks (active strictly while Photo Mode is active):
// 1. GenericEntityRenderer::bucketEntitiesByType (0x1406A80B0..0x1406A82D8): runs single-threaded
//    immediately after all EntityGrid cull workers finish and before VehicleRenderHandler extracts
//    render state; guarantees localCar + 0x20 survives frustum, max-distance, screen-size, and
//    Software Hi-Z occlusion culling across eligible main/shadow/reflection views (never envmap).
// 2. VehicleRenderHandler::extractRenderState (0x1407B96F5 inside .pdata 0x1407B9063..0x1407B99EA):
//    disables the local-player camera-inside-AABB main-pass visibility cull ([rdi + 0x6C] = al)
//    so tight close-ups, interior shots, and Bumper/Hood camera entries never hide the car chassis.
constexpr uintptr_t kAddrBucketEntitiesByType     = 0x1406A80B0ULL;
constexpr uintptr_t kAddrBucketEntitiesByTypeEnd  = 0x1406A82D8ULL;
constexpr uint8_t   kPrologueBucketEntitiesByType[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83
};
constexpr uintptr_t kAddrVehicleExtractChunkBegin = 0x1407B9063ULL;
constexpr uintptr_t kAddrVehicleExtractChunkEnd   = 0x1407B99EAULL;
constexpr uintptr_t kAddrVehicleExtractMainVisSite = 0x1407B96F5ULL;
constexpr uint8_t   kSigVehicleExtractMainVis[16] = {
    0x88, 0x47, 0x6C,                               // mov byte ptr [rdi + 0x6c], al
    0x48, 0x8B, 0x86, 0x28, 0x06, 0x00, 0x00,       // mov rax, qword ptr [rsi + 0x628]
    0x48, 0x85, 0xC0,                               // test rax, rax
    0x0F, 0x84, 0xA6                                // je 0x1407b97ae (prefix)
};

// Player-car LOD0 lock hook (active strictly while Photo Mode is active):
// VehicleRenderHandler::sub_1407C8860 (0x1407C8860..0x1407C8920) is the sole choke point calling
// MeshRenderer::computeLodAndScreenArea (0x1406B0230) for both composite vehicle meshes
// (m_renderMode == 0 via sub_1407C8760) and attached ClientMeshComponent sub-parts
// (m_renderMode == 4/5 via submitVehicleMesh). Clamping to mesh->minResidentLod (+0x34) keeps
// the local player car at LOD0 whenever resident while remaining crash-safe if streamed out.
constexpr uintptr_t kAddrVehicleSelectLod         = 0x1407C8860ULL;
constexpr uintptr_t kAddrVehicleSelectLodEnd      = 0x1407C8920ULL;
constexpr uint8_t   kPrologueVehicleSelectLod[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x49
};

// WLD-05: VehicleRenderHandler::submitVehicleMesh_chunk1 calls 0x1406094F0 which copies 16 bytes
// from rdx ([rsp + 0x30..0x3F]), while caller only initializes 12 bytes ([rsp + 0x30..0x3B]).
constexpr uintptr_t kAddrVehicleStencilChunkBegin = 0x1407BBDD2ULL;
constexpr uintptr_t kAddrVehicleStencilChunkEnd   = 0x1407BCBE6ULL;
constexpr uintptr_t kAddrVehicleStencilCallSite   = 0x1407BCB51ULL;
constexpr uint8_t   kSigVehicleStencilCall[5]     = { 0xE8, 0x9A, 0xC9, 0xE4, 0xFF }; // call 0x1406094f0

// Entity / component member offsets:
constexpr size_t kOffCompCollectionPtr         = 0x008ULL; // Component::m_collection ([col + 0x00] = owner Entity*)
constexpr size_t kOffEntityBus                 = 0x020ULL; // Entity::m_entityBus (SequenceEntity, ValueTrackingEntity)
constexpr size_t kOffEntityData                = 0x028ULL; // Entity::m_data (SequenceEntity, ValueTrackingEntity)
constexpr size_t kOffSpatialEntityBus          = 0x028ULL; // SpatialEntity::m_entityBus (ClientRaceVehicleEntity, verified @ 0x140247B40 & 0x1407C37BB)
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
constexpr size_t kOffTodEntSunRotationX        = 0x094ULL; // float (stamped to OutdoorLightState +0x44 in blendVE)
constexpr size_t kOffTodEntSunRotationY        = 0x098ULL; // float (stamped to OutdoorLightState +0x48 in blendVE)
constexpr size_t kOffTodEntDirtyIndices        = 0x09DULL; // u8

// Redview County TOD_Streaming_Schematic TimelineEntity offsets & FloatTrack SourcePinIds
// (verified via TimelineEntity::vfunc_12_12 0x1402575E0, IPropertyTrack::ctor_14025C760, and HP2 EBXs):
constexpr size_t   kOffTimelineRootTrack       = 0x048ULL; // Timeline*
constexpr size_t   kOffTrackChildrenBegin      = 0x020ULL; // TimelineTrack**
constexpr size_t   kOffTrackChildrenEnd        = 0x028ULL; // TimelineTrack**
constexpr size_t   kOffTrackData               = 0x048ULL; // FloatTrackData*
constexpr size_t   kOffFloatTrackCurveEval     = 0x080ULL; // CurveEvaluator* (passed to FloatTrack::evaluate)
constexpr size_t   kOffFloatTrackDataPinId     = 0x028ULL; // uint32_t SourcePinId
constexpr uint32_t kPinTodSunRotationX         = 0xDDFDF011U; // -> SunRotationX (0x88184D61) on all 8 biome ToD entities
constexpr uint32_t kPinTodSunRotationY         = 0xF1AB829BU; // -> SunRotationY (0x88184D60) on all 8 biome ToD entities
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
constexpr uint32_t kPropWeatherOverideRain     = 0xCA1BA037U; // djb2("OverideRain")
constexpr uint32_t kPropWeatherOverideSnow     = 0xCA1C6906U; // djb2("OverideSnow")
constexpr uint32_t kPropWeatherOverideWetness  = 0x2F7EA1CEU; // djb2("OverideWetness")

// VisualEnvironmentManager::m_activeState (vem + 0x1150) & GPU Car Wetness ShaderParams offsets
// (100% verified in VisualEnvironmentManager::updateStates 0x1406F3F60 and
//  WorldRenderer::setupViewShaderParams 0x1406F20C0..0x1406F2647):
constexpr size_t   kOffVemActiveState               = 0x1150ULL; // VisualEnvironmentState inside VEM
constexpr size_t   kOffVeShaderParams               = 0x09A0ULL; // ShaderParamsEntry[16], stride 0x30 (ends at 0xCA0)
constexpr size_t   kVeShaderParamStride             = 0x0030ULL; // +0x00 Vec4 Value, +0x18 const char* ParameterName
constexpr size_t   kOffVeShaderParamName            = 0x0018ULL; // const char* (hashed via djb2_ci @ 0x1405A9230)
constexpr size_t   kOffVeShaderParamCount           = 0x0EF8ULL; // uint32_t count (0..16)
constexpr uint32_t kMaxVeShaderParams               = 16U;

// Driver / SpatialEntity visibility offsets (verified in world_cam_re.md §8):
constexpr size_t   kOffDriverWeakEntitySlot      = 0x238ULL; // WeakPtr<Entity> slot ptr (ClientAnimatedDriverComponent)
constexpr size_t   kOffEntityFlags               = 0x018ULL; // uint32 Entity::m_flags (bit 18 = 0x40000 SpatialEntity::Flag_Renderable)
constexpr uint32_t kEntityFlagRenderable         = 0x00040000U;
constexpr size_t   kOffStatModelVisFlags         = 0x102ULL; // uint8 ClientStaticModelEntity visibility flags (bit 4 = 0x10 m_hidden, checked @ 0x14026ECD6)
constexpr uint8_t  kStatModelFlagHidden          = 0x10U;

// ClientRaceLightComponent offsets (0x141541170, size 0x350):
constexpr size_t kOffLightSubCompBegin      = 0x038ULL;
constexpr size_t kOffLightSubCompEnd        = 0x040ULL;
constexpr size_t kOffLightCopComponent      = 0x188ULL; // non-null on Cop vehicles
constexpr size_t kOffCopSirensActive        = 0x2E8ULL; // u8 on CopComponent (sirens enabled)
constexpr size_t kOffLightTailBrakeWriter   = 0x190ULL; // ProxyPropertyWriter<float> (value at +0x18)
constexpr size_t kOffLightMainWriter        = 0x1C0ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: .x=Head/Tail, .y=BrakeL, .z=BrakeR)
constexpr size_t kOffLightBlinkersWriter    = 0x200ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: .x=BlinkerL, .y=BlinkerR, .z=RevL, .w=RevR)
constexpr size_t kOffLightSirensWriter      = 0x240ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: external_RedBlueWhite; 0=800 HDR, 1=0 off)
constexpr size_t kOffLightOnOffWriter       = 0x280ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: external_OnOff; 4 red/blue banks)
constexpr size_t kOffLightInputHeadlights   = 0x330ULL; // u8
constexpr size_t kOffLightInputTailLights   = 0x331ULL; // u8 (1 when running taillights active, 0 when braking)
constexpr size_t kOffLightIsBraking         = 0x332ULL; // u8
constexpr size_t kOffLightFlagHeadlights    = 0x338ULL; // u8 (HeadLights_Start/Stop)
constexpr size_t kOffLightFlagTailLights    = 0x339ULL; // u8 (TailLights_Start/Stop)
constexpr size_t kOffLightFlagBrakeLights   = 0x33AULL; // u8 (BrakeLights_*_Start/Stop)
constexpr size_t kOffLightFlagReverseL      = 0x33DULL; // u8 (Reverse_Flare_Left_Start/Stop)
constexpr size_t kOffLightFlagReverseR      = 0x33EULL; // u8 (Reverse_Flare_Right_Start/Stop)
constexpr size_t kOffLightFlagSirenBarBase  = 0x33FULL; // u8[4] (+0x33F..+0x342: 36 roof lightbar lights/flares)
constexpr size_t kOffLightFlagSirenBlinkerR = 0x343ULL; // u8 (Siren_Blinker_R_Start/Stop)
constexpr size_t kOffLightFlagSirenBlinkerL = 0x344ULL; // u8 (Siren_Blinker_L_Start/Stop)

// ClientAnimationComponent & active-aero pipeline offsets (verified in world_cam_re.md §11
// and ClientAnimationComponent ctor 0x140863CC0 / 0x140816180 / ProxyPropertyWriter::assign 0x1407B7270):
constexpr size_t kOffAnimData                  = 0x010ULL; // AnimationComponentData*
constexpr size_t kOffAnimDataMaxWingMovement   = 0x084ULL; // float AnimationComponentData::MaxWingMovement (0.5 on MP4-12C/Huayra, 1.0 elsewhere)
constexpr size_t kOffAnimAeroWritersBase       = 0x188ULL; // ProxyPropertyWriter<float>[8], stride 0x28 (0..1 wing, 2..7 airbrake)
constexpr size_t kAnimAeroWriterStride         = 0x028ULL;
constexpr size_t kAnimAeroFirstAirbrakeChannel = 2ULL;     // +0x1D8..+0x2A0: Airbrake* channels
constexpr size_t kOffAnimAeroBackingFloats     = 0x2C8ULL; // float[8]
// ProxyPropertyWriter<float> internal layout (verified @ 0x1407C85E0 & 0x1407B7270):
constexpr size_t kOffWriterProxySource         = 0x008ULL; // eastl::vector<ProxyEntry>* (stride 0x10; [+0x00]=proxy, [+0x08]=active u8)
constexpr size_t kOffWriterPropIndex           = 0x014ULL; // uint32 property index in proxy slot map (proxy + 0x42 + propIdx)
constexpr size_t kOffWriterDirectCache         = 0x020ULL; // CacheData* (non-null iff EntityBus has an outgoing PropertyConnection)
constexpr size_t kOffProxySlotMapBase          = 0x042ULL; // uint8[86] slot index (0xFF = unwired)
constexpr size_t kOffProxyCacheTable           = 0x098ULL; // CacheData** indexed by slot
constexpr uint32_t kMaxProxyPropIndex          = 80U;      // 0x98 - 0x42 = 0x56 (86) bytes before kOffProxyCacheTable

// SequenceEntity offsets (vtable 0x14141C760, verified @ 0x1402343A0 & 0x140244B10):
constexpr size_t kOffSeqExternalTimePtr        = 0x058ULL; // float* live ExternalTime backing storage (non-null iff wired via PropertyConnection)
constexpr size_t kOffSeqCurrentTime            = 0x06CULL; // float m_currentTime

// ValueTrackingEntity offsets (vtable 0x141602930, verified @ 0x140AAFF30 & 0x140AB0BEB):
constexpr size_t kOffValTrackCurrentVal        = 0x030ULL; // float m_currentValue
constexpr size_t kOffValTrackOutCache          = 0x038ULL; // CacheData* Output (0xAC996E7A)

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
    uint8_t   inputHeadlights = 0;
    uint8_t   inputTailLights = 0;
    uint8_t   isBraking = 0;
    uint8_t   copSirensActive = 0;
    uint8_t   flagHeadlights = 0;
    uint8_t   flagTailLights = 0;
    uint8_t   flagBrakeLights = 0;
    uint8_t   flagReverseL = 0;
    uint8_t   flagReverseR = 0;
    uint8_t   flagSirenBar[4]{};
    uint8_t   flagSirenBlinkerR = 0;
    uint8_t   flagSirenBlinkerL = 0;
};

static constexpr int kMaxAeroComps    = 8;
static constexpr int kMaxAeroTrackers = 8;

struct AeroSnapshot {
    bool      valid          = false;
    uintptr_t vehicleAddr    = 0;
    uintptr_t vehicleBusAddr = 0;
    int       compCount      = 0;
    uintptr_t animCompAddrs[kMaxAeroComps]{};
    float     values[kMaxAeroComps][8]{};
    int       trackerCount   = 0;
    uintptr_t trackerAddrs[kMaxAeroTrackers]{};
    float     trackerOrigValues[kMaxAeroTrackers]{};
};

struct AeroApplyStats {
    int compsFound      = 0;
    int compsUpdated    = 0;
    int trackersUpdated = 0;
    int seqsUpdated     = 0;
};

struct HiddenDriverEntry {
    void*     driverEntity       = nullptr;
    uintptr_t entityVtable       = 0;
    uint8_t   setStatModelHidden = 0;       // 1 if we set bit 4 (0x10) of [driverEntity + 0x102]
    uint8_t   clearedRenderable  = 0;       // 1 if we called SpatialEntity::setRenderable(driverEntity, false)
};

static constexpr int       kMaxHiddenDrivers      = 16;
static constexpr size_t    kMaxTrackedTodEntities = 16;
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
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline> g_hookTodEntityUpdate{};
ru::NoDestruct<SafetyHookInline> g_hookTodEntityBlendVE{};
ru::NoDestruct<SafetyHookInline> g_hookWeatherOnPropChanged{};
ru::NoDestruct<SafetyHookInline> g_hookDriverPostPhysSync{};
ru::NoDestruct<SafetyHookInline> g_hookLightPostPhysSync{};
ru::NoDestruct<SafetyHookInline> g_hookBucketEntitiesByType{};
ru::NoDestruct<SafetyHookMid>    g_hookVehicleExtractMainVis{};
ru::NoDestruct<SafetyHookInline> g_hookVehicleSelectLod{};
ru::NoDestruct<SafetyHookMid>    g_hookVehicleStencilZero{};

// WLD-05: per-frame deduplication for in-place SH probe scaling in VehicleRenderHandler::selectLod.
struct ShScaleDedupSlot {
    uint64_t  epoch = 0u;
    uintptr_t shPtr = 0u;
};
constexpr size_t         kShDedupTableSize = 256u;
SRWLOCK                  g_shDedupLock = SRWLOCK_INIT;
std::atomic<uint64_t>    g_shDedupFrameEpoch{1u};
ShScaleDedupSlot         g_shDedupTable[kShDedupTableSize]{};

size_t ShDedupHashSlot(uintptr_t shPtr) noexcept {
    return ((shPtr >> 4) ^ (shPtr >> 11) ^ (shPtr >> 18)) & (kShDedupTableSize - 1u);
}

bool ShDedupContainsLocked(uint64_t epoch, uintptr_t shPtr) noexcept {
    const size_t start = ShDedupHashSlot(shPtr);
    for (size_t i = 0u; i < kShDedupTableSize; ++i) {
        const ShScaleDedupSlot& slot = g_shDedupTable[(start + i) & (kShDedupTableSize - 1u)];
        if (slot.epoch != epoch) {
            return false;
        }
        if (slot.shPtr == shPtr) {
            return true;
        }
    }
    return false;
}

void ShDedupInsertLocked(uint64_t epoch, uintptr_t shPtr) noexcept {
    const size_t start = ShDedupHashSlot(shPtr);
    for (size_t i = 0u; i < kShDedupTableSize; ++i) {
        ShScaleDedupSlot& slot = g_shDedupTable[(start + i) & (kShDedupTableSize - 1u)];
        if (slot.epoch != epoch || slot.shPtr == shPtr) {
            slot.epoch = epoch;
            slot.shPtr = shPtr;
            return;
        }
    }
}

SRWLOCK g_worldLock = SRWLOCK_INIT;
std::atomic<bool> g_worldHooksInstalled{false};
std::atomic<bool> g_worldActive{false};
std::atomic<int>  g_worldActiveHookCalls{0};
std::atomic<bool> g_showDriverDesired{true};
std::atomic<bool>      g_anyLightOverrideActive{false};
std::atomic<uintptr_t> g_stagedLightCompAddr{0};
std::atomic<int>       g_liveHeadlightsMode{0};
std::atomic<int>       g_liveBrakeLightsMode{0};
std::atomic<int>       g_liveHazardsMode{0};
std::atomic<int>       g_liveSirensMode{0};
std::atomic<bool>      g_seqUpdateSingleVerified{false};
std::atomic<bool>      g_floatTrackEvalVerified{false};
std::atomic<bool>      g_valTrackHelpersVerified{false};

// Atomic ToD / Weather hook control flags (lock-free read inside engine hooks):
std::atomic<bool>      g_todOverrideActive{false};
std::atomic<bool>      g_todSyncGlobalTime{false};
std::atomic<bool>      g_todRestoring{false};
std::atomic<float>     g_todTargetHours{12.0f};
std::atomic<ULONGLONG> g_todRestoreDeadlineMs{0};
SRWLOCK                g_todRepairLock = SRWLOCK_INIT;
TodRepairSlot          g_todRepairSlots[kMaxTrackedTodEntities]{};
size_t                 g_todRepairNextEvict = 0;
SRWLOCK                g_todRestoreLock = SRWLOCK_INIT;
TodRestoreSlot         g_todRestoreSlots[kMaxTrackedTodEntities]{};
std::atomic<bool>      g_weatherOverrideActive{false};
std::atomic<uint32_t>  g_weatherLiveDirtyMask{0u};
std::atomic<float>     g_weatherTargetRain{0.0f};
std::atomic<float>     g_weatherTargetCarWetness{0.0f};
std::atomic<float>     g_lastVanillaVeCarWetness{0.0f};
std::atomic<bool>  g_loggedDriverHideOnce{false};
std::atomic<bool>  g_loggedWeatherApplyOnce{false};
std::atomic<bool>  g_loggedWetVeApplyOnce{false};
std::atomic<bool>  g_loggedTodApplyOnce{false};
std::atomic<bool>  g_loggedTodSunApplyOnce{false};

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
ru::seh::FaultSite g_entityWalkFault{"PhotoModeWorld::EntityWalk"};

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
using FnDriverUpdateRuntime    = void(__fastcall*)(void* driverComp);
using FnProxyWriterFloatAssign = void(__fastcall*)(void* writer, const float* value);
using FnProxyWriterVec4Assign  = void(__fastcall*)(void* writer, const float* value4);
using FnCompFireEvent          = void(__fastcall*)(void* comp, uint32_t eventHash);
using FnSeqUpdateSingle        = void(__fastcall*)(void* seqEntity, float targetTime, float curTime, bool fireEvents);
using FnFloatTrackEvaluate     = float(__fastcall*)(void* curveEvaluator, float time);
using FnGetBusInfo             = void(__fastcall*)(void* entityBus, void* outBusInfo);
using FnValTrackGetTargetProp  = void*(__fastcall*)(void* entityData, void* outPropRef, const void* busInfo);
using FnPropGetPtr             = const void*(__fastcall*)(void* propRef, const void* typeInfo);

void MarkVemDirtySeh() noexcept {
    __try {
        const uintptr_t vem = *reinterpret_cast<const uintptr_t*>(kGlobalVemPtr);
        if (ru::seh::IsPlausibleUserPtr(vem)) {
            auto setDirty = reinterpret_cast<FnVemSetDirty>(kAddrVemSetDirty);
            setDirty(reinterpret_cast<void*>(vem));
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

void PublishFloatCacheData(void* cacheDataPtr, float val) noexcept {
    auto* cachePtr = static_cast<uintptr_t*>(cacheDataPtr);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cachePtr))) {
        return;
    }
    const uintptr_t raw = *cachePtr;
    const uintptr_t valAddr = raw & ~3ULL;
    if (!ru::seh::IsPlausibleUserPtr(valAddr)) {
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
        // ClientTimeOfDayGlobalTimeEntity::ctor (0x140773000) / onInit (0x14077A150) unconditionally
        // register the active instance into ClientTimeOfDayGlobalTimeEntityUpdater->m_instances (+0x18..+0x20).
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodGlobalTimeUpdater);
        if (ru::seh::IsPlausibleUserPtr(updater)) {
            const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) &&
                end > begin && (end - begin) <= 64) {
                void* inst = begin[0];
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(inst)) &&
                    *reinterpret_cast<const uintptr_t*>(inst) == kVtClientTodGlobalTimeEntity) {
                    return static_cast<uint8_t*>(inst);
                }
            }
        }
        return nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

uint8_t* FindFirstTodEntitySeh() noexcept {
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (ru::seh::IsPlausibleUserPtr(updater)) {
            const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) &&
                end > begin && (end - begin) <= 64) {
                const ptrdiff_t n = end - begin;
                for (ptrdiff_t i = 0; i < n; ++i) {
                    auto* inst = static_cast<uint8_t*>(begin[i]);
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(inst)) &&
                        *reinterpret_cast<const uintptr_t*>(inst) == kVtClientTodEntity &&
                        inst[kOffTodEntEnabled] != 0) {
                        return inst;
                    }
                }
            }
        }
        return nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

int CollectWeatherGlobalEntitiesSeh(uint8_t* outList[16]) noexcept {
    int count = 0;
    __try {
        const uintptr_t world = *reinterpret_cast<const uintptr_t*>(kGlobalClientEntityWorldPtr);
        if (!ru::seh::IsPlausibleUserPtr(world)) {
            return 0;
        }
        auto iterFirst = reinterpret_cast<FnEntityIteratorFirst>(kAddrEntityIteratorFirst);
        // Verified ABI: RCX = TypeInfo*, RDX = EntityWorld*
        void* node = iterFirst(
            reinterpret_cast<const void*>(kTiWeatherGlobalEntity),
            reinterpret_cast<void*>(world));
        int safety = 0;
        while (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(node)) &&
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return count;
}


void* FindComponentByVtableSeh(void* entity, uintptr_t expectedVtable) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entity))) {
        return nullptr;
    }
    __try {
        auto* col = *reinterpret_cast<uint8_t* const*>(
            static_cast<const uint8_t*>(entity) + kOffEntityComponentCollection);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(col))) {
            return nullptr;
        }
        const uint8_t count = col[0x08];
        for (uint8_t i = 0; i < count; ++i) {
            const uint8_t* entry = col + 0x10 + static_cast<size_t>(i) * 0x10;
            void* comp = *reinterpret_cast<void* const*>(entry + 0x08);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(comp))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(comp) == expectedVtable) {
                return comp;
            }
        }
        return nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

void* GetLocalPlayerVehicleSeh() noexcept {
    __try {
        const uintptr_t car = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        return ru::seh::IsPlausibleUserPtr(car) ? reinterpret_cast<void*>(car) : nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

// ============================================================================
// Time of Day SEH Helpers (NaN-Safe Blend + Zero-Flicker Keyframe Manager)
// ============================================================================

bool ReadTodGlobalTimeOnlySeh(float* outTime) noexcept {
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
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadTodHoursSeh(float* outTime) noexcept {
    if (outTime == nullptr) {
        return false;
    }
    if (ReadTodGlobalTimeOnlySeh(outTime)) {
        return true;
    }
    __try {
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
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
        if (ru::seh::IsPlausibleUserPtr(updater)) {
            fb::UpdateInfo ui{};
            ui.deltaTime = 0.0f;
            ui.interpolationFactor = 1.0f;
            auto pump = reinterpret_cast<FnUpdaterPostQueryUpdate>(kAddrTodGlobalPostQueryUpdate);
            pump(reinterpret_cast<void*>(updater), &ui, nullptr);
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

bool FixOneTodVeEntryVisibility(uint8_t* begin, uint32_t idx, float entityVis, bool isPrev) noexcept {
    uint8_t* entry = begin + static_cast<size_t>(idx) * kTodEntryStride;
    auto* veWrapper = *reinterpret_cast<uint8_t* const*>(entry + kOffTodEntryVeHandle);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veWrapper))) {
        return false;
    }
    auto* veObj = *reinterpret_cast<uint8_t* const*>(veWrapper + 0x08);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veObj))) {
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
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return;
    }
    __try {
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

void CallOriginalTodBlendVe(uint8_t* todEnt, uint32_t prevIdx, uint32_t nextIdx) noexcept {
    if (static_cast<bool>(*g_hookTodEntityBlendVE)) {
        g_hookTodEntityBlendVE->fastcall<void>(todEnt, prevIdx, nextIdx);
        return;
    }
    auto* fn = reinterpret_cast<FnTodBlendVe>(kAddrTodEntityBlendVE);
    if (fn != nullptr) {
        fn(todEnt, prevIdx, nextIdx);
    }
}

void DisableTodEntryVe(uint8_t* todEnt, uint8_t* entry) noexcept {
    auto* veWrapper = *reinterpret_cast<uint8_t* const*>(entry + kOffTodEntryVeHandle);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veWrapper))) {
        return;
    }
    auto* veObj = *reinterpret_cast<uint8_t* const*>(veWrapper + 0x08);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veObj))) {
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
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return false;
        }
        const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 64) {
            return false;
        }
        for (auto* it = begin; it < end; ++it) {
            if (reinterpret_cast<uintptr_t>(*it) == entityAddr) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

int CollectTodEntitiesSeh(uintptr_t outAddrs[kMaxTrackedTodEntities]) noexcept {
    int count = 0;
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return 0;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 64) {
            return 0;
        }
        for (auto* it = begin; it < end && count < static_cast<int>(kMaxTrackedTodEntities); ++it) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(*it);
            if (ru::seh::IsPlausibleUserPtr(addr)) {
                outAddrs[count++] = addr;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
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
    if (!ru::seh::IsPlausibleUserPtr(bundlePtr) || !ru::seh::IsPlausibleUserPtr(busPtr) || ve != nullptr) {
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
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(todEnt) != kVtClientTodEntity) {
            return;
        }
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

void ScanTimelineTrackForTodSunEvals(
    const uint8_t* track,
    int depth,
    void** outEvalX,
    void** outEvalY) noexcept {
    if (depth > 3 || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(track))) {
        return;
    }
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(track);
    if (vt == kVtFloatTrack) {
        const auto* trackData = *reinterpret_cast<const uint8_t* const*>(track + kOffTrackData);
        void* curveEval = *reinterpret_cast<void* const*>(track + kOffFloatTrackCurveEval);
        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(trackData)) &&
            ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(curveEval)) &&
            *reinterpret_cast<const uintptr_t*>(trackData) == kVtFloatTrackData) {
            const uint32_t pinId = *reinterpret_cast<const uint32_t*>(trackData + kOffFloatTrackDataPinId);
            if (pinId == kPinTodSunRotationX) {
                *outEvalX = curveEval;
            } else if (pinId == kPinTodSunRotationY) {
                *outEvalY = curveEval;
            }
        }
        return;
    }
    const auto* childBegin = *reinterpret_cast<const uint8_t* const* const*>(track + kOffTrackChildrenBegin);
    const auto* childEnd   = *reinterpret_cast<const uint8_t* const* const*>(track + kOffTrackChildrenEnd);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(childBegin)) ||
        childEnd <= childBegin || (childEnd - childBegin) > 64) {
        return;
    }
    for (auto* it = childBegin; it < childEnd; ++it) {
        if (*outEvalX != nullptr && *outEvalY != nullptr) {
            return;
        }
        ScanTimelineTrackForTodSunEvals(*it, depth + 1, outEvalX, outEvalY);
    }
}

// Evaluates the live Redview County ToD TimelineEntity's SunRotationX (0xDDFDF011) and
// SunRotationY (0xF1AB829B) FloatTracks directly via FloatTrack::evaluate (0x14025EED0).
// Works while paused (Pass 6 TimelineEntityUpdater is frozen during Main::m_isPaused) and
// in Live MP (where ClientTimeOfDayGlobalTimeEntity remains on the host clock) without
// mutating TimelineEntity state or firing dynamic weather tracks.
bool EvaluateTodSunAnglesUnchecked(float hours, float* outSunX, float* outSunY) noexcept {
    if (!g_floatTrackEvalVerified.load(std::memory_order_acquire) ||
        outSunX == nullptr || outSunY == nullptr) {
        return false;
    }
    static constexpr size_t kPassOrder[7] = { 6, 2, 0, 1, 5, 8, 7 };
    const auto* updaterTable = reinterpret_cast<const uintptr_t*>(kGlobalClientTimelineUpdaters);
    for (size_t passIdx : kPassOrder) {
        const uintptr_t updater = updaterTable[passIdx];
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            continue;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<const uint8_t* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<const uint8_t* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 256) {
            continue;
        }
        for (auto* it = begin; it < end; ++it) {
            const uint8_t* timelineEnt = *it;
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(timelineEnt)) ||
                *reinterpret_cast<const uintptr_t*>(timelineEnt) != kVtTimelineEntity) {
                continue;
            }
            const auto* rootTrack = *reinterpret_cast<const uint8_t* const*>(timelineEnt + kOffTimelineRootTrack);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rootTrack)) ||
                *reinterpret_cast<const uintptr_t*>(rootTrack) != kVtTimeline) {
                continue;
            }
            void* evalX = nullptr;
            void* evalY = nullptr;
            ScanTimelineTrackForTodSunEvals(rootTrack, 0, &evalX, &evalY);
            if (evalX != nullptr && evalY != nullptr) {
                auto evalFn = reinterpret_cast<FnFloatTrackEvaluate>(kAddrFloatTrackEvaluate);
                const float sx = evalFn(evalX, hours);
                const float sy = evalFn(evalY, hours);
                if (std::isfinite(sx) && std::isfinite(sy)) {
                    *outSunX = sx;
                    *outSunY = sy;
                    return true;
                }
            }
        }
    }
    return false;
}

// Cleanly scrubs or restores a ClientTimeOfDayEntity without ever invoking Frostbite's
// broken setOverrideTime (0x14077D530).
// Returns: -1 = disabled/invalid (ignored), 0 = still streaming target bundles, 1 = target active!
int RunCleanTodControllerSeh(uint8_t* todEnt, float targetHours) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return -1;
    }
    int result = -1;
    bool evaluatedSun = false;
    float evalSunX = 0.0f;
    float evalSunY = 0.0f;
    const float clampedTarget = WrapTodHours(targetHours);
    __try {
        if (*reinterpret_cast<const uintptr_t*>(todEnt) != kVtClientTodEntity) {
            return -1;
        }
        if (todEnt[kOffTodEntEnabled] == 0) {
            return -1;
        }
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return -1;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (entryCount < 2 || entryCount > 64) {
            return -1;
        }

        // Evaluate the live ToD Timeline sun/moon angles for clampedTarget and write them onto
        // ClientTimeOfDayEntity before blendVE stamps them onto both active VE OutdoorLightStates.
        evaluatedSun = EvaluateTodSunAnglesUnchecked(clampedTarget, &evalSunX, &evalSunY);
        if (evaluatedSun) {
            std::memcpy(todEnt + kOffTodEntSunRotationX, &evalSunX, sizeof(float));
            std::memcpy(todEnt + kOffTodEntSunRotationY, &evalSunY, sizeof(float));
        }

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

            // Sync ClientTimeOfDayGlobalTimeEntity in Solo SP only while keeping m_overrideActive == 0.
            // In Live MP, leave ClientTimeOfDayGlobalTimeEntity untouched so the host's replicated clock keeps advancing.
            if (g_todSyncGlobalTime.load(std::memory_order_acquire)) {
                uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
                if (todGlobal != nullptr) {
                    std::memcpy(todGlobal + kOffTodGlobalCurrentTime, &clampedTarget, sizeof(float));
                    todGlobal[kOffTodGlobalOverrideActive] = 0u;
                }
            }

            // Call original blendVE + our NaN sanitizer.
            CallOriginalTodBlendVe(todEnt, wantPrev, wantNext);
            SanitizeTodBlendVeSeh(todEnt, wantPrev, wantNext);
            result = 1;
        } else {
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
            result = 0;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return -1;
    }

    if (result >= 0 && g_todOverrideActive.load(std::memory_order_acquire) &&
        !g_loggedTodSunApplyOnce.exchange(true, std::memory_order_acq_rel)) {
        ru::log::Info(
            "PhotoModeWorld: ToD sun/moon track eval (found=%d, hours=%.2f, sunRotX=%.2f, sunRotY=%.2f).",
            evaluatedSun ? 1 : 0,
            static_cast<double>(clampedTarget),
            static_cast<double>(evalSunX),
            static_cast<double>(evalSunY));
    }
    return result;
}

// ============================================================================
// Weather & Car Wetness SEH Helpers
// ============================================================================

bool ReadWeatherSeh(uint8_t* weatherEnt, float* outRain, float* outSnow, float* outWetness) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(weatherEnt))) {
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

void PumpWeatherEffectsSeh(float currentTodHours) noexcept {
    __try {
        // 1. Pump WeatherQueryEntityUpdater (Pass 0) so WeatherQueryEntity schematic outputs refresh immediately while paused.
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalWeatherQueryUpdater);
        if (ru::seh::IsPlausibleUserPtr(updater)) {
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

uint32_t ReadWeatherPropHashSeh(const void* propNotification) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(propNotification))) {
        return 0u;
    }
    __try {
        return *reinterpret_cast<const uint32_t*>(propNotification);
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return 0u;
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    PumpWeatherEffectsSeh(currentTodHours);
    return count;
}

void ReplayWeatherPropNotificationsSeh(uint32_t dirtyMask, float currentTodHours) noexcept {
    if (dirtyMask == 0u || !static_cast<bool>(*g_hookWeatherOnPropChanged)) {
        return;
    }
    uint8_t* list[16]{};
    const int count = CollectWeatherGlobalEntitiesSeh(list);
    if (count <= 0) {
        return;
    }
    __try {
        for (int i = 0; i < count; ++i) {
            uint8_t* weatherEnt = list[i];
            if ((dirtyMask & 1u) != 0u) {
                uint32_t propHash = kPropWeatherOverideRain;
                g_hookWeatherOnPropChanged->fastcall<void>(weatherEnt, &propHash);
            }
            if ((dirtyMask & 2u) != 0u) {
                uint32_t propHash = kPropWeatherOverideSnow;
                g_hookWeatherOnPropChanged->fastcall<void>(weatherEnt, &propHash);
            }
            if ((dirtyMask & 4u) != 0u) {
                uint32_t propHash = kPropWeatherOverideWetness;
                g_hookWeatherOnPropChanged->fastcall<void>(weatherEnt, &propHash);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    PumpWeatherEffectsSeh(currentTodHours);
}


// ============================================================================
// Live GPU Car Wetness Override (VisualEnvironmentState::m_shaderParams)
// ============================================================================

struct CarWetVeDiagStats {
    uint32_t shaderParamCountBefore = 0;
    uint32_t shaderParamCountAfter  = 0;
    uint32_t upsertedCount          = 0;
    float    carWetness             = 0.0f;
    float    rainIntensity          = 0.0f;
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
        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(existingName)) &&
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

float ReadVanillaVeCarWetnessUnchecked(const uint8_t* veState) noexcept {
    const uint32_t count = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
    if (count > kMaxVeShaderParams) {
        return 0.0f;
    }
    float bestWet = 0.0f;
    const uint8_t* base = veState + kOffVeShaderParams;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = base + static_cast<size_t>(i) * kVeShaderParamStride;
        const char* name = *reinterpret_cast<const char* const*>(entry + kOffVeShaderParamName);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(name))) {
            continue;
        }
        if (AsciiEqualsIgnoreCase(name, "WetCarAmount")) {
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
// Injects live GPU Car Wetness ShaderParams ("WetCarAmount", "rainIntensity") into
// VisualEnvironmentState::m_shaderParams (+0x9A0/+0xEF8) before WorldRenderer copies VEState
// into RenderView, leaving road PlanarReflectionState (+0xCA0) 100% vanilla and untouched.
bool ApplyCarWetnessToVeStateSeh(
    uint8_t* vem,
    bool overrideActive,
    float targetCarWetness,
    float targetRain,
    float* outVanillaCarWetness,
    CarWetVeDiagStats* outDiag) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vem))) {
        return false;
    }
    __try {
        uint8_t* veState = vem + kOffVemActiveState;
        const uint32_t countBefore = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
        if (countBefore > kMaxVeShaderParams) {
            return false;
        }

        if (!overrideActive) {
            if (outVanillaCarWetness != nullptr) {
                *outVanillaCarWetness = ReadVanillaVeCarWetnessUnchecked(veState);
            }
            return false;
        }

        const float w = (std::clamp)(std::isfinite(targetCarWetness) ? targetCarWetness : 0.0f, 0.0f, 1.0f);
        const float r = (std::clamp)(std::isfinite(targetRain) ? targetRain : 0.0f, 0.0f, 1.0f);
        // Vehicle paint/glass shaders compute (external_WetCarAmount.x * external_rainIntensity):
        // - w == 0.0f cleanly dries the car (0 * r == 0) even when rain > 0.
        // - w >  0.0f ensures external_rainIntensity >= w so the car wets cleanly even when rain == 0.
        const float rainIntensity = (w > 0.0f) ? (std::max)(r, w) : r;

        // Static string literals reside in our DLL's read-only .rdata and are hashed (not freed/retained)
        // by WorldRenderer::setupViewShaderParams (0x1406F258A -> 0x1405A9230).
        static constexpr const char kParamWetCarAmount[]  = "WetCarAmount";
        static constexpr const char kParamRainIntensity[] = "rainIntensity";

        uint32_t upserted = 0;
        if (UpsertVeShaderParamUnchecked(veState, kParamWetCarAmount, w))              ++upserted;
        if (UpsertVeShaderParamUnchecked(veState, kParamRainIntensity, rainIntensity)) ++upserted;

        if (outDiag != nullptr) {
            outDiag->shaderParamCountBefore = countBefore;
            outDiag->shaderParamCountAfter  = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
            outDiag->upsertedCount          = upserted;
            outDiag->carWetness             = w;
            outDiag->rainIntensity          = rainIntensity;
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

// ============================================================================
// Driver Visibility SEH Helpers (ClientStaticModelEntity::m_hidden + SpatialEntity::setRenderable)
// ============================================================================

struct DriverScanStats {
    int       hasLocalVehicle     = 0;
    int       driverCompCount     = 0;
    int       driverEntityCount   = 0;
    int       newlyHiddenCount    = 0;
    uintptr_t firstDriverVt       = 0;
    uint8_t   firstVisFlagsBefore = 0;
    uint8_t   firstVisFlagsAfter  = 0;
    uint32_t  firstEntFlagsBefore = 0;
    uint32_t  firstEntFlagsAfter  = 0;
};

bool IsDriverComponentOnLocalCarSeh(void* driverComp, void* localCar) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(driverComp)) ||
        !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(localCar))) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(driverComp) != kVtClientAnimatedDriverComp) {
            return false;
        }
        const uintptr_t col = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(driverComp) + kOffCompCollectionPtr);
        if (!ru::seh::IsPlausibleUserPtr(col)) {
            return false;
        }
        void* ownerEntity = *reinterpret_cast<void* const*>(col);
        return ownerEntity == localCar;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

int CollectLocalPlayerDriversSeh(
    void* outDrivers[kMaxHiddenDrivers],
    int* outHasLocalVehicle,
    int* outDriverCompCount) noexcept {
    void* localCar = GetLocalPlayerVehicleSeh();
    if (outHasLocalVehicle != nullptr) {
        *outHasLocalVehicle = (localCar != nullptr) ? 1 : 0;
    }
    int driverCompCount = 0;
    int driverCount = 0;

    if (localCar != nullptr) {
        __try {
            auto* col = *reinterpret_cast<uint8_t* const*>(
                static_cast<const uint8_t*>(localCar) + kOffEntityComponentCollection);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(col))) {
                const uint8_t compCount = col[0x08];
                for (uint8_t i = 0; i < compCount && driverCount < kMaxHiddenDrivers; ++i) {
                    void* comp = *reinterpret_cast<void* const*>(
                        col + 0x10 + static_cast<size_t>(i) * 0x10 + 0x08);
                    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(comp))) {
                        continue;
                    }
                    if (*reinterpret_cast<const uintptr_t*>(comp) != kVtClientAnimatedDriverComp) {
                        continue;
                    }
                    ++driverCompCount;
                    const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(
                        static_cast<const uint8_t*>(comp) + kOffDriverWeakEntitySlot);
                    if (!ru::seh::IsPlausibleUserPtr(weakSlot)) {
                        continue;
                    }
                    const uintptr_t weakToken = *reinterpret_cast<const uintptr_t*>(weakSlot);
                    if (weakToken < 8ULL || !ru::seh::IsPlausibleUserPtr(weakToken - 8ULL)) {
                        continue;
                    }
                    void* driverEnt = reinterpret_cast<void*>(weakToken - 8ULL);
                    bool duplicate = false;
                    for (int d = 0; d < driverCount; ++d) {
                        if (outDrivers[d] == driverEnt) {
                            duplicate = true;
                            break;
                        }
                    }
                    if (!duplicate) {
                        outDrivers[driverCount++] = driverEnt;
                    }
                }
            }
        } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        }
    }
    if (outDriverCompCount != nullptr) {
        *outDriverCompCount = driverCompCount;
    }
    return driverCount;
}

bool HideSingleDriverEntitySeh(
    uint8_t* driverEnt,
    DriverScanStats* ioStats,
    HiddenDriverEntry* outEntry) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(driverEnt)) || outEntry == nullptr) {
        return false;
    }
    __try {
        const uintptr_t entVt = *reinterpret_cast<const uintptr_t*>(driverEnt);
        const bool isStaticModel = (entVt == kVtClientStaticModelEntity || entVt == kVtClientLadderEntity);
        const uint8_t beforeVis = isStaticModel ? driverEnt[kOffStatModelVisFlags] : 0u;
        const uint32_t beforeFlags = *reinterpret_cast<const uint32_t*>(driverEnt + kOffEntityFlags);

        HiddenDriverEntry entry{};
        entry.driverEntity = driverEnt;
        entry.entityVtable = entVt;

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
                             (entry.clearedRenderable != 0u);
        if (changed) {
            *outEntry = entry;
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

int HideLocalDriversSeh(
    HiddenDriverEntry outEntries[kMaxHiddenDrivers],
    DriverScanStats* outStats,
    int maxToHide) noexcept {
    void* drivers[kMaxHiddenDrivers]{};
    DriverScanStats stats{};
    stats.driverEntityCount = CollectLocalPlayerDriversSeh(
        drivers, &stats.hasLocalVehicle, &stats.driverCompCount);

    const int limit = (std::min)(maxToHide, kMaxHiddenDrivers);
    int hiddenCount = 0;
    if (limit > 0) {
        for (int di = 0; di < stats.driverEntityCount && hiddenCount < limit; ++di) {
            HiddenDriverEntry entry{};
            if (HideSingleDriverEntitySeh(
                    static_cast<uint8_t*>(drivers[di]),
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
    void* const liveDrivers[kMaxHiddenDrivers],
    int liveDriverCount) noexcept {
    bool driverAlive = false;
    for (int d = 0; d < liveDriverCount; ++d) {
        if (liveDrivers[d] == entry.driverEntity) {
            driverAlive = true;
            break;
        }
    }
    if (!driverAlive || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entry.driverEntity))) {
        return false;
    }
    const uintptr_t entVt = *reinterpret_cast<const uintptr_t*>(entry.driverEntity);
    return entVt == entry.entityVtable;
}

bool RestoreSingleDriverSeh(
    const HiddenDriverEntry& e,
    void* const liveDrivers[kMaxHiddenDrivers],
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
        return restoredAny;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

int PruneStaleHiddenDriversSeh(
    HiddenDriverEntry entries[kMaxHiddenDrivers],
    int count,
    void* const liveDrivers[kMaxHiddenDrivers],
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
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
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
    void* liveDrivers[kMaxHiddenDrivers]{};
    const int liveDriverCount = CollectLocalPlayerDriversSeh(
        liveDrivers, nullptr, nullptr);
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
    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) &&
        end > begin && ((end - begin) % 0x10) == 0 && ((end - begin) / 0x10) <= 64) {
        for (uint8_t* it = begin; it < end; it += 0x10) {
            if (it[0x08] != 0) {
                void* sub = *reinterpret_cast<void* const*>(it);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(sub))) {
                    fireSubOff(sub, eventHash);
                }
            }
        }
    }
}

void SetHeadlightsEventRaw(uint8_t* lc, bool wantOn) noexcept {
    if (wantOn && lc[kOffLightFlagHeadlights] == 0u) {
        reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn)(lc, kEvHeadlightsOn);
        lc[kOffLightFlagHeadlights] = 1u;
    } else if (!wantOn && lc[kOffLightFlagHeadlights] != 0u) {
        FireLightOffWithSubComps(lc, kEvHeadlightsOff);
        lc[kOffLightFlagHeadlights] = 0u;
    }
}

void SetTailLightsEventRaw(uint8_t* lc, bool wantOn) noexcept {
    if (wantOn && lc[kOffLightFlagTailLights] == 0u) {
        reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn)(lc, kEvTailLightsOn);
        lc[kOffLightFlagTailLights] = 1u;
    } else if (!wantOn && lc[kOffLightFlagTailLights] != 0u) {
        FireLightOffWithSubComps(lc, kEvTailLightsOff);
        lc[kOffLightFlagTailLights] = 0u;
    }
}

void SetBrakeLightsEventRaw(uint8_t* lc, bool wantOn) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    if (wantOn && lc[kOffLightFlagBrakeLights] == 0u) {
        fireOn(lc, kEvBrakeLightsOn);
        fireOn(lc, kEvBrakeLightsLeftOn);
        fireOn(lc, kEvBrakeLightsRightOn);
        lc[kOffLightFlagBrakeLights] = 1u;
    } else if (!wantOn && lc[kOffLightFlagBrakeLights] != 0u) {
        fireOn(lc, kEvBrakeLightsOff);
        fireOn(lc, kEvBrakeLightsLeftOff);
        fireOn(lc, kEvBrakeLightsRightOff);
        lc[kOffLightFlagBrakeLights] = 0u;
    }
}

void SetReverseFlaresEventRaw(uint8_t* lc, bool wantL, bool wantR) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    if (wantL && lc[kOffLightFlagReverseL] == 0u) {
        fireOn(lc, kEvReverseFlareLeftOn);
        lc[kOffLightFlagReverseL] = 1u;
    } else if (!wantL && lc[kOffLightFlagReverseL] != 0u) {
        fireOn(lc, kEvReverseFlareLeftOff);
        lc[kOffLightFlagReverseL] = 0u;
    }
    if (wantR && lc[kOffLightFlagReverseR] == 0u) {
        fireOn(lc, kEvReverseFlareRightOn);
        lc[kOffLightFlagReverseR] = 1u;
    } else if (!wantR && lc[kOffLightFlagReverseR] != 0u) {
        fireOn(lc, kEvReverseFlareRightOff);
        lc[kOffLightFlagReverseR] = 0u;
    }
}

void SetSirenBarEventRaw(uint8_t* lc, int idx, bool wantOn) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    uint8_t& flag = lc[kOffLightFlagSirenBarBase + static_cast<size_t>(idx)];
    if (wantOn && flag == 0u) {
        fireOn(lc, kEvSirenBarOn[idx]);
        flag = 1u;
    } else if (!wantOn && flag != 0u) {
        fireOn(lc, kEvSirenBarOff[idx]);
        flag = 0u;
    }
}

void SetSirenBlinkersEventRaw(uint8_t* lc, bool wantL, bool wantR) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    if (wantL && lc[kOffLightFlagSirenBlinkerL] == 0u) {
        fireOn(lc, kEvSirenBlinkerLOn);
        lc[kOffLightFlagSirenBlinkerL] = 1u;
    } else if (!wantL && lc[kOffLightFlagSirenBlinkerL] != 0u) {
        fireOn(lc, kEvSirenBlinkerLOff);
        lc[kOffLightFlagSirenBlinkerL] = 0u;
    }
    if (wantR && lc[kOffLightFlagSirenBlinkerR] == 0u) {
        fireOn(lc, kEvSirenBlinkerROn);
        lc[kOffLightFlagSirenBlinkerR] = 1u;
    } else if (!wantR && lc[kOffLightFlagSirenBlinkerR] != 0u) {
        fireOn(lc, kEvSirenBlinkerROff);
        lc[kOffLightFlagSirenBlinkerR] = 0u;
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
        out->inputHeadlights   = lc[kOffLightInputHeadlights];
        out->inputTailLights   = lc[kOffLightInputTailLights];
        out->isBraking         = lc[kOffLightIsBraking];
        uint8_t* copComp       = *reinterpret_cast<uint8_t* const*>(lc + kOffLightCopComponent);
        out->copSirensActive   = ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(copComp))
                                     ? copComp[kOffCopSirensActive]
                                     : 0u;
        out->flagHeadlights    = lc[kOffLightFlagHeadlights];
        out->flagTailLights    = lc[kOffLightFlagTailLights];
        out->flagBrakeLights   = lc[kOffLightFlagBrakeLights];
        out->flagReverseL      = lc[kOffLightFlagReverseL];
        out->flagReverseR      = lc[kOffLightFlagReverseR];
        for (int i = 0; i < 4; ++i) {
            out->flagSirenBar[i] = lc[kOffLightFlagSirenBarBase + static_cast<size_t>(i)];
        }
        out->flagSirenBlinkerR = lc[kOffLightFlagSirenBlinkerR];
        out->flagSirenBlinkerL = lc[kOffLightFlagSirenBlinkerL];
        out->valid = true;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        out->valid = false;
        return false;
    }
}

void ApplyLightsToCompSeh(
    uint8_t* lc,
    const LightSnapshot* snap,
    const PhotoModeWorldState* st,
    const PhotoModeWorldState* prevSt,
    bool restoreOnly) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(lc)) || snap == nullptr || !snap->valid) {
        return;
    }
    __try {
        auto writeFloat = reinterpret_cast<FnProxyWriterFloatAssign>(kAddrProxyWriterFloatAssign);
        auto writeVec4  = reinterpret_cast<FnProxyWriterVec4Assign>(kAddrProxyWriterVec4Assign);

        float tailBrake = 0.0f;
        alignas(16) float mainLights[4]{};
        alignas(16) float blinkers[4]{};
        alignas(16) float sirens[4]{};
        alignas(16) float onOff[4]{};

        if (restoreOnly || st == nullptr) {
            tailBrake = snap->tailBrakeIntensity;
            std::memcpy(mainLights, snap->carLightsMain,     16);
            std::memcpy(blinkers,   snap->carLightsBlinkers, 16);
            std::memcpy(sirens,     snap->sirens,            16);
            std::memcpy(onOff,      snap->onOff,             16);

            writeFloat(lc + kOffLightTailBrakeWriter, &tailBrake);
            writeVec4(lc + kOffLightMainWriter,       mainLights);
            writeVec4(lc + kOffLightBlinkersWriter,   blinkers);
            writeVec4(lc + kOffLightSirensWriter,     sirens);
            writeVec4(lc + kOffLightOnOffWriter,      onOff);

            SetHeadlightsEventRaw(lc, snap->flagHeadlights != 0u);
            SetTailLightsEventRaw(lc, snap->flagTailLights != 0u);
            SetBrakeLightsEventRaw(lc, snap->flagBrakeLights != 0u);
            SetReverseFlaresEventRaw(lc, snap->flagReverseL != 0u, snap->flagReverseR != 0u);
            for (int i = 0; i < 4; ++i) {
                SetSirenBarEventRaw(lc, i, snap->flagSirenBar[i] != 0u);
            }
            SetSirenBlinkersEventRaw(lc, snap->flagSirenBlinkerL != 0u, snap->flagSirenBlinkerR != 0u);

            lc[kOffLightInputHeadlights] = snap->inputHeadlights;
            lc[kOffLightInputTailLights] = snap->inputTailLights;
            lc[kOffLightIsBraking]       = snap->isBraking;
            return;
        }

        // Start from the component's current live state so untouched Auto channels
        // are never overwritten with stale entry-time snapshots in Live mode.
        std::memcpy(&tailBrake, lc + kOffLightTailBrakeWriter + 0x18u, sizeof(float));
        std::memcpy(mainLights, lc + kOffLightMainWriter      + 0x20u, 16);
        std::memcpy(blinkers,   lc + kOffLightBlinkersWriter  + 0x20u, 16);
        std::memcpy(sirens,     lc + kOffLightSirensWriter    + 0x20u, 16);
        std::memcpy(onOff,      lc + kOffLightOnOffWriter     + 0x20u, 16);

        bool wantHeadlights    = (lc[kOffLightFlagHeadlights] != 0u);
        bool wantTailLights    = (lc[kOffLightFlagTailLights] != 0u);
        bool wantBrakes        = (lc[kOffLightFlagBrakeLights] != 0u);
        bool wantRevL          = (lc[kOffLightFlagReverseL] != 0u);
        bool wantRevR          = (lc[kOffLightFlagReverseR] != 0u);
        bool wantSirenBar[4]{};
        for (int i = 0; i < 4; ++i) {
            wantSirenBar[i] = (lc[kOffLightFlagSirenBarBase + static_cast<size_t>(i)] != 0u);
        }
        bool wantSirenBlinkerL = (lc[kOffLightFlagSirenBlinkerL] != 0u);
        bool wantSirenBlinkerR = (lc[kOffLightFlagSirenBlinkerR] != 0u);

        const bool headReturnedAuto  = (prevSt != nullptr && prevSt->headlightsMode != 0 && st->headlightsMode == 0);
        const bool brakeReturnedAuto = (prevSt != nullptr && prevSt->brakeLightsMode != 0 && st->brakeLightsMode == 0);
        const bool hazReturnedAuto   = (prevSt != nullptr && prevSt->hazardsMode != 0 && st->hazardsMode == 0);
        const bool sirenReturnedAuto = (prevSt != nullptr && prevSt->sirensMode != 0 && st->sirensMode == 0);

        if (headReturnedAuto) {
            wantHeadlights = (snap->flagHeadlights != 0u);
            mainLights[0]  = snap->carLightsMain[0];
        }
        if (brakeReturnedAuto) {
            wantBrakes     = (snap->flagBrakeLights != 0u);
            wantTailLights = (snap->flagTailLights != 0u);
            mainLights[1]  = snap->carLightsMain[1];
            mainLights[2]  = snap->carLightsMain[2];
            tailBrake      = snap->tailBrakeIntensity;
        }
        if (hazReturnedAuto) {
            blinkers[0] = snap->carLightsBlinkers[0];
            blinkers[1] = snap->carLightsBlinkers[1];
        }

        const bool isCop = ru::seh::IsPlausibleUserPtr(
            reinterpret_cast<uintptr_t>(*reinterpret_cast<void* const*>(lc + kOffLightCopComponent)));
        if (isCop && sirenReturnedAuto) {
            std::memcpy(sirens, snap->sirens, 16);
            std::memcpy(onOff,  snap->onOff,  16);
            for (int i = 0; i < 4; ++i) {
                wantSirenBar[i] = (snap->flagSirenBar[i] != 0u);
            }
            wantSirenBlinkerL = (snap->flagSirenBlinkerL != 0u);
            wantSirenBlinkerR = (snap->flagSirenBlinkerR != 0u);
            if (st->hazardsMode == 0) {
                blinkers[0] = snap->carLightsBlinkers[0];
                blinkers[1] = snap->carLightsBlinkers[1];
            }
            if (snap->copSirensActive != 0u) {
                blinkers[2] = snap->carLightsBlinkers[2];
                blinkers[3] = snap->carLightsBlinkers[3];
                wantRevL    = (snap->flagReverseL != 0u);
                wantRevR    = (snap->flagReverseR != 0u);
            }
        }

        // 1. Headlights (CS_Light_High computes saturate((1 - TOD_Weather.x) + CarLightsMain.x),
        //    so -1.0f cleanly turns off emissives at both Day and Night, and +1.0f forces them on).
        if (st->headlightsMode == 1) {
            wantHeadlights = true;
            mainLights[0]  = 1.0f;
        } else if (st->headlightsMode == 2) {
            wantHeadlights = false;
            mainLights[0]  = -1.0f;
        }

        // 2. Brake Lights & Running Taillights (CarLightsMain.y = Left Brake, .z = Right Brake;
        //    +0x33A = BrakeLights_*_Start/Stop, +0x339 = TailLights_Start/Stop).
        if (st->brakeLightsMode == 1) {
            wantBrakes     = true;
            wantTailLights = false;
            mainLights[1]  = 1.0f;
            mainLights[2]  = 1.0f;
            tailBrake      = 2.0f; // Full brake intensity (verified @ 0x1408215D0)
        } else if (st->brakeLightsMode == 2) {
            wantBrakes    = false;
            mainLights[1] = 0.0f;
            mainLights[2] = 0.0f;
            if (st->headlightsMode == 2) {
                wantTailLights = false;
                tailBrake      = 0.0f;
            } else {
                wantTailLights = (st->headlightsMode == 1) ||
                                 (snap->flagTailLights != 0u) ||
                                 (snap->inputTailLights != 0u) ||
                                 (snap->flagBrakeLights != 0u);
                tailBrake = wantTailLights ? 0.25f : 0.0f;
            }
        } else {
            // Brake Lights = Auto: keep running taillights consistent with Headlights override when not braking.
            if (wantBrakes) {
                wantTailLights = false;
                tailBrake      = 2.0f;
            } else if (st->headlightsMode == 1) {
                wantTailLights = true;
                if (tailBrake < 0.25f) {
                    tailBrake = 0.25f;
                }
            } else if (st->headlightsMode == 2) {
                wantTailLights = false;
                tailBrake      = 0.0f;
            } else if (headReturnedAuto) {
                wantTailLights = (snap->flagTailLights != 0u);
                tailBrake      = wantTailLights ? 0.25f : 0.0f;
            }
        }

        // 3. Cop Sirens (CS_CopLight_High computes intensity = (1 - RedBlueWhite.x/y) * 800.0,
        //    so RedBlueWhite (+0x240) = 0 gives full 800 HDR brightness and OnOff (+0x280) = 1 lights all 4 banks;
        //    plus all 4 dynamic roof lightbar event pairs (+0x33F..+0x342) and cop wig-wags (+0x343/+0x344)).
        if (isCop) {
            if (st->sirensMode == 1) {
                sirens[0] = 0.0f; sirens[1] = 0.0f; sirens[2] = 0.0f; sirens[3] = 0.0f;
                onOff[0]  = 1.0f; onOff[1]  = 1.0f; onOff[2]  = 1.0f; onOff[3]  = 1.0f;
                for (int i = 0; i < 4; ++i) {
                    wantSirenBar[i] = true;
                }
                wantSirenBlinkerL = true;
                wantSirenBlinkerR = true;
                if (st->hazardsMode == 0) {
                    blinkers[0] = 1.0f;
                    blinkers[1] = 1.0f;
                }
            } else if (st->sirensMode == 2) {
                sirens[0] = 0.0f; sirens[1] = 0.0f; sirens[2] = 0.0f; sirens[3] = 0.0f;
                onOff[0]  = 0.0f; onOff[1]  = 0.0f; onOff[2]  = 0.0f; onOff[3]  = 0.0f;
                for (int i = 0; i < 4; ++i) {
                    wantSirenBar[i] = false;
                }
                wantSirenBlinkerL = false;
                wantSirenBlinkerR = false;
                if (st->hazardsMode == 0) {
                    blinkers[0] = 0.0f;
                    blinkers[1] = 0.0f;
                }
                if (snap->copSirensActive != 0u) {
                    blinkers[2] = 0.0f;
                    blinkers[3] = 0.0f;
                    wantRevL    = false;
                    wantRevR    = false;
                }
            }
        }

        // 4. Hazard Lights (CS_Light_High: CarLightsBlinkers.x/.y = Left/Right amber blinkers;
        //    never touches .z/.w white reverse lights or Reverse_Flare events).
        if (st->hazardsMode == 1) {
            blinkers[0] = 1.0f;
            blinkers[1] = 1.0f;
        } else if (st->hazardsMode == 2) {
            blinkers[0] = 0.0f;
            blinkers[1] = 0.0f;
        }

        // Synchronously push emissive shader parameters via ProxyPropertyWriters.
        writeFloat(lc + kOffLightTailBrakeWriter, &tailBrake);
        writeVec4(lc + kOffLightMainWriter,       mainLights);
        writeVec4(lc + kOffLightBlinkersWriter,   blinkers);
        writeVec4(lc + kOffLightSirensWriter,     sirens);
        writeVec4(lc + kOffLightOnOffWriter,      onOff);

        // Toggle dynamic ClientSpotLightEntity / point light / flare component events cleanly.
        SetHeadlightsEventRaw(lc, wantHeadlights);
        SetTailLightsEventRaw(lc, wantTailLights);
        SetBrakeLightsEventRaw(lc, wantBrakes);
        SetReverseFlaresEventRaw(lc, wantRevL, wantRevR);
        for (int i = 0; i < 4; ++i) {
            SetSirenBarEventRaw(lc, i, wantSirenBar[i]);
        }
        SetSirenBlinkersEventRaw(lc, wantSirenBlinkerL, wantSirenBlinkerR);
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

void RunLiveLightPostPhysicsSyncSeh(
    void* self,
    const fb::UpdateInfo* updateInfo,
    void* player,
    int hm,
    int bm,
    int zm,
    int sm) noexcept {
    __try {
        auto* lc = static_cast<uint8_t*>(self);
        const uint8_t origHeadIn    = lc[kOffLightInputHeadlights];
        const uint8_t origTailIn    = lc[kOffLightInputTailLights];
        const uint8_t prevIsBraking = lc[kOffLightIsBraking];
        uint8_t* copComp            = *reinterpret_cast<uint8_t* const*>(lc + kOffLightCopComponent);
        const bool hasCop           = ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(copComp));
        const uint8_t origCopSiren  = hasCop ? copComp[kOffCopSirensActive] : 0u;

        // Pre-orig: feed overridden inputs directly into vanilla postPhysicsSync so untouched
        // Auto channels keep running natively and Cop Sirens = On runs real live strobing.
        if (hm == 1) {
            lc[kOffLightInputHeadlights] = 1u;
        } else if (hm == 2) {
            lc[kOffLightInputHeadlights] = 0u;
        }

        if (hasCop) {
            if (sm == 1) {
                copComp[kOffCopSirensActive] = 1u;
            } else if (sm == 2) {
                copComp[kOffCopSirensActive] = 0u;
            }
        }

        const bool maskBrakes        = (bm != 0);
        const uint8_t savedTailFlag  = lc[kOffLightFlagTailLights];
        const uint8_t savedBrakeFlag = lc[kOffLightFlagBrakeLights];
        if (bm == 1) {
            lc[kOffLightInputTailLights] = 0u;
            lc[kOffLightFlagTailLights]  = 0u;
            lc[kOffLightFlagBrakeLights] = prevIsBraking;
        } else if (bm == 2) {
            const uint8_t desiredTailIn  = (hm == 2) ? 0u : ((hm == 1) ? 1u : origTailIn);
            lc[kOffLightInputTailLights] = desiredTailIn;
            lc[kOffLightFlagTailLights]  = (desiredTailIn != 0u && prevIsBraking == 0u) ? 1u : 0u;
            lc[kOffLightFlagBrakeLights] = prevIsBraking;
        } else if (hm == 2) {
            lc[kOffLightInputTailLights] = 0u;
        } else if (hm == 1) {
            lc[kOffLightInputTailLights] = 1u;
        }

        g_hookLightPostPhysSync->fastcall<void>(self, updateInfo, player);

        const uint8_t curIsBraking = lc[kOffLightIsBraking];

        // Restore transient input mutations so vanilla game state is never corrupted.
        lc[kOffLightInputHeadlights] = origHeadIn;
        lc[kOffLightInputTailLights] = (curIsBraking != prevIsBraking)
                                           ? ((curIsBraking != 0u) ? 0u : 1u)
                                           : origTailIn;
        if (hasCop) {
            copComp[kOffCopSirensActive] = origCopSiren;
        }

        // If physical braking did not change this tick, orig fired zero brake/tail events;
        // restore our tracked flags before reconciling forced brake/taillight state.
        if (maskBrakes && curIsBraking == prevIsBraking) {
            lc[kOffLightFlagTailLights]  = savedTailFlag;
            lc[kOffLightFlagBrakeLights] = savedBrakeFlag;
        }

        auto writeFloat = reinterpret_cast<FnProxyWriterFloatAssign>(kAddrProxyWriterFloatAssign);
        auto writeVec4  = reinterpret_cast<FnProxyWriterVec4Assign>(kAddrProxyWriterVec4Assign);

        if (hm == 2 || bm != 0) {
            alignas(16) float mainLights[4]{};
            std::memcpy(mainLights, lc + kOffLightMainWriter + 0x20u, 16);
            if (hm == 2) {
                mainLights[0] = -1.0f; // Defeat night shader (1 - TOD_Weather.x) + CarLightsMain.x
            }
            if (bm == 1) {
                mainLights[1] = 1.0f;
                mainLights[2] = 1.0f;
                const float fullBrake = 2.0f;
                writeFloat(lc + kOffLightTailBrakeWriter, &fullBrake);
                SetTailLightsEventRaw(lc, false);
                SetBrakeLightsEventRaw(lc, true);
            } else if (bm == 2) {
                mainLights[1] = 0.0f;
                mainLights[2] = 0.0f;
                const bool wantTail = (hm != 2) &&
                                      ((hm == 1) || (origTailIn != 0u) || (prevIsBraking != 0u) || (curIsBraking != 0u));
                const float tailVal = wantTail ? 0.25f : 0.0f;
                writeFloat(lc + kOffLightTailBrakeWriter, &tailVal);
                SetBrakeLightsEventRaw(lc, false);
                SetTailLightsEventRaw(lc, wantTail);
            }
            writeVec4(lc + kOffLightMainWriter, mainLights);
        }

        if (zm != 0) {
            alignas(16) float blinkers[4]{};
            std::memcpy(blinkers, lc + kOffLightBlinkersWriter + 0x20u, 16);
            const float hazVal = (zm == 1) ? 1.0f : 0.0f;
            blinkers[0] = hazVal;
            blinkers[1] = hazVal;
            writeVec4(lc + kOffLightBlinkersWriter, blinkers);
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

// ============================================================================
// Active Aero SEH Helpers (Pause-Safe Multi-Component + SequenceEntity Pump)
// ============================================================================

int CollectComponentsByVtableSeh(
    void* entity,
    uintptr_t expectedVtable,
    void* outComps[kMaxAeroComps],
    int maxComps) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entity)) || outComps == nullptr || maxComps <= 0) {
        return 0;
    }
    int found = 0;
    __try {
        auto* col = *reinterpret_cast<uint8_t* const*>(
            static_cast<const uint8_t*>(entity) + kOffEntityComponentCollection);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(col))) {
            return 0;
        }
        const uint8_t count = col[0x08];
        for (uint8_t i = 0; i < count && found < maxComps; ++i) {
            const uint8_t* entry = col + 0x10 + static_cast<size_t>(i) * 0x10;
            void* comp = *reinterpret_cast<void* const*>(entry + 0x08);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(comp))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(comp) == expectedVtable) {
                outComps[found++] = comp;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return found;
}

void* ReadCarEntityBusSeh(void* car) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(car))) {
        return nullptr;
    }
    __try {
        const uintptr_t bus = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(car) + kOffSpatialEntityBus);
        return ru::seh::IsPlausibleUserPtr(bus) ? reinterpret_cast<void*>(bus) : nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

float ReadAnimMaxWingMovementSeh(void* animComp) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(animComp))) {
        return 1.0f;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(animComp) != kVtClientAnimationComp) {
            return 1.0f;
        }
        const uintptr_t dataPtr = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(animComp) + kOffAnimData);
        if (!ru::seh::IsPlausibleUserPtr(dataPtr)) {
            return 1.0f;
        }
        float maxWing = 1.0f;
        std::memcpy(&maxWing, reinterpret_cast<const uint8_t*>(dataPtr) + kOffAnimDataMaxWingMovement, sizeof(float));
        if (!std::isfinite(maxWing) || maxWing <= 0.0f) {
            return 1.0f;
        }
        return (std::clamp)(maxWing, 0.0f, 1.0f);
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return 1.0f;
    }
}

int SnapshotVehicleValueTrackersSeh(void* carBus, AeroSnapshot* out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(carBus)) || out == nullptr) {
        return 0;
    }
    int count = 0;
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalClientValTrackUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return 0;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 4096) {
            return 0;
        }
        for (auto* it = begin; it < end && count < kMaxAeroTrackers; ++it) {
            auto* ent = static_cast<uint8_t*>(*it);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(ent))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(ent) != kVtValueTrackingEntity) {
                continue;
            }
            if (*reinterpret_cast<void* const*>(ent + kOffEntityBus) != carBus) {
                continue;
            }
            float curVal = 0.0f;
            std::memcpy(&curVal, ent + kOffValTrackCurrentVal, sizeof(float));
            out->trackerAddrs[count]      = reinterpret_cast<uintptr_t>(ent);
            out->trackerOrigValues[count] = std::isfinite(curVal) ? curVal : 0.0f;
            ++count;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    out->trackerCount = count;
    return count;
}

bool SnapshotAeroSeh(void* car, AeroSnapshot* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    *out = AeroSnapshot{};
    void* comps[kMaxAeroComps]{};
    const int compCount = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, comps, kMaxAeroComps);
    if (compCount <= 0) {
        return false;
    }
    void* carBus = ReadCarEntityBusSeh(car);
    __try {
        out->vehicleAddr    = reinterpret_cast<uintptr_t>(car);
        out->vehicleBusAddr = reinterpret_cast<uintptr_t>(carBus);
        out->compCount      = compCount;
        for (int i = 0; i < compCount; ++i) {
            out->animCompAddrs[i] = reinterpret_cast<uintptr_t>(comps[i]);
            std::memcpy(
                out->values[i],
                static_cast<const uint8_t*>(comps[i]) + kOffAnimAeroBackingFloats,
                sizeof(out->values[i]));
        }
        out->valid = true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        *out = AeroSnapshot{};
        return false;
    }
    if (carBus != nullptr) {
        (void)SnapshotVehicleValueTrackersSeh(carBus, out);
    }
    return true;
}

bool WriteAeroValuesToCompSeh(void* animComp, const float values[8]) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(animComp)) || values == nullptr) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(animComp) != kVtClientAnimationComp) {
            return false;
        }
        auto* compBytes = static_cast<uint8_t*>(animComp);
        // 1. Write all 8 backing floats (+0x2C8..+0x2E4) immediately.
        std::memcpy(compBytes + kOffAnimAeroBackingFloats, values, 8 * sizeof(float));

        // 2. Synchronously push all 8 ProxyPropertyWriter<float> outputs (+0x188..+0x2A0, stride 0x28)
        //    so downstream SequenceEntity::ExternalTime / MathOpEntity / ClampEntity receive them
        //    immediately even while Main::m_isPaused == true or EnableVehicleAndCamera == false.
        auto writeFloat = reinterpret_cast<FnProxyWriterFloatAssign>(kAddrProxyWriterFloatAssign);
        for (size_t i = 0; i < 8; ++i) {
            uint8_t* writer = compBytes + kOffAnimAeroWritersBase + i * kAnimAeroWriterStride;
            const uintptr_t proxySource = *reinterpret_cast<const uintptr_t*>(writer + 0x08);
            if (ru::seh::IsPlausibleUserPtr(proxySource)) {
                writeFloat(writer, &values[i]);
            } else {
                std::memcpy(writer + 0x18, &values[i], sizeof(float));
                void* cacheData = *reinterpret_cast<void* const*>(writer + 0x20);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cacheData))) {
                    PublishFloatCacheData(cacheData, values[i]);
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
    // 3. Synchronize DriverAndAero's SideTable prev history immediately so unpausing never
    //    lerps back toward stale pre-Photo-Mode aero values.
    ru::interp::SyncActiveAeroHistory(animComp, values);
    return true;
}

int SyncVehicleValueTrackersSeh(void* carBus, const AeroSnapshot* restoreSnap) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(carBus))) {
        return 0;
    }
    if (restoreSnap == nullptr && !g_valTrackHelpersVerified.load(std::memory_order_acquire)) {
        return 0;
    }
    int updated = 0;
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalClientValTrackUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return 0;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 4096) {
            return 0;
        }
        auto getBusInfo = reinterpret_cast<FnGetBusInfo>(kAddrGetBusInfo);
        auto getTarget  = reinterpret_cast<FnValTrackGetTargetProp>(kAddrValTrackGetTargetProp);
        auto propGetPtr = reinterpret_cast<FnPropGetPtr>(kAddrPropGetPtr);

        for (auto* it = begin; it < end; ++it) {
            auto* ent = static_cast<uint8_t*>(*it);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(ent))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(ent) != kVtValueTrackingEntity) {
                continue;
            }
            if (*reinterpret_cast<void* const*>(ent + kOffEntityBus) != carBus) {
                continue;
            }

            float newVal = 0.0f;
            bool hasVal = false;
            if (restoreSnap != nullptr) {
                const uintptr_t entAddr = reinterpret_cast<uintptr_t>(ent);
                for (int i = 0; i < restoreSnap->trackerCount; ++i) {
                    if (restoreSnap->trackerAddrs[i] == entAddr) {
                        newVal = restoreSnap->trackerOrigValues[i];
                        hasVal = true;
                        break;
                    }
                }
            } else {
                void* entData = *reinterpret_cast<void* const*>(ent + kOffEntityData);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entData))) {
                    uint8_t busInfo[32]{};
                    uint8_t propRef[16]{};
                    getBusInfo(carBus, busInfo);
                    void* refPtr = getTarget(entData, propRef, busInfo);
                    const void* valPtr = propGetPtr(refPtr, reinterpret_cast<const void*>(kTiFloat32));
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(valPtr))) {
                        std::memcpy(&newVal, valPtr, sizeof(float));
                        if (std::isfinite(newVal)) {
                            hasVal = true;
                        }
                    }
                }
            }

            if (!hasVal) {
                continue;
            }

            std::memcpy(ent + kOffValTrackCurrentVal, &newVal, sizeof(float));
            void* outCache = *reinterpret_cast<void* const*>(ent + kOffValTrackOutCache);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outCache))) {
                PublishFloatCacheData(outCache, newVal);
            }
            ++updated;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return updated;
}

int PumpVehicleAeroSequencesSeh(void* carBus) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(carBus)) ||
        !g_seqUpdateSingleVerified.load(std::memory_order_acquire)) {
        return 0;
    }
    int updated = 0;
    __try {
        auto updateSingle = reinterpret_cast<FnSeqUpdateSingle>(kAddrSeqUpdateSingle);
        const auto* updaters = reinterpret_cast<const uintptr_t*>(kGlobalClientSeqUpdaters);
        for (int pass = 0; pass < 9; ++pass) {
            const uintptr_t updater = updaters[pass];
            if (!ru::seh::IsPlausibleUserPtr(updater)) {
                continue;
            }
            const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
                end <= begin || (end - begin) > 4096) {
                continue;
            }
            for (auto* it = begin; it < end; ++it) {
                auto* seq = static_cast<uint8_t*>(*it);
                if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(seq))) {
                    continue;
                }
                if (*reinterpret_cast<const uintptr_t*>(seq) != kVtSequenceEntity) {
                    continue;
                }
                if (*reinterpret_cast<void* const*>(seq + kOffEntityBus) != carBus) {
                    continue;
                }
                const auto* extTimePtr = *reinterpret_cast<const float* const*>(seq + kOffSeqExternalTimePtr);
                if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(extTimePtr))) {
                    continue;
                }
                const float extTime = *extTimePtr;
                if (!std::isfinite(extTime)) {
                    continue;
                }
                float prevTime = 0.0f;
                std::memcpy(&prevTime, seq + kOffSeqCurrentTime, sizeof(float));
                if (!std::isfinite(prevTime)) {
                    prevTime = 0.0f;
                }
                // Passing curTime > targetTime forces SequenceEntity::updateSingle to reset track
                // cursors before evaluating *ExternalTime (0x14024116E..0x140241211), and
                // fireEvents=false prevents any stop-command or audio/gameplay event side effects.
                const float curTimeArg = (extTime <= prevTime) ? (prevTime + 1e-4f) : prevTime;
                updateSingle(seq, extTime, curTimeArg, false);
                ++updated;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return updated;
}

void BuildAeroValuesForMode(int aeroMode, float maxWing, float outValues[8]) noexcept {
    const float clampedMax = std::isfinite(maxWing) ? (std::clamp)(maxWing, 0.0f, 1.0f) : 1.0f;
    if (aeroMode == 1) {
        // Retracted: all 8 channels 0.0f
        for (int i = 0; i < 8; ++i) {
            outValues[i] = 0.0f;
        }
    } else if (aeroMode == 2) {
        // Deployed (High-Speed Wing Up, Airbrake Flat): respects per-car AnimationComponentData::MaxWingMovement
        // (0.50f on MP4-12C & Pagani Huayra where AirbrakeSimplePlusHighSpeed drives 0..0.5 wing, 0.5..1.0 airbrake).
        outValues[0] = clampedMax; // highSpeedWingMovement
        outValues[1] = 1.0f;       // highSpeedWingMovementSimple
        outValues[2] = 0.0f;       // airbrakeMovement
        outValues[3] = 0.0f;       // airbrakeMovementSimple
        outValues[4] = 1.0f;       // airbrakeSimplePlusHighSpeedSimple
        outValues[5] = clampedMax; // airbrakeSimplePlusHighSpeed
        outValues[6] = 1.0f;       // airbrakePlusHighSpeedSimple
        outValues[7] = clampedMax; // airbrakePlusHighSpeed
    } else {
        // Airbrake Full: full wing + full airbrake across all 8 channels.
        outValues[0] = clampedMax; // highSpeedWingMovement
        outValues[1] = 1.0f;       // highSpeedWingMovementSimple
        outValues[2] = 1.0f;       // airbrakeMovement
        outValues[3] = 1.0f;       // airbrakeMovementSimple
        outValues[4] = 1.0f;       // airbrakeSimplePlusHighSpeedSimple
        outValues[5] = 1.0f;       // airbrakeSimplePlusHighSpeed
        outValues[6] = 1.0f;       // airbrakePlusHighSpeedSimple
        outValues[7] = 1.0f;       // airbrakePlusHighSpeed
    }
}

void SetStagedAeroOverrides(void* const* comps, int count, bool active) noexcept {
    if (!active || comps == nullptr || count <= 0) {
        ru::interp::SetActiveAeroPhotoModeOverrides(nullptr, 0);
        return;
    }
    const int clamped = (count < kMaxAeroComps) ? count : kMaxAeroComps;
    ru::interp::SetActiveAeroPhotoModeOverrides(comps, static_cast<size_t>(clamped));
}

// Live check for whether a ClientAnimationComponent ProxyPropertyWriter<float> slot has any
// outgoing Frostbite PropertyConnection (direct CacheData* at +0x20 populated by
// EntityBus::internalCreateFieldOverride 0x140152890 with createIfMissing=0, OR an active
// proxy target in IProxySource at +0x08 matching ProxyPropertyWriter<float>::assign 0x1407B72BD).
// Caller must invoke inside an SEH __try block.
bool IsAnimWriterConnectedRaw(const uint8_t* writer) noexcept {
    const uintptr_t directCache = *reinterpret_cast<const uintptr_t*>(writer + kOffWriterDirectCache);
    if (ru::seh::IsPlausibleUserPtr(directCache)) {
        return true;
    }

    const uintptr_t proxySource = *reinterpret_cast<const uintptr_t*>(writer + kOffWriterProxySource);
    if (!ru::seh::IsPlausibleUserPtr(proxySource)) {
        return false;
    }
    const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(proxySource + 0x00ULL);
    const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(proxySource + 0x08ULL);
    if (!ru::seh::IsPlausibleUserPtr(begin) || end <= begin || ((end - begin) % 0x10ULL) != 0ULL) {
        return false;
    }
    const size_t entryCount = static_cast<size_t>((end - begin) / 0x10ULL);
    if (entryCount > 256U) {
        return false;
    }
    const uint32_t propIdx = *reinterpret_cast<const uint32_t*>(writer + kOffWriterPropIndex);
    if (propIdx >= kMaxProxyPropIndex) {
        return false;
    }
    for (size_t i = 0; i < entryCount; ++i) {
        const uintptr_t entry = begin + i * 0x10ULL;
        if (*reinterpret_cast<const uint8_t*>(entry + 0x08ULL) == 0U) {
            continue;
        }
        const uintptr_t proxy = *reinterpret_cast<const uintptr_t*>(entry);
        if (!ru::seh::IsPlausibleUserPtr(proxy)) {
            continue;
        }
        const uint8_t slot = *reinterpret_cast<const uint8_t*>(proxy + kOffProxySlotMapBase + propIdx);
        if (slot == 0xFFU) {
            continue;
        }
        const uintptr_t cacheTable = *reinterpret_cast<const uintptr_t*>(proxy + kOffProxyCacheTable);
        if (!ru::seh::IsPlausibleUserPtr(cacheTable)) {
            continue;
        }
        const uintptr_t proxyCache = *reinterpret_cast<const uintptr_t*>(
            cacheTable + static_cast<uintptr_t>(slot) * sizeof(uintptr_t));
        if (ru::seh::IsPlausibleUserPtr(proxyCache)) {
            return true;
        }
    }
    return false;
}

PlayerVehicleAeroCapabilities QueryCarAeroCapabilitiesSeh(void* car) noexcept {
    PlayerVehicleAeroCapabilities caps{};
    if (car == nullptr) {
        return caps;
    }
    void* comps[kMaxAeroComps]{};
    const int compCount = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, comps, kMaxAeroComps);
    if (compCount <= 0) {
        return caps;
    }
    __try {
        for (int c = 0; c < compCount; ++c) {
            const auto* compBytes = static_cast<const uint8_t*>(comps[c]);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(compBytes)) ||
                *reinterpret_cast<const uintptr_t*>(compBytes) != kVtClientAnimationComp) {
                continue;
            }
            for (size_t ch = 0; ch < 8U; ++ch) {
                const uint8_t* writer = compBytes + kOffAnimAeroWritersBase + ch * kAnimAeroWriterStride;
                if (IsAnimWriterConnectedRaw(writer)) {
                    caps.hasActiveAero = true;
                    if (ch >= kAnimAeroFirstAirbrakeChannel) {
                        caps.hasAirbrake = true;
                    }
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return PlayerVehicleAeroCapabilities{};
    }
    return caps;
}

AeroApplyStats ApplyAeroModeToCar(void* car, int aeroMode) noexcept {
    AeroApplyStats stats{};
    const PlayerVehicleAeroCapabilities caps = QueryCarAeroCapabilitiesSeh(car);
    if (!caps.hasActiveAero) {
        SetStagedAeroOverrides(nullptr, 0, false);
        return stats;
    }
    const int effectiveMode = (aeroMode == 3 && !caps.hasAirbrake) ? 2 : aeroMode;

    void* comps[kMaxAeroComps]{};
    stats.compsFound = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, comps, kMaxAeroComps);
    if (stats.compsFound <= 0) {
        SetStagedAeroOverrides(nullptr, 0, false);
        return stats;
    }

    SetStagedAeroOverrides(comps, stats.compsFound, true);
    for (int i = 0; i < stats.compsFound; ++i) {
        const float maxWing = ReadAnimMaxWingMovementSeh(comps[i]);
        float vals[8]{};
        BuildAeroValuesForMode(effectiveMode, maxWing, vals);
        if (WriteAeroValuesToCompSeh(comps[i], vals)) {
            ++stats.compsUpdated;
        }
    }

    void* carBus = ReadCarEntityBusSeh(car);
    if (carBus != nullptr) {
        stats.trackersUpdated = SyncVehicleValueTrackersSeh(carBus, nullptr);
        stats.seqsUpdated     = PumpVehicleAeroSequencesSeh(carBus);
    }
    return stats;
}

AeroApplyStats RestoreAeroFromSnapshot(void* car, const AeroSnapshot& snap) noexcept {
    AeroApplyStats stats{};
    SetStagedAeroOverrides(nullptr, 0, false);
    if (!snap.valid || car == nullptr) {
        return stats;
    }

    void* liveComps[kMaxAeroComps]{};
    stats.compsFound = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, liveComps, kMaxAeroComps);
    for (int i = 0; i < stats.compsFound; ++i) {
        const uintptr_t liveAddr = reinterpret_cast<uintptr_t>(liveComps[i]);
        for (int j = 0; j < snap.compCount; ++j) {
            if (snap.animCompAddrs[j] == liveAddr) {
                if (WriteAeroValuesToCompSeh(liveComps[i], snap.values[j])) {
                    ++stats.compsUpdated;
                }
                break;
            }
        }
    }

    void* carBus = ReadCarEntityBusSeh(car);
    if (carBus != nullptr && reinterpret_cast<uintptr_t>(carBus) == snap.vehicleBusAddr) {
        stats.trackersUpdated = SyncVehicleValueTrackersSeh(carBus, &snap);
        stats.seqsUpdated     = PumpVehicleAeroSequencesSeh(carBus);
    }
    return stats;
}

bool CheckIsCopVehicleSeh(void* car) noexcept {
    void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
    if (lightComp == nullptr) {
        return false;
    }
    __try {
        return *reinterpret_cast<void* const*>(
            static_cast<const uint8_t*>(lightComp) + kOffLightCopComponent) != nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

bool TryDriverKeepAliveWhilePhotoModeSeh(void* driverComp) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(driverComp))) {
        return false;
    }
    __try {
        const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(driverComp) + kOffDriverWeakEntitySlot);
        if (ru::seh::IsPlausibleUserPtr(weakSlot) && *reinterpret_cast<const uintptr_t*>(weakSlot) != 0) {
            // Driver is already spawned: keep runtime parameters updated without running the
            // 15.8m camera distance-cull branch so telephoto Photo Mode shots never hide the driver.
            auto updateRuntime = reinterpret_cast<FnDriverUpdateRuntime>(kAddrDriverUpdateRuntimeParam);
            updateRuntime(driverComp);
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

void BeginTodRestore(float targetHours, bool writeGlobalTime) noexcept {
    const float wrapped = WrapTodHours(targetHours);
    uintptr_t entAddrs[kMaxTrackedTodEntities]{};
    const int count = CollectTodEntitiesSeh(entAddrs);

    g_todSyncGlobalTime.store(writeGlobalTime, std::memory_order_release);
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
    if (writeGlobalTime) {
        WriteTodGlobalTimeOnlySeh(wrapped);
    }
}

void CancelTodRestore() noexcept {
    g_todRestoring.store(false, std::memory_order_release);
    g_todSyncGlobalTime.store(false, std::memory_order_release);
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

        float target = g_todTargetHours.load(std::memory_order_acquire);
        if (!g_todSyncGlobalTime.load(std::memory_order_acquire)) {
            float liveGlobal = target;
            if (ReadTodGlobalTimeOnlySeh(&liveGlobal)) {
                target = liveGlobal;
            }
        }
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
                g_todSyncGlobalTime.store(false, std::memory_order_release);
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
            g_todSyncGlobalTime.store(false, std::memory_order_release);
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
        // Track which weather channels received live updates so Live MP can replay them on exit/reset.
        const uint32_t hash = ReadWeatherPropHashSeh(propNotification);
        if (hash == kPropWeatherOverideRain) {
            g_weatherLiveDirtyMask.fetch_or(1u, std::memory_order_release);
        } else if (hash == kPropWeatherOverideSnow) {
            g_weatherLiveDirtyMask.fetch_or(2u, std::memory_order_release);
        } else if (hash == kPropWeatherOverideWetness) {
            g_weatherLiveDirtyMask.fetch_or(4u, std::memory_order_release);
        }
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
            void* localCar = GetLocalPlayerVehicleSeh();
            if (IsDriverComponentOnLocalCarSeh(self, localCar)) {
                // Suppress driver spawn/cull strictly on the local player's vehicle while hidden.
                return;
            }
            // Let AI cops/racers and remote human players run normally.
            g_hookDriverPostPhysSync->fastcall<void>(self, updateInfo, player);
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
        const int hm = g_liveHeadlightsMode.load(std::memory_order_acquire);
        const int bm = g_liveBrakeLightsMode.load(std::memory_order_acquire);
        const int zm = g_liveHazardsMode.load(std::memory_order_acquire);
        const int sm = g_liveSirensMode.load(std::memory_order_acquire);
        RunLiveLightPostPhysicsSyncSeh(self, updateInfo, player, hm, bm, zm, sm);
        return;
    }

    g_hookLightPostPhysSync->fastcall<void>(self, updateInfo, player);
}

struct EntityGridVisibleEntry {
    uint64_t entityPtr; // SpatialEntity* + 0x20
    uint32_t viewMask;  // bit i = view i in 0..viewCount-1
    uint16_t classId;   // *(uint16_t*)(entity->getType() + 0x28)
    uint16_t pad;
};
static_assert(sizeof(EntityGridVisibleEntry) == 0x10, "Unexpected EntityGridVisibleEntry size");

void EnsurePlayerCarUnculledInViewGroupSeh(void* viewGroupSlot) noexcept {
    if (viewGroupSlot == nullptr) {
        return;
    }
    __try {
        const uintptr_t localCar = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        if (!ru::seh::IsPlausibleUserPtr(localCar)) {
            return;
        }
        if (*reinterpret_cast<const uintptr_t*>(localCar) != kVtClientRaceVehicleEntity) {
            return;
        }

        // Verify the player car is live, renderable, registered in EntityGrid, and has a MeshModel.
        const uint32_t flags18 = *reinterpret_cast<const uint32_t*>(localCar + kOffEntityFlags);
        if ((flags18 & kEntityFlagRenderable) == 0u) {
            return;
        }
        const uint32_t gridHandle = *reinterpret_cast<const uint32_t*>(localCar + 0x20ULL);
        if (gridHandle == 0xFFFFFFFFu) {
            return;
        }
        const uint8_t addedToRenderer = *reinterpret_cast<const uint8_t*>(localCar + 0x2345ULL);
        const uintptr_t baseMeshModel = *reinterpret_cast<const uintptr_t*>(localCar + 0x640ULL);
        if (addedToRenderer == 0u || !ru::seh::IsPlausibleUserPtr(baseMeshModel)) {
            return;
        }

        const uint16_t classId = *reinterpret_cast<const uint16_t*>(kTiClientRaceVehicleEntity + 0x28ULL);
        if (classId == 0u) {
            return;
        }

        const uintptr_t slotAddr = reinterpret_cast<uintptr_t>(viewGroupSlot);
        const uint32_t viewCount = *reinterpret_cast<const uint32_t*>(slotAddr + 0x20CULL);
        if (viewCount == 0u || viewCount > 32u) {
            return;
        }

        // Compute the eligible view mask matching EntityGrid::buildComponentCommand (0x14067F600)
        // and EntityGrid::cullCellBatch (0x14067C410), deliberately excluding Envmap (cullViewType 6)
        // so the player car never renders inside its own paint reflection cubemap.
        const uint32_t flags24 = *reinterpret_cast<const uint32_t*>(localCar + 0x24ULL);
        const bool allowShadow = ((flags18 >> 17) & 1u) != 0u;
        const bool allowPlanar = (((flags18 >> 18) | (flags18 >> 17)) & 1u) != 0u;
        const bool allowSec    = ((flags24 >> 2) & 1u) != 0u;

        uint32_t desiredViewMask = 0u;
        const auto* viewTypes = reinterpret_cast<const int32_t*>(slotAddr + 0x1320ULL);
        for (uint32_t i = 0u; i < viewCount; ++i) {
            const int32_t vt = viewTypes[i];
            const uint32_t bit = 1u << i;
            if (vt == 0) {
                desiredViewMask |= bit;
            } else if (vt == 2) {
                if (allowShadow) {
                    desiredViewMask |= bit;
                }
            } else if (vt == 4) {
                if (allowPlanar) {
                    desiredViewMask |= bit;
                }
            } else if (vt == 7) {
                if (allowSec) {
                    desiredViewMask |= bit;
                }
            }
        }
        if (desiredViewMask == 0u) {
            return;
        }

        auto* outCountPtr = reinterpret_cast<uint32_t*>(slotAddr + 0x1480ULL);
        const uint32_t outCount = *outCountPtr;
        const uint32_t maxCount = *reinterpret_cast<const uint32_t*>(slotAddr + 0x1484ULL);
        const uintptr_t outBufAddr = *reinterpret_cast<const uintptr_t*>(slotAddr + 0x1488ULL);
        if (!ru::seh::IsPlausibleUserPtr(outBufAddr) || maxCount == 0u || maxCount > 262144u || outCount > maxCount) {
            return;
        }

        auto* entries = reinterpret_cast<EntityGridVisibleEntry*>(outBufAddr);
        const uint64_t targetPtr = static_cast<uint64_t>(localCar + 0x20ULL);
        for (uint32_t i = 0u; i < outCount; ++i) {
            if (entries[i].entityPtr == targetPtr) {
                entries[i].viewMask |= desiredViewMask;
                return;
            }
        }

        if (outCount < maxCount) {
            entries[outCount].entityPtr = targetPtr;
            entries[outCount].viewMask  = desiredViewMask;
            entries[outCount].classId   = classId;
            entries[outCount].pad       = 0u;
            *outCountPtr = outCount + 1u;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hook_BucketEntitiesByType(void* genericEntityRenderer, void* viewGroupSlot) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    if (g_worldActive.load(std::memory_order_acquire)) {
        EnsurePlayerCarUnculledInViewGroupSeh(viewGroupSlot);
    }
    if (*g_hookBucketEntitiesByType) {
        g_hookBucketEntitiesByType->fastcall<void>(genericEntityRenderer, viewGroupSlot);
    }
}

void OnVehicleExtractMainVisMid(SafetyHookContext& ctx) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    if (g_worldActive.load(std::memory_order_acquire)) {
        // Force [rdi + 0x6C] = 1 while Photo Mode is active so flying inside or tight against
        // the player car's OBB (or entering from Bumper/Hood cam) never hides the car chassis.
        ctx.rax = (ctx.rax & ~0xFFULL) | 1ULL;
    }
}

bool IsLocalPlayerSubPartSnapUnlocked(
    void* vehicleRenderHandler,
    uintptr_t snapAddr,
    uintptr_t targetMesh) noexcept {
    if (vehicleRenderHandler == nullptr) {
        return false;
    }
    const uintptr_t localCar = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
    if (!ru::seh::IsPlausibleUserPtr(localCar) ||
        *reinterpret_cast<const uintptr_t*>(localCar) != kVtClientRaceVehicleEntity) {
        return false;
    }
    const uintptr_t handlerAddr = reinterpret_cast<uintptr_t>(vehicleRenderHandler);
    const uint16_t minTypeId = *reinterpret_cast<const uint16_t*>(handlerAddr + 0xE8ULL);
    const uint16_t maxTypeId = *reinterpret_cast<const uint16_t*>(handlerAddr + 0xEAULL);
    if (minTypeId == 0u || maxTypeId < minTypeId) {
        return false;
    }

    const uintptr_t col = *reinterpret_cast<const uintptr_t*>(localCar + kOffEntityComponentCollection);
    if (!ru::seh::IsPlausibleUserPtr(col)) {
        return false;
    }
    const uint8_t compCount = *reinterpret_cast<const uint8_t*>(col + 0x08ULL);
    if (compCount == 0u) {
        return false;
    }

    const float sx = *reinterpret_cast<const float*>(snapAddr + 0x40ULL);
    const float sy = *reinterpret_cast<const float*>(snapAddr + 0x44ULL);
    const float sz = *reinterpret_cast<const float*>(snapAddr + 0x48ULL);

    const uintptr_t entries = col + 0x10ULL;
    for (uint32_t i = 0u; i < compCount; ++i) {
        const uintptr_t entry = entries + static_cast<size_t>(i) * 0x10ULL;
        const uint16_t typeId = *reinterpret_cast<const uint16_t*>(entry);
        if (typeId < minTypeId || typeId > maxTypeId) {
            continue;
        }
        const uintptr_t comp = *reinterpret_cast<const uintptr_t*>(entry + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(comp)) {
            continue;
        }
        if ((*reinterpret_cast<const uint8_t*>(comp + 0x108ULL) & 2u) == 0u) {
            continue;
        }
        const uintptr_t meshModel = *reinterpret_cast<const uintptr_t*>(comp + 0x38ULL);
        if (!ru::seh::IsPlausibleUserPtr(meshModel)) {
            continue;
        }
        if (*reinterpret_cast<const uintptr_t*>(meshModel + 0x08ULL) != targetMesh) {
            continue;
        }

        // Verify the component's world translation matches the snapshot (within 4 m to handle
        // unpaused high-speed driving while separating identical nearby Cop/Racer vehicles).
        const uintptr_t compCol = *reinterpret_cast<const uintptr_t*>(comp + kOffCompCollectionPtr);
        if (!ru::seh::IsPlausibleUserPtr(compCol)) {
            continue;
        }
        const uint8_t compIdx = *reinterpret_cast<const uint8_t*>(comp + 0x18ULL);
        const uint32_t packed =
            *reinterpret_cast<const uint32_t*>(compCol + 0x14ULL + static_cast<size_t>(compIdx) * 0x10ULL);
        const uint32_t txIdx = (packed >> 18) & 0xFFu;
        const size_t baseSlot = static_cast<size_t>(*reinterpret_cast<const uint8_t*>(compCol + 0x0AULL));
        const size_t xformOff = (txIdx == 0xFFu)
            ? (baseSlot * 4u + 1u)
            : ((baseSlot + static_cast<size_t>(txIdx)) * 4u + 5u);
        const size_t totalVecs = xformOff + static_cast<size_t>(*reinterpret_cast<const uint8_t*>(compCol + 0x09ULL));
        const auto* mat = reinterpret_cast<const float*>(compCol + totalVecs * 0x10ULL);
        const float dx = mat[12] - sx;
        const float dy = mat[13] - sy;
        const float dz = mat[14] - sz;
        if (dx * dx + dy * dy + dz * dz <= 16.0f) {
            return true;
        }
    }
    return false;
}

void ForcePlayerCarLod0Seh(
    void* vehicleRenderHandler,
    const void* snap,
    void* meshDrawArgs,
    const void* passInfo) noexcept {
    if (snap == nullptr || meshDrawArgs == nullptr || passInfo == nullptr) {
        return;
    }
    __try {
        // Restrict LOD0 lock to Main (0), Shadow cascades (1, 2), and Planar Reflection (4);
        // deliberately exclude Envmap (5) and Secondary (6) views.
        const uintptr_t renderView =
            *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(passInfo) + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(renderView)) {
            return;
        }
        const int32_t viewType = *reinterpret_cast<const int32_t*>(renderView + 0x10ULL);
        if (viewType != 0 && viewType != 1 && viewType != 2 && viewType != 4) {
            return;
        }

        const uintptr_t drawAddr = reinterpret_cast<uintptr_t>(meshDrawArgs);
        const uintptr_t mesh = *reinterpret_cast<const uintptr_t*>(drawAddr);
        if (!ru::seh::IsPlausibleUserPtr(mesh)) {
            return;
        }
        const uintptr_t meshRes = *reinterpret_cast<const uintptr_t*>(mesh + 0x20ULL);
        if (!ru::seh::IsPlausibleUserPtr(meshRes)) {
            return;
        }
        const uint16_t lodCount = *reinterpret_cast<const uint16_t*>(meshRes + 0x6CULL);
        if (lodCount == 0u || lodCount > 16u) {
            return;
        }

        // Clamp to mesh->minResidentLod (+0x34), matching Mesh::selectLod (0x1405BCAD0),
        // so we select LOD0 whenever resident without dereferencing evicted streamed LOD buffers.
        uint8_t targetLod = 0u;
        if (lodCount > 1u) {
            const uint8_t minResidentLod = *reinterpret_cast<const uint8_t*>(mesh + 0x34ULL);
            targetLod = (minResidentLod < lodCount)
                ? minResidentLod
                : static_cast<uint8_t>(lodCount - 1u);
        }

        auto* lodPtr = reinterpret_cast<uint8_t*>(drawAddr + 0x3DULL);
        if (*lodPtr <= targetLod) {
            return;
        }

        const uintptr_t snapAddr = reinterpret_cast<uintptr_t>(snap);
        const int32_t renderMode = *reinterpret_cast<const int32_t*>(snapAddr + 0x08ULL);
        bool isLocalCar = false;
        if (renderMode == 0) {
            // VehicleRenderHandler::extractRenderState stamps hasLocalPlayer() at snap + 0x1A9.
            isLocalCar = (*reinterpret_cast<const uint8_t*>(snapAddr + 0x1A9ULL) != 0u);
        } else if (renderMode == 4 || renderMode == 5) {
            isLocalCar = IsLocalPlayerSubPartSnapUnlocked(vehicleRenderHandler, snapAddr, mesh);
        }

        if (isLocalCar) {
            *lodPtr = targetLod;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool ReadVehicleShScaleInfoSeh(
    void* renderBatch,
    void* snap,
    uintptr_t& outShPtr,
    float& outScale,
    float (&outSaved)[12]) noexcept {
    outShPtr = 0u;
    outScale = 1.0f;
    const uintptr_t batchAddr = reinterpret_cast<uintptr_t>(renderBatch);
    const uintptr_t snapAddr  = reinterpret_cast<uintptr_t>(snap);
    if (!ru::seh::IsPlausibleUserPtr(batchAddr) || !ru::seh::IsPlausibleUserPtr(snapAddr)) {
        return false;
    }
    __try {
        const uintptr_t shPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x60ULL);
        if (!ru::seh::IsPlausibleUserPtr(shPtr) || (shPtr & 0xFULL) != 0ULL) {
            return false;
        }
        const uintptr_t ctx10 = *reinterpret_cast<const uintptr_t*>(batchAddr + 0x10ULL);
        if (!ru::seh::IsPlausibleUserPtr(ctx10)) {
            return false;
        }
        const uintptr_t ctx18 = *reinterpret_cast<const uintptr_t*>(ctx10 + 0x18ULL);
        if (!ru::seh::IsPlausibleUserPtr(ctx18)) {
            return false;
        }
        const float scale = *reinterpret_cast<const float*>(ctx18 + 0xD44ULL);
        if (!std::isfinite(scale) || scale == 1.0f) {
            return false;
        }
        std::memcpy(outSaved, reinterpret_cast<const void*>(shPtr), sizeof(outSaved));
        outShPtr = shPtr;
        outScale = scale;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outShPtr = 0u;
        outScale = 1.0f;
        return false;
    }
}

void RestoreVehicleShCoeffsSeh(uintptr_t shPtr, const float (&saved)[12]) noexcept {
    __try {
        std::memcpy(reinterpret_cast<void*>(shPtr), saved, sizeof(saved));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool VehicleShCoeffsChangedSeh(uintptr_t shPtr, const float (&saved)[12]) noexcept {
    __try {
        return std::memcmp(reinterpret_cast<const void*>(shPtr), saved, sizeof(saved)) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnVehicleStencilZeroMid(SafetyHookContext& ctx) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    // WLD-05: zero the 4 uninitialized trailing bytes [rdx+0x0C..0x0F] of the 16B stencil descriptor.
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(ctx.rdx + 0x0CULL, 0u);
}

void __fastcall Hook_VehicleSubmit_SelectLod(
    void* vehicleRenderHandler,
    void* renderBatch,
    void* snap,
    void* meshDrawArgs,
    void* passInfo,
    uint64_t passDrawFlags) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    // WLD-05: VehicleRenderHandler::selectLod scales *(float**)(snap+0x60) in place on every pass.
    // Deduplicate per frame epoch so multi-pass views (envmap/planar/main) do not apply scale^N.
    uintptr_t shPtr = 0u;
    float shScale = 1.0f;
    float savedSh[12]{};
    bool restoreShAfter = false;
    bool checkRecordSh  = false;
    const uint64_t epoch = g_shDedupFrameEpoch.load(std::memory_order_acquire);
    if (ReadVehicleShScaleInfoSeh(renderBatch, snap, shPtr, shScale, savedSh)) {
        AcquireSRWLockShared(&g_shDedupLock);
        const bool alreadyScaled = ShDedupContainsLocked(epoch, shPtr);
        ReleaseSRWLockShared(&g_shDedupLock);
        if (alreadyScaled) {
            restoreShAfter = true;
        } else {
            checkRecordSh = true;
        }
    }

    if (*g_hookVehicleSelectLod) {
        g_hookVehicleSelectLod->fastcall<void>(
            vehicleRenderHandler, renderBatch, snap, meshDrawArgs, passInfo, passDrawFlags);
    }

    if (restoreShAfter) {
        RestoreVehicleShCoeffsSeh(shPtr, savedSh);
    } else if (checkRecordSh && VehicleShCoeffsChangedSeh(shPtr, savedSh)) {
        AcquireSRWLockExclusive(&g_shDedupLock);
        ShDedupInsertLocked(epoch, shPtr);
        ReleaseSRWLockExclusive(&g_shDedupLock);
    }

    if (g_worldActive.load(std::memory_order_acquire)) {
        ForcePlayerCarLod0Seh(vehicleRenderHandler, snap, meshDrawArgs, passInfo);
    }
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
        if (!g_todSyncGlobalTime.load(std::memory_order_acquire) && ReadTodGlobalTimeOnlySeh(&outHours)) {
            return true;
        }
        outHours = WrapTodHours(g_todTargetHours.load(std::memory_order_acquire));
        return true;
    }
    return ReadTodHoursSeh(&outHours);
}

bool TryReadCurrentWeather(float& outRain, float& outSnow, float& outCarWetness) noexcept {
    uint8_t* list[16]{};
    const bool hasEntity = (CollectWeatherGlobalEntitiesSeh(list) > 0) &&
                           ReadWeatherSeh(list[0], &outRain, &outSnow, &outCarWetness);
    if (!hasEntity) {
        outRain = 0.0f;
        outSnow = 0.0f;
        outCarWetness = 0.0f;
    }
    // In vanilla NFS Rivals, WeatherGlobalEntity::m_wetness (+0x48) is often 0.0 even on wet
    // Forest/Mountain regions where VisualEnvironment ShaderParams ("WetCarAmount") is 1.0.
    const float liveVeWet = g_lastVanillaVeCarWetness.load(std::memory_order_acquire);
    if (std::isfinite(liveVeWet) && liveVeWet > outCarWetness) {
        outCarWetness = (std::clamp)(liveVeWet, 0.0f, 1.0f);
    }
    return hasEntity || (liveVeWet > 0.0f);
}

bool IsPlayerVehicleCop() noexcept {
    void* car = GetLocalPlayerVehicleSeh();
    return car != nullptr && CheckIsCopVehicleSeh(car);
}

PlayerVehicleAeroCapabilities QueryPlayerVehicleAeroCapabilities() noexcept {
    void* car = GetLocalPlayerVehicleSeh();
    return QueryCarAeroCapabilitiesSeh(car);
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
        auto res = safetyhook::InlineHook::create(
            reinterpret_cast<void*>(addr),
            detour,
            safetyhook::InlineHook::StartDisabled);
        if (!res) {
            ru::log::Error("PhotoModeWorld: SafetyHookInline failed for %s @ 0x%llX.",
                           label, static_cast<unsigned long long>(addr));
            return false;
        }
        *slot = std::move(*res);
        if (auto en = slot->enable(); !en) {
            ru::log::Error("PhotoModeWorld: SafetyHookInline enable failed for %s @ 0x%llX.",
                           label, static_cast<unsigned long long>(addr));
            slot->reset();
            return false;
        }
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
    const bool okBucketCull = installOne(
        g_hookBucketEntitiesByType, kAddrBucketEntitiesByType, kAddrBucketEntitiesByTypeEnd,
        kPrologueBucketEntitiesByType, reinterpret_cast<void*>(&Hook_BucketEntitiesByType),
        "GenericEntityRenderer::bucketEntitiesByType");
    const bool okVehLod = installOne(
        g_hookVehicleSelectLod, kAddrVehicleSelectLod, kAddrVehicleSelectLodEnd,
        kPrologueVehicleSelectLod, reinterpret_cast<void*>(&Hook_VehicleSubmit_SelectLod),
        "VehicleRenderHandler::selectVehicleLod");

    bool okVehStencil = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrVehicleStencilCallSite,
            kAddrVehicleStencilChunkBegin,
            kAddrVehicleStencilChunkEnd,
            "VehicleRenderHandler::submitVehicleMesh(stencilDesc)",
            true)) {
        ru::hooks::HookTransaction stencilTx;
        stencilTx.SetDrainCounter(&g_worldActiveHookCalls, 200);
        if (stencilTx.AddMidVerified(
                g_hookVehicleStencilZero,
                kAddrVehicleStencilCallSite,
                kSigVehicleStencilCall,
                sizeof(kSigVehicleStencilCall),
                &OnVehicleStencilZeroMid,
                "VehicleRenderHandler::submitVehicleMesh(stencilDesc)")) {
            stencilTx.Commit();
            okVehStencil = true;
        } else {
            stencilTx.Rollback();
        }
    }

    bool okVehMainVis = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrVehicleExtractMainVisSite,
            kAddrVehicleExtractChunkBegin,
            kAddrVehicleExtractChunkEnd,
            "VehicleRenderHandler::extractRenderState(MainVis)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrVehicleExtractMainVisSite,
            kSigVehicleExtractMainVis,
            sizeof(kSigVehicleExtractMainVis),
            "VehicleRenderHandler::extractRenderState(MainVis)")) {
        auto res = safetyhook::MidHook::create(
            reinterpret_cast<void*>(kAddrVehicleExtractMainVisSite),
            &OnVehicleExtractMainVisMid);
        if (res) {
            *g_hookVehicleExtractMainVis = std::move(*res);
            okVehMainVis = true;
        } else {
            ru::log::Error(
                "PhotoModeWorld: SafetyHookMid failed for VehicleRenderHandler::extractRenderState(MainVis) @ 0x%llX.",
                static_cast<unsigned long long>(kAddrVehicleExtractMainVisSite));
        }
    }

    const bool okSeq = VerifyFunctionPdataAndPrologue(
        kAddrSeqUpdateSingle, kAddrSeqUpdateSingleEnd, kPrologueSeqUpdateSingle,
        "SequenceEntity::updateSingle");
    g_seqUpdateSingleVerified.store(okSeq, std::memory_order_release);

    const bool okFloatTrack = VerifyFunctionPdataAndPrologue(
        kAddrFloatTrackEvaluate, kAddrFloatTrackEvaluateEnd, kPrologueFloatTrackEvaluate,
        "FloatTrack::evaluate");
    g_floatTrackEvalVerified.store(okFloatTrack, std::memory_order_release);

    const bool okValTrack =
        VerifyFunctionPdataAndPrologue(
            kAddrGetBusInfo, kAddrGetBusInfoEnd, kPrologueGetBusInfo,
            "EntityBus::getBusInfo") &&
        VerifyFunctionPdataAndPrologue(
            kAddrValTrackGetTargetProp, kAddrValTrackGetTargetPropEnd, kPrologueValTrackGetTargetProp,
            "ValueTrackingEntityData::getTargetProp") &&
        ru::hooks::VerifyPrologueBytes(
            kAddrPropGetPtr, kProloguePropGetPtr, sizeof(kProloguePropGetPtr),
            "PropGetPtr");
    g_valTrackHelpersVerified.store(okValTrack, std::memory_order_release);

    g_worldHooksInstalled.store(true, std::memory_order_release);
    ru::log::Info(
        "PhotoModeWorld: installed hooks (todUpd=%d todBlend=%d weather=%d driver=%d light=%d carCull=%d/%d carLod=%d stencil=%d seq=%d floatTrack=%d valTrack=%d).",
        okTodUpd ? 1 : 0, okTodBlend ? 1 : 0, okWeather ? 1 : 0,
        okDriver ? 1 : 0, okLight ? 1 : 0,
        okBucketCull ? 1 : 0, okVehMainVis ? 1 : 0, okVehLod ? 1 : 0, okVehStencil ? 1 : 0,
        okSeq ? 1 : 0, okFloatTrack ? 1 : 0, okValTrack ? 1 : 0);
}

void NotifyVehicleShRenderFrame() noexcept {
    g_shDedupFrameEpoch.fetch_add(1u, std::memory_order_release);
}

void OnVemUpdateStatesPostHook(void* vem) noexcept {
    if (!g_worldHooksInstalled.load(std::memory_order_acquire) || vem == nullptr) {
        return;
    }
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    const bool overrideActive =
        g_worldActive.load(std::memory_order_acquire) &&
        g_weatherOverrideActive.load(std::memory_order_acquire);

    float vanillaCarWet = 0.0f;
    CarWetVeDiagStats diag{};

    const bool applied = ApplyCarWetnessToVeStateSeh(
        static_cast<uint8_t*>(vem),
        overrideActive,
        g_weatherTargetCarWetness.load(std::memory_order_acquire),
        g_weatherTargetRain.load(std::memory_order_acquire),
        &vanillaCarWet,
        &diag);

    if (!overrideActive) {
        g_lastVanillaVeCarWetness.store(vanillaCarWet, std::memory_order_release);
    } else if (applied) {
        if (!g_loggedWetVeApplyOnce.exchange(true, std::memory_order_acq_rel)) {
            ru::log::Info(
                "PhotoModeWorld: Live GPU Car Wetness active (VEM ShaderParams %u->%u [upserted=%u: WetCarAmount/rainIntensity], carWet=%.2f, rainInt=%.2f).",
                diag.shaderParamCountBefore,
                diag.shaderParamCountAfter,
                diag.upsertedCount,
                static_cast<double>(diag.carWetness),
                static_cast<double>(diag.rainIntensity));
        }
    }
}

void ShutdownPhotoModeWorld() noexcept {
    if (g_worldActive.load(std::memory_order_acquire)) {
        OnPhotoModeExitWorld();
    }
    g_todOverrideActive.store(false, std::memory_order_release);
    g_todSyncGlobalTime.store(false, std::memory_order_release);
    CancelTodRestore();
    ResetAllTodRepairMasks();
    g_weatherOverrideActive.store(false, std::memory_order_release);
    g_weatherLiveDirtyMask.store(0u, std::memory_order_release);
    SetStagedAeroOverrides(nullptr, 0, false);
    MarkVemDirtySeh();

    if (!g_worldHooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_hookVehicleStencilZero) {
        (void)g_hookVehicleStencilZero->disable();
    }
    if (*g_hookVehicleSelectLod) {
        (void)g_hookVehicleSelectLod->disable();
    }
    if (*g_hookVehicleExtractMainVis) {
        (void)g_hookVehicleExtractMainVis->disable();
    }
    if (*g_hookBucketEntitiesByType) {
        (void)g_hookBucketEntitiesByType->disable();
    }
    if (*g_hookLightPostPhysSync) {
        (void)g_hookLightPostPhysSync->disable();
    }
    if (*g_hookDriverPostPhysSync) {
        (void)g_hookDriverPostPhysSync->disable();
    }
    if (*g_hookWeatherOnPropChanged) {
        (void)g_hookWeatherOnPropChanged->disable();
    }
    if (*g_hookTodEntityBlendVE) {
        (void)g_hookTodEntityBlendVE->disable();
    }
    if (*g_hookTodEntityUpdate) {
        (void)g_hookTodEntityUpdate->disable();
    }

    if (ru::hooks::DrainActiveCalls(g_worldActiveHookCalls, 200)) {
        if (*g_hookVehicleStencilZero) {
            g_hookVehicleStencilZero->reset();
        }
        if (*g_hookVehicleSelectLod) {
            g_hookVehicleSelectLod->reset();
        }
        if (*g_hookVehicleExtractMainVis) {
            g_hookVehicleExtractMainVis->reset();
        }
        if (*g_hookBucketEntitiesByType) {
            g_hookBucketEntitiesByType->reset();
        }
        if (*g_hookLightPostPhysSync) {
            g_hookLightPostPhysSync->reset();
        }
        if (*g_hookDriverPostPhysSync) {
            g_hookDriverPostPhysSync->reset();
        }
        if (*g_hookWeatherOnPropChanged) {
            g_hookWeatherOnPropChanged->reset();
        }
        if (*g_hookTodEntityBlendVE) {
            g_hookTodEntityBlendVE->reset();
        }
        if (*g_hookTodEntityUpdate) {
            g_hookTodEntityUpdate->reset();
        }
    }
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
    const bool prevSyncGlobal = g_todSyncGlobalTime.load(std::memory_order_acquire);
    const float restoreTodHour = g_todTargetHours.load(std::memory_order_acquire);
    CancelTodRestore();
    ResetAllTodRepairMasks();

    float liveTodHours = 12.0f;
    bool hasTod = false;
    if (wasRestoringTod) {
        if ((!prevSyncGlobal || !ru::gameplay::IsPhotoModePauseEligible()) &&
            ReadTodGlobalTimeOnlySeh(&liveTodHours)) {
            hasTod = true;
        } else {
            liveTodHours = WrapTodHours(restoreTodHour);
            hasTod = true;
        }
    } else {
        hasTod = ReadTodHoursSeh(&liveTodHours);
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
    g_todSyncGlobalTime.store(false, std::memory_order_release);
    g_weatherOverrideActive.store(false, std::memory_order_release);
    g_weatherLiveDirtyMask.store(0u, std::memory_order_release);
    g_showDriverDesired.store(true, std::memory_order_release);
    g_liveHeadlightsMode.store(0, std::memory_order_release);
    g_liveBrakeLightsMode.store(0, std::memory_order_release);
    g_liveHazardsMode.store(0, std::memory_order_release);
    g_liveSirensMode.store(0, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_stagedLightCompAddr.store(g_lightSnap.valid ? g_lightSnap.lightCompAddr : 0ULL, std::memory_order_release);
    SetStagedAeroOverrides(nullptr, 0, false);
    g_loggedDriverHideOnce.store(false, std::memory_order_release);
    g_loggedWeatherApplyOnce.store(false, std::memory_order_release);
    g_loggedWetVeApplyOnce.store(false, std::memory_order_release);
    g_loggedTodApplyOnce.store(false, std::memory_order_release);
    g_loggedTodSunApplyOnce.store(false, std::memory_order_release);
    g_worldActive.store(true, std::memory_order_release);
}

void OnPhotoModeExitWorld() noexcept {
    g_worldActive.store(false, std::memory_order_release);
    g_showDriverDesired.store(true, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_liveHeadlightsMode.store(0, std::memory_order_release);
    g_liveBrakeLightsMode.store(0, std::memory_order_release);
    g_liveHazardsMode.store(0, std::memory_order_release);
    g_liveSirensMode.store(0, std::memory_order_release);
    g_stagedLightCompAddr.store(0ULL, std::memory_order_release);
    g_weatherOverrideActive.store(false, std::memory_order_release);

    TodSnapshot     todCopy{};
    WeatherSnapshot weatherCopy{};
    LightSnapshot   lightCopy{};
    AeroSnapshot      aeroCopy{};
    HiddenDriverEntry hiddenCopy[kMaxHiddenDrivers]{};
    int               hiddenCount = 0;
    bool              todWasOverridden = false;
    bool              weatherWasOverridden = false;
    bool              restoreLights = false;
    bool              restoreAero = false;

    const bool todRestoreInFlight = g_todRestoring.load(std::memory_order_acquire);
    const uint32_t dirtyWeatherMask = g_weatherLiveDirtyMask.exchange(0u, std::memory_order_acq_rel);

    AcquireSRWLockExclusive(&g_worldLock);
    todCopy            = g_todSnap;
    weatherCopy        = g_weatherSnap;
    lightCopy          = g_lightSnap;
    aeroCopy           = g_aeroSnap;
    todWasOverridden   = (g_todWasOverridden || todRestoreInFlight);
    weatherWasOverridden = g_weatherWasOverridden;
    restoreLights      = g_lightsWereOverridden && g_lightSnap.valid;
    restoreAero        = g_aeroWasOverridden && g_aeroSnap.valid;
    hiddenCount        = g_hiddenDriverCount;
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

    // 1. Always restore all hidden local drivers on exit.
    if (hiddenCount > 0) {
        int liveDriverCount = 0;
        const int restored = RestoreAllDriversSeh(hiddenCopy, hiddenCount, &liveDriverCount);
        ru::log::Info("PhotoModeWorld: Local driver restored on exit (restored=%d/%d, liveDrivers=%d).",
                      restored, hiddenCount, liveDriverCount);
    }

    // 2. Restore Active Aero override & snapshotted wing/tracker/sequence state immediately.
    void* car = GetLocalPlayerVehicleSeh();
    SetStagedAeroOverrides(nullptr, 0, false);
    if (restoreAero && car != nullptr) {
        const AeroApplyStats aeroStats = RestoreAeroFromSnapshot(car, aeroCopy);
        ru::log::Info(
            "PhotoModeWorld: Active Aero -> Auto on exit (comps=%d, trackers=%d, seqs=%d, updated=%d).",
            aeroStats.compsFound,
            aeroStats.trackersUpdated,
            aeroStats.seqsUpdated,
            aeroStats.compsUpdated);
    }

    // 3. Restore Vehicle Lights & Sirens.
    if (restoreLights && car != nullptr) {
        void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
        if (lightComp != nullptr && reinterpret_cast<uintptr_t>(lightComp) == lightCopy.lightCompAddr) {
            ApplyLightsToCompSeh(static_cast<uint8_t*>(lightComp), &lightCopy, nullptr, nullptr, true);
        }
    }

    const bool isSoloSp = ru::gameplay::IsPhotoModePauseEligible();

    // 4. Restore Weather & Car Wetness (WeatherGlobalEntity + VEM Car Wetness ShaderParams).
    //    In Live MP, never overwrite WeatherGlobalEntity with stale entry snapshots unless Photo Mode
    //    overrode weather, and replay any live host/schematic updates received while overridden.
    bool dirtyVem = false;
    float liveGlobalHour = 12.0f;
    const bool hasLiveGlobalHour = !isSoloSp && ReadTodGlobalTimeOnlySeh(&liveGlobalHour);
    const float weatherRestoreHour = hasLiveGlobalHour
                                         ? liveGlobalHour
                                         : (todCopy.valid ? todCopy.currentTime : 12.0f);
    if (isSoloSp) {
        if (weatherWasOverridden && weatherCopy.valid) {
            (void)WriteAndPumpAllWeatherSeh(
                weatherCopy.rain, weatherCopy.snow, weatherCopy.wetness, weatherRestoreHour);
            dirtyVem = true;
        } else if (g_loggedWetVeApplyOnce.load(std::memory_order_acquire)) {
            dirtyVem = true;
        }
    } else {
        if (weatherWasOverridden) {
            if (weatherCopy.valid) {
                (void)WriteAndPumpAllWeatherSeh(
                    weatherCopy.rain, weatherCopy.snow, weatherCopy.wetness, weatherRestoreHour);
            }
            if (dirtyWeatherMask != 0u) {
                ReplayWeatherPropNotificationsSeh(dirtyWeatherMask, weatherRestoreHour);
            }
            dirtyVem = true;
        } else if (g_loggedWetVeApplyOnce.load(std::memory_order_acquire)) {
            dirtyVem = true;
        }
    }

    // 5. Restore Time of Day cleanly via our zero-flicker keyframe controller.
    //    - Solo SP: write back snapshotted entry-time global hour & restore pre-entry keyframe bundles.
    //    - Live MP: never overwrite ClientTimeOfDayGlobalTimeEntity with stale entry time; if ToD was
    //      overridden, transition bundles cleanly back to the host's live advancing global hour.
    if (isSoloSp) {
        if (todWasOverridden && todCopy.valid) {
            BeginTodRestore(todCopy.currentTime, /*writeGlobalTime=*/true);
            dirtyVem = true;
        } else {
            g_todOverrideActive.store(false, std::memory_order_release);
            g_todSyncGlobalTime.store(false, std::memory_order_release);
            CancelTodRestore();
        }
    } else if (todWasOverridden && hasLiveGlobalHour) {
        BeginTodRestore(liveGlobalHour, /*writeGlobalTime=*/false);
        dirtyVem = true;
    } else {
        g_todOverrideActive.store(false, std::memory_order_release);
        g_todSyncGlobalTime.store(false, std::memory_order_release);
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

    const bool isSoloSp = ru::gameplay::IsPhotoModePauseEligible();
    bool needVemDirty = false;

    // ------------------------------------------------------------------------
    // 1. Time of Day (0..24h) - Driven cleanly by Hook_TodEntity_Update
    // ------------------------------------------------------------------------
    const float clampedTod = WrapTodHours(state.todHours);
    if (state.overrideTod) {
        g_todSyncGlobalTime.store(isSoloSp, std::memory_order_release);
    }
    const bool todChanged = !hasPrev ||
                            (state.overrideTod != prev.overrideTod) ||
                            (state.overrideTod && std::fabs(clampedTod - prev.todHours) > 1e-3f);
    if (todChanged) {
        if (state.overrideTod) {
            g_todTargetHours.store(clampedTod, std::memory_order_release);
            CancelTodRestore();
            g_todSyncGlobalTime.store(isSoloSp, std::memory_order_release);
            g_todOverrideActive.store(true, std::memory_order_release);
            if (isSoloSp) {
                WriteTodGlobalTimeOnlySeh(clampedTod);
            }
            AcquireSRWLockExclusive(&g_worldLock);
            g_todWasOverridden = true;
            ReleaseSRWLockExclusive(&g_worldLock);
            needVemDirty = true;
            if (!g_loggedTodApplyOnce.exchange(true, std::memory_order_acq_rel)) {
                ru::log::Info("PhotoModeWorld: ToD override active (target=%.2fh, orig=%.2fh, soloSp=%d).",
                              static_cast<double>(clampedTod),
                              static_cast<double>(todSnap.valid ? todSnap.currentTime : -1.0f),
                              isSoloSp ? 1 : 0);
            }
        } else if (g_todOverrideActive.load(std::memory_order_acquire)) {
            float restoreHour = todSnap.valid ? todSnap.currentTime : 12.0f;
            bool canRestore = todSnap.valid;
            if (!isSoloSp) {
                float liveGlobalHour = restoreHour;
                if (ReadTodGlobalTimeOnlySeh(&liveGlobalHour)) {
                    restoreHour = liveGlobalHour;
                    canRestore = true;
                } else {
                    canRestore = false;
                }
            }
            if (canRestore) {
                BeginTodRestore(restoreHour, /*writeGlobalTime=*/isSoloSp);
                needVemDirty = true;
            } else {
                g_todOverrideActive.store(false, std::memory_order_release);
                g_todSyncGlobalTime.store(false, std::memory_order_release);
                CancelTodRestore();
            }
            AcquireSRWLockExclusive(&g_worldLock);
            g_todWasOverridden = false;
            ReleaseSRWLockExclusive(&g_worldLock);
        }
    }

    // ------------------------------------------------------------------------
    // 2. Weather & Car Wetness (Rain / Snow / Car Wetness)
    // ------------------------------------------------------------------------
    const float cRain = (std::clamp)(state.rain,       0.0f, 1.0f);
    const float cSnow = (std::clamp)(state.snow,       0.0f, 1.0f);
    const float cWet  = (std::clamp)(state.carWetness, 0.0f, 1.0f);
    const bool weatherChanged = !hasPrev ||
                                (state.overrideWeather != prev.overrideWeather) ||
                                (state.overrideWeather &&
                                 (std::fabs(cRain - prev.rain) > 1e-3f ||
                                  std::fabs(cSnow - prev.snow) > 1e-3f ||
                                  std::fabs(cWet  - prev.carWetness) > 1e-3f));
    if (weatherChanged) {
        float activeTod = state.overrideTod ? clampedTod : (todSnap.valid ? todSnap.currentTime : 12.0f);
        if (!state.overrideTod && !isSoloSp) {
            float liveGlobalHour = activeTod;
            if (ReadTodGlobalTimeOnlySeh(&liveGlobalHour)) {
                activeTod = liveGlobalHour;
            }
        }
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
            g_weatherTargetRain.store(cRain, std::memory_order_release);
            g_weatherTargetCarWetness.store(cWet, std::memory_order_release);
            g_weatherOverrideActive.store(true, std::memory_order_release);
            const int updated = WriteAndPumpAllWeatherSeh(cRain, cSnow, cWet, activeTod);
            AcquireSRWLockExclusive(&g_worldLock);
            g_weatherWasOverridden = true;
            ReleaseSRWLockExclusive(&g_worldLock);
            needVemDirty = true;
            if (!g_loggedWeatherApplyOnce.exchange(true, std::memory_order_acq_rel)) {
                ru::log::Info("PhotoModeWorld: Weather override applied (entities=%d, rain=%.2f, snow=%.2f, carWet=%.2f; VEM Car Wetness ShaderParams hooked).",
                              updated, static_cast<double>(cRain),
                              static_cast<double>(cSnow), static_cast<double>(cWet));
            }
        } else {
            g_weatherOverrideActive.store(false, std::memory_order_release);
            g_loggedWetVeApplyOnce.store(false, std::memory_order_release);
            const uint32_t dirtyWeatherMask = g_weatherLiveDirtyMask.exchange(0u, std::memory_order_acq_rel);
            if (weatherWasOverridden) {
                if (weatherSnap.valid) {
                    (void)WriteAndPumpAllWeatherSeh(weatherSnap.rain, weatherSnap.snow, weatherSnap.wetness, activeTod);
                }
                if (!isSoloSp && dirtyWeatherMask != 0u) {
                    ReplayWeatherPropNotificationsSeh(dirtyWeatherMask, activeTod);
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
    // 3. Drivers Toggle (Local Player Car Only in SP + MP, Preserves Exact Pose)
    // ------------------------------------------------------------------------
    const bool driverToggleChanged = !hasPrev || (state.showDriver != prev.showDriver);
    g_showDriverDesired.store(state.showDriver, std::memory_order_release);
    if (!state.showDriver) {
        void* liveDrivers[kMaxHiddenDrivers]{};
        const int liveDriverCount = CollectLocalPlayerDriversSeh(
            liveDrivers, nullptr, nullptr);

        AcquireSRWLockExclusive(&g_worldLock);
        g_hiddenDriverCount = PruneStaleHiddenDriversSeh(
            g_hiddenDrivers, g_hiddenDriverCount, liveDrivers, liveDriverCount);
        const int remainingCap = kMaxHiddenDrivers - g_hiddenDriverCount;
        ReleaseSRWLockExclusive(&g_worldLock);

        HiddenDriverEntry newlyHidden[kMaxHiddenDrivers]{};
        DriverScanStats stats{};
        const int newlyCount = HideLocalDriversSeh(newlyHidden, &stats, remainingCap);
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
                "PhotoModeWorld: Local driver hidden (hasLocalCar=%d, driverComps=%d, driverEntities=%d, newlyHidden=%d, totalHidden=%d, firstVt=0x%llX, visFlags=0x%02X->0x%02X, entFlags=0x%08X->0x%08X).",
                stats.hasLocalVehicle,
                stats.driverCompCount,
                stats.driverEntityCount,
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
                "PhotoModeWorld: Local driver shown (restored=%d/%d, liveDrivers=%d).",
                restored,
                restoreCount,
                liveDriverCount);
        } else if (driverToggleChanged && hasPrev) {
            ru::log::Info("PhotoModeWorld: Local driver shown (no hidden drivers tracked).");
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
    g_liveHeadlightsMode.store(state.headlightsMode, std::memory_order_release);
    g_liveBrakeLightsMode.store(state.brakeLightsMode, std::memory_order_release);
    g_liveHazardsMode.store(state.hazardsMode, std::memory_order_release);
    g_liveSirensMode.store(state.sirensMode, std::memory_order_release);
    g_anyLightOverrideActive.store(anyLightOverride, std::memory_order_release);

    const bool lightsChanged = !hasPrev ||
                               (state.headlightsMode  != prev.headlightsMode) ||
                               (state.brakeLightsMode != prev.brakeLightsMode) ||
                               (state.hazardsMode     != prev.hazardsMode) ||
                               (state.sirensMode      != prev.sirensMode);
    if (lightsChanged && car != nullptr) {
        void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
        if (lightComp != nullptr) {
            if ((!lightsWereOverridden && anyLightOverride) ||
                !lightSnap.valid ||
                lightSnap.lightCompAddr != reinterpret_cast<uintptr_t>(lightComp)) {
                if (SnapshotLightsSeh(car, &lightSnap)) {
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightSnap = lightSnap;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            g_stagedLightCompAddr.store(reinterpret_cast<uintptr_t>(lightComp), std::memory_order_release);
            if (lightSnap.valid) {
                if (anyLightOverride) {
                    ApplyLightsToCompSeh(
                        static_cast<uint8_t*>(lightComp),
                        &lightSnap,
                        &state,
                        hasPrev ? &prev : nullptr,
                        false);
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightsWereOverridden = true;
                    ReleaseSRWLockExclusive(&g_worldLock);
                } else if (lightsWereOverridden) {
                    ApplyLightsToCompSeh(static_cast<uint8_t*>(lightComp), &lightSnap, nullptr, nullptr, true);
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightsWereOverridden = false;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // 5. Active Aero / Spoiler Staging (Pause-Safe Multi-Component + SequenceEntity Pump)
    // ------------------------------------------------------------------------
    const bool aeroChanged = !hasPrev || (state.aeroMode != prev.aeroMode);
    if (aeroChanged && car != nullptr) {
        if (state.aeroMode == 0) {
            if (aeroWasOverridden) {
                const AeroApplyStats stats = RestoreAeroFromSnapshot(car, aeroSnap);
                AcquireSRWLockExclusive(&g_worldLock);
                g_aeroWasOverridden = false;
                ReleaseSRWLockExclusive(&g_worldLock);
                ru::log::Info(
                    "PhotoModeWorld: Active Aero -> Auto (comps=%d, trackers=%d, seqs=%d, updated=%d).",
                    stats.compsFound,
                    stats.trackersUpdated,
                    stats.seqsUpdated,
                    stats.compsUpdated);
            }
        } else {
            const uintptr_t carAddr = reinterpret_cast<uintptr_t>(car);
            if (!aeroSnap.valid || aeroSnap.vehicleAddr != carAddr) {
                if (SnapshotAeroSeh(car, &aeroSnap)) {
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_aeroSnap = aeroSnap;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            const AeroApplyStats stats = ApplyAeroModeToCar(car, state.aeroMode);
            if (stats.compsUpdated > 0) {
                AcquireSRWLockExclusive(&g_worldLock);
                g_aeroWasOverridden = true;
                ReleaseSRWLockExclusive(&g_worldLock);
            }
            ru::log::Info(
                "PhotoModeWorld: Active Aero -> %s (comps=%d, trackers=%d, seqs=%d, updated=%d).",
                GetAeroModeLabel(state.aeroMode),
                stats.compsFound,
                stats.trackersUpdated,
                stats.seqsUpdated,
                stats.compsUpdated);
        }
    }

    AcquireSRWLockExclusive(&g_worldLock);
    g_lastAppliedState            = state;
    g_lastAppliedState.todHours   = clampedTod;
    g_lastAppliedState.rain       = cRain;
    g_lastAppliedState.snow       = cSnow;
    g_lastAppliedState.carWetness = cWet;
    g_hasLastAppliedState         = true;
    ReleaseSRWLockExclusive(&g_worldLock);
}

} // namespace ru::photomode
