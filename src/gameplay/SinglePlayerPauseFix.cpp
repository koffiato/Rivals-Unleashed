// SPDX-License-Identifier: MIT
#include "gameplay/SinglePlayerPauseFix.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"
#include "gameplay/IntroSkipFix.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace ru::gameplay {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Vtables, Offsets & Signatures
// ============================================================================

// Core Main loop & pause API
constexpr uintptr_t kGlobalMainPtr            = 0x141A4A868ULL; // fb::Main*
constexpr uintptr_t kAddrMainUpdate           = 0x14000C380ULL; // bool __fastcall Main::update(Main*)
constexpr uintptr_t kAddrMainUpdateEnd        = 0x14000CAB1ULL;
constexpr uintptr_t kAddrMainSetPaused        = 0x14000E840ULL; // Main::vt[5] (+0x28)
constexpr uintptr_t kAddrMainIsPaused         = 0x14000CB30ULL; // Main::vt[6] (+0x30)
constexpr uintptr_t kAddrMainWaitForServerJob = 0x14000CB70ULL; // Main::vt[7] (+0x38): joins prior frame's Job5 serverJob
constexpr uintptr_t kAddrMainWaitForServerEnd = 0x14000CBD4ULL;
constexpr uintptr_t kAddrMainIsServerReady    = 0x14000CB40ULL; // Main::vt[12] (+0x60): returns (m_server == nullptr || m_server->m_isLoadingLevel == 0)

// Root gameplay/event/HUD session clock (drives all Server & Client event, countdown, pursuit, weapon, and HUD timers)
constexpr uintptr_t kAddrGetSessionClockTime    = 0x1404D30B0ULL; // double __fastcall SessionClock::getTime(void* clock)
constexpr uintptr_t kAddrGetSessionClockTimeEnd = 0x1404D30D2ULL;

constexpr size_t    kOffMainServer            = 0x50ULL;        // Main::m_server (Server*)
constexpr size_t    kOffMainClient            = 0x58ULL;        // Main::m_client (Client*)
constexpr uintptr_t kGlobalGameTimeSettings   = 0x141A4A8C8ULL; // GameTimeSettings*
constexpr size_t    kOffGtsTimeScale          = 0x48ULL;        // GameTimeSettings::TimeScale (float)
constexpr size_t    kOffClientState           = 0x338ULL;       // Client::m_clientState (int32)
constexpr int32_t   kClientStateIngame        = 11;             // ClientState_Ingame (TI=0x141F495C0)
constexpr size_t    kOffServerPeer            = 0x90ULL;        // Server::m_peer (ServerPeer*)
constexpr size_t    kOffServerPeerConnBegin   = 0x3A90ULL;      // ServerPeer::m_connections.mpBegin (ServerConnection**)
constexpr size_t    kOffServerPeerConnEnd     = 0x3A98ULL;      // ServerPeer::m_connections.mpEnd
constexpr size_t    kOffServerPeerConnLock    = 0x3BA8ULL;      // ServerPeer::m_connectionsLock (CRITICAL_SECTION)

// Authoritative AllDrive / Online StateMachine chain (verified via 0x140A1955F & 0x140854900)
constexpr uintptr_t kGlobalOnlineInitFlag     = 0x141D8D888ULL; // uint32 bit 0 == initialized
constexpr uintptr_t kGlobalOnlineMgrPtr       = 0x141D8D870ULL; // OnlineManager*
constexpr size_t    kOffOnlineMgrRoot         = 0x58ULL;        // OnlineRoot* (vtable 0x141526150)
constexpr uintptr_t kVtableOnlineRoot         = 0x141526150ULL;
constexpr size_t    kOffOnlineRootAuthState   = 0xE44ULL;       // int32 (5 == SignedInOnline, 1 == Offline)
constexpr int32_t   kOnlineAuthSignedIn       = 5;
constexpr size_t    kOffOnlineRootController  = 0x1518ULL;      // OnlineController*
constexpr size_t    kOffOnlineCtrlStateMach   = 0x40ULL;        // AllDrive StateMachine* (vtable 0x1415CCAA0)
constexpr uintptr_t kVtableAllDriveSM         = 0x1415CCAA0ULL;
constexpr size_t    kOffSMCurrentState        = 0x68ULL;        // StateMachineEngine::m_currentState
constexpr size_t    kOffSMIdleState           = 0x80ULL;        // IdleState*
constexpr size_t    kOffSMSinglePlayerState   = 0xA8ULL;        // SinglePlayerGameState*
constexpr uintptr_t kVtableSinglePlayerState  = 0x1415CCF08ULL;
constexpr size_t    kOffStateName             = 0x98ULL;        // State::m_name (const char*)
constexpr size_t    kOffSMMode                = 0x418ULL;       // int32 (diagnostic only; remains 0 in offline SP)

// Driving Pause Menu singleton (ClientUIMenuRootWidgetEntity) & UISystem screen list
constexpr uintptr_t kGlobalMenuRootWidgetPtr  = 0x141D9ECF0ULL; // set in ctor 0x1409E54B4, cleared in deinit 0x1409EC871
constexpr uintptr_t kVtableMenuRootWidget     = 0x1415BE8A0ULL; // ClientUIMenuRootWidgetEntity vtable
constexpr size_t    kOffEntityBus             = 0x20ULL;        // Entity::m_entityBus
constexpr size_t    kOffEntityData            = 0x28ULL;        // Entity::m_data
constexpr size_t    kOffMenuRootIsInGarage    = 0xC0ULL;        // UIMenuRootWidgetEntityData::IsInGarage (bool)
constexpr uintptr_t kGlobalUiSystemPtr        = 0x141D09F10ULL; // UISystem* (verified via 0x140353CA0)
constexpr size_t    kOffUiSysScreensBegin     = 0x398ULL;       // active ClientUIScreenRenderEntity* vector begin
constexpr size_t    kOffUiSysScreensEnd       = 0x3A0ULL;       // active ClientUIScreenRenderEntity* vector end
constexpr size_t    kOffScreenRenderScreenPtr = 0x40ULL;        // ClientUIScreenRenderEntity::m_screen (UICppScreen*)
constexpr size_t    kOffScreenRenderEnabled   = 0x48ULL;        // ClientUIScreenRenderEntity::m_enabled (uint8)

// MixManager & AudioCore voice pause subsystem
constexpr uintptr_t kGlobalSoundSystemPtr          = 0x141DF2BA8ULL; // SoundSystem*
constexpr uintptr_t kGlobalSoundGraphMgrPtr        = 0x141DF2BB8ULL; // SoundGraphManager*
constexpr uintptr_t kGlobalMixManagerPtr           = 0x141DF2C28ULL; // MixManager*
constexpr uintptr_t kVtablePau0Plugin              = 0x14171DD50ULL; // 'Pau0' plugin vtable
constexpr uintptr_t kAddrSoundSysSetPaused         = 0x141073C60ULL; // SoundSystem::vt[+0xC8] (tail-jumps to MixManager::setPaused)
constexpr uintptr_t kAddrMixManagerSetPaused       = 0x141080C70ULL; // void __fastcall MixManager::setPaused(MixManager*, MixGroup*, bool)
constexpr uintptr_t kAddrMixManagerSetPausedEnd    = 0x141080D38ULL;
constexpr uintptr_t kAddrMutexLock                 = 0x140162FC0ULL; // EnterCriticalSection thunk
constexpr uintptr_t kAddrMutexUnlock               = 0x140164890ULL; // LeaveCriticalSection thunk
constexpr uintptr_t kAddrUpdateGraphVoices         = 0x141077CF0ULL; // SoundGraphVoiceUpdater::update(graphRunner*)
constexpr uintptr_t kAddrUpdateGraphVoicesEnd      = 0x141077D03ULL;
constexpr uintptr_t kAddrAudioCoreAllocCmd         = 0x140FF2AB0ULL; // void* __fastcall AudioCoreAllocCmd(audioCoreSys*, uint32 bytes)
constexpr uintptr_t kAddrAudioCoreAllocCmdEnd      = 0x140FF2C02ULL;
constexpr uintptr_t kAddrAudioVoiceSetPauseState   = 0x140FF63B0ULL; // void __fastcall AudioCore::Voice::setPauseState(voice*, int32 state)
constexpr uintptr_t kAddrAudioVoiceSetPauseStateEnd = 0x140FF644DULL;
constexpr uintptr_t kAddrCallbackNodeCtor          = 0x140FF4EC0ULL; // AudioCoreCallbackNode* __fastcall CallbackNode::ctor(node*) (leaf)
constexpr uintptr_t kAddrCallbackArrayAddNode      = 0x140FF5170ULL; // bool __fastcall CallbackListArray::addNode(...) (returns false on success)
constexpr uintptr_t kAddrCallbackArrayAddNodeEnd   = 0x140FF51E1ULL;
constexpr uintptr_t kAddrAudioCoreActivateCb       = 0x140FF6840ULL; // void __fastcall AudioCore::System::activateCallback(sys*, node*) (leaf)
constexpr uintptr_t kAddrAudioCoreDeactivateCb     = 0x140FF5FE0ULL; // void __fastcall AudioCore::System::deactivateCallback(sys*, node*)
constexpr uintptr_t kAddrAudioCoreDeactivateCbEnd  = 0x140FF6017ULL;
constexpr uintptr_t kAddrAudioCoreDestroyCb        = 0x140FF6300ULL; // void __fastcall AudioCore::System::destroyCallback(sys*, node*) (leaf thunk)
constexpr uintptr_t kAddrCallbackArrayDestroyCb    = 0x140FF6310ULL; // void __fastcall CallbackListArray::destroyCallback(array*, node*)
constexpr uintptr_t kAddrCallbackArrayDestroyCbEnd = 0x140FF63A0ULL;
constexpr uintptr_t kAddrAudioCoreCompletePause    = 0x140FF4960ULL; // void __fastcall AudioCore::System::completePause(sys*) (chunk 1)
constexpr uintptr_t kAddrAudioCoreCompletePauseEnd = 0x140FF497AULL;
constexpr uintptr_t kAddrAudioCoreCompleteResume   = 0x140FF4A40ULL; // void __fastcall AudioCore::System::completeResume(sys*) (chunk 1)
constexpr uintptr_t kAddrAudioCoreCompleteResumeEnd = 0x140FF4A5AULL;
constexpr uintptr_t kAddrAudioCoreGetMixCycle      = 0x140FF2C10ULL; // uint32_t __fastcall AudioCore::System::getMixCycleCount(sys*) (leaf)
constexpr uintptr_t kAddrAudioCoreLock             = 0x140FF3380ULL; // void __fastcall AudioCore::System::lock(sys*) (leaf)
constexpr uintptr_t kAddrAudioCoreUnlock           = 0x140FF4820ULL; // void __fastcall AudioCore::System::unlock(sys*) (leaf)

constexpr size_t    kOffSoundSystemMutex           = 0x20ULL;        // SoundSystem::m_mutex (CRITICAL_SECTION)
constexpr size_t    kOffSoundGraphMgrAudioCoreSys  = 0x1418ULL;      // SoundGraphManager::m_audioCoreSys (AudioCore::System*)
constexpr size_t    kOffMixMgrTable                = 0x16F0ULL;      // live MixGroup entry array (slot 0 = global root)
constexpr size_t    kOffMixMgrStride               = 0x16F8ULL;      // uint32 stride
constexpr size_t    kOffMixMgrCount                = 0x1700ULL;      // uint32 count (slots 1..count)
constexpr size_t    kOffMixEntryGroup              = 0x00ULL;        // MixGroup*
constexpr size_t    kOffMixEntryPauseRef           = 0x0CULL;        // int32 pauseRefCount
constexpr size_t    kOffMixGroupName               = 0x10ULL;        // const char* Name

constexpr size_t    kOffGraphRunnerSoundGraph      = 0x160ULL;       // SoundGraph*
constexpr size_t    kOffSoundGraphFlags            = 0x5AULL;        // uint8 (bit 2 == 0x04 == graph paused)
constexpr size_t    kOffGraphRunnerVoices          = 0x178ULL;       // VoiceEntry* array
constexpr size_t    kOffGraphRunnerVoiceCount      = 0x19AULL;       // uint16 voiceCount
constexpr size_t    kVoiceEntryStride              = 0x28ULL;        // sizeof(VoiceEntry)
constexpr size_t    kOffVoiceEntryDesc             = 0x00ULL;        // PluginDesc** (firstFourCC = *(*(uint32_t**)desc))
constexpr size_t    kOffVoiceEntryAudioCoreVoice   = 0x08ULL;        // AudioCore::Voice*
constexpr size_t    kOffVoiceEntryActiveInstances  = 0x1CULL;        // uint16 activeInstanceCount (spawn gate @ 0x141077E4C)
constexpr size_t    kOffVoiceEntryPluginCount      = 0x20ULL;        // uint8 pluginCount
constexpr size_t    kOffVoiceEntryPausePluginIdx   = 0x21ULL;        // uint8 pausePluginIndex (0 == no 'Pau0' plugin)
constexpr size_t    kOffVoiceEntryFlags            = 0x22ULL;        // uint8 (bit 2 == 0x04 == voice paused)
constexpr size_t    kOffAudioCoreVoiceSystem       = 0x10ULL;        // AudioCore::System*
constexpr size_t    kOffAudioCoreVoiceLinkNode     = 0x28ULL;        // embedded list link { next, prev } on AudioCore::Voice
constexpr size_t    kOffAudioCoreVoicePluginCount  = 0x7CULL;        // uint8 pluginCount
constexpr size_t    kOffAudioCoreVoiceListState    = 0x7FULL;        // uint8 (0=active, 3=pendingPause, 4=paused, 5=pendingResume)
constexpr size_t    kOffAudioCoreVoicePauseState   = 0x80ULL;        // uint8 (0=PAUSED, 1=PAUSING, 2=RUNNING, 3=UNPAUSING)
constexpr size_t    kOffAudioCoreVoicePlugins      = 0x90ULL;        // void* plugins[pluginCount]
constexpr size_t    kOffAudioCoreSysPausedHead     = 0x18ULL;        // Voice+0x28 doubly-linked list (listState == 4)
constexpr size_t    kOffAudioCoreSysPendPauseHead  = 0x20ULL;        // Voice+0x28 doubly-linked list (listState == 3)
constexpr size_t    kOffAudioCoreSysPendResumeHead = 0x28ULL;        // Voice+0x28 doubly-linked list (listState == 5)
constexpr size_t    kOffAudioCoreSysActiveVoices   = 0x130ULL;       // ActiveVoiceSlot* (stride 0x10: [0]=Voice*, [8]=sortKey)
constexpr size_t    kOffAudioCoreActiveVoiceStride = 0x10ULL;        // sizeof(ActiveVoiceSlot)
constexpr size_t    kOffAudioCoreSysCallbackArray  = 0x150ULL;       // CallbackListArray (slot 0 @ +0x150, stride 0x38)
constexpr size_t    kOffAudioCoreSysActiveCount    = 0x238ULL;       // uint16 activeVoiceCount
constexpr uint32_t  kFourCCSub0                    = 0x53756230u;    // 'Sub0' submix bus
constexpr uint32_t  kFourCCDac0                    = 0x44616330u;    // 'Dac0' DAC output bus

// Selective UI-Menu schematic entity pumping
constexpr uintptr_t kGlobalClientSeqUpdaters  = 0x141CF5370ULL; // void*[9] (UpdatePass 0..8)
constexpr uintptr_t kGlobalClientStopWatchUpds = 0x141CF1750ULL; // void*[9] (StopWatchEntity Client updaters, UpdatePass 0..8)
constexpr uintptr_t kGlobalClientDelayUpdater = 0x141CF1810ULL; // DelayEntity Client updater*
constexpr uintptr_t kGlobalClientIntDeltaUpd  = 0x141DAB1C0ULL; // IntegerDeltaEntity Client updater*
constexpr uintptr_t kGlobalClientDeltaUpd     = 0x141DAB1B0ULL; // DeltaEntity Client updater*
constexpr uintptr_t kGlobalLetterBoxUpdater   = 0x141D8B898ULL; // LetterBoxUpdater* (Pass 1)
constexpr uintptr_t kGlobalDestManagerUpd     = 0x141D86860ULL; // ClientDestinationManagerEntity updater* (Pass 1)
constexpr uintptr_t kGlobalUiDestTrackerUpd   = 0x141D994C0ULL; // ClientUIDestinationTrackerEntity updater* (Pass 1)
constexpr uintptr_t kGlobalUiPoiProviderUpd   = 0x141D9EB00ULL; // ClientUIPointOfInterestProviderEntity updater* (Pass 2)
constexpr uintptr_t kGlobalUiCollectiblePoiUpd = 0x141D9EB10ULL; // ClientUISelectedCollectibleDecoratorPointOfInterestProviderEntity updater* (Pass 2)
constexpr uintptr_t kGlobalUiEventPoiUpd      = 0x141D9EB20ULL; // ClientUISelectedEventDecoratorPointOfInterestProviderEntity updater* (Pass 2)
constexpr uintptr_t kGlobalRemotePadStatusUpd = 0x141D90E68ULL; // RemotePadStatusEntity updater* (Pass 2)
constexpr uintptr_t kGlobalUiEntityManagerUpd = 0x141D95410ULL; // ClientUIEntityManagerEntity updater* (Pass 2)

constexpr uintptr_t kAddrFlushPending         = 0x14024B430ULL; // EntityUpdaterBase::flushPending(updater*)
constexpr uintptr_t kAddrFlushPendingEnd      = 0x14024B4F4ULL;
constexpr uintptr_t kAddrFlushDeferredSeq     = 0x14023D170ULL; // SequenceEntityUpdater::flushDeferredCmds(updater*)
constexpr uintptr_t kAddrFlushDeferredSeqEnd  = 0x14023D1A3ULL;
constexpr uintptr_t kAddrSeqUpdateSingle      = 0x140241120ULL; // SequenceEntity::updateSingle(seq*, float targetTime, float curTime, bool flag)
constexpr uintptr_t kAddrSeqUpdateSingleEnd   = 0x140241421ULL;
constexpr uintptr_t kAddrDelayUpdater         = 0x140225A20ULL; // DelayEntity updater (verified for signature/bounds)
constexpr uintptr_t kAddrDelayUpdaterEnd      = 0x140225BEBULL;
constexpr uintptr_t kAddrStopWatchUpdater     = 0x140225F80ULL; // StopWatchEntity updater (verified for signature/bounds)
constexpr uintptr_t kAddrStopWatchUpdaterEnd  = 0x140225FB4ULL;
constexpr uintptr_t kAddrStopWatchGetMultProp = 0x1412A8A30ULL; // StopWatchEntityData Multiplier prop resolver
constexpr uintptr_t kAddrStopWatchGetMultEnd  = 0x1412A8A77ULL;
constexpr uintptr_t kAddrStopWatchGetTrigProp = 0x1412A8FE0ULL; // StopWatchEntityData TriggerTime prop resolver
constexpr uintptr_t kAddrStopWatchGetTrigEnd  = 0x1412A9027ULL;
constexpr uintptr_t kAddrBusFireEvent         = 0x14023CEE0ULL; // EntityBus::fireEvent(bus*, data*, event*)
constexpr uintptr_t kAddrBusFireEventEnd      = 0x14023CF31ULL;
constexpr uintptr_t kAddrBusFireEventByHash   = 0x14023CE00ULL; // EntityBus::fireEventByHash(bus*, data*, uint32 hash)
constexpr uintptr_t kAddrBusFireEventByHashEnd = 0x14023CEADULL;
constexpr uintptr_t kAddrEntityFireEvent      = 0x140240550ULL; // Entity::fireEvent(entity*, bus*, data*, uint32 hash)
constexpr uintptr_t kAddrEntityFireEventEnd   = 0x140240603ULL;
constexpr uintptr_t kAddrGetBusInfo           = 0x14023B600ULL; // EntityBus::getBusInfo(bus*, BusInfo* out)
constexpr uintptr_t kAddrGetBusInfoEnd        = 0x14023B64AULL;
constexpr uintptr_t kAddrIntDeltaGetProp      = 0x14137CC60ULL; // IntegerDeltaEntityData prop resolver
constexpr uintptr_t kAddrIntDeltaGetPropEnd   = 0x14137CCA7ULL;
constexpr uintptr_t kAddrFloatDeltaGetProp    = 0x1412956B0ULL; // DeltaEntityData prop resolver
constexpr uintptr_t kAddrFloatDeltaGetPropEnd = 0x1412956F7ULL;
constexpr uintptr_t kAddrPropGetPtr           = 0x140156620ULL; // void* PropGetPtr(PropRef*, TypeInfo*)
constexpr uintptr_t kAddrPropNotify           = 0x140150CB0ULL; // void PropNotify(void* outProp, bool notifyFlag)
constexpr uintptr_t kAddrPropNotifyEnd        = 0x140150E4CULL;
constexpr uintptr_t kAddrLetterBoxUpdate      = 0x1407E7BC0ULL; // LetterBoxUpdater::update(updater*, UpdateInfo*)
constexpr uintptr_t kAddrLetterBoxUpdateEnd   = 0x1407E7BE9ULL;
constexpr uintptr_t kAddrDestManagerUpdate    = 0x14075A060ULL; // ClientDestinationManagerEntity::update (split .pdata chunk 1; chunks 2..3 span 0x14075A088..0x14075A247)
constexpr uintptr_t kAddrDestManagerUpdateEnd = 0x14075A088ULL;
constexpr uintptr_t kAddrUiDestTrackerUpdate  = 0x1409822D0ULL; // ClientUIDestinationTrackerEntity::update
constexpr uintptr_t kAddrUiDestTrackerUpdateEnd = 0x1409823B3ULL;
constexpr uintptr_t kAddrUiPoiProviderUpdate  = 0x1409E2300ULL; // ClientUIPointOfInterestProviderEntity::update
constexpr uintptr_t kAddrUiPoiProviderEnd     = 0x1409E2348ULL;
constexpr uintptr_t kAddrUiCollectiblePoiUpdate = 0x1409E2420ULL; // ClientUISelectedCollectibleDecoratorPointOfInterestProviderEntity::update
constexpr uintptr_t kAddrUiCollectiblePoiEnd  = 0x1409E2479ULL;
constexpr uintptr_t kAddrUiEventPoiUpdate     = 0x1409E2500ULL; // ClientUISelectedEventDecoratorPointOfInterestProviderEntity::update
constexpr uintptr_t kAddrUiEventPoiEnd        = 0x1409E2559ULL;
constexpr uintptr_t kAddrRemotePadStatusUpdate = 0x1408BA420ULL; // RemotePadStatusEntity::update
constexpr uintptr_t kAddrRemotePadStatusEnd   = 0x1408BA45CULL;
constexpr uintptr_t kAddrUiEntityManagerUpdate = 0x14092BDB0ULL; // ClientUIEntityManagerEntity::update
constexpr uintptr_t kAddrUiEntityManagerEnd   = 0x14092BDD9ULL;

