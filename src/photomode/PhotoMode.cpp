// SPDX-License-Identifier: MIT
#include "photomode/PhotoMode.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/RuntimeState.h"
#include "display/DiaphragmDof.h"
#include "display/DisplayAndInputFix.h"
#include "gameplay/SinglePlayerPauseFix.h"
#include "interpolation/CameraInterpolation.h"
#include "photomode/PhotoModeCamera.h"
#include "photomode/PhotoModeCapture.h"
#include "photomode/PhotoModeEffects.h"
#include "photomode/PhotoModeLutLoader.h"
#include "photomode/PhotoModeUI.h"
#include "photomode/PhotoModeWorld.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ru::photomode {
namespace {

enum class State : uint8_t {
    Inactive = 0,
    Active   = 1,
};

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, Bounds & Prologues
// ============================================================================

constexpr uintptr_t kGlobalMainPtr              = 0x141A4A868ULL; // fb::Main*
constexpr uintptr_t kAddrMainIsServerReady      = 0x14000CB40ULL; // Main::vt[12] (+0x60)
constexpr size_t    kOffMainServer              = 0x50ULL;
constexpr size_t    kOffMainClient              = 0x58ULL;
constexpr size_t    kOffClientState             = 0x338ULL;
constexpr int32_t   kClientStateIngame          = 11;

constexpr uintptr_t kGlobalMenuRootWidgetPtr    = 0x141D9ECF0ULL; // ClientUIMenuRootWidgetEntity*
constexpr uintptr_t kVtableMenuRootWidget       = 0x1415BE8A0ULL;
constexpr size_t    kOffEntityData              = 0x28ULL;
constexpr size_t    kOffMenuRootIsInGarage      = 0xC0ULL;

// Authoritative AllDrive / Online StateMachine chain (verified via 0x140A1955F & 0x140854900)
constexpr uintptr_t kGlobalOnlineInitFlag       = 0x141D8D888ULL; // uint32 bit 0 == initialized
constexpr uintptr_t kGlobalOnlineMgrPtr         = 0x141D8D870ULL; // OnlineManager*
constexpr size_t    kOffOnlineMgrRoot           = 0x58ULL;        // OnlineRoot* (vtable 0x141526150)
constexpr uintptr_t kVtableOnlineRoot           = 0x141526150ULL;
constexpr size_t    kOffOnlineRootController    = 0x1518ULL;      // OnlineController*
constexpr size_t    kOffOnlineCtrlStateMach     = 0x40ULL;        // AllDriveSM* (vtable 0x1415CCAA0)
constexpr uintptr_t kVtableAllDriveSM           = 0x1415CCAA0ULL;
constexpr size_t    kOffSMCurrentState          = 0x68ULL;        // StateMachineEngine::m_currentState
constexpr size_t    kOffSMIdleState             = 0x80ULL;        // IdleState*
constexpr size_t    kOffSMSinglePlayerState     = 0xA8ULL;        // SinglePlayerGameState*
constexpr uintptr_t kVtableSinglePlayerState    = 0x1415CCF08ULL;
constexpr uintptr_t kVtableMultiplayerState     = 0x1415CCE30ULL; // MultiplayerGameState (nested SM at +0xE0)
constexpr size_t    kOffMpSubSMCurrentState     = 0xE0ULL;        // MultiplayerGameState nested SM currentState
constexpr size_t    kOffStateName               = 0x98ULL;        // State::m_name (const char*)

constexpr uintptr_t kGlobalLocalPlayerVehicle   = 0x141D89B58ULL; // ClientRaceVehicleEntity*
constexpr uintptr_t kGlobalPopupRootWidgetPtr   = 0x141D9ECE8ULL; // ClientUIMenuPopupRootWidgetEntity*
constexpr uintptr_t kVtablePopupRootWidget      = 0x1415BD740ULL;
constexpr size_t    kOffPopupListPopUp          = 0x198ULL;       // eastl::list sentinel (next == &self when empty)
constexpr size_t    kOffPopupListKeyboard       = 0x1C0ULL;
constexpr size_t    kOffPopupListQrCode         = 0x1E8ULL;

// AllDrive world-entry intro widget (ClientUIEnterWorldServerListWidgetEntity in win32/levels/hp2/uienterworldserverlist)
// and flow LetterBoxUpdater (ClientLetterBoxEntity singleton)
constexpr uint32_t  kConceptMenu                 = 81u; // InputConceptIdentifiers::ConceptMenu
constexpr uintptr_t kGlobalLetterBoxUpdater      = 0x141D8B898ULL;
constexpr uintptr_t kVtableLetterBoxUpdater      = 0x141539290ULL;
constexpr size_t    kOffLetterBoxCurHeight       = 0x88ULL;
constexpr size_t    kOffLetterBoxTargetHeight    = 0x8CULL;

constexpr uintptr_t kVtableEnterWorldCreator     = 0x14157B4C0ULL;
constexpr uintptr_t kExpectedEnterWorldCreator0  = 0x1403CFB90ULL;
constexpr uintptr_t kVtableSlotEnterWorldCreate  = 0x14157B4C8ULL; // vt[1] (+0x08)
constexpr uintptr_t kAddrEnterWorldCreate        = 0x140919F10ULL;
constexpr uintptr_t kAddrEnterWorldCreateEnd     = 0x140919FBFULL;
constexpr uint8_t   kSigEnterWorldCreate[16]     = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};

constexpr uintptr_t kVtableEnterWorldEntity      = 0x14157B350ULL;
constexpr uintptr_t kExpectedEnterWorldEntity0   = 0x14091BA70ULL;
constexpr uintptr_t kVtableSlotEnterWorldDtor    = 0x14157B390ULL; // vt[8] (+0x40)
constexpr uintptr_t kAddrEnterWorldDtor          = 0x140918490ULL;
constexpr uintptr_t kAddrEnterWorldDtorEnd       = 0x1409184BFULL;
constexpr uint8_t   kSigEnterWorldDtor[16]       = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0xE8,
};

constexpr uintptr_t kVtableSlotEnterWorldDeinit  = 0x14157B3D0ULL; // vt[16] (+0x80)
constexpr uintptr_t kAddrEnterWorldDeinit        = 0x140378640ULL;
constexpr uintptr_t kAddrEnterWorldDeinitEnd     = 0x14037877EULL;
constexpr uint8_t   kSigEnterWorldDeinit[16]     = {
    0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41,
    0x55, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x48,
};

// InputManager::getLevel on BorderInputNode (0x14028AB50..0x14028AB8A; +0x70 = 213-element InputConcept array)
constexpr uintptr_t kAddrInputCacheGetLevel     = 0x14028AB50ULL;
constexpr uintptr_t kAddrInputCacheGetLevelEnd  = 0x14028AB8AULL;
constexpr uint8_t   kSigInputCacheGetLevel[16]  = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x41, 0x70,
    0x48, 0x85, 0xC0, 0x74, 0x25, 0x81, 0xFA, 0xD4,
};

// XInputGetState thunk (0x140D0BFDC) & IAT slot (0x1413AB150): single caller at 0x14034A59E (XInputPad::read)
constexpr uintptr_t kAddrXInputGetStateThunk    = 0x140D0BFDCULL;
constexpr uintptr_t kAddrXInputGetStateIatSlot  = 0x1413AB150ULL;
constexpr uint8_t   kSigXInputGetStateThunk[6]  = {
    0xFF, 0x25, 0x6E, 0xF1, 0x69, 0x00,
};

// DirectInput8 keyboard scancodes (DIK_*)
constexpr uint8_t kDikEscape    = 0x01;
constexpr uint8_t kDik1         = 0x02;
constexpr uint8_t kDik2         = 0x03;
constexpr uint8_t kDik3         = 0x04;
constexpr uint8_t kDikMinus     = 0x0C;
constexpr uint8_t kDikEquals    = 0x0D;
constexpr uint8_t kDikBack      = 0x0E;
constexpr uint8_t kDikTab       = 0x0F;
constexpr uint8_t kDikQ         = 0x10;
constexpr uint8_t kDikW         = 0x11;
constexpr uint8_t kDikE         = 0x12;
constexpr uint8_t kDikP         = 0x19;
constexpr uint8_t kDikLBracket  = 0x1A;
constexpr uint8_t kDikRBracket  = 0x1B;
constexpr uint8_t kDikReturn    = 0x1C;
constexpr uint8_t kDikLControl  = 0x1D;
constexpr uint8_t kDikA         = 0x1E;
constexpr uint8_t kDikS         = 0x1F;
constexpr uint8_t kDikD         = 0x20;
constexpr uint8_t kDikF         = 0x21;
constexpr uint8_t kDikLShift    = 0x2A;
constexpr uint8_t kDikZ         = 0x2C;
constexpr uint8_t kDikX         = 0x2D;
constexpr uint8_t kDikC         = 0x2E;
constexpr uint8_t kDikV         = 0x2F;
constexpr uint8_t kDikRShift    = 0x36;
constexpr uint8_t kDikLAlt      = 0x38;
constexpr uint8_t kDikSpace     = 0x39;
constexpr uint8_t kDikF2        = 0x3C;
constexpr uint8_t kDikUp        = 0xC8;
constexpr uint8_t kDikPrior     = 0xC9; // Page Up
constexpr uint8_t kDikLeft      = 0xCB;
constexpr uint8_t kDikRight     = 0xCD;
constexpr uint8_t kDikDown      = 0xD0;
constexpr uint8_t kDikNext      = 0xD1; // Page Down

// XInput bitmasks & struct matching Windows <xinput.h>
constexpr WORD kXInputDpadUp        = 0x0001u;
constexpr WORD kXInputDpadDown      = 0x0002u;
constexpr WORD kXInputDpadLeft      = 0x0004u;
constexpr WORD kXInputDpadRight     = 0x0008u;
constexpr WORD kXInputStart         = 0x0010u;
constexpr WORD kXInputLeftThumb     = 0x0040u; // L3
constexpr WORD kXInputRightThumb    = 0x0080u; // R3
constexpr WORD kXInputLeftShoulder  = 0x0100u; // LB
constexpr WORD kXInputRightShoulder = 0x0200u; // RB
constexpr WORD kXInputA             = 0x1000u;
constexpr WORD kXInputB             = 0x2000u;
constexpr WORD kXInputX             = 0x4000u;
constexpr WORD kXInputY             = 0x8000u;

#pragma pack(push, 1)
struct RawXInputGamepad {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};
struct RawXInputState {
    DWORD            dwPacketNumber;
    RawXInputGamepad Gamepad;
};
#pragma pack(pop)
static_assert(sizeof(RawXInputGamepad) == 12, "Unexpected RawXInputGamepad size!");
static_assert(sizeof(RawXInputState) == 16, "Unexpected RawXInputState size!");

constexpr ULONGLONG kHoldThresholdMs       = 350ULL;  // Tap < 350ms = Quick Snapshot, Hold >= 350ms = Photo Mode
constexpr ULONGLONG kReleaseLatchMaxMs     = 300ULL;  // Anti-stuck-button latch after Photo Mode exit
constexpr float     kNavRepeatDelaySec     = 0.320f;  // 320ms initial hold delay before key-repeat
constexpr float     kNavRepeatIntervalSec  = 0.100f;  // 10 steps/sec (100ms interval)
constexpr float     kNavRepeatAccelAfter   = 1.200f;  // Step up repeat rate after > 1.2s continuous hold
constexpr float     kNavRepeatFastInterval = 0.0625f; // 16 steps/sec (62.5ms interval) for long slider holds

using FnXInputGetState    = DWORD(WINAPI*)(DWORD dwUserIndex, RawXInputState* pState);
using FnMainIsServerReady = bool(__fastcall*)(void* mainPtr);
using FnEnterWorldCreate  = void*(__fastcall*)(void* creator, void* initInfo);
using FnEnterWorldDeinit  = void(__fastcall*)(void* self, const void* deinitInfo);
using FnEnterWorldDtor    = void*(__fastcall*)(void* self, uint32_t flags);

// ============================================================================
// Persistent Module State (Strictly Zero thread_local / Zero .tls Sections)
// ============================================================================

ru::NoDestruct<SafetyHookInline> g_inputCacheGetLevelHook;
ru::NoDestruct<PhotoModeCamera>  g_camera;

std::atomic<bool>             g_installed{false};
std::atomic<bool>             g_xinputIatPatched{false};
std::atomic<FnXInputGetState> g_origXInputGetState{nullptr};
std::atomic<bool>               g_enterWorldVtableHooked{false};
std::atomic<FnEnterWorldCreate> g_origEnterWorldCreate{nullptr};
std::atomic<FnEnterWorldDeinit> g_origEnterWorldDeinit{nullptr};
std::atomic<FnEnterWorldDtor>   g_origEnterWorldDtor{nullptr};
std::atomic<bool>               g_enterWorldIntroActive{false};
std::atomic<uint32_t>         g_activeHookCalls{0};

SRWLOCK   g_enterWorldLock = SRWLOCK_INIT;
uintptr_t g_enterWorldEntities[8]{};

std::atomic<uint8_t>          g_state{static_cast<uint8_t>(State::Inactive)};
std::atomic<bool>             g_pendingEnter{false};
std::atomic<bool>             g_pendingExit{false};
std::atomic<bool>             g_pendingQuickSnapshot{false};

std::atomic<bool>             g_uiHiddenByUser{false};
std::atomic<bool>             g_simPausedInPhotoMode{false};
std::atomic<bool>             g_pauseSupportedInSession{false};
std::atomic<float>            g_slowMoScale{1.0f};
std::atomic<bool>             g_usingGamepad{false};

// Trigger & suppression atomics
std::atomic<bool>             g_releaseLatchActive{false};
std::atomic<ULONGLONG>        g_releaseLatchUntilMs{0};
std::atomic<bool>             g_latchKbClear{true};
std::atomic<bool>             g_latchPadClear{true};

// Monotonic QPC timer
std::atomic<int64_t>          g_qpcFreq{0};

// Trigger hold state machines (guarded by g_inputLock)
SRWLOCK              g_inputLock = SRWLOCK_INIT;
bool                 g_kbF2Down      = false;
bool                 g_kbF2FiredHold = false;
ULONGLONG            g_kbF2PressMs   = 0;
std::atomic<bool>    g_kbF2DownHint{false};

bool                 g_padTrigDown      = false;
bool                 g_padTrigFiredHold = false;
ULONGLONG            g_padTrigPressMs   = 0;
std::atomic<bool>    g_padTrigDownHint{false};
DWORD                g_activePadSlot    = 0;
bool                 g_hasPadSnapshot   = false;
RawXInputGamepad     g_latestPad{};
std::atomic<bool>    g_hasPadSnapshotAtomic{false};
std::atomic<DWORD>   g_activePadSlotAtomic{0};
std::atomic<WORD>    g_lastPadButtonsAtomic{0};

// Per-frame edge detection & interactive 3-tab drawer state (main game thread only while Active)
uint8_t   g_prevKeys[256]{};
WORD      g_prevPadButtons = 0;
bool      g_entryWaitF2Release      = false;
bool      g_entryWaitPadTrigRelease = false;
bool      g_padActiveTriggerDown    = false;
ULONGLONG g_padActiveTriggerPressMs = 0;
bool      g_padActiveTriggerHandled = false;

bool             g_showEffectsDrawer   = true;
PhotoModeTab     g_activeTab           = PhotoModeTab::Camera;
int              g_selectedRowByTab[3] = {0, 0, 0};
CompositionGuide g_compositionGuide    = CompositionGuide::Off;

PhotoModeEffectsState g_effectsState{};
PhotoModeWorldState   g_worldState{};
bool                  g_afLockActive     = false;
bool                  g_afLockIsInfinity = false;
bool                  g_afLockOnCar      = false;
fb::Vec3              g_afLockWorldPos{};
fb::Vec3              g_afLockCarRel{};
float                 g_afLockLastDistM  = 4.5f;
float                 g_initialTodHours = 12.0f;
float                 g_initialRain     = 0.0f;
float                 g_initialSnow     = 0.0f;
float                 g_initialCarWetness = 0.0f;
bool                          g_isPlayerCop     = false;
PlayerVehicleAeroCapabilities g_playerAeroCaps{};

struct RepeatTimer {
    bool  held        = false;
    float holdElapsed = 0.0f;
    float repeatAccum = 0.0f;

    bool Update(bool down, float dt, bool allowFastAccel) noexcept {
        if (!down) {
            Reset();
            return false;
        }
        if (!held) {
            held        = true;
            holdElapsed = 0.0f;
            repeatAccum = 0.0f;
            return true; // Immediate single discrete step on tap
        }
        const float prevElapsed = holdElapsed;
        holdElapsed += dt;
        if (holdElapsed < kNavRepeatDelaySec) {
            return false;
        }
        const float activeDt = (prevElapsed < kNavRepeatDelaySec)
                                   ? (holdElapsed - kNavRepeatDelaySec)
                                   : dt;
        repeatAccum += activeDt;
        const float interval = (allowFastAccel && holdElapsed > kNavRepeatAccelAfter)
                                   ? kNavRepeatFastInterval
                                   : kNavRepeatIntervalSec;
        if (repeatAccum >= interval) {
            repeatAccum -= interval;
            if (repeatAccum >= interval) {
                repeatAccum = 0.0f; // Never jump multiple steps on a frame hitch
            }
            return true;
        }
        return false;
    }

    void Reset() noexcept {
        held        = false;
        holdElapsed = 0.0f;
        repeatAccum = 0.0f;
    }
};

RepeatTimer g_repUp{};
RepeatTimer g_repDown{};
RepeatTimer g_repLeft{};
RepeatTimer g_repRight{};
RepeatTimer g_repDpadLensUp{};
RepeatTimer g_repDpadLensDown{};
RepeatTimer g_repDpadLensLeft{};
RepeatTimer g_repDpadLensRight{};

void ResetAllRepeatTimers() noexcept {
    g_repUp.Reset();
    g_repDown.Reset();
    g_repLeft.Reset();
    g_repRight.Reset();
    g_repDpadLensUp.Reset();
    g_repDpadLensDown.Reset();
    g_repDpadLensLeft.Reset();
    g_repDpadLensRight.Reset();
}

