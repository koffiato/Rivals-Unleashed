// SPDX-License-Identifier: MIT
#include "gameplay/IntroSkipFix.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SehMemory.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

namespace ru::gameplay {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Vtables, Offsets & Signatures
// ============================================================================

// Target FrontEnd startup movie assets in Data/Win32/Levels/FrontEnd/FrontEnd.sb
// (levels/frontend/highqualitysplashflow/layer0_highqualitysplashflow_schematic).
// All Career/tutorial/story/vehicle-reveal cutscenes reside in HP2.sb under
// UI/Video/Tutorials/*, UI/Video/Story_Cutscene/*, UI/Video/VehicleReveals/*,
// UI/Video/FactionChange*_G4 and are strictly untouched.
constexpr const char* kMovieBootLogo = "UI/Bootflow/Rivals_Logo_Boot_Flow_G4";
constexpr const char* kMovieLogoLoop = "UI/Bootflow/Rivals_Logo_Loop_G4";
constexpr const char* kMovieGameIntro = "UI/Video/Game_Intro/Game_Intro_1088";

enum class IntroMovieKind : uint8_t {
    Other = 0,
    BootLogo,  // 8e4f36f8-1712-4d45-8396-8f964adc3858 (Repeat=0, vanilla AllowSkip=0)
    LogoLoop,  // 87ccd7fc-a061-437c-b12b-5c66f55d5c29 (Title background loop, Repeat=1 — NEVER skip!)
    GameIntro, // e48a0788-a79b-4186-bbbe-b6e94c275f50 (New-save opening intro, Repeat=0)
};

// Frostbite DJB2 event hashes on PlayVideoEntityData / ClientPlayVideoEntity
constexpr uint32_t kEventPlay        = 0x7C8AA301u; // "Play"
constexpr uint32_t kEventSkip        = 0x7C8A12E4u; // "Skip"
constexpr uint32_t kEventOnStarted        = 0xAA90C040u; // "OnStarted"
constexpr uint32_t kEventOnMovieDone      = 0x5F7A2F17u; // "OnMovieDone"
constexpr uint32_t kEventEnable           = 0x8BA423E4u; // "Enable" (UIScreenRenderEntityData)
constexpr uint32_t kEventSkipAttractOut   = 0xBCB68BC6u; // HighQualitySplashFlow native AttractScreen bypass

// Verified SplashFlow & AttractScreen DataContainer vtables & offsets (NFS14.exe v1.4.0.0 x64)
constexpr uintptr_t kVtableInterfaceDescriptorData  = 0x141419AC8ULL;
constexpr uintptr_t kVtableDelayEntityData          = 0x14141A398ULL;
constexpr uintptr_t kVtablePlayVideoEntityData      = 0x14148F510ULL;
constexpr uintptr_t kVtableUIScreenRenderEntityData = 0x1414AB838ULL;
constexpr size_t    kOffSubWorldInterface           = 0x28ULL; // DataBusData::Interface
constexpr size_t    kOffEntityBusEventConnections   = 0x38ULL; // EntityBusData::EventConnections
constexpr size_t    kOffObjectBlueprintObject       = 0x40ULL; // UIWidgetBlueprint::Object
constexpr size_t    kOffWidgetEntityComponents      = 0x30ULL; // UIWidgetEntityData::Components
constexpr size_t    kOffDelayEntityDelay            = 0x18ULL; // DelayEntityData::Delay (float, vanilla 4.0f)
constexpr size_t    kOffDelayEntityAutoStart        = 0x20ULL; // DelayEntityData::AutoStart (bool, 1 on Inst #14)
constexpr float     kVanillaAttractDelaySec         = 4.0f;

struct SplashEventConnectionView {
    uintptr_t source;
    uintptr_t target;
    uint32_t  sourceEventId;
    uint32_t  targetEventId;
    uint32_t  targetType;
    uint32_t  reserved;
};
static_assert(sizeof(SplashEventConnectionView) == 0x20, "Wrong EventConnection stride!");

// UISystem base vtable (0x141454A00) & RaceUISystem derived vtable (0x14152BB70, live *0x141D09F10)
constexpr uintptr_t kVtableUISystem                 = 0x141454A00ULL;
constexpr uintptr_t kExpectedUISystemSlot0          = 0x140236500ULL;
constexpr uintptr_t kExpectedUISystemAllocSlot      = 0x140353AA0ULL; // vt[+0x1B8]
constexpr uintptr_t kVtableSlotUISystemAlloc        = 0x141454BB8ULL;
constexpr uintptr_t kVtableSlotUISystemUpdate       = 0x141454BF8ULL; // vt[+0x1F8]
constexpr uintptr_t kAddrUISystemUpdate             = 0x140359FD0ULL;
constexpr uintptr_t kAddrUISystemUpdateEnd          = 0x14035A731ULL;

constexpr uintptr_t kVtableRaceUISystem             = 0x14152BB70ULL;
constexpr uintptr_t kVtableSlotRaceUISystemAlloc    = 0x14152BD28ULL; // vt[+0x1B8]
constexpr uintptr_t kVtableSlotRaceUISystemUpdate   = 0x14152BD68ULL; // vt[+0x1F8]
constexpr uintptr_t kAddrRaceUISystemUpdate         = 0x1407B2540ULL; // calls 0x140359FD0 @ 0x1407B256D
constexpr uintptr_t kAddrRaceUISystemUpdateEnd      = 0x1407B2820ULL;

// ClientPlayVideoEntity primary vtable (0x141454D10)
constexpr uintptr_t kVtableClientPlayVideo        = 0x141454D10ULL;
constexpr uintptr_t kExpectedPlayVideoGetType     = 0x140353ED0ULL;
constexpr uintptr_t kVtableSlotPlayVideoEvent     = 0x141454D38ULL; // vt[5]  (+0x28)
constexpr uintptr_t kVtableSlotPlayVideoDtor      = 0x141454D50ULL; // vt[8]  (+0x40, scalar deleting dtor)
constexpr uintptr_t kVtableSlotPlayVideoOnDeinit  = 0x141454D90ULL; // vt[16] (+0x80)

constexpr uintptr_t kAddrPlayVideoEvent           = 0x1403534C0ULL;
constexpr uintptr_t kAddrPlayVideoEventEnd        = 0x14035350BULL;
constexpr uintptr_t kAddrPlayVideoDtor            = 0x1409B6B00ULL;
constexpr uintptr_t kAddrPlayVideoDtorEnd         = 0x1409B6B2FULL;
constexpr uintptr_t kAddrPlayVideoOnDeinit        = 0x1403555C0ULL;
constexpr uintptr_t kAddrPlayVideoOnDeinitEnd     = 0x1403556D8ULL;

// ClientPlayVideoEntity MessageListener subobject vtable at entity+0x30 (0x141454DC0)
constexpr uintptr_t kVtablePlayVideoListener      = 0x141454DC0ULL;
constexpr uintptr_t kVtableSlotPlayVideoOnMessage = 0x141454DC0ULL; // vt[0] (+0x00)
constexpr uintptr_t kAddrPlayVideoOnMessage       = 0x140355C70ULL;
constexpr uintptr_t kAddrPlayVideoOnMessageEnd    = 0x140355D2CULL;

// ClientPlayVideoEntity EntityCreator vtable (0x141454DD0, registered @ 0x1411F8A44)
constexpr uintptr_t kVtablePlayVideoCreator       = 0x141454DD0ULL;
constexpr uintptr_t kExpectedCreatorSlot0         = 0x1403CFB90ULL;
constexpr uintptr_t kVtableSlotPlayVideoCreate    = 0x141454DD8ULL; // vt[1] (+0x08)
constexpr uintptr_t kAddrPlayVideoCreate          = 0x140352470ULL;
constexpr uintptr_t kAddrPlayVideoCreateEnd       = 0x140352539ULL;

// Engine helper functions called directly (verified .pdata + prologues)
constexpr uintptr_t kAddrEntityFireEvent          = 0x140240550ULL;
constexpr uintptr_t kAddrEntityFireEventEnd       = 0x140240603ULL;
constexpr uintptr_t kAddrPlayVideoPlay            = 0x140357F90ULL;
constexpr uintptr_t kAddrPlayVideoPlayEnd         = 0x14035835BULL;

// Verified ClientPresenceEntity startup Blaze sign-in bypass addresses in NFS14.exe v1.4.0.0 x64:
// - ClientPresenceEntity vtable: 0x14154C910 (slot[0] = 0x14085E470 getType -> ClassInfo 0x141FAB080, slot[5] @ 0x14154C938 = 0x14085CA70 event)
// - Native SkipSignIn (0x018A8B10) handler inside ClientPresenceEntity::event: 0x14085CC2A..0x14085CC5A (48 bytes)
// - OnlineManager::getInstance = 0x140842B30, OnlineManager::onSkipSignIn = 0x1408546B0
constexpr uintptr_t kVtableClientPresence          = 0x14154C910ULL;
constexpr uintptr_t kVtableSlotClientPresenceEvent = 0x14154C938ULL;
constexpr uintptr_t kExpectedClientPresenceGetType = 0x14085E470ULL;
constexpr uintptr_t kExpectedClientPresenceEvent   = 0x14085CA70ULL;
constexpr uintptr_t kAddrClientPresenceSkipBlock   = 0x14085CC2AULL;
constexpr uintptr_t kAddrGetOnlineManager          = 0x140842B30ULL;
constexpr uintptr_t kAddrOnlineManagerOnSkipSignIn = 0x1408546B0ULL;

constexpr uint32_t kEventIdBootSignIn      = 0xC7C3EA71U; // "SignIn" (FrontEnd auto-boot only; Hideout menu uses 0x83CE4262 "SignInMenu")
constexpr uint32_t kEventIdSignInSucceeded = 0xB7EAD0D2U; // "SignInSucceeded" (destroys AttractScreen immediately & pulses layer7_dlccheck once)
constexpr uintptr_t kAddrVideoSlotStopAndDone     = 0x1403597C0ULL;
constexpr uintptr_t kAddrVideoSlotStopAndDoneEnd  = 0x140359977ULL;
constexpr uintptr_t kAddrVideoSlotUpdate          = 0x14035A740ULL;
constexpr uintptr_t kAddrVideoSlotUpdateEnd       = 0x14035A7DCULL;
constexpr uintptr_t kAddrVideoSlotRender          = 0x1403531A0ULL;
constexpr uintptr_t kAddrVideoSlotRenderEnd       = 0x140353227ULL;
constexpr uintptr_t kAddrVideoSlotQueuePlay       = 0x140356120ULL;
constexpr uintptr_t kAddrVideoSlotQueuePlayEnd    = 0x140356351ULL;

// Video teardown shutdown UAF fix (Client::~Client 0x140277489 -> MovieSubsystem::~MovieSubsystem):
// MoviePlayer::stop (0x1404C9F10) always passes async=true to MoviePlayer2::stop (0x140B99420) and
// queues a MovieAsyncUnloader (freed via 0x1404C7730 after 3 pumped frames). During exit
// ([0x141A7A134] != 0), Main::update has already stopped pumping messages, so MovieSubsystem::dtor
// (0x1404C7FE0) and SoundManager teardown free MovieFbmFileSystem/AudioCore under the live decode thread.
constexpr uintptr_t kGlobalGameShutdownFlag       = 0x141A7A134ULL;
constexpr uintptr_t kAddrMoviePlayerStopStart     = 0x1404C9F10ULL;
constexpr uintptr_t kAddrMoviePlayerStopEnd       = 0x1404CA05CULL;
constexpr uintptr_t kAddrMoviePlayerStopAsyncSite = 0x1404C9FF2ULL;
constexpr uintptr_t kAddrMoviePlayerStopCallSite  = 0x1404C9FF8ULL;
constexpr uintptr_t kAddrMovieAsyncUnloaderFree   = 0x1404C7730ULL;
constexpr uintptr_t kAddrMovieAsyncUnloaderFreeEnd = 0x1404C7764ULL;
constexpr uintptr_t kAddrMovieSubsystemDtor       = 0x1404C7FE0ULL;
constexpr uintptr_t kAddrMovieSubsystemDtorEnd    = 0x1404C8084ULL;
constexpr uintptr_t kAddrMoviePlayer2Stop         = 0x140B99420ULL;
constexpr uintptr_t kAddrMoviePlayer2StopEnd      = 0x140B9947AULL;

// Verified NFS14.exe v1.4.0.0 x64 MoviePlayer2::selectCurrentFrame (.pdata 0x140B99910..0x140B99C31).
// At 0x140B999D4, EA's 30 FPS anti-stutter hack increments targetFrame whenever it matches
// m_lastTargetFrameIndex (`if (targetFrame == prev) targetFrame++`). Above 30 FPS, consecutive
// render frames fall in the same 33.3 ms video bucket and repeatedly trigger +1, causing 1-2-1-2
// frame cadence judder and 16.7-50 ms video lead ahead of audio. Changing `jne +9` (0x75) at
// 0x140B999D6 to `jmp +9` (0xEB) keeps frame selection strictly locked to the audio/QPC clock.
constexpr uintptr_t kAddrMovieSelectCurrentFrame    = 0x140B99910ULL;
constexpr uintptr_t kAddrMovieSelectCurrentFrameEnd = 0x140B99C31ULL;
constexpr uintptr_t kAddrMovieCadenceBumpSite       = 0x140B999D4ULL;
constexpr uintptr_t kAddrMovieCadenceBumpJcc        = 0x140B999D6ULL;
constexpr uint8_t kSigMovieSelectCurrentFrame[16] = {
    0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x40,
};
constexpr uint8_t kExpectedMovieCadenceBump[13] = {
    0x3B, 0xC8,                         // cmp ecx, eax
    0x75, 0x09,                         // jne 0x140B999E1
    0x8D, 0x41, 0x01,                   // lea eax, [rcx + 1]
    0x89, 0x87, 0x20, 0x04, 0x00, 0x00, // mov [rdi + 0x420], eax
};
constexpr uint8_t kExpectedMovieCadenceJne[1] = { 0x75 };
constexpr uint8_t kPatchedMovieCadenceJmp[1]  = { 0xEB };

// Verified NFS14.exe v1.4.0.0 x64 Blaze::QosManager::qosCallback (.pdata 0x140F42B70..0x140F42F36, NFS-HIGH-15).
// At 0x140F42BAC, `or eax, 0x10` (83 C8 10) is a bitwise-OR typo for `test al, 0x10` (`if (flags & QOSAPI_STATFL_CONTACTED)`),
// making ZF always 0 and forcing QosApiStatus('extn') on failed/uncontacted probes, corrupting the cached external IP/port.
// `eax` is dead on both taken (0x140F42C58 reloads `[rsi+0x10]`) and fallthrough (0x140F42BC2 reloads `[rdx]`) paths.
constexpr uintptr_t kAddrBlazeQosCallback       = 0x140F42B70ULL;
constexpr uintptr_t kAddrBlazeQosCallbackEnd    = 0x140F42F36ULL;
constexpr uintptr_t kAddrBlazeQosCheckContext   = 0x140F42BA6ULL;
constexpr uintptr_t kAddrBlazeQosOrPatchSite    = 0x140F42BACULL;
constexpr uint8_t kSigBlazeQosCallback[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60,
};
constexpr uint8_t kExpectedBlazeQosCheckContext[15] = {
    0x8B, 0x42, 0x10,                         // mov eax, dword ptr [rdx + 0x10]
    0x45, 0x33, 0xF6,                         // xor r14d, r14d
    0x83, 0xC8, 0x10,                         // or  eax, 0x10 (buggy bitwise OR)
    0x0F, 0x84, 0xA3, 0x00, 0x00, 0x00,       // je  0x140F42C58
};
constexpr uint8_t kExpectedBlazeQosOrBytes[3]   = { 0x83, 0xC8, 0x10 }; // or eax, 0x10
constexpr uint8_t kPatchedBlazeQosTestBytes[3]  = { 0xA8, 0x10, 0x90 }; // test al, 0x10; nop

// Verified NFS14.exe v1.4.0.0 x64 Blaze::Xml2Decoder::startElement (.pdata 0x140FA14C0..0x140FA1C33, NFS-CRIT-09).
// Xml2Decoder embeds a 32-entry mStateStack[32] (0x38B each at [xmlCallback+0x4B0]) and int32 mStateDepth at
// [xmlCallback+0xBB0]. startElement increments mStateDepth and writes mStateStack[mStateDepth] without bounds checks,
// overflowing past the 0xBE0B Xml2Decoder heap object on >= 32 nested XML tags.
constexpr uintptr_t kAddrBlazeXmlStartElement    = 0x140FA14C0ULL;
constexpr uintptr_t kAddrBlazeXmlStartElementEnd = 0x140FA1C33ULL;
constexpr uint8_t kSigBlazeXmlStartElement[16] = {
    0x48, 0x8B, 0xC4, 0x4C, 0x89, 0x48, 0x20, 0x4C,
    0x89, 0x40, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54,
};

// Verified NFS14.exe v1.4.0.0 x64 DirtySDK::QosApiParseFirewallResponse chunk2 (.pdata 0x140FDB0C0..0x140FDB126, NFS-CRIT-10).
// Parses <numinterfaces> into [req+0x1138] and loops writing 32-bit IPs (+0x113C) and 16-bit ports (+0x1144) into
// 2-element arrays inside the 0x1158B QosApiHttpRequest heap allocation without bounding numinterfaces to [0..2].
// Hook placed at branch target 0x140FDB0E6 (64B clear to 0x140FDB126) immediately after storing numinterfaces.
constexpr uintptr_t kAddrQosFwChunkBegin      = 0x140FDB0C0ULL;
constexpr uintptr_t kAddrQosFwChunkEnd        = 0x140FDB126ULL;
constexpr uintptr_t kAddrQosFwNumIfSite       = 0x140FDB0E6ULL;
constexpr uint8_t kSigQosFwNumIfSite[15] = {
    0x48, 0x8D, 0x15, 0x2B, 0x3E, 0x73, 0x00, // lea rdx, [rip + 0x733e2b]
    0x49, 0x8B, 0xCE,                         // mov rcx, r14
    0x48, 0x89, 0x74, 0x24, 0x68,             // mov qword ptr [rsp + 0x68], rsi
};

// Verified NFS14.exe v1.4.0.0 x64 Blaze::HttpProtocolUtil::getContentTypeFromMimeType (.pdata 0x140F9D7D0..0x140F9D890, NFS-MED-16).
// At 0x140F9D829, `mov r8d, 0x17` compares 23 bytes against 17-byte "application/heat;" (0x141705A70); should be 0x11 (17).
constexpr uintptr_t kAddrBlazeMimeFnBegin    = 0x140F9D7D0ULL;
constexpr uintptr_t kAddrBlazeMimeFnEnd      = 0x140F9D890ULL;
constexpr uintptr_t kAddrBlazeMimeHeatCtx    = 0x140F9D822ULL;
constexpr uintptr_t kAddrBlazeMimeHeatLen    = 0x140F9D82BULL;
constexpr uint8_t kSigBlazeMimeFn[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0x48, 0x85, 0xC9, 0x0F, 0x84, 0xA3, 0x00,
};
constexpr uint8_t kExpectedBlazeMimeHeatCtx[16] = {
    0x48, 0x8D, 0x15, 0x47, 0x82, 0x76, 0x00, // lea rdx, [rip + 0x768247] ("application/heat;")
    0x41, 0xB8, 0x17, 0x00, 0x00, 0x00,       // mov r8d, 0x17 (typo for 0x11)
    0x48, 0x8B, 0xCB,                         // mov rcx, rbx
};
constexpr uint8_t kExpectedBlazeMimeLenByte[1] = { 0x17 };
constexpr uint8_t kPatchedBlazeMimeLenByte[1]  = { 0x11 };

// Verified NFS14.exe v1.4.0.0 x64 EA::XML::XmlReader hang & crash sites (NFS-HIGH-16, NFS-HIGH-17):
// - ParseProcessingInstruction (.pdata 0x1410FFE28..0x1411000F6):
//   - 0x1410FFE70 (115B clear): EOF inside `<?xml ... ?>` loops forever because IsNameStartChar(-1)==0 -> SkipWS -> jmp loop
//   - 0x1410FFEF8 (49B clear): missing '=' jumps to 0x1411000B9 (SkipWS -> jmp loop without advancing)
//   - 0x1410FFF15 (20B clear): missing quote jumps to 0x1411000B1 (SkipWS -> jmp loop without advancing)
// - ParseDoctype internal subset (.pdata 0x1410FF1C9..0x1410FF3A6):
//   - 0x1410FF1C9 (23B clear): unexpected char != '<' && != ']' loops back to 0x1410FF170 forever
// - CreateInputStream (.pdata 0x1410FE619..0x1410FE69F) & PushInputBuffer (.pdata 0x141100430..0x1411004D6):
//   - 0x1410FE640 (20B clear): unchecked Alloc() NULL passed to memcpy
//   - 0x141100488 (26B clear): unsupported encoding (0x2A7C0004) returns non-NULL stream with uninit mDecoderFn (+0x10)
constexpr uintptr_t kAddrXmlPiBegin         = 0x1410FFE28ULL;
constexpr uintptr_t kAddrXmlPiEnd           = 0x1411000F6ULL;
constexpr uintptr_t kAddrXmlPiLoopEofSite   = 0x1410FFE70ULL;
constexpr uintptr_t kAddrXmlPiEqSite        = 0x1410FFEF8ULL;
constexpr uintptr_t kAddrXmlPiQuoteSite     = 0x1410FFF15ULL;
constexpr uintptr_t kAddrXmlPiFailExit      = 0x1411000D3ULL;

constexpr uintptr_t kAddrXmlDtdChunkBegin   = 0x1410FF1C9ULL;
constexpr uintptr_t kAddrXmlDtdChunkEnd     = 0x1410FF3A6ULL;
constexpr uintptr_t kAddrXmlDtdCloseSite    = 0x1410FF1C9ULL;
constexpr uintptr_t kAddrXmlDtdFailExit     = 0x1410FF1B2ULL;

constexpr uintptr_t kAddrXmlCreateChunkBegin = 0x1410FE619ULL;
constexpr uintptr_t kAddrXmlCreateChunkEnd   = 0x1410FE69FULL;
constexpr uintptr_t kAddrXmlCreateAllocSite  = 0x1410FE640ULL;
constexpr uintptr_t kAddrXmlCreateRetExit    = 0x1410FE6F6ULL;

constexpr uintptr_t kAddrXmlPushBegin        = 0x141100430ULL;
constexpr uintptr_t kAddrXmlPushEnd          = 0x1411004D6ULL;
constexpr uintptr_t kAddrXmlPushAfterCreate  = 0x141100488ULL;

constexpr uint8_t kSigXmlPiLoopEof[16] = {
    0x48, 0x63, 0x8B, 0xE0, 0x00, 0x00, 0x00, // movsxd rcx, [rbx+0xe0]
    0x83, 0xF9, 0x3F,                         // cmp ecx, 0x3f
    0x0F, 0x84, 0x85, 0x02, 0x00, 0x00,       // je 0x141100105
};
constexpr uint8_t kSigXmlPiEq[16] = {
    0x83, 0xBB, 0xE0, 0x00, 0x00, 0x00, 0x3D, // cmp dword ptr [rbx+0xe0], '='
    0x0F, 0x85, 0xB4, 0x01, 0x00, 0x00,       // jne 0x1411000b9
    0x48, 0x8B, 0xCB,                         // mov rcx, rbx
};
constexpr uint8_t kSigXmlPiQuote[14] = {
    0x8B, 0xBB, 0xE0, 0x00, 0x00, 0x00,       // mov edi, [rbx+0xe0]
    0x83, 0xFF, 0x22,                         // cmp edi, '"'
    0x74, 0x09,                               // je 0x1410fff29
    0x83, 0xFF, 0x27,                         // cmp edi, '\''
};
constexpr uint8_t kSigXmlDtdClose[15] = {
    0x83, 0xF8, 0x5D,                         // cmp eax, ']'
    0x75, 0xA2,                               // jne 0x1410ff170
    0x48, 0x8B, 0xCB,                         // mov rcx, rbx
    0xE8, 0x8A, 0x1B, 0x00, 0x00,             // call 0x141100d60
    0xC7, 0x83,                               // mov dword ptr [rbx+0xe8], 0xa
};
constexpr uint8_t kSigXmlCreateAlloc[14] = {
    0x4C, 0x8B, 0xC5,                         // mov r8, rbp
    0x49, 0x8B, 0xD6,                         // mov rdx, r14
    0x48, 0x8B, 0xC8,                         // mov rcx, rax
    0x48, 0x89, 0x43, 0x18,                   // mov [rbx+0x18], rax
    0xE8,                                     // call memcpy
};
constexpr uint8_t kSigXmlPushAfterCreate[15] = {
    0x48, 0x8B, 0xC8,                         // mov rcx, rax
    0x48, 0x85, 0xC0,                         // test rax, rax
    0x75, 0x12,                               // jne 0x1411004a2
    0x39, 0x43, 0x0C,                         // cmp [rbx+0xc], eax
    0x75, 0x3B,                               // jne 0x1411004d0
    0xC7, 0x43,                               // mov dword ptr [rbx+0xc], 0x2a7c0003
};

// Verified NFS14.exe v1.4.0.0 x64 DIME & OriginRichPresenceManager sites (NFS-MED-17, NFS-LOW-03):
// - DIME::DimeManager::enqueueEvent (.pdata 0x140FBEA20..0x140FBEB44): unchecked alloc NULL + leaks event when DimeEventQueue::push (0x140FBF110) returns -1.
// - DIME::DimeDisconnectedState::handleEvent (.pdata 0x140FBDDC0..0x140FBDEA4): polls Origin every 101 raw ticks (2x-8x too fast above 30 FPS).
// - OriginRichPresenceManager::update (.pdata 0x14079C810..0x14079C8DF): stale _time64() timestamp at 0x14079C85A..0x14079C89C collapses 60s throttle & stalls on backward NTP steps.
constexpr uintptr_t kAddrDimeEnqueueBegin     = 0x140FBEA20ULL;
constexpr uintptr_t kAddrDimeEnqueueEnd       = 0x140FBEB44ULL;
constexpr uintptr_t kAddrDimeQueuePushBegin   = 0x140FBF110ULL;
constexpr uintptr_t kAddrDimeQueuePushEnd     = 0x140FBF1AAULL;
constexpr uintptr_t kAddrDimeDisconnBegin     = 0x140FBDDC0ULL;
constexpr uintptr_t kAddrDimeDisconnEnd       = 0x140FBDEA4ULL;
constexpr uintptr_t kAddrOriginRpUpdateBegin  = 0x14079C810ULL;
constexpr uintptr_t kAddrOriginRpUpdateEnd    = 0x14079C8DFULL;
constexpr uintptr_t kAddrOriginRpCooldownSite = 0x14079C85AULL;
constexpr uintptr_t kAddrOriginRpDirtyCheck   = 0x14079C89CULL;

constexpr uint8_t kSigDimeEnqueue[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,
    0x48, 0x89, 0x6C, 0x24, 0x10,
    0x48, 0x89, 0x74, 0x24, 0x18,
    0x57,
};
constexpr uint8_t kSigDimeDisconn[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,
    0x57,
    0x48, 0x83, 0xEC, 0x20,
    0x44, 0x8B, 0x42, 0x08,
    0x48, 0x8B,
};
constexpr uint8_t kSigOriginRpCooldown[15] = {
    0x48, 0x83, 0xBF, 0x10, 0x01, 0x00, 0x00, 0x00, // cmp qword ptr [rdi + 0x110], 0
    0x7E, 0x38,                                     // jle 0x14079c89c
    0x48, 0x8D, 0x4C, 0x24, 0x40,                   // lea rcx, [rsp + 0x40]
};
constexpr uintptr_t kAddrInputCacheGetLevel       = 0x14028AB50ULL; // InputManager::getLevel on BorderInputNode (+0x70 = concept array, +0x08 = InputCache*)
constexpr uintptr_t kAddrInputCacheGetLevelEnd    = 0x14028AB8AULL;
constexpr uintptr_t kGlobalBorderInputNodePtr     = 0x141D037E0ULL; // read @ 0x14028B660

// Verified struct field offsets
constexpr size_t kOffEntityBus              = 0x20; // ClientPlayVideoEntity::m_entityBus
constexpr size_t kOffEntityData             = 0x28; // ClientPlayVideoEntity::m_data (PlayVideoEntityData*)
constexpr size_t kOffEntityMsgListener      = 0x30; // ClientPlayVideoEntity::m_messageListener
constexpr size_t kOffEntityIsPlaying        = 0x38; // ClientPlayVideoEntity::m_isPlaying
constexpr size_t kOffDataMovieAsset         = 0x18; // PlayVideoEntityData::Movie (MovieTextureAsset*)
constexpr size_t kOffAssetName              = 0x10; // Asset::Name (const char*)
constexpr size_t kOffEventId                = 0x08; // EntityEvent::eventId (uint32_t)

constexpr size_t kOffUISystemInputMgr       = 0x60;  // UISystem::m_inputManager (UIInputManager*)
constexpr size_t kOffUISystemVideoSlot0     = 0xA0;  // UISystem::m_videoSlots[0] (0x100 bytes)
constexpr size_t kOffUISystemVideoSlot1     = 0x1A0; // UISystem::m_videoSlots[1] (0x100 bytes)

constexpr size_t kOffUIInputIgnoreTimer     = 0x08; // UIInputManager::m_ignoreInputTimer (float, @ 0x140359F36)
constexpr size_t kOffUIInputActionVecBegin  = 0x10; // UIInputManager::m_actionToConcept.mpBegin (const int32_t*)
constexpr size_t kOffUIInputActionVecEnd    = 0x18; // UIInputManager::m_actionToConcept.mpEnd   (const int32_t*)
constexpr size_t kUIInputActionCount        = 0x4E; // 78 UIInputActions (@ 0x14035720D)
constexpr uint32_t kInputConceptCount       = 0xD4; // 212 InputConceptIdentifiers (@ 0x14028AB5D)

constexpr size_t kOffSlotStopGuard          = 0x00; // volatile long (atomic once-guard @ 0x1403597F2)
constexpr size_t kOffSlotMoviePlayer        = 0x08; // MoviePlayer* (@ 0x140359801)
constexpr size_t kOffSlotIsPlaying          = 0x10; // bool (@ 0x140359819)
constexpr size_t kOffSlotAllowSkip          = 0x13; // bool (@ 0x140355F1A)
constexpr size_t kOffSlotVideoIdCstr        = 0x20; // EastlString::mpBegin (@ 0x140353EF0 / 0x140359857)
constexpr size_t kOffSlotHasQueuedStart     = 0x98; // bool (@ 0x14035A769)
constexpr size_t kOffSlotHasStartedPlayback = 0xF0; // bool (@ 0x140356B23 / 0x140353201)

// Expected 16-byte function prologues in unpacked NFS14.exe .text
constexpr uint8_t kSigPlayVideoCreate[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigPlayVideoEvent[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xF9,
};
constexpr uint8_t kSigPlayVideoOnDeinit[16] = {
    0x40, 0x57, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00,
    0x00, 0x48, 0xC7, 0x44, 0x24, 0x28, 0xFE, 0xFF,
};
constexpr uint8_t kSigPlayVideoOnMessage[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x60, 0x48, 0x8B, 0x05, 0xFF, 0x34, 0x6C,
};
constexpr uint8_t kSigPlayVideoDtor[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0xE8,
};
constexpr uint8_t kSigPlayVideoPlay[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x57, 0x41, 0x56, 0x48,
    0x8D, 0x68, 0xC8, 0x48, 0x81, 0xEC, 0x20, 0x01,
};
constexpr uint8_t kSigVideoSlotStopAndDone[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x57,
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48,
};
constexpr uint8_t kSigVideoSlotUpdate[15] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
};
constexpr uint8_t kSigVideoSlotRender[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x0F, 0xB6, 0x81, 0xF0, 0x00, 0x00,
};
constexpr uint8_t kSigVideoSlotQueuePlay[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x83, 0xEC, 0x60, 0x48, 0xC7, 0x44, 0x24,
};
constexpr uint8_t kSigMoviePlayerStopAsync[11] = {
    0xB2, 0x01,                               // mov dl, 1
    0x48, 0x8B, 0x49, 0x10,                   // mov rcx, qword ptr [rcx + 0x10]
    0xE8, 0x23, 0xF4, 0x6C, 0x00,             // call MoviePlayer2::stop
};
constexpr uint8_t kSigMovieAsyncUnloaderFree[16] = {
    0x48, 0x85, 0xD2, 0x74, 0x2D, 0x48, 0x89, 0x5C,
    0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigMovieSubsystemDtor[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigMoviePlayer2Stop[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0x81, 0x58, 0x04, 0x00, 0x00,
};
constexpr uint8_t kSigUISystemUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83,
};
constexpr uint8_t kSigRaceUISystemUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x70, 0x48,
};
constexpr uint8_t kSigEntityFireEvent[16] = {
    0x48, 0x83, 0xEC, 0x48, 0x48, 0xC7, 0x44, 0x24,
    0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x4D, 0x8B, 0xD8,
};
constexpr uint8_t kSigInputCacheGetLevel[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x41, 0x70,
    0x48, 0x85, 0xC0, 0x74, 0x25, 0x81, 0xFA, 0xD4,
};

// Function pointer typedefs
using FnPlayVideoCreate    = void*(__fastcall*)(void* creator, void* initInfo);
using FnPlayVideoEvent     = void(__fastcall*)(void* self, void* entityEvent);
using FnPlayVideoOnDeinit  = void(__fastcall*)(void* self);
using FnPlayVideoDtor      = void*(__fastcall*)(void* self, uint32_t flags);
using FnPlayVideoOnMessage = void(__fastcall*)(void* listener, const void* message);
using FnPlayVideoPlay      = void(__fastcall*)(void* self);
using FnEntityFireEvent    = void(__fastcall*)(void* self, void* entityBus, const void* data, uint32_t eventId);
using FnVideoSlotStopDone  = void(__fastcall*)(void* videoSlot, bool clearQueued);
using FnUISystemUpdate           = void(__fastcall*)(void* uiSystem, float deltaTime);
using FnInputCacheGetLevel       = float(__fastcall*)(void* borderInputNode, uint32_t conceptId, bool checkIgnore);

struct EntityEventView {
    void*    vtable;  // +0x00
    uint32_t eventId; // +0x08 (verified @ 0x14085CA97: mov r8d, dword ptr [rbx + 8])
};
static_assert(offsetof(EntityEventView, eventId) == 0x08, "Wrong EntityEventView::eventId offset!");

using FnEntityEvent              = void(__fastcall*)(void* self, const EntityEventView* ev);
using FnGetOnlineManager         = void*(__fastcall*)();
using FnOnlineManagerOnSkipSignIn = void(__fastcall*)(void* onlineMgr);

std::atomic<FnPlayVideoCreate>    g_origPlayVideoCreate{nullptr};
std::atomic<FnPlayVideoEvent>     g_origPlayVideoEvent{nullptr};
std::atomic<FnPlayVideoOnDeinit>  g_origPlayVideoOnDeinit{nullptr};
std::atomic<FnPlayVideoDtor>      g_origPlayVideoDtor{nullptr};
std::atomic<FnPlayVideoOnMessage> g_origPlayVideoOnMessage{nullptr};
std::atomic<FnUISystemUpdate>     g_origUISystemUpdate{nullptr};
std::atomic<FnUISystemUpdate>     g_origRaceUISystemUpdate{nullptr};
std::atomic<uint32_t>             g_activeIntroSkipCalls{0};
std::atomic<FnEntityEvent>        g_origClientPresenceEvent{nullptr};
std::atomic<uint32_t>             g_activePresenceCalls{0};

// Vanilla Frostbite VideoSlot::moviePlayer (+0x08) UAF race fix:
// VideoSlot::render (0x1403531A0, render thread) calls VideoSlot::stopAndFireDone (0x1403597C0),
// which runs RtlDeleteCriticalSection + free(moviePlayer) BEFORE nulling slot->moviePlayer (+0x08).
// Meanwhile VideoSlot::update (0x14035A740, main thread) reads slot->moviePlayer outside slot+0x30
// and enters moviePlayer->cs (+0x10), crashing at ntdll!RtlEnterCriticalSection (DebugInfo == NULL)
// at high FPS whenever any video finishes naturally (e.g. Rivals_Logo_Boot_Flow_G4 at t=9.5s).
// Serializing update / render / stopAndFireDone with a re-entrant CRITICAL_SECTION fixes both
// render->stop vs main->update AND main->stop vs render->draw races with zero lock-order inversion.
CRITICAL_SECTION                 g_videoSlotMovieCs{};
std::atomic<bool>                g_videoSlotMovieCsInit{false};
std::atomic<uint32_t>            g_activeVideoSlotCalls{0};
ru::NoDestruct<SafetyHookInline> g_videoSlotUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_videoSlotRenderHook{};
constexpr uintptr_t kAddrVideoSlotApplyAspect    = 0x1403521C0ULL;
constexpr uintptr_t kAddrVideoSlotApplyAspectEnd = 0x14035231AULL;
constexpr uintptr_t kGlobalDx11RenderDevicePtr   = 0x141D37498ULL;
constexpr uint8_t   kSigVideoSlotApplyAspect[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x70, 0x0F, 0x29,
    0x74, 0x24, 0x60, 0x48, 0x8B, 0xD9, 0x48, 0x8B,
};

ru::NoDestruct<SafetyHookInline> g_videoSlotStopDoneHook{};
ru::NoDestruct<SafetyHookInline> g_videoSlotQueuePlayHook{};
ru::NoDestruct<SafetyHookInline> g_videoSlotApplyAspectHook{};
ru::NoDestruct<SafetyHookMid>    g_moviePlayerStopAsyncHook{};
ru::NoDestruct<SafetyHookInline> g_movieAsyncUnloaderFreeHook{};
ru::NoDestruct<SafetyHookInline> g_movieSubsystemDtorHook{};
std::atomic<bool>                g_movieCadencePatchApplied{false};
std::atomic<bool>                g_moviePlayer2StopVerified{false};
// EA::Json::JsonDomReader::CreateNode (.pdata 0x141058680..0x141058970):
// Default / invalid eventType cases (outside 2..12 and indices 6, 8, 9) jump
// to 0x141058722, allocate a 0x40-byte "EAJSON/JsonDomNode", then immediately
// return NULL at 0x141058905 without freeing it. Valid case 4 jumps directly
// to 0x141058729, so redirecting 0x141058722 -> 0x141058905 stops the leak.
constexpr uintptr_t kAddrJsonCreateNodeBegin = 0x141058680ULL;
constexpr uintptr_t kAddrJsonCreateNodeEnd   = 0x141058970ULL;
constexpr uintptr_t kAddrJsonCreateNodeLeak  = 0x141058722ULL;
constexpr uint8_t   kExpectedJsonCreateNodeLeak[7] = {
    0x4C, 0x8D, 0x05, 0x5F, 0xDA, 0x70, 0x00, // lea r8, [rip + 0x70DA5F]
};
constexpr uint8_t   kPatchedJsonCreateNodeJump[7] = {
    0xE9, 0xDE, 0x01, 0x00, 0x00, 0x90, 0x90, // jmp 0x141058905; nop; nop
};

std::atomic<bool>                g_blazeQosPatchApplied{false};
std::atomic<bool>                g_blazeMimePatchApplied{false};
std::atomic<bool>                g_jsonCreateNodePatchApplied{false};
std::atomic<uint32_t>            g_activeOnlineSecCalls{0u};
std::atomic<uint32_t>            g_xmlDepthOverflowCount{0u};
std::atomic<uint32_t>            g_qosNumIfClampCount{0u};
ru::NoDestruct<SafetyHookInline> g_blazeXmlStartElementHook{};
ru::NoDestruct<SafetyHookMid>    g_qosFwNumIfHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPiLoopEofHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPiEqHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPiQuoteHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlDtdCloseHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlCreateAllocHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPushAfterCreateHook{};
ru::NoDestruct<SafetyHookInline> g_dimeEnqueueHook{};
ru::NoDestruct<SafetyHookInline> g_dimeDisconnHook{};
ru::NoDestruct<SafetyHookMid>    g_originRpCooldownHook{};

std::atomic<uint64_t> g_dimeLastReconnectPollMs{0ULL};
std::atomic<uint64_t> g_originRpCooldownEndMs{0ULL};
std::atomic<bool>     g_originRpCooldownActive{false};
std::atomic<uint32_t> g_dimeQueueOverflowFreeCount{0u};

void __fastcall Hooked_BlazeXml2StartElement(
    void* xmlCallback,
    const char* name,
    size_t nameLen,
    const void* attrs,
    size_t attrCount) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t depth = 0;
    if (xmlCallback &&
        ru::seh::SafeReadI32(reinterpret_cast<uintptr_t>(xmlCallback) + 0xBB0ULL, depth) &&
        (depth < 0 || depth >= 31)) {
        const uintptr_t cbAddr = reinterpret_cast<uintptr_t>(xmlCallback);
        int32_t errCount = 0;
        if (ru::seh::SafeReadI32(cbAddr - 0x10ULL, errCount)) {
            (void)ru::seh::WriteFieldSafeNoProtect<int32_t>(cbAddr - 0x10ULL, errCount + 1);
        }
        int32_t errCode = 0;
        if (ru::seh::SafeReadI32(cbAddr - 0x08ULL, errCode) && errCode == 0) {
            (void)ru::seh::WriteFieldSafeNoProtect<int32_t>(cbAddr - 0x08ULL, 0x40010000);
        }
        const uint32_t n = g_xmlDepthOverflowCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 4u) {
            log::Warn("Online: Blaze::Xml2Decoder::startElement rejected nesting depth %d (max 30, #%u).", depth, n);
        }
        return;
    }
    g_blazeXmlStartElementHook->call<void>(xmlCallback, name, nameLen, attrs, attrCount);
}

void OnQosApiFirewallNumInterfacesMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    const uintptr_t qosApi = ctx.rdi;
    uintptr_t req = 0;
    int32_t numIf = 0;
    if (!qosApi ||
        !ru::seh::SafeReadPtr(qosApi + 0x128ULL, req) || !req ||
        !ru::seh::SafeReadI32(req + 0x1138ULL, numIf)) {
        return;
    }
    if (numIf < 0 || numIf > 2) {
        const uint32_t clamped = (numIf < 0) ? 0u : 2u;
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(req + 0x1138ULL, clamped);
        const uint32_t n = g_qosNumIfClampCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 4u) {
            log::Warn("Online: DirtySDK::QosApiParseFirewallResponse clamped numinterfaces %d -> %u (#%u).",
                      numIf, clamped, n);
        }
    }
}

void FreeXmlReaderAlloc(uintptr_t reader, uintptr_t ptr) noexcept {
    if (!reader || !ptr) {
        return;
    }
    uintptr_t alloc = 0;
    uintptr_t vtable = 0;
    uintptr_t freeFn = 0;
    if (!ru::seh::SafeReadPtr(reader, alloc) || !alloc ||
        !ru::seh::SafeReadPtr(alloc, vtable) || !vtable ||
        !ru::seh::SafeReadPtr(vtable + 0x18ULL, freeFn) || !freeFn) {
        return;
    }
    using FnCoreAllocFree = void(__fastcall*)(void* allocObj, void* block, size_t size);
    reinterpret_cast<FnCoreAllocFree>(freeFn)(reinterpret_cast<void*>(alloc), reinterpret_cast<void*>(ptr), 0u);
}

void SetXmlReaderErrorIfZero(uintptr_t reader, uint32_t code) noexcept {
    uint32_t cur = 0u;
    if (reader && ru::seh::SafeReadU32(reader + 0x0CULL, cur) && cur == 0u) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(reader + 0x0CULL, code);
    }
}

void OnXmlPiLoopEofMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t ch = 0;
    if (ctx.rbx && ru::seh::SafeReadI32(ctx.rbx + 0xE0ULL, ch) && ch < 0) {
        SetXmlReaderErrorIfZero(ctx.rbx, 0x2A7C000Au); // kErrorIncompleteToken / EOF
        ctx.rip = kAddrXmlPiFailExit;
    }
}

void OnXmlPiEqMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t ch = 0;
    if (ctx.rbx && ru::seh::SafeReadI32(ctx.rbx + 0xE0ULL, ch) && ch != 0x3D) {
        SetXmlReaderErrorIfZero(ctx.rbx, (ch < 0) ? 0x2A7C000Au : 0x2A7C0008u);
        ctx.rip = kAddrXmlPiFailExit;
    }
}

void OnXmlPiQuoteMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t ch = 0;
    if (ctx.rbx && ru::seh::SafeReadI32(ctx.rbx + 0xE0ULL, ch) && ch != 0x22 && ch != 0x27) {
        SetXmlReaderErrorIfZero(ctx.rbx, (ch < 0) ? 0x2A7C000Au : 0x2A7C0008u);
        ctx.rip = kAddrXmlPiFailExit;
    }
}

void OnXmlDtdCloseMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (static_cast<int32_t>(ctx.rax) != 0x5D) {
        SetXmlReaderErrorIfZero(ctx.rbx, 0x2A7C0008u);
        ctx.rip = kAddrXmlDtdFailExit;
    }
}

void OnXmlCreateAllocMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (ctx.rax != 0ULL) {
        return;
    }
    // Alloc() failed before memcpy: free stream object, restore saved r15 ([orig_rsp+0x40]), return NULL.
    // SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
    constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);
    SetXmlReaderErrorIfZero(ctx.rdi, 0x2A7C0003u); // kErrorOutOfMemory
    FreeXmlReaderAlloc(ctx.rdi, ctx.rbx);
    uintptr_t savedR15 = 0;
    if (ru::seh::SafeReadPtr(ctx.rsp + kSafetyHookMidRspShift + 0x40ULL, savedR15)) {
        ctx.r15 = savedR15;
    }
    ctx.rax = 0ULL;
    ctx.rip = kAddrXmlCreateRetExit;
}

void OnXmlPushAfterCreateMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (ctx.rax == 0ULL || ctx.rbx == 0ULL) {
        return;
    }
    uint32_t errCode = 0u;
    if (!ru::seh::SafeReadU32(ctx.rbx + 0x0CULL, errCode) || errCode != 0x2A7C0004u) {
        return;
    }
    // CreateInputStream returned a non-NULL stream with uninitialized mDecoderFn (+0x10) on unsupported encoding.
    const uintptr_t stream = ctx.rax;
    uint8_t ownsBuf = 0u;
    uintptr_t bufPtr = 0;
    if (ru::seh::SafeReadU8(stream + 0x38ULL, ownsBuf) && ownsBuf != 0u &&
        ru::seh::SafeReadPtr(stream + 0x18ULL, bufPtr) && bufPtr != 0) {
        FreeXmlReaderAlloc(ctx.rbx, bufPtr);
    }
    FreeXmlReaderAlloc(ctx.rbx, stream);
    ctx.rax = 0ULL;
}

size_t GetDimeEventByteSize(uint32_t eventId) noexcept {
    if (eventId > 0x1Eu) {
        return 0u;
    }
    switch (eventId) {
        case 0u:
            return 0x30u;
        case 1u:
        case 9u:
        case 0xEu:
        case 0x11u:
        case 0x18u:
        case 0x19u:
        case 0x1Eu:
            return 0x20u;
        case 0xBu:
        case 0x14u:
            return 0x38u;
        default:
            return 0x18u;
    }
}

int32_t __fastcall Hooked_DimeEnqueueEvent(void* dimeMgr, const void* evtSrc) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (!dimeMgr || !evtSrc) {
        return -1;
    }

    uint32_t eventId = 0u;
    uintptr_t adapter = 0;
    uintptr_t adapterVt = 0;
    uintptr_t getAllocFn = 0;
    if (!ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(evtSrc) + 0x08ULL, eventId) ||
        !ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(dimeMgr) + 0x08ULL, adapter) || !adapter ||
        !ru::seh::SafeReadPtr(adapter, adapterVt) || !adapterVt ||
        !ru::seh::SafeReadPtr(adapterVt, getAllocFn) || !getAllocFn) {
        return -1;
    }

    const size_t evtSize = GetDimeEventByteSize(eventId);
    using FnGetAlloc = void*(__fastcall*)(void* adapterObj, uint32_t flags);
    void* const alloc = reinterpret_cast<FnGetAlloc>(getAllocFn)(reinterpret_cast<void*>(adapter), 0u);
    if (!alloc) {
        return -1;
    }

    uintptr_t allocVt = 0;
    uintptr_t allocFn = 0;
    uintptr_t freeFn  = 0;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(alloc), allocVt) || !allocVt ||
        !ru::seh::SafeReadPtr(allocVt + 0x10ULL, allocFn) || !allocFn ||
        !ru::seh::SafeReadPtr(allocVt + 0x18ULL, freeFn) || !freeFn) {
        return -1;
    }

    using FnCoreAlloc = void*(__fastcall*)(void* allocObj, size_t size, const char* name, uint32_t flags);
    using FnCoreFree  = void(__fastcall*)(void* allocObj, void* block, size_t size);
    void* const copy = reinterpret_cast<FnCoreAlloc>(allocFn)(alloc, evtSize, nullptr, 0u);
    if (!copy) {
        return -1;
    }

    if (evtSize > 0u) {
        std::memcpy(copy, evtSrc, evtSize);
    }

    using FnDimeQueuePush = int32_t(__fastcall*)(void* queueObj, void* evtPtr);
    void* const queueObj = reinterpret_cast<uint8_t*>(dimeMgr) + 0x1D8ULL;
    const int32_t pushRes = reinterpret_cast<FnDimeQueuePush>(kAddrDimeQueuePushBegin)(queueObj, copy);
    if (pushRes != 0) {
        reinterpret_cast<FnCoreFree>(freeFn)(alloc, copy, 0u);
        const uint32_t n = g_dimeQueueOverflowFreeCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 4u) {
            log::Warn("Online: DIME::DimeManager::enqueueEvent freed dropped event (id=%u, queue full, #%u).",
                      eventId, n);
        }
    }
    return pushRes;
}

uint64_t __fastcall Hooked_DimeDisconnectedHandleEvent(void* state, void* evt) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    constexpr uint64_t kVanillaReconnectIntervalMs = 3367ULL; // 101 ticks @ 30 Hz

    uint32_t eventId = 0u;
    if (state && evt && ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(evt) + 0x08ULL, eventId)) {
        const uintptr_t stateAddr = reinterpret_cast<uintptr_t>(state);
        if (eventId == 2u || eventId == 0x19u) {
            g_dimeLastReconnectPollMs.store(0ULL, std::memory_order_relaxed);
        } else if (eventId == 5u) {
            uint8_t paused = 1u;
            if (ru::seh::SafeReadU8(stateAddr + 0x6CULL, paused) && paused == 0u) {
                const uint64_t nowMs  = GetTickCount64();
                const uint64_t lastMs = g_dimeLastReconnectPollMs.load(std::memory_order_relaxed);
                if (lastMs == 0ULL) {
                    g_dimeLastReconnectPollMs.store(nowMs, std::memory_order_relaxed);
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(stateAddr + 0x68ULL, 0u);
                    return 4ULL;
                }
                if (nowMs - lastMs < kVanillaReconnectIntervalMs) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(stateAddr + 0x68ULL, 0u);
                    return 4ULL;
                }
                g_dimeLastReconnectPollMs.store(nowMs, std::memory_order_relaxed);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(stateAddr + 0x68ULL, 0x65u);
            }
        }
    }

    return g_dimeDisconnHook->call<uint64_t>(state, evt);
}

void OnOriginRichPresenceCooldownMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    const uintptr_t self = ctx.rdi;
    if (!self) {
        return;
    }

    uintptr_t rawCooldown = 0;
    if (!ru::seh::SafeReadPtr(self + 0x110ULL, rawCooldown)) {
        return;
    }
    const int64_t cooldownSec = static_cast<int64_t>(rawCooldown);
    const uint64_t nowMs      = GetTickCount64();

    if (cooldownSec == 0x3C && !g_originRpCooldownActive.load(std::memory_order_relaxed)) {
        // Vanilla just fired setPresence() and wrote 60s without refreshing m_lastTimestamp.
        // Arm a fresh monotonic 60s window and store sentinel 59 (< 0x3C) so we detect the next send.
        g_originRpCooldownEndMs.store(nowMs + 60000ULL, std::memory_order_relaxed);
        g_originRpCooldownActive.store(true, std::memory_order_relaxed);
        (void)ru::seh::WriteFieldSafeNoProtect<int64_t>(self + 0x110ULL, 59);
    } else if (g_originRpCooldownActive.load(std::memory_order_relaxed)) {
        const uint64_t endMs = g_originRpCooldownEndMs.load(std::memory_order_relaxed);
        if (nowMs >= endMs) {
            g_originRpCooldownActive.store(false, std::memory_order_relaxed);
            (void)ru::seh::WriteFieldSafeNoProtect<int64_t>(self + 0x110ULL, 0);
        } else {
            uint64_t remSec = (endMs - nowMs + 999ULL) / 1000ULL;
            if (remSec > 59ULL) {
                remSec = 59ULL;
            }
            (void)ru::seh::WriteFieldSafeNoProtect<int64_t>(self + 0x110ULL, static_cast<int64_t>(remSec));
        }
    }

    // Skip vanilla's wall-clock _time64() subtraction block completely and proceed to m_dirty check.
    ctx.rip = kAddrOriginRpDirtyCheck;
}

constexpr size_t kMaxTrackedMovieUnloaders = 16u;
SRWLOCK   g_pendingUnloadersLock = SRWLOCK_INIT;
uintptr_t g_pendingMovieUnloaders[kMaxTrackedMovieUnloaders]{};

void TrackPendingMovieUnloader(uintptr_t unloader) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(unloader)) {
        return;
    }
    AcquireSRWLockExclusive(&g_pendingUnloadersLock);
    size_t emptySlot = kMaxTrackedMovieUnloaders;
    for (size_t i = 0u; i < kMaxTrackedMovieUnloaders; ++i) {
        if (g_pendingMovieUnloaders[i] == unloader) {
            ReleaseSRWLockExclusive(&g_pendingUnloadersLock);
            return;
        }
        if (g_pendingMovieUnloaders[i] == 0ULL && emptySlot == kMaxTrackedMovieUnloaders) {
            emptySlot = i;
        }
    }
    if (emptySlot < kMaxTrackedMovieUnloaders) {
        g_pendingMovieUnloaders[emptySlot] = unloader;
    }
    ReleaseSRWLockExclusive(&g_pendingUnloadersLock);
}

void UntrackPendingMovieUnloader(uintptr_t unloader) noexcept {
    if (unloader == 0ULL) {
        return;
    }
    AcquireSRWLockExclusive(&g_pendingUnloadersLock);
    for (size_t i = 0u; i < kMaxTrackedMovieUnloaders; ++i) {
        if (g_pendingMovieUnloaders[i] == unloader) {
            g_pendingMovieUnloaders[i] = 0ULL;
        }
    }
    ReleaseSRWLockExclusive(&g_pendingUnloadersLock);
}

bool IsGameShuttingDownFlagSet() noexcept {
    uint8_t flag = 0u;
    return ru::seh::SafeReadU8(kGlobalGameShutdownFlag, flag) && (flag != 0u);
}

struct ScopedCsLock {
    CRITICAL_SECTION* cs;
    explicit ScopedCsLock(CRITICAL_SECTION* c) noexcept : cs(c) {
        if (cs) {
            EnterCriticalSection(cs);
        }
    }
    ~ScopedCsLock() noexcept {
        if (cs) {
            LeaveCriticalSection(cs);
        }
    }
    ScopedCsLock(const ScopedCsLock&) = delete;
    ScopedCsLock& operator=(const ScopedCsLock&) = delete;
};

void __fastcall Hooked_VideoSlotUpdate(void* videoSlot) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (*g_videoSlotUpdateHook) {
        g_videoSlotUpdateHook->call<void>(videoSlot);
    }
}

void __fastcall Hooked_VideoSlotRender(void* videoSlot, void* renderCtx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (*g_videoSlotRenderHook) {
        g_videoSlotRenderHook->call<void>(videoSlot, renderCtx);
    }
}

bool IsScreenRectValidForAspectViewportSeh() noexcept {
    using GetScreenInfoFn = uintptr_t(__fastcall*)(uintptr_t, uint32_t);
    __try {
        const uintptr_t dev = *reinterpret_cast<const uintptr_t*>(kGlobalDx11RenderDevicePtr);
        if (!ru::seh::IsPlausibleUserPtr(dev)) {
            return false;
        }
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(dev);
        if (!ru::seh::IsPlausibleUserPtr(vft)) {
            return false;
        }
        const auto getScreenInfo = *reinterpret_cast<const GetScreenInfoFn*>(vft + 0x50ULL);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(getScreenInfo))) {
            return false;
        }
        const uintptr_t screenInfo = getScreenInfo(dev, 0u);
        if (!ru::seh::IsPlausibleUserPtr(screenInfo)) {
            return false;
        }
        const uint16_t width  = *reinterpret_cast<const uint16_t*>(screenInfo + 0x24ULL);
        const uint16_t height = *reinterpret_cast<const uint16_t*>(screenInfo + 0x26ULL);
        return width != 0u && height != 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall Hooked_VideoSlotApplyAspectViewport(void* videoSlot) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    // UI-04: avoid float division by zero when display height is 0 (e.g. minimized window).
    if (!IsScreenRectValidForAspectViewportSeh()) {
        return;
    }
    if (*g_videoSlotApplyAspectHook) {
        g_videoSlotApplyAspectHook->call<void>(videoSlot);
    }
}

void __fastcall Hooked_VideoSlotStopAndDone(void* videoSlot, bool clearQueued) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (*g_videoSlotStopDoneHook) {
        g_videoSlotStopDoneHook->call<void>(videoSlot, clearQueued);
    }
}

void __fastcall Hooked_VideoSlotQueuePlay(void* videoSlot, const void* msg) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (videoSlot != nullptr && msg != nullptr) {
        const auto slotAddr = reinterpret_cast<uintptr_t>(videoSlot);
        const auto msgAddr  = reinterpret_cast<uintptr_t>(msg);
        uint8_t isPlaying   = 0u;
        uint8_t togglePause = 0u;
        uintptr_t mpPtr     = 0ULL;
        if (ru::seh::SafeReadU8(slotAddr + kOffSlotIsPlaying, isPlaying) &&
            ru::seh::SafeReadU8(msgAddr + 0x8CULL, togglePause) &&
            isPlaying != 0u && togglePause != 0u &&
            (!ru::seh::SafeReadPtr(slotAddr + kOffSlotMoviePlayer, mpPtr) || mpPtr == 0ULL)) {
            return;
        }
    }
    if (*g_videoSlotQueuePlayHook) {
        g_videoSlotQueuePlayHook->call<void>(videoSlot, msg);
    }
}

void OnMoviePlayerStopAsyncMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    if (ctx.rbx != 0ULL) {
        TrackPendingMovieUnloader(ctx.rbx);
    }
    if (IsGameShuttingDownFlagSet()) {
        // Force synchronous blocking MoviePlayer2::stop(mp2, false) during shutdown so
        // MoviePlayer2 Decode Thread joins before MovieSubsystem and AudioCore tear down.
        // SafetyHook steals all 6 bytes at 0x1404C9FF2..0x1404C9FF7 (`mov dl, 1` +
        // `mov rcx, [rcx+0x10]`), so emulate the rcx load here and resume at 0x1404C9FF8
        // (`call MoviePlayer2::stop`), strictly past the overwritten E9 jump.
        uintptr_t mp2 = 0ULL;
        if (ctx.rcx != 0ULL && ru::seh::SafeReadPtr(ctx.rcx + 0x10ULL, mp2)) {
            ctx.rcx = mp2;
            ctx.rdx = 0ULL;
            ctx.rip = kAddrMoviePlayerStopCallSite;
        }
    }
}

void __fastcall Hooked_MovieAsyncUnloaderFinishAndFree(void* arena, void* unloader) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    UntrackPendingMovieUnloader(reinterpret_cast<uintptr_t>(unloader));
    if (*g_movieAsyncUnloaderFreeHook) {
        g_movieAsyncUnloaderFreeHook->call<void>(arena, unloader);
    }
}

void __fastcall Hooked_MovieSubsystemDtor(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);

    uintptr_t pending[kMaxTrackedMovieUnloaders]{};
    size_t pendingCount = 0u;
    AcquireSRWLockExclusive(&g_pendingUnloadersLock);
    for (size_t i = 0u; i < kMaxTrackedMovieUnloaders; ++i) {
        if (g_pendingMovieUnloaders[i] != 0ULL) {
            pending[pendingCount++] = g_pendingMovieUnloaders[i];
            g_pendingMovieUnloaders[i] = 0ULL;
        }
    }
    ReleaseSRWLockExclusive(&g_pendingUnloadersLock);

    using FnMoviePlayer2Stop = uint8_t(__fastcall*)(void* mp2, uint8_t asyncFlag);
    const bool canCallMp2Stop = g_moviePlayer2StopVerified.load(std::memory_order_acquire);
    uint32_t drained = 0u;
    for (size_t i = 0u; i < pendingCount; ++i) {
        const uintptr_t unloader = pending[i];
        uintptr_t arena = 0ULL;
        uintptr_t movieDecoder = 0ULL;
        if (!ru::seh::SafeReadPtr(unloader + 0x08ULL, arena) ||
            !ru::seh::SafeReadPtr(unloader + 0x10ULL, movieDecoder)) {
            continue;
        }
        if (canCallMp2Stop && ru::seh::IsPlausibleUserPtr(movieDecoder)) {
            uintptr_t wrapper = 0ULL;
            uintptr_t mp2 = 0ULL;
            if (ru::seh::SafeReadPtr(movieDecoder + 0x08ULL, wrapper) &&
                ru::seh::IsPlausibleUserPtr(wrapper) &&
                ru::seh::SafeReadPtr(wrapper + 0x10ULL, mp2) &&
                ru::seh::IsPlausibleUserPtr(mp2)) {
                reinterpret_cast<FnMoviePlayer2Stop>(kAddrMoviePlayer2Stop)(
                    reinterpret_cast<void*>(mp2), 0u);
            }
        }
        if (ru::seh::IsPlausibleUserPtr(arena) && *g_movieAsyncUnloaderFreeHook) {
            g_movieAsyncUnloaderFreeHook->call<void>(
                reinterpret_cast<void*>(arena),
                reinterpret_cast<void*>(unloader));
            ++drained;
        }
    }
    if (drained > 0u) {
        log::Info("IntroSkipFix: synchronously drained %u pending MovieAsyncUnloader(s) before MovieSubsystem teardown.",
                  drained);
    }

    if (*g_movieSubsystemDtorHook) {
        g_movieSubsystemDtorHook->call<void>(self);
    }
}

// ============================================================================
// Redirector-Aware Blaze Sign-In Detection (Zero Static Imports, Loader-Lock Safe)
// ============================================================================

constexpr wchar_t  kBlazeRedirectorHost[]    = L"gosredirector.ea.com";
constexpr uint16_t kBlazeRedirectorPort      = 42127u;
constexpr uint32_t kBlazeRedirectorPortNbo   =
    ((static_cast<uint32_t>(kBlazeRedirectorPort) & 0xFFu) << 8) |
    ((static_cast<uint32_t>(kBlazeRedirectorPort) >> 8) & 0xFFu);
static_assert(kBlazeRedirectorPortNbo == 0x8FA4u, "Unexpected NBO port for TCP 42127!");

struct RedirectorProbeContext {
    std::atomic<LONG> refCount{2}; // 1 held by subsystem + 1 held by submitted TP_WORK
    std::atomic<bool> cancelled{false};
    std::atomic<bool> finished{false};
};

SRWLOCK g_redirectorStateLock = SRWLOCK_INIT;
char    g_customRedirectorIp[64]{};
char    g_staleLoopbackIp[64]{};
std::atomic<bool>                    g_customRedirectorActive{false};
std::atomic<bool>                    g_staleLoopbackDetected{false};
std::atomic<bool>                    g_redirectorProbeStarted{false};
std::atomic<bool>                    g_redirectorProbeCompleted{false};
std::atomic<PTP_WORK>                g_redirectorProbeWork{nullptr};
std::atomic<RedirectorProbeContext*> g_redirectorProbeCtx{nullptr};

struct ScopedModuleHandle {
    HMODULE mod = nullptr;
    ~ScopedModuleHandle() noexcept {
        if (mod) {
            FreeLibrary(mod);
        }
    }
    ScopedModuleHandle() = default;
    ScopedModuleHandle(const ScopedModuleHandle&) = delete;
    ScopedModuleHandle& operator=(const ScopedModuleHandle&) = delete;
};

struct ScopedWsaSession {
    using FnWSACleanup = int(WSAAPI*)();
    FnWSACleanup cleanup = nullptr;
    bool         active  = false;
    ~ScopedWsaSession() noexcept {
        if (active && cleanup) {
            cleanup();
        }
    }
    ScopedWsaSession() = default;
    ScopedWsaSession(const ScopedWsaSession&) = delete;
    ScopedWsaSession& operator=(const ScopedWsaSession&) = delete;
};

struct ScopedAddrInfo {
    using FnFreeAddrInfoW = VOID(WSAAPI*)(PADDRINFOW);
    FnFreeAddrInfoW freeFn = nullptr;
    PADDRINFOW      head   = nullptr;
    ~ScopedAddrInfo() noexcept {
        if (head && freeFn) {
            freeFn(head);
        }
    }
    ScopedAddrInfo() = default;
    ScopedAddrInfo(const ScopedAddrInfo&) = delete;
    ScopedAddrInfo& operator=(const ScopedAddrInfo&) = delete;
};

struct ScopedHeapBuffer {
    uint8_t* data = nullptr;
    size_t   size = 0;
    ~ScopedHeapBuffer() noexcept {
        if (data) {
            HeapFree(GetProcessHeap(), 0, data);
        }
    }
    bool Allocate(size_t bytes) noexcept {
        if (data) {
            HeapFree(GetProcessHeap(), 0, data);
            data = nullptr;
            size = 0;
        }
        data = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, bytes));
        if (!data) {
            return false;
        }
        size = bytes;
        return true;
    }
    ScopedHeapBuffer() = default;
    ScopedHeapBuffer(const ScopedHeapBuffer&) = delete;
    ScopedHeapBuffer& operator=(const ScopedHeapBuffer&) = delete;
};

template <typename TableT, typename FnQuery>
bool QueryTcpTableBuffer(FnQuery fn, ScopedHeapBuffer& outBuf) noexcept {
    if (!fn) {
        return false;
    }
    ULONG size   = 0;
    ULONG status = fn(nullptr, &size, FALSE);
    if (status != ERROR_INSUFFICIENT_BUFFER) {
        return false;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (size == 0 || size > (16u * 1024u * 1024u)) {
            return false;
        }
        if (!outBuf.Allocate(static_cast<size_t>(size))) {
            return false;
        }
        status = fn(reinterpret_cast<TableT*>(outBuf.data), &size, FALSE);
        if (status == NO_ERROR) {
            return outBuf.size >= offsetof(TableT, table);
        }
        if (status != ERROR_INSUFFICIENT_BUFFER) {
            return false;
        }
        size += 4096u;
    }
    return false;
}

class TcpListenerChecker {
public:
    using FnGetTcpTable2  = ULONG(WINAPI*)(PMIB_TCPTABLE2, PULONG, BOOL);
    using FnGetTcp6Table2 = ULONG(WINAPI*)(PMIB_TCP6TABLE2, PULONG, BOOL);

    bool IsIpv4LoopbackListening() noexcept {
        return HasIpv4Tcp42127Listener(true);
    }