constexpr uintptr_t kTypeInfoInt32            = 0x141F2F328ULL;
constexpr uintptr_t kTypeInfoFloat32          = 0x141F2F2A8ULL;

constexpr size_t    kOffUpdaterVecBegin       = 0x18ULL;        // vector.mpBegin
constexpr size_t    kOffUpdaterVecEnd         = 0x20ULL;        // vector.mpEnd
constexpr size_t    kOffSeqPlayState          = 0x68ULL;        // uint32 (1 == playing)
constexpr size_t    kOffDelayPendingCount     = 0x30ULL;        // uint8 pending timer count on DelayEntity
constexpr size_t    kOffEventId               = 0x08ULL;        // EntityEvent::eventId (uint32)
constexpr uint32_t  kEventDelayOut            = 0x0B87DF4Bu;    // "Out"
constexpr uint32_t  kEventStopWatchOnTrigger  = 0x75C0D0DCu;    // "OnTrigger"
constexpr uint32_t  kEventIntDeltaIncrement   = 0xEF11CF98u;    // "OnIncrement"
constexpr uint32_t  kEventIntDeltaDecrement   = 0xFAD0490Fu;    // "OnDecrement"
constexpr size_t    kOffStopWatchTime         = 0x30ULL;        // float m_time
constexpr size_t    kOffStopWatchTriggered    = 0x34ULL;        // uint8 m_triggered
constexpr size_t    kOffStopWatchOutTimeProp  = 0x38ULL;        // void* m_outTimeProp
constexpr size_t    kOffDeltaPrevValue        = 0x30ULL;        // int32 / float previous value
constexpr size_t    kOffDeltaInitialized      = 0x34ULL;        // uint8 initialized flag
constexpr size_t    kOffDeltaOutProp          = 0x38ULL;        // void* output property handle

constexpr size_t    kOffBusFlags              = 0x14ULL;        // (flags >> 26) & 3 == bus kind
constexpr size_t    kOffBusParent             = 0x08ULL;        // parent EntityBus*
constexpr size_t    kOffBusDataDefault        = 0x20ULL;        // kind == 0 EntityBusData*
constexpr size_t    kOffBusExposedObj         = 0x40ULL;        // kind == 1 FullEntityBus -> DataBus::m_exposedObject (ReferenceObjectData*)
constexpr size_t    kOffRefObjBlueprint       = 0x18ULL;        // ReferenceObjectData::Blueprint (Blueprint*)
constexpr size_t    kOffAssetName             = 0x10ULL;        // Asset::Name (const char*)
constexpr uintptr_t kBlueprintVtableMin       = 0x1413AA000ULL; // .rdata vtable lower bound
constexpr uintptr_t kBlueprintVtableMax       = 0x1419F0288ULL; // .rdata vtable upper bound

// Verified unpacked prologue byte signatures
constexpr uint8_t kSigMainUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24,
};
constexpr uint8_t kSigMainSetPaused[4] = {0x88, 0x51, 0x22, 0xC3};
constexpr uint8_t kSigMainIsPaused[5]  = {0x0F, 0xB6, 0x41, 0x22, 0xC3};
constexpr uint8_t kSigMainIsServerReady[16] = {
    0x48, 0x8B, 0x51, 0x50, 0x48, 0x85, 0xD2, 0x75,
    0x03, 0xB0, 0x01, 0xC3, 0x33, 0xC0, 0x38, 0x82,
};
constexpr uint8_t kSigGetSessionClockTime[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8D,
    0x99, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xCB,
};
constexpr uint8_t kSigSoundSysSetPaused[12] = {
    0x48, 0x8B, 0x0D, 0xC1, 0xEF, 0xD7, 0x00, 0xE9,
    0x04, 0xD0, 0x00, 0x00,
};
constexpr uint8_t kSigMixManagerSetPaused[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x7C,
    0x24, 0x10, 0x4C, 0x8B, 0xD9, 0x48, 0x85, 0xD2,
};
constexpr uint8_t kSigMutexLock[7]   = {0x48, 0xFF, 0x25, 0xE1, 0x71, 0x24, 0x01};
constexpr uint8_t kSigMutexUnlock[7] = {0x48, 0xFF, 0x25, 0x19, 0x59, 0x24, 0x01};
constexpr uint8_t kSigUpdateGraphVoices[16] = {
    0x40, 0x55, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x91,
    0x90, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05, 0xB5,
};
constexpr uint8_t kSigAudioCoreAllocCmd[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kSigAudioVoiceSetPauseState[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0x85, 0xD2, 0x0F, 0x84, 0xFA, 0x00, 0x00,
};
constexpr uint8_t kSigCallbackNodeCtor[16] = {
    0x48, 0x8D, 0x05, 0x21, 0x78, 0x3D, 0x00, 0x33,
    0xD2, 0x48, 0x89, 0x11, 0x48, 0x89, 0x41, 0x18,
};
constexpr uint8_t kSigCallbackArrayAddNode[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kSigAudioCoreActivateCb[16] = {
    0x0F, 0xB6, 0x42, 0x28, 0x4C, 0x8B, 0xC1, 0x3C,
    0x03, 0x74, 0x13, 0x0F, 0xB6, 0xC8, 0x48, 0x83,
};
constexpr uint8_t kSigAudioCoreDeactivateCb[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xDA, 0x48, 0x8B, 0xD1, 0x0F, 0xB6, 0x43, 0x28,
};
constexpr uint8_t kSigAudioCoreDestroyCb[12] = {
    0x48, 0x81, 0xC1, 0x50, 0x01, 0x00, 0x00, 0xE9,
    0x04, 0x00, 0x00, 0x00,
};
constexpr uint8_t kSigCallbackArrayDestroyCb[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xF9,
};
constexpr uint8_t kSigAudioCoreCompletePause[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x41,
    0x54, 0x48, 0x83, 0xEC, 0x50, 0x4C, 0x8B, 0x61,
};
constexpr uint8_t kSigAudioCoreCompleteResume[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x41,
    0x54, 0x48, 0x83, 0xEC, 0x50, 0x4C, 0x8B, 0x61,
};
constexpr uint8_t kSigAudioCoreGetMixCycle[7] = {
    0x8B, 0x81, 0x20, 0x02, 0x00, 0x00, 0xC3,
};
constexpr uint8_t kSigAudioCoreLock[16] = {
    0x48, 0x8B, 0x81, 0x00, 0x01, 0x00, 0x00, 0x48,
    0x85, 0xC0, 0x75, 0x0E, 0x48, 0x8B, 0x89, 0x18,
};
constexpr uint8_t kSigAudioCoreUnlock[16] = {
    0x48, 0x8B, 0x81, 0x08, 0x01, 0x00, 0x00, 0x48,
    0x85, 0xC0, 0x75, 0x0E, 0x48, 0x8B, 0x89, 0x18,
};
constexpr uint8_t kSigFlushPending[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigFlushDeferredSeq[16] = {
    0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74,
    0x24, 0x20, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x40,
};
constexpr uint8_t kSigSeqUpdateSingle[16] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41,
    0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x00,
};
constexpr uint8_t kSigDelayUpdater[16] = {
    0x4C, 0x8B, 0xDC, 0x56, 0x57, 0x41, 0x56, 0x48,
    0x81, 0xEC, 0x70, 0x03, 0x00, 0x00, 0x48, 0xC7,
};
constexpr uint8_t kSigStopWatchUpdater[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20, 0x41,
};
constexpr uint8_t kSigStopWatchGetMultProp[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x33, 0xC0,
    0x4D, 0x8B, 0xD0, 0x48, 0x8B, 0xDA, 0x48, 0x89,
};
constexpr uint8_t kSigStopWatchGetTrigProp[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x33, 0xC0,
    0x4D, 0x8B, 0xD0, 0x48, 0x8B, 0xDA, 0x48, 0x89,
};
constexpr uint8_t kSigBusFireEvent[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41,
    0x14, 0x49, 0x8B, 0xF8, 0x4C, 0x8B, 0xC9, 0xC1,
};
constexpr uint8_t kSigBusFireEventByHash[16] = {
    0x48, 0x83, 0xEC, 0x48, 0x48, 0xC7, 0x44, 0x24,
    0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x4C, 0x8B, 0xC9,
};
constexpr uint8_t kSigEntityFireEvent[16] = {
    0x48, 0x83, 0xEC, 0x48, 0x48, 0xC7, 0x44, 0x24,
    0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x4D, 0x8B, 0xD8,
};
constexpr uint8_t kSigGetBusInfo[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41,
    0x14, 0x48, 0x8B, 0xDA, 0xC1, 0xE8, 0x1A, 0x83,
};
constexpr uint8_t kSigIntDeltaGetProp[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x33, 0xC0,
    0x4D, 0x8B, 0xD0, 0x48, 0x8B, 0xDA, 0x48, 0x89,
};
constexpr uint8_t kSigFloatDeltaGetProp[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x33, 0xC0,
    0x4D, 0x8B, 0xD0, 0x48, 0x8B, 0xDA, 0x48, 0x89,
};
constexpr uint8_t kSigPropGetPtr[16] = {
    0x48, 0x8B, 0x01, 0x48, 0x85, 0xC0, 0x74, 0x11,
    0x48, 0x8B, 0x00, 0x48, 0x85, 0xC0, 0x74, 0x09,
};
constexpr uint8_t kSigPropNotify[16] = {
    0x40, 0x55, 0x56, 0x57, 0x48, 0x8D, 0xAC, 0x24,
    0x80, 0xF0, 0xFF, 0xFF, 0xB8, 0x80, 0x10, 0x00,
};
constexpr uint8_t kSigLetterBoxUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x57, 0x41,
    0x56, 0x48, 0x83, 0xEC, 0x40, 0x4C, 0x8B, 0xF2,
};
constexpr uint8_t kSigDestManagerUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C,
    0x24, 0x18, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigUiDestTrackerUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigUiPoiProviderUpdate[16] = {
    0x40, 0x53, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC,
    0x50, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0xE8,
};
constexpr uint8_t kSigUiCollectiblePoiUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x0F,
};
constexpr uint8_t kSigUiEventPoiUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x0F,
};
constexpr uint8_t kSigRemotePadStatusUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xF9, 0xE8, 0xFE, 0x0F,
};
constexpr uint8_t kSigUiEntityManagerUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C,
    0x24, 0x20, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20,
};

// Audio MixGroup exclusions (all direct siblings under "[1] All" — zero parent/child overlap):
// - "UI/HUD"        ([7]): Pause/Map/Settings clicks & fe_showmap/fe_maphide swooshes
// - "UI_FullScreen" ([8]): fullscreen UI cues
// - "Music"         ([6]): native -11.5 dB ducked Pause Menu music
constexpr const char* kExcludedMixGroupNames[3] = {
    "UI/HUD",
    "UI_FullScreen",
    "Music",
};

// UI/Menu EntityBus Asset::Name prefixes allowed to tick on realDeltaTime while paused
constexpr const char* kAllowedUiBusPrefixes[] = {
    "UI/Menu/",
    "UI/PhotoMode/",
    "UI/Bootflow/",
    "UI/SignInFlow/",
    "UI/Common/",
    "UI/Flow/LetterBox",
};

// Function pointer typedefs
using FnMainSetPaused       = void(__fastcall*)(void* mainPtr, bool paused);
using FnMainIsPaused        = bool(__fastcall*)(void* mainPtr);
using FnMainIsServerReady   = bool(__fastcall*)(void* mainPtr);
using FnMixManagerSetPaused     = void(__fastcall*)(void* mixMgr, void* mixGroup, bool paused);
using FnMutexOp                 = void(__fastcall*)(void* mutexPtr);
using FnAudioCoreAllocCmd       = void*(__fastcall*)(void* audioCoreSys, uint32_t bytes);
using FnAudioVoiceSetPauseState = void(__fastcall*)(void* audioCoreVoice, int32_t state);
using FnAudioCorePreMixCb       = void(__fastcall*)(void* userData, float deltaSec);
struct AudioCoreCallbackNode;
using FnCallbackNodeCtor        = AudioCoreCallbackNode*(__fastcall*)(AudioCoreCallbackNode* node);
using FnCallbackArrayAddNode    = bool(__fastcall*)(
    void* callbackListArray,
    AudioCoreCallbackNode* node,
    FnAudioCorePreMixCb callback,
    void* userData,
    const char* name,
    int32_t slot,
    uint32_t flags);
using FnAudioCoreCallbackOp     = void(__fastcall*)(void* audioCoreSys, AudioCoreCallbackNode* node);
using FnAudioCoreSystemOp       = void(__fastcall*)(void* audioCoreSys);
using FnAudioCoreGetMixCycle    = uint32_t(__fastcall*)(void* audioCoreSys);
using FnFlushPending        = void(__fastcall*)(void* updater);
using FnSeqUpdateSingle     = void(__fastcall*)(void* seqEntity, float targetTime, float curTime, bool flag);
using FnBusFireEvent        = void(__fastcall*)(void* bus, void* data, void* entityEvent);
using FnBusFireEventByHash  = void(__fastcall*)(void* bus, void* data, uint32_t eventHash);
using FnEntityFireEvent     = void(__fastcall*)(void* entity, void* bus, void* data, uint32_t eventHash);
using FnEventScalarDtor     = void*(__fastcall*)(void* entityEvent, uint32_t flags);
using FnGetBusInfo          = void(__fastcall*)(void* bus, void* outBusInfo);
using FnGetDeltaProp        = void*(__fastcall*)(void* data, void* outPropRef, void* busInfo);
using FnPropGetPtr          = void*(__fastcall*)(void* propRef, void* typeInfo);
using FnPropNotify          = void(__fastcall*)(void* outProp, bool notifyFlag);
using FnUpdaterUpdate       = void(__fastcall*)(void* updater, const fb::UpdateInfo* updateInfo, void* queryData);

#pragma pack(push, 1)
struct XInputVibrationState {
    uint16_t wLeftMotorSpeed;
    uint16_t wRightMotorSpeed;
};
#pragma pack(pop)
static_assert(sizeof(XInputVibrationState) == 4, "Unexpected XInputVibrationState size!");
using FnXInputSetState = DWORD(WINAPI*)(DWORD dwUserIndex, XInputVibrationState* pVibration);

struct alignas(16) PaddedUpdateInfo {
    fb::UpdateInfo info{};
    uint8_t        tailPad[64 - sizeof(fb::UpdateInfo)]{};
};
static_assert(offsetof(fb::UpdateInfo, queryResult) == 0x00, "Unexpected UpdateInfo::queryResult offset!");
static_assert(offsetof(fb::UpdateInfo, deltaTime) == 0x08, "Unexpected UpdateInfo::deltaTime offset!");
static_assert(offsetof(fb::UpdateInfo, interpolationFactor) == 0x0C, "Unexpected UpdateInfo::interpolationFactor offset!");
static_assert(offsetof(fb::UpdateInfo, ticks) == 0x10, "Unexpected UpdateInfo::ticks offset!");
static_assert(offsetof(fb::UpdateInfo, updatePass) == 0x14, "Unexpected UpdateInfo::updatePass offset!");
static_assert(sizeof(PaddedUpdateInfo) == 64, "Unexpected PaddedUpdateInfo size!");

struct PauseVoiceCmd {
    uint32_t(__fastcall* exec)(const PauseVoiceCmd*);
    void*   voice;
    int32_t targetState;
    int32_t pad;
};
static_assert(sizeof(PauseVoiceCmd) == 0x18, "Unexpected PauseVoiceCmd size!");

// Native AudioCore pre-mix callback node (embedded at [Pau0 + 0x60..0x8F], verified @ 0x140FF4EC0/0x140FF5170)
struct AudioCoreCallbackNode {
    void*               link          = nullptr; // +0x00: internal pool CallbackLink* (NULL if uninitialized or cleared by 0x141006840)
    FnAudioCorePreMixCb callback      = nullptr; // +0x08: invoked @ 0x140FF5D67 with rcx=userData, xmm1=deltaSec
    void*               userData      = nullptr; // +0x10: AudioCore::System*
    const char*         name          = nullptr; // +0x18: static ASCII literal ("Pause")
    uint32_t            costTicks     = 0;       // +0x20
    uint32_t            overheadTicks = 0;       // +0x24
    uint8_t             slot          = 3u;      // +0x28: 0 = slot-0 pre-mix, 3 = unregistered sentinel
    uint8_t             flags         = 0u;      // +0x29: 1
    uint8_t             pad[6]{};                // +0x2A..+0x2F
};
static_assert(sizeof(AudioCoreCallbackNode) == 0x30, "Unexpected AudioCoreCallbackNode size!");
static_assert(offsetof(AudioCoreCallbackNode, slot) == 0x28, "Unexpected AudioCoreCallbackNode::slot offset!");

struct SavedSpawnGate {
    uint16_t index           = 0;
    uint16_t activeInstances = 0;
};

struct DelayEntry {
    uintptr_t entity;
    float     timeRemaining;
    uint32_t  pad;
    uintptr_t eventPtr;
};
static_assert(sizeof(DelayEntry) == 0x18, "Unexpected DelayEntry size!");

struct FiredDelay {
    uintptr_t entity;
    uintptr_t eventPtr;
};

struct BusInfoScratch {
    uintptr_t q[3]{};
};

struct PropRefScratch {
    uintptr_t q[2]{};
};

enum class GateFailReason : uint8_t {
    Eligible = 0,
    ConfigDisabled,
    NotInGame,
    NoLocalServer,
    RemoteClientsPresent,
    NotOfflineSinglePlayer,
    DrivingMenuClosed,
    PhotoModeResumed,
    ExternalUnpause,
    Shutdown,
};

const char* DescribeReason(GateFailReason reason) noexcept {
    switch (reason) {
    case GateFailReason::Eligible:               return "eligible";
    case GateFailReason::ConfigDisabled:         return "disabled in config/settings";
    case GateFailReason::NotInGame:              return "left ClientState_Ingame";
    case GateFailReason::NoLocalServer:          return "local server loading/absent";
    case GateFailReason::RemoteClientsPresent:   return "remote client detected";
    case GateFailReason::NotOfflineSinglePlayer: return "left offline Single-Player mode";
    case GateFailReason::DrivingMenuClosed:      return "Driving Pause Menu closed";
    case GateFailReason::PhotoModeResumed:       return "Photo Mode resumed/exited";
    case GateFailReason::ExternalUnpause:        return "engine cleared Main::m_isPaused";
    case GateFailReason::Shutdown:               return "DLL shutdown";
    default:                                     return "unknown";
    }
}

// ============================================================================
// Module State (Main / UI Thread Owned, Atomic Guards for Cross-Thread Queries)
// ============================================================================

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline>   g_mainUpdateHook{};
ru::NoDestruct<SafetyHookInline>   g_getSessionClockTimeHook{};
ru::NoDestruct<SafetyHookInline>   g_updateGraphVoicesHook{};
std::atomic<bool>                  g_installed{false};
std::atomic<bool>                  g_pausedByUs{false};
std::atomic<uint32_t>              g_activeHookCalls{0};

// Photo Mode pause / Slow-Mo state
std::atomic<bool>                  g_photoModePauseRequested{false};
std::atomic<bool>                  g_photoModeTimeScaleActive{false};
std::atomic<float>                 g_photoModeTimeScale{1.0f};
bool                               g_savedTimeScaleValid    = false;
float                              g_savedOriginalTimeScale = 1.0f;
uintptr_t                          g_savedTimeScaleGtsAddr  = 0;

class ScopedHookCallGuard {
public:
    ScopedHookCallGuard() noexcept {
        g_activeHookCalls.fetch_add(1U, std::memory_order_acq_rel);
    }

    ~ScopedHookCallGuard() noexcept {
        g_activeHookCalls.fetch_sub(1U, std::memory_order_acq_rel);
    }