SRWLOCK g_lifecycleLock = SRWLOCK_INIT;

struct ScopedSrwExclusive {
    SRWLOCK* lock = nullptr;
    explicit ScopedSrwExclusive(SRWLOCK* l) noexcept : lock(l) {
        AcquireSRWLockExclusive(lock);
    }
    ~ScopedSrwExclusive() noexcept {
        if (lock) {
            ReleaseSRWLockExclusive(lock);
        }
    }
    ScopedSrwExclusive(const ScopedSrwExclusive&) = delete;
    ScopedSrwExclusive& operator=(const ScopedSrwExclusive&) = delete;
};

struct ScopedActiveHookCall {
    ScopedActiveHookCall() noexcept {
        g_activeHookCalls.fetch_add(1u, std::memory_order_acq_rel);
    }
    ~ScopedActiveHookCall() noexcept {
        g_activeHookCalls.fetch_sub(1u, std::memory_order_release);
    }
    ScopedActiveHookCall(const ScopedActiveHookCall&) = delete;
    ScopedActiveHookCall& operator=(const ScopedActiveHookCall&) = delete;
};

// ============================================================================
// Low-Level Verification, Timing & SEH Safety Helpers
// ============================================================================

ULONGLONG GetMonotonicTimeMs() noexcept {
    int64_t freq = g_qpcFreq.load(std::memory_order_relaxed);
    if (freq <= 0) {
        LARGE_INTEGER f{};
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            freq = f.QuadPart;
            g_qpcFreq.store(freq, std::memory_order_relaxed);
        }
    }
    LARGE_INTEGER now{};
    if (freq > 0 && QueryPerformanceCounter(&now) && now.QuadPart >= 0) {
        return static_cast<ULONGLONG>(
            (static_cast<uint64_t>(now.QuadPart) / static_cast<uint64_t>(freq)) * 1000ULL +
            ((static_cast<uint64_t>(now.QuadPart) % static_cast<uint64_t>(freq)) * 1000ULL) /
                static_cast<uint64_t>(freq));
    }
    return GetTickCount64();
}

bool IsWindowFocusedSeh() noexcept {
    return ru::display::IsGameWindowForeground();
}

