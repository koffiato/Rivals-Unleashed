// SPDX-License-Identifier: MIT
#include "gameplay/LoadingFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <intrin.h>

#pragma intrinsic(_ReturnAddress)

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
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

constexpr uintptr_t kMaxValidUserAddr = 0x00007FFFFFFEFFFFULL;

// 1. CasBundleReadManager async self-chaining worker & wake hooks
//    - Stock ResourceManager::update (0x140179660) schedules one turboLoop job per frame and
//      pumpLoop (0x14017E750) exits immediately on any -1 return while leaving asyncModeGate
//      (+0x18) = 1 so CasDecompressRunner defers LZ4 decompression by a full frame.
//    - Replacing turboLoop with a self-chaining JobManager worker that passes bit 0x20 (sync
//      in-place decompression on the worker thread), briefly yields on AsyncIoManager waits,
//      sleeps dormant on empty queues or external compartment-listener latches, and wakes on
//      enqueue / acknowledgeEvent decouples streaming throughput from frame rate.
constexpr uintptr_t kGlobalCasBundleReadMgr        = 0x141CDD360ULL;
constexpr uintptr_t kGlobalCasPumpCounter          = 0x141CACDA0ULL;
constexpr uintptr_t kAddrCasStateTable             = 0x1413FD410ULL;
constexpr uintptr_t kAddrCasPumpEpilogue           = 0x140181840ULL;
constexpr uintptr_t kAddrCasReleaseDecompBufs      = 0x140180790ULL;
constexpr uintptr_t kAddrCasReleaseDecompBufsEnd   = 0x140180825ULL;
constexpr uintptr_t kAddrCasDrainDeferred          = 0x14017FE90ULL;
constexpr uintptr_t kAddrCasDrainDeferredEnd       = 0x14017FF9DULL;
constexpr uintptr_t kAddrCasRetireMatchedBegin     = 0x140180149ULL;
constexpr uintptr_t kAddrCasRetireMatchedEnd       = 0x140180265ULL;
constexpr uintptr_t kAddrCasRetireDirectWatermarkMid = 0x140180213ULL;
constexpr uintptr_t kAddrFbThreadCtor              = 0x140131030ULL;
constexpr uintptr_t kAddrFbThreadCtorEnd           = 0x1401310BDULL;
constexpr uintptr_t kAddrFbThreadDtor              = 0x1401313F0ULL;
constexpr uintptr_t kAddrFbThreadDtorEnd           = 0x14013145DULL;
constexpr uintptr_t kAddrShutdownResourceManager   = 0x140178CF0ULL;
constexpr uintptr_t kAddrShutdownResourceManagerEnd = 0x140178D10ULL;
constexpr uintptr_t kAddrJobHandleIsValid          = 0x140712830ULL;
constexpr uintptr_t kAddrJobHandleIsDone           = 0x1407112E0ULL;
constexpr uintptr_t kAddrJobManagerWaitForJob      = 0x140134500ULL;

constexpr uintptr_t kAddrCasBundleTurboLoop        = 0x14017E870ULL;
constexpr uintptr_t kAddrCasBundleTurboLoopEnd     = 0x14017E91AULL;
constexpr uintptr_t kAddrCasBundleUpdate           = 0x14017E920ULL;
constexpr uintptr_t kAddrCasBundleUpdateEnd        = 0x14017E9E7ULL;
constexpr uintptr_t kAddrAreAllQueuesIdle          = 0x1401790B0ULL;
constexpr uintptr_t kAddrAreAllQueuesIdleEnd       = 0x140179109ULL;
constexpr uintptr_t kAddrEnqueueChunkReadOp        = 0x14017E020ULL;
constexpr uintptr_t kAddrEnqueueChunkReadOpEnd     = 0x14017E17AULL;
constexpr uintptr_t kAddrEndChunkRead              = 0x140178E30ULL;
constexpr uintptr_t kAddrEndChunkReadEnd           = 0x140178E7CULL;
constexpr uintptr_t kAddrMountBundlesAsync         = 0x140178AA0ULL;
constexpr uintptr_t kAddrMountBundlesAsyncEnd      = 0x140178AF9ULL;
constexpr uintptr_t kAddrAcknowledgeEvent          = 0x14017A190ULL;
constexpr uintptr_t kAddrAcknowledgeEventEnd       = 0x14017A205ULL;

constexpr size_t    kOffCasAsyncModeGate           = 0x18ULL;
constexpr size_t    kOffCasBaseFlags               = 0x1CULL;
constexpr size_t    kOffCasMainJobHandle           = 0x20ULL;
constexpr size_t    kOffCasShard0Base              = 0x1800ULL;
constexpr size_t    kCasShardStride                = 0x880ULL;
constexpr size_t    kOffCasShardDeferredBase       = 0x68ULL;
constexpr size_t    kOffCasShardCompletedCount     = 0x168ULL;
constexpr size_t    kOffCasShardDeferredSeqA       = 0x16CULL;
constexpr size_t    kOffCasShardQueuedCount        = 0x178ULL;
constexpr size_t    kOffCasShardIoBatchBase        = 0x200ULL;
constexpr size_t    kOffCasShardIoBatch0Count      = 0x278ULL;
constexpr size_t    kOffCasShardIoBatch1Count      = 0x2F8ULL;
constexpr size_t    kOffCasShardState              = 0x6A0ULL;
constexpr size_t    kOffCasShardDecompProgress     = 0x7A4ULL;
constexpr size_t    kOffCasShardDecompFlagPtr      = 0x810ULL;
constexpr size_t    kOffCasShardDecompScratch      = 0x820ULL;
constexpr size_t    kOffCasShardDecompClear830     = 0x830ULL;
constexpr size_t    kOffCasShardDecompActive       = 0x844ULL;
constexpr size_t    kOffCasShardIndex              = 0x850ULL;
constexpr size_t    kOffCasShardJobHandle          = 0x858ULL;
constexpr uintptr_t kGlobalRetroBufferState        = 0x141CACDA8ULL;
constexpr uint32_t  kCasFlagSyncDecompress         = 0x20U;
constexpr int32_t   kCasStateCount                 = 24;
constexpr uint32_t  kMaxCasShardStepsPerSlice      = 64u;

// 1b. LocalSocket-only PacketSocket + TimeSync handshake fast-path (online UDP untouched)
constexpr uintptr_t kVtableLocalSocket             = 0x1413F7140ULL;
constexpr uintptr_t kVtableRoutePlannerSocket      = 0x141620AC0ULL;
constexpr uintptr_t kVtableTransportPeer           = 0x1414B6718ULL;
constexpr uintptr_t kAddrPacketSocketUpdate        = 0x1404F5110ULL;
constexpr uintptr_t kAddrPacketSocketUpdateEnd     = 0x1404F517CULL;
constexpr uintptr_t kAddrStartTimeSync             = 0x1404D2440ULL;
constexpr uintptr_t kAddrUpdateClockSkewMedian     = 0x1404D4630ULL;
constexpr uintptr_t kAddrUpdateClockSkewMedianEnd  = 0x1404D46ABULL;

constexpr size_t    kOffRoutePlannerLocalSock      = 0x10ULL;
constexpr size_t    kOffPktSockPeerTreeSentinel    = 0x20ULL;
constexpr size_t    kOffPktSockPeerTreeRoot        = 0x30ULL;
constexpr size_t    kOffPktSockTreeNodeKey         = 0x18ULL;
constexpr size_t    kOffPktSockTreeNodeVal         = 0x20ULL;
constexpr size_t    kOffPktSockPeerAddr            = 0x08ULL;
constexpr size_t    kOffPktSockPeerAddrLen         = 0x48ULL;
constexpr size_t    kOffPktSockUdpSocket           = 0x90ULL;
constexpr size_t    kOffPktSockTickInterval        = 0xA4ULL;
constexpr size_t    kOffConnStreamTransportPeer    = 0x18ULL;
constexpr size_t    kOffConnMainTransportPeer      = 0x678ULL;
constexpr size_t    kOffConnPeerRttSample          = 0xD30ULL;
constexpr size_t    kOffConnPeerId                 = 0xD74ULL;
constexpr size_t    kOffConnPeerSamplesReady       = 0xDB4ULL;
constexpr size_t    kOffConnPeerSampleBufPtr       = 0xDB8ULL;
constexpr size_t    kOffConnPeerSampleIndex        = 0xDC0ULL;
constexpr size_t    kOffConnPeerTransportPeer      = 0xDE0ULL;
constexpr size_t    kOffTransportPeerPacketSocketPtr = 0x70ULL;

// 1b2. Local handshake zero-dt packet drain on Main::waitForServerJob (remote MP untouched)
constexpr uintptr_t kAddrMainWaitForServerJob        = 0x14000CB70ULL;
constexpr uintptr_t kAddrMainWaitForServerJobEnd     = 0x14000CBD4ULL;
constexpr uintptr_t kAddrGameContextSetThread        = 0x140228320ULL; // leaf function
constexpr uintptr_t kAddrEnginePeerUpdate            = 0x1404F0A30ULL;
constexpr uintptr_t kAddrEnginePeerUpdateEnd         = 0x1404F0A5FULL;
constexpr uintptr_t kAddrEnginePeerRecv              = 0x1404F6A50ULL;
constexpr uintptr_t kAddrEnginePeerRecvEnd           = 0x1404F6A80ULL;
constexpr uintptr_t kAddrEnginePeerSendPulse         = 0x1404F87B0ULL;
constexpr uintptr_t kAddrEnginePeerSendPulseEnd      = 0x1404F87E4ULL;

constexpr size_t    kOffMainServer                   = 0x50ULL;
constexpr size_t    kOffMainClient                   = 0x58ULL;
constexpr size_t    kOffClientGameContext            = 0x28ULL;
constexpr size_t    kOffClientPendingLevelList       = 0xF8ULL;
constexpr size_t    kOffClientState                  = 0x338ULL;
constexpr size_t    kOffClientNetMgr                 = 0x448ULL;
constexpr size_t    kOffClientNetMgrPeer             = 0x38ULL;
constexpr size_t    kOffServerPeer                   = 0x90ULL;
constexpr size_t    kOffEnginePeerPacketSocket       = 0x78ULL;
constexpr size_t    kOffEnginePeerConnSentinel       = 0x3A20ULL;
constexpr size_t    kOffEnginePeerConnHead           = 0x3A28ULL;
constexpr size_t    kOffEnginePeerConnNodeVal        = 0x20ULL;
constexpr size_t    kOffEngineConnReadyToSend        = 0x1F7ULL;
constexpr uint32_t  kMaxLocalHandshakePumpRounds     = 24U;

// 1c. AsyncIoManager lost-wakeup fixes (prevents unconditional 30 ms CV waits when pending work exists)
constexpr uintptr_t kAddrAsyncIoThreadLoopBegin    = 0x140124060ULL;
constexpr uintptr_t kAddrAsyncIoThreadLoopEnd      = 0x140124150ULL;
constexpr uintptr_t kAddrAsyncIoLoopTop            = 0x140124085ULL;
constexpr uintptr_t kAddrAsyncIoWaitCheckMid       = 0x1401240C0ULL;
constexpr uintptr_t kAddrAsyncIoShutdownCheck      = 0x1401240E0ULL;
constexpr uintptr_t kAddrAsyncIoCloseChunkBegin    = 0x1401239E4ULL;
constexpr uintptr_t kAddrAsyncIoCloseChunkEnd      = 0x140123B06ULL;
constexpr uintptr_t kAddrAsyncIoCloseUnlockMid     = 0x140123AE5ULL;
constexpr uintptr_t kAddrAsyncIoServiceChannel     = 0x140124150ULL;
constexpr uintptr_t kAddrAsyncIoServiceChannelEnd  = 0x140124183ULL;
constexpr uintptr_t kAddrEaConditionSignal         = 0x1401B3ED0ULL;
constexpr uintptr_t kAddrEaConditionSignalEnd      = 0x1401B3FFEULL;

// 1d. Pipelined Server SubLevel loading (pre-request lookahead + same-tick ready pops)
constexpr uintptr_t kAddrServerSubLevelStep        = 0x1403B4390ULL;
constexpr uintptr_t kAddrServerSubLevelStepEnd     = 0x1403B43CCULL;
constexpr uintptr_t kAddrRequestSubLevel           = 0x1403AC9F0ULL;
constexpr uintptr_t kAddrRequestSubLevelEnd        = 0x1403ACD8EULL;

constexpr size_t    kOffLoadStateSubLevelList      = 0x178ULL;
constexpr size_t    kOffLoadStateSubLevelInFlight  = 0x8F4ULL;
constexpr size_t    kOffSubLevelNodePathPtr        = 0x10ULL;
constexpr size_t    kOffSubLevelNodeExtra20        = 0x20ULL;
constexpr size_t    kOffSubLevelNodeExtra24        = 0x24ULL;
constexpr size_t    kOffSubLevelNodeExtra28        = 0x28ULL;
constexpr size_t    kOffSubLevelNodeCompParam      = 0x2CULL;
constexpr size_t    kOffSubLevelNodeEntryPtr       = 0x30ULL;
constexpr size_t    kOffSubLevelEntryState         = 0x08ULL;
constexpr size_t    kOffSubLevelEntryCompId        = 0x64ULL;
constexpr uint16_t  kInvalidSubLevelCompId         = 0x0BBDU;
constexpr uint32_t  kSubLevelLookaheadLimit        = 16U;
constexpr uint32_t  kSubLevelMaxPopPerTick         = 64U;

// 1e. Local-only ServerGameplayEntity sync countdown fast-path (remote MP untouched)
constexpr uintptr_t kAddrServerSyncEnterBegin    = 0x140AF9340ULL;
constexpr uintptr_t kAddrServerSyncEnterEnd      = 0x140AF9388ULL;
constexpr uintptr_t kAddrServerSyncAdd5          = 0x140AF936BULL;
constexpr uintptr_t kAddrServerSyncDeadlineMid   = 0x140AF9373ULL;
constexpr uintptr_t kGlobalServerGameContext     = 0x141D1B788ULL;
constexpr size_t    kOffServerCtxPeer            = 0x68ULL;
constexpr size_t    kOffServerPeerConnsBegin     = 0x3A90ULL;
constexpr size_t    kOffServerPeerConnsEnd       = 0x3A98ULL;

constexpr uint8_t kSigServerSyncAdd5[8] = {
    0xF2, 0x0F, 0x58, 0x05, 0xAD, 0xA4, 0xA1, 0x00,
};
constexpr uint8_t kSigServerSyncDeadlineMid[11] = {
    0x0F, 0x28, 0xC8, 0xF2, 0x0F, 0x11, 0x83, 0x78, 0x02, 0x00, 0x00,
};

constexpr size_t    kOffAsyncIoWorkCv              = 0x40ULL;
constexpr size_t    kOffAsyncIoShutdownFlag        = 0x1F8ULL;
constexpr size_t    kOffAsyncIoHighPrioPreempt     = 0x1F9ULL;
constexpr size_t    kOffAsyncIoActiveBank          = 0x278ULL;
constexpr size_t    kOffAsyncIoBank0Pending        = 0x288ULL;
constexpr size_t    kAsyncIoBankStride             = 0x478ULL;
constexpr size_t    kOffAsyncIoBankPending         = 0x08ULL;
constexpr size_t    kOffAsyncIoBankCompleted       = 0x0CULL;

// Verified engine loading globals & code cross-references for occluded-loading vs bundle-streaming gating:
// - 0x140353CA0: `mov rax, [0x141D09F10]; ret` -> UISystem* (+0x6A0 = UiLoadingScreen*; +0x10 = state, +0x14 = wantShown)
// - 0x14033CCF2: `cmp qword ptr [0x141D08BC8], 0` -> StreamingGateUpdater* (non-null while ClientStreamingGateEntity waits)
constexpr uintptr_t kAddrGetUiSystemRef            = 0x140353CA0ULL;
constexpr uintptr_t kAddrStreamingGateCheckRef     = 0x14033CCF2ULL;

constexpr uintptr_t kGlobalUiSystemPtr             = 0x141D09F10ULL;
constexpr uintptr_t kGlobalStreamingGatePtr        = 0x141D08BC8ULL;
constexpr size_t    kOffStreamingGateBegin         = 0x18ULL;
constexpr size_t    kOffStreamingGateEnd           = 0x20ULL;
constexpr size_t    kMaxStreamingGateEntries       = 64u;
constexpr size_t    kOffCasShard0QueueCount        = 0x1978ULL; // read @ 0x1401790CA (::isIdle)
constexpr size_t    kOffCasShard0State             = 0x1EA0ULL; // read @ 0x1401790D9 (::isIdle, 0 = idle)

constexpr size_t    kOffUiSysLoadingScreen        = 0x6A0ULL; // read @ 0x140927D31
constexpr size_t    kOffUiLoadingState            = 0x10ULL;  // read @ 0x1407B2336 (2..5 = active load/show)
constexpr size_t    kOffUiLoadingWantShown        = 0x14ULL;  // read @ 0x1407AD3B4 / 0x1407B236C

// 2. fb::Thread::sleep (0x1401341F0 -> 0x1401B4060 -> SleepEx(ms, TRUE)) & 11 verified synchronous
//    bundle-load / compartment-flush / boot-init polling loops that sleep 5-100 ms (~15.6 ms OS timer
//    quantum) prior to calling ResourceManager::update (0x140179660) or retrying initialization:
constexpr uintptr_t kAddrThreadSleep         = 0x1401341F0ULL;
constexpr uintptr_t kAddrThreadSleepEnd      = 0x14013420AULL;
constexpr uintptr_t kServerStartSleepRetAddr = 0x1403F5AC1ULL;

struct SyncPollCallSite {
    uintptr_t movInsnAddr;
    uintptr_t returnAddr;
    uint8_t   expectedBytes[10];
};

constexpr SyncPollCallSite kSyncPollSites[11] = {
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
    // Main::init PatchFramework poll (0x1400091E0..0x1400097E6)
    {0x140009330ULL, 0x14000933AULL, {0xB9, 0x0A, 0x00, 0x00, 0x00, 0xE8, 0xB6, 0xAE, 0x12, 0x00}},
    // Common::initStreamingPools retry poll (0x1403B6319..0x1403B638C)
    {0x1403B6374ULL, 0x1403B637EULL, {0xB9, 0x05, 0x00, 0x00, 0x00, 0xE8, 0x72, 0xDE, 0xD7, 0xFF}},
    // Server::start socket retry poll (0x1403F57A0..0x1403F5B95)
    {0x1403F5AB7ULL, kServerStartSleepRetAddr, {0xB9, 0x64, 0x00, 0x00, 0x00, 0xE8, 0x2F, 0xE7, 0xD3, 0xFF}},
};

// 2b. Decoupled Mode 0 loading: uncap GameTime::tick Mode 0 while no level is installed,
//     and cap Dx11RenderDevice::presentScreens to 60 FPS so loading state machines run uncapped.
constexpr uintptr_t kGlobalMainPtr            = 0x141A4A868ULL;
constexpr size_t    kOffMainGameTime          = 0x68ULL;
constexpr size_t    kOffServerLevel           = 0xD8ULL;
constexpr size_t    kOffClientLevel           = 0x78ULL;
constexpr size_t    kOffGameTimeKind          = 0x28ULL;

constexpr uintptr_t kAddrGameTimeTick         = 0x1403B7230ULL;
constexpr uintptr_t kAddrGameTimeTickEnd      = 0x1403B78B5ULL;
constexpr uintptr_t kAddrGameTimeMode0Wait    = 0x1403B76E2ULL;
constexpr uint8_t   kSigGameTimeMode0Wait[14] = {
    0x4C, 0x8B, 0xC6, 0x0F, 0x28, 0xCE, 0x48,
    0x8B, 0xCE, 0xE8, 0x20, 0xE0, 0xFF, 0xFF,
};

constexpr uintptr_t kAddrDx11PresentScreens    = 0x1405EC9D0ULL;
constexpr uintptr_t kAddrDx11PresentScreensEnd = 0x1405ECFA2ULL;
constexpr uintptr_t kAddrPresentScreensCheck   = 0x1405ECE27ULL;
constexpr uint8_t   kSigPresentScreensCheck[11] = {
    0x45, 0x84, 0xED, 0x0F, 0x84, 0x8B, 0x00, 0x00, 0x00, 0x8B, 0xF5,
};