    ScopedHookCallGuard(const ScopedHookCallGuard&) = delete;
    ScopedHookCallGuard& operator=(const ScopedHookCallGuard&) = delete;
};

// Virtual SessionClock pause-offset state (shared across Client & Server clock instances)
struct SessionClockSlot {
    uintptr_t ptr           = 0;
    double    lastRaw       = 0.0;
    double    lastOut       = 0.0;
    double    frozenVal     = 0.0;
    double    basePausedSec = 0.0;
    uint64_t  lastUseSeq    = 0;
    bool      frozenValid   = false;
};

SRWLOCK           g_clockLock = SRWLOCK_INIT;
double            g_invQpcFreq = 0.0;
bool              g_clockPaused = false;
int64_t           g_pauseStartQpc = 0;
double            g_clockTimeScale = 1.0;
int64_t           g_clockScaleStartQpc = 0;
double            g_totalPausedSec = 0.0;
uint64_t          g_clockUseSeq = 0;
SessionClockSlot  g_clockSlots[4]{};
std::atomic<bool> g_clockNeedsReset{false};
std::atomic<bool> g_soloSpSessionActive{false};
std::atomic<bool> g_uiContextUpdated{false};
std::atomic<bool> g_inGarageOrHideout{false};
std::atomic<bool> g_drivingMenuOpen{false};
std::atomic<bool> g_screenFadeActive{false};
std::atomic<bool> g_weatherValid{false};
std::atomic<bool> g_weatherWet{false};
std::atomic<uint64_t> g_mainFrameSequence{0ULL};

// WeatherGlobalEntity singleton (0x140A550E0 writes 0x141DB31B0; vtable 0x1415E5B60;
// Rain +0x40, Snow +0x44, Wetness +0x48 verified at 0x140A541A0 / 0x140A54B20).
constexpr uintptr_t kGlobalWeatherEntityPtr   = 0x141DB31B0ULL;
constexpr uintptr_t kVtableWeatherGlobal      = 0x1415E5B60ULL;
constexpr uintptr_t kOffWeatherRain           = 0x0040ULL;
constexpr uintptr_t kOffWeatherSnow           = 0x0044ULL;
constexpr uintptr_t kOffWeatherWetness        = 0x0048ULL;
constexpr float     kWeatherRainSnowThreshold = 0.01f;
constexpr float     kWeatherWetnessThreshold  = 0.02f;

// Throttled unpaused peer-connection probe cache (only used when pause menu & Photo Mode are closed
// and g_clockNeedsReset is true; pause/PhotoMode eligibility checks always probe live).
constexpr ULONGLONG      kUnpausedPeerProbeIntervalMs = 250ULL;
std::atomic<uintptr_t>   g_cachedPeerAddr{0};
std::atomic<ULONGLONG>   g_cachedPeerProbeMs{0};
std::atomic<int32_t>     g_cachedPeerActiveConns{-1};
std::atomic<bool>        g_cachedPeerNoRemote{false};

// Audio ref-count tracking (main thread only, always restored symmetrically)
bool      g_audioPausedRoot = false;
uintptr_t g_audioPausedMixMgr = 0;
uintptr_t g_audioPausedTableAddr = 0;
uintptr_t g_audioPausedExcluded[3]{};
size_t    g_audioPausedExcludedCount = 0;

// AudioCore slot-0 pre-mix callback node for 1-block non-'Pau0' voice fades (guarded by [audioCoreSys + 0x118])
AudioCoreCallbackNode  g_nonPau0CbNode{};
std::atomic<uintptr_t> g_registeredAudioCoreSys{0};

// One-shot diagnostic tracking for blocked Driving Pause Menu opens & screen-fade defer (main thread only)
uintptr_t      g_lastLoggedBlockedMenuRoot = 0;
GateFailReason g_lastLoggedBlockedReason   = GateFailReason::Eligible;
ULONGLONG      g_fadePauseDeferStartTick   = 0ULL;
bool           g_loggedFadePauseDefer      = false;

// Lock-free reentrancy guard (avoids static thread_local / .tls$ emission) & reusable pump scratch buffers
std::atomic<DWORD>      g_activePumpTid{0};
ru::NoDestruct<std::vector<uintptr_t>>  g_pumpTargetsScratch{};
ru::NoDestruct<std::vector<FiredDelay>> g_firedDelaysScratch{};
static_assert(std::is_trivially_destructible_v<decltype(g_pumpTargetsScratch)>);
static_assert(std::is_trivially_destructible_v<decltype(g_firedDelaysScratch)>);

class ScopedPumpGuard {
public:
    ScopedPumpGuard() noexcept {
        const DWORD tid = GetCurrentThreadId();
        DWORD expected = 0;
        m_acquired = g_activePumpTid.compare_exchange_strong(
            expected, tid, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    ~ScopedPumpGuard() noexcept {
        if (m_acquired) {
            g_activePumpTid.store(0, std::memory_order_release);
        }
    }

    bool Acquired() const noexcept { return m_acquired; }

    ScopedPumpGuard(const ScopedPumpGuard&) = delete;
    ScopedPumpGuard& operator=(const ScopedPumpGuard&) = delete;

private:
    bool m_acquired = false;
};

void SilenceXInputRumbleFallback() noexcept {
    static constexpr const wchar_t* kXInputDlls[] = {
        L"xinput1_4.dll",
        L"xinput1_3.dll",
        L"xinput9_1_0.dll",
    };

    for (const wchar_t* dllName : kXInputDlls) {
        HMODULE mod = GetModuleHandleW(dllName);
        if (!mod) {
            continue;
        }
        auto setState = reinterpret_cast<FnXInputSetState>(GetProcAddress(mod, "XInputSetState"));
        if (!setState) {
            continue;
        }
        XInputVibrationState zeroVib{0u, 0u};
        for (DWORD userIndex = 0; userIndex < 4u; ++userIndex) {
            setState(userIndex, &zeroVib);
        }
    }
}

// ============================================================================
// Low-Level Pointer, .pdata, String & SEH Safety Helpers
// ============================================================================

uint8_t ReadVolatileU8(uintptr_t addr) noexcept {
    return static_cast<uint8_t>(__iso_volatile_load8(reinterpret_cast<const volatile char*>(addr)));
}

ru::seh::FaultSite g_engineStateFault{"SinglePlayerPauseFix::EngineState"};

bool VerifyBytes(uintptr_t addr, const uint8_t* expected, size_t size) noexcept {
    if (!mem::IsMemoryReadable(addr, size)) {
        return false;
    }
    return std::memcmp(reinterpret_cast<const void*>(addr), expected, size) == 0;
}

char AsciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool AsciiEqualsIgnoreCase(const char* a, const char* b, size_t maxLen = 128) noexcept {
    if (!a || !b) {
        return false;
    }
    for (size_t i = 0; i < maxLen; ++i) {
        const char ca = AsciiLower(a[i]);
        const char cb = AsciiLower(b[i]);
        if (ca != cb) {
            return false;
        }
        if (ca == '\0') {
            return true;
        }
    }
    return false;
}

bool AsciiStartsWithIgnoreCase(const char* str, const char* prefix) noexcept {
    if (!str || !prefix) {
        return false;
    }
    for (size_t i = 0; prefix[i] != '\0'; ++i) {
        if (str[i] == '\0' || AsciiLower(str[i]) != AsciiLower(prefix[i])) {
            return false;
        }
    }
    return true;
}

bool ReadPtrSeh(uintptr_t addr, uintptr_t& outVal) noexcept {
    outVal = 0;
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        outVal = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outVal = 0;
        return false;
    }
}

bool ReadMainPausedSeh(void* mainPtr, bool& outPaused) noexcept {
    outPaused = false;
    const auto addr = reinterpret_cast<uintptr_t>(mainPtr);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        auto fn = reinterpret_cast<FnMainIsPaused>(kAddrMainIsPaused);
        outPaused = fn(mainPtr);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outPaused = false;
        return false;
    }
}

// ============================================================================
// 1. Authoritative Multi-Factor Single-Player Gate (All 5 Engine Checks)
// ============================================================================

struct PauseGateSnapshot {
    GateFailReason reason          = GateFailReason::NotInGame;
    bool           drivingMenuOpen = false;
    bool           soloSpSession   = false;
    bool           soloSpEligible  = false;
    bool           inGarage        = false;
    int32_t        clientState     = -1;
    uintptr_t      menuRoot        = 0;
    int32_t        isInGarage      = -1;
    uintptr_t      server          = 0;
    int32_t        serverReady     = -1;
    int32_t        activeConns     = -1;
    int32_t        authState       = -1;
    uintptr_t      allDriveSM      = 0;
    uintptr_t      curState        = 0;
    int32_t        smMode          = -1;
    char           curStateName[64]{};
};

void CopySafeAsciiName(const char* src, char (&dst)[64]) noexcept {
    dst[0] = '\0';
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(src))) {
        return;
    }
    size_t i = 0;
    for (; i < sizeof(dst) - 1u; ++i) {
        const char c = src[i];
        if (c == '\0') {
            break;
        }
        dst[i] = (c >= 0x20 && c <= 0x7E) ? c : '?';
    }
    dst[i] = '\0';
}

