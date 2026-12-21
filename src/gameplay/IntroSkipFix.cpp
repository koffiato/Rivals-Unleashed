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
    LogoLoop,  // 87ccd7fc-a061-437c-b12b-5c66f55d5c29 (Title background loop, Repeat=1; NEVER skip.)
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

constexpr uintptr_t kAddrInputCacheGetLevelEnd    = 0x14028AB8AULL;
constexpr uintptr_t kAddrInputCacheGetLevel    = 0x14028AB50ULL;
constexpr uintptr_t kAddrVideoSlotStopAndDone    = 0x1403597C0ULL;
constexpr uintptr_t kAddrVideoSlotStopAndDoneEnd = 0x140359977ULL;
constexpr uint8_t kSigVideoSlotStopAndDone[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x57,
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48,
};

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



std::atomic<FnPlayVideoCreate>    g_origPlayVideoCreate{nullptr};
std::atomic<FnPlayVideoEvent>     g_origPlayVideoEvent{nullptr};
std::atomic<FnPlayVideoOnDeinit>  g_origPlayVideoOnDeinit{nullptr};
std::atomic<FnPlayVideoDtor>      g_origPlayVideoDtor{nullptr};
std::atomic<FnPlayVideoOnMessage> g_origPlayVideoOnMessage{nullptr};
std::atomic<FnUISystemUpdate>     g_origUISystemUpdate{nullptr};
std::atomic<FnUISystemUpdate>     g_origRaceUISystemUpdate{nullptr};
std::atomic<uint32_t>             g_activeIntroSkipCalls{0};

constexpr uintptr_t kGlobalBorderInputNodePtr     = 0x141D037E0ULL; // read @ 0x14028B660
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
// Title-Screen Background Loop Handoff Helper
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

    frostbite::RegisterPreInstantiateCallback(&OnPreInstantiateBootflowBlueprint);
    frostbite::InstallBlueprintPatcher();

    log::Info("IntroSkipFix: Installed startup intro hooks (SkipIntro=%d, SkippableAnyKey=%d).",
              skipIntro ? 1 : 0, skippableWithAnyKey ? 1 : 0);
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


} // namespace ru::gameplay