constexpr uintptr_t kAddrGameRendererRender      = 0x1402A6B70ULL;
constexpr uintptr_t kAddrGameRendererRenderEnd   = 0x1402A72BEULL;
constexpr uintptr_t kAddrGameRendererDrawGateMid = 0x1402A6D54ULL;
constexpr uintptr_t kAddrGameRendererPostModules = 0x1402A6E0EULL;
constexpr uint8_t   kSigGameRendererDrawGate[14] = {
    0x49, 0x83, 0xBE, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x74, 0x0D, 0x49, 0x8B, 0x46, 0x50,
};

// 2c. FileSuperBundleManager::updateConfig cas.cat SHA-1 index sort replacement.
constexpr uintptr_t kAddrUpdateConfig         = 0x1401906B0ULL;
constexpr uintptr_t kAddrUpdateConfigEnd      = 0x140190F2DULL;
constexpr uintptr_t kAddrCasCatSortMid        = 0x14019099BULL;
constexpr uintptr_t kAddrCasCatSortResume     = 0x140190A8EULL;
constexpr uint8_t   kSigCasCatSortMid[12]     = {
    0x4C, 0x3B, 0xE0, 0x0F, 0x84, 0xEA, 0x00, 0x00, 0x00, 0x41, 0x8B, 0xDD,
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

// 3b. UiLoadingScreen LoadingScreenHost bundle cache
constexpr uintptr_t kAddrUiLoadingUpdate            = 0x1407B2330ULL;
constexpr uintptr_t kAddrUiLoadingUpdateEnd         = 0x1407B2356ULL;
constexpr uintptr_t kAddrUiLoadingUnmountMid        = 0x1407B24BBULL;
constexpr uintptr_t kAddrUiLoadingUpdateEpilogue    = 0x1407B2509ULL;
constexpr uintptr_t kAddrUiLoadingFlushUnmount      = 0x1407AD0F0ULL;
constexpr uintptr_t kAddrUiLoadingFlushUnmountEnd   = 0x1407AD16DULL;
constexpr uintptr_t kAddrClientUnloadLevel          = 0x1402811A0ULL;
constexpr uintptr_t kAddrClientUnloadLevelEnd       = 0x140281369ULL;
constexpr uintptr_t kAddrUnmountCompartmentAsync    = 0x140178A70ULL;
constexpr uintptr_t kAddrUnmountCompartmentAsyncEnd = 0x140178A95ULL;

constexpr size_t    kOffUiLoadingBundleName         = 0x98ULL;
constexpr size_t    kOffUiLoadingFadeTimer          = 0xC8ULL;
constexpr size_t    kOffUiLoadingBackgroundReady    = 0x118ULL;
constexpr size_t    kOffUiLoadingPendingOp          = 0x1E4ULL;
constexpr size_t    kOffUiLoadingCompartmentId      = 0x1E8ULL;
constexpr uint16_t  kUiLoadingCompartmentId         = 2U;

// 4. SettingsManager (*0x141CACD28, getContainer = 0x14016FAC0) & streaming settings containers:
//    - TextureStreamingSettings (ClassInfo 0x141F8A000, vft 0x1414D6270, cached @ *0x141D03678):
//      MaxPendingLoadCount (+0x44, Uint32, stock 4 = 120 tex/s @ vanilla 30 FPS [4.2-6.7s pure
//      frame-cap wait for 500-800 textures] -> 64 = 1,920 tex/s @ 30 FPS [0.26-0.42s];
//      fixed_vector<void*, 8192> @ +0x88080)
//      MaxPendingUnloadCount (+0x48, Uint32, stock 4 -> 64; fixed_vector<void*, 8192> @ +0x980A0)
//    - MeshStreamingSettings (ClassInfo 0x141F8D4F0, vft 0x1414E1C20, cached @ *0x141D03670):
//      MaxPendingLoadCount (+0x3C, Uint32, stock 4 = 120 meshes/s @ 30 FPS -> 16 = 480 meshes/s @
//      30 FPS; MUST NOT exceed 16 due to inline fixed_vector<uint16_t, 16> [0x20 bytes] @
//      MeshStreamingManager+0xB4168)
constexpr uintptr_t kSettingsManagerSingleton     = ru::frostbite::kGlobalSettingsManager;
constexpr uintptr_t kAddrSettingsGetContainer     = ru::frostbite::kAddrSettingsGetContainer;
constexpr uintptr_t kGlobalTextureStreamingSetPtr = 0x141D03678ULL;
constexpr uintptr_t kGlobalMeshStreamingSetPtr    = 0x141D03670ULL;

constexpr uintptr_t kClassInfoTextureStreamSet    = 0x141F8A000ULL;
constexpr uintptr_t kClassInfoMeshStreamSet       = 0x141F8D4F0ULL;
constexpr uintptr_t kClassInfoTerrainStreamSet    = 0x141F90E30ULL;

constexpr uintptr_t kVtableTextureStreamSet       = 0x1414D6270ULL;
constexpr uintptr_t kVtableMeshStreamSet          = 0x1414E1C20ULL;
constexpr uintptr_t kVtableTerrainStreamSet       = 0x1414ECFD8ULL;

constexpr size_t kOffTexMaxPendingLoad            = 0x44ULL;
constexpr size_t kOffTexMaxPendingUnload          = 0x48ULL;
constexpr size_t kOffTexOnlyWantedInPool          = 0x61ULL;
constexpr size_t kOffMeshMaxPendingLoad           = 0x3CULL;
constexpr size_t kOffTerrainDataLoadJobCount      = 0x10ULL;
constexpr size_t kOffTerrainActiveFreeLoadJobs    = 0x14ULL;

constexpr uint32_t kDefaultVanillaPendingLoads    = 4U;
constexpr uint32_t kDrivingTexturePendingLoads    = 32U;
constexpr uint32_t kTargetTexturePendingLoads     = 64U;
constexpr uint32_t kMaxSafeTexturePendingLoads    = 256U; // <= 3.1% of 8,192-slot fixed_vector
constexpr uint32_t kDrivingMeshPendingLoads       = 16U;
constexpr uint32_t kTargetMeshPendingLoads        = 16U;
constexpr uint32_t kMaxSafeMeshPendingLoads       = 16U;  // Exact capacity of 16-uint16_t fixed_vector.
constexpr uint32_t kDrivingTerrainActiveLoadJobs  = 16U;
constexpr uint32_t kTargetTerrainActiveLoadJobs   = 64U;

// Expected unpacked byte signatures
constexpr uint8_t kSigCasBundleTurboLoop[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x30, 0x0F, 0x29, 0x74, 0x24, 0x20, 0x48,
};
constexpr uint8_t kSigCasBundleUpdate[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x57, 0x48, 0x81, 0xEC, 0x90, 0x00,
};
constexpr uint8_t kSigCasPumpEpilogue[16] = {
    0x40, 0x55, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x78,
    0xFF, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x88, 0x01,
};
constexpr uint8_t kSigCasReleaseDecompBufs[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigCasDrainDeferred[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41,
};
constexpr uint8_t kSigCasRetireDirectWatermark[11] = {
    0x66, 0x89, 0x84, 0x4F, 0x70, 0x01, 0x00, 0x00,
    0x48, 0x8B, 0xCB,
};
constexpr uint8_t kSigFbThreadCtor[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
};
constexpr uint8_t kSigFbThreadDtor[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigShutdownResourceManager[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8D, 0x0D, 0xF5,
    0x40, 0xB4, 0x01, 0xE8, 0x50, 0xE8, 0xFF, 0xFF,
};
constexpr uint8_t kSigJobHandleIsValid[12] = {
    0x33, 0xC0, 0x48, 0x39, 0x41, 0x08, 0x0F, 0x95, 0xC0, 0xC3, 0xCC, 0xCC,
};
constexpr uint8_t kSigJobHandleIsDone[16] = {
    0x48, 0x8B, 0xD1, 0x48, 0x8B, 0x49, 0x08, 0x48,
    0x85, 0xC9, 0x75, 0x03, 0xB0, 0x01, 0xC3, 0x48,
};
constexpr uint8_t kSigJobManagerWaitForJob[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0xE8, 0x22, 0xE3, 0x5D, 0x00, 0x84, 0xC0,
};
constexpr uint8_t kSigAreAllQueuesIdle[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0x1D, 0xA3, 0x42, 0xB6, 0x01, 0x84, 0xC9, 0x74,
};
constexpr uint8_t kSigEnqueueChunkReadOp[16] = {
    0x4C, 0x89, 0x4C, 0x24, 0x20, 0x53, 0x56, 0x41,
    0x55, 0x48, 0x83, 0xEC, 0x30, 0x49, 0x8B, 0xD8,
};
constexpr uint8_t kSigEndChunkRead[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x8B, 0xC1, 0x25, 0x00,
    0x00, 0x00, 0xFF, 0x3D, 0x00, 0x00, 0x00, 0x04,
};
constexpr uint8_t kSigMountBundlesAsync[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B,
    0xD9, 0xF0, 0xFF, 0x05, 0x40, 0x43, 0xB4, 0x01,
};
constexpr uint8_t kSigAcknowledgeEvent[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigPacketSocketUpdate[16] = {
    0x40, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B,
    0xF1, 0x48, 0x8B, 0x89, 0x90, 0x00, 0x00, 0x00,
};
constexpr uint8_t kSigStartTimeSync[16] = {
    0x33, 0xC0, 0xF2, 0x0F, 0x11, 0x89, 0xA0, 0x0D,
    0x00, 0x00, 0xF2, 0x0F, 0x11, 0x91, 0x80, 0x0D,
};
constexpr uint8_t kSigUpdateClockSkewMedian[16] = {
    0x48, 0x8B, 0xC4, 0x53, 0x56, 0x48, 0x81, 0xEC,
    0x68, 0x01, 0x00, 0x00, 0x0F, 0x29, 0x78, 0xC8,
};
constexpr uint8_t kSigMainWaitForServerJob[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x81, 0xC1,
};
constexpr uint8_t kSigGameContextSetThread[12] = {
    0x8B, 0x15, 0x1E, 0x6A, 0xBA, 0x01, 0x65, 0x48,
    0x8B, 0x04, 0x25, 0x58,
};
constexpr uint8_t kSigEnginePeerUpdate[16] = {
    0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x30, 0x48, 0x8B, 0x81, 0x28, 0x3A, 0x00,
};
constexpr uint8_t kSigEnginePeerRecv[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x83, 0xC1,
};
constexpr uint8_t kSigEnginePeerSendPulse[16] = {
    0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x60,
    0x83, 0xB9, 0x38, 0x3A, 0x00, 0x00, 0x01, 0x48,
};
constexpr uint8_t kSigUiLoadingUpdate[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x41,
    0x10, 0x0F, 0x29, 0x74, 0x24, 0x30, 0x48, 0x8B,
};
constexpr uint8_t kSigUiLoadingUnmountMid[16] = {
    0x0F, 0xB7, 0x93, 0xE8, 0x01, 0x00, 0x00, 0x48,
    0x8D, 0x4C, 0x24, 0x60, 0x45, 0x33, 0xC0, 0xE8,
};
constexpr uint8_t kSigUiLoadingFlushUnmount[16] = {
    0x48, 0x83, 0xEC, 0x28, 0xBA, 0x02, 0x00, 0x00,
    0x00, 0x48, 0x8D, 0x4C, 0x24, 0x30, 0x44, 0x8D,
};
constexpr uint8_t kSigClientUnloadLevel[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigUnmountCompartmentAsync[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x45, 0x8B,
    0xC8, 0x44, 0x0F, 0xB7, 0xC2, 0x48, 0x8B, 0x15,
};
constexpr uint8_t kSigAsyncIoWaitCheckMid[16] = {
    0xE8, 0x2B, 0xF2, 0x08, 0x00, 0x48, 0x8D, 0x4B,
    0x40, 0x48, 0x83, 0xC0, 0x1E, 0x4C, 0x8D, 0x44,
};
constexpr uint8_t kSigAsyncIoCloseUnlockMid[9] = {
    0x48, 0x8D, 0x4B, 0x10, 0xE8, 0x92, 0x05, 0x09, 0x00,
};
constexpr uint8_t kSigAsyncIoServiceChannel[16] = {
    0x40, 0x53, 0x55, 0x56, 0x41, 0x55, 0x41, 0x56,
    0x48, 0x83, 0xEC, 0x40, 0x45, 0x8B, 0xE9, 0x48,
};
constexpr uint8_t kSigServerSubLevelStep[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57,
    0x41, 0x54, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60,
};
constexpr uint8_t kSigRequestSubLevel[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55,
    0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
};
constexpr uint8_t kSigEaConditionSignal[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C,
    0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F,
};
constexpr uint8_t kSigGetUiSystemRef[8] = {
    0x48, 0x8B, 0x05, 0x69, 0x62, 0x9B, 0x01, 0xC3,
};
constexpr uint8_t kSigStreamingGateCheckRef[8] = {
    0x48, 0x83, 0x3D, 0xCE, 0xBE, 0x9C, 0x01, 0x00,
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
struct FbThreadDelegate {
    void* ctx;
    void(__fastcall* fn)(void*);
};

using FnCasStateHandler      = int32_t(__fastcall*)(void* mgr, int32_t shardIdx, uint32_t flags);
using FnCasPumpEpilogue      = void(__fastcall*)(void* shard);
using FnCasReleaseDecompBufs = void(__fastcall*)(void* ioBatchBase, void* ioBatchBase2);
using FnCasDrainDeferred     = void(__fastcall*)(void* shard, void* deferredQueue);
using FnFbThreadCtor         = void*(__fastcall*)(void* storage0x98, const char* name, uint32_t stackSize, const FbThreadDelegate* delegate, uint8_t startSuspended);
using FnFbThreadDtor         = void(__fastcall*)(void* threadObj);
using FnJobHandleQuery       = uint8_t(__fastcall*)(void* jobHandle);
using FnJobManagerWait      = void(__fastcall*)(void* jobHandle);
using FnEaConditionSignal   = uint64_t(__fastcall*)(void* cond, uint64_t broadcast);
using FnRequestSubLevel     = void*(__fastcall*)(void* subLevelMgr, uintptr_t* outEntry, const void* query);
using FnGameContextSetThread = void*(__fastcall*)(void* ctx);
using FnEnginePeerUpdate    = void(__fastcall*)(void* peer, float dt);
using FnEnginePeerRecv      = void(__fastcall*)(void* peer);
using FnEnginePeerSendPulse = void(__fastcall*)(void* peer);
using FnUnmountCompAsync    = uint32_t*(__fastcall*)(uint32_t* outOp, uint16_t compId, uint32_t flags);

struct alignas(8) SubLevelRequestQuery {
    uint64_t assetPath;
    uint64_t zero08;
    uint16_t compParam;
    uint16_t invalidComp;
    uint32_t zero14;
    uint16_t flags18;
    uint8_t  zero1A;
    uint8_t  pad1B;
    uint32_t extra20;
    uint32_t extra24;
    uint32_t extra28;
    uint64_t zero28;
};
static_assert(sizeof(SubLevelRequestQuery) == 0x30);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookInline> g_casBundleTurboLoopHook{};
ru::NoDestruct<SafetyHookInline> g_casBundleUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_areAllQueuesIdleHook{};
ru::NoDestruct<SafetyHookInline> g_enqueueChunkReadOpHook{};
ru::NoDestruct<SafetyHookInline> g_endChunkReadHook{};
ru::NoDestruct<SafetyHookInline> g_mountBundlesAsyncHook{};
ru::NoDestruct<SafetyHookInline> g_acknowledgeEventHook{};
ru::NoDestruct<SafetyHookInline> g_shutdownResourceMgrHook{};
ru::NoDestruct<SafetyHookMid>    g_casRetireDirectWatermarkHook{};
ru::NoDestruct<SafetyHookInline> g_packetSocketUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_startTimeSyncHook{};
ru::NoDestruct<SafetyHookInline> g_updateClockSkewHook{};
ru::NoDestruct<SafetyHookInline> g_mainWaitForServerJobHook{};
ru::NoDestruct<SafetyHookMid>    g_asyncIoWaitCheckHook{};
ru::NoDestruct<SafetyHookMid>    g_asyncIoCloseWakeHook{};
ru::NoDestruct<SafetyHookInline> g_asyncIoServiceChannelHook{};
ru::NoDestruct<SafetyHookInline> g_serverSubLevelStepHook{};
ru::NoDestruct<SafetyHookMid>    g_serverSyncDeadlineHook{};
ru::NoDestruct<SafetyHookInline> g_threadSleepHook{};
ru::NoDestruct<SafetyHookMid>    g_gameTimeMode0WaitHook{};
ru::NoDestruct<SafetyHookMid>    g_gameRendererDrawGateHook{};
ru::NoDestruct<SafetyHookMid>    g_presentScreensCheckHook{};
ru::NoDestruct<SafetyHookMid>    g_casCatSortHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingShowHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingHideHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_uiLoadingUnmountMidHook{};
ru::NoDestruct<SafetyHookInline> g_uiLoadingFlushUnmountHook{};
ru::NoDestruct<SafetyHookInline> g_clientUnloadLevelHook{};

std::atomic<bool>     g_fastLoadingEnabled{false};
std::atomic<bool>     g_hooksInstalled{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<bool>     g_turboGlobalsVerified{false};
std::atomic<bool>     g_casAsyncHelpersVerified{false};
std::atomic<bool>     g_requestSubLevelVerified{false};
std::atomic<bool>     g_handshakePumpHelpersVerified{false};
std::atomic<uintptr_t> g_clientPtr{0};
std::atomic<bool>     g_unmountCompAsyncVerified{false};
std::atomic<bool>     g_clientUnloadingLevel{false};
std::atomic<bool>     g_uiLoadingHostCached{false};
std::atomic<uintptr_t> g_uiLoadingHostObj{0};
std::atomic<bool>     g_screenOccludedLoading{true};
std::atomic<bool>     g_shouldUseTurboSlice{true};
std::atomic<bool>     g_allowSparePoolFill{false};
std::atomic<uint16_t> g_verifiedPollSiteMask{0};
std::atomic<int64_t>  g_lastMode0PresentQpc{0};
std::atomic<bool>     g_mode0DrawGateInstalled{false};
std::atomic<bool>     g_mode0SkipPresentThisFrame{false};

std::atomic<uintptr_t> g_casMgrPtr{0};
std::atomic<bool>      g_casAsyncActivated{false};
std::atomic<bool>      g_casWorkerStarted{false};
std::atomic<bool>      g_casWorkerStop{false};
std::atomic<bool>      g_fbThreadDtorVerified{false};
std::atomic<bool>      g_casWorkerActive{false};
std::atomic<bool>      g_casWorkerSleeping{false};
std::atomic<uint64_t>  g_casWorkerHeartbeat{0ULL};
std::atomic<int32_t>   g_casWorkerLastShard{-1};
std::atomic<int32_t>   g_casWorkerLastState{-1};
std::atomic<bool>      g_casWorkerStallLogged{false};
uint64_t               g_casLastHb = 0ULL;
ULONGLONG              g_casLastHbMs = 0ULL;
std::atomic<uint32_t>  g_casDrainWaiters{0};
std::atomic<bool>      g_wakePending{false};
HANDLE                 g_casWakeEvent = nullptr;
HANDLE                 g_casDrainedEvent = nullptr;
HANDLE                 g_casWorkerExitedEvent = nullptr;
std::atomic<uint64_t>  g_asyncIoDoneSeq{0};
alignas(16) uint8_t    g_casWorkerThreadStorage[0x98]{};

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

std::once_flag           g_initSyncOnce;
std::atomic<bool>        g_canCallGetContainer{false};
SRWLOCK                  g_settingsSyncLock = SRWLOCK_INIT;

struct SavedRoutePlannerTickEntry {
    uintptr_t pktSock           = 0ULL;
    float     savedTickInterval = 0.0f;
    bool      overridden        = false;
};
SRWLOCK                    g_routePlannerTickLock = SRWLOCK_INIT;
SavedRoutePlannerTickEntry g_routePlannerTickEntries[8]{};
uint32_t                   g_routePlannerTickNextEvict = 0u;
std::atomic<uint32_t>      g_routePlannerOverriddenCount{0u};
std::atomic<int64_t>     g_nextSettingsSyncQpc{0};
std::atomic<int64_t>     g_qpcFrequency{0};
std::atomic<bool>        g_loggedSettingsBoost{false};
std::atomic<bool>        g_loggedTerrainBoost{false};
std::atomic<int>         g_appliedBurstMode{-1}; // -1=unapplied, bit0=burstMode, bit1=allowSparePoolFill
std::atomic<bool>        g_bothSettingsReady{false};
bool                     g_vanillaTexCaptured  = false;
bool                     g_vanillaMeshCaptured = false;
uint32_t                 g_vanillaTexLoad      = kDefaultVanillaPendingLoads;
uint32_t                 g_vanillaTexUnload    = kDefaultVanillaPendingLoads;
uint32_t                 g_vanillaMeshLoad     = kDefaultVanillaPendingLoads;

struct SyncApplyResult {
    bool     updatedAny    = false;
    bool     terUpdated    = false;
    bool     bothReady     = false;
    uint32_t prevTexLoad   = 0;
    uint32_t newTexLoad    = 0;
    uint32_t prevTexUnload = 0;
    uint32_t newTexUnload  = 0;
    uint32_t prevMeshLoad  = 0;
    uint32_t newMeshLoad   = 0;
    uint32_t prevTerJobs   = 0;
    uint32_t newTerJobs    = 0;
};


// ============================================================================
// Low-Level Pointer & Settings Sync Helpers
// ============================================================================

void EnsureLoadingSyncInitialized() {
    std::call_once(g_initSyncOnce, []() {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            g_qpcFrequency.store(freq.QuadPart, std::memory_order_release);
        }

        if (mem::IsMemoryReadable(kAddrSettingsGetContainer, sizeof(kSigSettingsGetContainer)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrSettingsGetContainer),
                kSigSettingsGetContainer,
                sizeof(kSigSettingsGetContainer)) == 0) {
            g_canCallGetContainer.store(true, std::memory_order_release);
        }
    });
}

uintptr_t QueryValidatedSettingsContainer(const fb::ClassInfo* ci) noexcept {
    if (!ci || !g_canCallGetContainer.load(std::memory_order_acquire)) {
        return 0;
    }
    // Validate SettingsManager and its hash-table header (+0xA8 buckets, +0xB0 bucketCount)
    // BEFORE calling SettingsManager::getContainer (acquires +0x40 CS; SEH unwind skips unlock under /EHs).
    uintptr_t settingsMgr = 0;
    uintptr_t bucketsPtr  = 0;
    uint32_t bucketCount  = 0;
    if (!ru::seh::SafeReadPtr(kSettingsManagerSingleton, settingsMgr) ||
        !ru::seh::IsPlausibleAlignedPtr(settingsMgr, 8u) ||
        !ru::seh::SafeReadPtr(settingsMgr + 0xA8ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(settingsMgr + 0xB0ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return 0;
    }
    const auto getContainer = reinterpret_cast<FnSettingsGetCont>(kAddrSettingsGetContainer);
    return reinterpret_cast<uintptr_t>(getContainer(reinterpret_cast<void*>(settingsMgr), ci));
}

bool ApplyLoadingStreamingSettingsSeh(bool burstMode, bool allowSparePoolFill, SyncApplyResult* outResult) noexcept {
    // 1. Resolve TextureStreamingSettings and MeshStreamingSettings pointers outside SEH
    //    so lock-taking SettingsManager::getContainer never runs inside __try.
    uintptr_t texAddr = 0;
    (void)ru::seh::SafeReadPtr(kGlobalTextureStreamingSetPtr, texAddr);
    if (!ru::seh::IsPlausibleUserPtr(texAddr)) {
        texAddr = QueryValidatedSettingsContainer(
            reinterpret_cast<const fb::ClassInfo*>(kClassInfoTextureStreamSet));
    }

    uintptr_t meshAddr = 0;
    (void)ru::seh::SafeReadPtr(kGlobalMeshStreamingSetPtr, meshAddr);
    if (!ru::seh::IsPlausibleUserPtr(meshAddr)) {
        meshAddr = QueryValidatedSettingsContainer(
            reinterpret_cast<const fb::ClassInfo*>(kClassInfoMeshStreamSet));
    }

    bool texOk  = false;
    bool meshOk = false;

    uintptr_t texVft = 0;
    if (ru::seh::IsPlausibleUserPtr(texAddr) &&
        ru::seh::SafeReadPtr(texAddr, texVft) &&
        texVft == kVtableTextureStreamSet) {
        uint32_t curLoad   = 0;
        uint32_t curUnload = 0;
        if (ru::seh::SafeReadU32(texAddr + kOffTexMaxPendingLoad, curLoad) &&
            ru::seh::SafeReadU32(texAddr + kOffTexMaxPendingUnload, curUnload)) {
            texOk = true;
            if (!g_vanillaTexCaptured) {
                g_vanillaTexLoad     = std::clamp(curLoad, 1U, kMaxSafeTexturePendingLoads);
                g_vanillaTexUnload   = std::clamp(curUnload, 1U, kMaxSafeTexturePendingLoads);
                g_vanillaTexCaptured = true;
            }
            const uint32_t nextLoad = burstMode
                                          ? std::clamp(std::max(g_vanillaTexLoad, kTargetTexturePendingLoads), 4U, kMaxSafeTexturePendingLoads)
                                          : std::clamp(std::max(g_vanillaTexLoad, kDrivingTexturePendingLoads), 4U, kMaxSafeTexturePendingLoads);
            const uint32_t nextUnload = burstMode
                                            ? std::clamp(std::max(g_vanillaTexUnload, kTargetTexturePendingLoads), 4U, kMaxSafeTexturePendingLoads)
                                            : std::clamp(std::max(g_vanillaTexUnload, kDrivingTexturePendingLoads), 4U, kMaxSafeTexturePendingLoads);
            if ((curLoad != nextLoad || curUnload != nextUnload) &&
                ru::seh::WriteFieldSafeNoProtect<uint32_t>(texAddr + kOffTexMaxPendingLoad, nextLoad) &&
                ru::seh::WriteFieldSafeNoProtect<uint32_t>(texAddr + kOffTexMaxPendingUnload, nextUnload)) {
                outResult->prevTexLoad   = curLoad;
                outResult->newTexLoad    = nextLoad;
                outResult->prevTexUnload = curUnload;
                outResult->newTexUnload  = nextUnload;
                outResult->updatedAny    = true;
            }
            uint8_t curOnlyWanted = 1u;
            if (ru::seh::SafeReadU8(texAddr + kOffTexOnlyWantedInPool, curOnlyWanted)) {
                const uint8_t nextOnlyWanted = allowSparePoolFill ? 0u : 1u;
                if (curOnlyWanted != nextOnlyWanted) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(texAddr + kOffTexOnlyWantedInPool, nextOnlyWanted);
                }
            }
        }
    }

    // 2. MeshStreamingSettings::MaxPendingLoadCount (4 -> 16 during loads, strictly clamped <= 16)
    uintptr_t meshVft = 0;
    if (ru::seh::IsPlausibleUserPtr(meshAddr) &&
        ru::seh::SafeReadPtr(meshAddr, meshVft) &&
        meshVft == kVtableMeshStreamSet) {
        uint32_t curMesh = 0;
        if (ru::seh::SafeReadU32(meshAddr + kOffMeshMaxPendingLoad, curMesh)) {
            meshOk = true;
            if (!g_vanillaMeshCaptured) {
                g_vanillaMeshLoad     = std::clamp(curMesh, 1U, kMaxSafeMeshPendingLoads);
                g_vanillaMeshCaptured = true;
            }
            const uint32_t nextMesh = burstMode
                                          ? std::clamp(std::max(g_vanillaMeshLoad, kTargetMeshPendingLoads), 4U, kMaxSafeMeshPendingLoads)
                                          : std::clamp(std::max(g_vanillaMeshLoad, kDrivingMeshPendingLoads), 4U, kMaxSafeMeshPendingLoads);
            if (curMesh != nextMesh &&
                ru::seh::WriteFieldSafeNoProtect<uint32_t>(meshAddr + kOffMeshMaxPendingLoad, nextMesh)) {
                outResult->prevMeshLoad = curMesh;
                outResult->newMeshLoad  = nextMesh;
                outResult->updatedAny   = true;
            }
        }
    }

    // 3. TerrainStreamingSettings::ActiveFreeStreamingDataLoadJobCount (8 -> 64 during loads)
    uintptr_t terAddr = QueryValidatedSettingsContainer(
        reinterpret_cast<const fb::ClassInfo*>(kClassInfoTerrainStreamSet));
    bool terOk = false;
    uintptr_t terVft = 0;
    if (ru::seh::IsPlausibleUserPtr(terAddr) &&
        ru::seh::SafeReadPtr(terAddr, terVft) &&
        terVft == kVtableTerrainStreamSet) {
        uint32_t dataLoadJobCount = 0;
        uint32_t curActiveJobs    = 0;
        if (ru::seh::SafeReadU32(terAddr + kOffTerrainDataLoadJobCount, dataLoadJobCount) &&
            ru::seh::SafeReadU32(terAddr + kOffTerrainActiveFreeLoadJobs, curActiveJobs)) {
            terOk = true;
            const uint32_t maxJobs = std::clamp(dataLoadJobCount, 8U, 128U);
            const uint32_t nextActiveJobs = burstMode
                ? std::min(maxJobs, kTargetTerrainActiveLoadJobs)
                : std::min(maxJobs, kDrivingTerrainActiveLoadJobs);
            if (curActiveJobs != nextActiveJobs &&
                ru::seh::WriteFieldSafeNoProtect<uint32_t>(terAddr + kOffTerrainActiveFreeLoadJobs, nextActiveJobs)) {
                outResult->prevTerJobs = curActiveJobs;
                outResult->newTerJobs  = nextActiveJobs;
                outResult->terUpdated  = true;
            }
        }
    }

    outResult->bothReady = texOk && meshOk && terOk;
    return true;
}

void SyncLoadingSettings(bool burstMode, bool allowSparePoolFill) {
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }

    const int desiredMode = (burstMode ? 1 : 0) | (allowSparePoolFill ? 2 : 0);
    const int appliedMode = g_appliedBurstMode.load(std::memory_order_acquire);
    const bool ready      = g_bothSettingsReady.load(std::memory_order_acquire);
    if (appliedMode == desiredMode && ready) {
        return;
    }

    EnsureLoadingSyncInitialized();

    // Throttle retries during early boot before containers exist; apply mode transitions immediately.
    if (appliedMode == desiredMode && !ready) {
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
    }

    if (!TryAcquireSRWLockExclusive(&g_settingsSyncLock)) {
        return;
    }
    SyncApplyResult res{};
    const bool ok = ApplyLoadingStreamingSettingsSeh(burstMode, allowSparePoolFill, &res);
    if (ok) {
        g_bothSettingsReady.store(res.bothReady, std::memory_order_release);
        if (res.bothReady) {
            g_appliedBurstMode.store(desiredMode, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&g_settingsSyncLock);

    if (ok && burstMode && res.updatedAny && (res.newTexLoad != 0u || res.newMeshLoad != 0u) &&
        !g_loggedSettingsBoost.exchange(true, std::memory_order_relaxed)) {
        log::Info(
            "LoadingFix: Applied streaming settings "
            "(TexPendingLoad=%u->%u [drive=%u], TexPendingUnload=%u->%u [drive=%u], MeshPendingLoad=%u->%u [drive=%u, cap 16]).",
            res.prevTexLoad,
            res.newTexLoad,
            kDrivingTexturePendingLoads,
            res.prevTexUnload,
            res.newTexUnload,
            kDrivingTexturePendingLoads,
            res.prevMeshLoad,
            res.newMeshLoad,
            kDrivingMeshPendingLoads);
    }
    if (ok && res.terUpdated && !g_loggedTerrainBoost.exchange(true, std::memory_order_relaxed)) {
        log::Info(
            "LoadingFix: Applied TerrainStreamingSettings (ActiveFreeStreamingDataLoadJobCount=%u->%u [drive=%u]).",
            res.prevTerJobs,
            res.newTerJobs,
            kDrivingTerrainActiveLoadJobs);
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

bool IsClientInGameState() noexcept {
    const uintptr_t clientAddr = g_clientPtr.load(std::memory_order_acquire);
    if (!ru::seh::IsPlausibleUserPtr(clientAddr)) {
        return false;
    }
    uint32_t clientState = 0u;
    if (!ru::seh::SafeReadU32(clientAddr + kOffClientState, clientState)) {
        return false;
    }
    // ClientState 11 is InGame (Garage and open world).
    return clientState == 11u;
}

bool EvaluateLoadingModeSeh(
    bool* outScreenOccludedLoading,
    bool* outBundleStreamBusy,
    bool* outAllowSparePoolFill,
    bool* outOpaqueOverlay) noexcept {
    __try {
        bool uiLoadingReady  = false;
        bool uiLoadingActive = false;
        bool uiOverlayOpaque = false;
        const uintptr_t uiSys = *reinterpret_cast<const uintptr_t*>(kGlobalUiSystemPtr);
        if (ru::seh::IsPlausibleUserPtr(uiSys)) {
            const uintptr_t uiLoad = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysLoadingScreen);
            if (ru::seh::IsPlausibleUserPtr(uiLoad)) {
                uiLoadingReady = true;
                const uint32_t state     = *reinterpret_cast<const uint32_t*>(uiLoad + kOffUiLoadingState);
                const uint8_t  wantShown = *reinterpret_cast<const uint8_t*>(uiLoad + kOffUiLoadingWantShown);
                const uint8_t  bgReady   = *reinterpret_cast<const uint8_t*>(uiLoad + kOffUiLoadingBackgroundReady);
                const float    fadeTimer = *reinterpret_cast<const float*>(uiLoad + kOffUiLoadingFadeTimer);
                // States 2..5 cover mounting %s_UiLoadingSp, creating Scaleform, showing, and shown;
                // excludes 1 (idle), 6 (hiding), and 7 (unmounting).
                uiLoadingActive = (wantShown != 0U) || (state >= 2U && state <= 5U);
                uiOverlayOpaque = (state == 5U) ||
                                  (state == 4U && bgReady != 0U && std::isfinite(fadeTimer) && fadeTimer <= 0.0f);
            }
        }

        bool streamingGateActive = false;
        const uintptr_t gatePtr = *reinterpret_cast<const uintptr_t*>(kGlobalStreamingGatePtr);
        if (ru::seh::IsPlausibleUserPtr(gatePtr)) {
            const uintptr_t gateBeg = *reinterpret_cast<const uintptr_t*>(gatePtr + kOffStreamingGateBegin);
            const uintptr_t gateEnd = *reinterpret_cast<const uintptr_t*>(gatePtr + kOffStreamingGateEnd);
            const uintptr_t span = (gateEnd > gateBeg) ? (gateEnd - gateBeg) : 0ULL;
            streamingGateActive = (span > 0ULL) &&
                                  ((span & 7ULL) == 0ULL) &&
                                  (span <= kMaxStreamingGateEntries * sizeof(uintptr_t));
        }
        const bool clientInGame = IsClientInGameState();
        const bool gateFadeOpaque = streamingGateActive && ru::state::IsScreenFadeActiveCached();
        const bool screenOccluded =
            (!clientInGame) ||
            uiLoadingActive ||
            gateFadeOpaque;

        bool shard0Busy = false;
        uintptr_t casMgr = g_casMgrPtr.load(std::memory_order_acquire);
        if (!ru::seh::IsPlausibleUserPtr(casMgr)) {
            casMgr = *reinterpret_cast<const uintptr_t*>(kGlobalCasBundleReadMgr);
        }
        if (ru::seh::IsPlausibleUserPtr(casMgr)) {
            const int32_t s0Queued = *reinterpret_cast<const int32_t*>(casMgr + kOffCasShard0QueueCount);
            const int32_t s0State  = *reinterpret_cast<const int32_t*>(casMgr + kOffCasShard0State);
            shard0Busy = (s0Queued > 0 || s0State != 0);
        }

        *outScreenOccludedLoading = screenOccluded;
        *outBundleStreamBusy      = screenOccluded || shard0Busy || streamingGateActive;
        *outAllowSparePoolFill    = (uiLoadingReady && !screenOccluded);
        *outOpaqueOverlay         = uiOverlayOpaque || gateFadeOpaque;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outScreenOccludedLoading = false;
        *outBundleStreamBusy      = false;
        *outAllowSparePoolFill    = false;
        *outOpaqueOverlay         = false;
        return false;
    }
}

bool RefreshTurboSliceDecision() noexcept {
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !g_turboGlobalsVerified.load(std::memory_order_acquire)) {
        g_screenOccludedLoading.store(false, std::memory_order_release);
        g_shouldUseTurboSlice.store(false, std::memory_order_release);
        g_allowSparePoolFill.store(false, std::memory_order_release);
        ru::state::SetLoadingBurstWindowActive(false);
        ru::state::SetOpaqueLoadingOverlayActive(false);
        return false;
    }
    bool screenOccluded = false;
    bool bundleBusy = false;
    bool allowSparePoolFill = false;
    bool opaqueOverlay = false;
    EvaluateLoadingModeSeh(&screenOccluded, &bundleBusy, &allowSparePoolFill, &opaqueOverlay);
    g_screenOccludedLoading.store(screenOccluded, std::memory_order_release);
    g_shouldUseTurboSlice.store(bundleBusy, std::memory_order_release);
    g_allowSparePoolFill.store(allowSparePoolFill, std::memory_order_release);
    ru::state::SetLoadingBurstWindowActive(screenOccluded);
    ru::state::SetOpaqueLoadingOverlayActive(opaqueOverlay);
    return screenOccluded;
}

// ============================================================================
// Permanent Sync / Async I/O Helpers
// ============================================================================

void OnServerSyncDeadlineMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }
    uintptr_t serverCtx = 0ULL;
    uintptr_t serverPeer = 0ULL;
    uintptr_t connsBegin = 0ULL;
    uintptr_t connsEnd = 0ULL;
    if (!ru::seh::SafeReadPtr(kGlobalServerGameContext, serverCtx) || !ru::seh::IsPlausibleUserPtr(serverCtx) ||
        !ru::seh::SafeReadPtr(serverCtx + kOffServerCtxPeer, serverPeer) || !ru::seh::IsPlausibleUserPtr(serverPeer) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsBegin, connsBegin) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsEnd, connsEnd) ||
        connsEnd < connsBegin || ((connsEnd - connsBegin) & 7ULL) != 0ULL) {
        return;
    }
    const uint64_t connCount = (connsEnd - connsBegin) >> 3ULL;
    // Preserve the stock 5.0 s sync countdown whenever remote multiplayer peers are connected.
    if (connCount > 1ULL) {
        return;
    }
    const double origDeadline = ctx.xmm0.f64[0];
    if (!std::isfinite(origDeadline)) {
        return;
    }
    ctx.xmm0.f64[0] = origDeadline - 4.95;
}

void __fastcall Hooked_AsyncIoServiceChannel(void* self, void* channel, uint64_t chunkLimit, uint64_t bankIdx) {
    ScopedLoadingHookCall activeGuard;
    if (*g_asyncIoServiceChannelHook) {
        g_asyncIoServiceChannelHook->call<void>(self, channel, chunkLimit, bankIdx);
    }
    g_asyncIoDoneSeq.fetch_add(1ULL, std::memory_order_release);
    if (g_casWakeEvent != nullptr && g_casWorkerSleeping.load(std::memory_order_acquire)) {
        SetEvent(g_casWakeEvent);
    }
}

constexpr bool IsCasLatchWaitState(int32_t state) noexcept {
    // States waiting on external main/render-thread compartment-listener latches or teardown.
    return state == 1 || state == 2 || state == 4 || state == 15 || state == 18 || state == 23;
}

void OnCasRetireDirectWatermarkMid(SafetyHookContext& ctx) noexcept {
    ScopedLoadingHookCall activeGuard;
    const uintptr_t shardAddr = ctx.rdi;
    const uint64_t  queueIdx  = ctx.rcx;
    if (!ru::seh::IsPlausibleUserPtr(shardAddr) || queueIdx >= 2ULL) {
        return;
    }
    // The direct synchronous path updates +0x170[q] without mirroring +0x16C[q];
    // keep both matched under the caller's shard lock so drainDeferred never rolls +0x170 back.
    *reinterpret_cast<uint16_t*>(shardAddr + kOffCasShardDeferredSeqA + queueIdx * sizeof(uint16_t)) =
        static_cast<uint16_t>(ctx.rax & 0xFFFFULL);
}

void FlushCasShardDirect(uintptr_t shardAddr) noexcept {
    // Match ResourceQueueShard::pumpEpilogue (0x140181904): while RetroBuffer owns shard 0
    // (state == 2), skip both pumpEpilogue and releaseDecompressBuffers and only drain deferred.
    const bool retroActive =
        (*reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardIndex) == 0) &&
        (*reinterpret_cast<const volatile int32_t*>(kGlobalRetroBufferState) == 2);
    if (!retroActive) {
        // Only fall back to pumpEpilogue when an async decompress job is still active.
        if (*reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardDecompActive) == 1) {
            reinterpret_cast<FnCasPumpEpilogue>(kAddrCasPumpEpilogue)(reinterpret_cast<void*>(shardAddr));
            return;
        }

        const uint32_t b0 = *reinterpret_cast<const uint32_t*>(shardAddr + kOffCasShardIoBatch0Count);
        const uint32_t b1 = *reinterpret_cast<const uint32_t*>(shardAddr + kOffCasShardIoBatch1Count);
        if ((b0 | b1) != 0u) {
            reinterpret_cast<FnCasReleaseDecompBufs>(kAddrCasReleaseDecompBufs)(
                reinterpret_cast<void*>(shardAddr + kOffCasShardIoBatchBase),
                reinterpret_cast<void*>(shardAddr + kOffCasShardIoBatchBase));
        }
    }

    const uint32_t defCnt = *reinterpret_cast<const uint32_t*>(shardAddr + kOffCasShardCompletedCount);
    if (defCnt != 0u) {
        reinterpret_cast<FnCasDrainDeferred>(kAddrCasDrainDeferred)(
            reinterpret_cast<void*>(shardAddr),
            reinterpret_cast<void*>(shardAddr + kOffCasShardDeferredBase));
    }
}

void WakeCasPump(uintptr_t mgrAddr) noexcept {
    if (g_casWorkerStop.load(std::memory_order_acquire) ||
        !g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !g_casAsyncActivated.load(std::memory_order_acquire) ||
        !ru::seh::IsPlausibleUserPtr(mgrAddr)) {
        return;
    }
    int32_t asyncGate = 0;
    if (!ru::seh::SafeReadI32(mgrAddr + kOffCasAsyncModeGate, asyncGate) || asyncGate == 0) {
        return;
    }
    g_wakePending.store(true, std::memory_order_seq_cst);
    if (g_casWakeEvent != nullptr && g_casDrainWaiters.load(std::memory_order_seq_cst) == 0u) {
        SetEvent(g_casWakeEvent);
    }
}

void __fastcall CasWorkerThreadMain(void*) {
    struct WorkerExitGuard {
        ~WorkerExitGuard() noexcept {
            g_casWorkerActive.store(false, std::memory_order_seq_cst);
            g_casWorkerSleeping.store(false, std::memory_order_seq_cst);
            if (g_casDrainedEvent != nullptr) {
                SetEvent(g_casDrainedEvent);
            }
            if (g_casWorkerExitedEvent != nullptr) {
                SetEvent(g_casWorkerExitedEvent);
            }
        }
    } exitGuard;

    const auto* stateTable = reinterpret_cast<const FnCasStateHandler*>(kAddrCasStateTable);
    const auto jobIsValid  = reinterpret_cast<FnJobHandleQuery>(kAddrJobHandleIsValid);
    const auto jobIsDone   = reinterpret_cast<FnJobHandleQuery>(kAddrJobHandleIsDone);
    const auto jobWait     = reinterpret_cast<FnJobManagerWait>(kAddrJobManagerWaitForJob);

    int curPriority = INT_MIN;

    while (!g_casWorkerStop.load(std::memory_order_acquire)) {
        while (!g_casWorkerStop.load(std::memory_order_acquire) &&
               g_casDrainWaiters.load(std::memory_order_seq_cst) != 0u) {
            g_casWorkerActive.store(false, std::memory_order_seq_cst);
            if (g_casDrainedEvent != nullptr) {
                SetEvent(g_casDrainedEvent);
            }
            g_casWorkerSleeping.store(true, std::memory_order_seq_cst);
            if (!g_casWorkerStop.load(std::memory_order_acquire) &&
                g_casDrainWaiters.load(std::memory_order_seq_cst) != 0u &&
                g_casWakeEvent != nullptr) {
                WaitForSingleObject(g_casWakeEvent, 5u);
            }
            g_casWorkerSleeping.store(false, std::memory_order_seq_cst);
        }

        if (g_casWorkerStop.load(std::memory_order_acquire)) {
            break;
        }

        const uintptr_t mgrAddr = g_casMgrPtr.load(std::memory_order_acquire);
        uintptr_t globalMgr = 0ULL;
        int32_t asyncGate = 0;
        if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
            !ru::seh::IsPlausibleUserPtr(mgrAddr) ||
            !ru::seh::SafeReadPtr(kGlobalCasBundleReadMgr, globalMgr) ||
            globalMgr != mgrAddr ||
            !ru::seh::SafeReadI32(mgrAddr + kOffCasAsyncModeGate, asyncGate) ||
            asyncGate == 0) {
            g_casWorkerSleeping.store(true, std::memory_order_seq_cst);
            if (!g_casWorkerStop.load(std::memory_order_acquire)) {
                if (g_casWakeEvent != nullptr) {
                    WaitForSingleObject(g_casWakeEvent, 5u);
                } else {
                    Sleep(5u);
                }
            }
            g_casWorkerSleeping.store(false, std::memory_order_seq_cst);
            continue;
        }

        g_casWorkerActive.store(true, std::memory_order_seq_cst);
        g_casWorkerHeartbeat.fetch_add(1ULL, std::memory_order_release);
        if (g_casWorkerStop.load(std::memory_order_acquire)) {
            break;
        }
        if (g_casDrainWaiters.load(std::memory_order_seq_cst) != 0u) {
            g_casWorkerActive.store(false, std::memory_order_seq_cst);
            if (g_casDrainedEvent != nullptr) {
                SetEvent(g_casDrainedEvent);
            }
            continue;
        }

        uint32_t ioWaitSpins = 0u;
        while (!g_casWorkerStop.load(std::memory_order_acquire) &&
               g_casDrainWaiters.load(std::memory_order_acquire) == 0u) {
            uintptr_t curGlobalMgr = 0ULL;
            if (!ru::seh::SafeReadPtr(kGlobalCasBundleReadMgr, curGlobalMgr) ||
                curGlobalMgr != mgrAddr ||
                g_casMgrPtr.load(std::memory_order_acquire) != mgrAddr) {
                break;
            }

            const int desiredPriority = g_screenOccludedLoading.load(std::memory_order_acquire)
                ? THREAD_PRIORITY_NORMAL
                : THREAD_PRIORITY_BELOW_NORMAL;
            if (desiredPriority != curPriority) {
                SetThreadPriority(GetCurrentThread(), desiredPriority);
                curPriority = desiredPriority;
            }

            const uint64_t ioSeqBefore = g_asyncIoDoneSeq.load(std::memory_order_acquire);
            g_wakePending.store(false, std::memory_order_seq_cst);
            bool madeProgress = false;
            bool anyIoWait    = false;
            bool anyLatchWait = false;

            const uint32_t baseFlags = *reinterpret_cast<const uint32_t*>(mgrAddr + kOffCasBaseFlags);
            const uint32_t flags     = baseFlags | kCasFlagSyncDecompress;

            // Pump Shard 0 (bundles) before Shard 1 (textures/meshes/terrain).
            for (int32_t shardIdx = 0; shardIdx < 2; ++shardIdx) {
                if (g_casWorkerStop.load(std::memory_order_acquire) ||
                    g_casDrainWaiters.load(std::memory_order_acquire) != 0u) {
                    break;
                }

                const uintptr_t shardAddr = mgrAddr + kOffCasShard0Base + static_cast<size_t>(shardIdx) * kCasShardStride;
                void* const jobHandle = reinterpret_cast<void*>(shardAddr + kOffCasShardJobHandle);
                if (jobIsValid(jobHandle) != 0u) {
                    if (jobIsDone(jobHandle) == 0u) {
                        jobWait(jobHandle);
                    }
                    // Preserve EA::Jobs::JobHandle's vtable at +0x00; clear only instance/tag bytes.
                    std::memset(static_cast<uint8_t*>(jobHandle) + 8u, 0, 16u);
                    *reinterpret_cast<uint64_t*>(shardAddr + kOffCasShardDecompActive) = 0ULL;
                    auto* flagPtr = *reinterpret_cast<volatile LONG**>(shardAddr + kOffCasShardDecompFlagPtr);
                    if (flagPtr) {
                        InterlockedExchange(flagPtr, 0L);
                    }
                    *reinterpret_cast<uint64_t*>(shardAddr + kOffCasShardDecompClear830) = 0ULL;
                    void* scratch = *reinterpret_cast<void**>(shardAddr + kOffCasShardDecompScratch);
                    if (scratch) {
                        std::memset(scratch, 0, 0x8000u);
                    }
                }

                bool shardActive = false;
                bool shardProgressed = false;
                bool shardFlushed = false;
                const int32_t initialState = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardState);
                const int32_t queuedCount  = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardQueuedCount);
                if (initialState != 0 || queuedCount > 0) {
                    shardActive = true;
                }

                uint32_t shardSteps = 0u;
                for (;;) {
                    if (g_casWorkerStop.load(std::memory_order_acquire) ||
                        g_casDrainWaiters.load(std::memory_order_acquire) != 0u) {
                        break;
                    }
                    const int32_t stateBefore = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardState);
                    if (stateBefore < 0 || stateBefore >= kCasStateCount) {
                        break;
                    }
                    const int32_t decompBefore = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardDecompActive);
                    const int32_t progBefore   = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardDecompProgress);
                    const FnCasStateHandler fn = stateTable[stateBefore];
                    if (!fn) {
                        break;
                    }
                    g_casWorkerLastShard.store(shardIdx, std::memory_order_relaxed);
                    g_casWorkerLastState.store(stateBefore, std::memory_order_relaxed);
                    const ULONGLONG stepStartMs = GetTickCount64();
                    const int32_t ret = fn(reinterpret_cast<void*>(mgrAddr), shardIdx, flags);
                    const int32_t stateAfter  = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardState);
                    const int32_t decompAfter = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardDecompActive);
                    const int32_t progAfter   = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardDecompProgress);
                    g_casWorkerHeartbeat.fetch_add(1ULL, std::memory_order_release);

                    const ULONGLONG stepMs = GetTickCount64() - stepStartMs;
                    if (stepMs >= 2000ULL && !g_casWorkerStallLogged.exchange(true, std::memory_order_acq_rel)) {
                        log::Warn("LoadingFix: CasWorker state handler took %llu ms (shard=%d, state=%d->%d, ret=%d).",
                                  stepMs, shardIdx, stateBefore, stateAfter, ret);
                    }

                    // Match pumpLoop behavior: break on non-progressing ret==0 waits (for example state 7)
                    // so FlushCasShardDirect and the sibling shard always run, while letting handlers that
                    // advance progress (for example state 10) continue up to the per-slice step cap.
                    const bool stateProgressed =
                        !(stateBefore == 13 && stateAfter == 13) &&
                        ((decompBefore == 1 && decompAfter == 0) ||
                         (stateAfter != stateBefore) ||
                         (progAfter != progBefore));
                    if (ret > 0 || stateProgressed) {
                        madeProgress    = true;
                        shardProgressed = true;
                        shardActive     = true;
                        if (++shardSteps < kMaxCasShardStepsPerSlice) {
                            continue;
                        }
                        break;
                    }

                    if (stateAfter == 0) {
                        if (shardActive || shardProgressed) {
                            FlushCasShardDirect(shardAddr);
                            shardFlushed = true;
                        }
                        const int32_t curQueued = *reinterpret_cast<const int32_t*>(shardAddr + kOffCasShardQueuedCount);
                        if (curQueued > 0) {
                            const uint32_t completed = *reinterpret_cast<const uint32_t*>(shardAddr + kOffCasShardCompletedCount);
                            if (completed + 1u >= 0x20u) {
                                anyLatchWait = true;
                            } else {
                                anyIoWait = true;
                            }
                        }
                        break;
                    }
                    if (IsCasLatchWaitState(stateAfter)) {
                        anyLatchWait = true;
                    } else {
                        anyIoWait = true;
                    }
                    break;
                }

                if (!shardFlushed && (shardActive || shardProgressed)) {
                    FlushCasShardDirect(shardAddr);
                }
            }

            if (g_casWorkerStop.load(std::memory_order_acquire)) {
                break;
            }
            if (madeProgress) {
                ioWaitSpins = 0u;
                continue;
            }
            if (anyIoWait) {
                ++ioWaitSpins;
                if (ioWaitSpins <= 2u) {
                    if (!SwitchToThread()) {
                        YieldProcessor();
                    }
                } else if (g_casWakeEvent != nullptr) {
                    g_casWorkerSleeping.store(true, std::memory_order_seq_cst);
                    if (!g_casWorkerStop.load(std::memory_order_acquire) &&
                        g_asyncIoDoneSeq.load(std::memory_order_acquire) == ioSeqBefore &&
                        !g_wakePending.load(std::memory_order_seq_cst) &&
                        g_casDrainWaiters.load(std::memory_order_acquire) == 0u) {
                        WaitForSingleObject(g_casWakeEvent, 1u);
                    }
                    g_casWorkerSleeping.store(false, std::memory_order_seq_cst);
                } else {
                    Sleep(1u);
                }
                continue;
            }
            (void)anyLatchWait;
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(kGlobalCasPumpCounter));
            break;
        }

        g_casWorkerActive.store(false, std::memory_order_seq_cst);
        if (g_casWorkerStop.load(std::memory_order_acquire)) {
            break;
        }
        if (g_casDrainWaiters.load(std::memory_order_seq_cst) != 0u) {
            if (g_casDrainedEvent != nullptr) {
                SetEvent(g_casDrainedEvent);
            }
            continue;
        }

        g_casWorkerSleeping.store(true, std::memory_order_seq_cst);
        if (!g_casWorkerStop.load(std::memory_order_acquire) &&
            !g_wakePending.load(std::memory_order_seq_cst) &&
            g_casDrainWaiters.load(std::memory_order_seq_cst) == 0u &&
            g_casWakeEvent != nullptr) {
            WaitForSingleObject(g_casWakeEvent, 20u);
        }
        g_casWorkerSleeping.store(false, std::memory_order_seq_cst);
    }
}