bool CountServerPeerConnectionsLockedSeh(uintptr_t serverPeerAddr, int32_t& outActiveConns, bool& outNoRemoteClients) noexcept {
    outActiveConns     = -1;
    outNoRemoteClients = false;
    if (!ru::seh::IsPlausibleUserPtr(serverPeerAddr)) {
        return false;
    }
    auto* cs = reinterpret_cast<CRITICAL_SECTION*>(serverPeerAddr + kOffServerPeerConnLock);
    bool locked = false;
    __try {
        EnterCriticalSection(cs);
        locked = true;
        __try {
            const uintptr_t connBegin = *reinterpret_cast<const uintptr_t*>(serverPeerAddr + kOffServerPeerConnBegin);
            const uintptr_t connEnd   = *reinterpret_cast<const uintptr_t*>(serverPeerAddr + kOffServerPeerConnEnd);
            if (connEnd >= connBegin && ((connEnd - connBegin) & 7ULL) == 0ULL) {
                const size_t connSlots = (connEnd - connBegin) / sizeof(uintptr_t);
                if (connSlots == 0u) {
                    outActiveConns     = 0;
                    outNoRemoteClients = true;
                } else if (connSlots <= 64u && ru::seh::IsPlausibleUserPtr(connBegin)) {
                    const auto* conns = reinterpret_cast<const uintptr_t*>(connBegin);
                    int32_t activeConnections = 0;
                    for (size_t i = 0; i < connSlots; ++i) {
                        if (conns[i] != 0ULL) {
                            ++activeConnections;
                        }
                    }
                    outActiveConns     = activeConnections;
                    outNoRemoteClients = (activeConnections <= 1);
                }
            }
        } __finally {
            if (locked) {
                LeaveCriticalSection(cs);
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outActiveConns     = -1;
        outNoRemoteClients = false;
        return false;
    }
}

void WaitForServerJobSeh(void* mainPtr) noexcept {
    if (!mainPtr || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(mainPtr))) {
        return;
    }
    __try {
        reinterpret_cast<void(__fastcall*)(void*)>(kAddrMainWaitForServerJob)(mainPtr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Check 3 helper end -> EvaluatePauseEligibilitySeh below
GateFailReason EvaluatePauseEligibilitySeh(
    void* mainPtr,
    bool photoModeWantsPause,
    bool photoModeNeedsSoloEval,
    PauseGateSnapshot& outSnap) noexcept {
    outSnap = {};

    const auto mainAddr = reinterpret_cast<uintptr_t>(mainPtr);
    if (!ru::seh::IsPlausibleUserPtr(mainAddr)) {
        outSnap.reason = GateFailReason::NotInGame;
        return outSnap.reason;
    }

    __try {
        // Always read Client::m_clientState so Main::update can reset the session clock offset
        // cleanly upon leaving ClientState_Ingame (e.g. returning to Main Menu / level reload).
        bool inGameOk = false;
        const uintptr_t clientAddr = *reinterpret_cast<const uintptr_t*>(mainAddr + kOffMainClient);
        if (ru::seh::IsPlausibleUserPtr(clientAddr)) {
            outSnap.clientState = *reinterpret_cast<const int32_t*>(clientAddr + kOffClientState);
            inGameOk = (outSnap.clientState == kClientStateIngame);
        }

        // Check 5: Driving Pause Menu singleton active with IsInGarage == false.
        // Also detects Hideout/Garage (IsInGarage != 0) for Photo Mode safety gating.
        const uintptr_t menuRootAddr = *reinterpret_cast<const uintptr_t*>(kGlobalMenuRootWidgetPtr);
        outSnap.menuRoot = menuRootAddr;
        if (ru::seh::IsPlausibleUserPtr(menuRootAddr) &&
            *reinterpret_cast<const uintptr_t*>(menuRootAddr) == kVtableMenuRootWidget) {
            const uintptr_t menuDataAddr = *reinterpret_cast<const uintptr_t*>(menuRootAddr + kOffEntityData);
            if (ru::seh::IsPlausibleUserPtr(menuDataAddr)) {
                const uint8_t isInGarage = *reinterpret_cast<const uint8_t*>(menuDataAddr + kOffMenuRootIsInGarage);
                outSnap.isInGarage = static_cast<int32_t>(isInGarage);
                if (isInGarage != 0u) {
                    outSnap.inGarage = true;
                } else {
                    outSnap.drivingMenuOpen = true;
                }
            }
        }

        const bool pauseBlockedByMenuOrMode =
            outSnap.inGarage || (!outSnap.drivingMenuOpen && !photoModeWantsPause && !photoModeNeedsSoloEval);

        // Fast early-out when neither Driving Pause Menu nor Photo Mode needs pause/solo evaluation
        // (or while in Hideout): skip Main::isServerReady, ServerPeer::m_connectionsLock CS, and
        // OnlineManager traversal whenever we are outside Ingame OR have no active/pending pause
        // session-clock offset to maintain.
        if (pauseBlockedByMenuOrMode &&
            (!inGameOk ||
             (!g_pausedByUs.load(std::memory_order_acquire) &&
              !g_clockNeedsReset.load(std::memory_order_acquire)))) {
            outSnap.reason = GateFailReason::DrivingMenuClosed;
            return outSnap.reason;
        }

        // Check 2: Local host authority (Server != nullptr && Server::m_isLoadingLevel == 0)
        // Main::vt[12] (0x14000CB40) returns (m_server == nullptr || [m_server + 0x80] == 0).
        bool localServerOk = false;
        const uintptr_t serverAddr = *reinterpret_cast<const uintptr_t*>(mainAddr + kOffMainServer);
        outSnap.server = serverAddr;
        if (ru::seh::IsPlausibleUserPtr(serverAddr)) {
            auto isServerReady = reinterpret_cast<FnMainIsServerReady>(kAddrMainIsServerReady);
            const bool ready = isServerReady(mainPtr);
            outSnap.serverReady = ready ? 1 : 0;
            localServerOk = ready;
        }

        // Check 4 (evaluated before Check 3 so lock-free checks can short-circuit ServerPeer CS
        // when pauseBlockedByMenuOrMode is true): Authoritative Single-Player / Offline verification
        // - OnlineRoot+0xE44 == 5 is Frostbite's authoritative isSignedInToBlaze() flag.
        // - Note: AllDriveSM+0x418 (smMode) is initialized to 0 and NOT written on offline SP start,
        //   so we validate authState + AllDriveSM state pointers instead of smMode.
        // - If authState != 5 (Offline / Blaze skipped): cannot be in multiplayer; allow
        //   allDriveSM == nullptr OR curState == spState (vtable 0x1415CCF08) OR curState == idleState.
        // - If authState == 5 (Signed into Blaze): strictly require allDriveSM != nullptr AND
        //   curState == spState (vtable 0x1415CCF08), which ONLY StartSinglePlayer/SinglePlayer enter.
        bool offlineSinglePlayerOk = false;
        if ((*reinterpret_cast<const uint32_t*>(kGlobalOnlineInitFlag) & 1u) != 0u) {
            const uintptr_t onlineMgr = *reinterpret_cast<const uintptr_t*>(kGlobalOnlineMgrPtr);
            if (ru::seh::IsPlausibleUserPtr(onlineMgr)) {
                const uintptr_t onlineRoot = *reinterpret_cast<const uintptr_t*>(onlineMgr + kOffOnlineMgrRoot);
                if (ru::seh::IsPlausibleUserPtr(onlineRoot) &&
                    *reinterpret_cast<const uintptr_t*>(onlineRoot) == kVtableOnlineRoot) {
                    const int32_t authState = *reinterpret_cast<const int32_t*>(onlineRoot + kOffOnlineRootAuthState);
                    outSnap.authState = authState;

                    uintptr_t allDriveSM = 0;
                    bool      smLayoutValid = true;
                    const uintptr_t onlineCtrl = *reinterpret_cast<const uintptr_t*>(onlineRoot + kOffOnlineRootController);
                    if (ru::seh::IsPlausibleUserPtr(onlineCtrl)) {
                        const uintptr_t candidateSM = *reinterpret_cast<const uintptr_t*>(onlineCtrl + kOffOnlineCtrlStateMach);
                        if (candidateSM != 0ULL) {
                            if (ru::seh::IsPlausibleUserPtr(candidateSM) &&
                                *reinterpret_cast<const uintptr_t*>(candidateSM) == kVtableAllDriveSM) {
                                allDriveSM = candidateSM;
                            } else {
                                smLayoutValid = false;
                            }
                        }
                    }
                    outSnap.allDriveSM = allDriveSM;

                    bool isSpState   = false;
                    bool isIdleState = false;
                    if (allDriveSM != 0ULL) {
                        const uintptr_t curState  = *reinterpret_cast<const uintptr_t*>(allDriveSM + kOffSMCurrentState);
                        const uintptr_t spState   = *reinterpret_cast<const uintptr_t*>(allDriveSM + kOffSMSinglePlayerState);
                        const uintptr_t idleState = *reinterpret_cast<const uintptr_t*>(allDriveSM + kOffSMIdleState);
                        outSnap.curState = curState;
                        outSnap.smMode   = *reinterpret_cast<const int32_t*>(allDriveSM + kOffSMMode);

                        if (ru::seh::IsPlausibleUserPtr(curState)) {
                            const char* stateName = *reinterpret_cast<const char* const*>(curState + kOffStateName);
                            CopySafeAsciiName(stateName, outSnap.curStateName);
                            isSpState   = (curState == spState &&
                                           *reinterpret_cast<const uintptr_t*>(curState) == kVtableSinglePlayerState);
                            isIdleState = (curState == idleState);
                        }
                    }

                    if (smLayoutValid) {
                        if (authState != kOnlineAuthSignedIn) {
                            offlineSinglePlayerOk = (allDriveSM == 0ULL) || isSpState || isIdleState;
                        } else {
                            offlineSinglePlayerOk = (allDriveSM != 0ULL) && isSpState;
                        }
                    }
                }
            }
        }

        // Check 3: Zero remote human clients (ServerPeer connections non-null count <= 1).
        // Acquires ServerPeer::m_connectionsLock (+0x3BA8) to synchronize against Job5 serverJob.
        // Always probed live whenever pause/PhotoMode is active or being evaluated; throttled to
        // 250 ms during unpaused driving when only maintaining session-clock offset validity.
        bool noRemoteClientsOk = false;
        if (ru::seh::IsPlausibleUserPtr(serverAddr) &&
            (!pauseBlockedByMenuOrMode || (inGameOk && localServerOk && offlineSinglePlayerOk))) {
            const uintptr_t serverPeerAddr = *reinterpret_cast<const uintptr_t*>(serverAddr + kOffServerPeer);
            if (ru::seh::IsPlausibleUserPtr(serverPeerAddr)) {
                const ULONGLONG nowTick = GetTickCount64();
                const bool useCachedPeer =
                    pauseBlockedByMenuOrMode &&
                    !g_pausedByUs.load(std::memory_order_acquire) &&
                    g_cachedPeerAddr.load(std::memory_order_acquire) == serverPeerAddr &&
                    nowTick >= g_cachedPeerProbeMs.load(std::memory_order_relaxed) &&
                    (nowTick - g_cachedPeerProbeMs.load(std::memory_order_relaxed)) < kUnpausedPeerProbeIntervalMs;
                if (useCachedPeer) {
                    outSnap.activeConns = g_cachedPeerActiveConns.load(std::memory_order_relaxed);
                    noRemoteClientsOk   = g_cachedPeerNoRemote.load(std::memory_order_relaxed);
                } else {
                    int32_t activeConns = -1;
                    if (CountServerPeerConnectionsLockedSeh(serverPeerAddr, activeConns, noRemoteClientsOk)) {
                        outSnap.activeConns = activeConns;
                        g_cachedPeerActiveConns.store(activeConns, std::memory_order_relaxed);
                        g_cachedPeerNoRemote.store(noRemoteClientsOk, std::memory_order_relaxed);
                        g_cachedPeerProbeMs.store(nowTick, std::memory_order_relaxed);
                        g_cachedPeerAddr.store(serverPeerAddr, std::memory_order_release);
                    }
                }
            }
        }

        outSnap.soloSpSession =
            inGameOk && localServerOk && noRemoteClientsOk && offlineSinglePlayerOk;
        outSnap.soloSpEligible = outSnap.soloSpSession && !outSnap.inGarage;

        if (pauseBlockedByMenuOrMode) {
            outSnap.reason = GateFailReason::DrivingMenuClosed;
            return outSnap.reason;
        }

        const bool drivingMenuWantsPause = outSnap.drivingMenuOpen && Config::IsSinglePlayerPauseEnabled();

        if (!inGameOk) {
            outSnap.reason = GateFailReason::NotInGame;
        } else if (!localServerOk) {
            outSnap.reason = GateFailReason::NoLocalServer;
        } else if (!noRemoteClientsOk) {
            outSnap.reason = GateFailReason::RemoteClientsPresent;
        } else if (!offlineSinglePlayerOk) {
            outSnap.reason = GateFailReason::NotOfflineSinglePlayer;
        } else if (photoModeWantsPause || drivingMenuWantsPause) {
            outSnap.reason = GateFailReason::Eligible;
        } else if (outSnap.drivingMenuOpen && !Config::IsSinglePlayerPauseEnabled()) {
            outSnap.reason = GateFailReason::ConfigDisabled;
        } else {
            outSnap.reason = GateFailReason::PhotoModeResumed;
        }

        return outSnap.reason;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outSnap.reason = GateFailReason::NotInGame;
        return outSnap.reason;
    }
}

bool ReadGameTimeSettingsTimeScaleSeh(uintptr_t& outGtsAddr, float& outScale) noexcept {
    outGtsAddr = 0;
    outScale   = 1.0f;
    __try {
        const uintptr_t gtsAddr = *reinterpret_cast<const uintptr_t*>(kGlobalGameTimeSettings);
        if (!ru::seh::IsPlausibleUserPtr(gtsAddr)) {
            return false;
        }
        outGtsAddr = gtsAddr;
        outScale   = *reinterpret_cast<const float*>(gtsAddr + kOffGtsTimeScale);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outGtsAddr = 0;
        outScale   = 1.0f;
        return false;
    }
}

bool WriteGameTimeSettingsTimeScaleSeh(uintptr_t gtsAddr, float scale) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(gtsAddr)) {
        return false;
    }
    __try {
        *reinterpret_cast<float*>(gtsAddr + kOffGtsTimeScale) = scale;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

void RestoreSavedTimeScaleIfActive() noexcept {
    if (!g_savedTimeScaleValid) {
        return;
    }
    uintptr_t liveGts = 0;
    float curScale = 1.0f;
    if (ReadGameTimeSettingsTimeScaleSeh(liveGts, curScale) && liveGts == g_savedTimeScaleGtsAddr) {
        const float restoreVal =
            (std::isfinite(g_savedOriginalTimeScale) && g_savedOriginalTimeScale > 0.0f)
                ? g_savedOriginalTimeScale
                : 1.0f;
        WriteGameTimeSettingsTimeScaleSeh(liveGts, restoreVal);
    }
    g_savedTimeScaleValid    = false;
    g_savedOriginalTimeScale = 1.0f;
    g_savedTimeScaleGtsAddr  = 0;
}

// ============================================================================
// 2. Native MixManager Audio Pause & Symmetric Ref-Count Restoration
// ============================================================================

class SoundSystemLockGuard {
public:
    explicit SoundSystemLockGuard(uintptr_t soundSysAddr) noexcept {
        if (ru::seh::IsPlausibleUserPtr(soundSysAddr)) {
            m_mutex = reinterpret_cast<void*>(soundSysAddr + kOffSoundSystemMutex);
            reinterpret_cast<FnMutexOp>(kAddrMutexLock)(m_mutex);
        }
    }

    ~SoundSystemLockGuard() noexcept {
        if (m_mutex) {
            reinterpret_cast<FnMutexOp>(kAddrMutexUnlock)(m_mutex);
        }
    }

    SoundSystemLockGuard(const SoundSystemLockGuard&) = delete;
    SoundSystemLockGuard& operator=(const SoundSystemLockGuard&) = delete;

private:
    void* m_mutex = nullptr;
};

struct MixTableInfo {
    uintptr_t tableAddr = 0;
    uint32_t  stride    = 0;
    uint32_t  count     = 0;
};

bool ReadMixTableInfoSeh(uintptr_t mixMgrAddr, MixTableInfo& outInfo) noexcept {
    outInfo = {};
    if (!ru::seh::IsPlausibleUserPtr(mixMgrAddr)) {
        return false;
    }
    __try {
        const uintptr_t tableAddr = *reinterpret_cast<const uintptr_t*>(mixMgrAddr + kOffMixMgrTable);
        const uint32_t  stride    = *reinterpret_cast<const uint32_t*>(mixMgrAddr + kOffMixMgrStride);
        const uint32_t  count     = *reinterpret_cast<const uint32_t*>(mixMgrAddr + kOffMixMgrCount);
        if (!ru::seh::IsPlausibleUserPtr(tableAddr) || stride < 0x14u || stride > 0x200u || count > 512u) {
            return false;
        }
        outInfo.tableAddr = tableAddr;
        outInfo.stride    = stride;
        outInfo.count     = count;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outInfo = {};
        return false;
    }
}

bool FindExcludedMixGroupsSeh(
    const MixTableInfo& info,
    uintptr_t (&outGroups)[3],
    size_t& outCount) noexcept {
    outCount = 0;
    for (size_t i = 0; i < 3; ++i) {
        outGroups[i] = 0;
    }
    if (!ru::seh::IsPlausibleUserPtr(info.tableAddr) || info.count == 0u) {
        return false;
    }

    __try {
        for (uint32_t slot = 1u; slot <= info.count; ++slot) {
            const uintptr_t entryAddr = info.tableAddr + static_cast<uintptr_t>(slot) * info.stride;
            const uintptr_t groupAddr = *reinterpret_cast<const uintptr_t*>(entryAddr + kOffMixEntryGroup);
            if (!ru::seh::IsPlausibleUserPtr(groupAddr)) {
                continue;
            }
            const char* namePtr = *reinterpret_cast<const char* const*>(groupAddr + kOffMixGroupName);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(namePtr))) {
                continue;
            }

            for (const char* targetName : kExcludedMixGroupNames) {
                if (!AsciiEqualsIgnoreCase(namePtr, targetName)) {
                    continue;
                }
                bool duplicate = false;
                for (size_t j = 0; j < outCount; ++j) {
                    if (outGroups[j] == groupAddr) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate && outCount < 3u) {
                    outGroups[outCount++] = groupAddr;
                }
                break;
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outCount = 0;
        return false;
    }
}

bool IsMixGroupPresentInTableSeh(const MixTableInfo& info, uintptr_t targetGroupAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(info.tableAddr) || !ru::seh::IsPlausibleUserPtr(targetGroupAddr) || info.count == 0u) {
        return false;
    }
    __try {
        for (uint32_t slot = 1u; slot <= info.count; ++slot) {
            const uintptr_t entryAddr = info.tableAddr + static_cast<uintptr_t>(slot) * info.stride;
            const uintptr_t groupAddr = *reinterpret_cast<const uintptr_t*>(entryAddr + kOffMixEntryGroup);
            if (groupAddr == targetGroupAddr) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadRootPauseRefCountSeh(const MixTableInfo& info, int32_t& outRefCount) noexcept {
    outRefCount = 0;
    if (!ru::seh::IsPlausibleUserPtr(info.tableAddr)) {
        return false;
    }
    __try {
        outRefCount = *reinterpret_cast<const int32_t*>(info.tableAddr + kOffMixEntryPauseRef);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outRefCount = 0;
        return false;
    }
}

bool PauseWorldAudio(size_t& outExcludedCount) noexcept {
    outExcludedCount = g_audioPausedExcludedCount;
    if (g_audioPausedRoot) {
        return true;
    }

    uintptr_t soundSysAddr = 0;
    uintptr_t mixMgrAddr   = 0;
    if (!ReadPtrSeh(kGlobalSoundSystemPtr, soundSysAddr) || !ru::seh::IsPlausibleUserPtr(soundSysAddr) ||
        !ReadPtrSeh(kGlobalMixManagerPtr, mixMgrAddr) || !ru::seh::IsPlausibleUserPtr(mixMgrAddr)) {
        return false;
    }

    SoundSystemLockGuard lock(soundSysAddr);

    MixTableInfo tableInfo{};
    if (!ReadMixTableInfoSeh(mixMgrAddr, tableInfo)) {
        return false;
    }

    uintptr_t excludedGroups[3]{};
    size_t excludedCount = 0;
    FindExcludedMixGroupsSeh(tableInfo, excludedGroups, excludedCount);

    auto mixSetPaused = reinterpret_cast<FnMixManagerSetPaused>(kAddrMixManagerSetPaused);
    auto* mixMgr = reinterpret_cast<void*>(mixMgrAddr);

    // Verified Frostbite signed-additive pause order (matches SoundPauseEntity 0x141061210):
    // 1. Pause global root (+1)
    // 2. Unpause each sibling excluded group (-1)
    mixSetPaused(mixMgr, nullptr, true);

    g_audioPausedRoot          = true;
    g_audioPausedMixMgr        = mixMgrAddr;
    g_audioPausedTableAddr     = tableInfo.tableAddr;
    g_audioPausedExcludedCount = 0;

    for (size_t i = 0; i < excludedCount; ++i) {
        mixSetPaused(mixMgr, reinterpret_cast<void*>(excludedGroups[i]), false);
        g_audioPausedExcluded[g_audioPausedExcludedCount++] = excludedGroups[i];
    }

    outExcludedCount = g_audioPausedExcludedCount;
    return true;
}

// ============================================================================
// 2.1 AudioCore Native Pause Bridge for Non-'Pau0' Generator Voices ('Gns0')
// ============================================================================
// GinsuPlayer engine voices ('Gns0') in PlayerCar_EnginePatch_NiD and
// Competitor_EnginePatch_NiD were cooked without a 'Pau0' control plugin
// (pausePluginIndex == 0), so SoundGraphVoiceUpdater (0x141077E71) skips them.
// Replicating 'Pau0''s exact AudioCore::Voice::setPauseState (0x140FF63B0) +
// slot-0 pre-mix callback ([audioCoreSys + 0x150], 0x140FF6840/0x140FF5FE0)
// advances 1->0 and 3->2 at 0x140FF26B4 after exactly 1 DSP block (256 samples,
// 5.33 ms) BEFORE completePause (0x140FF27EE), yielding click-free 'Sen0' fades
// with zero multi-block sawtooth buzz and zero pre-unlink full-gain pop blocks.

bool VoiceHasPau0PluginSeh(uintptr_t voiceAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(voiceAddr)) {
        return true;
    }
    __try {
        const uint8_t pluginCount = *reinterpret_cast<const uint8_t*>(voiceAddr + kOffAudioCoreVoicePluginCount);
        if (pluginCount == 0u || pluginCount > 32u) {
            return true;
        }
        for (uint8_t p = 0u; p < pluginCount; ++p) {
            const uintptr_t pluginPtr = *reinterpret_cast<const uintptr_t*>(
                voiceAddr + kOffAudioCoreVoicePlugins + static_cast<uintptr_t>(p) * sizeof(uintptr_t));
            if (ru::seh::IsPlausibleUserPtr(pluginPtr) &&
                *reinterpret_cast<const uintptr_t*>(pluginPtr) == kVtablePau0Plugin) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return true;
    }
}

bool ReadLiveAudioCoreSystemSeh(uintptr_t& outAudioCoreSys) noexcept {
    outAudioCoreSys = 0;
    __try {
        const uintptr_t sgMgr = *reinterpret_cast<const uintptr_t*>(kGlobalSoundGraphMgrPtr);
        if (!ru::seh::IsPlausibleUserPtr(sgMgr)) {
            return false;
        }
        const uintptr_t sysAddr = *reinterpret_cast<const uintptr_t*>(sgMgr + kOffSoundGraphMgrAudioCoreSys);
        if (!ru::seh::IsPlausibleUserPtr(sysAddr)) {
            return false;
        }
        outAudioCoreSys = sysAddr;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outAudioCoreSys = 0;
        return false;
    }
}

bool ReadAudioCoreMixCycleSeh(uintptr_t audioCoreSys, uint32_t& outCycle) noexcept {
    outCycle = 0;
    if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
        return false;
    }
    __try {
        outCycle = reinterpret_cast<FnAudioCoreGetMixCycle>(kAddrAudioCoreGetMixCycle)(
            reinterpret_cast<void*>(audioCoreSys));
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outCycle = 0;
        return false;
    }
}

void StepNonPau0PreMixSeh(uintptr_t sysAddr, bool& outShouldDeactivate) noexcept {
    outShouldDeactivate = true;
    if (!ru::seh::IsPlausibleUserPtr(sysAddr)) {
        return;
    }
    __try {
        const uintptr_t activeVoices = *reinterpret_cast<const uintptr_t*>(sysAddr + kOffAudioCoreSysActiveVoices);
        const uint16_t  activeCount  = *reinterpret_cast<const uint16_t*>(sysAddr + kOffAudioCoreSysActiveCount);
        if (ru::seh::IsPlausibleUserPtr(activeVoices) && activeCount > 0u && activeCount <= 512u) {
            auto setPauseState = reinterpret_cast<FnAudioVoiceSetPauseState>(kAddrAudioVoiceSetPauseState);
            for (uint16_t idx = 0u; idx < activeCount; ++idx) {
                const uintptr_t voiceAddr = *reinterpret_cast<const uintptr_t*>(
                    activeVoices + static_cast<uintptr_t>(idx) * kOffAudioCoreActiveVoiceStride);
                if (!ru::seh::IsPlausibleUserPtr(voiceAddr)) {
                    continue;
                }
                const uint8_t listState  = ReadVolatileU8(voiceAddr + kOffAudioCoreVoiceListState);
                const uint8_t pauseState = ReadVolatileU8(voiceAddr + kOffAudioCoreVoicePauseState);
                if (listState != 0u || (pauseState != 1u && pauseState != 3u)) {
                    continue;
                }
                if (VoiceHasPau0PluginSeh(voiceAddr)) {
                    continue;
                }
                if (pauseState == 1u) {
                    setPauseState(reinterpret_cast<void*>(voiceAddr), 0);
                } else {
                    setPauseState(reinterpret_cast<void*>(voiceAddr), 2);
                }
            }
        }
        const uintptr_t pendResume = *reinterpret_cast<const uintptr_t*>(sysAddr + kOffAudioCoreSysPendResumeHead);
        outShouldDeactivate = (pendResume == 0ULL);
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outShouldDeactivate = true;
    }
}

void __fastcall NonPau0PreMixCallback(void* userData, float /*deltaSec*/) {
    const auto sysAddr = reinterpret_cast<uintptr_t>(userData);
    if (!ru::seh::IsPlausibleUserPtr(sysAddr)) {
        return;
    }

    auto deactivateCb = reinterpret_cast<FnAudioCoreCallbackOp>(kAddrAudioCoreDeactivateCb);
    if (!g_installed.load(std::memory_order_acquire)) {
        if (g_registeredAudioCoreSys.load(std::memory_order_acquire) == sysAddr &&
            g_nonPau0CbNode.link != nullptr &&
            g_nonPau0CbNode.slot == 0u) {
            deactivateCb(userData, &g_nonPau0CbNode);
        }
        return;
    }

    bool shouldDeactivate = true;
    StepNonPau0PreMixSeh(sysAddr, shouldDeactivate);

    if (shouldDeactivate &&
        g_registeredAudioCoreSys.load(std::memory_order_acquire) == sysAddr &&
        g_nonPau0CbNode.link != nullptr &&
        g_nonPau0CbNode.slot == 0u) {
        deactivateCb(userData, &g_nonPau0CbNode);
    }
}

// Must be called while holding [audioCoreSys + 0x118] (guaranteed inside Hooked_UpdateGraphVoices).
bool EnsureNonPau0CallbackRegistered(uintptr_t audioCoreSys) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
        return false;
    }
    if (g_registeredAudioCoreSys.load(std::memory_order_acquire) == audioCoreSys &&
        g_nonPau0CbNode.link != nullptr &&
        g_nonPau0CbNode.slot == 0u) {
        return true;
    }

    reinterpret_cast<FnCallbackNodeCtor>(kAddrCallbackNodeCtor)(&g_nonPau0CbNode);
    const bool addFailed = reinterpret_cast<FnCallbackArrayAddNode>(kAddrCallbackArrayAddNode)(
        reinterpret_cast<void*>(audioCoreSys + kOffAudioCoreSysCallbackArray),
        &g_nonPau0CbNode,
        &NonPau0PreMixCallback,
        reinterpret_cast<void*>(audioCoreSys),
        "Pause",
        0,
        1u);
    if (addFailed || g_nonPau0CbNode.link == nullptr || g_nonPau0CbNode.slot != 0u) {
        g_registeredAudioCoreSys.store(0, std::memory_order_release);
        return false;
    }

    g_registeredAudioCoreSys.store(audioCoreSys, std::memory_order_release);
    // addNode inserts onto the active list immediately; deactivate until AudioCmd activates it.
    reinterpret_cast<FnAudioCoreCallbackOp>(kAddrAudioCoreDeactivateCb)(
        reinterpret_cast<void*>(audioCoreSys),
        &g_nonPau0CbNode);
    return true;
}

bool ShouldApplyAudioVoicePauseStateSeh(void* voice, int32_t targetState, uintptr_t& outAudioCoreSys) noexcept {
    outAudioCoreSys = 0;
    const auto addr = reinterpret_cast<uintptr_t>(voice);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        const uintptr_t audioCoreSys = *reinterpret_cast<const uintptr_t*>(addr + kOffAudioCoreVoiceSystem);
        if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
            return false;
        }
        const uint8_t listState  = ReadVolatileU8(addr + kOffAudioCoreVoiceListState);
        const uint8_t pauseState = ReadVolatileU8(addr + kOffAudioCoreVoicePauseState);
        bool ok = false;
        switch (targetState) {
        case 1:  ok = (listState == 0u && (pauseState == 2u || pauseState == 3u)); break;
        case 3:  ok = (listState == 4u && pauseState == 0u); break;
        case 2:  ok = (listState == 0u && pauseState == 1u); break;
        default: ok = false; break;
        }
        if (ok) {
            outAudioCoreSys = audioCoreSys;
        }
        return ok;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outAudioCoreSys = 0;
        return false;
    }
}

uint32_t __fastcall AudioCmd_SetVoicePauseState(const PauseVoiceCmd* cmd) {
    if (!g_installed.load(std::memory_order_acquire) || cmd == nullptr) {
        return static_cast<uint32_t>(sizeof(PauseVoiceCmd));
    }

    uintptr_t audioCoreSys = 0;
    if (ShouldApplyAudioVoicePauseStateSeh(cmd->voice, cmd->targetState, audioCoreSys)) {
        reinterpret_cast<FnAudioVoiceSetPauseState>(kAddrAudioVoiceSetPauseState)(
            cmd->voice,
            cmd->targetState);
        if ((cmd->targetState == 1 || cmd->targetState == 3) &&
            g_registeredAudioCoreSys.load(std::memory_order_acquire) == audioCoreSys &&
            g_nonPau0CbNode.link != nullptr &&
            g_nonPau0CbNode.slot == 0u) {
            reinterpret_cast<FnAudioCoreCallbackOp>(kAddrAudioCoreActivateCb)(
                reinterpret_cast<void*>(audioCoreSys),
                &g_nonPau0CbNode);
        }
    }
    return static_cast<uint32_t>(sizeof(PauseVoiceCmd));
}

struct GraphRunnerVoicesInfo {
    bool      graphPaused = false;
    uintptr_t voicesAddr  = 0;
    uint16_t  voiceCount  = 0;
};

bool ReadGraphRunnerVoicesInfoSeh(void* graphRunner, GraphRunnerVoicesInfo& outInfo) noexcept {
    outInfo = {};
    const auto runnerAddr = reinterpret_cast<uintptr_t>(graphRunner);
    if (!ru::seh::IsPlausibleUserPtr(runnerAddr)) {
        return false;
    }
    __try {
        const uintptr_t soundGraph = *reinterpret_cast<const uintptr_t*>(runnerAddr + kOffGraphRunnerSoundGraph);
        if (!ru::seh::IsPlausibleUserPtr(soundGraph)) {
            return false;
        }
        const uint8_t   graphFlags = *reinterpret_cast<const uint8_t*>(soundGraph + kOffSoundGraphFlags);
        const uintptr_t voicesAddr = *reinterpret_cast<const uintptr_t*>(runnerAddr + kOffGraphRunnerVoices);
        const uint16_t  voiceCount = *reinterpret_cast<const uint16_t*>(runnerAddr + kOffGraphRunnerVoiceCount);
        if (voiceCount == 0u || voiceCount > 256u || !ru::seh::IsPlausibleUserPtr(voicesAddr)) {
            return false;
        }
        outInfo.graphPaused = (((graphFlags >> 2u) & 1u) != 0u);
        outInfo.voicesAddr  = voicesAddr;
        outInfo.voiceCount  = voiceCount;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outInfo = {};
        return false;
    }
}

void SuppressPausedNonPau0SpawnsSeh(
    const GraphRunnerVoicesInfo& info,
    SavedSpawnGate (&outGates)[256],
    uint16_t& outGateCount) noexcept {
    outGateCount = 0;
    if (!ru::seh::IsPlausibleUserPtr(info.voicesAddr) || info.voiceCount == 0u || info.voiceCount > 256u) {
        return;
    }
    __try {
        for (uint16_t i = 0u; i < info.voiceCount; ++i) {
            const uintptr_t veAddr = info.voicesAddr + static_cast<uintptr_t>(i) * kVoiceEntryStride;
            if (*reinterpret_cast<const uint8_t*>(veAddr + kOffVoiceEntryPausePluginIdx) != 0u) {
                continue;
            }
            if (*reinterpret_cast<const uint8_t*>(veAddr + kOffVoiceEntryPluginCount) == 0u) {
                continue;
            }
            // Only gate unspawned voices (acv == nullptr)
            if (*reinterpret_cast<const uintptr_t*>(veAddr + kOffVoiceEntryAudioCoreVoice) != 0ULL) {
                continue;
            }
            const uint8_t voiceFlags = *reinterpret_cast<const uint8_t*>(veAddr + kOffVoiceEntryFlags);
            if (!info.graphPaused && ((voiceFlags & 0x04u) == 0u)) {
                continue;
            }
            const uintptr_t descPtr = *reinterpret_cast<const uintptr_t*>(veAddr + kOffVoiceEntryDesc);
            if (!ru::seh::IsPlausibleUserPtr(descPtr)) {
                continue;
            }
            const uintptr_t firstPluginDesc = *reinterpret_cast<const uintptr_t*>(descPtr);
            if (!ru::seh::IsPlausibleUserPtr(firstPluginDesc)) {
                continue;
            }
            const uint32_t firstFourCC = *reinterpret_cast<const uint32_t*>(firstPluginDesc);
            if (firstFourCC == kFourCCSub0 || firstFourCC == kFourCCDac0) {
                continue;
            }
            auto* activeInstPtr = reinterpret_cast<uint16_t*>(veAddr + kOffVoiceEntryActiveInstances);
            const uint16_t instCount = *activeInstPtr;
            if (instCount > 0u && outGateCount < 256u) {
                outGates[outGateCount].index           = i;
                outGates[outGateCount].activeInstances = instCount;
                ++outGateCount;
                *activeInstPtr = 0u;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        // Any entries already suppressed remain recorded in outGates[0..outGateCount) for restore.
    }
}

void RestorePausedNonPau0SpawnsSeh(
    const GraphRunnerVoicesInfo& info,
    const SavedSpawnGate (&gates)[256],
    uint16_t gateCount) noexcept {
    if (gateCount == 0u || !ru::seh::IsPlausibleUserPtr(info.voicesAddr)) {
        return;
    }
    __try {
        for (uint16_t k = 0u; k < gateCount && k < 256u; ++k) {
            const uintptr_t veAddr = info.voicesAddr + static_cast<uintptr_t>(gates[k].index) * kVoiceEntryStride;
            *reinterpret_cast<uint16_t*>(veAddr + kOffVoiceEntryActiveInstances) = gates[k].activeInstances;
        }
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
    }
}

bool ComputeNonPau0VoiceCmdSeh(
    uintptr_t voiceEntryAddr,
    bool graphPaused,
    uintptr_t& outAudioCoreSys,
    uintptr_t& outVoiceAddr,
    int32_t& outTargetState) noexcept {
    outAudioCoreSys = 0;
    outVoiceAddr    = 0;
    outTargetState  = -1;

    if (!ru::seh::IsPlausibleUserPtr(voiceEntryAddr)) {
        return false;
    }

    __try {
        // Skip voices that already have a native 'Pau0' plugin or zero plugins
        if (*reinterpret_cast<const uint8_t*>(voiceEntryAddr + kOffVoiceEntryPausePluginIdx) != 0u) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(voiceEntryAddr + kOffVoiceEntryPluginCount) == 0u) {
            return false;
        }

        const uintptr_t acvAddr = *reinterpret_cast<const uintptr_t*>(voiceEntryAddr + kOffVoiceEntryAudioCoreVoice);
        if (!ru::seh::IsPlausibleUserPtr(acvAddr)) {
            return false;
        }

        // Skip submix ('Sub0') and DAC ('Dac0') bus voices; handle 'Gns0' and any other non-'Pau0' generator voice
        const uintptr_t descPtr = *reinterpret_cast<const uintptr_t*>(voiceEntryAddr + kOffVoiceEntryDesc);
        if (!ru::seh::IsPlausibleUserPtr(descPtr)) {
            return false;
        }
        const uintptr_t firstPluginDesc = *reinterpret_cast<const uintptr_t*>(descPtr);
        if (!ru::seh::IsPlausibleUserPtr(firstPluginDesc)) {
            return false;
        }
        const uint32_t firstFourCC = *reinterpret_cast<const uint32_t*>(firstPluginDesc);
        if (firstFourCC == kFourCCSub0 || firstFourCC == kFourCCDac0) {
            return false;
        }

        const uintptr_t audioCoreSys = *reinterpret_cast<const uintptr_t*>(acvAddr + kOffAudioCoreVoiceSystem);
        if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
            return false;
        }

        const uint8_t voiceFlags = *reinterpret_cast<const uint8_t*>(voiceEntryAddr + kOffVoiceEntryFlags);
        const bool    wantPaused = graphPaused || ((voiceFlags & 0x04u) != 0u);
        const uint8_t listState  = ReadVolatileU8(acvAddr + kOffAudioCoreVoiceListState);
        const uint8_t pauseState = ReadVolatileU8(acvAddr + kOffAudioCoreVoicePauseState);

        int32_t targetState = -1;
        if (wantPaused) {
            // Only queue PAUSING (1); NonPau0PreMixCallback transitions 1 -> 0 after 1 DSP block (0x140FF26B4).
            if (listState == 0u && (pauseState == 2u || pauseState == 3u)) {
                targetState = 1; // PAUSING (1-block Sen0 fade-out)
            }
        } else {
            // Queue UNPAUSING (3) for paused voices (NonPau0PreMixCallback transitions 3 -> 2 after 1 DSP block),
            // or cancel an in-flight PAUSING (1 -> 2) cleanly if unpaused mid-fade.
            if (listState == 4u && pauseState == 0u) {
                targetState = 3; // UNPAUSING (relink & 1-block Sen0 fade-in)
            } else if (listState == 0u && pauseState == 1u) {
                targetState = 2; // RUNNING
            }
        }

        if (targetState < 0) {
            return false;
        }

        outAudioCoreSys = audioCoreSys;
        outVoiceAddr    = acvAddr;
        outTargetState  = targetState;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outAudioCoreSys = 0;
        outVoiceAddr    = 0;
        outTargetState  = -1;
        return false;
    }
}

void __fastcall Hooked_UpdateGraphVoices(void* graphRunner) {
    ScopedHookCallGuard hookGuard;

    GraphRunnerVoicesInfo preInfo{};
    SavedSpawnGate        savedGates[256]{};
    uint16_t              savedGateCount = 0;
    const bool            hadPreInfo     = ReadGraphRunnerVoicesInfoSeh(graphRunner, preInfo);
    if (hadPreInfo) {
        SuppressPausedNonPau0SpawnsSeh(preInfo, savedGates, savedGateCount);
    }

    if (*g_updateGraphVoicesHook) {
        g_updateGraphVoicesHook->call<void>(graphRunner);
    }

    if (hadPreInfo && savedGateCount > 0u) {
        RestorePausedNonPau0SpawnsSeh(preInfo, savedGates, savedGateCount);
    }

    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }

    GraphRunnerVoicesInfo info{};
    if (!ReadGraphRunnerVoicesInfoSeh(graphRunner, info)) {
        return;
    }

    auto allocCmd = reinterpret_cast<FnAudioCoreAllocCmd>(kAddrAudioCoreAllocCmd);
    for (uint16_t i = 0; i < info.voiceCount; ++i) {
        uintptr_t audioCoreSys = 0;
        uintptr_t voiceAddr    = 0;
        int32_t   targetState  = -1;
        const uintptr_t veAddr = info.voicesAddr + static_cast<uintptr_t>(i) * kVoiceEntryStride;
        if (!ComputeNonPau0VoiceCmdSeh(veAddr, info.graphPaused, audioCoreSys, voiceAddr, targetState)) {
            continue;
        }

        if ((targetState == 1 || targetState == 3) && !EnsureNonPau0CallbackRegistered(audioCoreSys)) {
            continue;
        }

        auto* cmd = reinterpret_cast<PauseVoiceCmd*>(
            allocCmd(reinterpret_cast<void*>(audioCoreSys), static_cast<uint32_t>(sizeof(PauseVoiceCmd))));
        if (cmd != nullptr) {
            cmd->exec        = &AudioCmd_SetVoicePauseState;
            cmd->voice       = reinterpret_cast<void*>(voiceAddr);
            cmd->targetState = targetState;
            cmd->pad         = 0;
        }
    }
}