bool IsModalPopupActiveSeh() noexcept {
    __try {
        const uintptr_t popupRoot = *reinterpret_cast<const uintptr_t*>(kGlobalPopupRootWidgetPtr);
        if (!ru::seh::IsPlausibleUserPtr(popupRoot) ||
            *reinterpret_cast<const uintptr_t*>(popupRoot) != kVtablePopupRootWidget) {
            return false;
        }
        const auto isListNonEmpty = [popupRoot](size_t listOff) noexcept -> bool {
            const uintptr_t sentinel = popupRoot + listOff;
            const uintptr_t head     = *reinterpret_cast<const uintptr_t*>(sentinel);
            return head != 0ULL && head != sentinel;
        };
        return isListNonEmpty(kOffPopupListPopUp) ||
               isListNonEmpty(kOffPopupListKeyboard) ||
               isListNonEmpty(kOffPopupListQrCode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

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

struct SessionSafetySnapshot {
    bool inGame                   = false;
    bool serverReady              = false;
    bool hasPlayerCar             = false;
    bool drivingMenuOpen          = false;
    bool inGarage                 = false;
    bool enterWorldIntroActive    = false;
    bool cinematicLetterBoxActive = false;
    bool allDriveDrivingOk        = true;
};

void TrackEnterWorldEntity(uintptr_t entityAddr) noexcept {
    if (entityAddr == 0ULL) {
        return;
    }
    AcquireSRWLockExclusive(&g_enterWorldLock);
    bool exists    = false;
    size_t freeIdx = 8u;
    for (size_t i = 0; i < 8u; ++i) {
        if (g_enterWorldEntities[i] == entityAddr) {
            exists = true;
            break;
        }
        if (g_enterWorldEntities[i] == 0ULL && freeIdx == 8u) {
            freeIdx = i;
        }
    }
    if (!exists && freeIdx < 8u) {
        g_enterWorldEntities[freeIdx] = entityAddr;
    }
    g_enterWorldIntroActive.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_enterWorldLock);
}

void UntrackEnterWorldEntity(uintptr_t entityAddr) noexcept {
    if (entityAddr == 0ULL) {
        return;
    }
    AcquireSRWLockExclusive(&g_enterWorldLock);
    bool anyActive = false;
    for (uintptr_t& slot : g_enterWorldEntities) {
        if (slot == entityAddr) {
            slot = 0ULL;
        } else if (slot != 0ULL) {
            anyActive = true;
        }
    }
    g_enterWorldIntroActive.store(anyActive, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_enterWorldLock);
}

void ClearEnterWorldEntities() noexcept {
    AcquireSRWLockExclusive(&g_enterWorldLock);
    for (uintptr_t& slot : g_enterWorldEntities) {
        slot = 0ULL;
    }
    g_enterWorldIntroActive.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_enterWorldLock);
}

bool IsEnterWorldVtableSeh(uintptr_t entityAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        return *reinterpret_cast<const uintptr_t*>(entityAddr) == kVtableEnterWorldEntity;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsCinematicLetterBoxActiveSeh() noexcept {
    __try {
        const uintptr_t lb = *reinterpret_cast<const uintptr_t*>(kGlobalLetterBoxUpdater);
        if (!ru::seh::IsPlausibleUserPtr(lb) || *reinterpret_cast<const uintptr_t*>(lb) != kVtableLetterBoxUpdater) {
            return false;
        }
        const float cur    = *reinterpret_cast<const float*>(lb + kOffLetterBoxCurHeight);
        const float target = *reinterpret_cast<const float*>(lb + kOffLetterBoxTargetHeight);
        return (std::isfinite(cur) && cur > 0.001f) || (std::isfinite(target) && target > 0.001f);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadMenuRootStateSeh(bool& outInGarage, bool& outDrivingMenuOpen) noexcept {
    outInGarage        = false;
    outDrivingMenuOpen = false;
    __try {
        const uintptr_t menuRoot = *reinterpret_cast<const uintptr_t*>(kGlobalMenuRootWidgetPtr);
        if (ru::seh::IsPlausibleUserPtr(menuRoot) && *reinterpret_cast<const uintptr_t*>(menuRoot) == kVtableMenuRootWidget) {
            const uintptr_t menuData = *reinterpret_cast<const uintptr_t*>(menuRoot + kOffEntityData);
            if (ru::seh::IsPlausibleUserPtr(menuData)) {
                const uint8_t isInGarage = *reinterpret_cast<const uint8_t*>(menuData + kOffMenuRootIsInGarage);
                if (isInGarage != 0u) {
                    outInGarage = true;
                } else {
                    outDrivingMenuOpen = true;
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outInGarage        = false;
        outDrivingMenuOpen = false;
        return false;
    }
}

bool ShouldSuppressMenuConceptInIntro() noexcept {
    const bool introEntityAlive = g_enterWorldIntroActive.load(std::memory_order_acquire);
    const bool letterBoxActive  = IsCinematicLetterBoxActiveSeh();
    if (!introEntityAlive && !letterBoxActive) {
        return false;
    }

    bool inGame = false;
    __try {
        const uintptr_t mainAddr = *reinterpret_cast<const uintptr_t*>(kGlobalMainPtr);
        if (ru::seh::IsPlausibleUserPtr(mainAddr)) {
            const uintptr_t clientAddr = *reinterpret_cast<const uintptr_t*>(mainAddr + kOffMainClient);
            if (ru::seh::IsPlausibleUserPtr(clientAddr)) {
                inGame = (*reinterpret_cast<const int32_t*>(clientAddr + kOffClientState) == kClientStateIngame);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        inGame = false;
    }

    if (!inGame) {
        if (introEntityAlive) {
            ClearEnterWorldEntities();
        }
        return false;
    }

    bool inGarage        = false;
    bool drivingMenuOpen = false;
    (void)ReadMenuRootStateSeh(inGarage, drivingMenuOpen);
    if (inGarage || drivingMenuOpen) {
        return false;
    }

    return introEntityAlive || letterBoxActive;
}

bool ReadSessionSafetySeh(SessionSafetySnapshot& out) noexcept {
    out = {};
    __try {
        const uintptr_t mainAddr = *reinterpret_cast<const uintptr_t*>(kGlobalMainPtr);
        if (!ru::seh::IsPlausibleUserPtr(mainAddr)) {
            return false;
        }

        const uintptr_t clientAddr = *reinterpret_cast<const uintptr_t*>(mainAddr + kOffMainClient);
        if (ru::seh::IsPlausibleUserPtr(clientAddr)) {
            const int32_t clientState = *reinterpret_cast<const int32_t*>(clientAddr + kOffClientState);
            out.inGame = (clientState == kClientStateIngame);
        }

        const uintptr_t serverAddr = *reinterpret_cast<const uintptr_t*>(mainAddr + kOffMainServer);
        if (!ru::seh::IsPlausibleUserPtr(serverAddr)) {
            out.serverReady = out.inGame;
        } else {
            out.serverReady = reinterpret_cast<FnMainIsServerReady>(kAddrMainIsServerReady)(
                reinterpret_cast<void*>(mainAddr));
        }

        const uintptr_t localCar = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehicle);
        out.hasPlayerCar = ru::seh::IsPlausibleUserPtr(localCar);

        (void)ReadMenuRootStateSeh(out.inGarage, out.drivingMenuOpen);

        if (!out.inGame) {
            if (g_enterWorldIntroActive.load(std::memory_order_acquire)) {
                ClearEnterWorldEntities();
            }
            out.enterWorldIntroActive    = false;
            out.cinematicLetterBoxActive = false;
        } else {
            out.enterWorldIntroActive = g_enterWorldIntroActive.load(std::memory_order_acquire);
            out.cinematicLetterBoxActive =
                (!out.inGarage && !out.drivingMenuOpen) && IsCinematicLetterBoxActiveSeh();
        }

        // Default true when OnlineManager / AllDriveSM is null so offline/early states never false-fail.
        out.allDriveDrivingOk = true;
        if ((*reinterpret_cast<const uint32_t*>(kGlobalOnlineInitFlag) & 1u) != 0u) {
            const uintptr_t onlineMgr = *reinterpret_cast<const uintptr_t*>(kGlobalOnlineMgrPtr);
            if (ru::seh::IsPlausibleUserPtr(onlineMgr)) {
                const uintptr_t onlineRoot = *reinterpret_cast<const uintptr_t*>(onlineMgr + kOffOnlineMgrRoot);
                if (ru::seh::IsPlausibleUserPtr(onlineRoot) &&
                    *reinterpret_cast<const uintptr_t*>(onlineRoot) == kVtableOnlineRoot) {
                    const uintptr_t onlineCtrl = *reinterpret_cast<const uintptr_t*>(onlineRoot + kOffOnlineRootController);
                    if (ru::seh::IsPlausibleUserPtr(onlineCtrl)) {
                        const uintptr_t candidateSM = *reinterpret_cast<const uintptr_t*>(onlineCtrl + kOffOnlineCtrlStateMach);
                        if (candidateSM != 0ULL) {
                            if (!ru::seh::IsPlausibleUserPtr(candidateSM) ||
                                *reinterpret_cast<const uintptr_t*>(candidateSM) != kVtableAllDriveSM) {
                                out.allDriveDrivingOk = false;
                            } else {
                                const uintptr_t curState  = *reinterpret_cast<const uintptr_t*>(candidateSM + kOffSMCurrentState);
                                const uintptr_t spState   = *reinterpret_cast<const uintptr_t*>(candidateSM + kOffSMSinglePlayerState);
                                const uintptr_t idleState = *reinterpret_cast<const uintptr_t*>(candidateSM + kOffSMIdleState);
                                if (!ru::seh::IsPlausibleUserPtr(curState) || curState == idleState) {
                                    out.allDriveDrivingOk = false;
                                } else {
                                    const bool isSpState =
                                        (curState == spState &&
                                         *reinterpret_cast<const uintptr_t*>(curState) == kVtableSinglePlayerState);
                                    char stateNameBuf[64]{};
                                    const char* stateNamePtr = *reinterpret_cast<const char* const*>(curState + kOffStateName);
                                    CopySafeAsciiName(stateNamePtr, stateNameBuf);

                                    bool isMpState = (std::strcmp(stateNameBuf, "MultiplayerGameState") == 0);
                                    if (isMpState &&
                                        *reinterpret_cast<const uintptr_t*>(curState) == kVtableMultiplayerState) {
                                        const uintptr_t mpSubState =
                                            *reinterpret_cast<const uintptr_t*>(curState + kOffMpSubSMCurrentState);
                                        if (ru::seh::IsPlausibleUserPtr(mpSubState)) {
                                            char subNameBuf[64]{};
                                            const char* subNamePtr =
                                                *reinterpret_cast<const char* const*>(mpSubState + kOffStateName);
                                            CopySafeAsciiName(subNamePtr, subNameBuf);
                                            if (std::strcmp(subNameBuf, "WaitingForHostMigration") == 0 ||
                                                std::strcmp(subNameBuf, "HostMigration") == 0) {
                                                isMpState = false;
                                            }
                                        }
                                    }

                                    out.allDriveDrivingOk = isSpState || isMpState;
                                }
                            }
                        }
                    }
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {};
        return false;
    }
}

bool CanEnterPhotoMode() noexcept {
    if (!ru::Config::Get().enablePhotoMode) {
        return false;
    }
    SessionSafetySnapshot snap{};
    if (!ReadSessionSafetySeh(snap)) {
        return false;
    }
    if (!snap.inGame || !snap.serverReady || !snap.hasPlayerCar ||
        snap.inGarage || snap.drivingMenuOpen ||
        snap.enterWorldIntroActive || snap.cinematicLetterBoxActive ||
        !snap.allDriveDrivingOk || !IsPhotoModeUiReady() ||
        ru::interp::IsActiveCameraTimelineCutscene() || IsModalPopupActiveSeh() ||
        ru::gameplay::IsScreenFadeActive()) {
        return false;
    }
    return true;
}

bool IsSessionStillSafeWhileActive() noexcept {
    SessionSafetySnapshot snap{};
    if (!ReadSessionSafetySeh(snap)) {
        return false;
    }
    return snap.inGame && snap.serverReady && snap.hasPlayerCar &&
           !snap.inGarage && !snap.drivingMenuOpen &&
           !snap.enterWorldIntroActive && !snap.cinematicLetterBoxActive &&
           snap.allDriveDrivingOk &&
           !ru::interp::IsActiveCameraTimelineCutscene() && !IsModalPopupActiveSeh();
}

float ResolveConfiguredCaptureScale() noexcept {
    const int mode = ru::Config::Get().photoModeCaptureScale;
    switch (mode) {
        case 1:  return 1.5f;
        case 2:  return 2.0f;
        default: return 0.0f; // Current Render Scale
    }
}

float GetGuideCropAspect(CompositionGuide guide) noexcept {
    switch (guide) {
        case CompositionGuide::Cinemascope239: return 2.39f;
        case CompositionGuide::Portrait45:     return 0.80f; // 4:5
        default:                               return 0.0f;
    }
}

const char* GetGuideLabel(CompositionGuide guide) noexcept {
    switch (guide) {
        case CompositionGuide::RuleOfThirds:   return "Rule of Thirds";
        case CompositionGuide::GoldenRatio:    return "Golden Ratio";
        case CompositionGuide::Cinemascope239: return "2.39:1 Cinemascope";
        case CompositionGuide::Portrait45:     return "4:5 Portrait";
        case CompositionGuide::Off:
        default:                               return "Off";
    }
}

const char* GetCaptureScaleLabel(int scaleMode) noexcept {
    switch (scaleMode) {
        case 1:  return "150%";
        case 2:  return "200%";
        default: return "Render Scale";
    }
}

void OnCaptureFinishedBridge(bool ok, const wchar_t* /*path*/, uint32_t w, uint32_t h) {
    ScopedActiveHookCall callGuard;
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }

    char toast[128]{};
    if (ok && w > 0u && h > 0u) {
        std::snprintf(toast, sizeof(toast), "SNAPSHOT SAVED - %ux%u PNG", w, h);
    } else if (ok) {
        std::snprintf(toast, sizeof(toast), "SNAPSHOT SAVED");
    } else {
        std::snprintf(toast, sizeof(toast), "SNAPSHOT FAILED");
    }
    ShowPhotoModeToast(toast, 2.8f);
}

bool IsCaptureCurrentlyBusy() noexcept {
    return IsCaptureBusy();
}

void ClearAfLock() noexcept {
    g_afLockActive     = false;
    g_afLockIsInfinity = false;
    g_afLockOnCar      = false;
    g_afLockWorldPos   = {};
    g_afLockCarRel     = {};
    g_afLockLastDistM  = 4.5f;
}

fb::Vec3 ExtractCameraLookDir(const fb::LinearTransform& xf) noexcept {
    // Frostbite right-handed camera LinearTransform: forward = +Back (-LookDir).
    const float lx    = -xf.forward.x;
    const float ly    = -xf.forward.y;
    const float lz    = -xf.forward.z;
    const float lenSq = lx * lx + ly * ly + lz * lz;
    if (std::isfinite(lenSq) && lenSq > 1e-6f) {
        const float inv = 1.0f / std::sqrt(lenSq);
        return fb::Vec3{lx * inv, ly * inv, lz * inv};
    }
    return fb::Vec3{0.0f, 0.0f, -1.0f};
}

float ComputeAfLockPlanarDistanceMeters(const CameraTelemetry& camTel) noexcept {
    if (!g_afLockActive) {
        return camTel.autoFocusDistance;
    }
    if (g_afLockIsInfinity) {
        g_afLockLastDistM = 500.0f;
        return 500.0f;
    }

    fb::Vec3 worldPt = g_afLockWorldPos;
    if (g_afLockOnCar) {
        fb::LinearTransform carXf{};
        if (PhotoModeCamera::TryReadPlayerCarTransform(carXf)) {
            const float rx  = carXf.left.x,    ry = carXf.left.y,    rz = carXf.left.z;
            const float ux  = carXf.up.x,      uy = carXf.up.y,      uz = carXf.up.z;
            const float fx  = carXf.forward.x, fy = carXf.forward.y, fz = carXf.forward.z;
            const float rSq = rx * rx + ry * ry + rz * rz;
            const float uSq = ux * ux + uy * uy + uz * uz;
            const float fSq = fx * fx + fy * fy + fz * fz;
            if (std::isfinite(rSq) && std::isfinite(uSq) && std::isfinite(fSq) &&
                rSq > 0.5f && rSq < 2.0f && uSq > 0.5f && uSq < 2.0f && fSq > 0.5f && fSq < 2.0f &&
                std::isfinite(carXf.trans.x) && std::isfinite(carXf.trans.y) && std::isfinite(carXf.trans.z)) {
                worldPt.x = carXf.trans.x + rx * g_afLockCarRel.x + ux * g_afLockCarRel.y + fx * g_afLockCarRel.z;
                worldPt.y = carXf.trans.y + ry * g_afLockCarRel.x + uy * g_afLockCarRel.y + fy * g_afLockCarRel.z;
                worldPt.z = carXf.trans.z + rz * g_afLockCarRel.x + uz * g_afLockCarRel.y + fz * g_afLockCarRel.z;
                g_afLockWorldPos = worldPt;
            }
        }
    }

    const fb::Vec3 lookDir = ExtractCameraLookDir(camTel.transform);
    const float dx      = worldPt.x - camTel.transform.trans.x;
    const float dy      = worldPt.y - camTel.transform.trans.y;
    const float dz      = worldPt.z - camTel.transform.trans.z;
    const float planarZ = dx * lookDir.x + dy * lookDir.y + dz * lookDir.z;
    const float euclid  = std::sqrt(dx * dx + dy * dy + dz * dz);

    float dist = g_afLockLastDistM;
    if (std::isfinite(planarZ) && planarZ > 0.25f) {
        dist = fb::clamp(planarZ, 0.30f, 500.0f);
    } else if (std::isfinite(euclid) && euclid > 0.0f) {
        dist = fb::clamp(euclid, 0.35f, 500.0f);
    }
    g_afLockLastDistM = dist;
    return dist;
}

float ResolveLiveFocusDistanceMeters(const CameraTelemetry& camTel) noexcept {
    if (g_effectsState.focusMode == PhotoModeFocusMode::Manual) {
        return g_effectsState.manualFocusDist;
    }
    if (g_effectsState.focusMode == PhotoModeFocusMode::Auto) {
        if (g_afLockActive) {
            return ComputeAfLockPlanarDistanceMeters(camTel);
        }
        const float liveAf = ru::display::GetActiveDofFocusMeters();
        if (std::isfinite(liveAf) && liveAf >= 0.25f && liveAf <= 500.0f) {
            return liveAf;
        }
    }
    return camTel.autoFocusDistance;
}

void EngageAfLockFromCrosshair(const CameraTelemetry& camTel) noexcept {
    const float spotDepthM = ru::display::GetCenterCrosshairDepthMeters();
    if (std::isfinite(spotDepthM) && spotDepthM >= 499.0f) {
        g_afLockActive     = true;
        g_afLockIsInfinity = true;
        g_afLockOnCar      = false;
        g_afLockWorldPos   = {};
        g_afLockCarRel     = {};
        g_afLockLastDistM  = 500.0f;
        return;
    }

    const float lockDistM = (std::isfinite(spotDepthM) && spotDepthM >= 0.25f)
                                ? fb::clamp(spotDepthM, 0.30f, 499.0f)
                                : fb::clamp(ResolveLiveFocusDistanceMeters(camTel), 0.35f, 499.0f);
    const fb::Vec3 lookDir = ExtractCameraLookDir(camTel.transform);
    const fb::Vec3 worldPt{
        camTel.transform.trans.x + lookDir.x * lockDistM,
        camTel.transform.trans.y + lookDir.y * lockDistM,
        camTel.transform.trans.z + lookDir.z * lockDistM,
    };

    g_afLockActive     = true;
    g_afLockIsInfinity = false;
    g_afLockOnCar      = false;
    g_afLockWorldPos   = worldPt;
    g_afLockCarRel     = {};
    g_afLockLastDistM  = lockDistM;

    // Anchor car-surface locks in player-car local space so Live-Action / Online MP shots keep
    // tracking the exact locked headlight, emblem, or wheel while the car moves.
    fb::LinearTransform carXf{};
    if (PhotoModeCamera::TryReadPlayerCarTransform(carXf)) {
        const float rx  = carXf.left.x,    ry = carXf.left.y,    rz = carXf.left.z;
        const float ux  = carXf.up.x,      uy = carXf.up.y,      uz = carXf.up.z;
        const float fx  = carXf.forward.x, fy = carXf.forward.y, fz = carXf.forward.z;
        const float rSq = rx * rx + ry * ry + rz * rz;
        const float uSq = ux * ux + uy * uy + uz * uz;
        const float fSq = fx * fx + fy * fy + fz * fz;
        if (std::isfinite(rSq) && std::isfinite(uSq) && std::isfinite(fSq) &&
            rSq > 0.5f && rSq < 2.0f && uSq > 0.5f && uSq < 2.0f && fSq > 0.5f && fSq < 2.0f &&
            std::isfinite(carXf.trans.x) && std::isfinite(carXf.trans.y) && std::isfinite(carXf.trans.z)) {
            const float dx = worldPt.x - carXf.trans.x;
            const float dy = worldPt.y - carXf.trans.y;
            const float dz = worldPt.z - carXf.trans.z;
            const float lx = (dx * rx + dy * ry + dz * rz) / rSq;
            const float ly = (dx * ux + dy * uy + dz * uz) / uSq;
            const float lz = (dx * fx + dy * fy + dz * fz) / fSq;
            if (std::fabs(lx) <= 1.35f && ly >= -0.25f && ly <= 1.75f && std::fabs(lz) <= 2.75f) {
                g_afLockOnCar  = true;
                g_afLockCarRel = fb::Vec3{lx, ly, lz};
            }
        }
    }
}

void DispatchCaptureRequest(bool isQuickSnapshot, float gameplayFovDeg = 0.0f) noexcept {
    if (IsCaptureCurrentlyBusy()) {
        return;
    }

    const Config cfg = ru::Config::Get();
    const float targetScale = isQuickSnapshot ? 0.0f : ResolveConfiguredCaptureScale();
    float cropAspect = 0.0f;
    if (!isQuickSnapshot && cfg.photoModeCropToGuide) {
        cropAspect = GetGuideCropAspect(g_compositionGuide);
    }

    CaptureRequest req{};
    req.targetScale = targetScale;
    req.cropAspect  = cropAspect;
    req.onComplete  = &OnCaptureFinishedBridge;

    if (!isQuickSnapshot) {
        const CameraTelemetry camTel = g_camera->GetTelemetry();
        const int evIdx              = GetExposureEvIndex(g_effectsState.exposureEv);
        req.exif.fromPhotoMode       = true;
        req.exif.focalLengthMm       = camTel.focalLengthMm;
        req.exif.fStop               = GetFStopValue(g_effectsState.fStopIndex);
        req.exif.exposureEvThirds    = evIdx - kDefaultExposureEvIndex;
        req.exif.focusDistanceMeters = ResolveLiveFocusDistanceMeters(camTel);
    } else {
        float liveFov = gameplayFovDeg;
        if (!std::isfinite(liveFov) || liveFov < 1.0f || liveFov > 150.0f) {
            fb::LinearTransform lastTf{};
            float queriedFov = 0.0f;
            if (ru::interp::GetLastGameplayCameraPose(lastTf, queriedFov) &&
                std::isfinite(queriedFov) && queriedFov >= 1.0f && queriedFov <= 150.0f) {
                liveFov = queriedFov;
            } else {
                liveFov = 0.0f;
            }
        }
        req.exif.fromPhotoMode       = false;
        req.exif.focalLengthMm       = (liveFov >= 1.0f && liveFov <= 150.0f)
                                           ? PhotoModeCamera::VerticalFovDegToFocalLengthMm(liveFov)
                                           : 0.0f;
        req.exif.fStop               = 0.0f;
        req.exif.exposureEvThirds    = 0;
        req.exif.focusDistanceMeters = 0.0f;
    }

    const bool accepted = RequestCapture(req);

    if (!accepted) {
        ru::log::Warn("PhotoMode: Capture request rejected (%s).", isQuickSnapshot ? "QuickSnapshot" : "Shutter");
    }
}

void ArmReleaseLatch() noexcept {
    AcquireSRWLockShared(&g_inputLock);
    const bool hasPad = g_hasPadSnapshot;
    ReleaseSRWLockShared(&g_inputLock);

    g_latchKbClear.store(false, std::memory_order_release);
    g_latchPadClear.store(!hasPad, std::memory_order_release);
    g_releaseLatchUntilMs.store(GetMonotonicTimeMs() + kReleaseLatchMaxMs, std::memory_order_release);
    g_releaseLatchActive.store(true, std::memory_order_release);
}

void TryDisarmReleaseLatch() noexcept {
    if (!g_releaseLatchActive.load(std::memory_order_acquire)) {
        return;
    }
    const ULONGLONG nowMs = GetMonotonicTimeMs();
    if (nowMs >= g_releaseLatchUntilMs.load(std::memory_order_acquire) ||
        (g_latchKbClear.load(std::memory_order_acquire) && g_latchPadClear.load(std::memory_order_acquire))) {
        g_releaseLatchActive.store(false, std::memory_order_release);
    }
}

uint8_t ResolveKeyboardToggleDik(int key) noexcept {
    if (key >= 2 && key <= 0xFE) {
        return static_cast<uint8_t>(key);
    }
    return kDikF2;
}

uint8_t GetConfiguredKeyboardToggleDik() noexcept {
    return ResolveKeyboardToggleDik(ru::Config::Get().photoModeKeyboardKey);
}

bool IsInternalPhotoModeHotkey(uint8_t dik) noexcept {
    switch (dik) {
        case kDikEscape:
        case kDik1:
        case kDik2:
        case kDik3:
        case kDikMinus:
        case kDikEquals:
        case kDikBack:
        case kDikTab:
        case kDikQ:
        case kDikW:
        case kDikE:
        case kDikP:
        case kDikLBracket:
        case kDikRBracket:
        case kDikReturn:
        case kDikLControl:
        case kDikA:
        case kDikS:
        case kDikD:
        case kDikF:
        case kDikLShift:
        case kDikZ:
        case kDikX:
        case kDikC:
        case kDikV:
        case kDikRShift:
        case kDikLAlt:
        case kDikSpace:
        case kDikUp:
        case kDikPrior:
        case kDikLeft:
        case kDikRight:
        case kDikDown:
        case kDikNext:
            return true;
        default:
            return false;
    }
}

float ApplyStickDeadzone(SHORT rawVal, float deadzone = 0.16f) noexcept {
    const float norm = (rawVal >= 0) ? (static_cast<float>(rawVal) / 32767.0f)
                                     : (static_cast<float>(rawVal) / 32768.0f);
    const float mag = std::fabs(norm);
    if (mag <= deadzone) {
        return 0.0f;
    }
    const float scaled = (mag - deadzone) / (1.0f - deadzone);
    return (norm >= 0.0f) ? scaled : -scaled;
}

float ApplyTriggerDeadzone(BYTE rawVal, float deadzone = 0.08f) noexcept {
    const float norm = static_cast<float>(rawVal) / 255.0f;
    if (norm <= deadzone) {
        return 0.0f;
    }
    return (norm - deadzone) / (1.0f - deadzone);
}

inline bool KeyDown(const uint8_t keys[256], uint8_t dik) noexcept {
    return (keys[dik] & 0x80u) != 0u;
}

inline bool KeyPressedEdge(const uint8_t keys[256], const uint8_t prev[256], uint8_t dik) noexcept {
    return KeyDown(keys, dik) && !KeyDown(prev, dik);
}

inline bool PadDown(WORD buttons, WORD mask) noexcept {
    return (buttons & mask) != 0u;
}

inline bool PadPressedEdge(WORD buttons, WORD prev, WORD mask) noexcept {
    return ((buttons & mask) != 0u) && ((prev & mask) == 0u);
}

// ============================================================================
// 3-Tab Interactive Drawer Controller & PhotoModeUiViewModel Builder
// ============================================================================

void  TriggerPhotoModeShutter() noexcept;
bool  IsPauseSupportedInCurrentSession() noexcept;
void  SetSimulationPausedInPhotoMode(bool paused) noexcept;
void  SetSlowMoTimeScale(float scale) noexcept;
float GetSlowMoTimeScale() noexcept;
void  SetPhotoModeUiHidden(bool hidden) noexcept;

void ResetEffectsAndWorldOverrides() noexcept {
    g_effectsState = PhotoModeEffectsState{};
    g_effectsState.tonemapMethod = fb::clamp(static_cast<int>(ru::Config::Get().tonemapper), 0, 2);
    ClearAfLock();
    g_worldState   = PhotoModeWorldState{};
    g_worldState.todHours = g_initialTodHours;
    g_worldState.rain     = g_initialRain;
    g_worldState.snow       = g_initialSnow;
    g_worldState.carWetness = g_initialCarWetness;
    g_compositionGuide      = CompositionGuide::Off;
    SetSlowMoTimeScale(1.0f);
    ShowPhotoModeToast("EFFECTS RESET TO SCENE DEFAULTS", 2.0f);
}

constexpr int kWorldTabLogicalResetAll = 15;

int GetTabRowCount(PhotoModeTab tab) noexcept {
    switch (tab) {
        case PhotoModeTab::Camera:      return 9;  // 9 camera/optical rows
        case PhotoModeTab::Color:       return 11; // 2 LUT filter rows + 9 color grading rows
        case PhotoModeTab::WorldAndCar: {
            int count = 14; // Base rows excluding Sirens (11) and Active Aero (12)
            if (g_isPlayerCop) {
                ++count; // Sirens shown for Cop only
            }
            if (g_playerAeroCaps.hasActiveAero) {
                ++count; // Active Aero shown only when the live car has wired aero channels
            }
            return count;
        }
        default:                        return 0;
    }
}

// Maps visible row index in Tab 3 to logical slot, skipping Sirens (11) for Racer
// and Active Aero (12) for vehicles without any live-wired ClientAnimationComponent channels.
int MapWorldTabLogicalRow(int rowIdx) noexcept {
    int logical = rowIdx;
    if (!g_isPlayerCop && logical >= 11) {
        ++logical; // skip logical slot 11 (Sirens)
    }
    if (!g_playerAeroCaps.hasActiveAero && logical >= 12) {
        ++logical; // skip logical slot 12 (Active Aero)
    }
    return logical;
}

constexpr int   kMaxTodQuarterHour = 95;     // 00:00 (0) .. 23:45 (95)
constexpr float kMaxTodHours       = 23.75f; // 95 * 0.25h (strictly clamped, no wrap)

void FormatTimeOfDay(float hours, char (&buf)[64]) noexcept {
    const float clamped = fb::clamp(hours, 0.0f, 23.999f);
    const int totalMin  = fb::clamp(static_cast<int>(std::lround(clamped * 60.0f)), 0, 23 * 60 + 59);
    const int hh        = totalMin / 60;
    const int mm        = totalMin % 60;
    std::snprintf(buf, sizeof(buf), "%02d:%02d", hh, mm);
}

// Steps an integer option index by dir (-1 / +1), strictly clamped to [minIdx, maxIdx] (no wrap).
bool StepClampedIndex(int& value, int minIdx, int maxIdx, int dir) noexcept {
    if (dir == 0 || minIdx > maxIdx) {
        return false;
    }
    const int curIdx  = fb::clamp(value, minIdx, maxIdx);
    const int nextIdx = fb::clamp(curIdx + dir, minIdx, maxIdx);
    if (nextIdx == curIdx) {
        return false;
    }
    value = nextIdx;
    return true;
}

// Steps a 2-state boolean selector (false = index 0 [Left], true = index 1 [Right]) with strict clamping.
bool StepClampedBool(bool& value, int dir) noexcept {
    if (dir == 0) {
        return false;
    }
    const int curIdx  = value ? 1 : 0;
    const int nextIdx = fb::clamp(curIdx + dir, 0, 1);
    if (nextIdx == curIdx) {
        return false;
    }
    value = (nextIdx != 0);
    return true;
}

// Snaps val onto a clean discrete grid (minV + k * step) and steps by dir (-1 / +1).
bool StepDiscreteFloat(float& val, float minV, float maxV, float step, int dir) noexcept {
    if (dir == 0 || step <= 0.0f) {
        return false;
    }
    const float before = val;
    const float rawSteps = (fb::clamp(val, minV, maxV) - minV) / step;
    const int maxIdx = static_cast<int>(std::lround((maxV - minV) / step));
    const int curIdx = fb::clamp(static_cast<int>(std::lround(rawSteps)), 0, maxIdx);
    const int nextIdx = fb::clamp(curIdx + dir, 0, maxIdx);
    val = fb::clamp(minV + static_cast<float>(nextIdx) * step, minV, maxV);
    return std::fabs(val - before) > 1e-6f;
}

// Photographic focus ring steps:
//   [0.30m, 0.50m] -> 0.05m | (0.50m, 5.0m] -> 0.25m | (5.0m, 15.0m] -> 0.5m
//   (15.0m, 40.0m] -> 1.0m  | (40.0m, 100.0m] -> 5.0m | (100.0m, 500.0m] -> 25.0m
float StepManualFocusDistance(float dist, int dir) noexcept {
    const float d = fb::clamp(dist, 0.30f, 500.0f);
    if (dir == 0) {
        return d;
    }
    constexpr float kEps = 1e-4f;
    if (dir > 0) {
        if (d < 0.50f - kEps) {
            return std::min(0.50f, (std::floor(d / 0.05f + kEps) + 1.0f) * 0.05f);
        }
        if (d < 5.0f - kEps) {
            return std::min(5.0f, (std::floor(d / 0.25f + kEps) + 1.0f) * 0.25f);
        }
        if (d < 15.0f - kEps) {
            return std::min(15.0f, (std::floor(d / 0.5f + kEps) + 1.0f) * 0.5f);
        }
        if (d < 40.0f - kEps) {
            return std::min(40.0f, (std::floor(d / 1.0f + kEps) + 1.0f) * 1.0f);
        }
        if (d < 100.0f - kEps) {
            return std::min(100.0f, (std::floor(d / 5.0f + kEps) + 1.0f) * 5.0f);
        }
        return std::min(500.0f, (std::floor(d / 25.0f + kEps) + 1.0f) * 25.0f);
    }
    if (d <= 0.50f + kEps) {
        return std::max(0.30f, (std::ceil(d / 0.05f - kEps) - 1.0f) * 0.05f);
    }
    if (d <= 5.0f + kEps) {
        return std::max(0.50f, (std::ceil(d / 0.25f - kEps) - 1.0f) * 0.25f);
    }
    if (d <= 15.0f + kEps) {
        return std::max(5.0f, (std::ceil(d / 0.5f - kEps) - 1.0f) * 0.5f);
    }
    if (d <= 40.0f + kEps) {
        return std::max(15.0f, (std::ceil(d / 1.0f - kEps) - 1.0f) * 1.0f);
    }
    if (d <= 100.0f + kEps) {
        return std::max(40.0f, (std::ceil(d / 5.0f - kEps) - 1.0f) * 5.0f);
    }
    return std::max(100.0f, (std::ceil(d / 25.0f - kEps) - 1.0f) * 25.0f);
}

// Steps Time of Day in crisp 15-minute (0.25h) detents strictly clamped to [00:00, 23:45] (96 stops, no wrap).
bool StepTimeOfDayHours(float& hours, int dir) noexcept {
    if (dir == 0) {
        return false;
    }
    const float clamped = fb::clamp(hours, 0.0f, kMaxTodHours);
    const int curSlot   = fb::clamp(static_cast<int>(std::lround(clamped * 4.0f)), 0, kMaxTodQuarterHour);
    const int nextSlot  = fb::clamp(curSlot + dir, 0, kMaxTodQuarterHour);
    if (nextSlot == curSlot) {
        return false;
    }
    hours = static_cast<float>(nextSlot) * 0.25f;
    return true;
}

void HandleDrawerRowInteraction(
    PhotoModeTab tab,
    int rowIdx,
    int discreteDir,      // -1 left tap/repeat, +1 right tap/repeat, 0 none
    bool acceptPressed) noexcept {
    const bool pauseSupported = IsPauseSupportedInCurrentSession();
    const bool isPaused       = g_simPausedInPhotoMode.load(std::memory_order_acquire);

    switch (tab) {
        case PhotoModeTab::Camera: {
            switch (rowIdx) {
                case 0: // Optical Prime Focal Length (14..200mm, strictly clamped 0..10)
                    if (discreteDir != 0) {
                        const int curIdx  = g_camera->GetPrimeIndex();
                        const int nextIdx = fb::clamp(curIdx + discreteDir, 0, PhotoModeCamera::kPrimeCount - 1);
                        if (nextIdx != curIdx) {
                            g_camera->SetPrimeIndex(nextIdx);
                        }
                    }
                    break;
                case 1: { // Dutch Roll (-90..+90 deg, 1 deg steps)
                    float roll = g_camera->GetTargetRollDegrees();
                    if (acceptPressed) {
                        if (std::fabs(roll) > 1e-6f) {
                            g_camera->SetRollDegrees(0.0f);
                        }
                    } else if (StepDiscreteFloat(roll, -90.0f, 90.0f, 1.0f, discreteDir)) {
                        g_camera->SetRollDegrees(roll);
                    }
                    break;
                }
                case 2: // Aperture f-Stop (f/1.4..f/22, always-on physical Bokeh DoF, strictly clamped 0..8)
                    (void)StepClampedIndex(g_effectsState.fStopIndex, 0, kFStopCount - 1, discreteDir);
                    break;
                case 3: { // Focus Mode (0 = Auto, 1 = Car, 2 = Manual, strictly clamped)
                    const float prevFocusDist = ResolveLiveFocusDistanceMeters(g_camera->GetTelemetry());
                    int modeIdx = static_cast<int>(g_effectsState.focusMode);
                    if (StepClampedIndex(modeIdx, 0, static_cast<int>(PhotoModeFocusMode::Count) - 1, discreteDir)) {
                        g_effectsState.focusMode = static_cast<PhotoModeFocusMode>(modeIdx);
                        if (g_effectsState.focusMode != PhotoModeFocusMode::Auto) {
                            ClearAfLock();
                        }
                        if (g_effectsState.focusMode == PhotoModeFocusMode::Manual) {
                            g_effectsState.manualFocusDist = fb::clamp(prevFocusDist, 0.30f, 500.0f);
                        }
                    }
                    break;
                }
                case 4: // Manual Focus Distance (0.30m..500m, photographic focus ring steps)
                    if (g_effectsState.focusMode == PhotoModeFocusMode::Manual && discreteDir != 0) {
                        const float nextDist = StepManualFocusDistance(g_effectsState.manualFocusDist, discreteDir);
                        if (std::fabs(nextDist - g_effectsState.manualFocusDist) > 1e-6f) {
                            g_effectsState.manualFocusDist = nextDist;
                        }
                    }
                    break;
                case 5: // Vignette (5% detents, 0..100%)
                    (void)StepDiscreteFloat(g_effectsState.vignette, 0.0f, 1.0f, 0.05f, discreteDir);
                    break;
                case 6: // Film Grain (5% detents, 0..100%)
                    (void)StepDiscreteFloat(g_effectsState.filmGrain, 0.0f, 1.0f, 0.05f, discreteDir);
                    break;
                case 7: // Chromatic Aberration (5% detents, 0..100%)
                    (void)StepDiscreteFloat(g_effectsState.chromaticAberration, 0.0f, 1.0f, 0.05f, discreteDir);
                    break;
                case 8: // Lens Flare (0 = Off, 1 = On, strictly clamped)
                    (void)StepClampedBool(g_effectsState.lensFlare, discreteDir);
                    break;
                default:
                    break;
            }
            break;
        }

        case PhotoModeTab::Color: {
            switch (rowIdx) {
                case 0: // Color Filter / LUT (strictly clamped 0..20)
                    (void)StepClampedIndex(g_effectsState.lutIndex, 0, kTotalLutSlotCount - 1, discreteDir);
                    break;
                case 1: // Filter Strength (5% detents, 0..100%)
                    if (g_effectsState.lutIndex > 0) {
                        (void)StepDiscreteFloat(g_effectsState.lutStrength, 0.0f, 1.0f, 0.05f, discreteDir);
                    }
                    break;
                case 2: // Exposure (19 discrete 1/3 EV stops, -3.0..+3.0 EV)
                    if (acceptPressed) {
                        g_effectsState.exposureEv = 0.0f;
                    } else if (discreteDir != 0) {
                        const int curIdx  = GetExposureEvIndex(g_effectsState.exposureEv);
                        const int nextIdx = fb::clamp(curIdx + discreteDir, 0, kExposureEvStepCount - 1);
                        if (nextIdx != curIdx) {
                            g_effectsState.exposureEv = GetExposureEvFromIndex(nextIdx);
                        }
                    }
                    break;
                case 3: // Tonemapper (0 = Default, 1 = AgX, 2 = GT7, 3 = Linear)
                    if (discreteDir != 0) {
                        const int curSlot  = fb::clamp(g_effectsState.tonemapMethod, 0, kPhotoModeTonemapCount - 1);
                        const int nextSlot = fb::clamp(curSlot + discreteDir, 0, kPhotoModeTonemapCount - 1);
                        if (nextSlot != curSlot) {
                            g_effectsState.tonemapMethod = nextSlot;
                        }
                    }
                    break;
                case 4: // Bloom (5% detents, 0..200%)
                    if (acceptPressed) g_effectsState.bloom = 1.0f;
                    else (void)StepDiscreteFloat(g_effectsState.bloom, 0.0f, 2.0f, 0.05f, discreteDir);
                    break;
                case 5: // Saturation (5% detents, 0..200%)
                    if (acceptPressed) g_effectsState.saturation = 1.0f;
                    else (void)StepDiscreteFloat(g_effectsState.saturation, 0.0f, 2.0f, 0.05f, discreteDir);
                    break;
                case 6: // Contrast (5% detents, 50..150%)
                    if (acceptPressed) g_effectsState.contrast = 1.0f;
                    else (void)StepDiscreteFloat(g_effectsState.contrast, 0.5f, 1.5f, 0.05f, discreteDir);
                    break;
                case 7: // Red Tint (5% detents, 50..150%)
                    if (acceptPressed) g_effectsState.redTint = 1.0f;
                    else (void)StepDiscreteFloat(g_effectsState.redTint, 0.5f, 1.5f, 0.05f, discreteDir);
                    break;
                case 8: // Green Tint (5% detents, 50..150%)
                    if (acceptPressed) g_effectsState.greenTint = 1.0f;
                    else (void)StepDiscreteFloat(g_effectsState.greenTint, 0.5f, 1.5f, 0.05f, discreteDir);
                    break;
                case 9: // Blue Tint (5% detents, 50..150%)
                    if (acceptPressed) g_effectsState.blueTint = 1.0f;
                    else (void)StepDiscreteFloat(g_effectsState.blueTint, 0.5f, 1.5f, 0.05f, discreteDir);
                    break;
                case 10: // Hue (5 deg detents, strictly clamped -180..+180 deg)
                    if (acceptPressed) g_effectsState.hue = 0.0f;
                    else (void)StepDiscreteFloat(g_effectsState.hue, -180.0f, 180.0f, 5.0f, discreteDir);
                    break;
                default:
                    break;
            }
            break;
        }

        case PhotoModeTab::WorldAndCar: {
            const int logical = MapWorldTabLogicalRow(rowIdx);
            switch (logical) {
                case 0: // Camera Mode (0 = Orbit, 1 = Free-Fly, strictly clamped)
                    if (discreteDir != 0) {
                        const int curIdx  = (g_camera->GetMode() == CameraMode::FreeFly) ? 1 : 0;
                        const int nextIdx = fb::clamp(curIdx + discreteDir, 0, 1);
                        if (nextIdx != curIdx) {
                            g_camera->SetMode(nextIdx == 1 ? CameraMode::FreeFly : CameraMode::Orbit);
                        }
                    }
                    break;
                case 1: // World Pause (0 = Live, 1 = Paused, strictly clamped); disabled in online MP
                    if (!pauseSupported) {
                        break;
                    }
                    if (discreteDir != 0) {
                        const int curIdx  = isPaused ? 1 : 0;
                        const int nextIdx = fb::clamp(curIdx + discreteDir, 0, 1);
                        if (nextIdx != curIdx) {
                            SetSimulationPausedInPhotoMode(nextIdx == 1);
                        }
                    }
                    break;
                case 2: { // Game Speed / Slow-Mo (0.05..1.00, 0.05 steps); disabled in online MP or while paused
                    if (!pauseSupported || isPaused) {
                        break;
                    }
                    float ts = GetSlowMoTimeScale();
                    if (acceptPressed) {
                        if (std::fabs(ts - 1.0f) > 1e-6f) {
                            SetSlowMoTimeScale(1.0f);
                        }
                    } else if (StepDiscreteFloat(ts, 0.05f, 1.0f, 0.05f, discreteDir)) {
                        SetSlowMoTimeScale(ts);
                    }
                    break;
                }
                case 3: // Time of Day (00:00..23:45 strictly clamped in 15-min steps)
                    if (StepTimeOfDayHours(g_worldState.todHours, discreteDir)) {
                        g_worldState.overrideTod = true;
                    }
                    break;
                case 4: // Rain (5% detents, 0..100%)
                    if (StepDiscreteFloat(g_worldState.rain, 0.0f, 1.0f, 0.05f, discreteDir)) {
                        g_worldState.overrideWeather = true;
                    }
                    break;
                case 5: // Snow (5% detents, 0..100%)
                    if (StepDiscreteFloat(g_worldState.snow, 0.0f, 1.0f, 0.05f, discreteDir)) {
                        g_worldState.overrideWeather = true;
                    }
                    break;
                case 6: // Car Wetness (5% detents, 0..100%)
                    if (StepDiscreteFloat(g_worldState.carWetness, 0.0f, 1.0f, 0.05f, discreteDir)) {
                        g_worldState.overrideWeather = true;
                    }
                    break;
                case 7: // Driver Visibility (0 = Hidden, 1 = Visible, strictly clamped)
                    (void)StepClampedBool(g_worldState.showDriver, discreteDir);
                    break;
                case 8: // Headlights (0 = Auto, 1 = On, 2 = Off, strictly clamped)
                    (void)StepClampedIndex(g_worldState.headlightsMode, 0, 2, discreteDir);
                    break;
                case 9: // Brake Lights (0 = Auto, 1 = On, 2 = Off, strictly clamped)
                    (void)StepClampedIndex(g_worldState.brakeLightsMode, 0, 2, discreteDir);
                    break;
                case 10: // Hazards (0 = Auto, 1 = On, 2 = Off, strictly clamped)
                    (void)StepClampedIndex(g_worldState.hazardsMode, 0, 2, discreteDir);
                    break;
                case 11: // Sirens (Cop only; 0 = Auto, 1 = On, 2 = Off, strictly clamped)
                    if (g_isPlayerCop) {
                        (void)StepClampedIndex(g_worldState.sirensMode, 0, 2, discreteDir);
                    }
                    break;
                case 12: // Active Aero (0 = Auto, 1 = Retracted, 2 = Deployed, [3 = Airbrake Full if live-wired])
                    if (g_playerAeroCaps.hasActiveAero) {
                        const int maxAeroIdx = g_playerAeroCaps.hasAirbrake ? 3 : 2;
                        (void)StepClampedIndex(g_worldState.aeroMode, 0, maxAeroIdx, discreteDir);
                    }
                    break;
                case 13: // Composition Guide (0..4, strictly clamped)
                    if (discreteDir != 0) {
                        const int maxIdx  = static_cast<int>(CompositionGuide::Count) - 1;
                        const int curIdx  = fb::clamp(static_cast<int>(g_compositionGuide), 0, maxIdx);
                        const int nextIdx = fb::clamp(curIdx + discreteDir, 0, maxIdx);
                        if (nextIdx != curIdx) {
                            g_compositionGuide = static_cast<CompositionGuide>(nextIdx);
                        }
                    }
                    break;
                case 14: // Capture Resolution (0 = Render Scale, 1 = 150%, 2 = 200%, strictly clamped)
                    if (discreteDir != 0) {
                        Config cfg        = ru::Config::Get();
                        const int curIdx  = fb::clamp(cfg.photoModeCaptureScale, 0, 2);
                        const int nextIdx = fb::clamp(curIdx + discreteDir, 0, 2);
                        if (nextIdx != curIdx) {
                            cfg.photoModeCaptureScale = nextIdx;
                            ru::Config::Update(cfg);
                            (void)ru::Config::Save();
                        }
                    }
                    break;
                case kWorldTabLogicalResetAll: // Reset All Effects
                    if (acceptPressed) {
                        ResetEffectsAndWorldOverrides();
                    }
                    break;
                default:
                    break;
            }
            break;
        }
        default:
            break;
    }
}

void BuildPhotoModeUiViewModel(
    const CameraTelemetry& cam,
    bool captureBusy,
    PhotoModeUiViewModel& vm) noexcept {
    vm = PhotoModeUiViewModel{};
    const Config cfg          = ru::Config::Get();
    const bool pauseSupported = IsPauseSupportedInCurrentSession();
    const bool isPaused       = g_simPausedInPhotoMode.load(std::memory_order_acquire);

    vm.active               = true;
    vm.hideUi               = g_uiHiddenByUser.load(std::memory_order_acquire);
    vm.hideAllForCapture    = captureBusy;
    vm.showEffectsDrawer    = g_showEffectsDrawer;
    vm.usingController      = g_usingGamepad.load(std::memory_order_acquire);
    vm.isWorldPaused        = isPaused;
    vm.isLiveOnlineSession  = !pauseSupported;
    vm.isFreeFlyMode        = (cam.mode == CameraMode::FreeFly);
    vm.guide                = g_compositionGuide;

    const int evIdx        = GetExposureEvIndex(g_effectsState.exposureEv);
    vm.activePrimeIndex    = cam.primeIndex;
    vm.focalLengthMm       = cam.focalLengthMm;
    vm.rollDegrees         = cam.rollDegrees;
    vm.dofEnabled          = !IsPhotoModeDofDisabled(g_effectsState);
    vm.fStop               = GetFStopValue(g_effectsState.fStopIndex);
    vm.focusMode           = g_effectsState.focusMode;
    vm.afLocked            = (g_effectsState.focusMode == PhotoModeFocusMode::Auto) && g_afLockActive;
    vm.focusDistanceMeters = ResolveLiveFocusDistanceMeters(cam);
    vm.exposureEv          = GetExposureEvFromIndex(evIdx);

    vm.activeTab = g_activeTab;
    const int tabIdx = fb::clamp(static_cast<int>(g_activeTab), 0, static_cast<int>(PhotoModeTab::Count) - 1);
    const int total  = GetTabRowCount(g_activeTab);
    vm.totalRowCount = std::min(total, PhotoModeUiViewModel::kMaxRowsPerTab);
    g_selectedRowByTab[tabIdx] = (vm.totalRowCount > 0)
                                     ? fb::clamp(g_selectedRowByTab[tabIdx], 0, vm.totalRowCount - 1)
                                     : 0;
    vm.selectedRowIndex = g_selectedRowByTab[tabIdx];

    int r = 0;
    auto pushSelector = [&](const char* label, const char* value, bool enabled = true, bool canPrev = true, bool canNext = true) {
        if (r >= PhotoModeUiViewModel::kMaxRowsPerTab) return;
        PhotoModeUiRow& row = vm.rows[r++];
        row.label    = label;
        row.kind     = UiRowKind::Selector;
        row.enabled  = enabled;
        row.disabled = !enabled;
        row.canPrev  = canPrev && enabled;
        row.canNext  = canNext && enabled;
        std::snprintf(row.valueText, sizeof(row.valueText), "%s", value ? value : "");
    };
    auto pushSlider = [&](const char* label, float norm, const char* value, bool bipolar = false, bool enabled = true) {
        if (r >= PhotoModeUiViewModel::kMaxRowsPerTab) return;
        PhotoModeUiRow& row = vm.rows[r++];
        row.label           = label;
        row.kind            = bipolar ? UiRowKind::BipolarSlider : UiRowKind::Slider;
        row.normalizedValue = bipolar ? fb::clamp(norm, -1.0f, 1.0f) : fb::clamp(norm, 0.0f, 1.0f);
        const float minV    = bipolar ? -0.999f : 0.001f;
        row.enabled         = enabled;
        row.disabled        = !enabled;
        row.canPrev         = enabled && (row.normalizedValue > minV);
        row.canNext         = enabled && (row.normalizedValue < 0.999f);
        std::snprintf(row.valueText, sizeof(row.valueText), "%s", value ? value : "");
    };
    auto pushAction = [&](const char* label, const char* badge, bool enabled = true) {
        if (r >= PhotoModeUiViewModel::kMaxRowsPerTab) return;
        PhotoModeUiRow& row = vm.rows[r++];
        row.label    = label;
        row.kind     = UiRowKind::Action;
        row.enabled  = enabled;
        row.disabled = !enabled;
        row.canPrev  = false;
        row.canNext  = false;
        std::snprintf(row.valueText, sizeof(row.valueText), "%s", badge ? badge : "[ENTER]");
    };

    char val[64]{};

    switch (g_activeTab) {
        case PhotoModeTab::Camera: {
            const int primeIdx = fb::clamp(cam.primeIndex, 0, PhotoModeCamera::kPrimeCount - 1);
            std::snprintf(val, sizeof(val), "%.0fmm", cam.focalLengthMm);
            pushSelector("ID_RU_PHOTO_MODE_FOCAL_LENGTH", val, true, primeIdx > 0, primeIdx < PhotoModeCamera::kPrimeCount - 1);

            std::snprintf(val, sizeof(val), "%+.0f deg", cam.rollDegrees);
            pushSlider("ID_RU_PHOTO_MODE_ROLL", cam.rollDegrees / 90.0f, val, true);

            const int fStopIdx = fb::clamp(g_effectsState.fStopIndex, 0, kFStopCount - 1);
            pushSelector("ID_RU_PHOTO_MODE_APERTURE", GetFStopLabel(fStopIdx), true,
                         fStopIdx > 0, fStopIdx < kFStopCount - 1);
            const int focusModeIdx = fb::clamp(
                static_cast<int>(g_effectsState.focusMode), 0, static_cast<int>(PhotoModeFocusMode::Count) - 1);
            const char* focusModeVal = vm.afLocked ? "Auto (Lock)" : GetFocusModeLabel(g_effectsState.focusMode);
            pushSelector("ID_RU_PHOTO_MODE_FOCUS_MODE", focusModeVal, true,
                         focusModeIdx > 0, focusModeIdx < static_cast<int>(PhotoModeFocusMode::Count) - 1);

            const bool  isManualFocus = (g_effectsState.focusMode == PhotoModeFocusMode::Manual);
            const float focusDist     = vm.focusDistanceMeters;
            const float logNorm = (std::log(fb::clamp(focusDist, 0.30f, 500.0f)) - std::log(0.30f)) /
                                  (std::log(500.0f) - std::log(0.30f));
            if (isManualFocus && !vm.dofEnabled) {
                std::snprintf(val, sizeof(val), "500m (Off)");
            } else if (focusDist < 5.0f - 1e-4f) {
                std::snprintf(val, sizeof(val), "%.2fm", focusDist);
            } else if (focusDist < 15.0f - 1e-4f) {
                std::snprintf(val, sizeof(val), "%.1fm", focusDist);
            } else {
                std::snprintf(val, sizeof(val), "%.0fm", focusDist);
            }
            pushSlider("ID_RU_PHOTO_MODE_FOCUS_DIST", logNorm, val, false, isManualFocus);

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_effectsState.vignette * 100.0f)));
            pushSlider("ID_RU_PHOTO_MODE_VIGNETTE", g_effectsState.vignette, val);

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_effectsState.filmGrain * 100.0f)));
            pushSlider("ID_RU_PHOTO_MODE_FILM_GRAIN", g_effectsState.filmGrain, val);

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_effectsState.chromaticAberration * 100.0f)));
            pushSlider("ID_RU_PHOTO_MODE_CHROMATIC_AB", g_effectsState.chromaticAberration, val);

            pushSelector("ID_RU_PHOTO_MODE_LENS_FLARE", g_effectsState.lensFlare ? "On" : "Off", true,
                         g_effectsState.lensFlare, !g_effectsState.lensFlare);
            break;
        }

        case PhotoModeTab::Color: {
            const int lutIdx = fb::clamp(g_effectsState.lutIndex, 0, kTotalLutSlotCount - 1);
            pushSelector("ID_RU_PHOTO_MODE_LUT", GetLutDisplayName(lutIdx), true,
                         lutIdx > 0, lutIdx < kTotalLutSlotCount - 1);
            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_effectsState.lutStrength * 100.0f)));
            pushSlider("ID_RU_PHOTO_MODE_LUT_STRENGTH", g_effectsState.lutStrength, val, false, lutIdx > 0);

            const float evNorm = static_cast<float>(evIdx - kDefaultExposureEvIndex) /
                                 static_cast<float>(kDefaultExposureEvIndex);
            pushSlider("ID_RU_PHOTO_MODE_EXPOSURE", evNorm, GetExposureEvLabel(evIdx), true);

            const int tonemapSlot = fb::clamp(g_effectsState.tonemapMethod, 0, kPhotoModeTonemapCount - 1);
            pushSelector("ID_RU_PHOTO_MODE_TONEMAPPER", GetTonemapMethodLabel(tonemapSlot), true,
                         tonemapSlot > 0, tonemapSlot < (kPhotoModeTonemapCount - 1));

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_effectsState.bloom * 100.0f)));
            pushSlider("ID_RU_PHOTO_MODE_BLOOM", g_effectsState.bloom * 0.5f, val);

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_effectsState.saturation * 100.0f)));
            pushSlider("ID_RU_PHOTO_MODE_SATURATION", g_effectsState.saturation * 0.5f, val);

            std::snprintf(val, sizeof(val), "%+.0f%%", (g_effectsState.contrast - 1.0f) * 100.0f);
            pushSlider("ID_RU_PHOTO_MODE_CONTRAST", (g_effectsState.contrast - 1.0f) * 2.0f, val, true);

            std::snprintf(val, sizeof(val), "%+.0f%%", (g_effectsState.redTint - 1.0f) * 100.0f);
            pushSlider("ID_RU_PHOTO_MODE_TINT_R", (g_effectsState.redTint - 1.0f) * 2.0f, val, true);

            std::snprintf(val, sizeof(val), "%+.0f%%", (g_effectsState.greenTint - 1.0f) * 100.0f);
            pushSlider("ID_RU_PHOTO_MODE_TINT_G", (g_effectsState.greenTint - 1.0f) * 2.0f, val, true);

            std::snprintf(val, sizeof(val), "%+.0f%%", (g_effectsState.blueTint - 1.0f) * 100.0f);
            pushSlider("ID_RU_PHOTO_MODE_TINT_B", (g_effectsState.blueTint - 1.0f) * 2.0f, val, true);

            std::snprintf(val, sizeof(val), "%+.0f deg", g_effectsState.hue);
            pushSlider("ID_RU_PHOTO_MODE_HUE", g_effectsState.hue / 180.0f, val, true);
            break;
        }

        case PhotoModeTab::WorldAndCar: {
            const bool isFreeFly = (cam.mode == CameraMode::FreeFly);
            pushSelector("ID_RU_PHOTO_MODE_CAMERA_MODE", isFreeFly ? "Free-Fly" : "Orbit", true,
                         isFreeFly, !isFreeFly);
            pushSelector("ID_RU_PHOTO_MODE_WORLD_PAUSE",
                         pauseSupported ? (isPaused ? "Paused" : "Live") : "Live (Online)",
                         pauseSupported,
                         isPaused,
                         !isPaused);

            const float ts = GetSlowMoTimeScale();
            if (pauseSupported) {
                std::snprintf(val, sizeof(val), "%.2fx", ts);
                pushSlider("ID_RU_PHOTO_MODE_TIME_SCALE", (ts - 0.05f) / 0.95f, val, false, !isPaused);
            } else {
                pushSlider("ID_RU_PHOTO_MODE_TIME_SCALE", 1.0f, "Unavailable", false, false);
            }

            FormatTimeOfDay(g_worldState.todHours, val);
            pushSlider("ID_RU_PHOTO_MODE_TOD", fb::clamp(g_worldState.todHours, 0.0f, kMaxTodHours) / kMaxTodHours, val);

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_worldState.rain * 100.0f)));
            pushSlider("Rain", g_worldState.rain, val);

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_worldState.snow * 100.0f)));
            pushSlider("Snow", g_worldState.snow, val);

            std::snprintf(val, sizeof(val), "%d%%", static_cast<int>(std::lround(g_worldState.carWetness * 100.0f)));
            pushSlider("Car Wetness", g_worldState.carWetness, val);

            pushSelector("ID_RU_PHOTO_MODE_DRIVER", g_worldState.showDriver ? "Visible" : "Hidden", true,
                         g_worldState.showDriver, !g_worldState.showDriver);

            const int headlightsIdx = fb::clamp(g_worldState.headlightsMode, 0, 2);
            pushSelector("Headlights", GetLightModeLabel(headlightsIdx), true, headlightsIdx > 0, headlightsIdx < 2);

            const int brakeLightsIdx = fb::clamp(g_worldState.brakeLightsMode, 0, 2);
            pushSelector("Brake Lights", GetLightModeLabel(brakeLightsIdx), true, brakeLightsIdx > 0, brakeLightsIdx < 2);

            const int hazardsIdx = fb::clamp(g_worldState.hazardsMode, 0, 2);
            pushSelector("Hazard Lights", GetLightModeLabel(hazardsIdx), true, hazardsIdx > 0, hazardsIdx < 2);

            if (g_isPlayerCop) {
                const int sirensIdx = fb::clamp(g_worldState.sirensMode, 0, 2);
                pushSelector("Sirens", GetLightModeLabel(sirensIdx), true, sirensIdx > 0, sirensIdx < 2);
            }

            if (g_playerAeroCaps.hasActiveAero) {
                const int maxAeroIdx = g_playerAeroCaps.hasAirbrake ? 3 : 2;
                const int aeroIdx    = fb::clamp(g_worldState.aeroMode, 0, maxAeroIdx);
                pushSelector("ID_RU_PHOTO_MODE_AERO", GetAeroModeLabel(aeroIdx), true,
                             aeroIdx > 0, aeroIdx < maxAeroIdx);
            }

            const int maxGuideIdx = static_cast<int>(CompositionGuide::Count) - 1;
            const int guideIdx    = fb::clamp(static_cast<int>(g_compositionGuide), 0, maxGuideIdx);
            pushSelector("ID_RU_PHOTO_MODE_GUIDE", GetGuideLabel(g_compositionGuide), true,
                         guideIdx > 0, guideIdx < maxGuideIdx);

            const int capScaleIdx = fb::clamp(cfg.photoModeCaptureScale, 0, 2);
            pushSelector("ID_RU_PHOTO_MODE_CAPTURE_RES", GetCaptureScaleLabel(capScaleIdx), true,
                         capScaleIdx > 0, capScaleIdx < 2);

            pushAction("ID_RU_PHOTO_MODE_RESET_ALL", vm.usingController ? "Press A" : "Press Enter");
            break;
        }
        default:
            break;
    }

    vm.totalRowCount = r;
}