void __fastcall Hooked_ShutdownResourceManager() {
    ScopedLoadingHookCall activeGuard;
    g_casWorkerStop.store(true, std::memory_order_seq_cst);
    g_casMgrPtr.store(0ULL, std::memory_order_seq_cst);
    if (g_casWakeEvent != nullptr) {
        SetEvent(g_casWakeEvent);
    }

    if (g_casWorkerStarted.load(std::memory_order_acquire)) {
        bool exitedCleanly = false;
        if (g_casWorkerExitedEvent != nullptr) {
            exitedCleanly = (WaitForSingleObject(g_casWorkerExitedEvent, 5000u) == WAIT_OBJECT_0);
        }
        if (exitedCleanly) {
            g_casWorkerStarted.store(false, std::memory_order_release);
            g_casAsyncActivated.store(false, std::memory_order_release);
            if (g_fbThreadDtorVerified.load(std::memory_order_acquire)) {
                reinterpret_cast<FnFbThreadDtor>(kAddrFbThreadDtor)(g_casWorkerThreadStorage);
            }
        } else {
            log::Warn("LoadingFix: CasWorker did not exit within shutdown timeout; skipping fb::Thread::dtor.");
        }
    }

    if (*g_shutdownResourceMgrHook) {
        g_shutdownResourceMgrHook->call<void>();
    }
}