void ResumeStrandedNonPau0VoicesLockedSeh(uintptr_t audioCoreSys) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(audioCoreSys)) {
        return;
    }
    __try {
        auto* sys           = reinterpret_cast<void*>(audioCoreSys);
        auto  setPauseState = reinterpret_cast<FnAudioVoiceSetPauseState>(kAddrAudioVoiceSetPauseState);

        // (a) Settle any pendingPause (listState == 3) voices onto [audioCoreSys + 0x18] (listState == 4).
        if (*reinterpret_cast<const uintptr_t*>(audioCoreSys + kOffAudioCoreSysPendPauseHead) != 0ULL) {
            reinterpret_cast<FnAudioCoreSystemOp>(kAddrAudioCoreCompletePause)(sys);
        }

        // (b) Walk paused list [audioCoreSys + 0x18] and resume every non-'Pau0' voice (4 -> 3).
        uintptr_t node = *reinterpret_cast<const uintptr_t*>(audioCoreSys + kOffAudioCoreSysPausedHead);
        for (uint32_t hops = 0u; hops < 512u && ru::seh::IsPlausibleUserPtr(node); ++hops) {
            const uintptr_t nextNode = *reinterpret_cast<const uintptr_t*>(node);
            if (node > kOffAudioCoreVoiceLinkNode) {
                const uintptr_t voiceAddr = node - kOffAudioCoreVoiceLinkNode;
                if (ru::seh::IsPlausibleUserPtr(voiceAddr) && !VoiceHasPau0PluginSeh(voiceAddr)) {
                    setPauseState(reinterpret_cast<void*>(voiceAddr), 3);
                }
            }
            if (nextNode == node) {
                break;
            }
            node = nextNode;
        }

        // (c) Relink pendingResume (listState == 5) voices back into [audioCoreSys + 0x130] (listState == 0).
        if (*reinterpret_cast<const uintptr_t*>(audioCoreSys + kOffAudioCoreSysPendResumeHead) != 0ULL) {
            reinterpret_cast<FnAudioCoreSystemOp>(kAddrAudioCoreCompleteResume)(sys);
        }

        // (d) Finish any transitional non-'Pau0' voices (pauseState == 1 || 3) directly to RUNNING (2).
        const uintptr_t activeVoices = *reinterpret_cast<const uintptr_t*>(audioCoreSys + kOffAudioCoreSysActiveVoices);
        const uint16_t  activeCount  = *reinterpret_cast<const uint16_t*>(audioCoreSys + kOffAudioCoreSysActiveCount);
        if (ru::seh::IsPlausibleUserPtr(activeVoices) && activeCount > 0u && activeCount <= 512u) {
            for (uint16_t idx = 0u; idx < activeCount; ++idx) {
                const uintptr_t voiceAddr = *reinterpret_cast<const uintptr_t*>(
                    activeVoices + static_cast<uintptr_t>(idx) * kOffAudioCoreActiveVoiceStride);
                if (!ru::seh::IsPlausibleUserPtr(voiceAddr)) {
                    continue;
                }
                const uint8_t listState  = ReadVolatileU8(voiceAddr + kOffAudioCoreVoiceListState);
                const uint8_t pauseState = ReadVolatileU8(voiceAddr + kOffAudioCoreVoicePauseState);
                if (listState == 0u && (pauseState == 1u || pauseState == 3u) && !VoiceHasPau0PluginSeh(voiceAddr)) {
                    setPauseState(reinterpret_cast<void*>(voiceAddr), 2);
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
    }
}

void CleanupAudioCoreLockedSeh(uintptr_t audioCoreSys, uint32_t& outStartCycle, bool& outCycleValid) noexcept {
    outStartCycle = 0;
    outCycleValid = false;
    auto* sys = reinterpret_cast<void*>(audioCoreSys);

    reinterpret_cast<FnAudioCoreSystemOp>(kAddrAudioCoreLock)(sys);
    __try {
        if (g_registeredAudioCoreSys.load(std::memory_order_acquire) == audioCoreSys &&
            g_nonPau0CbNode.link != nullptr &&
            g_nonPau0CbNode.slot < 3u) {
            reinterpret_cast<FnAudioCoreCallbackOp>(kAddrAudioCoreDestroyCb)(sys, &g_nonPau0CbNode);
        }
        g_nonPau0CbNode = {};
        g_registeredAudioCoreSys.store(0, std::memory_order_release);

        ResumeStrandedNonPau0VoicesLockedSeh(audioCoreSys);
        outCycleValid = ReadAudioCoreMixCycleSeh(audioCoreSys, outStartCycle);
    } __finally {
        reinterpret_cast<FnAudioCoreSystemOp>(kAddrAudioCoreUnlock)(sys);
    }
}

void CleanupAndDrainAudioCoreOnShutdown() noexcept {
    uintptr_t audioCoreSys = 0;
    if (!ReadLiveAudioCoreSystemSeh(audioCoreSys)) {
        g_nonPau0CbNode = {};
        g_registeredAudioCoreSys.store(0, std::memory_order_release);
        return;
    }

    uint32_t startCycle = 0;
    bool     cycleValid = false;
    CleanupAudioCoreLockedSeh(audioCoreSys, startCycle, cycleValid);

    if (!cycleValid) {
        return;
    }

    // Wait for [audioCoreSys + 0x220] to advance by 2 mix cycles (~10.7 ms at 187.5 Hz, bounded ~25 ms)
    // matching RWMovie (0x140B9A9D8..0x140B9AA1E) so zero ASI .text pointers remain queued in [sys + 0x78].
    for (int iter = 0; iter < 25; ++iter) {
        uint32_t curCycle = 0;
        if (!ReadAudioCoreMixCycleSeh(audioCoreSys, curCycle)) {
            break;
        }
        if (static_cast<uint32_t>(curCycle - startCycle) >= 2u) {
            break;
        }
        Sleep(1);
    }
}

void RestoreWorldAudio() noexcept {
    if (!g_audioPausedRoot) {
        return;
    }

    const uintptr_t savedMixMgr    = g_audioPausedMixMgr;
    const uintptr_t savedTableAddr = g_audioPausedTableAddr;
    const size_t    savedCount     = g_audioPausedExcludedCount;
    uintptr_t       savedGroups[3]{};
    for (size_t i = 0; i < savedCount && i < 3u; ++i) {
        savedGroups[i] = g_audioPausedExcluded[i];
        g_audioPausedExcluded[i] = 0;
    }

    // Clear tracking immediately so a bailout can never double-decrement ref-counts
    g_audioPausedRoot          = false;
    g_audioPausedMixMgr        = 0;
    g_audioPausedTableAddr     = 0;
    g_audioPausedExcludedCount = 0;

    uintptr_t soundSysAddr = 0;
    uintptr_t mixMgrAddr   = 0;
    if (!ReadPtrSeh(kGlobalMixManagerPtr, mixMgrAddr) ||
        !ru::seh::IsPlausibleUserPtr(mixMgrAddr) ||
        mixMgrAddr != savedMixMgr) {
        return;
    }
    ReadPtrSeh(kGlobalSoundSystemPtr, soundSysAddr);

    SoundSystemLockGuard lock(soundSysAddr);

    MixTableInfo tableInfo{};
    if (!ReadMixTableInfoSeh(mixMgrAddr, tableInfo) || tableInfo.tableAddr != savedTableAddr) {
        return;
    }

    // Verify the global root pause ref-count is still positive BEFORE restoring any excluded
    // child group so an in-place mixer reset (rootRefCount == 0) can never leave UI/HUD,
    // UI_FullScreen, or Music incremented to +1 (permanently muted).
    int32_t rootRefCount = 0;
    if (!ReadRootPauseRefCountSeh(tableInfo, rootRefCount) || rootRefCount <= 0) {
        return;
    }

    auto mixSetPaused = reinterpret_cast<FnMixManagerSetPaused>(kAddrMixManagerSetPaused);
    auto* mixMgr = reinterpret_cast<void*>(mixMgrAddr);

    // Exact inverse order:
    // 1. Re-increment each cached excluded group (+1) if still live in MixManager's table
    // 2. Decrement global root (-1)
    for (size_t i = 0; i < savedCount && i < 3u; ++i) {
        if (IsMixGroupPresentInTableSeh(tableInfo, savedGroups[i])) {
            mixSetPaused(mixMgr, reinterpret_cast<void*>(savedGroups[i]), true);
        }
    }

    mixSetPaused(mixMgr, nullptr, false);
}

// ============================================================================
// 3. Selective UI-Menu Schematic Entity Pumping (Runs on realDeltaTime)
// ============================================================================

bool MatchesAllowedUiPrefix(const char* assetName) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(assetName))) {
        return false;
    }
    for (const char* prefix : kAllowedUiBusPrefixes) {
        if (AsciiStartsWithIgnoreCase(assetName, prefix)) {
            return true;
        }
    }
    return false;
}

bool IsUiMenuEntitySeh(uintptr_t entityAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }

    __try {
        uintptr_t busAddr = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffEntityBus);

        // Walk the full EntityBus parent chain (up to 16 hops) checking EVERY hop so nested
        // UI prefabs (e.g. UI/EaseOutAnimation, Audio/Prefabs/FloatDelta, GenericSpeedwallTemplate)
        // match via their UI/Menu/* ancestor while world/vehicle entities never match.
        for (int hop = 0; hop < 16 && ru::seh::IsPlausibleUserPtr(busAddr); ++hop) {
            const uint32_t flags = *reinterpret_cast<const uint32_t*>(busAddr + kOffBusFlags);
            const uint32_t kind  = (flags >> 26u) & 3u;

            if (kind == 1u) {
                // FullEntityBus: DataBus::m_exposedObject sits at bus + 0x40 -> Blueprint* at +0x18 -> Asset::Name at +0x10
                const uintptr_t refObj = *reinterpret_cast<const uintptr_t*>(busAddr + kOffBusExposedObj);
                if (ru::seh::IsPlausibleUserPtr(refObj)) {
                    const uintptr_t bp = *reinterpret_cast<const uintptr_t*>(refObj + kOffRefObjBlueprint);
                    if (ru::seh::IsPlausibleUserPtr(bp)) {
                        const uintptr_t bpVt = *reinterpret_cast<const uintptr_t*>(bp);
                        if (bpVt >= kBlueprintVtableMin && bpVt < kBlueprintVtableMax) {
                            const char* assetName = *reinterpret_cast<const char* const*>(bp + kOffAssetName);
                            if (MatchesAllowedUiPrefix(assetName)) {
                                return true;
                            }
                        }
                    }
                }
            } else if (kind == 0u) {
                const uintptr_t busData = *reinterpret_cast<const uintptr_t*>(busAddr + kOffBusDataDefault);
                if (ru::seh::IsPlausibleUserPtr(busData)) {
                    const uintptr_t bpVt = *reinterpret_cast<const uintptr_t*>(busData);
                    if (bpVt >= kBlueprintVtableMin && bpVt < kBlueprintVtableMax) {
                        const char* assetName = *reinterpret_cast<const char* const*>(busData + kOffAssetName);
                        if (MatchesAllowedUiPrefix(assetName)) {
                            return true;
                        }
                    }
                }
            }

            const uintptr_t parentBus = *reinterpret_cast<const uintptr_t*>(busAddr + kOffBusParent);
            if (parentBus == busAddr) {
                break;
            }
            busAddr = parentBus;
        }

        return false;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadUpdaterPtrVecSeh(uintptr_t updaterAddr, uintptr_t& outBegin, uintptr_t& outEnd) noexcept {
    outBegin = 0;
    outEnd   = 0;
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return false;
    }
    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecEnd);
        if (end < begin || ((end - begin) & 7ULL) != 0ULL) {
            return false;
        }
        const size_t count = (end - begin) / sizeof(uintptr_t);
        if (count == 0u || count > 8192u || !ru::seh::IsPlausibleUserPtr(begin)) {
            return false;
        }
        outBegin = begin;
        outEnd   = end;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outBegin = 0;
        outEnd   = 0;
        return false;
    }
}