    bool IsIpv6LoopbackListening() noexcept {
        if (!EnsureLoaded()) {
            return false;
        }
        if (m_getTcp6Table2) {
            ScopedHeapBuffer buf;
            if (QueryTcpTableBuffer<MIB_TCP6TABLE2>(m_getTcp6Table2, buf)) {
                const auto*  table   = reinterpret_cast<const MIB_TCP6TABLE2*>(buf.data);
                const size_t maxRows = (buf.size - offsetof(MIB_TCP6TABLE2, table)) / sizeof(MIB_TCP6ROW2);
                const size_t count   = (std::min)(static_cast<size_t>(table->dwNumEntries), maxRows);

                for (size_t i = 0; i < count; ++i) {
                    const MIB_TCP6ROW2& row = table->table[i];
                    if (row.State != MIB_TCP_STATE_LISTEN) {
                        continue;
                    }
                    if ((row.dwLocalPort & 0xFFFFu) != kBlazeRedirectorPortNbo) {
                        continue;
                    }
                    if (IN6_IS_ADDR_UNSPECIFIED(&row.LocalAddr) ||
                        IN6_IS_ADDR_LOOPBACK(&row.LocalAddr)) {
                        return true;
                    }
                }
            }
        }

        // Also accept an IPv4 0.0.0.0:42127 wildcard/dual-stack listener when hosts resolves ::1.
        return HasIpv4Tcp42127Listener(false);
    }

private:
    bool HasIpv4Tcp42127Listener(bool allowLoopbackBind) noexcept {
        if (!EnsureLoaded() || !m_getTcpTable2) {
            return false;
        }
        ScopedHeapBuffer buf;
        if (!QueryTcpTableBuffer<MIB_TCPTABLE2>(m_getTcpTable2, buf)) {
            return false;
        }
        const auto*  table   = reinterpret_cast<const MIB_TCPTABLE2*>(buf.data);
        const size_t maxRows = (buf.size - offsetof(MIB_TCPTABLE2, table)) / sizeof(MIB_TCPROW2);
        const size_t count   = (std::min)(static_cast<size_t>(table->dwNumEntries), maxRows);

        for (size_t i = 0; i < count; ++i) {
            const MIB_TCPROW2& row = table->table[i];
            if (row.dwState != MIB_TCP_STATE_LISTEN) {
                continue;
            }
            if ((row.dwLocalPort & 0xFFFFu) != kBlazeRedirectorPortNbo) {
                continue;
            }
            const uint32_t addrNbo = row.dwLocalAddr;
            if (addrNbo == 0u) {
                return true;
            }
            if (allowLoopbackBind) {
                const uint32_t addrHost =
                    ((addrNbo & 0x000000FFu) << 24) |
                    ((addrNbo & 0x0000FF00u) << 8)  |
                    ((addrNbo & 0x00FF0000u) >> 8)  |
                    ((addrNbo & 0xFF000000u) >> 24);
                if ((addrHost & 0xFF000000u) == 0x7F000000u) {
                    return true;
                }
            }
        }
        return false;
    }
    bool EnsureLoaded() noexcept {
        if (m_probed) {
            return m_iphlpMod.mod != nullptr;
        }
        m_probed = true;
        m_iphlpMod.mod = LoadLibraryW(L"iphlpapi.dll");
        if (!m_iphlpMod.mod) {
            return false;
        }
        m_getTcpTable2 = reinterpret_cast<FnGetTcpTable2>(
            GetProcAddress(m_iphlpMod.mod, "GetTcpTable2"));
        m_getTcp6Table2 = reinterpret_cast<FnGetTcp6Table2>(
            GetProcAddress(m_iphlpMod.mod, "GetTcp6Table2"));
        return (m_getTcpTable2 != nullptr || m_getTcp6Table2 != nullptr);
    }

    ScopedModuleHandle m_iphlpMod{};
    FnGetTcpTable2     m_getTcpTable2  = nullptr;
    FnGetTcp6Table2    m_getTcp6Table2 = nullptr;
    bool               m_probed        = false;
};

void FormatIpv6Address(const IN6_ADDR& addr, char* outBuf, size_t outCap) noexcept {
    if (!outBuf || outCap == 0) {
        return;
    }
    if (IN6_IS_ADDR_LOOPBACK(&addr)) {
        std::snprintf(outBuf, outCap, "::1");
        return;
    }
    uint16_t words[8]{};
    for (size_t i = 0; i < 8; ++i) {
        words[i] = static_cast<uint16_t>(
            (static_cast<uint16_t>(addr.u.Byte[i * 2]) << 8) |
            static_cast<uint16_t>(addr.u.Byte[i * 2 + 1]));
    }
    std::snprintf(
        outBuf,
        outCap,
        "%x:%x:%x:%x:%x:%x:%x:%x",
        words[0], words[1], words[2], words[3],
        words[4], words[5], words[6], words[7]);
}

bool EvaluateIpv4Bytes(
    uint8_t b0,
    uint8_t b1,
    uint8_t b2,
    uint8_t b3,
    TcpListenerChecker& tcpChecker,
    char* activeIpOut,
    size_t activeIpCap,
    char* staleLoopbackOut,
    size_t staleLoopbackCap) noexcept {
    const uint32_t ipHost =
        (static_cast<uint32_t>(b0) << 24) |
        (static_cast<uint32_t>(b1) << 16) |
        (static_cast<uint32_t>(b2) << 8)  |
        static_cast<uint32_t>(b3);

    // Ignore 0.0.0.0 sinkholes, broadcast, and the dead official EA Blaze 159.153.0.0/16 subnet.
    if (ipHost == 0u || ipHost == 0xFFFFFFFFu || (ipHost & 0xFFFF0000u) == 0x9F990000u) {
        return false;
    }

    char ipStr[32]{};
    std::snprintf(ipStr, sizeof(ipStr), "%u.%u.%u.%u", b0, b1, b2, b3);

    if ((ipHost & 0xFF000000u) == 0x7F000000u) {
        if (tcpChecker.IsIpv4LoopbackListening()) {
            std::snprintf(activeIpOut, activeIpCap, "%s", ipStr);
            return true;
        }
        if (staleLoopbackOut[0] == '\0') {
            std::snprintf(staleLoopbackOut, staleLoopbackCap, "%s", ipStr);
        }
        return false;
    }

    std::snprintf(activeIpOut, activeIpCap, "%s", ipStr);
    return true;
}

bool EvaluateAddrInfoNode(
    const ADDRINFOW* ai,
    TcpListenerChecker& tcpChecker,
    char* activeIpOut,
    size_t activeIpCap,
    char* staleLoopbackOut,
    size_t staleLoopbackCap) noexcept {
    if (!ai || !ai->ai_addr) {
        return false;
    }

    if (ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(sockaddr_in)) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(ai->ai_addr);
        return EvaluateIpv4Bytes(
            sin->sin_addr.S_un.S_un_b.s_b1,
            sin->sin_addr.S_un.S_un_b.s_b2,
            sin->sin_addr.S_un.S_un_b.s_b3,
            sin->sin_addr.S_un.S_un_b.s_b4,
            tcpChecker,
            activeIpOut,
            activeIpCap,
            staleLoopbackOut,
            staleLoopbackCap);
    }

    if (ai->ai_family == AF_INET6 && ai->ai_addrlen >= sizeof(sockaddr_in6)) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(ai->ai_addr);
        if (IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr)) {
            return false;
        }

        // Unwrap IPv4-mapped IPv6 addresses (::ffff:a.b.c.d) through the IPv4 rules.
        const uint8_t* bytes = sin6->sin6_addr.u.Byte;
        bool isV4Mapped = (bytes[10] == 0xFFu && bytes[11] == 0xFFu);
        for (size_t i = 0; i < 10 && isV4Mapped; ++i) {
            if (bytes[i] != 0u) {
                isV4Mapped = false;
            }
        }
        if (isV4Mapped) {
            return EvaluateIpv4Bytes(
                bytes[12],
                bytes[13],
                bytes[14],
                bytes[15],
                tcpChecker,
                activeIpOut,
                activeIpCap,
                staleLoopbackOut,
                staleLoopbackCap);
        }

        if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr)) {
            if (tcpChecker.IsIpv6LoopbackListening()) {
                std::snprintf(activeIpOut, activeIpCap, "::1");
                return true;
            }
            if (staleLoopbackOut[0] == '\0') {
                std::snprintf(staleLoopbackOut, staleLoopbackCap, "::1");
            }
            return false;
        }

        FormatIpv6Address(sin6->sin6_addr, activeIpOut, activeIpCap);
        return true;
    }

    return false;
}

void ProbeCustomBlazeRedirector(const RedirectorProbeContext& ctx) noexcept {
    using FnWSAStartup  = int(WSAAPI*)(WORD, LPWSADATA);
    using FnGetAddrInfoW = INT(WSAAPI*)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);

    ScopedModuleHandle ws2Mod;
    ws2Mod.mod = LoadLibraryW(L"ws2_32.dll");
    if (!ws2Mod.mod) {
        log::Debug("StartupFlow: failed to load ws2_32.dll dynamically (err=%lu).", GetLastError());
        return;
    }

    const auto fnWsaStartup = reinterpret_cast<FnWSAStartup>(
        GetProcAddress(ws2Mod.mod, "WSAStartup"));
    const auto fnWsaCleanup = reinterpret_cast<ScopedWsaSession::FnWSACleanup>(
        GetProcAddress(ws2Mod.mod, "WSACleanup"));
    const auto fnGetAddrInfoW = reinterpret_cast<FnGetAddrInfoW>(
        GetProcAddress(ws2Mod.mod, "GetAddrInfoW"));
    const auto fnFreeAddrInfoW = reinterpret_cast<ScopedAddrInfo::FnFreeAddrInfoW>(
        GetProcAddress(ws2Mod.mod, "FreeAddrInfoW"));

    if (!fnWsaStartup || !fnWsaCleanup || !fnGetAddrInfoW || !fnFreeAddrInfoW) {
        log::Debug("StartupFlow: failed to resolve ws2_32.dll exports.");
        return;
    }

    WSADATA wsaData{};
    const int wsaErr = fnWsaStartup(MAKEWORD(2, 2), &wsaData);
    if (wsaErr != 0) {
        log::Debug("StartupFlow: WSAStartup failed during redirector probe (err=%d).", wsaErr);
        return;
    }

    ScopedWsaSession wsaSession;
    wsaSession.cleanup = fnWsaCleanup;
    wsaSession.active  = true;

    if (ctx.cancelled.load(std::memory_order_acquire)) {
        return;
    }

    ADDRINFOW hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    ScopedAddrInfo addrResult;
    addrResult.freeFn = fnFreeAddrInfoW;
    const INT gaiRes = fnGetAddrInfoW(kBlazeRedirectorHost, nullptr, &hints, &addrResult.head);
    if (gaiRes != 0) {
        log::Debug("StartupFlow: GetAddrInfoW(gosredirector.ea.com) returned %d.", gaiRes);
        return;
    }

    if (ctx.cancelled.load(std::memory_order_acquire)) {
        return;
    }

    TcpListenerChecker tcpChecker;
    char activeIp[64]{};
    char staleLoopbackIp[64]{};
    bool foundActive = false;

    for (const ADDRINFOW* ai = addrResult.head; ai != nullptr; ai = ai->ai_next) {
        if (ctx.cancelled.load(std::memory_order_acquire)) {
            return;
        }
        if (EvaluateAddrInfoNode(
                ai,
                tcpChecker,
                activeIp,
                sizeof(activeIp),
                staleLoopbackIp,
                sizeof(staleLoopbackIp))) {
            foundActive = true;
            break;
        }
    }

    if (ctx.cancelled.load(std::memory_order_acquire)) {
        return;
    }

    if (foundActive) {
        AcquireSRWLockExclusive(&g_redirectorStateLock);
        std::snprintf(g_customRedirectorIp, sizeof(g_customRedirectorIp), "%s", activeIp);
        ReleaseSRWLockExclusive(&g_redirectorStateLock);
        g_staleLoopbackDetected.store(false, std::memory_order_release);
        g_customRedirectorActive.store(true, std::memory_order_release);
        log::Debug("StartupFlow: async probe found active custom Blaze redirector (%s).", activeIp);
    } else if (staleLoopbackIp[0] != '\0') {
        AcquireSRWLockExclusive(&g_redirectorStateLock);
        std::snprintf(g_staleLoopbackIp, sizeof(g_staleLoopbackIp), "%s", staleLoopbackIp);
        ReleaseSRWLockExclusive(&g_redirectorStateLock);
        g_staleLoopbackDetected.store(true, std::memory_order_release);
        log::Debug(
            "StartupFlow: async probe saw %s for gosredirector.ea.com with no TCP 42127 listener.",
            staleLoopbackIp);
    } else {
        log::Debug("StartupFlow: async probe found no active custom Blaze redirector for gosredirector.ea.com.");
    }
}

VOID CALLBACK DetectCustomRedirectorWorkCallback(
    PTP_CALLBACK_INSTANCE /*instance*/,
    PVOID context,
    PTP_WORK /*work*/) {
    auto* ctx = static_cast<RedirectorProbeContext*>(context);
    if (!ctx) {
        return;
    }

    if (!ctx->cancelled.load(std::memory_order_acquire)) {
        ProbeCustomBlazeRedirector(*ctx);
    }

    // Mark finished only after all LoadLibraryW / FreeLibrary / Winsock calls return so
    // ShutdownStartupPopupBypassHook never blocks on LdrpLoaderLock inside DllMain.
    ctx->finished.store(true, std::memory_order_release);
    g_redirectorProbeCompleted.store(true, std::memory_order_release);
    if (ctx->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
}

bool IsProcessShuttingDown() noexcept {
    using FnRtlDllShutdownInProgress = BOOLEAN(NTAPI*)();
    if (HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll")) {
        if (auto fn = reinterpret_cast<FnRtlDllShutdownInProgress>(
                GetProcAddress(hNtdll, "RtlDllShutdownInProgress"))) {
            return fn() != FALSE;
        }
    }
    return false;
}

constexpr uintptr_t kIatSlotGethostbyname        = 0x1413AB050ULL; // NFS14.exe IAT slot for WS2_32.dll!gethostbyname
constexpr uintptr_t kThunkGethostbyname          = 0x140D0DEFCULL; // jmp qword ptr [rip + 0x69D14E] -> 0x1413AB050
using FnGetHostByName = hostent*(WSAAPI*)(const char* name);

std::atomic<FnGetHostByName> g_origGethostbyname{nullptr};
std::atomic<uint32_t>        g_activeDnsCalls{0};
std::atomic<bool>            g_loggedDnsRedirectOnce{false};
char                         g_configuredBlazeRedirector[256]{};

bool AsciiEqualsIgnoreCase(const char* a, size_t aLen, const char* b) noexcept {
    size_t i = 0;
    for (; i < aLen; ++i) {
        const char bc = b[i];
        if (bc == '\0') {
            return false;
        }
        unsigned char ac = static_cast<unsigned char>(a[i]);
        unsigned char uc = static_cast<unsigned char>(bc);
        if (ac >= 'A' && ac <= 'Z') {
            ac = static_cast<unsigned char>(ac + ('a' - 'A'));
        }
        if (uc >= 'A' && uc <= 'Z') {
            uc = static_cast<unsigned char>(uc + ('a' - 'A'));
        }
        if (ac != uc) {
            return false;
        }
    }
    return b[i] == '\0';
}

bool ShouldForwardBlazeHost(const char* name) noexcept {
    if (!name || name[0] == '\0') {
        return false;
    }
    size_t len = 0;
    while (len < 256u && name[len] != '\0') {
        ++len;
    }
    if (len == 0 || len >= 256u) {
        return false;
    }
    if (name[len - 1u] == '.') {
        --len;
        if (len == 0) {
            return false;
        }
    }

    // Exact Blaze / TurboRivals hostnames referenced by NFS14.exe.
    static constexpr const char* kBlazeHosts[] = {
        "gosredirector.ea.com",
        "gosredirector.online.ea.com",
        "gosredirector.scert.ea.com",
        "gosredirector.stest.ea.com",
        "demangler.ea.com",
        "gosca.ea.com",
        "peach.online.ea.com",
    };
    for (const char* host : kBlazeHosts) {
        if (AsciiEqualsIgnoreCase(name, len, host)) {
            return true;
        }
    }
    return false;
}

void FormatFirstHostentIpv4(const hostent* he, char* outBuf, size_t outCap) noexcept {
    if (!outBuf || outCap == 0) {
        return;
    }
    outBuf[0] = '\0';
    if (!he || he->h_addrtype != AF_INET || he->h_length < 4 || !he->h_addr_list || !he->h_addr_list[0]) {
        std::snprintf(outBuf, outCap, "unknown");
        return;
    }
    const auto* b = reinterpret_cast<const uint8_t*>(he->h_addr_list[0]);
    std::snprintf(outBuf, outCap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

hostent* WSAAPI Hooked_Gethostbyname(const char* name) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDnsCalls);
    const FnGetHostByName orig = g_origGethostbyname.load(std::memory_order_acquire);
    if (!orig) {
        return nullptr;
    }
    if (g_configuredBlazeRedirector[0] != '\0' && ShouldForwardBlazeHost(name)) {
        hostent* res = orig(g_configuredBlazeRedirector);
        if (!res) {
            const DWORD wsaErr = GetLastError();
            log::Warn(
                "BlazeRedirector: failed to resolve override '%s' for '%s' (err=%lu).",
                g_configuredBlazeRedirector,
                name,
                wsaErr);
            SetLastError(wsaErr);
            return nullptr;
        }
        char resolvedIp[32]{};
        FormatFirstHostentIpv4(res, resolvedIp, sizeof(resolvedIp));
        if (!g_loggedDnsRedirectOnce.exchange(true, std::memory_order_acq_rel)) {
            log::Info(
                "BlazeRedirector: redirected '%s' -> '%s' (resolved %s) via WS2_32!gethostbyname.",
                name,
                g_configuredBlazeRedirector,
                resolvedIp);
        } else {
            log::Debug(
                "BlazeRedirector: redirected '%s' -> '%s' (resolved %s).",
                name,
                g_configuredBlazeRedirector,
                resolvedIp);
        }
        return res;
    }
    if (name && name[0] != '\0') {
        log::Debug("BlazeRedirector: passthrough '%s'.", name);
    }
    return orig(name);
}

bool InstallBlazeRedirectorIatHook(const char* redirectHost) {
    if (!redirectHost || redirectHost[0] == '\0') {
        return false;
    }
    if (g_origGethostbyname.load(std::memory_order_acquire) != nullptr) {
        return true;
    }

    // Verify NFS14.exe's WS2_32.dll!gethostbyname import thunk @ 0x140D0DEFC:
    //   FF 25 4E D1 69 00   jmp qword ptr [rip + 0x69D14E]  (-> 0x1413AB050)
    static constexpr uint8_t kExpectedThunkBytes[6] = {
        0xFF, 0x25, 0x4E, 0xD1, 0x69, 0x00,
    };
    if (!mem::IsMemoryReadable(kThunkGethostbyname, sizeof(kExpectedThunkBytes)) ||
        !mem::IsMemoryReadable(kIatSlotGethostbyname, sizeof(uintptr_t)) ||
        std::memcmp(
            reinterpret_cast<const void*>(kThunkGethostbyname),
            kExpectedThunkBytes,
            sizeof(kExpectedThunkBytes)) != 0) {
        log::Warn("BlazeRedirector: gethostbyname IAT/thunk signature mismatch; skipping redirector hook.");
        return false;
    }

    const auto curSlot = *reinterpret_cast<const FnGetHostByName*>(kIatSlotGethostbyname);
    if (!curSlot) {
        log::Warn("BlazeRedirector: gethostbyname IAT slot 0x1413AB050 is null; skipping redirector hook.");
        return false;
    }

    std::snprintf(g_configuredBlazeRedirector, sizeof(g_configuredBlazeRedirector), "%s", redirectHost);
    g_loggedDnsRedirectOnce.store(false, std::memory_order_release);
    g_origGethostbyname.store(curSlot, std::memory_order_release);

    void* orig = nullptr;
    if (!mem::PatchVtableSlot(
            kIatSlotGethostbyname,
            reinterpret_cast<void*>(&Hooked_Gethostbyname),
            &orig)) {
        g_origGethostbyname.store(nullptr, std::memory_order_release);
        g_configuredBlazeRedirector[0] = '\0';
        log::Error("BlazeRedirector: failed to patch WS2_32!gethostbyname IAT slot 0x1413AB050.");
        return false;
    }
    if (orig) {
        g_origGethostbyname.store(reinterpret_cast<FnGetHostByName>(orig), std::memory_order_release);
    }

    log::Info(
        "BlazeRedirector: override active -> '%s' (hooked WS2_32!gethostbyname IAT slot 0x%llX).",
        g_configuredBlazeRedirector,
        static_cast<unsigned long long>(kIatSlotGethostbyname));
    return true;
}

void ShutdownBlazeRedirectorIatHook() {
    if (const FnGetHostByName orig = g_origGethostbyname.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(
            kIatSlotGethostbyname,
            reinterpret_cast<void*>(orig),
            nullptr);
        if (ru::hooks::DrainActiveCalls(g_activeDnsCalls, 200)) {
            g_origGethostbyname.store(nullptr, std::memory_order_release);
            g_configuredBlazeRedirector[0] = '\0';
        } else {
            log::Warn("BlazeRedirector: active gethostbyname calls did not drain during shutdown; retaining detour.");
        }
    }
}

void __fastcall Hooked_ClientPresenceEntityEvent(void* self, const EntityEventView* ev) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePresenceCalls);
    if (self != nullptr && ev != nullptr && ev->eventId == kEventIdBootSignIn && Config::Get().skipServerShutdownPopups) {
        if (g_redirectorProbeStarted.load(std::memory_order_acquire) &&
            !g_redirectorProbeCompleted.load(std::memory_order_acquire)) {
            const ULONGLONG deadline = GetTickCount64() + 150ULL;
            while (!g_redirectorProbeCompleted.load(std::memory_order_acquire) &&
                   GetTickCount64() < deadline) {
                Sleep(5);
            }
        }
        if (g_customRedirectorActive.load(std::memory_order_acquire)) {
            char ipBuf[64]{};
            AcquireSRWLockShared(&g_redirectorStateLock);
            std::snprintf(ipBuf, sizeof(ipBuf), "%s", g_customRedirectorIp);
            ReleaseSRWLockShared(&g_redirectorStateLock);
            log::Info(
                "StartupFlow: custom Blaze redirector detected for gosredirector.ea.com (%s); keeping boot sign-in active.",
                ipBuf[0] != '\0' ? ipBuf : "unknown");
        } else {
            auto getOnlineMgr = reinterpret_cast<FnGetOnlineManager>(kAddrGetOnlineManager);
            auto onSkipSignIn = reinterpret_cast<FnOnlineManagerOnSkipSignIn>(kAddrOnlineManagerOnSkipSignIn);
            auto fireEvent    = reinterpret_cast<FnEntityFireEvent>(kAddrEntityFireEvent);

            if (void* mgr = getOnlineMgr()) {
                onSkipSignIn(mgr);
            }

            // ClientPresenceEntity layout verified @ 0x14085CC4A..0x14085CC55:
            //   +0x20 = EntityBus* m_entityBus
            //   +0x28 = const PresenceEntityData* m_data
            const auto selfAddr = reinterpret_cast<uintptr_t>(self);
            void* entityBus     = *reinterpret_cast<void* const*>(selfAddr + 0x20ULL);
            const void* data    = *reinterpret_cast<const void* const*>(selfAddr + 0x28ULL);
            fireEvent(self, entityBus, data, kEventIdSignInSucceeded);

            if (g_staleLoopbackDetected.load(std::memory_order_acquire)) {
                char staleBuf[64]{};
                AcquireSRWLockShared(&g_redirectorStateLock);
                std::snprintf(staleBuf, sizeof(staleBuf), "%s", g_staleLoopbackIp);
                ReleaseSRWLockShared(&g_redirectorStateLock);
                log::Info(
                    "StartupFlow: gosredirector.ea.com resolves to %s but nothing is listening on TCP 42127 (stale hosts entry?); skipping dead Blaze sign-in.",
                    staleBuf[0] != '\0' ? staleBuf : "127.0.0.1");
            } else {
                log::Info("StartupFlow: skipped dead Blaze server sign-in (00090005 / shutdown popups bypassed -> Offline Singleplayer).");
            }
            return;
        }
    }

    if (const FnEntityEvent orig = g_origClientPresenceEvent.load(std::memory_order_acquire)) {
        orig(self, ev);
    }
}