// ============================================================================
// State Machine Transitions (Enter / Exit)
// ============================================================================

// Caller MUST hold g_lifecycleLock exclusively.
void EnterPhotoModeLocked(
    const fb::LinearTransform& initialTransform,
    float initialFovDeg) noexcept {
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }
    if (g_state.load(std::memory_order_acquire) == static_cast<uint8_t>(State::Active)) {
        return;
    }
    if (!CanEnterPhotoMode()) {
        return;
    }

    // 1. Initialize camera from current gameplay pose
    g_camera->BeginSession(initialTransform, initialFovDeg);

    // 2. Engage Solo SP simulation pause by default when eligible (Live-Action fallback in Online MP)
    const bool pauseEligible = ru::gameplay::IsPhotoModePauseEligible();
    g_pauseSupportedInSession.store(pauseEligible, std::memory_order_release);
    g_slowMoScale.store(1.0f, std::memory_order_release);
    ru::gameplay::SetPhotoModeTimeScale(1.0f);
    if (pauseEligible) {
        ru::gameplay::SetPhotoModePauseRequested(true);
        g_simPausedInPhotoMode.store(true, std::memory_order_release);
    } else {
        ru::gameplay::SetPhotoModePauseRequested(false);
        g_simPausedInPhotoMode.store(false, std::memory_order_release);
    }

    // 3. Initialize Tab 1-3 states from live scene (ToD, Weather, Cop/Racer faction)
    g_effectsState        = PhotoModeEffectsState{};
    g_effectsState.tonemapMethod = fb::clamp(static_cast<int>(ru::Config::Get().tonemapper), 0, 2);
    ClearAfLock();
    g_worldState          = PhotoModeWorldState{};
    g_initialTodHours     = 12.0f;
    g_initialRain         = 0.0f;
    g_initialSnow         = 0.0f;
    g_initialCarWetness   = 0.0f;
    (void)TryReadCurrentTimeOfDayHours(g_initialTodHours);
    (void)TryReadCurrentWeather(g_initialRain, g_initialSnow, g_initialCarWetness);
    g_worldState.todHours   = g_initialTodHours;
    g_worldState.rain       = g_initialRain;
    g_worldState.snow       = g_initialSnow;
    g_worldState.carWetness = g_initialCarWetness;
    g_isPlayerCop         = IsPlayerVehicleCop() || IsCurrentHudCopFaction();
    g_playerAeroCaps      = QueryPlayerVehicleAeroCapabilities();

    g_showEffectsDrawer   = true;
    g_activeTab           = PhotoModeTab::Camera;
    for (int& idx : g_selectedRowByTab) {
        idx = 0;
    }

    // 4. Reset per-session input/UI flags & clear any held trigger state
    g_uiHiddenByUser.store(false, std::memory_order_release);
    g_releaseLatchActive.store(false, std::memory_order_release);
    g_padActiveTriggerDown    = false;
    g_padActiveTriggerHandled = false;
    ResetAllRepeatTimers();

    // Snapshot currently held keys/buttons so holding the toggle key/L3 to enter doesn't immediately re-trigger exit.
    uint8_t curKeys[256]{};
    (void)ru::display::GetRawKeyboardState(curKeys);
    std::memcpy(g_prevKeys, curKeys, sizeof(g_prevKeys));
    g_entryWaitF2Release = KeyDown(curKeys, GetConfiguredKeyboardToggleDik());

    AcquireSRWLockExclusive(&g_inputLock);
    g_kbF2Down                = false;
    g_kbF2FiredHold           = false;
    g_kbF2DownHint.store(false, std::memory_order_release);
    g_padTrigDown             = false;
    g_padTrigFiredHold        = false;
    g_padTrigDownHint.store(false, std::memory_order_release);
    g_prevPadButtons          = g_hasPadSnapshot ? g_latestPad.wButtons : 0u;
    g_entryWaitPadTrigRelease = g_hasPadSnapshot && ((g_latestPad.wButtons & kXInputLeftThumb) != 0u);
    ReleaseSRWLockExclusive(&g_inputLock);

    // 5. Enable raw mouse capture & suppression
    ru::display::SetMouseInputSuppressed(true);

    // 6. Publish Active state
    g_state.store(static_cast<uint8_t>(State::Active), std::memory_order_release);
    ru::state::SetPhotoModeActive(true);

    // 7. Lazily load all 20 shipped Redview County LUTs and snapshot Effects/World state
    (void)EnsureShippedLutsLoaded();
    OnPhotoModeEnterEffects();
    OnPhotoModeEnterWorld();

    // Push initial UI ViewModel immediately on entry while lifecycle lock stays held
    const CameraTelemetry camTel = g_camera->GetTelemetry();
    PhotoModeUiViewModel initVm{};
    BuildPhotoModeUiViewModel(camTel, false, initVm);
    SyncPhotoModeUI(initVm);

    if (!pauseEligible) {
        ShowPhotoModeToast("LIVE SESSION - PAUSE DISABLED", 3.0f);
    }

    ru::log::Info(
        "PhotoMode: Entered (soloPauseEligible=%d, cop=%d, aero=%d, airbrake=%d, initialFov=%.1f, prime=%.0fmm, tod=%.2fh).",
        pauseEligible ? 1 : 0,
        g_isPlayerCop ? 1 : 0,
        g_playerAeroCaps.hasActiveAero ? 1 : 0,
        g_playerAeroCaps.hasAirbrake ? 1 : 0,
        initialFovDeg,
        g_camera->GetFocalLengthMm(),
        g_initialTodHours);
}