bool IsEntityPresentInUpdaterSeh(uintptr_t updaterAddr, uintptr_t targetEntity) noexcept {
    uintptr_t begin = 0;
    uintptr_t end   = 0;
    if (!ReadUpdaterPtrVecSeh(updaterAddr, begin, end)) {
        return false;
    }
    __try {
        const auto* ptrs = reinterpret_cast<const uintptr_t*>(begin);
        const size_t count = (end - begin) / sizeof(uintptr_t);
        for (size_t i = 0; i < count; ++i) {
            if (ptrs[i] == targetEntity) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

bool IsSequencePlayingSeh(uintptr_t seqAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(seqAddr)) {
        return false;
    }
    __try {
        return *reinterpret_cast<const uint32_t*>(seqAddr + kOffSeqPlayState) == 1u;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadEntityBusAndDataSeh(uintptr_t entityAddr, uintptr_t& outBus, uintptr_t& outData) noexcept {
    outBus  = 0;
    outData = 0;
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        const uintptr_t bus  = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffEntityBus);
        const uintptr_t data = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffEntityData);
        if (!ru::seh::IsPlausibleUserPtr(bus) || !ru::seh::IsPlausibleUserPtr(data)) {
            return false;
        }
        outBus  = bus;
        outData = data;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outBus  = 0;
        outData = 0;
        return false;
    }
}

void SnapshotUiEntitiesFromUpdater(
    uintptr_t updaterAddr,
    bool requireSeqPlaying,
    std::vector<uintptr_t>& outEntities) {
    outEntities.clear();

    uintptr_t begin = 0;
    uintptr_t end   = 0;
    if (!ReadUpdaterPtrVecSeh(updaterAddr, begin, end)) {
        return;
    }

    const size_t count = (end - begin) / sizeof(uintptr_t);
    for (size_t i = 0; i < count; ++i) {
        uintptr_t entityAddr = 0;
        if (!ReadPtrSeh(begin + i * sizeof(uintptr_t), entityAddr) || !ru::seh::IsPlausibleUserPtr(entityAddr)) {
            continue;
        }
        if (requireSeqPlaying && !IsSequencePlayingSeh(entityAddr)) {
            continue;
        }
        if (IsUiMenuEntitySeh(entityAddr)) {
            outEntities.push_back(entityAddr);
        }
    }
}

// 3.1 SequenceEntity (Client updaters for UpdatePass 0..8 @ 0x141CF5370)
void PumpSequenceEntities(float dt) {
    auto flushPending     = reinterpret_cast<FnFlushPending>(kAddrFlushPending);
    auto flushDeferredSeq = reinterpret_cast<FnFlushPending>(kAddrFlushDeferredSeq);
    auto seqUpdateSingle  = reinterpret_cast<FnSeqUpdateSingle>(kAddrSeqUpdateSingle);

    std::vector<uintptr_t>& targets = *g_pumpTargetsScratch;
    if (targets.capacity() < 64u) {
        targets.reserve(64u);
    }

    for (size_t pass = 0; pass < 9u; ++pass) {
        uintptr_t updaterAddr = 0;
        if (!ReadPtrSeh(kGlobalClientSeqUpdaters + pass * sizeof(uintptr_t), updaterAddr) ||
            !ru::seh::IsPlausibleUserPtr(updaterAddr)) {
            continue;
        }

        auto* updater = reinterpret_cast<void*>(updaterAddr);
        flushPending(updater);
        flushDeferredSeq(updater);
        SnapshotUiEntitiesFromUpdater(updaterAddr, /*requireSeqPlaying=*/true, targets);

        for (uintptr_t seqAddr : targets) {
            flushPending(updater);
            flushDeferredSeq(updater);
            if (!IsEntityPresentInUpdaterSeh(updaterAddr, seqAddr) || !IsSequencePlayingSeh(seqAddr)) {
                continue;
            }
            seqUpdateSingle(reinterpret_cast<void*>(seqAddr), dt, 0.0f, true);
        }

        flushDeferredSeq(updater);
    }
}

// 3.2 DelayEntity (Client updater @ *0x141CF1810, exact two-pass mirror of 0x140225A20)
bool ReadDelayRangeSeh(uintptr_t updaterAddr, uintptr_t& outBegin, size_t& outCount) noexcept {
    outBegin = 0;
    outCount = 0;
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return false;
    }
    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecEnd);
        if (end < begin || ((end - begin) % sizeof(DelayEntry)) != 0ULL) {
            return false;
        }
        const size_t count = (end - begin) / sizeof(DelayEntry);
        if (count == 0u || count > 4096u || !ru::seh::IsPlausibleUserPtr(begin)) {
            return false;
        }
        outBegin = begin;
        outCount = count;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outBegin = 0;
        outCount = 0;
        return false;
    }
}

bool StepOrPopDelayEntrySeh(
    uintptr_t updaterAddr,
    size_t index,
    float dt,
    bool& outWasUiEntity,
    bool& outFired,
    FiredDelay& outFiredEntry) noexcept {
    outWasUiEntity = false;
    outFired       = false;
    outFiredEntry  = {};

    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecEnd);
        if (end < begin || ((end - begin) % sizeof(DelayEntry)) != 0ULL) {
            return false;
        }
        const size_t count = (end - begin) / sizeof(DelayEntry);
        if (index >= count || count > 4096u || !ru::seh::IsPlausibleUserPtr(begin)) {
            return false;
        }

        auto* entries = reinterpret_cast<DelayEntry*>(begin);
        DelayEntry& cur = entries[index];
        if (!IsUiMenuEntitySeh(cur.entity)) {
            return true;
        }

        outWasUiEntity = true;
        cur.timeRemaining -= dt;
        if (cur.timeRemaining > 0.0f) {
            return true;
        }

        // Exact mirror of 0x140225AB5..0x140225B1D: decrement pending byte, record fired, swap-pop
        auto* pendingByte = reinterpret_cast<uint8_t*>(cur.entity + kOffDelayPendingCount);
        --(*pendingByte);

        outFired             = true;
        outFiredEntry.entity = cur.entity;
        outFiredEntry.eventPtr = cur.eventPtr;

        auto* last = reinterpret_cast<DelayEntry*>(end - sizeof(DelayEntry));
        cur = *last;
        *reinterpret_cast<uintptr_t*>(updaterAddr + kOffUpdaterVecEnd) = end - sizeof(DelayEntry);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outWasUiEntity = false;
        outFired       = false;
        return false;
    }
}

bool PrepareDelayOutEventSeh(uintptr_t eventAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(eventAddr)) {
        return false;
    }
    __try {
        *reinterpret_cast<uint32_t*>(eventAddr + kOffEventId) = kEventDelayOut;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadEventDtorSeh(uintptr_t eventAddr, FnEventScalarDtor& outDtor) noexcept {
    outDtor = nullptr;
    if (!ru::seh::IsPlausibleUserPtr(eventAddr)) {
        return false;
    }
    __try {
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(eventAddr);
        if (!ru::seh::IsPlausibleUserPtr(vt)) {
            return false;
        }
        const uintptr_t fnAddr = *reinterpret_cast<const uintptr_t*>(vt + 0x20ULL);
        if (!ru::seh::IsPlausibleUserPtr(fnAddr)) {
            return false;
        }
        outDtor = reinterpret_cast<FnEventScalarDtor>(fnAddr);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outDtor = nullptr;
        return false;
    }
}

void PumpDelayEntities(float dt) {
    uintptr_t updaterAddr = 0;
    if (!ReadPtrSeh(kGlobalClientDelayUpdater, updaterAddr) || !ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return;
    }

    uintptr_t beginAddr = 0;
    size_t count = 0;
    if (!ReadDelayRangeSeh(updaterAddr, beginAddr, count)) {
        return;
    }

    std::vector<FiredDelay>& fired = *g_firedDelaysScratch;
    fired.clear();
    if (fired.capacity() < 16u) {
        fired.reserve(16u);
    }

    // Pass 1: decrement matching UI DelayEntity entries and swap-pop expired entries
    size_t idx = 0;
    while (idx < count) {
        bool wasUiEntity = false;
        bool didFire     = false;
        FiredDelay entry{};
        if (!StepOrPopDelayEntrySeh(updaterAddr, idx, dt, wasUiEntity, didFire, entry)) {
            break;
        }
        if (didFire) {
            fired.push_back(entry);
            --count; // Vector shrank by 1; re-examine swapped-in element at idx
        } else {
            ++idx;
        }
    }

    // Pass 2: dispatch Out events and delete allocated EntityEvent objects
    auto busFireEvent = reinterpret_cast<FnBusFireEvent>(kAddrBusFireEvent);
    for (const FiredDelay& f : fired) {
        if (ru::seh::IsPlausibleUserPtr(f.eventPtr)) {
            uintptr_t bus  = 0;
            uintptr_t data = 0;
            if (ReadEntityBusAndDataSeh(f.entity, bus, data) && PrepareDelayOutEventSeh(f.eventPtr)) {
                busFireEvent(
                    reinterpret_cast<void*>(bus),
                    reinterpret_cast<void*>(data),
                    reinterpret_cast<void*>(f.eventPtr));
            }
            FnEventScalarDtor eventDtor = nullptr;
            if (ReadEventDtorSeh(f.eventPtr, eventDtor)) {
                eventDtor(reinterpret_cast<void*>(f.eventPtr), 1u);
            }
        }
    }
}

// 3.3 IntegerDeltaEntity (Client updater @ *0x141DAB1C0, mirror of 0x140A6FA80)
bool StepIntDeltaStateSeh(
    uintptr_t entityAddr,
    const int32_t* pVal,
    int32_t& outDelta,
    uintptr_t& outPropHandle,
    bool& outNotify) noexcept {
    outDelta      = 0;
    outPropHandle = 0;
    outNotify     = false;

    if (!ru::seh::IsPlausibleUserPtr(entityAddr) || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(pVal))) {
        return false;
    }
    __try {
        const int32_t curVal  = *pVal;
        const bool wasInit    = (*reinterpret_cast<const uint8_t*>(entityAddr + kOffDeltaInitialized) != 0u);
        const int32_t prevVal = *reinterpret_cast<const int32_t*>(entityAddr + kOffDeltaPrevValue);
        const int32_t delta   = wasInit ? (curVal - prevVal) : 0;

        *reinterpret_cast<int32_t*>(entityAddr + kOffDeltaPrevValue) = curVal;
        *reinterpret_cast<uint8_t*>(entityAddr + kOffDeltaInitialized) = 1u;
        outDelta = delta;

        const uintptr_t propHandle = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffDeltaOutProp);
        if (ru::seh::IsPlausibleUserPtr(propHandle)) {
            const uintptr_t raw     = *reinterpret_cast<const uintptr_t*>(propHandle);
            const uintptr_t dstAddr = raw & ~3ULL;
            if (ru::seh::IsPlausibleUserPtr(dstAddr)) {
                *reinterpret_cast<uintptr_t*>(propHandle) = raw | 3ULL;
                *reinterpret_cast<int32_t*>(dstAddr)      = delta;
                outPropHandle = propHandle;
                outNotify     = (((~raw) & 1ULL) != 0ULL);
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outDelta      = 0;
        outPropHandle = 0;
        outNotify     = false;
        return false;
    }
}

void PumpIntegerDeltaEntities() {
    uintptr_t updaterAddr = 0;
    if (!ReadPtrSeh(kGlobalClientIntDeltaUpd, updaterAddr) || !ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return;
    }

    auto flushPending   = reinterpret_cast<FnFlushPending>(kAddrFlushPending);
    auto getBusInfo     = reinterpret_cast<FnGetBusInfo>(kAddrGetBusInfo);
    auto getProp        = reinterpret_cast<FnGetDeltaProp>(kAddrIntDeltaGetProp);
    auto propGetPtr     = reinterpret_cast<FnPropGetPtr>(kAddrPropGetPtr);
    auto propNotify     = reinterpret_cast<FnPropNotify>(kAddrPropNotify);
    auto entityFireEv   = reinterpret_cast<FnEntityFireEvent>(kAddrEntityFireEvent);

    flushPending(reinterpret_cast<void*>(updaterAddr));

    std::vector<uintptr_t>& targets = *g_pumpTargetsScratch;
    if (targets.capacity() < 64u) {
        targets.reserve(64u);
    }
    SnapshotUiEntitiesFromUpdater(updaterAddr, /*requireSeqPlaying=*/false, targets);

    for (uintptr_t entityAddr : targets) {
        flushPending(reinterpret_cast<void*>(updaterAddr));
        if (!IsEntityPresentInUpdaterSeh(updaterAddr, entityAddr)) {
            continue;
        }

        uintptr_t bus  = 0;
        uintptr_t data = 0;
        if (!ReadEntityBusAndDataSeh(entityAddr, bus, data)) {
            continue;
        }

        BusInfoScratch busInfo{};
        PropRefScratch propOut{};
        getBusInfo(reinterpret_cast<void*>(bus), &busInfo);
        void* propRef = getProp(reinterpret_cast<void*>(data), &propOut, &busInfo);
        const auto* pVal = reinterpret_cast<const int32_t*>(
            propGetPtr(propRef, reinterpret_cast<void*>(kTypeInfoInt32)));

        int32_t   delta         = 0;
        uintptr_t outPropHandle = 0;
        bool      notifyFlag    = false;
        if (!StepIntDeltaStateSeh(entityAddr, pVal, delta, outPropHandle, notifyFlag)) {
            continue;
        }

        if (outPropHandle != 0ULL) {
            propNotify(reinterpret_cast<void*>(outPropHandle), notifyFlag);
        }

        if (delta != 0) {
            flushPending(reinterpret_cast<void*>(updaterAddr));
            if (IsEntityPresentInUpdaterSeh(updaterAddr, entityAddr)) {
                const uint32_t eventHash = (delta > 0) ? kEventIntDeltaIncrement : kEventIntDeltaDecrement;
                entityFireEv(
                    reinterpret_cast<void*>(entityAddr),
                    reinterpret_cast<void*>(bus),
                    reinterpret_cast<void*>(data),
                    eventHash);
            }
        }
    }
}

// 3.4 DeltaEntity (Client updater @ *0x141DAB1B0, mirror of 0x140A6F9B0)
bool StepFloatDeltaStateSeh(
    uintptr_t entityAddr,
    const float* pVal,
    uintptr_t& outPropHandle,
    bool& outNotify) noexcept {
    outPropHandle = 0;
    outNotify     = false;

    if (!ru::seh::IsPlausibleUserPtr(entityAddr) || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(pVal))) {
        return false;
    }
    __try {
        const float curVal  = *pVal;
        const bool  wasInit = (*reinterpret_cast<const uint8_t*>(entityAddr + kOffDeltaInitialized) != 0u);
        const float prevVal = *reinterpret_cast<const float*>(entityAddr + kOffDeltaPrevValue);
        const float delta   = wasInit ? (curVal - prevVal) : 0.0f;

        *reinterpret_cast<float*>(entityAddr + kOffDeltaPrevValue) = curVal;
        *reinterpret_cast<uint8_t*>(entityAddr + kOffDeltaInitialized) = 1u;

        const uintptr_t propHandle = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffDeltaOutProp);
        if (ru::seh::IsPlausibleUserPtr(propHandle)) {
            const uintptr_t raw     = *reinterpret_cast<const uintptr_t*>(propHandle);
            const uintptr_t dstAddr = raw & ~3ULL;
            if (ru::seh::IsPlausibleUserPtr(dstAddr)) {
                *reinterpret_cast<uintptr_t*>(propHandle) = raw | 3ULL;
                *reinterpret_cast<float*>(dstAddr)        = delta;
                outPropHandle = propHandle;
                outNotify     = (((~raw) & 1ULL) != 0ULL);
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outPropHandle = 0;
        outNotify     = false;
        return false;
    }
}

void PumpDeltaEntities() {
    uintptr_t updaterAddr = 0;
    if (!ReadPtrSeh(kGlobalClientDeltaUpd, updaterAddr) || !ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return;
    }

    auto flushPending = reinterpret_cast<FnFlushPending>(kAddrFlushPending);
    auto getBusInfo   = reinterpret_cast<FnGetBusInfo>(kAddrGetBusInfo);
    auto getProp      = reinterpret_cast<FnGetDeltaProp>(kAddrFloatDeltaGetProp);
    auto propGetPtr   = reinterpret_cast<FnPropGetPtr>(kAddrPropGetPtr);
    auto propNotify   = reinterpret_cast<FnPropNotify>(kAddrPropNotify);

    flushPending(reinterpret_cast<void*>(updaterAddr));

    std::vector<uintptr_t>& targets = *g_pumpTargetsScratch;
    if (targets.capacity() < 64u) {
        targets.reserve(64u);
    }
    SnapshotUiEntitiesFromUpdater(updaterAddr, /*requireSeqPlaying=*/false, targets);

    for (uintptr_t entityAddr : targets) {
        flushPending(reinterpret_cast<void*>(updaterAddr));
        if (!IsEntityPresentInUpdaterSeh(updaterAddr, entityAddr)) {
            continue;
        }

        uintptr_t bus  = 0;
        uintptr_t data = 0;
        if (!ReadEntityBusAndDataSeh(entityAddr, bus, data)) {
            continue;
        }

        BusInfoScratch busInfo{};
        PropRefScratch propOut{};
        getBusInfo(reinterpret_cast<void*>(bus), &busInfo);
        void* propRef = getProp(reinterpret_cast<void*>(data), &propOut, &busInfo);
        const auto* pVal = reinterpret_cast<const float*>(
            propGetPtr(propRef, reinterpret_cast<void*>(kTypeInfoFloat32)));

        uintptr_t outPropHandle = 0;
        bool      notifyFlag    = false;
        if (!StepFloatDeltaStateSeh(entityAddr, pVal, outPropHandle, notifyFlag)) {
            continue;
        }

        if (outPropHandle != 0ULL) {
            propNotify(reinterpret_cast<void*>(outPropHandle), notifyFlag);
        }
    }
}

// 3.5 StopWatchEntity (Client updaters for UpdatePass 0..8 @ 0x141CF1750, mirror of 0x140225F80)
// Drives scrollable menu animations (ui/easeoutanimation -> ui/buttonanimation -> ui/menu/buttonlistanimation)
// in PC Settings, Keyboard, Profile, and Friends lists, firing OnTrigger (0x75C0D0DC) -> EnableInput.
bool StepStopWatchTimeSeh(uintptr_t entityAddr, const float* pMult, float dt, float& outNewTime) noexcept {
    outNewTime = 0.0f;
    if (!ru::seh::IsPlausibleUserPtr(entityAddr) || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(pMult))) {
        return false;
    }
    __try {
        const float mult = *pMult;
        float& curTime = *reinterpret_cast<float*>(entityAddr + kOffStopWatchTime);
        curTime += mult * dt;
        outNewTime = curTime;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outNewTime = 0.0f;
        return false;
    }
}