void __fastcall Hooked_CasBundleUpdate(void* self) {
    ScopedLoadingHookCall activeGuard;
    if (g_casWorkerStop.load(std::memory_order_acquire)) {
        return;
    }

    const bool shouldTurbo = RefreshTurboSliceDecision();
    SyncLoadingSettings(shouldTurbo, g_allowSparePoolFill.load(std::memory_order_acquire));

    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !g_casAsyncHelpersVerified.load(std::memory_order_acquire) ||
        g_casWakeEvent == nullptr ||
        g_casDrainedEvent == nullptr ||
        g_casWorkerExitedEvent == nullptr ||
        !self) {
        if (*g_casBundleUpdateHook) {
            g_casBundleUpdateHook->call<void>(self);
        }
        return;
    }

    const uintptr_t mgrAddr = reinterpret_cast<uintptr_t>(self);
    int32_t asyncGate = 0;
    if (!ru::seh::SafeReadI32(mgrAddr + kOffCasAsyncModeGate, asyncGate) || asyncGate == 0) {
        if (*g_casBundleUpdateHook) {
            g_casBundleUpdateHook->call<void>(self);
        }
        return;
    }

    if (!g_casAsyncActivated.exchange(true, std::memory_order_acq_rel)) {
        // Retire any in-flight stock turboLoop handle once before taking ownership.
        reinterpret_cast<FnJobManagerWait>(kAddrJobManagerWaitForJob)(
            reinterpret_cast<void*>(mgrAddr + kOffCasMainJobHandle));
        // Preserve EA::Jobs::JobHandle's vtable at +0x00; clear only instance/tag bytes.
        std::memset(reinterpret_cast<void*>(mgrAddr + kOffCasMainJobHandle + 8ULL), 0, 16u);
        g_casMgrPtr.store(mgrAddr, std::memory_order_release);
        ResetEvent(g_casWorkerExitedEvent);

        const FbThreadDelegate delegate{nullptr, &CasWorkerThreadMain};
        void* const threadObj = reinterpret_cast<FnFbThreadCtor>(kAddrFbThreadCtor)(
            g_casWorkerThreadStorage, "RuCasWorker", 0u, &delegate, 0u);
        void* const osHandle = *reinterpret_cast<void* const*>(g_casWorkerThreadStorage + 0x08u);
        if (threadObj != nullptr && osHandle != nullptr) {
            g_casWorkerStarted.store(true, std::memory_order_release);
            log::Info("LoadingFix: activated dedicated CasBundleReadManager fb::Thread worker (direct shard flush).");
        } else {
            if (threadObj != nullptr && g_fbThreadDtorVerified.load(std::memory_order_acquire)) {
                reinterpret_cast<FnFbThreadDtor>(kAddrFbThreadDtor)(g_casWorkerThreadStorage);
            }
            std::memset(g_casWorkerThreadStorage, 0, sizeof(g_casWorkerThreadStorage));
            g_casAsyncActivated.store(false, std::memory_order_release);
            log::Warn("LoadingFix: failed to start dedicated CasBundleReadManager worker; falling back.");
            if (*g_casBundleUpdateHook) {
                g_casBundleUpdateHook->call<void>(self);
            }
            return;
        }
    } else if (g_casMgrPtr.load(std::memory_order_relaxed) != mgrAddr) {
        g_casMgrPtr.store(mgrAddr, std::memory_order_release);
    }

    if (g_casWorkerStarted.load(std::memory_order_acquire) &&
        g_casWorkerActive.load(std::memory_order_acquire) &&
        g_casDrainWaiters.load(std::memory_order_acquire) == 0u) {
        const uint64_t  hb    = g_casWorkerHeartbeat.load(std::memory_order_acquire);
        const ULONGLONG nowMs = GetTickCount64();
        if (hb != g_casLastHb || g_casLastHbMs == 0ULL) {
            g_casLastHb   = hb;
            g_casLastHbMs = nowMs;
        } else if ((nowMs - g_casLastHbMs) >= 5000ULL &&
                   !g_casWorkerStallLogged.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("LoadingFix: CasWorker heartbeat stalled for %llu ms (shard=%d, state=%d).",
                      nowMs - g_casLastHbMs,
                      g_casWorkerLastShard.load(std::memory_order_relaxed),
                      g_casWorkerLastState.load(std::memory_order_relaxed));
        }
    } else {
        g_casLastHb   = g_casWorkerHeartbeat.load(std::memory_order_acquire);
        g_casLastHbMs = 0ULL;
    }

    WakeCasPump(mgrAddr);
}