// Caller MUST hold g_lifecycleLock exclusively.
void ExitPhotoModeLocked(const char* reason) noexcept {
    if (g_state.load(std::memory_order_acquire) != static_cast<uint8_t>(State::Active)) {
        return;
    }

    // 1. Transition Inactive & arm ReleaseLatch immediately so exit keys/buttons never bleed into gameplay
    g_state.store(static_cast<uint8_t>(State::Inactive), std::memory_order_release);
    ru::state::SetPhotoModeActive(false);
    g_uiHiddenByUser.store(false, std::memory_order_release);
    g_padActiveTriggerDown    = false;
    g_padActiveTriggerHandled = false;
    ClearAfLock();
    ResetAllRepeatTimers();

    AcquireSRWLockExclusive(&g_inputLock);
    g_kbF2Down         = false;
    g_kbF2FiredHold    = false;
    g_kbF2DownHint.store(false, std::memory_order_release);
    g_padTrigDown      = false;
    g_padTrigFiredHold = false;
    g_padTrigDownHint.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_inputLock);

    ArmReleaseLatch();

    // 2. Cancel any in-flight multi-frame shutter capture cleanly before restoring world/UI
    CancelCapture();

    // 3. Release mouse capture & mark CinebotCamera discontinuity + restore RenderView near plane
    ru::display::SetMouseInputSuppressed(false);
    ru::interp::NotifyPhotoModeCameraExit();

    // 4. Release simulation pause & restore Slow-Mo time scale cleanly
    g_simPausedInPhotoMode.store(false, std::memory_order_release);
    g_slowMoScale.store(1.0f, std::memory_order_release);
    ru::gameplay::SetPhotoModeTimeScale(1.0f);
    ru::gameplay::SetPhotoModePauseRequested(false);

    // 5. Restore UI, World, and Effects bit-identically in reverse order under g_lifecycleLock
    PhotoModeUiViewModel inactiveVm{};
    inactiveVm.active = false;
    const bool allowExitAudio =
        (reason != nullptr) &&
        (std::strcmp(reason, "user") == 0 || std::strcmp(reason, "requested") == 0);
    SyncPhotoModeUI(inactiveVm, allowExitAudio);

    OnPhotoModeExitWorld();
    OnPhotoModeExitEffects();

    ru::log::Info("PhotoMode: Exited (%s).", reason ? reason : "user");
}