std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_skipIntroEnabled{false};
std::atomic<bool> g_skippableAnyKeyEnabled{false};
std::atomic<PostUISystemUpdateCallback> g_postUiUpdateCallback{nullptr};

// ============================================================================
// Tracked FrontEnd Splash Flow State (Protected by SRWLOCK, never held across calls)
// ============================================================================

SRWLOCK g_splashStateLock = SRWLOCK_INIT;

std::atomic<uintptr_t> g_bootLogoEntity{0};
uintptr_t g_logoLoopEntity = 0;
uintptr_t g_gameIntroEntity = 0;

std::atomic<uint32_t> g_bootLogoDataId{0};
std::atomic<uint32_t> g_logoLoopDataId{0};
std::atomic<uint32_t> g_gameIntroDataId{0};

bool g_delayedLoopPlayFired       = false;
bool g_suppressNextDelayedLoopPlay = false;
std::atomic<bool> g_logoLoopStopRequested{false};
std::atomic<bool>      g_splashFlowBypassedAttract{false};
std::atomic<bool>      g_bootLogoManuallySkipped{false};
std::atomic<uintptr_t> g_cachedAttractDelayData{0};

// ============================================================================
// XInput Dynamic Binding (No Static Import Dependency)
// ============================================================================

#pragma pack(push, 1)
struct XInputGamepadState {
    uint16_t wButtons;
    uint8_t  bLeftTrigger;
    uint8_t  bRightTrigger;
    int16_t  sThumbLX;
    int16_t  sThumbLY;
    int16_t  sThumbRX;
    int16_t  sThumbRY;
};

struct XInputStatePacket {
    uint32_t           dwPacketNumber;
    XInputGamepadState Gamepad;
};
#pragma pack(pop)
static_assert(sizeof(XInputGamepadState) == 12, "Unexpected XInputGamepadState size!");
static_assert(sizeof(XInputStatePacket) == 16, "Unexpected XInputStatePacket size!");

using FnXInputGetState = DWORD(WINAPI*)(DWORD dwUserIndex, XInputStatePacket* pState);

constexpr uint8_t kXInputTriggerThreshold = 45u;
constexpr uint16_t kXInputBitLeftTrigger  = 1u << 0;
constexpr uint16_t kXInputBitRightTrigger = 1u << 1;

std::atomic<FnXInputGetState> g_xinputGetState{nullptr};
ULONGLONG g_nextXInputModuleProbeTick = 0;

FnXInputGetState ResolveXInputGetState() noexcept {
    if (FnXInputGetState cached = g_xinputGetState.load(std::memory_order_acquire)) {
        return cached;
    }

    const ULONGLONG now = GetTickCount64();
    if (now < g_nextXInputModuleProbeTick) {
        return nullptr;
    }
    g_nextXInputModuleProbeTick = now + 500ULL;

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
        // Prefer ordinal 100 (XInputGetStateEx) only if standard XInputGetState is absent;
        // standard "XInputGetState" covers all buttons + triggers needed for intro skip.
        auto fn = reinterpret_cast<FnXInputGetState>(GetProcAddress(mod, "XInputGetState"));
        if (fn) {
            g_xinputGetState.store(fn, std::memory_order_release);
            return fn;
        }
    }
    return nullptr;
}

// ============================================================================
// Rising-Edge Input & Post-Skip Bleed Suppression State (UI Thread Only)
// ============================================================================

struct InputSnapshot {
    uint64_t vkBits[4]{};          // 256 virtual-key down bits
    uint32_t xinputMask[4]{};      // 16 digital button bits + 2 trigger bits per XInput pad
    uint64_t uiActionBits[2]{};    // 78 Frostbite UIInputAction bits (DirectInput pads/wheels)
};

InputSnapshot g_prevInput{};
uintptr_t     g_trackedPlayingSlot     = 0;
uint32_t      g_trackedPlayingDataId   = 0;
bool          g_wasForegroundLastFrame = false;

bool          g_swallowHeldSkipInput   = false;
float         g_swallowElapsedSec      = 0.0f;
constexpr float kVanillaFrameDtSec     = 1.0f / 30.0f; // Vanilla NFS14 30 FPS frame step (33.33 ms)
constexpr float kMaxSwallowHoldSec     = 2.5f;
constexpr float kPostSkipIgnoreSec     = 0.20f;        // 6 frames @ 30 FPS (survives 50-67 ms transition hitch)
constexpr float kHeldSkipIgnoreSec     = 0.15f;        // ~4.5 frames @ 30 FPS post-release tail guard

ULONGLONG     g_xinputRetryTick[4]{};
bool          g_xinputConnected[4]{true, true, true, true};

// ============================================================================
// SEH-Guarded Low-Level Frostbite Struct Readers & Mutators
// ============================================================================

bool ReadPlayVideoEntityInfoSeh(
    uintptr_t entityAddr,
    uintptr_t& outEntityBus,
    uintptr_t& outDataAddr,
    const char*& outMovieName,
    bool& outIsPlaying) noexcept {
    outEntityBus = 0;
    outDataAddr  = 0;
    outMovieName = nullptr;
    outIsPlaying = false;

    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }

    __try {
        outEntityBus = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffEntityBus);
        outDataAddr  = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffEntityData);
        outIsPlaying = (*reinterpret_cast<const uint8_t*>(entityAddr + kOffEntityIsPlaying) != 0);

        if (!ru::seh::IsPlausibleUserPtr(outDataAddr)) {
            return false;
        }

        const uintptr_t movieAsset = *reinterpret_cast<const uintptr_t*>(outDataAddr + kOffDataMovieAsset);
        if (ru::seh::IsPlausibleUserPtr(movieAsset)) {
            const char* namePtr = *reinterpret_cast<const char* const*>(movieAsset + kOffAssetName);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(namePtr)) && namePtr[0] != '\0') {
                outMovieName = namePtr;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outEntityBus = 0;
        outDataAddr  = 0;
        outMovieName = nullptr;
        outIsPlaying = false;
        return false;
    }
}

bool ReadEntityEventIdSeh(const void* entityEvent, uint32_t& outEventId) noexcept {
    outEventId = 0;
    const auto addr = reinterpret_cast<uintptr_t>(entityEvent);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        outEventId = *reinterpret_cast<const uint32_t*>(addr + kOffEventId);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outEventId = 0;
        return false;
    }
}

bool ParseUnsignedDecimalId(const char* str, uint32_t& outValue) noexcept {
    outValue = 0;
    if (!str || str[0] < '0' || str[0] > '9') {
        return false;
    }
    uint64_t accum = 0;
    for (size_t i = 0; i < 16 && str[i] != '\0'; ++i) {
        const char c = str[i];
        if (c < '0' || c > '9') {
            return false;
        }
        accum = accum * 10u + static_cast<uint64_t>(c - '0');
        if (accum > 0xFFFFFFFFULL) {
            return false;
        }
    }
    outValue = static_cast<uint32_t>(accum);
    return true;
}

struct VideoSlotSnapshot {
    uintptr_t slotAddr;
    uint32_t  videoDataId;
    bool      hasId;
    bool      hasQueuedStart;
    bool      isPlaying;
    bool      hasStartedPlayback;
    bool      hasMoviePlayer;
    bool      stopGuardClear;
};

bool InspectVideoSlotSeh(uintptr_t slotAddr, VideoSlotSnapshot& outSnap) noexcept {
    outSnap = {};
    outSnap.slotAddr = slotAddr;
    if (!ru::seh::IsPlausibleUserPtr(slotAddr)) {
        return false;
    }
    __try {
        const long stopGuard       = *reinterpret_cast<const volatile long*>(slotAddr + kOffSlotStopGuard);
        const uintptr_t playerPtr  = *reinterpret_cast<const uintptr_t*>(slotAddr + kOffSlotMoviePlayer);
        const uint8_t isPlaying    = *reinterpret_cast<const uint8_t*>(slotAddr + kOffSlotIsPlaying);
        const uint8_t queuedStart  = *reinterpret_cast<const uint8_t*>(slotAddr + kOffSlotHasQueuedStart);
        const uint8_t startedPlay  = *reinterpret_cast<const uint8_t*>(slotAddr + kOffSlotHasStartedPlayback);
        const char* idCstr         = *reinterpret_cast<const char* const*>(slotAddr + kOffSlotVideoIdCstr);

        outSnap.stopGuardClear     = (stopGuard == 0);
        outSnap.hasMoviePlayer     = ru::seh::IsPlausibleUserPtr(playerPtr);
        outSnap.isPlaying          = (isPlaying != 0);
        outSnap.hasQueuedStart     = (queuedStart != 0);
        outSnap.hasStartedPlayback = (startedPlay != 0);

        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(idCstr))) {
            uint32_t parsed = 0;
            if (ParseUnsignedDecimalId(idCstr, parsed)) {
                outSnap.videoDataId = parsed;
                outSnap.hasId = true;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outSnap = {};
        return false;
    }
}