void __fastcall Hooked_CasBundleTurboLoop(void* self, uint64_t isTurbo) {
    ScopedLoadingHookCall activeGuard;
    if (g_casWorkerStop.load(std::memory_order_acquire)) {
        return;
    }
    if (g_casWorkerStarted.load(std::memory_order_acquire) &&
        g_fastLoadingEnabled.load(std::memory_order_acquire) &&
        self) {
        WakeCasPump(reinterpret_cast<uintptr_t>(self));
        return;
    }
    uint64_t effectiveTurbo = isTurbo;
    if (g_shouldUseTurboSlice.load(std::memory_order_acquire)) {
        effectiveTurbo = 1ULL;
    }
    if (*g_casBundleTurboLoopHook) {
        g_casBundleTurboLoopHook->call<void>(self, effectiveTurbo);
    }
}

bool __fastcall Hooked_AreAllQueuesIdle(bool flushJobs) {
    ScopedLoadingHookCall activeGuard;
    if (flushJobs &&
        !g_casWorkerStop.load(std::memory_order_acquire) &&
        g_casWorkerStarted.load(std::memory_order_acquire)) {
        g_casDrainWaiters.fetch_add(1u, std::memory_order_seq_cst);
        if (g_casWakeEvent != nullptr) {
            SetEvent(g_casWakeEvent);
        }
        const ULONGLONG deadlineMs = GetTickCount64() + 2000ULL;
        uint32_t spins = 0u;
        while (!g_casWorkerStop.load(std::memory_order_acquire) &&
               g_casWorkerActive.load(std::memory_order_seq_cst) &&
               GetTickCount64() < deadlineMs) {
            if (++spins <= 8u) {
                if (!SwitchToThread()) {
                    YieldProcessor();
                }
            } else if (g_casDrainedEvent != nullptr) {
                WaitForSingleObject(g_casDrainedEvent, 1u);
            } else {
                Sleep(1u);
            }
        }
        const bool idle = (*g_areAllQueuesIdleHook)
            ? g_areAllQueuesIdleHook->call<bool>(true)
            : false;
        g_casDrainWaiters.fetch_sub(1u, std::memory_order_seq_cst);
        if (g_casWakeEvent != nullptr) {
            SetEvent(g_casWakeEvent);
        }
        return idle;
    }
    return (*g_areAllQueuesIdleHook) ? g_areAllQueuesIdleHook->call<bool>(flushJobs) : false;
}

uint32_t* __fastcall Hooked_EnqueueChunkReadOp(
    uint32_t* outHandle,
    void* casMgr,
    void* chunkGuid,
    void* rangeArray,
    int32_t rangeCount,
    int32_t priority) {
    ScopedLoadingHookCall activeGuard;
    uint32_t* ret = (*g_enqueueChunkReadOpHook)
        ? g_enqueueChunkReadOpHook->call<uint32_t*>(outHandle, casMgr, chunkGuid, rangeArray, rangeCount, priority)
        : outHandle;
    WakeCasPump(g_casMgrPtr.load(std::memory_order_acquire));
    return ret;
}

uint8_t __fastcall Hooked_EndChunkRead(uint32_t handle) {
    ScopedLoadingHookCall activeGuard;
    const uint8_t ret = (*g_endChunkReadHook)
        ? g_endChunkReadHook->call<uint8_t>(handle)
        : 0u;
    const uintptr_t mgrAddr = g_casMgrPtr.load(std::memory_order_acquire);
    if ((handle & 0xFF000000u) != 0x04000000u) {
        const uint32_t shardIdx = (handle >> 16u) & 0xFu;
        if (ru::seh::IsPlausibleUserPtr(mgrAddr) && shardIdx < 2u) {
            const uintptr_t shardAddr = mgrAddr + kOffCasShard0Base + static_cast<size_t>(shardIdx) * kCasShardStride;
            int32_t queued = 0;
            if (ru::seh::SafeReadI32(shardAddr + kOffCasShardQueuedCount, queued) && queued > 0) {
                WakeCasPump(mgrAddr);
            }
        }
    } else if (ru::seh::IsPlausibleUserPtr(mgrAddr)) {
        int32_t s0State = 0;
        if (ru::seh::SafeReadI32(mgrAddr + kOffCasShard0Base + kOffCasShardState, s0State) &&
            s0State == 23) {
            WakeCasPump(mgrAddr);
        }
    }
    return ret;
}

uint32_t* __fastcall Hooked_MountBundlesAsync(
    uint32_t* outOpHandle,
    uint16_t compartmentId,
    void* bundleNames,
    uint32_t bundleCount,
    void* extra,
    uint32_t extraCount,
    uint32_t queueIdx) {
    ScopedLoadingHookCall activeGuard;
    uint32_t* ret = (*g_mountBundlesAsyncHook)
        ? g_mountBundlesAsyncHook->call<uint32_t*>(outOpHandle, compartmentId, bundleNames, bundleCount, extra, extraCount, queueIdx)
        : outOpHandle;
    WakeCasPump(g_casMgrPtr.load(std::memory_order_acquire));
    return ret;
}

uint64_t __fastcall Hooked_AcknowledgeEvent(void* listener) {
    ScopedLoadingHookCall activeGuard;
    const uint64_t ret = (*g_acknowledgeEventHook)
        ? g_acknowledgeEventHook->call<uint64_t>(listener)
        : 0ULL;
    const uintptr_t mgrAddr = g_casMgrPtr.load(std::memory_order_acquire);
    if (ru::seh::IsPlausibleUserPtr(mgrAddr)) {
        int32_t s0State  = 0;
        int32_t s0Queued = 0;
        if (ru::seh::SafeReadI32(mgrAddr + kOffCasShard0Base + kOffCasShardState, s0State) &&
            (IsCasLatchWaitState(s0State) ||
             (s0State == 0 &&
              ru::seh::SafeReadI32(mgrAddr + kOffCasShard0Base + kOffCasShardQueuedCount, s0Queued) &&
              s0Queued > 0))) {
            WakeCasPump(mgrAddr);
        }
    }
    return ret;
}

// ============================================================================
// AsyncIoManager lost-wakeup fixes (prevents 30 ms CV timeout stalls)
// ============================================================================

void OnAsyncIoWaitCheckMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t self = ctx.rbx;
    if (!ru::seh::IsPlausibleUserPtr(self)) {
        return;
    }

    // Mutex [self + 0x10] is already held here after dispatchPendingIo returns.
    uint8_t shutdown = 0u;
    uint8_t highPrio = 0u;
    if (ru::seh::SafeReadU8(self + kOffAsyncIoShutdownFlag, shutdown) && shutdown != 0u) {
        ctx.rip = kAddrAsyncIoShutdownCheck;
        return;
    }
    if (!ru::seh::SafeReadU8(self + kOffAsyncIoHighPrioPreempt, highPrio)) {
        return;
    }

    if (highPrio != 0u) {
        uint32_t pending0 = 0u;
        uint32_t pending1 = 0u;
        if ((ru::seh::SafeReadU32(self + kOffAsyncIoBank0Pending, pending0) && pending0 != 0u) ||
            (ru::seh::SafeReadU32(self + kOffAsyncIoBank0Pending + kAsyncIoBankStride, pending1) && pending1 != 0u)) {
            ctx.rip = kAddrAsyncIoLoopTop;
            return;
        }
    } else {
        uint32_t activeBank = 0u;
        uint32_t pending    = 0u;
        if (ru::seh::SafeReadU32(self + kOffAsyncIoActiveBank, activeBank) &&
            activeBank < 2u &&
            ru::seh::SafeReadU32(self + kOffAsyncIoBank0Pending + static_cast<size_t>(activeBank) * kAsyncIoBankStride, pending) &&
            pending != 0u) {
            ctx.rip = kAddrAsyncIoLoopTop;
            return;
        }
    }
}

void OnAsyncIoCloseWakeMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t self = ctx.rbx;
    const uintptr_t bank = ctx.rsi;
    if (!ru::seh::IsPlausibleUserPtr(self) || !ru::seh::IsPlausibleUserPtr(bank)) {
        return;
    }

    // Mutex [self + 0x10] is held right before Mutex::Unlock after decrementing completed count.
    uint32_t pending   = 0u;
    uint32_t completed = 0u;
    if (!ru::seh::SafeReadU32(bank + kOffAsyncIoBankPending, pending) ||
        !ru::seh::SafeReadU32(bank + kOffAsyncIoBankCompleted, completed) ||
        (pending + completed) != 3u) {
        return;
    }

    uint32_t activeBank    = 0u;
    uint32_t activePending = 0u;
    if (ru::seh::SafeReadU32(self + kOffAsyncIoActiveBank, activeBank) &&
        activeBank < 2u &&
        ru::seh::SafeReadU32(self + kOffAsyncIoBank0Pending + static_cast<size_t>(activeBank) * kAsyncIoBankStride, activePending) &&
        activePending == 0u) {
        reinterpret_cast<FnEaConditionSignal>(kAddrEaConditionSignal)(
            reinterpret_cast<void*>(self + kOffAsyncIoWorkCv), 0ULL);
    }
}

// ============================================================================
// LocalSocket-only PacketSocket + TimeSync fast-path
// ============================================================================

enum class LocalPacketSocketKind : uint8_t {
    None = 0,
    PureLocal = 1,
    RoutePlannerLocal = 2,
};

LocalPacketSocketKind ClassifyLocalPacketSocket(uintptr_t pktSock) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(pktSock)) {
        return LocalPacketSocketKind::None;
    }
    uintptr_t sock = 0ULL;
    uintptr_t vft  = 0ULL;
    if (!ru::seh::SafeReadPtr(pktSock + kOffPktSockUdpSocket, sock) ||
        !ru::seh::IsPlausibleUserPtr(sock) ||
        !ru::seh::SafeReadPtr(sock, vft)) {
        return LocalPacketSocketKind::None;
    }
    if (vft == kVtableLocalSocket) {
        return LocalPacketSocketKind::PureLocal;
    }
    if (vft == kVtableRoutePlannerSocket) {
        uintptr_t innerSock = 0ULL;
        uintptr_t innerVft  = 0ULL;
        if (ru::seh::SafeReadPtr(sock + kOffRoutePlannerLocalSock, innerSock) &&
            ru::seh::IsPlausibleUserPtr(innerSock) &&
            ru::seh::SafeReadPtr(innerSock, innerVft) &&
            innerVft == kVtableLocalSocket) {
            return LocalPacketSocketKind::RoutePlannerLocal;
        }
    }
    return LocalPacketSocketKind::None;
}

bool IsLocalSocketPacketSocket(uintptr_t pktSock) noexcept {
    return ClassifyLocalPacketSocket(pktSock) != LocalPacketSocketKind::None;
}

bool IsRoutePlannerPeerLocal(uintptr_t pktSock, uint16_t peerId) noexcept {
    const uintptr_t sentinel = pktSock + kOffPktSockPeerTreeSentinel;
    uintptr_t node = 0ULL;
    if (!ru::seh::SafeReadPtr(pktSock + kOffPktSockPeerTreeRoot, node)) {
        return false;
    }
    node &= ~1ULL;
    uintptr_t candidate = sentinel;
    for (uint32_t depth = 0u; depth < 32u && node != 0ULL && ru::seh::IsPlausibleUserPtr(node); ++depth) {
        uint16_t nodeKey = 0u;
        if (!ru::seh::SafeReadU16(node + kOffPktSockTreeNodeKey, nodeKey)) {
            return false;
        }
        uintptr_t nextNode = 0ULL;
        if (nodeKey < peerId) {
            if (!ru::seh::SafeReadPtr(node, nextNode)) {
                return false;
            }
        } else {
            candidate = node;
            if (!ru::seh::SafeReadPtr(node + 0x08ULL, nextNode)) {
                return false;
            }
        }
        node = nextNode;
    }
    if (candidate == sentinel) {
        return false;
    }
    uint16_t candKey = 0u;
    uintptr_t peerSlot = 0ULL;
    uint8_t addrLen = 0u;
    uint32_t routeHeader = 0u;
    if (!ru::seh::SafeReadU16(candidate + kOffPktSockTreeNodeKey, candKey) ||
        candKey != peerId ||
        !ru::seh::SafeReadPtr(candidate + kOffPktSockTreeNodeVal, peerSlot) ||
        !ru::seh::IsPlausibleUserPtr(peerSlot) ||
        !ru::seh::SafeReadU8(peerSlot + kOffPktSockPeerAddrLen, addrLen) ||
        !ru::seh::SafeReadU32(peerSlot + kOffPktSockPeerAddr, routeHeader)) {
        return false;
    }
    return addrLen >= 4u && (routeHeader & 3u) == 0u;
}

bool HasOnlyLocalRoutePlannerPeers(uintptr_t pktSock) noexcept {
    uintptr_t root = 0ULL;
    if (!ru::seh::SafeReadPtr(pktSock + kOffPktSockPeerTreeRoot, root)) {
        return false;
    }
    root &= ~1ULL;
    if (root == 0ULL) {
        return true;
    }
    if (!ru::seh::IsPlausibleUserPtr(root)) {
        return false;
    }

    uintptr_t stack[8]{};
    uint32_t sp = 0u;
    stack[sp++] = root;
    uint32_t visited = 0u;
    while (sp > 0u) {
        if (visited >= 1u) {
            return false;
        }
        const uintptr_t node = stack[--sp];
        ++visited;
        uintptr_t peerSlot = 0ULL;
        uint8_t addrLen = 0u;
        uint32_t routeHeader = 0u;
        if (!ru::seh::SafeReadPtr(node + kOffPktSockTreeNodeVal, peerSlot) ||
            !ru::seh::IsPlausibleUserPtr(peerSlot) ||
            !ru::seh::SafeReadU8(peerSlot + kOffPktSockPeerAddrLen, addrLen) ||
            !ru::seh::SafeReadU32(peerSlot + kOffPktSockPeerAddr, routeHeader)) {
            return false;
        }
        if (addrLen >= 4u && (routeHeader & 3u) != 0u) {
            return false;
        }
        uintptr_t left = 0ULL;
        uintptr_t right = 0ULL;
        if (!ru::seh::SafeReadPtr(node, left) || !ru::seh::SafeReadPtr(node + 0x08ULL, right)) {
            return false;
        }
        if (left != 0ULL) {
            if (!ru::seh::IsPlausibleUserPtr(left) || sp >= 8u) {
                return false;
            }
            stack[sp++] = left;
        }
        if (right != 0ULL) {
            if (!ru::seh::IsPlausibleUserPtr(right) || sp >= 8u) {
                return false;
            }
            stack[sp++] = right;
        }
    }
    return true;
}

bool IsLocalSocketConnectionPeer(uintptr_t connPeer) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(connPeer)) {
        return false;
    }
    uintptr_t tp      = 0ULL;
    uintptr_t tpVft   = 0ULL;
    uintptr_t pktSock = 0ULL;
    if (!ru::seh::SafeReadPtr(connPeer + kOffConnPeerTransportPeer, tp) ||
        !ru::seh::IsPlausibleUserPtr(tp) ||
        !ru::seh::SafeReadPtr(tp, tpVft) ||
        tpVft != kVtableTransportPeer ||
        !ru::seh::SafeReadPtr(tp + kOffTransportPeerPacketSocketPtr, pktSock)) {
        return false;
    }
    const LocalPacketSocketKind kind = ClassifyLocalPacketSocket(pktSock);
    if (kind == LocalPacketSocketKind::PureLocal) {
        return true;
    }
    if (kind == LocalPacketSocketKind::RoutePlannerLocal) {
        uint16_t peerId = 0u;
        return ru::seh::SafeReadU16(connPeer + kOffConnPeerId, peerId) &&
               IsRoutePlannerPeerLocal(pktSock, peerId);
    }
    return false;
}

bool IsLocalSocketEngineConnPeer(uintptr_t engineConnAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(engineConnAddr)) {
        return false;
    }
    uintptr_t tc = 0ULL;
    if (ru::seh::SafeReadPtr(engineConnAddr + kOffConnStreamTransportPeer, tc) &&
        IsLocalSocketConnectionPeer(tc)) {
        return true;
    }
    if (ru::seh::SafeReadPtr(engineConnAddr + kOffConnMainTransportPeer, tc) &&
        IsLocalSocketConnectionPeer(tc)) {
        return true;
    }
    return false;
}

void PreRequestSubLevelNodes(uintptr_t listHead, void* subLevelMgr, uint32_t maxAhead) noexcept {
    if (!g_requestSubLevelVerified.load(std::memory_order_acquire) || !ru::seh::IsPlausibleUserPtr(listHead) || !subLevelMgr) {
        return;
    }
    uintptr_t headNode = 0ULL;
    if (!ru::seh::SafeReadPtr(listHead, headNode) || headNode == listHead || !ru::seh::IsPlausibleUserPtr(headNode)) {
        return;
    }
    uintptr_t node = 0ULL;
    if (!ru::seh::SafeReadPtr(headNode, node)) {
        return;
    }
    const auto requestSubLevel = reinterpret_cast<FnRequestSubLevel>(kAddrRequestSubLevel);
    for (uint32_t i = 0u; i < maxAhead && node != listHead && ru::seh::IsPlausibleUserPtr(node); ++i) {
        uintptr_t entryPtr = 0ULL;
        if (!ru::seh::SafeReadPtr(node + kOffSubLevelNodeEntryPtr, entryPtr)) {
            break;
        }
        if (entryPtr == 0ULL) {
            uint64_t assetPath = 0ULL;
            uint16_t compParam = 0u;
            uint32_t extra20   = 0u;
            uint32_t extra24   = 0u;
            uint32_t extra28   = 0u;
            if (!ru::seh::SafeReadPtr(node + kOffSubLevelNodePathPtr, assetPath) ||
                !ru::seh::SafeReadU16(node + kOffSubLevelNodeCompParam, compParam) ||
                !ru::seh::SafeReadU32(node + kOffSubLevelNodeExtra20, extra20) ||
                !ru::seh::SafeReadU32(node + kOffSubLevelNodeExtra24, extra24) ||
                !ru::seh::SafeReadU32(node + kOffSubLevelNodeExtra28, extra28)) {
                break;
            }
            SubLevelRequestQuery query{};
            query.assetPath   = assetPath;
            query.invalidComp = 0xFFFFu;
            query.compParam   = compParam;
            query.flags18     = 0x0100u;
            query.extra20     = extra20;
            query.extra24     = extra24;
            query.extra28     = extra28;

            uintptr_t outEntry = 0ULL;
            (void)requestSubLevel(subLevelMgr, &outEntry, &query);
            if (ru::seh::IsPlausibleUserPtr(outEntry)) {
                (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(node + kOffSubLevelNodeEntryPtr, outEntry);
            }
        }
        uintptr_t nextNode = 0ULL;
        if (!ru::seh::SafeReadPtr(node, nextNode)) {
            break;
        }
        node = nextNode;
    }
}

uint64_t __fastcall Hooked_ServerSubLevelStep(
    void* loaderCtx,
    void* loadState,
    void* worldCtx,
    void* subLevelMgr) {
    ScopedLoadingHookCall activeGuard;
    uint64_t ret = (*g_serverSubLevelStepHook)
        ? g_serverSubLevelStepHook->call<uint64_t>(loaderCtx, loadState, worldCtx, subLevelMgr)
        : 0ULL;
    const uintptr_t loadStateAddr = reinterpret_cast<uintptr_t>(loadState);
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !ru::seh::IsPlausibleUserPtr(loadStateAddr) ||
        !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(subLevelMgr)) ||
        (ret & 0xFFULL) != 0ULL) {
        return ret;
    }

    const uintptr_t listHead = loadStateAddr + kOffLoadStateSubLevelList;
    PreRequestSubLevelNodes(listHead, subLevelMgr, kSubLevelLookaheadLimit);

    for (uint32_t iter = 0u; iter < kSubLevelMaxPopPerTick && (ret & 0xFFULL) == 0ULL; ++iter) {
        uintptr_t headNode = 0ULL;
        if (!ru::seh::SafeReadPtr(listHead, headNode) || headNode == listHead || !ru::seh::IsPlausibleUserPtr(headNode)) {
            break;
        }
        uint8_t inFlight = 0u;
        uintptr_t entry = 0ULL;
        if (!ru::seh::SafeReadU8(loadStateAddr + kOffLoadStateSubLevelInFlight, inFlight) ||
            inFlight == 0u ||
            !ru::seh::SafeReadPtr(headNode + kOffSubLevelNodeEntryPtr, entry) ||
            !ru::seh::IsPlausibleUserPtr(entry)) {
            break;
        }
        int32_t state = 0;
        uint16_t compId = 0u;
        if (!ru::seh::SafeReadI32(entry + kOffSubLevelEntryState, state) ||
            !ru::seh::SafeReadU16(entry + kOffSubLevelEntryCompId, compId)) {
            break;
        }
        if (static_cast<uint32_t>(state - 2) <= 1u && compId != kInvalidSubLevelCompId) {
            ret = g_serverSubLevelStepHook->call<uint64_t>(loaderCtx, loadState, worldCtx, subLevelMgr);
            if ((ret & 0xFFULL) == 0ULL) {
                PreRequestSubLevelNodes(listHead, subLevelMgr, kSubLevelLookaheadLimit);
            }
            continue;
        }
        break;
    }
    return ret;
}