void ExitPhotoModeInternal(const char* reason) noexcept {
    ScopedSrwExclusive lifecycle(&g_lifecycleLock);
    ExitPhotoModeLocked(reason);
}

// ============================================================================
// Low-Level Input Interception Hooks (XInput IAT, InputCache::getLevel, DI8 KB)
// ============================================================================

DWORD WINAPI Hooked_XInputGetState(DWORD dwUserIndex, RawXInputState* pState) {
    ScopedActiveHookCall callGuard;
    const FnXInputGetState orig = g_origXInputGetState.load(std::memory_order_acquire);
    if (!orig) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    const DWORD res = orig(dwUserIndex, pState);
    if (res != ERROR_SUCCESS || pState == nullptr) {
        if (!g_hasPadSnapshotAtomic.load(std::memory_order_acquire) ||
            dwUserIndex != g_activePadSlotAtomic.load(std::memory_order_relaxed)) {
            return res;
        }
        bool clearedActivePad = false;
        AcquireSRWLockExclusive(&g_inputLock);
        if (g_hasPadSnapshot && dwUserIndex == g_activePadSlot) {
            g_hasPadSnapshot   = false;
            g_latestPad        = {};
            g_padTrigDown      = false;
            g_padTrigFiredHold = false;
            g_hasPadSnapshotAtomic.store(false, std::memory_order_release);
            g_lastPadButtonsAtomic.store(0u, std::memory_order_relaxed);
            g_padTrigDownHint.store(false, std::memory_order_release);
            clearedActivePad   = true;
        }
        ReleaseSRWLockExclusive(&g_inputLock);
        if (clearedActivePad) {
            if (g_releaseLatchActive.load(std::memory_order_acquire)) {
                g_latchPadClear.store(true, std::memory_order_release);
                TryDisarmReleaseLatch();
            }
        }
        return res;
    }

    const RawXInputGamepad raw = pState->Gamepad;
    const bool active          = IsPhotoModeActive();
    const bool releaseLatch    = g_releaseLatchActive.load(std::memory_order_acquire);

    // Fast path during inactive driving: avoid acquiring g_inputLock when the active pad slot
    // is already established and its button bitmask has not changed.
    bool isPrimaryPad = false;
    const bool hasSnap     = g_hasPadSnapshotAtomic.load(std::memory_order_acquire);
    const DWORD activeSlot = g_activePadSlotAtomic.load(std::memory_order_relaxed);
    const bool needSnapshotSync =
        active ||
        g_pendingEnter.load(std::memory_order_acquire) ||
        !hasSnap ||
        (dwUserIndex == 0u && activeSlot != 0u) ||
        (dwUserIndex == activeSlot && raw.wButtons != g_lastPadButtonsAtomic.load(std::memory_order_relaxed));

    if (needSnapshotSync) {
        AcquireSRWLockExclusive(&g_inputLock);
        if (!g_hasPadSnapshot || dwUserIndex == g_activePadSlot || dwUserIndex == 0u) {
            g_activePadSlot  = dwUserIndex;
            g_hasPadSnapshot = true;
            g_latestPad      = raw;
            g_activePadSlotAtomic.store(dwUserIndex, std::memory_order_relaxed);
            g_lastPadButtonsAtomic.store(raw.wButtons, std::memory_order_relaxed);
            g_hasPadSnapshotAtomic.store(true, std::memory_order_release);
            isPrimaryPad     = true;
        }
        ReleaseSRWLockExclusive(&g_inputLock);
    } else {
        isPrimaryPad = (dwUserIndex == activeSlot);
    }

    if (active) {
        if (isPrimaryPad && !IsSessionStillSafeWhileActive()) {
            g_pendingExit.store(true, std::memory_order_release);
        }
        std::memset(&pState->Gamepad, 0, sizeof(pState->Gamepad));
        return res;
    }

    if (releaseLatch) {
        if (isPrimaryPad) {
            if (raw.wButtons == 0u && raw.bLeftTrigger < 30u && raw.bRightTrigger < 30u) {
                g_latchPadClear.store(true, std::memory_order_release);
                TryDisarmReleaseLatch();
            } else {
                pState->Gamepad.wButtons      = 0u;
                pState->Gamepad.bLeftTrigger  = 0u;
                pState->Gamepad.bRightTrigger = 0u;
            }
        }
        return res;
    }

    if (!isPrimaryPad) {
        return res;
    }

    // Inactive gameplay fast path: skip focus/session checks, QPC, and g_inputLock unless L3 is pressed or held.
    const bool trigDown = (raw.wButtons & kXInputLeftThumb) != 0u;
    if (!trigDown && !g_padTrigDownHint.load(std::memory_order_acquire)) {
        return res;
    }

    if (!ru::Config::Get().enablePhotoMode) {
        if (g_padTrigDownHint.load(std::memory_order_acquire)) {
            AcquireSRWLockExclusive(&g_inputLock);
            g_padTrigDown      = false;
            g_padTrigFiredHold = false;
            g_padTrigDownHint.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_inputLock);
        }
        return res;
    }

    const bool focused    = IsWindowFocusedSeh();
    const bool canOpen    = focused && CanEnterPhotoMode();
    const ULONGLONG nowMs = GetMonotonicTimeMs();

    bool fireQuickSnap = false;
    bool fireEnterPm   = false;
    bool maskFromGame  = false;

    AcquireSRWLockExclusive(&g_inputLock);
    if (!focused) {
        g_padTrigDown      = false;
        g_padTrigFiredHold = false;
        g_padTrigDownHint.store(false, std::memory_order_release);
    } else if (trigDown) {
        if (!g_padTrigDown) {
            if (canOpen) {
                g_padTrigDown      = true;
                g_padTrigFiredHold = false;
                g_padTrigPressMs   = nowMs;
                g_padTrigDownHint.store(true, std::memory_order_release);
                maskFromGame       = true;
            }
        } else {
            maskFromGame = true;
            if (!g_padTrigFiredHold && (nowMs - g_padTrigPressMs) >= kHoldThresholdMs) {
                g_padTrigFiredHold = true;
                fireEnterPm        = true;
            }
        }
    } else if (g_padTrigDown) {
        if (!g_padTrigFiredHold && (nowMs - g_padTrigPressMs) < kHoldThresholdMs && canOpen) {
            fireQuickSnap = true;
        }
        g_padTrigDown      = false;
        g_padTrigFiredHold = false;
        g_padTrigDownHint.store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_inputLock);

    if (maskFromGame) {
        pState->Gamepad.wButtons &= static_cast<WORD>(~kXInputLeftThumb);
    }

    if (fireEnterPm) {
        g_usingGamepad.store(true, std::memory_order_release);
        g_pendingEnter.store(true, std::memory_order_release);
    } else if (fireQuickSnap) {
        g_pendingQuickSnapshot.store(true, std::memory_order_release);
    }

    return res;
}

void* __fastcall Hooked_EnterWorldCreate(void* creator, void* initInfo) {
    ScopedActiveHookCall callGuard;
    const FnEnterWorldCreate orig = g_origEnterWorldCreate.load(std::memory_order_acquire);
    void* created                 = orig ? orig(creator, initInfo) : nullptr;
    const auto entityAddr         = reinterpret_cast<uintptr_t>(created);
    if (entityAddr != 0ULL && IsEnterWorldVtableSeh(entityAddr)) {
        TrackEnterWorldEntity(entityAddr);
    }
    return created;
}

void __fastcall Hooked_EnterWorldDeinit(void* self, const void* deinitInfo) {
    ScopedActiveHookCall callGuard;
    UntrackEnterWorldEntity(reinterpret_cast<uintptr_t>(self));
    if (const FnEnterWorldDeinit orig = g_origEnterWorldDeinit.load(std::memory_order_acquire)) {
        orig(self, deinitInfo);
    }
}

void* __fastcall Hooked_EnterWorldDtor(void* self, uint32_t flags) {
    ScopedActiveHookCall callGuard;
    UntrackEnterWorldEntity(reinterpret_cast<uintptr_t>(self));
    if (const FnEnterWorldDtor orig = g_origEnterWorldDtor.load(std::memory_order_acquire)) {
        return orig(self, flags);
    }
    return self;
}

bool InstallEnterWorldIntroHooks() noexcept {
    auto verifyTarget = [](uintptr_t slotAddr,
                           uintptr_t expectedTarget,
                           uintptr_t fnBegin,
                           uintptr_t fnEnd,
                           const uint8_t (&sig)[16]) -> bool {
        if (!ru::mem::IsMemoryReadable(slotAddr, sizeof(uintptr_t)) ||
            !ru::hooks::VerifyFunctionPdata(fnBegin, fnEnd, "PhotoMode(EnterWorld)", true) ||
            !ru::mem::IsMemoryReadable(fnBegin, sizeof(sig)) ||
            std::memcmp(reinterpret_cast<const void*>(fnBegin), sig, sizeof(sig)) != 0) {
            return false;
        }
        return *reinterpret_cast<const uintptr_t*>(slotAddr) == expectedTarget;
    };

    if (!ru::mem::IsMemoryReadable(kVtableEnterWorldCreator, sizeof(uintptr_t) * 2u) ||
        !ru::mem::IsMemoryReadable(kVtableEnterWorldEntity, sizeof(uintptr_t) * 17u) ||
        *reinterpret_cast<const uintptr_t*>(kVtableEnterWorldCreator) != kExpectedEnterWorldCreator0 ||
        *reinterpret_cast<const uintptr_t*>(kVtableEnterWorldEntity) != kExpectedEnterWorldEntity0 ||
        !verifyTarget(
            kVtableSlotEnterWorldCreate,
            kAddrEnterWorldCreate,
            kAddrEnterWorldCreate,
            kAddrEnterWorldCreateEnd,
            kSigEnterWorldCreate) ||
        !verifyTarget(
            kVtableSlotEnterWorldDtor,
            kAddrEnterWorldDtor,
            kAddrEnterWorldDtor,
            kAddrEnterWorldDtorEnd,
            kSigEnterWorldDtor) ||
        !verifyTarget(
            kVtableSlotEnterWorldDeinit,
            kAddrEnterWorldDeinit,
            kAddrEnterWorldDeinit,
            kAddrEnterWorldDeinitEnd,
            kSigEnterWorldDeinit)) {
        ru::log::Warn("PhotoMode: EnterWorld widget vtable/.pdata signature mismatch; intro Pause guard inactive.");
        return false;
    }

    g_origEnterWorldCreate.store(reinterpret_cast<FnEnterWorldCreate>(kAddrEnterWorldCreate), std::memory_order_release);
    g_origEnterWorldDeinit.store(reinterpret_cast<FnEnterWorldDeinit>(kAddrEnterWorldDeinit), std::memory_order_release);
    g_origEnterWorldDtor.store(reinterpret_cast<FnEnterWorldDtor>(kAddrEnterWorldDtor), std::memory_order_release);

    void* origCreate = nullptr;
    void* origDeinit = nullptr;
    void* origDtor   = nullptr;
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddVtablePatch(
            kVtableSlotEnterWorldCreate,
            reinterpret_cast<void*>(&Hooked_EnterWorldCreate),
            &origCreate,
            "EnterWorld::create") ||
        !tx.AddVtablePatch(
            kVtableSlotEnterWorldDeinit,
            reinterpret_cast<void*>(&Hooked_EnterWorldDeinit),
            &origDeinit,
            "EnterWorld::onDeinit") ||
        !tx.AddVtablePatch(
            kVtableSlotEnterWorldDtor,
            reinterpret_cast<void*>(&Hooked_EnterWorldDtor),
            &origDtor,
            "EnterWorld::dtor")) {
        tx.Rollback();
        if (g_activeHookCalls.load(std::memory_order_acquire) == 0u) {
            g_origEnterWorldCreate.store(nullptr, std::memory_order_release);
            g_origEnterWorldDeinit.store(nullptr, std::memory_order_release);
            g_origEnterWorldDtor.store(nullptr, std::memory_order_release);
        }
        ru::log::Warn("PhotoMode: failed to patch EnterWorld widget vtable slots; intro Pause guard inactive.");
        return false;
    }
    tx.Commit();

    if (origCreate) g_origEnterWorldCreate.store(reinterpret_cast<FnEnterWorldCreate>(origCreate), std::memory_order_release);
    if (origDeinit) g_origEnterWorldDeinit.store(reinterpret_cast<FnEnterWorldDeinit>(origDeinit), std::memory_order_release);
    if (origDtor) g_origEnterWorldDtor.store(reinterpret_cast<FnEnterWorldDtor>(origDtor), std::memory_order_release);
    g_enterWorldVtableHooked.store(true, std::memory_order_release);
    return true;
}

float __fastcall Hooked_InputCacheGetLevel(void* self, uint32_t conceptId, bool someFlag) {
    ScopedActiveHookCall callGuard;

    if (IsPhotoModeActive() || g_releaseLatchActive.load(std::memory_order_acquire)) {
        return 0.0f;
    }
    if (conceptId == kConceptMenu && ShouldSuppressMenuConceptInIntro()) {
        return 0.0f;
    }

    return g_inputCacheGetLevelHook->fastcall<float>(self, conceptId, someFlag);
}

bool PhotoModeKeyboardFilter(const uint8_t rawKeys[256], uint8_t mutableGameKeys[256]) noexcept {
    ScopedActiveHookCall callGuard;
    if (!g_installed.load(std::memory_order_acquire)) {
        return false;
    }

    if (IsPhotoModeActive()) {
        if (!IsSessionStillSafeWhileActive()) {
            g_pendingExit.store(true, std::memory_order_release);
        }
        return true;
    }

    const Config& cfg       = ru::Config::Get();
    const uint8_t toggleDik = ResolveKeyboardToggleDik(cfg.photoModeKeyboardKey);

    if (g_releaseLatchActive.load(std::memory_order_acquire)) {
        const bool exitKeysClear =
            !KeyDown(rawKeys, kDikEscape) &&
            !KeyDown(rawKeys, toggleDik) &&
            !KeyDown(rawKeys, kDikSpace) &&
            !KeyDown(rawKeys, kDikReturn) &&
            !KeyDown(rawKeys, kDikBack) &&
            !KeyDown(rawKeys, kDikTab);
        if (exitKeysClear) {
            g_latchKbClear.store(true, std::memory_order_release);
            TryDisarmReleaseLatch();
        }
        if (g_releaseLatchActive.load(std::memory_order_acquire)) {
            return true;
        }
    }

    const bool f2Down = KeyDown(rawKeys, toggleDik);
    if (!f2Down && !g_kbF2DownHint.load(std::memory_order_acquire)) {
        return false;
    }

    if (!cfg.enablePhotoMode) {
        if (g_kbF2DownHint.load(std::memory_order_acquire)) {
            AcquireSRWLockExclusive(&g_inputLock);
            g_kbF2Down      = false;
            g_kbF2FiredHold = false;
            g_kbF2DownHint.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_inputLock);
        }
        return false;
    }

    // Inactive gameplay: handle configured key Tap (<350ms Quick Snapshot) vs Hold (>=350ms Photo Mode)
    const bool focused    = IsWindowFocusedSeh();
    const bool canOpen    = focused && CanEnterPhotoMode();
    const ULONGLONG nowMs = GetMonotonicTimeMs();

    bool fireQuickSnap = false;
    bool fireEnterPm   = false;
    bool maskF2        = false;

    AcquireSRWLockExclusive(&g_inputLock);
    if (!focused) {
        g_kbF2Down      = false;
        g_kbF2FiredHold = false;
        g_kbF2DownHint.store(false, std::memory_order_release);
    } else if (f2Down) {
        if (!g_kbF2Down) {
            if (canOpen) {
                g_kbF2Down      = true;
                g_kbF2FiredHold = false;
                g_kbF2PressMs   = nowMs;
                g_kbF2DownHint.store(true, std::memory_order_release);
                maskF2          = true;
            }
        } else {
            maskF2 = true;
            if (!g_kbF2FiredHold && (nowMs - g_kbF2PressMs) >= kHoldThresholdMs) {
                g_kbF2FiredHold = true;
                fireEnterPm     = true;
            }
        }
    } else if (g_kbF2Down) {
        if (!g_kbF2FiredHold && (nowMs - g_kbF2PressMs) < kHoldThresholdMs && canOpen) {
            fireQuickSnap = true;
        }
        g_kbF2Down      = false;
        g_kbF2FiredHold = false;
        g_kbF2DownHint.store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_inputLock);

    if (maskF2 && mutableGameKeys != nullptr) {
        mutableGameKeys[toggleDik] = 0u;
    }

    if (fireEnterPm) {
        g_usingGamepad.store(false, std::memory_order_release);
        g_pendingEnter.store(true, std::memory_order_release);
    } else if (fireQuickSnap) {
        g_pendingQuickSnapshot.store(true, std::memory_order_release);
    }

    return false;
}