void ForceSlotAllowSkipSeh(uintptr_t slotAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(slotAddr)) {
        return;
    }
    __try {
        *reinterpret_cast<uint8_t*>(slotAddr + kOffSlotAllowSkip) = 1u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void SetUIInputIgnoreTimerAtLeastSeh(uintptr_t uiSystemAddr, float minSeconds) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(uiSystemAddr)) {
        return;
    }
    __try {
        const uintptr_t inputMgr = *reinterpret_cast<const uintptr_t*>(uiSystemAddr + kOffUISystemInputMgr);
        if (!ru::seh::IsPlausibleUserPtr(inputMgr)) {
            return;
        }
        float* timerPtr = reinterpret_cast<float*>(inputMgr + kOffUIInputIgnoreTimer);
        const float cur = *timerPtr;
        if (!std::isfinite(cur) || cur < minSeconds) {
            *timerPtr = minSeconds;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool ReadFrostbiteUIActionConceptsSeh(
    uintptr_t uiSystemAddr,
    uintptr_t& outBorderInputNode,
    uint32_t (&outConcepts)[kUIInputActionCount],
    size_t& outCount) noexcept {
    outBorderInputNode = 0;
    outCount           = 0;
    if (!ru::seh::IsPlausibleUserPtr(uiSystemAddr)) {
        return false;
    }
    __try {
        const uintptr_t borderInputNode = *reinterpret_cast<const uintptr_t*>(kGlobalBorderInputNodePtr);
        const uintptr_t inputMgr        = *reinterpret_cast<const uintptr_t*>(uiSystemAddr + kOffUISystemInputMgr);
        if (!ru::seh::IsPlausibleAlignedPtr(borderInputNode, 8u) ||
            !ru::seh::IsPlausibleAlignedPtr(inputMgr, 8u)) {
            return false;
        }
        const uintptr_t inputCache = *reinterpret_cast<const uintptr_t*>(borderInputNode + 0x70ULL);
        if (!ru::seh::IsPlausibleAlignedPtr(inputCache, 8u)) {
            return false;
        }

        const auto* begin = *reinterpret_cast<const int32_t* const*>(inputMgr + kOffUIInputActionVecBegin);
        const auto* end   = *reinterpret_cast<const int32_t* const*>(inputMgr + kOffUIInputActionVecEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return false;
        }

        const size_t count = fb::min<size_t>(static_cast<size_t>(end - begin), kUIInputActionCount);
        for (size_t i = 0; i < count; ++i) {
            outConcepts[i] = static_cast<uint32_t>(begin[i]);
        }
        outBorderInputNode = borderInputNode;
        outCount           = count;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBorderInputNode = 0;
        outCount           = 0;
        return false;
    }
}

void SampleFrostbiteUIActionsSeh(uintptr_t uiSystemAddr, uint64_t (&outActionBits)[2]) noexcept {
    outActionBits[0] = 0;
    outActionBits[1] = 0;

    uintptr_t borderInputNode = 0;
    uint32_t concepts[kUIInputActionCount]{};
    size_t count = 0;
    if (!ReadFrostbiteUIActionConceptsSeh(uiSystemAddr, borderInputNode, concepts, count)) {
        return;
    }

    // Call InputManager::getLevel (0x14028AB50 -> evaluateConcept 0x14028A320) OUTSIDE SEH
    // because evaluateConcept acquires a global CS under /EHs.
    auto getLevel = reinterpret_cast<FnInputCacheGetLevel>(kAddrInputCacheGetLevel);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t conceptId = concepts[i];
        if (conceptId >= kInputConceptCount) {
            continue;
        }
        const float level = getLevel(reinterpret_cast<void*>(borderInputNode), conceptId, true);
        if (std::isfinite(level) && std::fabs(level) > 0.75f) {
            outActionBits[i >> 6] |= (1ULL << (i & 63u));
        }
    }
}

IntroMovieKind ClassifyIntroMovie(const char* movieName) noexcept {
    if (!movieName || movieName[0] == '\0') {
        return IntroMovieKind::Other;
    }
    if (_stricmp(movieName, kMovieBootLogo) == 0) {
        return IntroMovieKind::BootLogo;
    }
    if (_stricmp(movieName, kMovieLogoLoop) == 0) {
        return IntroMovieKind::LogoLoop;
    }
    if (_stricmp(movieName, kMovieGameIntro) == 0) {
        return IntroMovieKind::GameIntro;
    }
    return IntroMovieKind::Other;
}

const char* DescribeMovieKind(IntroMovieKind kind) noexcept {
    switch (kind) {
        case IntroMovieKind::BootLogo:  return kMovieBootLogo;
        case IntroMovieKind::LogoLoop:  return kMovieLogoLoop;
        case IntroMovieKind::GameIntro: return kMovieGameIntro;
        default:                        return "Unknown";
    }
}

// ============================================================================
// Foreground Window & Any-Key / Mouse / Controller Polling
// ============================================================================

bool IsCurrentProcessForeground() noexcept {
    const HWND fg = GetForegroundWindow();
    if (!fg || IsIconic(fg)) {
        return false;
    }
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    return fgPid == GetCurrentProcessId();
}

// Explicit list of physical keyboard keys & mouse buttons (excludes VK_LWIN / VK_RWIN
// and unassigned/OEM-reserved codes so Windows overlay shortcuts or ghost codes never fire).
constexpr uint8_t kPolledVirtualKeys[] = {
    VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2,
    VK_BACK, VK_TAB, VK_CLEAR, VK_RETURN,
    VK_PAUSE, VK_CAPITAL, VK_ESCAPE, VK_SPACE,
    VK_PRIOR, VK_NEXT, VK_END, VK_HOME, VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN,
    VK_SELECT, VK_INSERT, VK_DELETE, VK_HELP,
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
    'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
    VK_APPS,
    VK_NUMPAD0, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4,
    VK_NUMPAD5, VK_NUMPAD6, VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9,
    VK_MULTIPLY, VK_ADD, VK_SEPARATOR, VK_SUBTRACT, VK_DECIMAL, VK_DIVIDE,
    VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6,
    VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
    VK_NUMLOCK, VK_SCROLL,
    VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU,
    VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS, VK_OEM_PERIOD,
    VK_OEM_2, VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6, VK_OEM_7, VK_OEM_8, VK_OEM_102,
};

void CaptureCurrentInput(uintptr_t uiSystemAddr, InputSnapshot& outSnap) noexcept {
    outSnap = {};

    for (uint8_t vk : kPolledVirtualKeys) {
        if ((GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0) {
            outSnap.vkBits[vk >> 6] |= (1ULL << (vk & 63u));
        }
    }

    if (FnXInputGetState xinputGetState = ResolveXInputGetState()) {
        const ULONGLONG now = GetTickCount64();
        for (DWORD pad = 0; pad < 4; ++pad) {
            if (!g_xinputConnected[pad] && now < g_xinputRetryTick[pad]) {
                continue;
            }
            XInputStatePacket state{};
            const DWORD res = xinputGetState(pad, &state);
            if (res == ERROR_SUCCESS) {
                g_xinputConnected[pad] = true;
                uint32_t mask = static_cast<uint32_t>(state.Gamepad.wButtons) << 2;
                if (state.Gamepad.bLeftTrigger > kXInputTriggerThreshold) {
                    mask |= kXInputBitLeftTrigger;
                }
                if (state.Gamepad.bRightTrigger > kXInputTriggerThreshold) {
                    mask |= kXInputBitRightTrigger;
                }
                outSnap.xinputMask[pad] = mask;
            } else {
                g_xinputConnected[pad] = false;
                g_xinputRetryTick[pad] = now + 250ULL;
            }
        }
    }

    SampleFrostbiteUIActionsSeh(uiSystemAddr, outSnap.uiActionBits);
}

bool HasAnyInputDown(const InputSnapshot& snap) noexcept {
    for (uint64_t w : snap.vkBits) {
        if (w != 0) return true;
    }
    for (uint32_t m : snap.xinputMask) {
        if (m != 0) return true;
    }
    for (uint64_t a : snap.uiActionBits) {
        if (a != 0) return true;
    }
    return false;
}

bool HasRisingEdgeInput(const InputSnapshot& prev, const InputSnapshot& cur) noexcept {
    for (size_t i = 0; i < 4; ++i) {
        if ((cur.vkBits[i] & ~prev.vkBits[i]) != 0) {
            return true;
        }
    }
    for (size_t i = 0; i < 4; ++i) {
        if ((cur.xinputMask[i] & ~prev.xinputMask[i]) != 0) {
            return true;
        }
    }
    for (size_t i = 0; i < 2; ++i) {
        if ((cur.uiActionBits[i] & ~prev.uiActionBits[i]) != 0) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// Seamless Title-Screen Background Loop Handoff Helper
// ============================================================================
// In levels/frontend/highqualitysplashflow:
// - 8e4f36f8 (Rivals_Logo_Boot_Flow_G4, ~9.5s) starts at t=0 alongside 1cc1ec0f (Delay=9.0s).
// - At t=9.0s, 1cc1ec0f.Out fires Play on 87ccd7fc (Rivals_Logo_Loop_G4) so the Title screen
//   has an animated background when AttractScreen enables at t=9.5s.
// When Rivals_Logo_Boot_Flow_G4 is skipped early (at t=0 via SkipIntro or at t<9.0s via key),
// starting Rivals_Logo_Loop_G4 immediately prevents a dead black background behind AttractScreen,
// AND suppressing the stale 9.0s DelayEntity Play prevents Rivals_Logo_Loop_G4 from restarting
// or popping up over Game_Intro_1088 / Main Menu if the user advances past AttractScreen < 9.0s.

void StartLogoLoopEarlyIfNeeded(uintptr_t bootLogoBus) noexcept {
    uintptr_t loopEntityToPlay = 0;

    AcquireSRWLockExclusive(&g_splashStateLock);
    if (!g_delayedLoopPlayFired &&
        !g_logoLoopStopRequested &&
        !g_suppressNextDelayedLoopPlay &&
        g_logoLoopEntity != 0) {
        uintptr_t loopBus   = 0;
        uintptr_t loopData  = 0;
        const char* loopName = nullptr;
        bool loopPlaying    = false;
        if (ReadPlayVideoEntityInfoSeh(g_logoLoopEntity, loopBus, loopData, loopName, loopPlaying) &&
            ClassifyIntroMovie(loopName) == IntroMovieKind::LogoLoop &&
            loopBus == bootLogoBus &&
            !loopPlaying) {
            g_suppressNextDelayedLoopPlay = true;
            loopEntityToPlay = g_logoLoopEntity;
        }
    }
    ReleaseSRWLockExclusive(&g_splashStateLock);

    if (loopEntityToPlay != 0) {
        auto playFn = reinterpret_cast<FnPlayVideoPlay>(kAddrPlayVideoPlay);
        playFn(reinterpret_cast<void*>(loopEntityToPlay));
        log::Debug("IntroSkipFix: Started '%s' immediately behind AttractScreen (armed 9.0s delay guard).",
                   kMovieLogoLoop);
    }
}

void UntrackPlayVideoEntity(uintptr_t entityAddr) noexcept {
    AcquireSRWLockExclusive(&g_splashStateLock);
    if (entityAddr == g_bootLogoEntity) {
        g_bootLogoEntity       = 0;
        g_bootLogoDataId       = 0;
        g_splashFlowBypassedAttract.store(false, std::memory_order_release);
    }
    if (entityAddr == g_logoLoopEntity) {
        g_logoLoopEntity             = 0;
        g_logoLoopDataId             = 0;
        g_delayedLoopPlayFired       = false;
        g_suppressNextDelayedLoopPlay = false;
        g_logoLoopStopRequested      = false;
    }
    if (entityAddr == g_gameIntroEntity) {
        g_gameIntroEntity = 0;
        g_gameIntroDataId = 0;
    }
    ReleaseSRWLockExclusive(&g_splashStateLock);
}

// ============================================================================
// Native AttractScreen Bypass Helpers (No Hacks, Pure SEH)
// ============================================================================

bool EqualsAssetNameIgnoreCase(const char* a, const char* b) noexcept {
    if (!a || !b) {
        return false;
    }
    size_t i = 0;
    for (; a[i] != '\0' && b[i] != '\0'; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca == '\\') ca = '/';
        if (cb == '\\') cb = '/';
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return a[i] == '\0' && b[i] == '\0';
}

bool RewireSplashFlowBypassAttractScreenSeh(uintptr_t subWorldAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(subWorldAddr)) {
        return false;
    }
    __try {
        const uintptr_t ifaceAddr = *reinterpret_cast<const uintptr_t*>(subWorldAddr + kOffSubWorldInterface);
        if (!ru::seh::IsPlausibleUserPtr(ifaceAddr) ||
            *reinterpret_cast<const uintptr_t*>(ifaceAddr) != kVtableInterfaceDescriptorData) {
            return false;
        }
        const uintptr_t connsArr = *reinterpret_cast<const uintptr_t*>(subWorldAddr + kOffEntityBusEventConnections);
        if (!ru::seh::IsPlausibleUserPtr(connsArr)) {
            return false;
        }
        const int32_t count = *reinterpret_cast<const int32_t*>(connsArr - sizeof(int32_t));
        if (count <= 0 || count > 512) {
            return false;
        }
        auto* conns = reinterpret_cast<SplashEventConnectionView*>(connsArr);

        // Verify this SubWorldData exports the native AttractScreen bypass (0xBCB68BC6).
        bool hasBypassPort = false;
        for (int32_t i = 0; i < count; ++i) {
            if (conns[i].target == ifaceAddr && conns[i].targetEventId == kEventSkipAttractOut) {
                hasBypassPort = true;
                break;
            }
        }
        if (!hasBypassPort) {
            return false;
        }

        // Rewire BootLogo.OnMovieDone (0x5F7A2F17) -> AttractScreen.Enable (0x8BA423E4)
        // to the native AttractScreen bypass output port (0xBCB68BC6).
        for (int32_t i = 0; i < count; ++i) {
            SplashEventConnectionView& c = conns[i];
            if (c.sourceEventId != kEventOnMovieDone || c.targetEventId != kEventEnable) {
                continue;
            }
            if (!ru::seh::IsPlausibleUserPtr(c.source) || !ru::seh::IsPlausibleUserPtr(c.target)) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(c.source) != kVtablePlayVideoEntityData ||
                *reinterpret_cast<const uintptr_t*>(c.target) != kVtableUIScreenRenderEntityData) {
                continue;
            }
            const uintptr_t movieAsset = *reinterpret_cast<const uintptr_t*>(c.source + kOffDataMovieAsset);
            if (!ru::seh::IsPlausibleUserPtr(movieAsset)) {
                continue;
            }
            const char* movieName = *reinterpret_cast<const char* const*>(movieAsset + kOffAssetName);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(movieName)) ||
                !EqualsAssetNameIgnoreCase(movieName, kMovieBootLogo)) {
                continue;
            }
            c.target        = ifaceAddr;
            c.targetEventId = kEventSkipAttractOut;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PatchAttractDelayEntityDataSeh(uintptr_t delayDataAddr, float targetDelaySec) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(delayDataAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(delayDataAddr) != kVtableDelayEntityData) {
            return false;
        }
        // Only patch AttractScreen Inst #14 (AutoStart == 1, initial 4.0s wait before Enter/A prompt).
        // Never touch Inst #15 (AutoStart == 0, Delay == 1.0s) or any post-Enter transition timers.
        if (*reinterpret_cast<const uint8_t*>(delayDataAddr + kOffDelayEntityAutoStart) == 0u) {
            return false;
        }
        auto* delayPtr = reinterpret_cast<float*>(delayDataAddr + kOffDelayEntityDelay);
        const float cur = *delayPtr;
        if (!std::isfinite(cur) || cur < 0.0f || cur > 5.0f) {
            return false;
        }
        *delayPtr = targetDelaySec;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool FindAndPatchAttractDelaySeh(
    uintptr_t widgetBpAddr,
    float targetDelaySec,
    uintptr_t& outDelayDataAddr) noexcept {
    outDelayDataAddr = 0;
    if (!ru::seh::IsPlausibleUserPtr(widgetBpAddr)) {
        return false;
    }
    __try {
        const uintptr_t widgetData = *reinterpret_cast<const uintptr_t*>(widgetBpAddr + kOffObjectBlueprintObject);
        if (!ru::seh::IsPlausibleUserPtr(widgetData)) {
            return false;
        }
        const uintptr_t compArr = *reinterpret_cast<const uintptr_t*>(widgetData + kOffWidgetEntityComponents);
        if (!ru::seh::IsPlausibleUserPtr(compArr)) {
            return false;
        }
        const int32_t count = *reinterpret_cast<const int32_t*>(compArr - sizeof(int32_t));
        if (count <= 0 || count > 256) {
            return false;
        }
        const auto* comps = reinterpret_cast<const uintptr_t*>(compArr);
        for (int32_t i = 0; i < count; ++i) {
            const uintptr_t elem = comps[i];
            if (!ru::seh::IsPlausibleUserPtr(elem)) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(elem) != kVtableDelayEntityData) {
                continue;
            }
            if (*reinterpret_cast<const uint8_t*>(elem + kOffDelayEntityAutoStart) == 0u) {
                continue;
            }
            auto* delayPtr = reinterpret_cast<float*>(elem + kOffDelayEntityDelay);
            const float cur = *delayPtr;
            if (!std::isfinite(cur) || cur < 0.0f || cur > 5.0f) {
                continue;
            }
            *delayPtr        = targetDelaySec;
            outDelayDataAddr = elem;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outDelayDataAddr = 0;
        return false;
    }
}

void OnPreInstantiateBootflowBlueprint(void* dataBusPtr, const char* rawAssetName) {
    if (!dataBusPtr || !rawAssetName || rawAssetName[0] == '\0') {
        return;
    }

    if (EqualsAssetNameIgnoreCase(rawAssetName, "Levels/FrontEnd/HighQualitySplashFlow") ||
        EqualsAssetNameIgnoreCase(rawAssetName, "Levels/FrontEnd/SplashFlow")) {
        g_bootLogoManuallySkipped.store(false, std::memory_order_release);
        g_cachedAttractDelayData.store(0u, std::memory_order_release);
        bool bypassed = false;
        if (g_skipIntroEnabled.load(std::memory_order_acquire) &&
            RewireSplashFlowBypassAttractScreenSeh(reinterpret_cast<uintptr_t>(dataBusPtr))) {
            bypassed = true;
            log::Info("IntroSkipFix: Rewired '%s' BootLogo.OnMovieDone -> native AttractScreen bypass (0xBCB68BC6).",
                      rawAssetName);
        }
        g_splashFlowBypassedAttract.store(bypassed, std::memory_order_release);
        return;
    }

    if (EqualsAssetNameIgnoreCase(rawAssetName, "UI/Bootflow/AttractScreen")) {
        const bool skipWait = g_bootLogoManuallySkipped.load(std::memory_order_acquire);
        const float targetDelay = skipWait ? 0.0f : kVanillaAttractDelaySec;
        uintptr_t delayDataAddr = 0;
        if (FindAndPatchAttractDelaySeh(reinterpret_cast<uintptr_t>(dataBusPtr), targetDelay, delayDataAddr)) {
            g_cachedAttractDelayData.store(delayDataAddr, std::memory_order_release);
            log::Info("IntroSkipFix: Set UI/Bootflow/AttractScreen initial delay to %.1fs (manualIntroSkip=%d).",
                      targetDelay,
                      skipWait ? 1 : 0);
        }
    }
}

// ============================================================================
// Hook Detours
// ============================================================================

void* __fastcall Hooked_PlayVideoCreate(void* creator, void* initInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    const FnPlayVideoCreate orig = g_origPlayVideoCreate.load(std::memory_order_acquire);
    if (!orig) {
        return nullptr;
    }
    void* created = orig(creator, initInfo);
    const auto entityAddr = reinterpret_cast<uintptr_t>(created);
    if (!entityAddr) {
        return created;
    }

    uintptr_t entityBus = 0;
    uintptr_t dataAddr  = 0;
    const char* movieName = nullptr;
    bool isPlaying = false;
    if (!ReadPlayVideoEntityInfoSeh(entityAddr, entityBus, dataAddr, movieName, isPlaying)) {
        return created;
    }

    const IntroMovieKind kind = ClassifyIntroMovie(movieName);
    if (kind == IntroMovieKind::Other) {
        return created;
    }

    const uint32_t dataId = static_cast<uint32_t>(dataAddr);
    AcquireSRWLockExclusive(&g_splashStateLock);
    if (kind == IntroMovieKind::BootLogo) {
        g_bootLogoEntity = entityAddr;
        g_bootLogoDataId = dataId;
    } else if (kind == IntroMovieKind::LogoLoop) {
        g_logoLoopEntity             = entityAddr;
        g_logoLoopDataId             = dataId;
        g_delayedLoopPlayFired       = false;
        g_suppressNextDelayedLoopPlay = false;
        g_logoLoopStopRequested      = false;
    } else if (kind == IntroMovieKind::GameIntro) {
        g_gameIntroEntity = entityAddr;
        g_gameIntroDataId = dataId;
    }
    ReleaseSRWLockExclusive(&g_splashStateLock);

    log::Debug("IntroSkipFix: Tracked FrontEnd ClientPlayVideoEntity 0x%llX ('%s', videoId=%u).",
               static_cast<unsigned long long>(entityAddr), movieName, dataId);
    return created;
}

void __fastcall Hooked_PlayVideoOnDeinit(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    UntrackPlayVideoEntity(reinterpret_cast<uintptr_t>(self));
    if (const FnPlayVideoOnDeinit orig = g_origPlayVideoOnDeinit.load(std::memory_order_acquire)) {
        orig(self);
    }
}

void* __fastcall Hooked_PlayVideoDtor(void* self, uint32_t flags) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    UntrackPlayVideoEntity(reinterpret_cast<uintptr_t>(self));
    const FnPlayVideoDtor orig = g_origPlayVideoDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

void __fastcall Hooked_PlayVideoEvent(void* self, void* entityEvent) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    auto callOrig = [&]() {
        if (const FnPlayVideoEvent orig = g_origPlayVideoEvent.load(std::memory_order_acquire)) {
            orig(self, entityEvent);
        }
    };

    const auto entityAddr = reinterpret_cast<uintptr_t>(self);
    uint32_t eventId = 0;
    if (!ReadEntityEventIdSeh(entityEvent, eventId)) {
        callOrig();
        return;
    }

    if (eventId != kEventPlay && eventId != kEventSkip) {
        callOrig();
        return;
    }

    uintptr_t entityBus = 0;
    uintptr_t dataAddr  = 0;
    const char* movieName = nullptr;
    bool isPlaying = false;
    if (!ReadPlayVideoEntityInfoSeh(entityAddr, entityBus, dataAddr, movieName, isPlaying)) {
        callOrig();
        return;
    }

    const IntroMovieKind kind = ClassifyIntroMovie(movieName);
    if (kind == IntroMovieKind::Other) {
        // Career, tutorial, assignment, vehicle-reveal, and story cutscenes: 100% untouched.
        callOrig();
        return;
    }

    const uint32_t dataId = static_cast<uint32_t>(dataAddr);

    if (kind == IntroMovieKind::LogoLoop) {
        if (eventId == kEventPlay) {
            bool suppressDelayedPlay = false;
            AcquireSRWLockExclusive(&g_splashStateLock);
            g_logoLoopEntity = entityAddr;
            g_logoLoopDataId = dataId;
            if (g_suppressNextDelayedLoopPlay) {
                g_suppressNextDelayedLoopPlay = false;
                g_delayedLoopPlayFired = true;
                suppressDelayedPlay = true;
            } else {
                g_delayedLoopPlayFired  = true;
                g_logoLoopStopRequested = false;
            }
            ReleaseSRWLockExclusive(&g_splashStateLock);

            if (suppressDelayedPlay) {
                log::Debug("IntroSkipFix: Suppressed redundant 9.0s delayed Play on '%s'.", kMovieLogoLoop);
                return;
            }
        } else if (eventId == kEventSkip) {
            AcquireSRWLockExclusive(&g_splashStateLock);
            g_logoLoopEntity        = entityAddr;
            g_logoLoopDataId        = dataId;
            g_logoLoopStopRequested = true;
            ReleaseSRWLockExclusive(&g_splashStateLock);
        }

        callOrig();
        return;
    }

    // BootLogo ("UI/Bootflow/Rivals_Logo_Boot_Flow_G4") or GameIntro ("UI/Video/Game_Intro/Game_Intro_1088")
    if (eventId == kEventPlay) {
        AcquireSRWLockExclusive(&g_splashStateLock);
        if (kind == IntroMovieKind::BootLogo) {
            g_bootLogoEntity              = entityAddr;
            g_bootLogoDataId              = dataId;
            g_delayedLoopPlayFired        = false;
            g_suppressNextDelayedLoopPlay = false;
            g_logoLoopStopRequested       = false;
            g_bootLogoManuallySkipped.store(false, std::memory_order_release);
            if (const uintptr_t cachedDelay = g_cachedAttractDelayData.load(std::memory_order_acquire)) {
                (void)PatchAttractDelayEntityDataSeh(cachedDelay, kVanillaAttractDelaySec);
            }
        } else {
            g_gameIntroEntity = entityAddr;
            g_gameIntroDataId = dataId;
        }
        ReleaseSRWLockExclusive(&g_splashStateLock);

        if (g_skipIntroEnabled.load(std::memory_order_relaxed)) {
            log::Info("IntroSkipFix: Auto-skipping startup movie '%s' (firing OnStarted + OnMovieDone).",
                      DescribeMovieKind(kind));

            // Execute Frostbite's exact native null-movie completion sequence
            // (ClientPlayVideoEntity::play @ 0x140358312..0x140358336).
            auto fireEvent = reinterpret_cast<FnEntityFireEvent>(kAddrEntityFireEvent);
            fireEvent(self, reinterpret_cast<void*>(entityBus), reinterpret_cast<const void*>(dataAddr), kEventOnStarted);
            fireEvent(self, reinterpret_cast<void*>(entityBus), reinterpret_cast<const void*>(dataAddr), kEventOnMovieDone);

            if (kind == IntroMovieKind::BootLogo) {
                if (g_splashFlowBypassedAttract.load(std::memory_order_acquire)) {
                    AcquireSRWLockExclusive(&g_splashStateLock);
                    g_suppressNextDelayedLoopPlay = true;
                    ReleaseSRWLockExclusive(&g_splashStateLock);
                    log::Debug("IntroSkipFix: AttractScreen bypassed natively; skipping '%s' background loop.",
                               kMovieLogoLoop);
                } else {
                    StartLogoLoopEarlyIfNeeded(entityBus);
                }
            }
            return;
        }
    }

    callOrig();
}

void __fastcall Hooked_PlayVideoOnMessage(void* listener, const void* message) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    const auto listenerAddr = reinterpret_cast<uintptr_t>(listener);
    const uintptr_t entityAddr = (listenerAddr > kOffEntityMsgListener)
                                     ? (listenerAddr - kOffEntityMsgListener)
                                     : 0;

    bool wasBootLogoPlaying = false;
    uintptr_t bootLogoBus = 0;

    if (entityAddr != 0) {
        const bool isBootLogo = (entityAddr == g_bootLogoEntity.load(std::memory_order_acquire));

        if (isBootLogo) {
            uintptr_t dataAddr = 0;
            const char* movieName = nullptr;
            ReadPlayVideoEntityInfoSeh(entityAddr, bootLogoBus, dataAddr, movieName, wasBootLogoPlaying);
        }
    }

    if (const FnPlayVideoOnMessage orig = g_origPlayVideoOnMessage.load(std::memory_order_acquire)) {
        orig(listener, message);
    }

    if (wasBootLogoPlaying) {
        uintptr_t postBus = 0;
        uintptr_t postData = 0;
        const char* postName = nullptr;
        bool stillPlaying = true;
        if (ReadPlayVideoEntityInfoSeh(entityAddr, postBus, postData, postName, stillPlaying) && !stillPlaying) {
            StartLogoLoopEarlyIfNeeded(bootLogoBus);
        }
    }
}

void StopRequestedLogoLoopIfPlaying(uintptr_t uiSystemAddr) {
    const bool loopStopReq    = g_logoLoopStopRequested.load(std::memory_order_acquire);
    const uint32_t loopDataId = g_logoLoopDataId.load(std::memory_order_acquire);
    if (!loopStopReq || loopDataId == 0) {
        return;
    }

    const uintptr_t slotAddrs[2] = {
        uiSystemAddr + kOffUISystemVideoSlot0,
        uiSystemAddr + kOffUISystemVideoSlot1,
    };

    for (size_t i = 0; i < 2; ++i) {
        VideoSlotSnapshot snap{};
        if (!InspectVideoSlotSeh(slotAddrs[i], snap) ||
            !snap.hasId || snap.videoDataId != loopDataId) {
            continue;
        }
        if (snap.isPlaying && snap.hasMoviePlayer && snap.stopGuardClear) {
            auto stopDone = reinterpret_cast<FnVideoSlotStopDone>(kAddrVideoSlotStopAndDone);
            stopDone(reinterpret_cast<void*>(snap.slotAddr), true);
        }
    }
}

void PreUpdateUISystemVideoSkip(void* uiSystem, float deltaTime) {
    const auto uiSystemAddr = reinterpret_cast<uintptr_t>(uiSystem);
    const float safeDt = (std::isfinite(deltaTime) && deltaTime > 0.0f && deltaTime < 0.5f)
                             ? deltaTime
                             : kVanillaFrameDtSec;
    // UISystem::update (0x140359FD0) immediately subtracts raw deltaTime from m_ignoreInputTimer
    // right after PreUpdateUISystemVideoSkip returns; account for the full current-frame consumption
    // so multi-frame 30 FPS suppression is never shortened by a 33.33 ms step or transition hitch.
    const float frameConsumeDt = (std::isfinite(deltaTime) && deltaTime > 0.0f)
                                     ? fb::min(deltaTime, 1.0f)
                                     : kVanillaFrameDtSec;

    // 1. Stop Rivals_Logo_Loop_G4 if Skip arrived while already playing (if still queued in +0x98,
    //    Post-Update StopRequestedLogoLoopIfPlaying stops it right after VideoSlot::update promotes
    //    it under slot+0x30 CS so UINetworkVideoDoneMessage cleanly unregisters m_messageListener).
    StopRequestedLogoLoopIfPlaying(uiSystemAddr);

    const uint32_t bootDataId  = g_bootLogoDataId.load(std::memory_order_acquire);
    const uint32_t introDataId = g_gameIntroDataId.load(std::memory_order_acquire);

    // Lock-free fast path during normal gameplay once startup intro entities are unloaded.
    if (!g_skippableAnyKeyEnabled.load(std::memory_order_relaxed) ||
        (bootDataId == 0u && introDataId == 0u && !g_swallowHeldSkipInput)) {
        g_trackedPlayingSlot   = 0;
        g_trackedPlayingDataId = 0;
        return;
    }

    const uintptr_t slotAddrs[2] = {
        uiSystemAddr + kOffUISystemVideoSlot0,
        uiSystemAddr + kOffUISystemVideoSlot1,
    };

    VideoSlotSnapshot snaps[2]{};
    const bool okSlot0 = InspectVideoSlotSeh(slotAddrs[0], snaps[0]);
    const bool okSlot1 = InspectVideoSlotSeh(slotAddrs[1], snaps[1]);
    const bool slotValid[2] = {okSlot0, okSlot1};

    // 2. Make Intro Skippable With Any Key / Mouse Button / Controller Button
    {
        uintptr_t activeIntroSlot = 0;
        uint32_t activeIntroId    = 0;
        IntroMovieKind activeKind = IntroMovieKind::Other;

        for (size_t i = 0; i < 2; ++i) {
            if (!slotValid[i] || !snaps[i].hasId ||
                !snaps[i].isPlaying || !snaps[i].hasStartedPlayback ||
                !snaps[i].hasMoviePlayer || !snaps[i].stopGuardClear) {
                continue;
            }
            if (bootDataId != 0 && snaps[i].videoDataId == bootDataId) {
                activeIntroSlot = snaps[i].slotAddr;
                activeIntroId   = bootDataId;
                activeKind      = IntroMovieKind::BootLogo;
                break;
            }
            if (introDataId != 0 && snaps[i].videoDataId == introDataId) {
                activeIntroSlot = snaps[i].slotAddr;
                activeIntroId   = introDataId;
                activeKind      = IntroMovieKind::GameIntro;
                break;
            }
        }

        if (activeIntroSlot == 0 && !g_swallowHeldSkipInput) {
            g_trackedPlayingSlot   = 0;
            g_trackedPlayingDataId = 0;
            return;
        }

        const bool isForeground = IsCurrentProcessForeground();

        if (activeIntroSlot != 0) {
            ForceSlotAllowSkipSeh(activeIntroSlot);

            InputSnapshot curInput{};
            if (isForeground) {
                CaptureCurrentInput(uiSystemAddr, curInput);
            }

            if (activeIntroSlot != g_trackedPlayingSlot ||
                activeIntroId != g_trackedPlayingDataId ||
                !g_wasForegroundLastFrame) {
                // Snapshot baseline state when a new intro movie starts (or when Alt-Tabbing back in)
                // so already-held inputs require a fresh rising-edge press.
                g_trackedPlayingSlot   = activeIntroSlot;
                g_trackedPlayingDataId = activeIntroId;
                g_prevInput            = curInput;
            } else if (isForeground && HasRisingEdgeInput(g_prevInput, curInput)) {
                log::Info("IntroSkipFix: Skipping startup movie '%s' on user input.",
                          DescribeMovieKind(activeKind));

                if (activeKind == IntroMovieKind::BootLogo) {
                    g_bootLogoManuallySkipped.store(true, std::memory_order_release);
                    if (const uintptr_t cachedDelay = g_cachedAttractDelayData.load(std::memory_order_acquire)) {
                        if (PatchAttractDelayEntityDataSeh(cachedDelay, 0.0f)) {
                            log::Info("IntroSkipFix: Zeroed pre-instantiated AttractScreen 4.0s wait after manual intro skip.");
                        }
                    }
                }

                auto stopDone = reinterpret_cast<FnVideoSlotStopDone>(kAddrVideoSlotStopAndDone);
                stopDone(reinterpret_cast<void*>(activeIntroSlot), false);

                g_trackedPlayingSlot   = 0;
                g_trackedPlayingDataId = 0;
                g_prevInput            = curInput;

                // Suppress UI input dispatch until the skip key/button is released so holding
                // Enter / Space / A / Start / Click never activates AttractScreen or menu items.
                g_swallowHeldSkipInput = true;
                g_swallowElapsedSec    = 0.0f;
                SetUIInputIgnoreTimerAtLeastSeh(uiSystemAddr, frameConsumeDt + kPostSkipIgnoreSec);
            } else {
                g_prevInput = curInput;
            }
        } else {
            g_trackedPlayingSlot   = 0;
            g_trackedPlayingDataId = 0;
        }

        if (g_swallowHeldSkipInput) {
            g_swallowElapsedSec += safeDt;
            InputSnapshot heldCheck{};
            if (isForeground) {
                CaptureCurrentInput(uiSystemAddr, heldCheck);
            }
            if (isForeground && HasAnyInputDown(heldCheck) && g_swallowElapsedSec < kMaxSwallowHoldSec) {
                SetUIInputIgnoreTimerAtLeastSeh(uiSystemAddr, frameConsumeDt + kHeldSkipIgnoreSec);
                g_prevInput = heldCheck;
            } else {
                g_swallowHeldSkipInput = false;
                g_swallowElapsedSec    = 0.0f;
            }
        }

        g_wasForegroundLastFrame = isForeground;
    }
}

void __fastcall Hooked_UISystemUpdate(void* uiSystem, float deltaTime) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    PreUpdateUISystemVideoSkip(uiSystem, deltaTime);
    if (const FnUISystemUpdate orig = g_origUISystemUpdate.load(std::memory_order_acquire)) {
        orig(uiSystem, deltaTime);
    }
    StopRequestedLogoLoopIfPlaying(reinterpret_cast<uintptr_t>(uiSystem));
    if (PostUISystemUpdateCallback cb = g_postUiUpdateCallback.load(std::memory_order_acquire)) {
        cb(deltaTime);
    }
}