bool CheckAndMarkStopWatchTriggerSeh(uintptr_t entityAddr, const float* pTrig, float curTime) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr) || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(pTrig))) {
        return false;
    }
    __try {
        const float trig = *pTrig;
        uint8_t& triggered = *reinterpret_cast<uint8_t*>(entityAddr + kOffStopWatchTriggered);
        if (trig > 0.0f && triggered == 0u && curTime > trig) {
            triggered = 1u;
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

bool WriteStopWatchOutPropSeh(uintptr_t entityAddr, uintptr_t& outPropHandle, bool& outNotify) noexcept {
    outPropHandle = 0;
    outNotify     = false;
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        const float curTime = *reinterpret_cast<const float*>(entityAddr + kOffStopWatchTime);
        const uintptr_t propHandle = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffStopWatchOutTimeProp);
        if (ru::seh::IsPlausibleUserPtr(propHandle)) {
            const uintptr_t raw     = *reinterpret_cast<const uintptr_t*>(propHandle);
            const uintptr_t dstAddr = raw & ~3ULL;
            if (ru::seh::IsPlausibleUserPtr(dstAddr)) {
                *reinterpret_cast<uintptr_t*>(propHandle) = raw | 3ULL;
                *reinterpret_cast<float*>(dstAddr)        = curTime;
                outPropHandle = propHandle;
                outNotify     = (((~raw) & 1ULL) != 0ULL);
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        outPropHandle = 0;
        outNotify     = false;
        return false;
    }
}

void PumpStopWatchEntities(float dt) {
    auto flushPending      = reinterpret_cast<FnFlushPending>(kAddrFlushPending);
    auto getBusInfo        = reinterpret_cast<FnGetBusInfo>(kAddrGetBusInfo);
    auto getMultProp       = reinterpret_cast<FnGetDeltaProp>(kAddrStopWatchGetMultProp);
    auto getTrigProp       = reinterpret_cast<FnGetDeltaProp>(kAddrStopWatchGetTrigProp);
    auto propGetPtr        = reinterpret_cast<FnPropGetPtr>(kAddrPropGetPtr);
    auto propNotify        = reinterpret_cast<FnPropNotify>(kAddrPropNotify);
    auto busFireByHash     = reinterpret_cast<FnBusFireEventByHash>(kAddrBusFireEventByHash);

    std::vector<uintptr_t>& targets = *g_pumpTargetsScratch;
    if (targets.capacity() < 64u) {
        targets.reserve(64u);
    }

    for (size_t pass = 0; pass < 9u; ++pass) {
        uintptr_t updaterAddr = 0;
        if (!ReadPtrSeh(kGlobalClientStopWatchUpds + pass * sizeof(uintptr_t), updaterAddr) ||
            !ru::seh::IsPlausibleUserPtr(updaterAddr)) {
            continue;
        }

        auto* updater = reinterpret_cast<void*>(updaterAddr);
        flushPending(updater);
        SnapshotUiEntitiesFromUpdater(updaterAddr, /*requireSeqPlaying=*/false, targets);

        for (uintptr_t entityAddr : targets) {
            flushPending(updater);
            if (!IsEntityPresentInUpdaterSeh(updaterAddr, entityAddr)) {
                continue;
            }

            uintptr_t bus  = 0;
            uintptr_t data = 0;
            if (!ReadEntityBusAndDataSeh(entityAddr, bus, data)) {
                continue;
            }

            BusInfoScratch busInfo{};
            PropRefScratch propOut1{};
            getBusInfo(reinterpret_cast<void*>(bus), &busInfo);
            void* multRef = getMultProp(reinterpret_cast<void*>(data), &propOut1, &busInfo);
            const auto* pMult = reinterpret_cast<const float*>(
                propGetPtr(multRef, reinterpret_cast<void*>(kTypeInfoFloat32)));

            float newTime = 0.0f;
            if (!StepStopWatchTimeSeh(entityAddr, pMult, dt, newTime)) {
                continue;
            }

            PropRefScratch propOut2{};
            void* trigRef = getTrigProp(reinterpret_cast<void*>(data), &propOut2, &busInfo);
            const auto* pTrig = reinterpret_cast<const float*>(
                propGetPtr(trigRef, reinterpret_cast<void*>(kTypeInfoFloat32)));

            if (CheckAndMarkStopWatchTriggerSeh(entityAddr, pTrig, newTime)) {
                busFireByHash(
                    reinterpret_cast<void*>(bus),
                    reinterpret_cast<void*>(data),
                    kEventStopWatchOnTrigger);
            }

            // Immediately publish final Time output even if OnTrigger queued StopWatch.Stop
            // (matches vanilla 0x14022607D so ui/easeoutanimation lands on exact final offset).
            uintptr_t outPropHandle = 0;
            bool      notifyFlag    = false;
            if (WriteStopWatchOutPropSeh(entityAddr, outPropHandle, notifyFlag) && outPropHandle != 0ULL) {
                propNotify(reinterpret_cast<void*>(outPropHandle), notifyFlag);
            }
        }
    }
}

// 3.6 Purely-UI / Map-Route Singleton Updaters (3 Pass 1 + 5 UI Pass 2 updaters)
bool VerifySingletonUpdaterSeh(uintptr_t updaterAddr, uintptr_t expectedFnAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return false;
    }
    __try {
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(updaterAddr);
        if (!ru::seh::IsPlausibleUserPtr(vt)) {
            return false;
        }
        return *reinterpret_cast<const uintptr_t*>(vt + 0x10ULL) == expectedFnAddr;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

void PumpSingletonUpdater(uintptr_t globalPtrAddr, uintptr_t expectedFnAddr, fb::UpdatePass updatePass, float dt) {
    uintptr_t updaterAddr = 0;
    if (!ReadPtrSeh(globalPtrAddr, updaterAddr) || !VerifySingletonUpdaterSeh(updaterAddr, expectedFnAddr)) {
        return;
    }

    PaddedUpdateInfo padded{};
    padded.info.queryResult         = nullptr;
    padded.info.deltaTime           = dt;
    padded.info.interpolationFactor = 1.0f;
    padded.info.ticks               = 1u;
    padded.info.updatePass          = updatePass;
    padded.info.currentTick         = 0u;
    reinterpret_cast<FnUpdaterUpdate>(expectedFnAddr)(
        reinterpret_cast<void*>(updaterAddr),
        &padded.info,
        nullptr);
}

void OnPostUISystemUpdate(float realDeltaTime) {
    ScopedHookCallGuard hookGuard;
    if (!g_pausedByUs.load(std::memory_order_acquire) || !engine::IsSimulationPaused()) {
        return;
    }
    if (!std::isfinite(realDeltaTime) || realDeltaTime <= 0.0f) {
        return;
    }

    // Lock-free RAII reentrancy guard (zero TLS / safe against exceptions or synchronous re-entry)
    ScopedPumpGuard pumpGuard;
    if (!pumpGuard.Acquired()) {
        return;
    }

    const float dt = fb::clamp(realDeltaTime, 0.0f, 0.05f);

    // Pump Delay/StopWatch/Delta entities BEFORE SequenceEntity so Start/Stop commands queued by
    // DelayEntity, StopWatchEntity, or IntegerDeltaEntity are flushed and ticked on the exact same frame.
    PumpDelayEntities(dt);
    PumpStopWatchEntities(dt);
    PumpIntegerDeltaEntities();
    PumpDeltaEntities();
    PumpSequenceEntities(dt);

    // Purely-UI / Map-Route Pass 1 (LetterBox, DestinationManager, UIDestinationTracker) &
    // Pass 2 (Map POIs, Gamepad status, dirty UI widget flush).
    // DestinationManager MUST run before UIDestinationTracker (and both before UIEntityManager)
    // so the synchronous A* route spline ([destMgr+0xD0]) & distance ([destMgr+0x88]) are
    // computed and RouteDistance/DestinationName/RouteColor/RouteAlpha are published on the
    // exact same frame before RaceUISystem::render.
    PumpSingletonUpdater(kGlobalLetterBoxUpdater, kAddrLetterBoxUpdate, fb::UpdatePass_PostSim, dt);
    PumpSingletonUpdater(kGlobalDestManagerUpd, kAddrDestManagerUpdate, fb::UpdatePass_PostSim, dt);
    PumpSingletonUpdater(kGlobalUiDestTrackerUpd, kAddrUiDestTrackerUpdate, fb::UpdatePass_PostSim, dt);
    PumpSingletonUpdater(kGlobalUiPoiProviderUpd, kAddrUiPoiProviderUpdate, fb::UpdatePass_PostFrame, dt);
    PumpSingletonUpdater(kGlobalUiCollectiblePoiUpd, kAddrUiCollectiblePoiUpdate, fb::UpdatePass_PostFrame, dt);
    PumpSingletonUpdater(kGlobalUiEventPoiUpd, kAddrUiEventPoiUpdate, fb::UpdatePass_PostFrame, dt);
    PumpSingletonUpdater(kGlobalRemotePadStatusUpd, kAddrRemotePadStatusUpdate, fb::UpdatePass_PostFrame, dt);
    PumpSingletonUpdater(kGlobalUiEntityManagerUpd, kAddrUiEntityManagerUpdate, fb::UpdatePass_PostFrame, dt);
}

// ============================================================================
// 4. Virtual SessionClock Freeze (0x1404D30B0) & Main::update Sync Hook
// ============================================================================

void FlushSlowMoOffsetLocked(int64_t nowQpc) noexcept {
    if (!g_clockPaused && g_clockTimeScale < 0.9999 &&
        nowQpc > g_clockScaleStartQpc && g_invQpcFreq > 0.0) {
        g_totalPausedSec += (1.0 - g_clockTimeScale) *
            static_cast<double>(nowQpc - g_clockScaleStartQpc) * g_invQpcFreq;
    }
    g_clockScaleStartQpc = nowQpc;
}

void OnSessionClockPaused() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    AcquireSRWLockExclusive(&g_clockLock);
    FlushSlowMoOffsetLocked(now.QuadPart);
    g_clockTimeScale = 1.0;
    g_pauseStartQpc  = now.QuadPart;
    g_clockPaused    = true;
    for (SessionClockSlot& slot : g_clockSlots) {
        slot.frozenValid = false;
    }
    g_clockNeedsReset.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_clockLock);
}

void OnSessionClockUnpaused() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    AcquireSRWLockExclusive(&g_clockLock);
    if (g_clockPaused) {
        if (now.QuadPart > g_pauseStartQpc && g_invQpcFreq > 0.0) {
            g_totalPausedSec += static_cast<double>(now.QuadPart - g_pauseStartQpc) * g_invQpcFreq;
        }
        g_clockPaused        = false;
        g_clockScaleStartQpc = now.QuadPart;
        for (SessionClockSlot& slot : g_clockSlots) {
            slot.frozenValid = false;
        }
    }
    ReleaseSRWLockExclusive(&g_clockLock);
}

void UpdateSessionClockTimeScale(double newScale) noexcept {
    const double clamped = std::isfinite(newScale)
        ? (std::clamp)(newScale, 0.05, 1.0)
        : 1.0;
    const double normalized = (clamped < 0.9999) ? clamped : 1.0;

    // Lock-free fast out when already at 1.0x and no slow-mo dilation is active.
    if (normalized >= 0.9999 && !g_clockNeedsReset.load(std::memory_order_acquire)) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    AcquireSRWLockExclusive(&g_clockLock);
    if (std::fabs(normalized - g_clockTimeScale) > 1e-6) {
        FlushSlowMoOffsetLocked(now.QuadPart);
        g_clockTimeScale = normalized;
        if (normalized < 0.9999) {
            g_clockNeedsReset.store(true, std::memory_order_release);
        }
    } else if (!g_clockPaused && g_clockTimeScale < 0.9999 &&
               now.QuadPart > g_clockScaleStartQpc && g_invQpcFreq > 0.0) {
        // Periodically fold slow-mo offset to keep delta accumulation bounded.
        FlushSlowMoOffsetLocked(now.QuadPart);
    }
    ReleaseSRWLockExclusive(&g_clockLock);
}

void ResetSessionClockOffset() noexcept {
    if (!g_clockNeedsReset.load(std::memory_order_acquire)) {
        return;
    }

    AcquireSRWLockExclusive(&g_clockLock);
    if (!g_clockPaused) {
        g_totalPausedSec     = 0.0;
        g_clockTimeScale     = 1.0;
        g_clockScaleStartQpc = 0;
        g_clockUseSeq        = 0;
        for (SessionClockSlot& slot : g_clockSlots) {
            slot = {};
        }
        g_clockNeedsReset.store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_clockLock);
}

double CallOrigSessionClockTime(void* clockPtr) noexcept {
    return (*g_getSessionClockTimeHook) ? g_getSessionClockTimeHook->call<double>(clockPtr) : 0.0;
}

double GetSessionClockTimeLockedSeh(void* clockPtr, uintptr_t key) noexcept {
    double outVal = 0.0;

    // Serialize original call (pure lock-free QPC math on [clockPtr + 0xA0..0xB8]) together
    // with slot->lastRaw / virtual offset updates to eliminate data & preemption races.
    AcquireSRWLockExclusive(&g_clockLock);
    __try {
        const double rawNow = CallOrigSessionClockTime(clockPtr);

        double curTotalPausedSec = g_totalPausedSec;
        if (g_clockPaused) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (now.QuadPart > g_pauseStartQpc && g_invQpcFreq > 0.0) {
                curTotalPausedSec += static_cast<double>(now.QuadPart - g_pauseStartQpc) * g_invQpcFreq;
            }
        } else if (g_clockTimeScale < 0.9999) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (now.QuadPart > g_clockScaleStartQpc && g_invQpcFreq > 0.0) {
                curTotalPausedSec += (1.0 - g_clockTimeScale) *
                    static_cast<double>(now.QuadPart - g_clockScaleStartQpc) * g_invQpcFreq;
            }
        }

        // Find existing per-clock slot or allocate/LRU-evict one (used for zero-jitter freeze,
        // monotonic clamping, and per-slot basePausedSec if a clock is created mid-Ingame).
        SessionClockSlot* slot = nullptr;
        for (SessionClockSlot& candidate : g_clockSlots) {
            if (candidate.ptr == key) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) {
            slot = &g_clockSlots[0];
            for (SessionClockSlot& candidate : g_clockSlots) {
                if (candidate.ptr == 0ULL) {
                    slot = &candidate;
                    break;
                }
                if (candidate.lastUseSeq < slot->lastUseSeq) {
                    slot = &candidate;
                }
            }
            *slot = {};
            slot->ptr           = key;
            slot->lastRaw       = rawNow;
            slot->basePausedSec = (rawNow < curTotalPausedSec) ? curTotalPausedSec : 0.0;
        } else if (rawNow < slot->lastRaw - 1.0) {
            // Fresh timer recreated mid-Ingame at a reused address: anchor its baseline offset
            // to curTotalPausedSec so prior pauses never clamp rawNow to 0.0.
            slot->lastOut       = 0.0;
            slot->basePausedSec = curTotalPausedSec;
            slot->frozenValid   = false;
        }

        slot->lastRaw    = rawNow;
        slot->lastUseSeq = ++g_clockUseSeq;

        const double slotOffset =
            (curTotalPausedSec > slot->basePausedSec) ? (curTotalPausedSec - slot->basePausedSec) : 0.0;

        if (g_clockPaused) {
            if (slot->frozenValid) {
                outVal = slot->frozenVal;
            } else {
                outVal = rawNow - slotOffset;
                if (outVal < 0.0) {
                    outVal = 0.0;
                }
                if (outVal < slot->lastOut) {
                    outVal = slot->lastOut;
                }
                slot->frozenVal   = outVal;
                slot->frozenValid = true;
                slot->lastOut     = outVal;
            }
        } else {
            outVal = rawNow - slotOffset;
            if (outVal < 0.0) {
                outVal = 0.0;
            }
            if (outVal < slot->lastOut) {
                outVal = slot->lastOut;
            }
            slot->lastOut = outVal;
        }
    } __finally {
        ReleaseSRWLockExclusive(&g_clockLock);
    }

    return outVal;
}

double __fastcall Hooked_GetSessionClockTime(void* clockPtr) {
    ScopedHookCallGuard hookGuard;
    const auto key = reinterpret_cast<uintptr_t>(clockPtr);
    if (!ru::seh::IsPlausibleUserPtr(key)) {
        return 0.0;
    }

    if (!*g_getSessionClockTimeHook) {
        return 0.0;
    }

    if ((!g_soloSpSessionActive.load(std::memory_order_acquire) ||
         !g_clockNeedsReset.load(std::memory_order_acquire)) &&
        !g_pausedByUs.load(std::memory_order_acquire)) {
        return CallOrigSessionClockTime(clockPtr);
    }

    return GetSessionClockTimeLockedSeh(clockPtr, key);
}

bool IsScreenFadeWidgetActiveSeh() noexcept {
    __try {
        const uintptr_t uiSys = *reinterpret_cast<const uintptr_t*>(kGlobalUiSystemPtr);
        if (!ru::seh::IsPlausibleUserPtr(uiSys)) {
            return false;
        }
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysScreensBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysScreensEnd);
        if (end <= begin || ((end - begin) & 7ULL) != 0ULL) {
            return false;
        }
        const size_t count = (end - begin) / sizeof(uintptr_t);
        if (count == 0u || count > 64u || !ru::seh::IsPlausibleUserPtr(begin)) {
            return false;
        }
        const auto* screens = reinterpret_cast<const uintptr_t*>(begin);
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t sre = screens[i];
            if (!ru::seh::IsPlausibleUserPtr(sre)) {
                continue;
            }
            if (*reinterpret_cast<const uint8_t*>(sre + kOffScreenRenderEnabled) == 0u) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(sre + kOffScreenRenderScreenPtr) == 0ULL) {
                continue;
            }
            const uintptr_t data = *reinterpret_cast<const uintptr_t*>(sre + kOffEntityData);
            if (!ru::seh::IsPlausibleUserPtr(data)) {
                continue;
            }
            const uintptr_t bp = *reinterpret_cast<const uintptr_t*>(data + kOffRefObjBlueprint);
            if (!ru::seh::IsPlausibleUserPtr(bp)) {
                continue;
            }
            const uintptr_t bpVt = *reinterpret_cast<const uintptr_t*>(bp);
            if (bpVt < kBlueprintVtableMin || bpVt >= kBlueprintVtableMax) {
                continue;
            }
            const char* assetName = *reinterpret_cast<const char* const*>(bp + kOffAssetName);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(assetName)) &&
                AsciiEqualsIgnoreCase(assetName, "UI/Flow/FadeWidget")) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        return false;
    }
}

void UpdateWeatherSnapshotSeh() noexcept {
    bool valid = false;
    bool wet   = false;
    __try {
        const uintptr_t weatherAddr = *reinterpret_cast<const uintptr_t*>(kGlobalWeatherEntityPtr);
        if (ru::seh::IsPlausibleUserPtr(weatherAddr) &&
            *reinterpret_cast<const uintptr_t*>(weatherAddr) == kVtableWeatherGlobal) {
            const float rain    = *reinterpret_cast<const float*>(weatherAddr + kOffWeatherRain);
            const float snow    = *reinterpret_cast<const float*>(weatherAddr + kOffWeatherSnow);
            const float wetness = *reinterpret_cast<const float*>(weatherAddr + kOffWeatherWetness);
            if (std::isfinite(rain) && std::isfinite(snow) && std::isfinite(wetness)) {
                valid = true;
                wet   = (rain > kWeatherRainSnowThreshold) ||
                        (snow > kWeatherRainSnowThreshold) ||
                        (wetness > kWeatherWetnessThreshold);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_engineStateFault, GetExceptionCode())) {
        valid = false;
        wet   = false;
    }
    g_weatherWet.store(wet, std::memory_order_release);
    g_weatherValid.store(valid, std::memory_order_release);
}

void EngagePause(void* mainPtr, const PauseGateSnapshot& snap) noexcept {
    OnSessionClockPaused();
    size_t audioExcludedCount = 0;
    const bool audioPaused = PauseWorldAudio(audioExcludedCount);
    reinterpret_cast<FnMainSetPaused>(kAddrMainSetPaused)(mainPtr, true);
    engine::SetSimulationPaused(true);
    g_pausedByUs.store(true, std::memory_order_release);
    SilenceXInputRumbleFallback();
    g_lastLoggedBlockedMenuRoot = 0;
    g_lastLoggedBlockedReason   = GateFailReason::Eligible;
    log::Debug(
        "SinglePlayerPauseFix: Simulation paused (authState=%d, curState=%s, activeConns=%d, smMode=%d, audioPaused=%d, excl=%zu).",
        snap.authState,
        snap.curStateName[0] != '\0' ? snap.curStateName : "<none>",
        snap.activeConns,
        snap.smMode,
        audioPaused ? 1 : 0,
        audioExcludedCount);
}

void DisengagePause(void* mainPtr, GateFailReason reason) noexcept {
    OnSessionClockUnpaused();
    RestoreWorldAudio();
    if (mainPtr != nullptr && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(mainPtr))) {
        reinterpret_cast<FnMainSetPaused>(kAddrMainSetPaused)(mainPtr, false);
    }
    engine::SetSimulationPaused(false);
    g_pausedByUs.store(false, std::memory_order_release);
    log::Debug("SinglePlayerPauseFix: Simulation resumed (%s).", DescribeReason(reason));
}