// ============================================================================
// Per-Frame Master Update Callback (Invoked inside CinebotCamera::postFrameUpdate)
// ============================================================================

bool OnCameraPostFrameUpdate(
    const fb::LinearTransform& lastGameplayTransform,
    float lastGameplayFovDeg,
    float renderDeltaTime,
    ru::interp::PhotoModeCameraOverride& outOverride) noexcept {
    ScopedActiveHookCall callGuard;
    if (!g_installed.load(std::memory_order_acquire)) {
        return false;
    }
    if (!IsPhotoModeActive() &&
        !g_pendingExit.load(std::memory_order_acquire) &&
        !g_pendingEnter.load(std::memory_order_acquire) &&
        !g_pendingQuickSnapshot.load(std::memory_order_acquire) &&
        !g_releaseLatchActive.load(std::memory_order_acquire)) {
        return false;
    }
    ScopedSrwExclusive lifecycle(&g_lifecycleLock);

    // 1. Drain pending transitions & quick snapshots on the main game thread
    if (g_pendingExit.exchange(false, std::memory_order_acq_rel)) {
        const char* exitReason = IsSessionStillSafeWhileActive() ? "requested" : "session/level changed";
        ExitPhotoModeLocked(exitReason);
    }

    if (g_pendingEnter.exchange(false, std::memory_order_acq_rel)) {
        EnterPhotoModeLocked(lastGameplayTransform, lastGameplayFovDeg);
    }

    if (g_pendingQuickSnapshot.exchange(false, std::memory_order_acq_rel)) {
        if (!IsPhotoModeActive() && CanEnterPhotoMode()) {
            DispatchCaptureRequest(/*isQuickSnapshot=*/true, lastGameplayFovDeg);
        }
    }

    if (!IsPhotoModeActive()) {
        TryDisarmReleaseLatch();
        return false;
    }

    // 2. Verify session safety every frame (level unload / disconnect / Hideout auto-exit)
    if (!IsSessionStillSafeWhileActive()) {
        ExitPhotoModeLocked("session/level unloaded");
        return false;
    }

    const float dt = (std::isfinite(renderDeltaTime) && renderDeltaTime > 0.0f)
                         ? fb::clamp(renderDeltaTime, 0.0001f, 0.1f)
                         : (1.0f / 60.0f);

    // 3. Gather live raw KB + Mouse + XInput snapshots
    uint8_t keys[256]{};
    (void)ru::display::GetRawKeyboardState(keys);

    const ru::display::RawMouseState mouse = ru::display::ConsumeRawMouseState();

    RawXInputGamepad pad{};
    bool hasPad = false;
    AcquireSRWLockShared(&g_inputLock);
    hasPad = g_hasPadSnapshot;
    if (hasPad) {
        pad = g_latestPad;
    }
    ReleaseSRWLockShared(&g_inputLock);

    const WORD padBtns     = hasPad ? pad.wButtons : 0u;
    const bool focused     = IsWindowFocusedSeh();
    const bool captureBusy = IsCaptureCurrentlyBusy();

    // Refresh 5-factor Solo SP pause eligibility live each frame (handles remote player joining mid-session)
    const bool livePauseEligible = ru::gameplay::IsPhotoModePauseEligible();
    const bool prevPauseEligible = g_pauseSupportedInSession.exchange(livePauseEligible, std::memory_order_acq_rel);
    if (!livePauseEligible) {
        if (g_simPausedInPhotoMode.exchange(false, std::memory_order_acq_rel)) {
            ru::gameplay::SetPhotoModePauseRequested(false);
        }
        if (g_slowMoScale.exchange(1.0f, std::memory_order_acq_rel) != 1.0f) {
            ru::gameplay::SetPhotoModeTimeScale(1.0f);
        }
        if (prevPauseEligible) {
            ShowPhotoModeToast("LIVE SESSION - PAUSE DISABLED", 3.0f);
        }
    }

    bool drawerVisibleAndActive =
        !g_uiHiddenByUser.load(std::memory_order_acquire) && g_showEffectsDrawer;
    CameraInput camIn{};
    bool effectiveCaptureBusy = captureBusy;

    if (!focused) {
        std::memset(g_prevKeys, 0, sizeof(g_prevKeys));
        g_prevPadButtons          = 0u;
        g_entryWaitF2Release      = false;
        g_entryWaitPadTrigRelease = false;
        g_padActiveTriggerDown    = false;
        g_padActiveTriggerHandled = false;
        ResetAllRepeatTimers();
    } else {
        // Update active input device heuristic (PC vs Xbox prompts)
        static constexpr uint8_t kPhotoModeDikKeys[] = {
            kDikW, kDikA, kDikS, kDikD, kDikQ, kDikE, kDikZ, kDikX,
            kDikUp, kDikDown, kDikLeft, kDikRight,
            kDikTab, kDikSpace, kDikEscape, kDikReturn, kDikBack,
            kDikV, kDikC, kDikP, kDikF,
            kDik1, kDik2, kDik3, kDikMinus, kDikEquals, kDikLBracket, kDikRBracket,
            kDikPrior, kDikNext,
            kDikLShift, kDikRShift, kDikLControl, kDikLAlt,
        };
        bool kbKeyDown = false;
        for (uint8_t dik : kPhotoModeDikKeys) {
            if (KeyDown(keys, dik)) {
                kbKeyDown = true;
                break;
            }
        }
        const float cfgStickDz = static_cast<float>(std::clamp(Config::Get().stickDeadzone, 0, 30)) * 0.01f;
        const float promptStickDz = std::max(0.05f, cfgStickDz);
        const bool kbOrMouseActivity =
            mouse.deltaX != 0 || mouse.deltaY != 0 || mouse.wheelDelta != 0 ||
            mouse.buttons != 0u || mouse.buttonsPressed != 0u || kbKeyDown;
        const bool padActivity =
            hasPad && (padBtns != 0u ||
                       std::fabs(ApplyStickDeadzone(pad.sThumbLX, promptStickDz)) > 0.0f ||
                       std::fabs(ApplyStickDeadzone(pad.sThumbLY, promptStickDz)) > 0.0f ||
                       std::fabs(ApplyStickDeadzone(pad.sThumbRX, promptStickDz)) > 0.0f ||
                       std::fabs(ApplyStickDeadzone(pad.sThumbRY, promptStickDz)) > 0.0f ||
                       ApplyTriggerDeadzone(pad.bLeftTrigger) > 0.0f ||
                       ApplyTriggerDeadzone(pad.bRightTrigger) > 0.0f);
        if (padActivity) {
            g_usingGamepad.store(true, std::memory_order_release);
        } else if (kbOrMouseActivity) {
            g_usingGamepad.store(false, std::memory_order_release);
        }

        // Track release of entry-hold keyboard toggle / L3 before allowing them to exit Photo Mode
        const uint8_t toggleDik = GetConfiguredKeyboardToggleDik();
        if (g_entryWaitF2Release && !KeyDown(keys, toggleDik)) {
            g_entryWaitF2Release = false;
        }
        if (!hasPad || (g_entryWaitPadTrigRelease && !PadDown(padBtns, kXInputLeftThumb))) {
            g_entryWaitPadTrigRelease = false;
        }

        // L3 hold (>= 350ms) while inside Photo Mode exits cleanly;
        // quick tap (< 350ms) on L3 (or MMB click on KB/M) toggles Focus-and-Recompose Lock (AF-L)
        // in Auto mode or spot-focuses the crosshair in Manual mode (never switches Focus Mode).
        bool padHoldExit      = false;
        bool lsTapFocusAction = false;
        if (!captureBusy && !g_entryWaitPadTrigRelease && hasPad) {
            const ULONGLONG nowMs = GetMonotonicTimeMs();
            if (PadDown(padBtns, kXInputLeftThumb)) {
                if (!g_padActiveTriggerDown) {
                    g_padActiveTriggerDown    = true;
                    g_padActiveTriggerPressMs = nowMs;
                    g_padActiveTriggerHandled = false;
                } else if (!g_padActiveTriggerHandled && (nowMs - g_padActiveTriggerPressMs) >= kHoldThresholdMs) {
                    g_padActiveTriggerHandled = true;
                    padHoldExit               = true;
                }
            } else {
                if (g_padActiveTriggerDown && !g_padActiveTriggerHandled) {
                    lsTapFocusAction = true;
                }
                g_padActiveTriggerDown    = false;
                g_padActiveTriggerHandled = false;
            }
        } else {
            g_padActiveTriggerDown    = false;
            g_padActiveTriggerHandled = false;
        }
        const bool mmbClickFocusAction = !captureBusy && ((mouse.buttonsPressed & 0x4u) != 0u);

        // 4. Build UI input snapshot (discrete tap + controlled key-repeat for all menus/sliders)
        UiInputSnapshot uiIn{};
        uiIn.usingGamepad = g_usingGamepad.load(std::memory_order_acquire);

        const bool rawNavUp    = KeyDown(keys, kDikUp)    || PadDown(padBtns, kXInputDpadUp);
        const bool rawNavDown  = KeyDown(keys, kDikDown)  || PadDown(padBtns, kXInputDpadDown);
        const bool rawNavLeft  = KeyDown(keys, kDikLeft)  || PadDown(padBtns, kXInputDpadLeft);
        const bool rawNavRight = KeyDown(keys, kDikRight) || PadDown(padBtns, kXInputDpadRight);

        bool directTab1 = false, directTab2 = false, directTab3 = false;
        bool kbZoomOut  = false, kbZoomIn   = false;
        bool focusActionPressed = false;
        int  dpadFocalStep    = 0;
        int  dpadApertureStep = 0;

        if (!captureBusy) {
            if (drawerVisibleAndActive) {
                // Up/Down row nav: immediate 1-step tap + 320ms hold delay + 10 steps/sec repeat
                uiIn.navUp    = g_repUp.Update(rawNavUp && !rawNavDown, dt, /*allowFastAccel=*/false);
                uiIn.navDown  = g_repDown.Update(rawNavDown && !rawNavUp, dt, /*allowFastAccel=*/false);
                // Left/Right sliders & selectors: immediate 1-step tap + 320ms delay + 10/s -> 16/s after 1.2s
                uiIn.navLeft  = g_repLeft.Update(rawNavLeft && !rawNavRight, dt, /*allowFastAccel=*/true);
                uiIn.navRight = g_repRight.Update(rawNavRight && !rawNavLeft, dt, /*allowFastAccel=*/true);
                g_repDpadLensUp.Reset();
                g_repDpadLensDown.Reset();
                g_repDpadLensLeft.Reset();
                g_repDpadLensRight.Reset();
            } else {
                g_repUp.Reset();
                g_repDown.Reset();
                g_repLeft.Reset();
                g_repRight.Reset();
                // Drawer CLOSED:
                //   D-Pad U/D steps 35mm Prime Focal Length (U = zoom in toward 200mm, D = zoom out toward 14mm)
                //   D-Pad L/R steps Aperture f-Stop (L = wider toward f/1.4, R = narrower toward f/22)
                const bool dpadU = PadDown(padBtns, kXInputDpadUp);
                const bool dpadD = PadDown(padBtns, kXInputDpadDown);
                const bool dpadL = PadDown(padBtns, kXInputDpadLeft);
                const bool dpadR = PadDown(padBtns, kXInputDpadRight);
                if (g_repDpadLensUp.Update(dpadU && !dpadD, dt, /*allowFastAccel=*/true))     ++dpadFocalStep;
                if (g_repDpadLensDown.Update(dpadD && !dpadU, dt, /*allowFastAccel=*/true))   --dpadFocalStep;
                if (g_repDpadLensLeft.Update(dpadL && !dpadR, dt, /*allowFastAccel=*/false))  --dpadApertureStep;
                if (g_repDpadLensRight.Update(dpadR && !dpadL, dt, /*allowFastAccel=*/false)) ++dpadApertureStep;
            }

            uiIn.tabPrev        = KeyPressedEdge(keys, g_prevKeys, kDikPrior) ||
                                  KeyPressedEdge(keys, g_prevKeys, kDikLBracket) ||
                                  (drawerVisibleAndActive && PadPressedEdge(padBtns, g_prevPadButtons, kXInputLeftShoulder));
            uiIn.tabNext        = KeyPressedEdge(keys, g_prevKeys, kDikNext) ||
                                  KeyPressedEdge(keys, g_prevKeys, kDikRBracket) ||
                                  (drawerVisibleAndActive && PadPressedEdge(padBtns, g_prevPadButtons, kXInputRightShoulder));
            uiIn.accept         = KeyPressedEdge(keys, g_prevKeys, kDikReturn);
            uiIn.cancel         = KeyPressedEdge(keys, g_prevKeys, kDikEscape) ||
                                  KeyPressedEdge(keys, g_prevKeys, kDikBack) ||
                                  PadPressedEdge(padBtns, g_prevPadButtons, kXInputB);
            // Bottom Prompt Bar parity:
            //   KB:  SPACE = Snapshot, TAB = Effects, V = Hide UI, P = Pause, C/F = Orbit/Free, ESC = Exit
            //   Pad: A = Snapshot (or Action row), X = Effects, Y = Hide UI, START = Pause, RS = Orbit/Free, B = Exit
            uiIn.toggleDrawer   = KeyPressedEdge(keys, g_prevKeys, kDikTab) ||
                                  PadPressedEdge(padBtns, g_prevPadButtons, kXInputX);
            uiIn.toggleUi       = KeyPressedEdge(keys, g_prevKeys, kDikV) ||
                                  PadPressedEdge(padBtns, g_prevPadButtons, kXInputY);
            uiIn.togglePause    = KeyPressedEdge(keys, g_prevKeys, kDikP) ||
                                  PadPressedEdge(padBtns, g_prevPadButtons, kXInputStart);
            focusActionPressed  = lsTapFocusAction || mmbClickFocusAction;
            uiIn.toggleCamMode  = KeyPressedEdge(keys, g_prevKeys, kDikC) ||
                                  KeyPressedEdge(keys, g_prevKeys, kDikF) ||
                                  PadPressedEdge(padBtns, g_prevPadButtons, kXInputRightThumb);

            const bool padAPressed = PadPressedEdge(padBtns, g_prevPadButtons, kXInputA);
            // Check if current focused drawer row is an Action row (Reset Effects) so A activates it
            bool focusedRowIsAction = false;
            if (drawerVisibleAndActive && g_activeTab == PhotoModeTab::WorldAndCar) {
                const int tabIdx = static_cast<int>(g_activeTab);
                focusedRowIsAction = (MapWorldTabLogicalRow(g_selectedRowByTab[tabIdx]) == kWorldTabLogicalResetAll);
            }
            if (padAPressed && focusedRowIsAction) {
                uiIn.accept = true;
            } else {
                uiIn.shutter = KeyPressedEdge(keys, g_prevKeys, kDikSpace) || padAPressed;
            }

            directTab1 = KeyPressedEdge(keys, g_prevKeys, kDik1);
            directTab2 = KeyPressedEdge(keys, g_prevKeys, kDik2);
            directTab3 = KeyPressedEdge(keys, g_prevKeys, kDik3);
            kbZoomOut  = KeyPressedEdge(keys, g_prevKeys, kDikMinus);
            kbZoomIn   = KeyPressedEdge(keys, g_prevKeys, kDikEquals);
        } else {
            ResetAllRepeatTimers();
        }

        const bool f2ExitPressed =
            !captureBusy &&
            !g_entryWaitF2Release &&
            !IsInternalPhotoModeHotkey(toggleDik) &&
            KeyPressedEdge(keys, g_prevKeys, toggleDik);

        // Save current raw state as previous for next frame's edge detection
        std::memcpy(g_prevKeys, keys, sizeof(g_prevKeys));
        g_prevPadButtons = padBtns;

        // 5. Core global & 3-Tab interactive drawer actions
        if (!captureBusy) {
            if (f2ExitPressed || padHoldExit) {
                ExitPhotoModeLocked("user");
                return false;
            }

            if (uiIn.cancel) {
                ExitPhotoModeLocked("user");
                return false;
            }

            if (uiIn.toggleUi) {
                SetPhotoModeUiHidden(!g_uiHiddenByUser.load(std::memory_order_acquire));
                ResetAllRepeatTimers();
            }
            if (uiIn.toggleDrawer) {
                const bool wasUiHidden = g_uiHiddenByUser.exchange(false, std::memory_order_acq_rel);
                g_showEffectsDrawer = wasUiHidden ? true : !g_showEffectsDrawer;
                ResetAllRepeatTimers();
            }
            drawerVisibleAndActive =
                !g_uiHiddenByUser.load(std::memory_order_acquire) && g_showEffectsDrawer;

            if (uiIn.shutter) {
                TriggerPhotoModeShutter();
            }
            if (uiIn.toggleCamMode) {
                g_camera->ToggleMode();
                ShowPhotoModeToast(
                    (g_camera->GetMode() == CameraMode::FreeFly) ? "FREE-FLY CAMERA" : "ORBIT CAMERA",
                    1.4f);
            }
            if (uiIn.togglePause && g_pauseSupportedInSession.load(std::memory_order_acquire)) {
                SetSimulationPausedInPhotoMode(!g_simPausedInPhotoMode.load(std::memory_order_acquire));
            }

            // L3 quick tap / MMB click focus action:
            //   - Auto mode: toggle 3D Focus-and-Recompose Lock (AF-L) on the center crosshair point
            //     (uses planar Z projection so orbiting/panning to Rule of Thirds stays razor-sharp at f/1.4).
            //   - Manual mode: one-shot crosshair spot-focus (never auto-switches Focus Mode).
            if (focusActionPressed) {
                if (g_effectsState.focusMode == PhotoModeFocusMode::Auto) {
                    if (g_afLockActive) {
                        ClearAfLock();
                    } else {
                        EngageAfLockFromCrosshair(g_camera->GetTelemetry());
                    }
                    TriggerPhotoModeFocusLockFeedback();
                } else if (g_effectsState.focusMode == PhotoModeFocusMode::Manual) {
                    const float spotDepthM = ru::display::GetCenterCrosshairDepthMeters();
                    const float focusTargetM = (std::isfinite(spotDepthM) && spotDepthM > 0.0f)
                                                   ? spotDepthM
                                                   : g_camera->GetTelemetry().autoFocusDistance;
                    g_effectsState.manualFocusDist = fb::clamp(focusTargetM, 0.30f, 500.0f);
                    TriggerPhotoModeFocusLockFeedback();
                }
            }

            // Quick D-Pad Aperture stepping when Drawer is closed (L = wider f/1.4, R = narrower f/22, strictly clamped)
            if (dpadApertureStep != 0) {
                (void)StepClampedIndex(g_effectsState.fStopIndex, 0, kFStopCount - 1, dpadApertureStep);
            }

            // Built-in 3-Tab Drawer navigation & discrete step editing when visible (strictly clamped, no wrap)
            if (drawerVisibleAndActive) {
                const int tabCount = static_cast<int>(PhotoModeTab::Count);
                if (directTab1) g_activeTab = PhotoModeTab::Camera;
                if (directTab2) g_activeTab = PhotoModeTab::Color;
                if (directTab3) g_activeTab = PhotoModeTab::WorldAndCar;
                if (uiIn.tabPrev) {
                    g_activeTab = static_cast<PhotoModeTab>(
                        fb::clamp(static_cast<int>(g_activeTab) - 1, 0, tabCount - 1));
                }
                if (uiIn.tabNext) {
                    g_activeTab = static_cast<PhotoModeTab>(
                        fb::clamp(static_cast<int>(g_activeTab) + 1, 0, tabCount - 1));
                }

                const int tabIdx   = static_cast<int>(g_activeTab);
                const int rowCount = GetTabRowCount(g_activeTab);
                if (rowCount > 0) {
                    int selectedRow = fb::clamp(g_selectedRowByTab[tabIdx], 0, rowCount - 1);
                    if (uiIn.navUp) {
                        selectedRow = fb::clamp(selectedRow - 1, 0, rowCount - 1);
                    }
                    if (uiIn.navDown) {
                        selectedRow = fb::clamp(selectedRow + 1, 0, rowCount - 1);
                    }
                    g_selectedRowByTab[tabIdx] = selectedRow;

                    const int discreteDir = (uiIn.navRight ? 1 : 0) - (uiIn.navLeft ? 1 : 0);
                    if (discreteDir != 0 || uiIn.accept) {
                        HandleDrawerRowInteraction(
                            g_activeTab,
                            g_selectedRowByTab[tabIdx],
                            discreteDir,
                            uiIn.accept);
                    }
                }
            }
        }

        effectiveCaptureBusy = captureBusy || IsCaptureCurrentlyBusy();

        // 6. Build CameraInput (frozen during Shutter Capture settle; yields D-Pad/LB/RB when Drawer is open)
        if (!effectiveCaptureBusy) {
            const float kbFwd   = (KeyDown(keys, kDikW) ? 1.0f : 0.0f) - (KeyDown(keys, kDikS) ? 1.0f : 0.0f);
            const float kbRight = (KeyDown(keys, kDikD) ? 1.0f : 0.0f) - (KeyDown(keys, kDikA) ? 1.0f : 0.0f);
            const float kbUp    = (KeyDown(keys, kDikE) ? 1.0f : 0.0f) - (KeyDown(keys, kDikQ) ? 1.0f : 0.0f);
            const float kbRoll  = (KeyDown(keys, kDikX) ? 1.0f : 0.0f) - (KeyDown(keys, kDikZ) ? 1.0f : 0.0f);

            const float padFwd   = hasPad ? ApplyStickDeadzone(pad.sThumbLY, cfgStickDz) : 0.0f;
            const float padRight = hasPad ? ApplyStickDeadzone(pad.sThumbLX, cfgStickDz) : 0.0f;
            const float padUp    = hasPad ? (ApplyTriggerDeadzone(pad.bRightTrigger) - ApplyTriggerDeadzone(pad.bLeftTrigger)) : 0.0f;
            const float padYaw   = hasPad ? ApplyStickDeadzone(pad.sThumbRX, cfgStickDz) * 2.4f : 0.0f;
            const float padPitch = hasPad ? -ApplyStickDeadzone(pad.sThumbRY, cfgStickDz) * 1.9f : 0.0f;
            const float padRoll  = (!drawerVisibleAndActive && hasPad)
                                       ? ((PadDown(padBtns, kXInputRightShoulder) ? 1.0f : 0.0f) -
                                          (PadDown(padBtns, kXInputLeftShoulder) ? 1.0f : 0.0f))
                                       : 0.0f;

            // Arrow keys also rotate camera smoothly when Effects Drawer is hidden
            float kbArrowYaw = 0.0f;
            float kbArrowPitch = 0.0f;
            if (!drawerVisibleAndActive) {
                kbArrowYaw   = ((KeyDown(keys, kDikRight) ? 1.0f : 0.0f) - (KeyDown(keys, kDikLeft) ? 1.0f : 0.0f)) * 1.8f;
                kbArrowPitch = ((KeyDown(keys, kDikDown)  ? 1.0f : 0.0f) - (KeyDown(keys, kDikUp)   ? 1.0f : 0.0f)) * 1.4f;
            }

            // Smooth raw mouse orbit/look (divide radians by dt so Camera::Update's * dt yields exact radians)
            constexpr float kMouseSensitivityRadPerCount = 0.0028f;
            const float mouseSensScale = std::clamp(Config::Get().photoModeMouseSensitivity, 0.1f, 5.0f);
            const float radPerCount    = kMouseSensitivityRadPerCount * mouseSensScale;
            const float mouseYawRate   = (static_cast<float>(mouse.deltaX) * radPerCount) / dt;
            const float mousePitchRate = (static_cast<float>(mouse.deltaY) * radPerCount) / dt;

            camIn.moveForward   = fb::clamp(kbFwd + padFwd, -1.0f, 1.0f);
            camIn.moveRight     = fb::clamp(kbRight + padRight, -1.0f, 1.0f);
            camIn.moveUp        = fb::clamp(kbUp + padUp, -1.0f, 1.0f);
            camIn.lookYaw       = mouseYawRate + padYaw + kbArrowYaw;
            camIn.lookPitch     = mousePitchRate + padPitch + kbArrowPitch;
            camIn.rollInput     = fb::clamp(kbRoll + padRoll, -1.0f, 1.0f);
            camIn.boostSpeed    = KeyDown(keys, kDikLShift) || KeyDown(keys, kDikRShift);
            camIn.precisionSlow = KeyDown(keys, kDikLControl) || KeyDown(keys, kDikLAlt);

            // Prime optical lens click-stops: Mouse Wheel, KB -/=, OR D-Pad Up/Down when Drawer is closed
            int zoomSteps = dpadFocalStep;
            if (mouse.wheelDelta != 0) {
                zoomSteps += (mouse.wheelDelta > 0) ? 1 : -1;
            }
            if (kbZoomIn)  ++zoomSteps;
            if (kbZoomOut) --zoomSteps;
            camIn.primeZoomStep = zoomSteps;
        }
    }

    // 7. Update PhotoModeCamera (transform, vertical FoV, adaptive near plane, live Auto-Focus distance)
    g_camera->Update(
        dt,
        camIn,
        effectiveCaptureBusy || !focused,
        outOverride.transform,
        outOverride.fovDegrees,
        outOverride.nearPlane,
        outOverride.dofFocusDistance);

    // 8. Apply native Frostbite 3 effects & world/vehicle staging live every render frame
    const CameraTelemetry camTel = g_camera->GetTelemetry();
    const bool  afLocked         = (g_effectsState.focusMode == PhotoModeFocusMode::Auto) && g_afLockActive;
    const float effectFocusDist  = afLocked
                                       ? ComputeAfLockPlanarDistanceMeters(camTel)
                                       : camTel.autoFocusDistance;
    const float liveFocalMm      = PhotoModeCamera::VerticalFovDegToFocalLengthMm(camTel.liveFovDegrees);
    ApplyPhotoModeWorld(g_worldState);
    ApplyPhotoModeEffects(g_effectsState, liveFocalMm, effectFocusDist, afLocked);

    // 9. Sync native Frostbite 3 Photo Mode UI ViewModel
    PhotoModeUiViewModel vm{};
    BuildPhotoModeUiViewModel(camTel, effectiveCaptureBusy, vm);
    SyncPhotoModeUI(vm);

    return true;
}