void __fastcall Hooked_RaceUISystemUpdate(void* uiSystem, float deltaTime) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeIntroSkipCalls);
    // Note: RaceUISystem::update (0x1407B2540) invokes base UISystem::update (0x140359FD0)
    // via a direct relative `call 0x140359FD0` (@ 0x1407B256D), NOT via vtable 0x141454BF8,
    // so PreUpdateUISystemVideoSkip runs exactly once per frame.
    PreUpdateUISystemVideoSkip(uiSystem, deltaTime);
    if (const FnUISystemUpdate orig = g_origRaceUISystemUpdate.load(std::memory_order_acquire)) {
        orig(uiSystem, deltaTime);
    }
    StopRequestedLogoLoopIfPlaying(reinterpret_cast<uintptr_t>(uiSystem));
    if (PostUISystemUpdateCallback cb = g_postUiUpdateCallback.load(std::memory_order_acquire)) {
        cb(deltaTime);
    }
}

} // namespace

void InstallIntroSkipFixes(bool skipIntro, bool skippableWithAnyKey) {
    g_skipIntroEnabled.store(skipIntro, std::memory_order_release);
    g_skippableAnyKeyEnabled.store(skippableWithAnyKey, std::memory_order_release);

    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    if (g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // 1. Verify .pdata RUNTIME_FUNCTION bounds for every hooked and directly invoked function
    if (!ru::hooks::VerifyFunctionPdata(kAddrPlayVideoCreate, kAddrPlayVideoCreateEnd, "ClientPlayVideoEntity::create", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrPlayVideoEvent, kAddrPlayVideoEventEnd, "ClientPlayVideoEntity::event", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrPlayVideoOnDeinit, kAddrPlayVideoOnDeinitEnd, "ClientPlayVideoEntity::onDeinit", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrPlayVideoOnMessage, kAddrPlayVideoOnMessageEnd, "ClientPlayVideoEntity::onMessage", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrPlayVideoDtor, kAddrPlayVideoDtorEnd, "ClientPlayVideoEntity::dtor", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrPlayVideoPlay, kAddrPlayVideoPlayEnd, "ClientPlayVideo::play", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrVideoSlotStopAndDone, kAddrVideoSlotStopAndDoneEnd, "VideoSlot::stopAndDone", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrUISystemUpdate, kAddrUISystemUpdateEnd, "UISystem::update", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrRaceUISystemUpdate, kAddrRaceUISystemUpdateEnd, "RaceUISystem::update", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrEntityFireEvent, kAddrEntityFireEventEnd, "Entity::fireEvent", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrInputCacheGetLevel, kAddrInputCacheGetLevelEnd, "InputCache::getLevel", true)) {
        g_hooksInstalled.store(false, std::memory_order_release);
        log::Warn("IntroSkipFix: .pdata RUNTIME_FUNCTION bounds verification failed; aborting hooks.");
        return;
    }

    // 2. Verify memory readability for all target vtables and code prologues
    if (!mem::IsMemoryReadable(kVtableUISystem, 0x208) ||
        !mem::IsMemoryReadable(kVtableRaceUISystem, 0x208) ||
        !mem::IsMemoryReadable(kVtableClientPlayVideo, 0x98) ||
        !mem::IsMemoryReadable(kVtablePlayVideoListener, 0x20) ||
        !mem::IsMemoryReadable(kVtablePlayVideoCreator, 0x20) ||
        !mem::IsMemoryReadable(kAddrPlayVideoCreate, sizeof(kSigPlayVideoCreate)) ||
        !mem::IsMemoryReadable(kAddrPlayVideoEvent, sizeof(kSigPlayVideoEvent)) ||
        !mem::IsMemoryReadable(kAddrPlayVideoOnDeinit, sizeof(kSigPlayVideoOnDeinit)) ||
        !mem::IsMemoryReadable(kAddrPlayVideoOnMessage, sizeof(kSigPlayVideoOnMessage)) ||
        !mem::IsMemoryReadable(kAddrPlayVideoDtor, sizeof(kSigPlayVideoDtor)) ||
        !mem::IsMemoryReadable(kAddrPlayVideoPlay, sizeof(kSigPlayVideoPlay)) ||
        !mem::IsMemoryReadable(kAddrVideoSlotStopAndDone, sizeof(kSigVideoSlotStopAndDone)) ||
        !mem::IsMemoryReadable(kAddrUISystemUpdate, sizeof(kSigUISystemUpdate)) ||
        !mem::IsMemoryReadable(kAddrRaceUISystemUpdate, sizeof(kSigRaceUISystemUpdate)) ||
        !mem::IsMemoryReadable(kAddrEntityFireEvent, sizeof(kSigEntityFireEvent)) ||
        !mem::IsMemoryReadable(kAddrInputCacheGetLevel, sizeof(kSigInputCacheGetLevel))) {
        g_hooksInstalled.store(false, std::memory_order_release);
        log::Warn("IntroSkipFix: Target vtable or code region is not readable; aborting hooks.");
        return;
    }

    // 3. Verify expected vtable entries across UISystem, RaceUISystem, and ClientPlayVideoEntity
    if (*reinterpret_cast<const uintptr_t*>(kVtableUISystem) != kExpectedUISystemSlot0 ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotUISystemAlloc) != kExpectedUISystemAllocSlot ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotUISystemUpdate) != kAddrUISystemUpdate ||
        *reinterpret_cast<const uintptr_t*>(kVtableRaceUISystem) != kExpectedUISystemSlot0 ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotRaceUISystemAlloc) != kExpectedUISystemAllocSlot ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotRaceUISystemUpdate) != kAddrRaceUISystemUpdate ||
        *reinterpret_cast<const uintptr_t*>(kVtableClientPlayVideo) != kExpectedPlayVideoGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotPlayVideoDtor) != kAddrPlayVideoDtor ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotPlayVideoEvent) != kAddrPlayVideoEvent ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotPlayVideoOnDeinit) != kAddrPlayVideoOnDeinit ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotPlayVideoOnMessage) != kAddrPlayVideoOnMessage ||
        *reinterpret_cast<const uintptr_t*>(kVtablePlayVideoCreator) != kExpectedCreatorSlot0 ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotPlayVideoCreate) != kAddrPlayVideoCreate) {
        g_hooksInstalled.store(false, std::memory_order_release);
        log::Warn("IntroSkipFix: Vtable signature mismatch; aborting hooks.");
        return;
    }

    // 4. Verify 16-byte instruction signatures on every target function
    if (std::memcmp(reinterpret_cast<const void*>(kAddrPlayVideoCreate), kSigPlayVideoCreate, sizeof(kSigPlayVideoCreate)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrPlayVideoEvent), kSigPlayVideoEvent, sizeof(kSigPlayVideoEvent)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrPlayVideoOnDeinit), kSigPlayVideoOnDeinit, sizeof(kSigPlayVideoOnDeinit)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrPlayVideoOnMessage), kSigPlayVideoOnMessage, sizeof(kSigPlayVideoOnMessage)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrPlayVideoDtor), kSigPlayVideoDtor, sizeof(kSigPlayVideoDtor)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrPlayVideoPlay), kSigPlayVideoPlay, sizeof(kSigPlayVideoPlay)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrVideoSlotStopAndDone), kSigVideoSlotStopAndDone, sizeof(kSigVideoSlotStopAndDone)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrUISystemUpdate), kSigUISystemUpdate, sizeof(kSigUISystemUpdate)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrRaceUISystemUpdate), kSigRaceUISystemUpdate, sizeof(kSigRaceUISystemUpdate)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrEntityFireEvent), kSigEntityFireEvent, sizeof(kSigEntityFireEvent)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrInputCacheGetLevel), kSigInputCacheGetLevel, sizeof(kSigInputCacheGetLevel)) != 0) {
        g_hooksInstalled.store(false, std::memory_order_release);
        log::Warn("IntroSkipFix: Function prologue byte signature mismatch; aborting hooks.");
        return;
    }

    // 5. Atomically patch vtable slots with rollback on any failure
    struct VtablePatchSpec {
        uintptr_t slotAddr;
        void*     detour;
        void**    origOut;
    };

    void* origCreate       = nullptr;
    void* origEvent        = nullptr;
    void* origOnDeinit     = nullptr;
    void* origDtor         = nullptr;
    void* origOnMsg        = nullptr;
    void* origUiUpdate     = nullptr;
    void* origRaceUiUpdate = nullptr;

    const VtablePatchSpec specs[7] = {
        {kVtableSlotPlayVideoCreate,      reinterpret_cast<void*>(&Hooked_PlayVideoCreate),      &origCreate},
        {kVtableSlotPlayVideoEvent,       reinterpret_cast<void*>(&Hooked_PlayVideoEvent),       &origEvent},
        {kVtableSlotPlayVideoOnDeinit,    reinterpret_cast<void*>(&Hooked_PlayVideoOnDeinit),    &origOnDeinit},
        {kVtableSlotPlayVideoDtor,        reinterpret_cast<void*>(&Hooked_PlayVideoDtor),        &origDtor},
        {kVtableSlotPlayVideoOnMessage,   reinterpret_cast<void*>(&Hooked_PlayVideoOnMessage),   &origOnMsg},
        {kVtableSlotUISystemUpdate,       reinterpret_cast<void*>(&Hooked_UISystemUpdate),       &origUiUpdate},
        {kVtableSlotRaceUISystemUpdate,   reinterpret_cast<void*>(&Hooked_RaceUISystemUpdate),   &origRaceUiUpdate},
    };

    // Pre-populate original pointers before publishing vtable entries so concurrent calls never see nullptr
    g_origPlayVideoCreate.store(reinterpret_cast<FnPlayVideoCreate>(kAddrPlayVideoCreate), std::memory_order_release);
    g_origPlayVideoEvent.store(reinterpret_cast<FnPlayVideoEvent>(kAddrPlayVideoEvent), std::memory_order_release);
    g_origPlayVideoOnDeinit.store(reinterpret_cast<FnPlayVideoOnDeinit>(kAddrPlayVideoOnDeinit), std::memory_order_release);
    g_origPlayVideoDtor.store(reinterpret_cast<FnPlayVideoDtor>(kAddrPlayVideoDtor), std::memory_order_release);
    g_origPlayVideoOnMessage.store(reinterpret_cast<FnPlayVideoOnMessage>(kAddrPlayVideoOnMessage), std::memory_order_release);
    g_origUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(kAddrUISystemUpdate), std::memory_order_release);
    g_origRaceUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(kAddrRaceUISystemUpdate), std::memory_order_release);

    size_t patchedCount = 0;
    for (; patchedCount < 7; ++patchedCount) {
        if (!mem::PatchVtableSlot(specs[patchedCount].slotAddr, specs[patchedCount].detour, specs[patchedCount].origOut)) {
            log::Error("IntroSkipFix: Failed to patch vtable slot 0x%llX; rolling back.",
                       static_cast<unsigned long long>(specs[patchedCount].slotAddr));
            while (patchedCount > 0) {
                --patchedCount;
                mem::PatchVtableSlot(specs[patchedCount].slotAddr, *specs[patchedCount].origOut, nullptr);
            }
            if (ru::hooks::DrainActiveCalls(g_activeIntroSkipCalls, 200)) {
                g_origPlayVideoCreate.store(nullptr, std::memory_order_release);
                g_origPlayVideoEvent.store(nullptr, std::memory_order_release);
                g_origPlayVideoOnDeinit.store(nullptr, std::memory_order_release);
                g_origPlayVideoDtor.store(nullptr, std::memory_order_release);
                g_origPlayVideoOnMessage.store(nullptr, std::memory_order_release);
                g_origUISystemUpdate.store(nullptr, std::memory_order_release);
                g_origRaceUISystemUpdate.store(nullptr, std::memory_order_release);
            }
            g_hooksInstalled.store(false, std::memory_order_release);
            return;
        }
    }

    if (origCreate)       g_origPlayVideoCreate.store(reinterpret_cast<FnPlayVideoCreate>(origCreate), std::memory_order_release);
    if (origEvent)        g_origPlayVideoEvent.store(reinterpret_cast<FnPlayVideoEvent>(origEvent), std::memory_order_release);
    if (origOnDeinit)     g_origPlayVideoOnDeinit.store(reinterpret_cast<FnPlayVideoOnDeinit>(origOnDeinit), std::memory_order_release);
    if (origDtor)         g_origPlayVideoDtor.store(reinterpret_cast<FnPlayVideoDtor>(origDtor), std::memory_order_release);
    if (origOnMsg)        g_origPlayVideoOnMessage.store(reinterpret_cast<FnPlayVideoOnMessage>(origOnMsg), std::memory_order_release);
    if (origUiUpdate)     g_origUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(origUiUpdate), std::memory_order_release);
    if (origRaceUiUpdate) g_origRaceUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(origRaceUiUpdate), std::memory_order_release);

    fb_patch::RegisterPreInstantiateCallback(&OnPreInstantiateBootflowBlueprint);
    fb_patch::InstallBlueprintPatcher();

    // 6. Install VideoSlot moviePlayer lifetime serializer (fixes high-FPS UAF crash in VideoSlot::update)
    if (!g_videoSlotMovieCsInit.load(std::memory_order_acquire)) {
        if (InitializeCriticalSectionEx(&g_videoSlotMovieCs, 4000u, 0u)) {
            g_videoSlotMovieCsInit.store(true, std::memory_order_release);
        }
    }
    bool videoSlotRaceFixed = false;
    if (g_videoSlotMovieCsInit.load(std::memory_order_acquire)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeVideoSlotCalls, 200);
        if (tx.AddInlineVerified(
                g_videoSlotUpdateHook,
                kAddrVideoSlotUpdate,
                kAddrVideoSlotUpdateEnd,
                kSigVideoSlotUpdate,
                sizeof(kSigVideoSlotUpdate),
                reinterpret_cast<void*>(&Hooked_VideoSlotUpdate),
                "VideoSlot::update",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotRenderHook,
                kAddrVideoSlotRender,
                kAddrVideoSlotRenderEnd,
                kSigVideoSlotRender,
                sizeof(kSigVideoSlotRender),
                reinterpret_cast<void*>(&Hooked_VideoSlotRender),
                "VideoSlot::render",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotStopDoneHook,
                kAddrVideoSlotStopAndDone,
                kAddrVideoSlotStopAndDoneEnd,
                kSigVideoSlotStopAndDone,
                sizeof(kSigVideoSlotStopAndDone),
                reinterpret_cast<void*>(&Hooked_VideoSlotStopAndDone),
                "VideoSlot::stopAndFireDone",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotApplyAspectHook,
                kAddrVideoSlotApplyAspect,
                kAddrVideoSlotApplyAspectEnd,
                kSigVideoSlotApplyAspect,
                sizeof(kSigVideoSlotApplyAspect),
                reinterpret_cast<void*>(&Hooked_VideoSlotApplyAspectViewport),
                "VideoSlot::applyAspectViewport (UI-04)",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotQueuePlayHook,
                kAddrVideoSlotQueuePlay,
                kAddrVideoSlotQueuePlayEnd,
                kSigVideoSlotQueuePlay,
                sizeof(kSigVideoSlotQueuePlay),
                reinterpret_cast<void*>(&Hooked_VideoSlotQueuePlay),
                "VideoSlot::queuePlay",
                true)) {
            tx.Commit();
            videoSlotRaceFixed = true;
        }
    }

    bool movieShutdownFixed = false;
    {
        const bool mp2StopOk = ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrMoviePlayer2Stop,
            kAddrMoviePlayer2StopEnd,
            kSigMoviePlayer2Stop,
            sizeof(kSigMoviePlayer2Stop),
            "MoviePlayer2::stop",
            true);
        g_moviePlayer2StopVerified.store(mp2StopOk, std::memory_order_release);

        if (ru::hooks::VerifyFunctionPdataContaining(
                kAddrMoviePlayerStopAsyncSite,
                kAddrMoviePlayerStopStart,
                kAddrMoviePlayerStopEnd,
                "MoviePlayer::stop",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeVideoSlotCalls, 200);
            if (tx.AddMidVerified(
                    g_moviePlayerStopAsyncHook,
                    kAddrMoviePlayerStopAsyncSite,
                    kSigMoviePlayerStopAsync,
                    sizeof(kSigMoviePlayerStopAsync),
                    &OnMoviePlayerStopAsyncMid,
                    "MoviePlayer::stop sync-on-shutdown") &&
                tx.AddInlineVerified(
                    g_movieAsyncUnloaderFreeHook,
                    kAddrMovieAsyncUnloaderFree,
                    kAddrMovieAsyncUnloaderFreeEnd,
                    kSigMovieAsyncUnloaderFree,
                    sizeof(kSigMovieAsyncUnloaderFree),
                    reinterpret_cast<void*>(&Hooked_MovieAsyncUnloaderFinishAndFree),
                    "MovieAsyncUnloader::finishAndFree",
                    true) &&
                tx.AddInlineVerified(
                    g_movieSubsystemDtorHook,
                    kAddrMovieSubsystemDtor,
                    kAddrMovieSubsystemDtorEnd,
                    kSigMovieSubsystemDtor,
                    sizeof(kSigMovieSubsystemDtor),
                    reinterpret_cast<void*>(&Hooked_MovieSubsystemDtor),
                    "MovieSubsystem::~MovieSubsystem",
                    true)) {
                tx.Commit();
                movieShutdownFixed = true;
            }
        }
    }

    bool movieCadenceFixed = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrMovieSelectCurrentFrame,
            kAddrMovieSelectCurrentFrameEnd,
            kSigMovieSelectCurrentFrame,
            sizeof(kSigMovieSelectCurrentFrame),
            "MoviePlayer2::selectCurrentFrame",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrMovieCadenceBumpSite,
            kExpectedMovieCadenceBump,
            sizeof(kExpectedMovieCadenceBump),
            "MoviePlayer2::selectCurrentFrame cadence bump")) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrMovieCadenceBumpJcc,
                kExpectedMovieCadenceJne,
                kPatchedMovieCadenceJmp,
                sizeof(kPatchedMovieCadenceJmp),
                "MoviePlayer2::selectCurrentFrame high-FPS cadence fix")) {
            tx.Commit();
            g_movieCadencePatchApplied.store(true, std::memory_order_release);
            movieCadenceFixed = true;
        }
    }

    log::Info("IntroSkipFix: Installed startup intro hooks (SkipIntro=%d, SkippableAnyKey=%d, VideoSlotUafFix=%d, MovieShutdownFix=%d, MovieCadenceFix=%d).",
              skipIntro ? 1 : 0, skippableWithAnyKey ? 1 : 0, videoSlotRaceFixed ? 1 : 0, movieShutdownFixed ? 1 : 0, movieCadenceFixed ? 1 : 0);
}

void SetSkipIntroEnabled(bool enabled) {
    const bool prev = g_skipIntroEnabled.exchange(enabled, std::memory_order_acq_rel);
    if (enabled && !g_hooksInstalled.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        InstallIntroSkipFixes(enabled, g_skippableAnyKeyEnabled.load(std::memory_order_acquire));
    }
    if (prev != enabled) {
        log::Info("IntroSkipFix: SkipIntro set to %d at runtime.", enabled ? 1 : 0);
    }
}

void SetPostUISystemUpdateCallback(PostUISystemUpdateCallback callback) noexcept {
    g_postUiUpdateCallback.store(callback, std::memory_order_release);
}

bool AreUISystemUpdateHooksInstalled() noexcept {
    return g_hooksInstalled.load(std::memory_order_acquire);
}