void OverrideRoutePlannerTickInterval(uintptr_t pktAddr) noexcept {
    uint32_t rawBits = 0u;
    if (!ru::seh::SafeReadU32(pktAddr + kOffPktSockTickInterval, rawBits)) {
        return;
    }
    float curTick = 0.0f;
    std::memcpy(&curTick, &rawBits, sizeof(curTick));

    AcquireSRWLockExclusive(&g_routePlannerTickLock);
    SavedRoutePlannerTickEntry* target = nullptr;
    for (auto& entry : g_routePlannerTickEntries) {
        if (entry.pktSock == pktAddr) {
            target = &entry;
            break;
        }
    }
    if (!target) {
        for (auto& entry : g_routePlannerTickEntries) {
            if (entry.pktSock == 0ULL) {
                target = &entry;
                break;
            }
        }
    }
    if (!target) {
        for (auto& entry : g_routePlannerTickEntries) {
            if (!entry.overridden) {
                target = &entry;
                break;
            }
        }
    }
    if (!target) {
        target = &g_routePlannerTickEntries[g_routePlannerTickNextEvict++ % 8u];
        if (target->overridden) {
            target->overridden = false;
            g_routePlannerOverriddenCount.fetch_sub(1u, std::memory_order_release);
        }
        target->pktSock           = 0ULL;
        target->savedTickInterval = 0.0f;
    } else if (target->pktSock != pktAddr) {
        target->savedTickInterval = 0.0f;
    }
    if (curTick > 0.0f && curTick <= 10.0f) {
        target->savedTickInterval = curTick;
    }
    if (!target->overridden) {
        g_routePlannerOverriddenCount.fetch_add(1u, std::memory_order_release);
    }
    target->pktSock    = pktAddr;
    target->overridden = true;
    ReleaseSRWLockExclusive(&g_routePlannerTickLock);

    (void)ru::seh::WriteFieldSafeNoProtect<float>(pktAddr + kOffPktSockTickInterval, 0.0f);
}

void RestoreRoutePlannerTickInterval(uintptr_t pktAddr) noexcept {
    if (g_routePlannerOverriddenCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    float saved = 0.0f;
    bool found  = false;
    AcquireSRWLockExclusive(&g_routePlannerTickLock);
    for (auto& entry : g_routePlannerTickEntries) {
        if (entry.pktSock == pktAddr && entry.overridden) {
            saved            = entry.savedTickInterval;
            entry.overridden = false;
            g_routePlannerOverriddenCount.fetch_sub(1u, std::memory_order_release);
            found            = true;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_routePlannerTickLock);
    if (!found || saved <= 0.0f) {
        return;
    }

    uint32_t rawBits = 0u;
    if (!ru::seh::SafeReadU32(pktAddr + kOffPktSockTickInterval, rawBits)) {
        return;
    }
    float curTick = 0.0f;
    std::memcpy(&curTick, &rawBits, sizeof(curTick));
    if (curTick == 0.0f) {
        (void)ru::seh::WriteFieldSafeNoProtect<float>(pktAddr + kOffPktSockTickInterval, saved);
    }
}

void __fastcall Hooked_PacketSocketUpdate(void* self, float seconds) {
    ScopedLoadingHookCall activeGuard;
    const uintptr_t pktAddr = reinterpret_cast<uintptr_t>(self);
    const LocalPacketSocketKind kind = ClassifyLocalPacketSocket(pktAddr);
    if (g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        if (kind == LocalPacketSocketKind::PureLocal) {
            if (!IsClientInGameState()) {
                OverrideRoutePlannerTickInterval(pktAddr);
            } else {
                RestoreRoutePlannerTickInterval(pktAddr);
            }
        } else if (kind == LocalPacketSocketKind::RoutePlannerLocal) {
            if (!IsClientInGameState() && HasOnlyLocalRoutePlannerPeers(pktAddr)) {
                OverrideRoutePlannerTickInterval(pktAddr);
            } else {
                RestoreRoutePlannerTickInterval(pktAddr);
            }
        }
    } else if (kind == LocalPacketSocketKind::PureLocal ||
               kind == LocalPacketSocketKind::RoutePlannerLocal) {
        RestoreRoutePlannerTickInterval(pktAddr);
    }
    if (*g_packetSocketUpdateHook) {
        g_packetSocketUpdateHook->call<void>(self, seconds);
    }
}

void __fastcall Hooked_StartTimeSync(void* self, double param1, double pingInterval) {
    ScopedLoadingHookCall activeGuard;
    if (g_fastLoadingEnabled.load(std::memory_order_acquire) &&
        IsLocalSocketConnectionPeer(reinterpret_cast<uintptr_t>(self))) {
        pingInterval = 0.0001;
    }
    if (*g_startTimeSyncHook) {
        g_startTimeSyncHook->call<void>(self, param1, pingInterval);
    }
}

void MarkLocalPeerConnectionsReadyToSend(uintptr_t peerAddr) noexcept {
    const uintptr_t sentinel = peerAddr + kOffEnginePeerConnSentinel;
    uintptr_t node = 0ULL;
    if (!ru::seh::SafeReadPtr(peerAddr + kOffEnginePeerConnHead, node)) {
        return;
    }
    for (uint32_t i = 0u; i < 2u && node != sentinel && ru::seh::IsPlausibleUserPtr(node); ++i) {
        uintptr_t conn = 0ULL;
        if (ru::seh::SafeReadPtr(node + kOffEnginePeerConnNodeVal, conn) &&
            ru::seh::IsPlausibleUserPtr(conn) &&
            IsLocalSocketEngineConnPeer(conn)) {
            (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(conn + kOffEngineConnReadyToSend, 1U);
        }
        uintptr_t nextNode = 0ULL;
        if (!ru::seh::SafeReadPtr(node, nextNode)) {
            break;
        }
        node = nextNode;
    }
}

void __fastcall Hooked_MainWaitForServerJob(void* self) {
    ScopedLoadingHookCall activeGuard;
    if (*g_mainWaitForServerJobHook) {
        g_mainWaitForServerJobHook->call<void>(self);
    }
    const uintptr_t mainAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(mainAddr)) {
        return;
    }

    uintptr_t clientAddr = 0ULL;
    const bool hasClient = ru::seh::SafeReadPtr(mainAddr + kOffMainClient, clientAddr) && ru::seh::IsPlausibleUserPtr(clientAddr);
    g_clientPtr.store(hasClient ? clientAddr : 0ULL, std::memory_order_release);

    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !g_handshakePumpHelpersVerified.load(std::memory_order_acquire) ||
        !hasClient) {
        return;
    }

    uintptr_t serverAddr = 0ULL;
    if (!ru::seh::SafeReadPtr(mainAddr + kOffMainServer, serverAddr) || !ru::seh::IsPlausibleUserPtr(serverAddr)) {
        return;
    }

    uint32_t clientState = 0u;
    if (!ru::seh::SafeReadU32(clientAddr + kOffClientState, clientState) || clientState != 6u) {
        return;
    }

    const uintptr_t pendingListAddr = clientAddr + kOffClientPendingLevelList;
    uintptr_t pendingHead = 0ULL;
    if (!ru::seh::SafeReadPtr(pendingListAddr, pendingHead) || pendingHead != pendingListAddr) {
        return;
    }

    uintptr_t serverPeer = 0ULL;
    uintptr_t clientNetMgr = 0ULL;
    uintptr_t clientPeer = 0ULL;
    uintptr_t connsBegin = 0ULL;
    uintptr_t connsEnd = 0ULL;
    uintptr_t serverPktSock = 0ULL;
    uintptr_t clientPktSock = 0ULL;
    if (!ru::seh::SafeReadPtr(serverAddr + kOffServerPeer, serverPeer) || !ru::seh::IsPlausibleUserPtr(serverPeer) ||
        !ru::seh::SafeReadPtr(clientAddr + kOffClientNetMgr, clientNetMgr) || !ru::seh::IsPlausibleUserPtr(clientNetMgr) ||
        !ru::seh::SafeReadPtr(clientNetMgr + kOffClientNetMgrPeer, clientPeer) || !ru::seh::IsPlausibleUserPtr(clientPeer) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsBegin, connsBegin) ||
        !ru::seh::SafeReadPtr(serverPeer + kOffServerPeerConnsEnd, connsEnd) ||
        connsEnd < connsBegin || ((connsEnd - connsBegin) & 7ULL) != 0ULL) {
        return;
    }

    // Preserve stock network pacing whenever remote peers are connected.
    if (((connsEnd - connsBegin) >> 3ULL) > 1ULL) {
        return;
    }

    if (!ru::seh::SafeReadPtr(serverPeer + kOffEnginePeerPacketSocket, serverPktSock) ||
        !ru::seh::SafeReadPtr(clientPeer + kOffEnginePeerPacketSocket, clientPktSock) ||
        !IsLocalSocketPacketSocket(serverPktSock) ||
        !IsLocalSocketPacketSocket(clientPktSock)) {
        return;
    }

    uintptr_t clientCtx = 0ULL;
    uintptr_t serverCtx = 0ULL;
    if (!ru::seh::SafeReadPtr(clientAddr + kOffClientGameContext, clientCtx) || !ru::seh::IsPlausibleUserPtr(clientCtx) ||
        !ru::seh::SafeReadPtr(kGlobalServerGameContext, serverCtx) || !ru::seh::IsPlausibleUserPtr(serverCtx)) {
        return;
    }

    const auto setThreadCtx = reinterpret_cast<FnGameContextSetThread>(kAddrGameContextSetThread);
    const auto peerUpdate   = reinterpret_cast<FnEnginePeerUpdate>(kAddrEnginePeerUpdate);
    const auto peerRecv     = reinterpret_cast<FnEnginePeerRecv>(kAddrEnginePeerRecv);
    const auto peerPulse    = reinterpret_cast<FnEnginePeerSendPulse>(kAddrEnginePeerSendPulse);

    for (uint32_t round = 0u; round < kMaxLocalHandshakePumpRounds; ++round) {
        (void)setThreadCtx(reinterpret_cast<void*>(serverCtx));
        peerUpdate(reinterpret_cast<void*>(serverPeer), 0.0f);
        peerRecv(reinterpret_cast<void*>(serverPeer));
        MarkLocalPeerConnectionsReadyToSend(serverPeer);
        peerPulse(reinterpret_cast<void*>(serverPeer));

        (void)setThreadCtx(reinterpret_cast<void*>(clientCtx));
        peerUpdate(reinterpret_cast<void*>(clientPeer), 0.0f);
        peerRecv(reinterpret_cast<void*>(clientPeer));
        MarkLocalPeerConnectionsReadyToSend(clientPeer);
        peerPulse(reinterpret_cast<void*>(clientPeer));

        if (!ru::seh::SafeReadU32(clientAddr + kOffClientState, clientState) || clientState != 6u) {
            break;
        }
        if (!ru::seh::SafeReadPtr(pendingListAddr, pendingHead) || pendingHead != pendingListAddr) {
            break;
        }
    }
    (void)setThreadCtx(reinterpret_cast<void*>(clientCtx));
}

bool CopySafeCstrBounded(uintptr_t addr, char* outBuf, size_t cap) noexcept {
    if (!outBuf || cap == 0u) {
        return false;
    }
    outBuf[0] = '\0';
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        const char* s = reinterpret_cast<const char*>(addr);
        size_t i = 0u;
        for (; i + 1u < cap; ++i) {
            const char c = s[i];
            if (c == '\0') {
                break;
            }
            outBuf[i] = c;
        }
        outBuf[i] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
        return false;
    }
}

bool IsLoadingScreenHostBundle(uintptr_t uiLoadAddr) noexcept {
    uintptr_t namePtr = 0ULL;
    if (!ru::seh::SafeReadPtr(uiLoadAddr + kOffUiLoadingBundleName, namePtr) || !ru::seh::IsPlausibleUserPtr(namePtr)) {
        return false;
    }
    char nameBuf[96]{};
    if (!CopySafeCstrBounded(namePtr, nameBuf, sizeof(nameBuf))) {
        return false;
    }
    return ContainsAsciiIgnoreCaseBounded(nameBuf, "LoadingScreenHost", sizeof(nameBuf));
}

void ClearUiLoadingHostCache() noexcept {
    g_uiLoadingHostCached.store(false, std::memory_order_release);
    g_uiLoadingHostObj.store(0ULL, std::memory_order_release);
}

void OnUiLoadingUnmountMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        g_clientUnloadingLevel.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t uiLoadAddr = ctx.rbx;
    if (!ru::seh::IsPlausibleUserPtr(uiLoadAddr) || !IsLoadingScreenHostBundle(uiLoadAddr)) {
        return;
    }
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingPendingOp, 0U);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingState, 1U);
    g_uiLoadingHostObj.store(uiLoadAddr, std::memory_order_release);
    g_uiLoadingHostCached.store(true, std::memory_order_release);
    ctx.rip = kAddrUiLoadingUpdateEpilogue;
}

void __fastcall Hooked_UiLoadingUpdate(void* self, float dt) {
    ScopedLoadingHookCall activeGuard;
    const uintptr_t sAddr = reinterpret_cast<uintptr_t>(self);
    if (g_fastLoadingEnabled.load(std::memory_order_acquire) &&
        g_uiLoadingHostCached.load(std::memory_order_acquire) &&
        sAddr == g_uiLoadingHostObj.load(std::memory_order_acquire)) {
        uint32_t state = 0u;
        uint8_t wantShown = 0u;
        uint32_t pendingOp = 0u;
        if (ru::seh::SafeReadU32(sAddr + kOffUiLoadingState, state) &&
            ru::seh::SafeReadU8(sAddr + kOffUiLoadingWantShown, wantShown) &&
            ru::seh::SafeReadU32(sAddr + kOffUiLoadingPendingOp, pendingOp) &&
            state == 1u && wantShown != 0u && pendingOp == 0u) {
            if (IsLoadingScreenHostBundle(sAddr)) {
                (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(sAddr + kOffUiLoadingBackgroundReady, 0u);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(sAddr + kOffUiLoadingState, 3U);
            } else {
                ClearUiLoadingHostCache();
                uint16_t compId = 0u;
                if (g_unmountCompAsyncVerified.load(std::memory_order_acquire) &&
                    ru::seh::SafeReadU16(sAddr + kOffUiLoadingCompartmentId, compId) &&
                    compId == kUiLoadingCompartmentId) {
                    uint32_t outOp = 0u;
                    (void)reinterpret_cast<FnUnmountCompAsync>(kAddrUnmountCompartmentAsync)(
                        &outOp, kUiLoadingCompartmentId, 0U);
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(sAddr + kOffUiLoadingPendingOp, outOp);
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(sAddr + kOffUiLoadingState, 7U);
                }
            }
        }
    }
    uint32_t stateBefore = 0u;
    (void)ru::seh::SafeReadU32(sAddr + kOffUiLoadingState, stateBefore);
    if (*g_uiLoadingUpdateHook) {
        g_uiLoadingUpdateHook->call<void>(self, dt);
    }
    uint32_t stateAfter = 0u;
    if ((stateBefore == 4u || stateBefore == 5u) &&
        ru::seh::SafeReadU32(sAddr + kOffUiLoadingState, stateAfter) &&
        (stateAfter != 4u && stateAfter != 5u)) {
        ru::state::SetOpaqueLoadingOverlayActive(false);
    }
}

void __fastcall Hooked_UiLoadingFlushUnmount(void* self) {
    ScopedLoadingHookCall activeGuard;
    ClearUiLoadingHostCache();
    if (*g_uiLoadingFlushUnmountHook) {
        g_uiLoadingFlushUnmountHook->call<void>(self);
    }
}

void __fastcall Hooked_ClientUnloadLevel(void* self, void* a2, void* a3, void* a4) {
    ScopedLoadingHookCall activeGuard;
    struct UnloadGuard {
        UnloadGuard() noexcept { g_clientUnloadingLevel.store(true, std::memory_order_release); }
        ~UnloadGuard() noexcept { g_clientUnloadingLevel.store(false, std::memory_order_release); }
    } unloadGuard;

    if (g_uiLoadingHostCached.exchange(false, std::memory_order_acq_rel)) {
        const uintptr_t uiLoadAddr = g_uiLoadingHostObj.exchange(0ULL, std::memory_order_acq_rel);
        if (g_unmountCompAsyncVerified.load(std::memory_order_acquire) && ru::seh::IsPlausibleUserPtr(uiLoadAddr)) {
            uint32_t state = 0u;
            uint32_t pendingOp = 0u;
            uint16_t compId = 0u;
            if (ru::seh::SafeReadU32(uiLoadAddr + kOffUiLoadingState, state) &&
                ru::seh::SafeReadU32(uiLoadAddr + kOffUiLoadingPendingOp, pendingOp) &&
                ru::seh::SafeReadU16(uiLoadAddr + kOffUiLoadingCompartmentId, compId) &&
                state == 1u && pendingOp == 0u && compId == kUiLoadingCompartmentId) {
                uint32_t outOp = 0u;
                (void)reinterpret_cast<FnUnmountCompAsync>(kAddrUnmountCompartmentAsync)(
                    &outOp, kUiLoadingCompartmentId, 0U);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingPendingOp, outOp);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(uiLoadAddr + kOffUiLoadingState, 7U);
            }
        }
    }

    if (*g_clientUnloadLevelHook) {
        g_clientUnloadLevelHook->call<void>(self, a2, a3, a4);
    }
}

bool SafeReadF64Local(uintptr_t addr, double& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(addr) || addr > (kMaxValidUserAddr - sizeof(double))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const double*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall Hooked_UpdateClockSkewMedian(void* self, double param2, double param3) {
    ScopedLoadingHookCall activeGuard;
    const uintptr_t peerAddr = reinterpret_cast<uintptr_t>(self);
    if (g_fastLoadingEnabled.load(std::memory_order_acquire) &&
        IsLocalSocketConnectionPeer(peerAddr)) {
        uint8_t ready = 1u;
        if (ru::seh::SafeReadU8(peerAddr + kOffConnPeerSamplesReady, ready) && ready == 0u) {
            uintptr_t bufAddr = 0ULL;
            double sample = 0.0;
            if (ru::seh::SafeReadPtr(peerAddr + kOffConnPeerSampleBufPtr, bufAddr) &&
                ru::seh::IsPlausibleUserPtr(bufAddr) &&
                SafeReadF64Local(peerAddr + kOffConnPeerRttSample, sample) &&
                std::isfinite(sample)) {
                bool allWritten = true;
                for (size_t i = 0; i < 16u; ++i) {
                    if (!ru::seh::WriteFieldSafeNoProtect<double>(bufAddr + i * sizeof(double), sample)) {
                        allWritten = false;
                        break;
                    }
                }
                if (allWritten) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(
                        peerAddr + kOffConnPeerSampleIndex, 15u);
                }
            }
        }
    }
    if (*g_updateClockSkewHook) {
        g_updateClockSkewHook->call<void>(self, param2, param3);
    }
}