void TriggerPhotoModeShutter() noexcept {
    if (!IsPhotoModeActive()) {
        return;
    }
    DispatchCaptureRequest(/*isQuickSnapshot=*/false);
}

bool IsPauseSupportedInCurrentSession() noexcept {
    return g_pauseSupportedInSession.load(std::memory_order_acquire);
}

void SetSimulationPausedInPhotoMode(bool paused) noexcept {
    if (!IsPhotoModeActive()) {
        return;
    }
    if (paused && !ru::gameplay::IsPhotoModePauseEligible()) {
        g_pauseSupportedInSession.store(false, std::memory_order_release);
        g_simPausedInPhotoMode.store(false, std::memory_order_release);
        ru::gameplay::SetPhotoModePauseRequested(false);
        return;
    }
    g_simPausedInPhotoMode.store(paused, std::memory_order_release);
    ru::gameplay::SetPhotoModePauseRequested(paused);
    if (!paused) {
        ru::gameplay::SetPhotoModeTimeScale(g_slowMoScale.load(std::memory_order_acquire));
    }
}

void SetSlowMoTimeScale(float scale) noexcept {
    const float sanitized =
        (!std::isfinite(scale) || scale <= 0.0f || scale >= 0.9999f)
            ? 1.0f
            : fb::clamp(scale, 0.05f, 1.0f);
    g_slowMoScale.store(sanitized, std::memory_order_release);
    if (IsPhotoModeActive()) {
        ru::gameplay::SetPhotoModeTimeScale(sanitized);
    }
}

float GetSlowMoTimeScale() noexcept {
    return g_slowMoScale.load(std::memory_order_acquire);
}

void SetPhotoModeUiHidden(bool hidden) noexcept {
    g_uiHiddenByUser.store(hidden, std::memory_order_release);
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

void InstallPhotoMode() noexcept {
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // 1. Verify InputCache::getLevel (0x14028AB50) .pdata bounds + 16-byte unpacked prologue
    if (!ru::hooks::VerifyFunctionPdata(kAddrInputCacheGetLevel, kAddrInputCacheGetLevelEnd, "InputCache::getLevel", true) ||
        !ru::mem::IsMemoryReadable(kAddrInputCacheGetLevel, sizeof(kSigInputCacheGetLevel)) ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrInputCacheGetLevel),
            kSigInputCacheGetLevel,
            sizeof(kSigInputCacheGetLevel)) != 0) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Warn("PhotoMode: InputCache::getLevel (0x14028AB50) .pdata/prologue mismatch; aborting install.");
        return;
    }

    // 2. Verify XInputGetState thunk (0x140D0BFDC -> IAT 0x1413AB150)
    const bool xinputSigOk =
        ru::mem::IsMemoryReadable(kAddrXInputGetStateThunk, sizeof(kSigXInputGetStateThunk)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrXInputGetStateThunk),
            kSigXInputGetStateThunk,
            sizeof(kSigXInputGetStateThunk)) == 0 &&
        ru::mem::IsMemoryReadable(kAddrXInputGetStateIatSlot, sizeof(uintptr_t));

    // 3. Install SafetyHookInline on InputCache::getLevel via ru::NoDestruct<SafetyHookInline>
    auto hookRes = SafetyHookInline::create(
        reinterpret_cast<void*>(kAddrInputCacheGetLevel),
        reinterpret_cast<void*>(&Hooked_InputCacheGetLevel),
        SafetyHookInline::StartDisabled);
    if (!hookRes) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("PhotoMode: SafetyHookInline::create(InputCache::getLevel) failed.");
        return;
    }
    *g_inputCacheGetLevelHook = std::move(*hookRes);
    if (auto en = g_inputCacheGetLevelHook->enable(); !en) {
        g_inputCacheGetLevelHook->reset();
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("PhotoMode: SafetyHookInline::enable(InputCache::getLevel) failed.");
        return;
    }

    // 4. Patch XInputGetState IAT slot (0x1413AB150): single caller inside XInputPad::read (0x14034A59E)
    if (xinputSigOk) {
        uintptr_t currentSlotFn = 0;
        std::memcpy(&currentSlotFn, reinterpret_cast<const void*>(kAddrXInputGetStateIatSlot), sizeof(currentSlotFn));
        g_origXInputGetState.store(reinterpret_cast<FnXInputGetState>(currentSlotFn), std::memory_order_release);

        void* origXInput = nullptr;
        if (ru::mem::PatchVtableSlot(
                kAddrXInputGetStateIatSlot,
                reinterpret_cast<void*>(&Hooked_XInputGetState),
                &origXInput)) {
            if (origXInput != nullptr) {
                g_origXInputGetState.store(reinterpret_cast<FnXInputGetState>(origXInput), std::memory_order_release);
            }
            g_xinputIatPatched.store(true, std::memory_order_release);
        } else {
            g_origXInputGetState.store(nullptr, std::memory_order_release);
            ru::log::Warn("PhotoMode: Failed to patch XInputGetState IAT slot (0x1413AB150); controller shortcut unavailable.");
        }
    } else {
        ru::log::Warn("PhotoMode: XInputGetState thunk signature mismatch at 0x140D0BFDC; controller shortcut unavailable.");
    }

    // 5. Track ClientUIEnterWorldServerListWidgetEntity (AllDrive world-entry intro) to block Pause & Photo Mode cleanly
    (void)InstallEnterWorldIntroHooks();

    // 6. Wire keyboard routing and camera override callback
    ru::display::SetKeyboardFilterCallback(&PhotoModeKeyboardFilter);
    ru::interp::SetPhotoModeCameraCallback(&OnCameraPostFrameUpdate);

    const Config cfg = ru::Config::Get();
    ru::log::Info(
        "PhotoMode: Installed core controller (Enabled=%d, KB=0x%02X, Pad=L3, CaptureScale=%d, CropToGuide=%d).",
        cfg.enablePhotoMode ? 1 : 0,
        static_cast<unsigned int>(GetConfiguredKeyboardToggleDik()),
        cfg.photoModeCaptureScale,
        cfg.photoModeCropToGuide ? 1 : 0);
}

void ShutdownPhotoMode() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_releaseLatchActive.store(false, std::memory_order_release);
    g_pendingEnter.store(false, std::memory_order_release);
    g_pendingExit.store(false, std::memory_order_release);
    g_pendingQuickSnapshot.store(false, std::memory_order_release);

    ru::interp::SetPhotoModeCameraCallback(nullptr);
    ru::display::SetKeyboardFilterCallback(nullptr);
    ru::display::SetMouseInputSuppressed(false);

    // Restore XInputGetState IAT slot (0x1413AB150)
    if (g_xinputIatPatched.exchange(false, std::memory_order_acq_rel)) {
        const FnXInputGetState orig = g_origXInputGetState.load(std::memory_order_acquire);
        if (orig != nullptr) {
            (void)ru::mem::PatchVtableSlot(
                kAddrXInputGetStateIatSlot,
                reinterpret_cast<void*>(orig),
                nullptr);
        }
    }

    // Restore EnterWorld widget vtable slots (before draining g_activeHookCalls)
    if (g_enterWorldVtableHooked.exchange(false, std::memory_order_acq_rel)) {
        if (const FnEnterWorldCreate origCreate = g_origEnterWorldCreate.load(std::memory_order_acquire)) {
            (void)ru::mem::PatchVtableSlot(kVtableSlotEnterWorldCreate, reinterpret_cast<void*>(origCreate), nullptr);
        }
        if (const FnEnterWorldDeinit origDeinit = g_origEnterWorldDeinit.load(std::memory_order_acquire)) {
            (void)ru::mem::PatchVtableSlot(kVtableSlotEnterWorldDeinit, reinterpret_cast<void*>(origDeinit), nullptr);
        }
        if (const FnEnterWorldDtor origDtor = g_origEnterWorldDtor.load(std::memory_order_acquire)) {
            (void)ru::mem::PatchVtableSlot(kVtableSlotEnterWorldDtor, reinterpret_cast<void*>(origDtor), nullptr);
        }
    }
    ClearEnterWorldEntities();

    // Two-phase disable -> drain -> reset for SafetyHookInline on InputCache::getLevel
    if (*g_inputCacheGetLevelHook) {
        (void)g_inputCacheGetLevelHook->disable();
    }

    for (int i = 0; i < 200 && g_activeHookCalls.load(std::memory_order_acquire) != 0u; ++i) {
        Sleep(1);
    }

    const bool allDrained = (g_activeHookCalls.load(std::memory_order_acquire) == 0u);
    if (allDrained) {
        if (*g_inputCacheGetLevelHook) {
            g_inputCacheGetLevelHook->reset();
        }
        g_origXInputGetState.store(nullptr, std::memory_order_release);
        g_origEnterWorldCreate.store(nullptr, std::memory_order_release);
        g_origEnterWorldDeinit.store(nullptr, std::memory_order_release);
        g_origEnterWorldDtor.store(nullptr, std::memory_order_release);
    } else {
        ru::log::Warn("PhotoMode: %u hook call(s) still active at shutdown; retaining disabled trampoline and fallback pointers.",
                      g_activeHookCalls.load(std::memory_order_acquire));
    }

    ExitPhotoModeInternal("DLL shutdown");
}

bool IsPhotoModeActive() noexcept {
    return g_state.load(std::memory_order_acquire) == static_cast<uint8_t>(State::Active);
}

} // namespace ru::photomode