void InstallStartupPopupBypassHook() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // Fix Blaze::QosManager::qosCallback bitwise OR typo (`or eax, 0x10` -> `test al, 0x10; nop`)
    // unconditionally so online / custom Blaze redirector sessions never query 'extn' on uncontacted probes.
    if (!g_blazeQosPatchApplied.load(std::memory_order_acquire) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrBlazeQosCallback,
            kAddrBlazeQosCallbackEnd,
            kSigBlazeQosCallback,
            sizeof(kSigBlazeQosCallback),
            "Blaze::QosManager::qosCallback",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrBlazeQosCheckContext,
            kExpectedBlazeQosCheckContext,
            sizeof(kExpectedBlazeQosCheckContext),
            "Blaze::QosManager::qosCallback CONTACTED check")) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrBlazeQosOrPatchSite,
                kExpectedBlazeQosOrBytes,
                kPatchedBlazeQosTestBytes,
                sizeof(kPatchedBlazeQosTestBytes),
                "Blaze::QosManager::qosCallback or->test")) {
            tx.Commit();
            g_blazeQosPatchApplied.store(true, std::memory_order_release);
            log::Info("Online: Patched Blaze::QosManager::qosCallback at 0x%llX (or eax, 0x10 -> test al, 0x10; nop).",
                      static_cast<unsigned long long>(kAddrBlazeQosOrPatchSite));
        }
    }

    // Bound Blaze::Xml2Decoder nesting depth (< 31) and DirtySDK::QosApiParseFirewallResponse
    // numinterfaces ([0..2]) unconditionally to block remote heap overflows on multiplayer servers.
    if (!*g_blazeXmlStartElementHook && !*g_qosFwNumIfHook &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrQosFwNumIfSite,
            kAddrQosFwChunkBegin,
            kAddrQosFwChunkEnd,
            "DirtySDK::QosApiParseFirewallResponse",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeOnlineSecCalls, 200);
        if (tx.AddInlineVerified(
                g_blazeXmlStartElementHook,
                kAddrBlazeXmlStartElement,
                kAddrBlazeXmlStartElementEnd,
                kSigBlazeXmlStartElement,
                sizeof(kSigBlazeXmlStartElement),
                reinterpret_cast<void*>(&Hooked_BlazeXml2StartElement),
                "Blaze::Xml2Decoder::startElement",
                true) &&
            tx.AddMidVerified(
                g_qosFwNumIfHook,
                kAddrQosFwNumIfSite,
                kSigQosFwNumIfSite,
                sizeof(kSigQosFwNumIfSite),
                &OnQosApiFirewallNumInterfacesMid,
                "DirtySDK::QosApiParseFirewallResponse")) {
            tx.Commit();
            log::Info("Online: Armed Blaze::Xml2Decoder depth guard (<31) and DirtySDK::QosApi numinterfaces clamp (<=2).");
        } else {
            tx.Rollback();
            log::Warn("Online: Failed to arm Blaze/DirtySDK heap overflow guards; rolled back.");
        }
    }

    // Fix Blaze::HttpProtocolUtil::getContentTypeFromMimeType length typo (0x17 -> 0x11 for 17-byte "application/heat;").
    if (!g_blazeMimePatchApplied.load(std::memory_order_acquire) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrBlazeMimeFnBegin,
            kAddrBlazeMimeFnEnd,
            kSigBlazeMimeFn,
            sizeof(kSigBlazeMimeFn),
            "Blaze::HttpProtocolUtil::getContentTypeFromMimeType",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrBlazeMimeHeatCtx,
            kExpectedBlazeMimeHeatCtx,
            sizeof(kExpectedBlazeMimeHeatCtx),
            "Blaze::HttpProtocolUtil heat MIME check")) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrBlazeMimeHeatLen,
                kExpectedBlazeMimeLenByte,
                kPatchedBlazeMimeLenByte,
                sizeof(kPatchedBlazeMimeLenByte),
                "Blaze::HttpProtocolUtil 0x17->0x11")) {
            tx.Commit();
            g_blazeMimePatchApplied.store(true, std::memory_order_release);
            log::Info("Online: Patched Blaze::HttpProtocolUtil::getContentTypeFromMimeType (0x17 -> 0x11).");
        }
    }

    // Guard EA::XML::XmlReader against PI/DTD infinite loops, OOM memcpy NULL, and uninit mDecoderFn wild calls.
    if (!*g_xmlPiLoopEofHook &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlPiLoopEofSite, kAddrXmlPiBegin, kAddrXmlPiEnd, "XmlReader::ParsePI", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlDtdCloseSite, kAddrXmlDtdChunkBegin, kAddrXmlDtdChunkEnd, "XmlReader::ParseDoctype", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlCreateAllocSite, kAddrXmlCreateChunkBegin, kAddrXmlCreateChunkEnd, "XmlReader::CreateInputStream", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlPushAfterCreate, kAddrXmlPushBegin, kAddrXmlPushEnd, "XmlReader::PushInputBuffer", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeOnlineSecCalls, 200);
        if (tx.AddMidVerified(g_xmlPiLoopEofHook, kAddrXmlPiLoopEofSite, kSigXmlPiLoopEof, sizeof(kSigXmlPiLoopEof), &OnXmlPiLoopEofMid, "XmlReader::ParsePI EOF") &&
            tx.AddMidVerified(g_xmlPiEqHook, kAddrXmlPiEqSite, kSigXmlPiEq, sizeof(kSigXmlPiEq), &OnXmlPiEqMid, "XmlReader::ParsePI '='") &&
            tx.AddMidVerified(g_xmlPiQuoteHook, kAddrXmlPiQuoteSite, kSigXmlPiQuote, sizeof(kSigXmlPiQuote), &OnXmlPiQuoteMid, "XmlReader::ParsePI quote") &&
            tx.AddMidVerified(g_xmlDtdCloseHook, kAddrXmlDtdCloseSite, kSigXmlDtdClose, sizeof(kSigXmlDtdClose), &OnXmlDtdCloseMid, "XmlReader::ParseDoctype ']'") &&
            tx.AddMidVerified(g_xmlCreateAllocHook, kAddrXmlCreateAllocSite, kSigXmlCreateAlloc, sizeof(kSigXmlCreateAlloc), &OnXmlCreateAllocMid, "XmlReader::CreateInputStream OOM") &&
            tx.AddMidVerified(g_xmlPushAfterCreateHook, kAddrXmlPushAfterCreate, kSigXmlPushAfterCreate, sizeof(kSigXmlPushAfterCreate), &OnXmlPushAfterCreateMid, "XmlReader::PushInputBuffer encoding")) {
            tx.Commit();
            log::Info("Online: Armed EA::XML::XmlReader PI/DTD hang guards and stream OOM/encoding safety hooks.");
        } else {
            tx.Rollback();
            log::Warn("Online: Failed to arm EA::XML::XmlReader safety hooks; rolled back.");
        }
    }

    // Fix EA::Json::JsonDomReader::CreateNode leak on non-node eventTypes (0x141058722 -> 0x141058905).
    if (!g_jsonCreateNodePatchApplied.load(std::memory_order_acquire) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrJsonCreateNodeLeak,
            kAddrJsonCreateNodeBegin,
            kAddrJsonCreateNodeEnd,
            "EA::Json::JsonDomReader::CreateNode",
            true)) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrJsonCreateNodeLeak,
                kExpectedJsonCreateNodeLeak,
                kPatchedJsonCreateNodeJump,
                sizeof(kPatchedJsonCreateNodeJump),
                "EA::Json::JsonDomReader::CreateNode leak")) {
            tx.Commit();
            g_jsonCreateNodePatchApplied.store(true, std::memory_order_release);
            log::Info("Online: Patched EA::Json::JsonDomReader::CreateNode to return NULL before allocating on non-node events.");
        }
    }

    // Guard DIME event queue overflow leak + high-FPS reconnect timer, and fix OriginRichPresenceManager monotonic cooldown.
    if (!*g_dimeEnqueueHook && !*g_dimeDisconnHook && !*g_originRpCooldownHook &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDimeQueuePushBegin,
            kAddrDimeQueuePushEnd,
            kSigDimeEnqueue,
            sizeof(kSigDimeEnqueue),
            "DIME::DimeEventQueue::push",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrOriginRpCooldownSite,
            kAddrOriginRpUpdateBegin,
            kAddrOriginRpUpdateEnd,
            "OriginRichPresenceManager::update",
            true)) {
        g_dimeLastReconnectPollMs.store(0ULL, std::memory_order_relaxed);
        g_originRpCooldownEndMs.store(0ULL, std::memory_order_relaxed);
        g_originRpCooldownActive.store(false, std::memory_order_relaxed);

        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeOnlineSecCalls, 200);
        if (tx.AddInlineVerified(
                g_dimeEnqueueHook,
                kAddrDimeEnqueueBegin,
                kAddrDimeEnqueueEnd,
                kSigDimeEnqueue,
                sizeof(kSigDimeEnqueue),
                reinterpret_cast<void*>(&Hooked_DimeEnqueueEvent),
                "DIME::DimeManager::enqueueEvent",
                true) &&
            tx.AddInlineVerified(
                g_dimeDisconnHook,
                kAddrDimeDisconnBegin,
                kAddrDimeDisconnEnd,
                kSigDimeDisconn,
                sizeof(kSigDimeDisconn),
                reinterpret_cast<void*>(&Hooked_DimeDisconnectedHandleEvent),
                "DIME::DimeDisconnectedState::handleEvent",
                true) &&
            tx.AddMidVerified(
                g_originRpCooldownHook,
                kAddrOriginRpCooldownSite,
                kSigOriginRpCooldown,
                sizeof(kSigOriginRpCooldown),
                &OnOriginRichPresenceCooldownMid,
                "OriginRichPresenceManager::update cooldown")) {
            tx.Commit();
            log::Info("Online: Armed DIME queue leak/reconnect-timer fixes and OriginRichPresence monotonic 60s throttle.");
        } else {
            tx.Rollback();
            log::Warn("Online: Failed to arm DIME/OriginRichPresence hooks; rolled back.");
        }
    }

    const Config cfg = Config::Get();
    const bool redirectorActive =
        (cfg.blazeRedirector[0] != '\0') && InstallBlazeRedirectorIatHook(cfg.blazeRedirector);
    if (cfg.blazeRedirector[0] == '\0') {
        log::Debug("BlazeRedirector: not configured in INI; using system DNS / hosts.");
    }

    if (!cfg.skipServerShutdownPopups) {
        log::Info("StartupFlow: SkipServerShutdownPopups=0; keeping stock Blaze startup sign-in flow.");
        return;
    }
    if (redirectorActive) {
        log::Info(
            "StartupFlow: BlazeRedirector='%s' configured in INI; keeping stock Blaze startup sign-in flow.",
            cfg.blazeRedirector);
        return;
    }
    if (g_origClientPresenceEvent.load(std::memory_order_acquire) != nullptr) {
        return;
    }

    // Native SkipSignIn block inside ClientPresenceEntity::event @ 0x14085CC2A..0x14085CC5A (48 bytes):
    //   41 81 F8 10 8B 8A 01 | 0F 85 A3 03 00 00 | E8 F4 5E FE FF | 48 8B C8 | E8 6C 7A FF FF |
    //   41 B9 52 34 B3 A9    | 4C 8B 46 28       | 48 8B 56 20    | 48 8B CE | E8 F6 38 9E FF
    static constexpr uint8_t kExpectedSkipBlockBytes[48] = {
        0x41, 0x81, 0xF8, 0x10, 0x8B, 0x8A, 0x01,
        0x0F, 0x85, 0xA3, 0x03, 0x00, 0x00,
        0xE8, 0xF4, 0x5E, 0xFE, 0xFF,
        0x48, 0x8B, 0xC8,
        0xE8, 0x6C, 0x7A, 0xFF, 0xFF,
        0x41, 0xB9, 0x52, 0x34, 0xB3, 0xA9,
        0x4C, 0x8B, 0x46, 0x28,
        0x48, 0x8B, 0x56, 0x20,
        0x48, 0x8B, 0xCE,
        0xE8, 0xF6, 0x38, 0x9E, 0xFF,
    };

    if (!mem::IsMemoryReadable(kVtableClientPresence, 0x30) ||
        !mem::IsMemoryReadable(kAddrClientPresenceSkipBlock, sizeof(kExpectedSkipBlockBytes))) {
        log::Warn("StartupFlow: ClientPresenceEntity vtable or SkipSignIn code page is not readable; skipping hook.");
        return;
    }

    const uintptr_t curSlot0 = *reinterpret_cast<const uintptr_t*>(kVtableClientPresence);
    const uintptr_t curSlot5 = *reinterpret_cast<const uintptr_t*>(kVtableSlotClientPresenceEvent);
    if (curSlot0 != kExpectedClientPresenceGetType || curSlot5 != kExpectedClientPresenceEvent) {
        log::Warn(
            "StartupFlow: ClientPresenceEntity vtable mismatch (slot[0]=0x%llX, slot[5]=0x%llX); skipping hook.",
            static_cast<unsigned long long>(curSlot0),
            static_cast<unsigned long long>(curSlot5));
        return;
    }

    if (std::memcmp(
            reinterpret_cast<const void*>(kAddrClientPresenceSkipBlock),
            kExpectedSkipBlockBytes,
            sizeof(kExpectedSkipBlockBytes)) != 0) {
        log::Warn(
            "StartupFlow: native SkipSignIn signature mismatch at 0x%llX; skipping hook.",
            static_cast<unsigned long long>(kAddrClientPresenceSkipBlock));
        return;
    }

    g_customRedirectorActive.store(false, std::memory_order_release);
    g_staleLoopbackDetected.store(false, std::memory_order_release);
    g_redirectorProbeStarted.store(false, std::memory_order_release);
    g_redirectorProbeCompleted.store(false, std::memory_order_release);
    AcquireSRWLockExclusive(&g_redirectorStateLock);
    g_customRedirectorIp[0] = '\0';
    g_staleLoopbackIp[0]    = '\0';
    ReleaseSRWLockExclusive(&g_redirectorStateLock);

    g_origClientPresenceEvent.store(
        *reinterpret_cast<const FnEntityEvent*>(kVtableSlotClientPresenceEvent),
        std::memory_order_release);
    void* orig = nullptr;
    if (mem::PatchVtableSlot(
            kVtableSlotClientPresenceEvent,
            reinterpret_cast<void*>(&Hooked_ClientPresenceEntityEvent),
            &orig)) {
        if (orig) {
            g_origClientPresenceEvent.store(reinterpret_cast<FnEntityEvent>(orig), std::memory_order_release);
        }

        // Launch non-blocking redirector detection on the Windows threadpool (outside DllMain /
        // LdrpLoaderLock) so custom Blaze redirectors (local or remote) keep boot sign-in active.
        if (auto* ctx = new (std::nothrow) RedirectorProbeContext{}) {
            if (PTP_WORK work = CreateThreadpoolWork(&DetectCustomRedirectorWorkCallback, ctx, nullptr)) {
                g_redirectorProbeCtx.store(ctx, std::memory_order_release);
                g_redirectorProbeWork.store(work, std::memory_order_release);
                g_redirectorProbeStarted.store(true, std::memory_order_release);
                SubmitThreadpoolWork(work);
            } else {
                delete ctx;
                log::Warn("StartupFlow: CreateThreadpoolWork failed (err=%lu); defaulting to Blaze skip.", GetLastError());
            }
        }

        log::Info(
            "StartupFlow: installed ClientPresenceEntity::event startup popup bypass at vtable slot 0x%llX.",
            static_cast<unsigned long long>(kVtableSlotClientPresenceEvent));
    } else {
        g_origClientPresenceEvent.store(nullptr, std::memory_order_release);
        log::Error(
            "StartupFlow: failed to patch ClientPresenceEntity vtable slot 0x%llX.",
            static_cast<unsigned long long>(kVtableSlotClientPresenceEvent));
    }
}

void ShutdownStartupPopupBypassHook() {
    ShutdownBlazeRedirectorIatHook();

    RedirectorProbeContext* ctx = g_redirectorProbeCtx.exchange(nullptr, std::memory_order_acq_rel);
    if (ctx) {
        ctx->cancelled.store(true, std::memory_order_release);
    }

    if (PTP_WORK work = g_redirectorProbeWork.exchange(nullptr, std::memory_order_acq_rel)) {
        // ShutdownStartupPopupBypassHook() is invoked from DllMain (OnProcessDetach with
        // lpvReserved == nullptr) under LdrpLoaderLock. Only wait synchronously if the worker
        // already finished all LoadLibraryW / FreeLibrary / Winsock calls and process shutdown
        // is not active; otherwise close the TP_WORK asynchronously so DllMain never deadlocks.
        if (ctx && ctx->finished.load(std::memory_order_acquire) && !IsProcessShuttingDown()) {
            WaitForThreadpoolWorkCallbacks(work, TRUE);
        }
        CloseThreadpoolWork(work);
    }

    if (ctx && ctx->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }

    if (const FnEntityEvent orig = g_origClientPresenceEvent.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(
            kVtableSlotClientPresenceEvent,
            reinterpret_cast<void*>(orig),
            nullptr);
        if (ru::hooks::DrainActiveCalls(g_activePresenceCalls, 200)) {
            g_origClientPresenceEvent.store(nullptr, std::memory_order_release);
        } else {
            log::Warn("StartupFlow: active ClientPresenceEntity::event calls did not drain during shutdown; retaining fallback pointer.");
        }
    }

    if (g_blazeQosPatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytes(
            kAddrBlazeQosOrPatchSite,
            kExpectedBlazeQosOrBytes,
            sizeof(kExpectedBlazeQosOrBytes));
    }

    if (g_blazeMimePatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytes(
            kAddrBlazeMimeHeatLen,
            kExpectedBlazeMimeLenByte,
            sizeof(kExpectedBlazeMimeLenByte));
    }

    if (g_jsonCreateNodePatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytes(
            kAddrJsonCreateNodeLeak,
            kExpectedJsonCreateNodeLeak,
            sizeof(kExpectedJsonCreateNodeLeak));
    }

    if (*g_blazeXmlStartElementHook) g_blazeXmlStartElementHook->disable();
    if (*g_qosFwNumIfHook)           g_qosFwNumIfHook->disable();
    if (*g_xmlPiLoopEofHook)         g_xmlPiLoopEofHook->disable();
    if (*g_xmlPiEqHook)              g_xmlPiEqHook->disable();
    if (*g_xmlPiQuoteHook)           g_xmlPiQuoteHook->disable();
    if (*g_xmlDtdCloseHook)          g_xmlDtdCloseHook->disable();
    if (*g_xmlCreateAllocHook)       g_xmlCreateAllocHook->disable();
    if (*g_xmlPushAfterCreateHook)   g_xmlPushAfterCreateHook->disable();
    if (*g_dimeEnqueueHook)          g_dimeEnqueueHook->disable();
    if (*g_dimeDisconnHook)          g_dimeDisconnHook->disable();
    if (*g_originRpCooldownHook)     g_originRpCooldownHook->disable();
    if (ru::hooks::DrainActiveCalls(g_activeOnlineSecCalls, 200)) {
        if (*g_blazeXmlStartElementHook) g_blazeXmlStartElementHook->reset();
        if (*g_qosFwNumIfHook)           g_qosFwNumIfHook->reset();
        if (*g_xmlPiLoopEofHook)         g_xmlPiLoopEofHook->reset();
        if (*g_xmlPiEqHook)              g_xmlPiEqHook->reset();
        if (*g_xmlPiQuoteHook)           g_xmlPiQuoteHook->reset();
        if (*g_xmlDtdCloseHook)          g_xmlDtdCloseHook->reset();
        if (*g_xmlCreateAllocHook)       g_xmlCreateAllocHook->reset();
        if (*g_xmlPushAfterCreateHook)   g_xmlPushAfterCreateHook->reset();
        if (*g_dimeEnqueueHook)          g_dimeEnqueueHook->reset();
        if (*g_dimeDisconnHook)          g_dimeDisconnHook->reset();
        if (*g_originRpCooldownHook)     g_originRpCooldownHook->reset();
    } else {
        log::Warn("Online: shutdown drain timed out for Blaze/DirtySDK/XmlReader/DIME guards; retaining disabled hooks.");
    }

    g_postUiUpdateCallback.store(nullptr, std::memory_order_release);

    if (g_hooksInstalled.exchange(false, std::memory_order_acq_rel)) {
        const FnUISystemUpdate origRaceUi = g_origRaceUISystemUpdate.load(std::memory_order_acquire);
        (void)mem::PatchVtableSlot(
            kVtableSlotRaceUISystemUpdate,
            origRaceUi ? reinterpret_cast<void*>(origRaceUi) : reinterpret_cast<void*>(kAddrRaceUISystemUpdate));
        const FnUISystemUpdate origUi = g_origUISystemUpdate.load(std::memory_order_acquire);
        (void)mem::PatchVtableSlot(
            kVtableSlotUISystemUpdate,
            origUi ? reinterpret_cast<void*>(origUi) : reinterpret_cast<void*>(kAddrUISystemUpdate));
        const FnPlayVideoOnMessage origOnMsg = g_origPlayVideoOnMessage.load(std::memory_order_acquire);
        (void)mem::PatchVtableSlot(
            kVtableSlotPlayVideoOnMessage,
            origOnMsg ? reinterpret_cast<void*>(origOnMsg) : reinterpret_cast<void*>(kAddrPlayVideoOnMessage));
        const FnPlayVideoDtor origDtor = g_origPlayVideoDtor.load(std::memory_order_acquire);
        (void)mem::PatchVtableSlot(
            kVtableSlotPlayVideoDtor,
            origDtor ? reinterpret_cast<void*>(origDtor) : reinterpret_cast<void*>(kAddrPlayVideoDtor));
        const FnPlayVideoOnDeinit origOnDeinit = g_origPlayVideoOnDeinit.load(std::memory_order_acquire);
        (void)mem::PatchVtableSlot(
            kVtableSlotPlayVideoOnDeinit,
            origOnDeinit ? reinterpret_cast<void*>(origOnDeinit) : reinterpret_cast<void*>(kAddrPlayVideoOnDeinit));
        const FnPlayVideoEvent origEvent = g_origPlayVideoEvent.load(std::memory_order_acquire);
        (void)mem::PatchVtableSlot(
            kVtableSlotPlayVideoEvent,
            origEvent ? reinterpret_cast<void*>(origEvent) : reinterpret_cast<void*>(kAddrPlayVideoEvent));
        const FnPlayVideoCreate origCreate = g_origPlayVideoCreate.load(std::memory_order_acquire);
        (void)mem::PatchVtableSlot(
            kVtableSlotPlayVideoCreate,
            origCreate ? reinterpret_cast<void*>(origCreate) : reinterpret_cast<void*>(kAddrPlayVideoCreate));

        if (ru::hooks::DrainActiveCalls(g_activeIntroSkipCalls, 200)) {
            g_origPlayVideoCreate.store(nullptr, std::memory_order_release);
            g_origPlayVideoEvent.store(nullptr, std::memory_order_release);
            g_origPlayVideoOnDeinit.store(nullptr, std::memory_order_release);
            g_origPlayVideoDtor.store(nullptr, std::memory_order_release);
            g_origPlayVideoOnMessage.store(nullptr, std::memory_order_release);
            g_origUISystemUpdate.store(nullptr, std::memory_order_release);
            g_origRaceUISystemUpdate.store(nullptr, std::memory_order_release);
        } else {
            log::Warn("IntroSkipFix: active vtable hook calls did not drain during shutdown; retaining fallback pointers.");
        }
    }

    if (g_movieCadencePatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytes(
            kAddrMovieCadenceBumpJcc,
            kExpectedMovieCadenceJne,
            sizeof(kExpectedMovieCadenceJne));
    }

    if (*g_videoSlotUpdateHook)        g_videoSlotUpdateHook->disable();
    if (*g_videoSlotRenderHook)        g_videoSlotRenderHook->disable();
    if (*g_videoSlotApplyAspectHook)   g_videoSlotApplyAspectHook->disable();
    if (*g_videoSlotStopDoneHook)      g_videoSlotStopDoneHook->disable();
    if (*g_videoSlotQueuePlayHook)     g_videoSlotQueuePlayHook->disable();
    if (*g_moviePlayerStopAsyncHook)   g_moviePlayerStopAsyncHook->disable();
    if (*g_movieAsyncUnloaderFreeHook) g_movieAsyncUnloaderFreeHook->disable();
    if (*g_movieSubsystemDtorHook)     g_movieSubsystemDtorHook->disable();
    if (ru::hooks::DrainActiveCalls(g_activeVideoSlotCalls, 200)) {
        if (*g_videoSlotUpdateHook)        g_videoSlotUpdateHook->reset();
        if (*g_videoSlotRenderHook)        g_videoSlotRenderHook->reset();
        if (*g_videoSlotApplyAspectHook)   g_videoSlotApplyAspectHook->reset();
        if (*g_videoSlotStopDoneHook)      g_videoSlotStopDoneHook->reset();
        if (*g_videoSlotQueuePlayHook)     g_videoSlotQueuePlayHook->reset();
        if (*g_moviePlayerStopAsyncHook)   g_moviePlayerStopAsyncHook->reset();
        if (*g_movieAsyncUnloaderFreeHook) g_movieAsyncUnloaderFreeHook->reset();
        if (*g_movieSubsystemDtorHook)     g_movieSubsystemDtorHook->reset();
        AcquireSRWLockExclusive(&g_pendingUnloadersLock);
        std::memset(g_pendingMovieUnloaders, 0, sizeof(g_pendingMovieUnloaders));
        ReleaseSRWLockExclusive(&g_pendingUnloadersLock);
        if (g_videoSlotMovieCsInit.exchange(false, std::memory_order_acq_rel)) {
            DeleteCriticalSection(&g_videoSlotMovieCs);
        }
    }
}

} // namespace ru::gameplay