bool IsVerifiedSyncBundlePollCaller(uintptr_t retAddr) noexcept {
    const uint16_t mask = g_verifiedPollSiteMask.load(std::memory_order_relaxed);
    if (mask == 0) {
        return false;
    }
    for (size_t i = 0; i < std::size(kSyncPollSites); ++i) {
        if ((mask & static_cast<uint16_t>(1U << i)) != 0 && kSyncPollSites[i].returnAddr == retAddr) {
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
            if (retAddr == kServerStartSleepRetAddr) {
                SleepEx(1, TRUE);
                return;
            }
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

void OnGameTimeMode0WaitMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        g_mode0SkipPresentThisFrame.store(false, std::memory_order_release);
        ru::state::SetMode0LoadingActive(false);
        return;
    }

    const auto selfAddr = static_cast<uintptr_t>(ctx.rsi);
    int32_t kind = -1;
    uintptr_t mainPtr = 0;
    uintptr_t mainGameTime = 0;
    if (!ru::seh::SafeReadI32(selfAddr + kOffGameTimeKind, kind) ||
        !ru::seh::SafeReadPtr(kGlobalMainPtr, mainPtr) ||
        !ru::seh::IsPlausibleUserPtr(mainPtr) ||
        !ru::seh::SafeReadPtr(mainPtr + kOffMainGameTime, mainGameTime)) {
        g_mode0SkipPresentThisFrame.store(false, std::memory_order_release);
        ru::state::SetMode0LoadingActive(false);
        return;
    }

    uintptr_t serverPtr = 0;
    uintptr_t serverLevel = 0;
    if (ru::seh::SafeReadPtr(mainPtr + kOffMainServer, serverPtr) &&
        ru::seh::IsPlausibleUserPtr(serverPtr)) {
        (void)ru::seh::SafeReadPtr(serverPtr + kOffServerLevel, serverLevel);
    }

    uintptr_t clientPtr = 0;
    uintptr_t clientLevel = 0;
    if (ru::seh::SafeReadPtr(mainPtr + kOffMainClient, clientPtr) &&
        ru::seh::IsPlausibleUserPtr(clientPtr)) {
        (void)ru::seh::SafeReadPtr(clientPtr + kOffClientLevel, clientLevel);
    }

    if (kind == 0 && selfAddr == mainGameTime && serverLevel == 0 && clientLevel == 0) {
        ru::state::SetMode0LoadingActive(true);
        ctx.xmm6.f64[0] = 0.0;
    } else {
        g_mode0SkipPresentThisFrame.store(false, std::memory_order_release);
        ru::state::SetMode0LoadingActive(false);
    }
}

void OnGameRendererDrawGateMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) ||
        !ru::state::IsMode0LoadingActive()) {
        g_lastMode0PresentQpc.store(0, std::memory_order_relaxed);
        g_mode0SkipPresentThisFrame.store(false, std::memory_order_release);
        return;
    }

    EnsureLoadingSyncInitialized();
    const int64_t freq = g_qpcFrequency.load(std::memory_order_acquire);
    if (freq <= 0) {
        g_mode0SkipPresentThisFrame.store(false, std::memory_order_release);
        return;
    }

    LARGE_INTEGER nowLi{};
    if (!QueryPerformanceCounter(&nowLi)) {
        g_mode0SkipPresentThisFrame.store(false, std::memory_order_release);
        return;
    }

    const int64_t nowQpc = nowLi.QuadPart;
    const int64_t minInterval = freq / 60;
    const int64_t lastQpc = g_lastMode0PresentQpc.load(std::memory_order_relaxed);
    if (lastQpc != 0 && nowQpc > lastQpc && (nowQpc - lastQpc) < minInterval) {
        g_mode0SkipPresentThisFrame.store(true, std::memory_order_release);
        ctx.rip = kAddrGameRendererPostModules;
    } else {
        g_lastMode0PresentQpc.store(nowQpc, std::memory_order_relaxed);
        g_mode0SkipPresentThisFrame.store(false, std::memory_order_release);
    }
}

void OnPresentScreensCheckMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (g_mode0DrawGateInstalled.load(std::memory_order_acquire)) {
        const bool skip = g_mode0SkipPresentThisFrame.exchange(false, std::memory_order_acq_rel);
        if (skip &&
            g_fastLoadingEnabled.load(std::memory_order_acquire) &&
            ru::state::IsMode0LoadingActive() &&
            (ctx.r13 & 0xFFULL) != 0ULL) {
            ctx.r13 &= ~0xFFULL;
        }
        return;
    }
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire) || (ctx.r13 & 0xFFULL) == 0ULL) {
        return;
    }
    if (!ru::state::IsMode0LoadingActive()) {
        g_lastMode0PresentQpc.store(0, std::memory_order_relaxed);
        return;
    }

    EnsureLoadingSyncInitialized();
    const int64_t freq = g_qpcFrequency.load(std::memory_order_acquire);
    if (freq <= 0) {
        return;
    }

    LARGE_INTEGER nowLi{};
    if (!QueryPerformanceCounter(&nowLi)) {
        return;
    }
    const int64_t nowQpc = nowLi.QuadPart;
    const int64_t minInterval = freq / 60;
    const int64_t lastQpc = g_lastMode0PresentQpc.load(std::memory_order_relaxed);
    if (lastQpc != 0 && nowQpc > lastQpc && (nowQpc - lastQpc) < minInterval) {
        ctx.r13 &= ~0xFFULL;
    } else {
        g_lastMode0PresentQpc.store(nowQpc, std::memory_order_relaxed);
    }
}

struct CasSha1Pair {
    uintptr_t key;
    uintptr_t val;
};
static_assert(sizeof(CasSha1Pair) == 16u);

int CompareCasSha1(uintptr_t a, uintptr_t b) noexcept {
    uint64_t a0 = 0, b0 = 0, a1 = 0, b1 = 0;
    uint32_t a2 = 0, b2 = 0;
    std::memcpy(&a0, reinterpret_cast<const void*>(a), sizeof(a0));
    std::memcpy(&b0, reinterpret_cast<const void*>(b), sizeof(b0));
    a0 = _byteswap_uint64(a0);
    b0 = _byteswap_uint64(b0);
    if (a0 != b0) {
        return (a0 < b0) ? -1 : 1;
    }
    std::memcpy(&a1, reinterpret_cast<const void*>(a + 8u), sizeof(a1));
    std::memcpy(&b1, reinterpret_cast<const void*>(b + 8u), sizeof(b1));
    a1 = _byteswap_uint64(a1);
    b1 = _byteswap_uint64(b1);
    if (a1 != b1) {
        return (a1 < b1) ? -1 : 1;
    }
    std::memcpy(&a2, reinterpret_cast<const void*>(a + 16u), sizeof(a2));
    std::memcpy(&b2, reinterpret_cast<const void*>(b + 16u), sizeof(b2));
    a2 = _byteswap_ulong(a2);
    b2 = _byteswap_ulong(b2);
    if (a2 != b2) {
        return (a2 < b2) ? -1 : 1;
    }
    return 0;
}

bool PopulateCasSha1EntriesSeh(
    uintptr_t baseBegin,
    size_t count,
    CasSha1Pair* out,
    uint32_t& outMaxCasId) noexcept {
    outMaxCasId = 0u;
    __try {
        uint32_t maxCas = 0u;
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t entryAddr = baseBegin + i * 32u;
            const uint32_t casId = *reinterpret_cast<const uint8_t*>(entryAddr + 0x1Cu);
            if (casId > maxCas) {
                maxCas = casId;
            }
            out[i].key = entryAddr;
            out[i].val = entryAddr;
        }
        outMaxCasId = maxCas;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnCasCatSortMid(SafetyHookContext& ctx) {
    ScopedLoadingHookCall activeGuard;
    if (!g_fastLoadingEnabled.load(std::memory_order_acquire)) {
        return;
    }

    const auto baseBegin = static_cast<uintptr_t>(ctx.r12);
    const auto baseEnd   = static_cast<uintptr_t>(ctx.rax);
    const auto sortedVec = static_cast<uintptr_t>(ctx.r14);
    if (!ru::seh::IsPlausibleUserPtr(baseBegin) ||
        !ru::seh::IsPlausibleUserPtr(baseEnd) ||
        !ru::seh::IsPlausibleUserPtr(sortedVec) ||
        baseEnd <= baseBegin ||
        ((baseEnd - baseBegin) & 0x1FULL) != 0ULL) {
        return;
    }

    const size_t count = static_cast<size_t>((baseEnd - baseBegin) >> 5);
    if (count == 0u || count > (1u << 24)) {
        return;
    }

    uintptr_t vecBegin = 0;
    uintptr_t vecEnd   = 0;
    uintptr_t vecCap   = 0;
    if (!ru::seh::SafeReadPtr(sortedVec + 0x00ULL, vecBegin) ||
        !ru::seh::SafeReadPtr(sortedVec + 0x08ULL, vecEnd) ||
        !ru::seh::SafeReadPtr(sortedVec + 0x10ULL, vecCap) ||
        !ru::seh::IsPlausibleUserPtr(vecBegin) ||
        vecEnd != vecBegin ||
        vecCap < vecBegin ||
        static_cast<size_t>((vecCap - vecBegin) >> 4) < count) {
        return;
    }

    EnsureLoadingSyncInitialized();
    const int64_t freq = g_qpcFrequency.load(std::memory_order_acquire);
    LARGE_INTEGER t0{};
    LARGE_INTEGER t1{};
    (void)QueryPerformanceCounter(&t0);

    auto* out = reinterpret_cast<CasSha1Pair*>(vecBegin);
    uint32_t maxCasId = 0u;
    if (!PopulateCasSha1EntriesSeh(baseBegin, count, out, maxCasId)) {
        return;
    }

    std::sort(out, out + count, [](const CasSha1Pair& lhs, const CasSha1Pair& rhs) noexcept {
        const int cmp = CompareCasSha1(lhs.key, rhs.key);
        if (cmp != 0) {
            return cmp < 0;
        }
        return lhs.key < rhs.key;
    });

    size_t uniqueCount = 1u;
    for (size_t i = 1u; i < count; ++i) {
        if (CompareCasSha1(out[i].key, out[uniqueCount - 1u].key) != 0) {
            out[uniqueCount++] = out[i];
        }
    }

    if (!ru::seh::WriteFieldSafeNoProtect<uintptr_t>(
            sortedVec + 0x08ULL, vecBegin + uniqueCount * sizeof(CasSha1Pair))) {
        return;
    }

    (void)QueryPerformanceCounter(&t1);
    const double ms = (freq > 0)
                          ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                             static_cast<double>(freq))
                          : 0.0;

    ctx.r13 = maxCasId;
    ctx.rip = kAddrCasCatSortResume;
    log::Info("LoadingFix: sorted cas.cat (%zu entries, %zu unique, maxCas=%u) in %.2f ms.",
              count,
              uniqueCount,
              maxCasId,
              ms);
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
        ru::state::SetOpaqueLoadingOverlayActive(false);
        // Force HideImmediate ([self + 0xC8] = 0.0f): removes the 300 ms post-load State 6 hold
        // after StreamingGateMgr has already finished and prevents %s_UiLoadingSp from unmounting
        // synchronously 300 ms into live gameplay.
        immediate = true;
    }
    return (*g_uiLoadingHideHook) ? g_uiLoadingHideHook->call<bool>(self, immediate) : false;
}

} // namespace