bool __fastcall Hooked_MainUpdate(void* mainPtr) {
    ScopedHookCallGuard hookGuard;

    // Join prior frame's async Job5 serverJob (Main::vt[7] 0x14000CB70, idempotent) BEFORE inspecting
    // Server/ServerPeer or mutating GameTimeSettings::TimeScale / Main::setPaused.
    WaitForServerJobSeh(mainPtr);

    const bool photoModeWantsPause = g_photoModePauseRequested.load(std::memory_order_acquire);
    const bool photoModeWantsSlowMo = g_photoModeTimeScaleActive.load(std::memory_order_acquire);

    PauseGateSnapshot snap{};
    const GateFailReason gate = EvaluatePauseEligibilitySeh(
        mainPtr,
        photoModeWantsPause,
        photoModeWantsSlowMo,
        snap);
    const bool wantPause    = (gate == GateFailReason::Eligible);
    const bool isPausedByUs = g_pausedByUs.load(std::memory_order_acquire);
    const bool screenFadeActive = IsScreenFadeWidgetActiveSeh();
    g_inGarageOrHideout.store(snap.inGarage, std::memory_order_release);
    g_drivingMenuOpen.store(snap.drivingMenuOpen, std::memory_order_release);
    g_screenFadeActive.store(screenFadeActive, std::memory_order_release);
    UpdateWeatherSnapshotSeh();
    g_mainFrameSequence.fetch_add(1ULL, std::memory_order_release);
    g_uiContextUpdated.store(true, std::memory_order_release);

    if (!snap.drivingMenuOpen) {
        g_lastLoggedBlockedMenuRoot = 0;
        g_lastLoggedBlockedReason   = GateFailReason::Eligible;
    }

    if (!wantPause) {
        g_fadePauseDeferStartTick = 0ULL;
        g_loggedFadePauseDefer    = false;
    }

    if (wantPause && !isPausedByUs) {
        // If UI/Flow/FadeWidget (e.g. crash reset black screen in UI/Flow/Logic/FadePrefab) is
        // actively enabled on top of the pause menu, defer Main::setPaused(true) briefly so the
        // reset delay and 200 ms fade-from-black finish cleanly instead of freezing solid black.
        bool deferForScreenFade = false;
        if (screenFadeActive) {
            const ULONGLONG nowTick = GetTickCount64();
            if (g_fadePauseDeferStartTick == 0ULL) {
                g_fadePauseDeferStartTick = nowTick;
            }
            constexpr ULONGLONG kMaxFadePauseDeferMs = 2000ULL;
            if ((nowTick - g_fadePauseDeferStartTick) < kMaxFadePauseDeferMs) {
                deferForScreenFade = true;
                if (!g_loggedFadePauseDefer) {
                    g_loggedFadePauseDefer = true;
                    log::Debug("SinglePlayerPauseFix: Deferring simulation pause while UI/Flow/FadeWidget is active.");
                }
            } else {
                log::Debug("SinglePlayerPauseFix: Screen fade defer cap (%llums) reached; engaging pause.",
                           static_cast<unsigned long long>(nowTick - g_fadePauseDeferStartTick));
            }
        }

        if (!deferForScreenFade) {
            g_fadePauseDeferStartTick = 0ULL;
            g_loggedFadePauseDefer    = false;
            RestoreSavedTimeScaleIfActive();
            EngagePause(mainPtr, snap);
        }
    } else if (!wantPause && isPausedByUs) {
        DisengagePause(mainPtr, gate);
        if (snap.drivingMenuOpen) {
            g_lastLoggedBlockedMenuRoot = snap.menuRoot;
            g_lastLoggedBlockedReason   = gate;
        }
    } else if (isPausedByUs) {
        // Detect if Frostbite externally cleared Main::m_isPaused (e.g. level unload path 0x1402811A0)
        // so our MixManager ref-counts, session clock, and EngineSettings pause flag never drift.
        bool enginePaused = false;
        if (!ReadMainPausedSeh(mainPtr, enginePaused) || !enginePaused) {
            DisengagePause(mainPtr, GateFailReason::ExternalUnpause);
        }
    } else if (snap.drivingMenuOpen &&
               (snap.menuRoot != g_lastLoggedBlockedMenuRoot || gate != g_lastLoggedBlockedReason)) {
        // One-shot diagnostic log when the Driving Pause Menu opens but a safety gate blocks pause
        g_lastLoggedBlockedMenuRoot = snap.menuRoot;
        g_lastLoggedBlockedReason   = gate;
        log::Debug(
            "SinglePlayerPauseFix: Driving Pause Menu open but pause blocked (%s) "
            "[clientState=%d, menuRoot=0x%llX, isInGarage=%d, server=0x%llX, serverReady=%d, "
            "activeConns=%d, authState=%d, allDriveSM=0x%llX, curState=%s(0x%llX), smMode=%d].",
            DescribeReason(gate),
            snap.clientState,
            static_cast<unsigned long long>(snap.menuRoot),
            snap.isInGarage,
            static_cast<unsigned long long>(snap.server),
            snap.serverReady,
            snap.activeConns,
            snap.authState,
            static_cast<unsigned long long>(snap.allDriveSM),
            snap.curStateName[0] != '\0' ? snap.curStateName : "<none>",
            static_cast<unsigned long long>(snap.curState),
            snap.smMode);
    }

    g_soloSpSessionActive.store(snap.soloSpSession, std::memory_order_release);

    // Apply or restore Photo Mode Slow-Mo GameTimeSettings::TimeScale (+0x48) right before
    // orig(mainPtr) so CinebotCamera::commitShot's setTimeScale cannot override it on sim ticks,
    // and scale solo-SP SessionClock::getTime (CORE-06) to match so railed traffic and weapon/
    // pursuit/HUD timers slow down proportionally instead of running up to 20x fast.
    if (photoModeWantsSlowMo && !wantPause && !g_pausedByUs.load(std::memory_order_acquire) && snap.soloSpEligible) {
        uintptr_t gtsAddr = 0;
        float curScale = 1.0f;
        if (ReadGameTimeSettingsTimeScaleSeh(gtsAddr, curScale)) {
            if (!g_savedTimeScaleValid || g_savedTimeScaleGtsAddr != gtsAddr) {
                g_savedOriginalTimeScale = (std::isfinite(curScale) && curScale > 0.0f) ? curScale : 1.0f;
                g_savedTimeScaleGtsAddr  = gtsAddr;
                g_savedTimeScaleValid    = true;
            }
            const float targetScale = fb::clamp(g_photoModeTimeScale.load(std::memory_order_acquire), 0.05f, 1.0f);
            WriteGameTimeSettingsTimeScaleSeh(gtsAddr, targetScale);
            UpdateSessionClockTimeScale(static_cast<double>(targetScale));
        } else {
            UpdateSessionClockTimeScale(1.0);
        }
    } else {
        if (g_savedTimeScaleValid) {
            RestoreSavedTimeScaleIfActive();
        }
        UpdateSessionClockTimeScale(1.0);
    }

    // Reset accumulated pause clock offset cleanly whenever we are unpaused and outside an active
    // solo Single-Player session (leaving ClientState_Ingame or transitioning into Multiplayer).
    if (!g_pausedByUs.load(std::memory_order_acquire) && !snap.soloSpSession) {
        ResetSessionClockOffset();
    }

    return (*g_mainUpdateHook) ? g_mainUpdateHook->call<bool>(mainPtr) : false;
}

} // namespace

void InstallSinglePlayerPauseFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // Require IntroSkipFix's UISystem/RaceUISystem vtable hooks so we cleanly share the
    // realDeltaTime UI update point without conflicting hooks and never stall UI menus.
    if (!AreUISystemUpdateHooksInstalled()) {
        g_installed.store(false, std::memory_order_release);
        log::Warn("SinglePlayerPauseFix: IntroSkipFix UISystem update hooks not active; aborting install.");
        return;
    }

    // 1. Verify .pdata RUNTIME_FUNCTION bounds for every non-leaf hooked/invoked function
    if (!ru::hooks::VerifyFunctionPdata(kAddrMainUpdate, kAddrMainUpdateEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrMainWaitForServerJob, kAddrMainWaitForServerEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrGetSessionClockTime, kAddrGetSessionClockTimeEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrMixManagerSetPaused, kAddrMixManagerSetPausedEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrUpdateGraphVoices, kAddrUpdateGraphVoicesEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAudioCoreAllocCmd, kAddrAudioCoreAllocCmdEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAudioVoiceSetPauseState, kAddrAudioVoiceSetPauseStateEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrCallbackArrayAddNode, kAddrCallbackArrayAddNodeEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAudioCoreDeactivateCb, kAddrAudioCoreDeactivateCbEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrCallbackArrayDestroyCb, kAddrCallbackArrayDestroyCbEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAudioCoreCompletePause, kAddrAudioCoreCompletePauseEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrAudioCoreCompleteResume, kAddrAudioCoreCompleteResumeEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrFlushPending, kAddrFlushPendingEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrFlushDeferredSeq, kAddrFlushDeferredSeqEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrSeqUpdateSingle, kAddrSeqUpdateSingleEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrDelayUpdater, kAddrDelayUpdaterEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrStopWatchUpdater, kAddrStopWatchUpdaterEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrStopWatchGetMultProp, kAddrStopWatchGetMultEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrStopWatchGetTrigProp, kAddrStopWatchGetTrigEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrBusFireEvent, kAddrBusFireEventEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrBusFireEventByHash, kAddrBusFireEventByHashEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrEntityFireEvent, kAddrEntityFireEventEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrGetBusInfo, kAddrGetBusInfoEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrIntDeltaGetProp, kAddrIntDeltaGetPropEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrFloatDeltaGetProp, kAddrFloatDeltaGetPropEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrPropNotify, kAddrPropNotifyEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrLetterBoxUpdate, kAddrLetterBoxUpdateEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrDestManagerUpdate, kAddrDestManagerUpdateEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrUiDestTrackerUpdate, kAddrUiDestTrackerUpdateEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrUiPoiProviderUpdate, kAddrUiPoiProviderEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrUiCollectiblePoiUpdate, kAddrUiCollectiblePoiEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrUiEventPoiUpdate, kAddrUiEventPoiEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrRemotePadStatusUpdate, kAddrRemotePadStatusEnd, "SinglePlayerPauseFix", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrUiEntityManagerUpdate, kAddrUiEntityManagerEnd, "SinglePlayerPauseFix", true)) {
        g_installed.store(false, std::memory_order_release);
        log::Warn("SinglePlayerPauseFix: .pdata RUNTIME_FUNCTION bounds mismatch; aborting install.");
        return;
    }

    // 2. Verify exact unpacked prologue byte signatures on every target function
    if (!VerifyBytes(kAddrMainUpdate, kSigMainUpdate, sizeof(kSigMainUpdate)) ||
        !VerifyBytes(kAddrMainSetPaused, kSigMainSetPaused, sizeof(kSigMainSetPaused)) ||
        !VerifyBytes(kAddrMainIsPaused, kSigMainIsPaused, sizeof(kSigMainIsPaused)) ||
        !VerifyBytes(kAddrMainIsServerReady, kSigMainIsServerReady, sizeof(kSigMainIsServerReady)) ||
        !VerifyBytes(kAddrGetSessionClockTime, kSigGetSessionClockTime, sizeof(kSigGetSessionClockTime)) ||
        !VerifyBytes(kAddrSoundSysSetPaused, kSigSoundSysSetPaused, sizeof(kSigSoundSysSetPaused)) ||
        !VerifyBytes(kAddrMixManagerSetPaused, kSigMixManagerSetPaused, sizeof(kSigMixManagerSetPaused)) ||
        !VerifyBytes(kAddrMutexLock, kSigMutexLock, sizeof(kSigMutexLock)) ||
        !VerifyBytes(kAddrMutexUnlock, kSigMutexUnlock, sizeof(kSigMutexUnlock)) ||
        !VerifyBytes(kAddrUpdateGraphVoices, kSigUpdateGraphVoices, sizeof(kSigUpdateGraphVoices)) ||
        !VerifyBytes(kAddrAudioCoreAllocCmd, kSigAudioCoreAllocCmd, sizeof(kSigAudioCoreAllocCmd)) ||
        !VerifyBytes(kAddrAudioVoiceSetPauseState, kSigAudioVoiceSetPauseState, sizeof(kSigAudioVoiceSetPauseState)) ||
        !VerifyBytes(kAddrCallbackNodeCtor, kSigCallbackNodeCtor, sizeof(kSigCallbackNodeCtor)) ||
        !VerifyBytes(kAddrCallbackArrayAddNode, kSigCallbackArrayAddNode, sizeof(kSigCallbackArrayAddNode)) ||
        !VerifyBytes(kAddrAudioCoreActivateCb, kSigAudioCoreActivateCb, sizeof(kSigAudioCoreActivateCb)) ||
        !VerifyBytes(kAddrAudioCoreDeactivateCb, kSigAudioCoreDeactivateCb, sizeof(kSigAudioCoreDeactivateCb)) ||
        !VerifyBytes(kAddrAudioCoreDestroyCb, kSigAudioCoreDestroyCb, sizeof(kSigAudioCoreDestroyCb)) ||
        !VerifyBytes(kAddrCallbackArrayDestroyCb, kSigCallbackArrayDestroyCb, sizeof(kSigCallbackArrayDestroyCb)) ||
        !VerifyBytes(kAddrAudioCoreCompletePause, kSigAudioCoreCompletePause, sizeof(kSigAudioCoreCompletePause)) ||
        !VerifyBytes(kAddrAudioCoreCompleteResume, kSigAudioCoreCompleteResume, sizeof(kSigAudioCoreCompleteResume)) ||
        !VerifyBytes(kAddrAudioCoreGetMixCycle, kSigAudioCoreGetMixCycle, sizeof(kSigAudioCoreGetMixCycle)) ||
        !VerifyBytes(kAddrAudioCoreLock, kSigAudioCoreLock, sizeof(kSigAudioCoreLock)) ||
        !VerifyBytes(kAddrAudioCoreUnlock, kSigAudioCoreUnlock, sizeof(kSigAudioCoreUnlock)) ||
        !VerifyBytes(kAddrFlushPending, kSigFlushPending, sizeof(kSigFlushPending)) ||
        !VerifyBytes(kAddrFlushDeferredSeq, kSigFlushDeferredSeq, sizeof(kSigFlushDeferredSeq)) ||
        !VerifyBytes(kAddrSeqUpdateSingle, kSigSeqUpdateSingle, sizeof(kSigSeqUpdateSingle)) ||
        !VerifyBytes(kAddrDelayUpdater, kSigDelayUpdater, sizeof(kSigDelayUpdater)) ||
        !VerifyBytes(kAddrStopWatchUpdater, kSigStopWatchUpdater, sizeof(kSigStopWatchUpdater)) ||
        !VerifyBytes(kAddrStopWatchGetMultProp, kSigStopWatchGetMultProp, sizeof(kSigStopWatchGetMultProp)) ||
        !VerifyBytes(kAddrStopWatchGetTrigProp, kSigStopWatchGetTrigProp, sizeof(kSigStopWatchGetTrigProp)) ||
        !VerifyBytes(kAddrBusFireEvent, kSigBusFireEvent, sizeof(kSigBusFireEvent)) ||
        !VerifyBytes(kAddrBusFireEventByHash, kSigBusFireEventByHash, sizeof(kSigBusFireEventByHash)) ||
        !VerifyBytes(kAddrEntityFireEvent, kSigEntityFireEvent, sizeof(kSigEntityFireEvent)) ||
        !VerifyBytes(kAddrGetBusInfo, kSigGetBusInfo, sizeof(kSigGetBusInfo)) ||
        !VerifyBytes(kAddrIntDeltaGetProp, kSigIntDeltaGetProp, sizeof(kSigIntDeltaGetProp)) ||
        !VerifyBytes(kAddrFloatDeltaGetProp, kSigFloatDeltaGetProp, sizeof(kSigFloatDeltaGetProp)) ||
        !VerifyBytes(kAddrPropGetPtr, kSigPropGetPtr, sizeof(kSigPropGetPtr)) ||
        !VerifyBytes(kAddrPropNotify, kSigPropNotify, sizeof(kSigPropNotify)) ||
        !VerifyBytes(kAddrLetterBoxUpdate, kSigLetterBoxUpdate, sizeof(kSigLetterBoxUpdate)) ||
        !VerifyBytes(kAddrDestManagerUpdate, kSigDestManagerUpdate, sizeof(kSigDestManagerUpdate)) ||
        !VerifyBytes(kAddrUiDestTrackerUpdate, kSigUiDestTrackerUpdate, sizeof(kSigUiDestTrackerUpdate)) ||
        !VerifyBytes(kAddrUiPoiProviderUpdate, kSigUiPoiProviderUpdate, sizeof(kSigUiPoiProviderUpdate)) ||
        !VerifyBytes(kAddrUiCollectiblePoiUpdate, kSigUiCollectiblePoiUpdate, sizeof(kSigUiCollectiblePoiUpdate)) ||
        !VerifyBytes(kAddrUiEventPoiUpdate, kSigUiEventPoiUpdate, sizeof(kSigUiEventPoiUpdate)) ||
        !VerifyBytes(kAddrRemotePadStatusUpdate, kSigRemotePadStatusUpdate, sizeof(kSigRemotePadStatusUpdate)) ||
        !VerifyBytes(kAddrUiEntityManagerUpdate, kSigUiEntityManagerUpdate, sizeof(kSigUiEntityManagerUpdate))) {
        g_installed.store(false, std::memory_order_release);
        log::Warn("SinglePlayerPauseFix: Function prologue byte signature mismatch; aborting install.");
        return;
    }

    LARGE_INTEGER qpcFreq{};
    if (!QueryPerformanceFrequency(&qpcFreq) || qpcFreq.QuadPart <= 0) {
        g_installed.store(false, std::memory_order_release);
        log::Error("SinglePlayerPauseFix: QueryPerformanceFrequency failed; aborting install.");
        return;
    }
    g_invQpcFreq = 1.0 / static_cast<double>(qpcFreq.QuadPart);

    // 3. Install SafetyHookInline detours atomically on SessionClock::getTime (0x1404D30B0),
    //    SoundGraphVoiceUpdater::update (0x141077CF0), & Main::update (0x14000C380)
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 50);
    if (!tx.AddInline(
            g_getSessionClockTimeHook,
            kAddrGetSessionClockTime,
            reinterpret_cast<void*>(&Hooked_GetSessionClockTime),
            "SinglePlayerPauseFix(SessionClock::getTime)") ||
        !tx.AddInline(
            g_updateGraphVoicesHook,
            kAddrUpdateGraphVoices,
            reinterpret_cast<void*>(&Hooked_UpdateGraphVoices),
            "SinglePlayerPauseFix(SoundGraphVoiceUpdater::update)") ||
        !tx.AddInline(
            g_mainUpdateHook,
            kAddrMainUpdate,
            reinterpret_cast<void*>(&Hooked_MainUpdate),
            "SinglePlayerPauseFix(Main::update)")) {
        g_installed.store(false, std::memory_order_release);
        log::Error("SinglePlayerPauseFix: Failed to install required inline hooks; rolled back.");
        return;
    }
    tx.Commit();

    SetPostUISystemUpdateCallback(&OnPostUISystemUpdate);

    log::Info("SinglePlayerPauseFix: Installed native Single-Player simulation pause (Enabled=%d).",
              Config::IsSinglePlayerPauseEnabled() ? 1 : 0);
}

void ShutdownSinglePlayerPauseFix() {
    SetPostUISystemUpdateCallback(nullptr);
    g_photoModePauseRequested.store(false, std::memory_order_release);
    g_photoModeTimeScaleActive.store(false, std::memory_order_release);
    g_photoModeTimeScale.store(1.0f, std::memory_order_release);
    g_soloSpSessionActive.store(false, std::memory_order_release);
    g_uiContextUpdated.store(false, std::memory_order_release);
    g_inGarageOrHideout.store(false, std::memory_order_release);
    g_drivingMenuOpen.store(false, std::memory_order_release);
    g_screenFadeActive.store(false, std::memory_order_release);
    g_weatherValid.store(false, std::memory_order_release);
    g_weatherWet.store(false, std::memory_order_release);
    g_fadePauseDeferStartTick = 0ULL;
    g_loggedFadePauseDefer    = false;

    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_mainUpdateHook) {
        g_mainUpdateHook->disable();
    }
    if (*g_updateGraphVoicesHook) {
        g_updateGraphVoicesHook->disable();
    }
    if (*g_getSessionClockTimeHook) {
        g_getSessionClockTimeHook->disable();
    }

    // Drain any in-flight hook calls before destroying trampolines or cleaning up audio state.
    const bool hooksDrained = ru::hooks::DrainActiveCalls(g_activeHookCalls, 50);
    if (hooksDrained) {
        if (*g_mainUpdateHook) {
            g_mainUpdateHook->reset();
        }
        if (*g_updateGraphVoicesHook) {
            g_updateGraphVoicesHook->reset();
        }
        if (*g_getSessionClockTimeHook) {
            g_getSessionClockTimeHook->reset();
        }
    } else {
        log::Warn("SinglePlayerPauseFix: %u hook call(s) still active at shutdown; retaining disabled trampolines.",
                  g_activeHookCalls.load(std::memory_order_acquire));
    }

    RestoreSavedTimeScaleIfActive();

    if (g_pausedByUs.load(std::memory_order_acquire) || g_audioPausedRoot) {
        uintptr_t mainAddr = 0;
        ReadPtrSeh(kGlobalMainPtr, mainAddr);
        DisengagePause(
            ru::seh::IsPlausibleUserPtr(mainAddr) ? reinterpret_cast<void*>(mainAddr) : nullptr,
            GateFailReason::Shutdown);
    } else {
        OnSessionClockUnpaused();
        engine::SetSimulationPaused(false);
    }
    ResetSessionClockOffset();
    g_soloSpSessionActive.store(false, std::memory_order_release);

    // Under [audioCoreSys + 0x118]: destroy slot-0 callback node, directly resume any
    // stranded non-'Pau0' voices, and wait for [audioCoreSys + 0x220] to advance by
    // 2 mix cycles so zero ASI .text pointers remain in flight before DLL unload.
    CleanupAndDrainAudioCoreOnShutdown();
}

bool IsPhotoModePauseEligible() noexcept {
    if (!g_installed.load(std::memory_order_acquire)) {
        return false;
    }
    uintptr_t mainAddr = 0;
    if (!ReadPtrSeh(kGlobalMainPtr, mainAddr) || !ru::seh::IsPlausibleUserPtr(mainAddr)) {
        return false;
    }
    PauseGateSnapshot snap{};
    EvaluatePauseEligibilitySeh(reinterpret_cast<void*>(mainAddr), false, true, snap);
    return snap.soloSpEligible;
}

void SetPhotoModePauseRequested(bool paused) noexcept {
    g_photoModePauseRequested.store(paused, std::memory_order_release);
}

void SetPhotoModeTimeScale(float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.0f || scale >= 0.9999f) {
        g_photoModeTimeScale.store(1.0f, std::memory_order_release);
        g_photoModeTimeScaleActive.store(false, std::memory_order_release);
        return;
    }
    const float clamped = fb::clamp(scale, 0.05f, 1.0f);
    g_photoModeTimeScale.store(clamped, std::memory_order_release);
    g_photoModeTimeScaleActive.store(true, std::memory_order_release);
}

bool IsScreenFadeActive() noexcept {
    return IsScreenFadeWidgetActiveSeh();
}

bool IsUiContextStateReady() noexcept {
    return g_installed.load(std::memory_order_acquire) &&
           g_uiContextUpdated.load(std::memory_order_acquire);
}

bool IsInGarageOrHideout() noexcept {
    return g_inGarageOrHideout.load(std::memory_order_acquire);
}

bool IsDrivingMenuOpen() noexcept {
    return g_drivingMenuOpen.load(std::memory_order_acquire);
}

bool IsScreenFadeActiveCached() noexcept {
    return g_screenFadeActive.load(std::memory_order_acquire);
}

bool IsWeatherStateValid() noexcept {
    return g_installed.load(std::memory_order_acquire) &&
           g_weatherValid.load(std::memory_order_acquire);
}

bool IsWeatherWet() noexcept {
    return g_weatherWet.load(std::memory_order_acquire);
}

uint64_t GetMainFrameSequence() noexcept {
    return g_mainFrameSequence.load(std::memory_order_acquire);
}

} // namespace ru::gameplay