void InstallLoadingFix(bool fastLoading) {
    g_fastLoadingEnabled.store(fastLoading, std::memory_order_release);

    if (!fastLoading) {
        ru::state::SetLoadingBurstWindowActive(false);
        log::Info("LoadingFix: FastLoading is disabled; skipping loading speedups.");
        return;
    }

    if (!mem::IsMainExecutableRivalsX64()) {
        ru::state::SetLoadingBurstWindowActive(false);
        return;
    }

    if (g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    int installedGroupCount = 0;

    // Create CAS worker events before Group A hooks can activate the worker thread.
    if (g_casWakeEvent == nullptr) {
        g_casWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (g_casDrainedEvent == nullptr) {
        g_casDrainedEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (g_casWorkerExitedEvent == nullptr) {
        g_casWorkerExitedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    const bool fbThreadDtorOk =
        ru::hooks::VerifyFunctionPdata(kAddrFbThreadDtor, kAddrFbThreadDtorEnd, "LoadingFix(fb::Thread::dtor)", true) &&
        mem::IsMemoryReadable(kAddrFbThreadDtor, sizeof(kSigFbThreadDtor)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrFbThreadDtor), kSigFbThreadDtor, sizeof(kSigFbThreadDtor)) == 0;
    g_fbThreadDtorVerified.store(fbThreadDtorOk, std::memory_order_release);

    // ------------------------------------------------------------------------
    // Group A: CasBundleReadManager dedicated worker + streaming settings sync
    // ------------------------------------------------------------------------
    const bool turboGlobalsOk =
        mem::IsMemoryReadable(kAddrGetUiSystemRef, sizeof(kSigGetUiSystemRef)) &&
        mem::IsMemoryReadable(kAddrStreamingGateCheckRef, sizeof(kSigStreamingGateCheckRef)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrGetUiSystemRef), kSigGetUiSystemRef, sizeof(kSigGetUiSystemRef)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrStreamingGateCheckRef), kSigStreamingGateCheckRef, sizeof(kSigStreamingGateCheckRef)) == 0;
    g_turboGlobalsVerified.store(turboGlobalsOk, std::memory_order_release);

    const bool casAsyncHelpersOk =
        mem::IsMemoryReadable(kAddrCasStateTable, sizeof(uintptr_t) * static_cast<size_t>(kCasStateCount)) &&
        mem::IsMemoryReadable(kAddrCasPumpEpilogue, sizeof(kSigCasPumpEpilogue)) &&
        mem::IsMemoryReadable(kAddrCasReleaseDecompBufs, sizeof(kSigCasReleaseDecompBufs)) &&
        mem::IsMemoryReadable(kAddrCasDrainDeferred, sizeof(kSigCasDrainDeferred)) &&
        mem::IsMemoryReadable(kAddrFbThreadCtor, sizeof(kSigFbThreadCtor)) &&
        mem::IsMemoryReadable(kAddrJobHandleIsValid, sizeof(kSigJobHandleIsValid)) &&
        mem::IsMemoryReadable(kAddrJobHandleIsDone, sizeof(kSigJobHandleIsDone)) &&
        mem::IsMemoryReadable(kAddrJobManagerWaitForJob, sizeof(kSigJobManagerWaitForJob)) &&
        ru::hooks::VerifyFunctionPdata(kAddrCasReleaseDecompBufs, kAddrCasReleaseDecompBufsEnd, "LoadingFix(releaseDecompressBuffers)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrCasDrainDeferred, kAddrCasDrainDeferredEnd, "LoadingFix(drainDeferred)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrCasRetireMatchedBegin, kAddrCasRetireMatchedEnd, "LoadingFix(ResourceQueueShard::retireMatchedOp)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrFbThreadCtor, kAddrFbThreadCtorEnd, "LoadingFix(fb::Thread::ctor)", true) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrCasPumpEpilogue), kSigCasPumpEpilogue, sizeof(kSigCasPumpEpilogue)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrCasReleaseDecompBufs), kSigCasReleaseDecompBufs, sizeof(kSigCasReleaseDecompBufs)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrCasDrainDeferred), kSigCasDrainDeferred, sizeof(kSigCasDrainDeferred)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrFbThreadCtor), kSigFbThreadCtor, sizeof(kSigFbThreadCtor)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrJobHandleIsValid), kSigJobHandleIsValid, sizeof(kSigJobHandleIsValid)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrJobHandleIsDone), kSigJobHandleIsDone, sizeof(kSigJobHandleIsDone)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrJobManagerWaitForJob), kSigJobManagerWaitForJob, sizeof(kSigJobManagerWaitForJob)) == 0;

    if (turboGlobalsOk &&
        ru::hooks::VerifyFunctionPdata(kAddrCasBundleTurboLoop, kAddrCasBundleTurboLoopEnd, "LoadingFix(CasBundleTurboLoop)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrCasBundleUpdate, kAddrCasBundleUpdateEnd, "LoadingFix(CasBundleUpdate)", true) &&
        mem::IsMemoryReadable(kAddrCasBundleTurboLoop, sizeof(kSigCasBundleTurboLoop)) &&
        mem::IsMemoryReadable(kAddrCasBundleUpdate, sizeof(kSigCasBundleUpdate)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrCasBundleTurboLoop), kSigCasBundleTurboLoop, sizeof(kSigCasBundleTurboLoop)) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(kAddrCasBundleUpdate), kSigCasBundleUpdate, sizeof(kSigCasBundleUpdate)) == 0) {
        ru::hooks::HookTransaction txA;
        txA.SetDrainCounter(&g_activeHookCalls, 200);
        const bool baseOk =
            txA.AddInline(
                g_casBundleTurboLoopHook,
                kAddrCasBundleTurboLoop,
                reinterpret_cast<void*>(&Hooked_CasBundleTurboLoop),
                "LoadingFix(CasBundleTurboLoop)") &&
            txA.AddInline(
                g_casBundleUpdateHook,
                kAddrCasBundleUpdate,
                reinterpret_cast<void*>(&Hooked_CasBundleUpdate),
                "LoadingFix(CasBundleUpdate)");
        bool wakeOk = false;
        if (baseOk && casAsyncHelpersOk) {
            wakeOk =
                txA.AddInlineVerified(
                    g_areAllQueuesIdleHook,
                    kAddrAreAllQueuesIdle,
                    kAddrAreAllQueuesIdleEnd,
                    kSigAreAllQueuesIdle,
                    sizeof(kSigAreAllQueuesIdle),
                    reinterpret_cast<void*>(&Hooked_AreAllQueuesIdle),
                    "LoadingFix(ResourceManager::areAllQueuesIdle)",
                    true) &&
                txA.AddInlineVerified(
                    g_enqueueChunkReadOpHook,
                    kAddrEnqueueChunkReadOp,
                    kAddrEnqueueChunkReadOpEnd,
                    kSigEnqueueChunkReadOp,
                    sizeof(kSigEnqueueChunkReadOp),
                    reinterpret_cast<void*>(&Hooked_EnqueueChunkReadOp),
                    "LoadingFix(ChunkLoader::enqueueChunkReadOp)",
                    true) &&
                txA.AddInlineVerified(
                    g_endChunkReadHook,
                    kAddrEndChunkRead,
                    kAddrEndChunkReadEnd,
                    kSigEndChunkRead,
                    sizeof(kSigEndChunkRead),
                    reinterpret_cast<void*>(&Hooked_EndChunkRead),
                    "LoadingFix(ResourceManager_endChunkRead)",
                    true) &&
                txA.AddInlineVerified(
                    g_mountBundlesAsyncHook,
                    kAddrMountBundlesAsync,
                    kAddrMountBundlesAsyncEnd,
                    kSigMountBundlesAsync,
                    sizeof(kSigMountBundlesAsync),
                    reinterpret_cast<void*>(&Hooked_MountBundlesAsync),
                    "LoadingFix(ResourceManager::mountBundlesAsync)",
                    true) &&
                txA.AddInlineVerified(
                    g_acknowledgeEventHook,
                    kAddrAcknowledgeEvent,
                    kAddrAcknowledgeEventEnd,
                    kSigAcknowledgeEvent,
                    sizeof(kSigAcknowledgeEvent),
                    reinterpret_cast<void*>(&Hooked_AcknowledgeEvent),
                    "LoadingFix(ResourceCompartmentListener::acknowledgeEvent)",
                    true) &&
                txA.AddInlineVerified(
                    g_shutdownResourceMgrHook,
                    kAddrShutdownResourceManager,
                    kAddrShutdownResourceManagerEnd,
                    kSigShutdownResourceManager,
                    sizeof(kSigShutdownResourceManager),
                    reinterpret_cast<void*>(&Hooked_ShutdownResourceManager),
                    "LoadingFix(ResourceManager::shutdown)",
                    true) &&
                txA.AddMidVerified(
                    g_casRetireDirectWatermarkHook,
                    kAddrCasRetireDirectWatermarkMid,
                    kSigCasRetireDirectWatermark,
                    sizeof(kSigCasRetireDirectWatermark),
                    &OnCasRetireDirectWatermarkMid,
                    "LoadingFix(ResourceQueueShard::retireMatchedOpDirectWatermark)");
            if (!wakeOk) {
                log::Warn("LoadingFix: Async CAS wake hooks failed verification; falling back to per-frame turbo.");
                txA.Rollback();
                ru::hooks::HookTransaction txFallback;
                txFallback.SetDrainCounter(&g_activeHookCalls, 200);
                if (txFallback.AddInline(
                        g_casBundleTurboLoopHook,
                        kAddrCasBundleTurboLoop,
                        reinterpret_cast<void*>(&Hooked_CasBundleTurboLoop),
                        "LoadingFix(CasBundleTurboLoop)") &&
                    txFallback.AddInline(
                        g_casBundleUpdateHook,
                        kAddrCasBundleUpdate,
                        reinterpret_cast<void*>(&Hooked_CasBundleUpdate),
                        "LoadingFix(CasBundleUpdate)")) {
                    txFallback.Commit();
                    ++installedGroupCount;
                    const bool shouldTurbo = RefreshTurboSliceDecision();
                    SyncLoadingSettings(shouldTurbo, g_allowSparePoolFill.load(std::memory_order_acquire));
                } else {
                    ru::state::SetLoadingBurstWindowActive(false);
                }
            }
        }
        if (baseOk && (!casAsyncHelpersOk || wakeOk)) {
            txA.Commit();
            g_casAsyncHelpersVerified.store(wakeOk, std::memory_order_release);
            ++installedGroupCount;
            const bool shouldTurbo = RefreshTurboSliceDecision();
            SyncLoadingSettings(shouldTurbo, g_allowSparePoolFill.load(std::memory_order_acquire));
        } else if (!baseOk) {
            txA.Rollback();
            ru::state::SetLoadingBurstWindowActive(false);
            log::Warn("LoadingFix: Failed to hook CasBundleReadManager; rolled back.");
        }
    } else {
        ru::state::SetLoadingBurstWindowActive(false);
        log::Warn("LoadingFix: CasBundleReadManager .pdata or signature mismatch; skipping turbo worker speedup.");
    }

    // ------------------------------------------------------------------------
    // Group A2: LocalSocket-only PacketSocket + TimeSync fast-path
    // ------------------------------------------------------------------------
    bool localSyncInstalled = false;
    {
        ru::hooks::HookTransaction txNet;
        txNet.SetDrainCounter(&g_activeHookCalls, 200);
        if (txNet.AddInlineVerified(
                g_packetSocketUpdateHook,
                kAddrPacketSocketUpdate,
                kAddrPacketSocketUpdateEnd,
                kSigPacketSocketUpdate,
                sizeof(kSigPacketSocketUpdate),
                reinterpret_cast<void*>(&Hooked_PacketSocketUpdate),
                "LoadingFix(PacketSocket::update)",
                true) &&
            ru::hooks::VerifyPrologueBytes(
                kAddrStartTimeSync,
                kSigStartTimeSync,
                sizeof(kSigStartTimeSync),
                "LoadingFix(TransportConnectionPeer::startTimeSync)") &&
            txNet.AddInline(
                g_startTimeSyncHook,
                kAddrStartTimeSync,
                reinterpret_cast<void*>(&Hooked_StartTimeSync),
                "LoadingFix(TransportConnectionPeer::startTimeSync)") &&
            txNet.AddInlineVerified(
                g_updateClockSkewHook,
                kAddrUpdateClockSkewMedian,
                kAddrUpdateClockSkewMedianEnd,
                kSigUpdateClockSkewMedian,
                sizeof(kSigUpdateClockSkewMedian),
                reinterpret_cast<void*>(&Hooked_UpdateClockSkewMedian),
                "LoadingFix(TransportConnectionPeer::updateClockSkewMedian)",
                true)) {
            txNet.Commit();
            localSyncInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: LocalSocket-only PacketSocket + TimeSync fast-path armed (AllDrive UDP untouched).");
        } else {
            txNet.Rollback();
            log::Warn("LoadingFix: LocalSocket handshake fast-path verification failed; rolled back.");
        }
    }

    // ------------------------------------------------------------------------
    // Group A3: AsyncIoManager lost-wakeup + event-driven CAS completion wake
    // ------------------------------------------------------------------------
    bool asyncIoInstalled = false;
    if (ru::hooks::VerifyFunctionPdata(kAddrAsyncIoThreadLoopBegin, kAddrAsyncIoThreadLoopEnd, "LoadingFix(AsyncIoManager::ioThreadLoop)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrAsyncIoCloseChunkBegin, kAddrAsyncIoCloseChunkEnd, "LoadingFix(AsyncIoManager::closeChannelChunk)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrAsyncIoServiceChannel, kAddrAsyncIoServiceChannelEnd, "LoadingFix(AsyncIoManager::serviceChannel)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrEaConditionSignal, kAddrEaConditionSignalEnd, "LoadingFix(EA::Thread::Condition::Signal)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrEaConditionSignal, kSigEaConditionSignal, sizeof(kSigEaConditionSignal), "LoadingFix(EA::Thread::Condition::Signal)")) {
        ru::hooks::HookTransaction txIo;
        txIo.SetDrainCounter(&g_activeHookCalls, 200);
        if (txIo.AddMidVerified(
                g_asyncIoWaitCheckHook,
                kAddrAsyncIoWaitCheckMid,
                kSigAsyncIoWaitCheckMid,
                sizeof(kSigAsyncIoWaitCheckMid),
                &OnAsyncIoWaitCheckMid,
                "LoadingFix(AsyncIoManager::ioThreadLoopWait)") &&
            txIo.AddMidVerified(
                g_asyncIoCloseWakeHook,
                kAddrAsyncIoCloseUnlockMid,
                kSigAsyncIoCloseUnlockMid,
                sizeof(kSigAsyncIoCloseUnlockMid),
                &OnAsyncIoCloseWakeMid,
                "LoadingFix(AsyncIoManager::closeChannelWake)") &&
            txIo.AddInlineVerified(
                g_asyncIoServiceChannelHook,
                kAddrAsyncIoServiceChannel,
                kAddrAsyncIoServiceChannelEnd,
                kSigAsyncIoServiceChannel,
                sizeof(kSigAsyncIoServiceChannel),
                reinterpret_cast<void*>(&Hooked_AsyncIoServiceChannel),
                "LoadingFix(AsyncIoManager::serviceChannel)",
                true)) {
            txIo.Commit();
            asyncIoInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: AsyncIoManager lost-wakeup + event-driven CAS wake armed (wakeEvent=%d).",
                      g_casWakeEvent != nullptr ? 1 : 0);
        } else {
            txIo.Rollback();
            log::Warn("LoadingFix: AsyncIoManager hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: AsyncIoManager .pdata or signature mismatch; skipping lost-wakeup fixes.");
    }

    // ------------------------------------------------------------------------
    // Group A4: Pipelined Server SubLevel loading (lookahead + same-tick pops)
    // ------------------------------------------------------------------------
    bool subLevelPipelineInstalled = false;
    const bool reqSubLevelOk =
        ru::hooks::VerifyFunctionPdata(kAddrRequestSubLevel, kAddrRequestSubLevelEnd, "LoadingFix(ServerSubLevel::request)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrRequestSubLevel, kSigRequestSubLevel, sizeof(kSigRequestSubLevel), "LoadingFix(ServerSubLevel::request)");
    g_requestSubLevelVerified.store(reqSubLevelOk, std::memory_order_release);
    if (reqSubLevelOk &&
        ru::hooks::VerifyFunctionPdata(kAddrServerSubLevelStep, kAddrServerSubLevelStepEnd, "LoadingFix(ServerSubLevel::step)", true)) {
        ru::hooks::HookTransaction txSl;
        txSl.SetDrainCounter(&g_activeHookCalls, 200);
        if (txSl.AddInlineVerified(
                g_serverSubLevelStepHook,
                kAddrServerSubLevelStep,
                kAddrServerSubLevelStepEnd,
                kSigServerSubLevelStep,
                sizeof(kSigServerSubLevelStep),
                reinterpret_cast<void*>(&Hooked_ServerSubLevelStep),
                "LoadingFix(ServerSubLevel::step)",
                true)) {
            txSl.Commit();
            subLevelPipelineInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: Pipelined Server SubLevel loading armed (lookahead=%u, maxPop=%u).",
                      kSubLevelLookaheadLimit, kSubLevelMaxPopPerTick);
        } else {
            txSl.Rollback();
            log::Warn("LoadingFix: Server SubLevel step hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: Server SubLevel .pdata or signature mismatch; skipping SubLevel pipelining.");
    }

    // ------------------------------------------------------------------------
    // Group A5: Local-only ServerGameplayEntity sync countdown fast-path
    // ------------------------------------------------------------------------
    bool serverSyncFastInstalled = false;
    if (ru::hooks::VerifyFunctionPdata(
            kAddrServerSyncEnterBegin,
            kAddrServerSyncEnterEnd,
            "LoadingFix(ServerGameplayEntity::onEnterSyncState)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrServerSyncAdd5,
            kSigServerSyncAdd5,
            sizeof(kSigServerSyncAdd5),
            "LoadingFix(ServerGameplayEntity::syncAdd5)")) {
        ru::hooks::HookTransaction txSync;
        txSync.SetDrainCounter(&g_activeHookCalls, 200);
        if (txSync.AddMidVerified(
                g_serverSyncDeadlineHook,
                kAddrServerSyncDeadlineMid,
                kSigServerSyncDeadlineMid,
                sizeof(kSigServerSyncDeadlineMid),
                &OnServerSyncDeadlineMid,
                "LoadingFix(ServerGameplayEntity::syncDeadline)")) {
            txSync.Commit();
            serverSyncFastInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: Local-only ServerGameplayEntity sync countdown fast-path armed (5.0s -> 0.05s; remote MP untouched).");
        } else {
            txSync.Rollback();
            log::Warn("LoadingFix: ServerGameplayEntity sync countdown hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: ServerGameplayEntity::onEnterSyncState .pdata or signature mismatch; skipping sync fast-path.");
    }

    // ------------------------------------------------------------------------
    // Group A6: Local-only handshake pump on Main::waitForServerJob
    // ------------------------------------------------------------------------
    bool handshakePumpInstalled = false;
    const bool handshakePumpHelpersOk =
        ru::hooks::VerifyPrologueBytes(
            kAddrGameContextSetThread,
            kSigGameContextSetThread,
            sizeof(kSigGameContextSetThread),
            "LoadingFix(GameContext::setCurrentThreadContext)") &&
        ru::hooks::VerifyFunctionPdata(
            kAddrEnginePeerUpdate,
            kAddrEnginePeerUpdateEnd,
            "LoadingFix(EnginePeer::update)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrEnginePeerUpdate,
            kSigEnginePeerUpdate,
            sizeof(kSigEnginePeerUpdate),
            "LoadingFix(EnginePeer::update)") &&
        ru::hooks::VerifyFunctionPdata(
            kAddrEnginePeerRecv,
            kAddrEnginePeerRecvEnd,
            "LoadingFix(EnginePeer::receivePackets)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrEnginePeerRecv,
            kSigEnginePeerRecv,
            sizeof(kSigEnginePeerRecv),
            "LoadingFix(EnginePeer::receivePackets)") &&
        ru::hooks::VerifyFunctionPdata(
            kAddrEnginePeerSendPulse,
            kAddrEnginePeerSendPulseEnd,
            "LoadingFix(EnginePeer::sendPulse)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrEnginePeerSendPulse,
            kSigEnginePeerSendPulse,
            sizeof(kSigEnginePeerSendPulse),
            "LoadingFix(EnginePeer::sendPulse)");
    g_handshakePumpHelpersVerified.store(handshakePumpHelpersOk, std::memory_order_release);
    if (handshakePumpHelpersOk) {
        ru::hooks::HookTransaction txPump;
        txPump.SetDrainCounter(&g_activeHookCalls, 200);
        if (txPump.AddInlineVerified(
                g_mainWaitForServerJobHook,
                kAddrMainWaitForServerJob,
                kAddrMainWaitForServerJobEnd,
                kSigMainWaitForServerJob,
                sizeof(kSigMainWaitForServerJob),
                reinterpret_cast<void*>(&Hooked_MainWaitForServerJob),
                "LoadingFix(Main::waitForServerJob)",
                true)) {
            txPump.Commit();
            handshakePumpInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: Local-only handshake pump armed on Main::waitForServerJob (maxRounds=%u).",
                      kMaxLocalHandshakePumpRounds);
        } else {
            txPump.Rollback();
            log::Warn("LoadingFix: Main::waitForServerJob hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: Handshake pump helper verification failed; skipping local handshake pump.");
    }

    // ------------------------------------------------------------------------
    // Group B: Synchronous bundle-load Thread::sleep OS quantum unstall
    // ------------------------------------------------------------------------
    uint16_t validPollMask  = 0;
    size_t   validPollCount = 0;
    for (size_t i = 0; i < std::size(kSyncPollSites); ++i) {
        if (mem::IsMemoryReadable(kSyncPollSites[i].movInsnAddr, sizeof(kSyncPollSites[i].expectedBytes)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kSyncPollSites[i].movInsnAddr),
                kSyncPollSites[i].expectedBytes,
                sizeof(kSyncPollSites[i].expectedBytes)) == 0) {
            validPollMask = static_cast<uint16_t>(validPollMask | static_cast<uint16_t>(1U << i));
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
        log::Warn("LoadingFix: Thread::sleep or sync-poll signature mismatch (sites=%zu/%zu); skipping poll speedup.",
                  validPollCount,
                  std::size(kSyncPollSites));
    }

    // ------------------------------------------------------------------------
    // Group B2: Decoupled Mode 0 loading (uncapped ticks, 60 FPS Present cap)
    // ------------------------------------------------------------------------
    bool mode0FastInstalled = false;
    if (ru::hooks::VerifyFunctionPdata(kAddrGameTimeTick, kAddrGameTimeTickEnd, "LoadingFix(GameTime::tick)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrGameRendererRender, kAddrGameRendererRenderEnd, "LoadingFix(GameRenderer::render)", true) &&
        ru::hooks::VerifyFunctionPdata(kAddrDx11PresentScreens, kAddrDx11PresentScreensEnd, "LoadingFix(Dx11RenderDevice::presentScreens)", true)) {
        ru::hooks::HookTransaction txM0;
        txM0.SetDrainCounter(&g_activeHookCalls, 200);
        if (txM0.AddMidVerified(
                g_gameTimeMode0WaitHook,
                kAddrGameTimeMode0Wait,
                kSigGameTimeMode0Wait,
                sizeof(kSigGameTimeMode0Wait),
                &OnGameTimeMode0WaitMid,
                "LoadingFix(GameTime::tick Mode 0 uncap)") &&
            txM0.AddMidVerified(
                g_gameRendererDrawGateHook,
                kAddrGameRendererDrawGateMid,
                kSigGameRendererDrawGate,
                sizeof(kSigGameRendererDrawGate),
                &OnGameRendererDrawGateMid,
                "LoadingFix(GameRenderer::render Mode 0 draw gate)") &&
            txM0.AddMidVerified(
                g_presentScreensCheckHook,
                kAddrPresentScreensCheck,
                kSigPresentScreensCheck,
                sizeof(kSigPresentScreensCheck),
                &OnPresentScreensCheckMid,
                "LoadingFix(Dx11RenderDevice::presentScreens Mode 0 60 FPS cap)")) {
            txM0.Commit();
            g_mode0DrawGateInstalled.store(true, std::memory_order_release);
            mode0FastInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: Decoupled Mode 0 loading armed (uncapped ticks, 60 FPS draw+Present cap).");
        } else {
            txM0.Rollback();
            log::Warn("LoadingFix: Mode 0 decoupled loading hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: Mode 0 .pdata mismatch; skipping decoupled loading speedup.");
    }

    // ------------------------------------------------------------------------
    // Group B3: FileSuperBundleManager::updateConfig O(N log N) cas.cat sort
    // ------------------------------------------------------------------------
    bool casCatSortInstalled = false;
    if (ru::hooks::VerifyFunctionPdata(kAddrUpdateConfig, kAddrUpdateConfigEnd, "LoadingFix(FileSuperBundleManager::updateConfig)", true)) {
        ru::hooks::HookTransaction txCat;
        txCat.SetDrainCounter(&g_activeHookCalls, 200);
        if (txCat.AddMidVerified(
                g_casCatSortHook,
                kAddrCasCatSortMid,
                kSigCasCatSortMid,
                sizeof(kSigCasCatSortMid),
                &OnCasCatSortMid,
                "LoadingFix(cas.cat O(N log N) sort)")) {
            txCat.Commit();
            casCatSortInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: O(N log N) cas.cat SHA-1 index sort armed at 0x%llX.",
                      static_cast<unsigned long long>(kAddrCasCatSortMid));
        } else {
            txCat.Rollback();
            log::Warn("LoadingFix: cas.cat sort hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: updateConfig .pdata mismatch; skipping cas.cat sort speedup.");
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

    // ------------------------------------------------------------------------
    // Group C2: UiLoadingScreen LoadingScreenHost bundle cache
    // ------------------------------------------------------------------------
    bool hostCacheInstalled = false;
    const bool unmountCompAsyncOk =
        ru::hooks::VerifyFunctionPdata(
            kAddrUnmountCompartmentAsync,
            kAddrUnmountCompartmentAsyncEnd,
            "LoadingFix(ResourceManager::unmountCompartmentAsync)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrUnmountCompartmentAsync,
            kSigUnmountCompartmentAsync,
            sizeof(kSigUnmountCompartmentAsync),
            "LoadingFix(ResourceManager::unmountCompartmentAsync)");
    g_unmountCompAsyncVerified.store(unmountCompAsyncOk, std::memory_order_release);
    if (unmountCompAsyncOk) {
        ru::hooks::HookTransaction txC2;
        txC2.SetDrainCounter(&g_activeHookCalls, 200);
        if (txC2.AddInlineVerified(
                g_uiLoadingUpdateHook,
                kAddrUiLoadingUpdate,
                kAddrUiLoadingUpdateEnd,
                kSigUiLoadingUpdate,
                sizeof(kSigUiLoadingUpdate),
                reinterpret_cast<void*>(&Hooked_UiLoadingUpdate),
                "LoadingFix(UiLoadingScreen::update)",
                true) &&
            txC2.AddMidVerified(
                g_uiLoadingUnmountMidHook,
                kAddrUiLoadingUnmountMid,
                kSigUiLoadingUnmountMid,
                sizeof(kSigUiLoadingUnmountMid),
                &OnUiLoadingUnmountMid,
                "LoadingFix(UiLoadingScreen::unmountSkip)") &&
            txC2.AddInlineVerified(
                g_uiLoadingFlushUnmountHook,
                kAddrUiLoadingFlushUnmount,
                kAddrUiLoadingFlushUnmountEnd,
                kSigUiLoadingFlushUnmount,
                sizeof(kSigUiLoadingFlushUnmount),
                reinterpret_cast<void*>(&Hooked_UiLoadingFlushUnmount),
                "LoadingFix(UiLoadingScreen::flushAndUnmount)",
                true) &&
            txC2.AddInlineVerified(
                g_clientUnloadLevelHook,
                kAddrClientUnloadLevel,
                kAddrClientUnloadLevelEnd,
                kSigClientUnloadLevel,
                sizeof(kSigClientUnloadLevel),
                reinterpret_cast<void*>(&Hooked_ClientUnloadLevel),
                "LoadingFix(Client::unloadLevel)",
                true)) {
            txC2.Commit();
            hostCacheInstalled = true;
            ++installedGroupCount;
            log::Info("LoadingFix: UiLoadingScreen LoadingScreenHost bundle cache armed.");
        } else {
            txC2.Rollback();
            log::Warn("LoadingFix: UiLoadingScreen host cache hook verification failed; rolled back.");
        }
    } else {
        log::Warn("LoadingFix: unmountCompartmentAsync verification failed; skipping LoadingScreenHost cache.");
    }

    if (installedGroupCount == 0) {
        g_hooksInstalled.store(false, std::memory_order_release);
    }

    log::Info(
        "LoadingFix: Installed %d/11 fast-loading hook groups (CasAsync=%d, LocalSync=%d, HandshakePump=%d, AsyncIo=%d, SubLevelPipe=%d, ServerSync=%d, Mode0Fast=%d, CasCatSort=%d, SyncSleep=0x%llX [%zu/%zu sites], UiHold=0x%llX/0x%llX, HostCache=%d).",
        installedGroupCount,
        g_casAsyncHelpersVerified.load(std::memory_order_acquire) ? 1 : 0,
        localSyncInstalled ? 1 : 0,
        handshakePumpInstalled ? 1 : 0,
        asyncIoInstalled ? 1 : 0,
        subLevelPipelineInstalled ? 1 : 0,
        serverSyncFastInstalled ? 1 : 0,
        mode0FastInstalled ? 1 : 0,
        casCatSortInstalled ? 1 : 0,
        static_cast<unsigned long long>(kAddrThreadSleep),
        validPollCount,
        std::size(kSyncPollSites),
        static_cast<unsigned long long>(kAddrUiLoadingShow),
        static_cast<unsigned long long>(kAddrUiLoadingHide),
        hostCacheInstalled ? 1 : 0);
}

} // namespace ru::gameplay
