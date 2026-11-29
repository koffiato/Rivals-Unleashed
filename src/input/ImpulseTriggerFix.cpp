// SPDX-License-Identifier: MIT
#include "input/ImpulseTriggerFix.h"

#include "core/Logger.h"
#include "core/Memory.h"

#include <windows.h>
#include <MinHook.h>

#pragma warning(push)
#pragma warning(disable : 4265)
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ru::input {
namespace {

// ============================================================================
// Binary-Verified NFS14.exe v1.4.0.0 x64 Addresses & Layouts
// ============================================================================
// Forensic summary:
// 1. Shipped XGamepad.dll (0x1800010E0 IXGamepad::SetVibration) and
//    ControllerManager.dll (0x180001AE0) implement Microsoft's May 2013
//    pre-release Durango WinUSB 4-motor prototype SDK, which never enumerates
//    retail xboxgip.sys / xinputhid.sys / HID gamepads on Windows 8.1/10/11.
// 2. Inside NFS14.exe, fb::XGamepadPad::updateRumble (0x14034D1F0) allocates
//    4 motor floats (+0x0C..+0x18) yet explicitly zeroes LeftTrigger and
//    RightTrigger at 0x14034D229 (`mov qword ptr [rsp+0x28], 0`) right before
//    calling IXGamepad::SetVibration, while upstream fb::PadRumble
//    ([0x141D037E8]), RumbleEntityData, and ClientRaceVehicleEntity rumble
//    callbacks were compiled with 2-channel (Low, High) rumble only.
// 3. Active PC gamepads run through fb::XInputPad (vtable 0x1414535B0):
//    - XInputPad::updateRumble @ 0x14034D260 (called every connected frame)
//    - XInputSetState IAT slot @ 0x1413AB148 (thunk @ 0x140D0BFE2)
//    - Window focus rumble gate @ 0x1419FBB21
//    - Local player ClientRaceVehicleEntity* @ [0x141D89B58]
//    - ClientRaceVehicleEntity::setContinuousRumble @ 0x1407C7D70
//    - ClientRaceVehicleEntity::onCollisionRumble   @ 0x1407C19D0

constexpr uintptr_t kAddrXInputPadUpdateRumble   = 0x14034D260ULL;
constexpr uintptr_t kAddrXInputSetStateThunk     = 0x140D0BFE2ULL;
constexpr uintptr_t kAddrXInputSetStateIatSlot   = 0x1413AB148ULL;
constexpr uintptr_t kAddrVehicleContinuousRumble = 0x1407C7D70ULL;
constexpr uintptr_t kAddrVehicleCollisionRumble  = 0x1407C19D0ULL;

constexpr uintptr_t kAddrWindowFocusRumbleFlag   = 0x1419FBB21ULL;
constexpr uintptr_t kAddrPadRumbleSingletonPtr   = 0x141D037E8ULL;
constexpr uintptr_t kAddrLocalPlayerVehiclePtr   = 0x141D89B58ULL;

// Expected unpacked prologues for safety verification prior to hooking.
constexpr uint8_t kSigXInputPadUpdateRumble[7] = {
    0x44, 0x8B, 0x41, 0x0C, // mov r8d, dword ptr [rcx + 0x0C]
    0x45, 0x85, 0xC0        // test r8d, r8d
};
constexpr uint8_t kSigVehicleContinuousRumble[11] = {
    0x48, 0x83, 0xEC, 0x68,                         // sub rsp, 0x68
    0x48, 0x3B, 0x0D, 0xDD, 0x1D, 0x5C, 0x01        // cmp rcx, [0x141D89B58]
};
constexpr uint8_t kSigVehicleCollisionRumble[11] = {
    0x48, 0x83, 0xEC, 0x68,                         // sub rsp, 0x68
    0x48, 0x3B, 0x0D, 0x7D, 0x81, 0x5C, 0x01        // cmp rcx, [0x141D89B58]
};
constexpr uint8_t kSigXInputSetStateThunk[6] = {
    0xFF, 0x25, 0x60, 0xF1, 0x69, 0x00              // jmp qword ptr [0x1413AB148]
};

constexpr uint32_t kMaxXInputUsers = 4;

#pragma pack(push, 2)
struct XInputVibration {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};
#pragma pack(pop)
static_assert(sizeof(XInputVibration) == 4, "XInputVibration must match XINPUT_VIBRATION!");

// ============================================================================
// Dynamic combase.dll / Windows.Gaming.Input Function Pointers & State
// ============================================================================

using PfnRoInitialize = HRESULT(WINAPI*)(RO_INIT_TYPE initType);
using PfnWindowsCreateStringReference = HRESULT(WINAPI*)(
    PCWSTR sourceString,
    UINT32 length,
    HSTRING_HEADER* hstringHeader,
    HSTRING* string);
using PfnRoGetActivationFactory = HRESULT(WINAPI*)(
    HSTRING activatableClassId,
    REFIID iid,
    void** factory);

using PfnXInputSetState = DWORD(WINAPI*)(DWORD dwUserIndex, XInputVibration* pVibration);
using PfnXInputPadUpdateRumble = DWORD(__fastcall*)(void* self);
using PfnVehicleContinuousRumble = void(__fastcall*)(
    void* vehicleEntity,
    float forwardSpeed,
    float surfaceLow,
    float surfaceHigh,
    float longitudinalSlip,
    float lateralSlip);
using PfnVehicleCollisionRumble = void(__fastcall*)(
    void* vehicleEntity,
    const float* impactDirVec4,
    float impactMagnitude);

PfnRoInitialize                 g_pfnRoInitialize                 = nullptr;
PfnWindowsCreateStringReference g_pfnWindowsCreateStringReference = nullptr;
PfnRoGetActivationFactory       g_pfnRoGetActivationFactory       = nullptr;

PfnXInputSetState          g_origXInputSetState          = nullptr;
PfnXInputPadUpdateRumble   g_origXInputPadUpdateRumble   = nullptr;
PfnVehicleContinuousRumble g_origVehicleContinuousRumble = nullptr;
PfnVehicleCollisionRumble  g_origVehicleCollisionRumble  = nullptr;

std::atomic<bool> g_installed{false};
std::atomic<bool> g_wgiReady{false};
std::atomic<bool> g_gamepadsDirty{true};

SRWLOCK g_wgiLock = SRWLOCK_INIT;
ABI::Windows::Gaming::Input::IGamepadStatics* g_gamepadStatics = nullptr;
ABI::Windows::Gaming::Input::IGamepad* g_cachedGamepads[kMaxXInputUsers]{};
uint32_t g_cachedGamepadCount = 0;
ULONGLONG g_lastEmptyPollTick = 0;

struct PadVibrationCache {
    double leftMotor     = 0.0;
    double rightMotor    = 0.0;
    double leftTrigger   = 0.0;
    double rightTrigger  = 0.0;
    ULONGLONG lastSendMs = 0;
    bool xinputDirty     = true;
    bool loggedActive    = false;
};

SRWLOCK g_vibCacheLock = SRWLOCK_INIT;
PadVibrationCache g_vibCache[kMaxXInputUsers]{};

// Immortal, heap-free COM/WinRT event handler for GamepadAdded / GamepadRemoved
// so hot-plugging controllers invalidates g_cachedGamepads without per-frame
// get_Gamepads() allocations.
class StaticGamepadConnectionHandler final
    : public ABI::Windows::Foundation::IEventHandler<ABI::Windows::Gaming::Input::Gamepad*>
    , public IAgileObject {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (ppvObject == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(ABI::Windows::Foundation::IEventHandler<ABI::Windows::Gaming::Input::Gamepad*>)) {
            *ppvObject = static_cast<
                ABI::Windows::Foundation::IEventHandler<ABI::Windows::Gaming::Input::Gamepad*>*>(this);
            return S_OK;
        }
        if (riid == __uuidof(IAgileObject)) {
            *ppvObject = static_cast<IAgileObject*>(this);
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE Invoke(
        IInspectable* /*sender*/,
        ABI::Windows::Gaming::Input::IGamepad* /*gamepad*/) override {
        g_gamepadsDirty.store(true, std::memory_order_release);
        return S_OK;
    }
};

StaticGamepadConnectionHandler g_gamepadAddedHandler;
StaticGamepadConnectionHandler g_gamepadRemovedHandler;

// ============================================================================
// Lock-Free Local Player Vehicle Telemetry Snapshot
// ============================================================================

struct VehicleTelemetrySnapshot {
    float forwardSpeed     = 0.0f; // m/s
    float surfaceLow       = 0.0f; // [0..1]
    float surfaceHigh      = 0.0f; // [0..1]
    float longitudinalSlip = 0.0f; // overall slip velocity (m/s, *0.02 in stock)
    float lateralSlip      = 0.0f; // lateral slip velocity (m/s, *0.01 in stock)
    float throttle         = 0.0f; // [0..1]
    float brake            = 0.0f; // [0..1]
    float rpm              = 0.0f; // engine RPM
    float gear             = 0.0f; // -1=R, 0=N, 1..8=forward
    float gearChangeTime   = 0.0f; // >0 while shifting
    float frontWheelSlip   = 0.0f; // signed average FL/FR longitudinal slip
    float rearWheelSlip    = 0.0f; // signed average RL/RR longitudinal slip
    float minWheelSlip     = 0.0f; // most negative wheel slip (brake lockup)
    float maxWheelSlip     = 0.0f; // most positive wheel slip (burnout/wheelspin)
    bool boostActive       = false;
};

SRWLOCK g_telemetryLock = SRWLOCK_INIT;
VehicleTelemetrySnapshot g_latestTelemetry{};
ULONGLONG g_latestTelemetryTick = 0;
float g_prevGear                = 0.0f;
ULONGLONG g_gearKickUntilTick   = 0;
ULONGLONG g_collisionUntilTick  = 0;
float g_collisionDurationMs     = 1.0f;
float g_collisionLeftTrig       = 0.0f;
float g_collisionRightTrig      = 0.0f;

// All timing windows are sized against vanilla NFS14's 30 Hz simulation & 30 FPS (33.33 ms/frame)
// default render/input cadence so neither 30 Hz sim sub-stepping nor MaxFps = 30 ever drops pulses:
constexpr ULONGLONG kTelemetryStaleTimeoutMs = 167ULL; // ~5 ticks @ 30 Hz (avoids 2-frame hitch dropouts)
constexpr ULONGLONG kGearShiftKickDurationMs = 85ULL;  // ~2.5 frames @ 30 FPS (guarantees >= 2 rumble frames)
constexpr float     kCollisionMinDurationMs  = 80.0f;  // ~2.4 frames @ 30 FPS (never expires between ticks)
constexpr float     kCollisionMaxDurationMs  = 220.0f;
constexpr ULONGLONG kVibDedupKeepaliveMs     = 30ULL;  // < 33.33 ms so 30 FPS updates every frame cleanly

std::atomic<int64_t> g_qpcFreqCached{0};

// Monotonic 1 ms clock via QPC (avoids GetTickCount64's coarse 15.625 ms quantum jitter on 30 FPS frames).
ULONGLONG GetMonotonicTimeMs() noexcept {
    int64_t freq = g_qpcFreqCached.load(std::memory_order_relaxed);
    if (freq <= 0) {
        LARGE_INTEGER f{};
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            freq = f.QuadPart;
            g_qpcFreqCached.store(freq, std::memory_order_relaxed);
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

__forceinline float Clamp01(float v) noexcept {
    if (!(v > 0.0f)) { // handles NaN and <= 0
        return 0.0f;
    }
    return v < 1.0f ? v : 1.0f;
}

__forceinline float SanitizeFinite(float v, float fallback = 0.0f) noexcept {
    return std::isfinite(v) ? v : fallback;
}

// ============================================================================
// POD SEH Readers (Zero C++ Unwind Objects Allowed in __try Functions)
// ============================================================================

struct RawVehicleComponentProps {
    float rpm;
    float gear;
    float gearChangeTime;
    float throttle;
    float brake;
    float slipFL;
    float slipFR;
    float slipRL;
    float slipRR;
    float boostDistance;
    bool valid;
};

// Verified offsets on ClientRaceVehicleEntity (rcx == [0x141D89B58]) and its
// ClientRaceVehicleComponent ([entity + 0x618]), where each ProxyPropertyWriter<float>
// stores its live float m_value at propertyOffset + 0x18 (see 0x140822685..0x140822A80):
//   +0xA68 (+0x18 = +0xA80): Rpm
//   +0xAB8 (+0x18 = +0xAD0): Gear
//   +0xAE0 (+0x18 = +0xAF8): GearChangeTime
//   +0xD10 (+0x18 = +0xD28): Throttle
//   +0xD88 (+0x18 = +0xDA0): Brake
//   +0xF40 (+0x18 = +0xF58): LongitudinalSlipFL
//   +0xF68 (+0x18 = +0xF80): LongitudinalSlipFR
//   +0xF90 (+0x18 = +0xFA8): LongitudinalSlipRL
//   +0xFB8 (+0x18 = +0xFD0): LongitudinalSlipRR
//   entity + 0x2330: accumulated active Nitrous/Boost distance (> 0 while boosting, 0x1407C48AB)
bool ReadVehicleComponentPropsSeh(const void* vehicleEntity, RawVehicleComponentProps* out) noexcept {
    if (vehicleEntity == nullptr || out == nullptr) {
        return false;
    }
    __try {
        const auto* localEntity = *reinterpret_cast<const void* const*>(kAddrLocalPlayerVehiclePtr);
        if (localEntity == nullptr || localEntity != vehicleEntity) {
            return false;
        }

        const auto* entityBytes = static_cast<const uint8_t*>(vehicleEntity);
        const auto* comp = *reinterpret_cast<const uint8_t* const*>(entityBytes + 0x618);
        if (comp == nullptr) {
            return false;
        }

        out->rpm            = *reinterpret_cast<const float*>(comp + 0xA80);
        out->gear           = *reinterpret_cast<const float*>(comp + 0xAD0);
        out->gearChangeTime = *reinterpret_cast<const float*>(comp + 0xAF8);
        out->throttle       = *reinterpret_cast<const float*>(comp + 0xD28);
        out->brake          = *reinterpret_cast<const float*>(comp + 0xDA0);
        out->slipFL         = *reinterpret_cast<const float*>(comp + 0xF58);
        out->slipFR         = *reinterpret_cast<const float*>(comp + 0xF80);
        out->slipRL         = *reinterpret_cast<const float*>(comp + 0xFA8);
        out->slipRR         = *reinterpret_cast<const float*>(comp + 0xFD0);
        out->boostDistance  = *reinterpret_cast<const float*>(entityBytes + 0x2330);
        out->valid          = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->valid = false;
        return false;
    }
}

bool IsLocalPlayerVehicleAliveSeh() noexcept {
    __try {
        const void* localEntity = *reinterpret_cast<const void* const*>(kAddrLocalPlayerVehiclePtr);
        return localEntity != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct RawPadRumbleState {
    float scale;
    bool windowFocused;
    bool padRumbleEnabled;
};

// Reads global focus flag [0x1419FBB21] and fb::PadRumble ([0x141D037E8]) user
// vibration settings (+0x30 scale, +0x34 enabled; see 0x140340531 & 0x14033F370).
RawPadRumbleState ReadGlobalRumbleStateSeh() noexcept {
    RawPadRumbleState state{1.0f, false, true};
    __try {
        state.windowFocused = (*reinterpret_cast<const uint8_t*>(kAddrWindowFocusRumbleFlag) != 0);
        const auto* padRumble = *reinterpret_cast<const uint8_t* const*>(kAddrPadRumbleSingletonPtr);
        if (padRumble != nullptr) {
            state.padRumbleEnabled = (padRumble[0x34] != 0);
            const float sc = *reinterpret_cast<const float*>(padRumble + 0x30);
            state.scale = std::isfinite(sc) ? Clamp01(sc) : 1.0f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        state.windowFocused    = false;
        state.padRumbleEnabled = false;
        state.scale            = 0.0f;
    }
    return state;
}

struct RawXInputPadFields {
    uint32_t connectedSlotPlusOne;
    uint8_t leftTriggerByte;
    uint8_t rightTriggerByte;
    uint8_t deviceRumbleEnabled;
    float leftLowMotor;
    float rightHighMotor;
    bool valid;
};

// Verified XInputPad layout (0x14034A5E0..0x14034A66D & 0x14034D260):
//   +0x0C: uint32_t m_connectedSlotPlusOne (0 = disconnected, 1..4 = userIndex + 1)
//   +0x16: uint8_t  m_bLeftTrigger  (0..255)
//   +0x17: uint8_t  m_bRightTrigger (0..255)
//   +0x34: float    m_leftLowMotor  ([0..1])
//   +0x38: float    m_rightHighMotor([0..1])
//   +0x40: bool     m_rumbleEnabled
//   +0x42: WORD     m_wLeftMotorSpeed
//   +0x44: WORD     m_wRightMotorSpeed
bool ReadXInputPadFieldsSeh(const void* xinputPad, RawXInputPadFields* out) noexcept {
    if (xinputPad == nullptr || out == nullptr) {
        return false;
    }
    __try {
        const auto* bytes = static_cast<const uint8_t*>(xinputPad);
        out->connectedSlotPlusOne = *reinterpret_cast<const uint32_t*>(bytes + 0x0C);
        out->leftTriggerByte      = bytes[0x16];
        out->rightTriggerByte     = bytes[0x17];
        out->leftLowMotor         = *reinterpret_cast<const float*>(bytes + 0x34);
        out->rightHighMotor        = *reinterpret_cast<const float*>(bytes + 0x38);
        out->deviceRumbleEnabled  = bytes[0x40];
        out->valid                = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->valid = false;
        return false;
    }
}

void SyncXInputPadInternalStateSeh(
    void* xinputPad,
    bool zeroFloatChannels,
    WORD leftWord,
    WORD rightWord) noexcept {
    if (xinputPad == nullptr) {
        return;
    }
    __try {
        auto* bytes = static_cast<uint8_t*>(xinputPad);
        if (zeroFloatChannels) {
            // Replicates 0x14034D278..0x14034D27A: mov qword ptr [rcx + 0x34], 0
            *reinterpret_cast<uint64_t*>(bytes + 0x34) = 0ULL;
        }
        *reinterpret_cast<WORD*>(bytes + 0x42) = leftWord;
        *reinterpret_cast<WORD*>(bytes + 0x44) = rightWord;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ============================================================================
// Dynamic Windows.Gaming.Input Initialization & Gamepad Cache
// ============================================================================

static_assert(std::atomic<DWORD>::is_always_lock_free);
std::atomic<DWORD> g_comInitializedTids[64]{};

void EnsureThreadComInitialized() noexcept {
    if (g_pfnRoInitialize == nullptr) {
        return;
    }

    const DWORD tid = GetCurrentThreadId();
    if (tid != 0) {
        for (DWORD probe = 0; probe < 4U; ++probe) {
            const DWORD idx = ((tid * 2654435761U) + probe) & 63U;
            if (g_comInitializedTids[idx].load(std::memory_order_acquire) == tid) {
                return;
            }
        }
    }

    const HRESULT hr = g_pfnRoInitialize(RO_INIT_MULTITHREADED);
    // S_OK, S_FALSE, and RPC_E_CHANGED_MODE (thread already STA) all allow agile WGI calls.
    if ((SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) && tid != 0) {
        for (DWORD probe = 0; probe < 4U; ++probe) {
            const DWORD idx = ((tid * 2654435761U) + probe) & 63U;
            DWORD expected = 0;
            if (g_comInitializedTids[idx].compare_exchange_strong(
                    expected, tid, std::memory_order_acq_rel, std::memory_order_acquire) ||
                expected == tid) {
                break;
            }
        }
    }
}

bool InitializeWinRtGamepadStatics() noexcept {
    HMODULE combase = GetModuleHandleW(L"combase.dll");
    if (combase == nullptr) {
        combase = LoadLibraryW(L"combase.dll");
    }
    if (combase == nullptr) {
        ru::log::Warn("ImpulseTriggers: combase.dll unavailable; keeping stock XInput rumble.");
        return false;
    }

    g_pfnRoInitialize = reinterpret_cast<PfnRoInitialize>(
        GetProcAddress(combase, "RoInitialize"));
    g_pfnWindowsCreateStringReference = reinterpret_cast<PfnWindowsCreateStringReference>(
        GetProcAddress(combase, "WindowsCreateStringReference"));
    g_pfnRoGetActivationFactory = reinterpret_cast<PfnRoGetActivationFactory>(
        GetProcAddress(combase, "RoGetActivationFactory"));

    if (!g_pfnRoInitialize || !g_pfnWindowsCreateStringReference || !g_pfnRoGetActivationFactory) {
        ru::log::Warn("ImpulseTriggers: WinRT exports missing in combase.dll; keeping stock XInput rumble.");
        return false;
    }

    const HRESULT hrInit = g_pfnRoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE) {
        ru::log::Warn("ImpulseTriggers: RoInitialize failed (hr=0x%08lX); keeping stock XInput rumble.",
                      static_cast<unsigned long>(hrInit));
        return false;
    }

    constexpr wchar_t kClassName[] = L"Windows.Gaming.Input.Gamepad";
    constexpr UINT32 kClassNameLen = static_cast<UINT32>((sizeof(kClassName) / sizeof(wchar_t)) - 1);

    HSTRING_HEADER hstrHeader{};
    HSTRING hstrClassId = nullptr;
    const HRESULT hrStr = g_pfnWindowsCreateStringReference(
        kClassName, kClassNameLen, &hstrHeader, &hstrClassId);
    if (FAILED(hrStr) || hstrClassId == nullptr) {
        ru::log::Warn("ImpulseTriggers: WindowsCreateStringReference failed (hr=0x%08lX).",
                      static_cast<unsigned long>(hrStr));
        return false;
    }

    ABI::Windows::Gaming::Input::IGamepadStatics* statics = nullptr;
    const HRESULT hrFactory = g_pfnRoGetActivationFactory(
        hstrClassId,
        __uuidof(ABI::Windows::Gaming::Input::IGamepadStatics),
        reinterpret_cast<void**>(&statics));
    if (FAILED(hrFactory) || statics == nullptr) {
        ru::log::Warn("ImpulseTriggers: Windows.Gaming.Input.Gamepad unavailable (hr=0x%08lX).",
                      static_cast<unsigned long>(hrFactory));
        return false;
    }

    EventRegistrationToken addedToken{};
    EventRegistrationToken removedToken{};
    (void)statics->add_GamepadAdded(&g_gamepadAddedHandler, &addedToken);
    (void)statics->add_GamepadRemoved(&g_gamepadRemovedHandler, &removedToken);

    AcquireSRWLockExclusive(&g_wgiLock);
    g_gamepadStatics = statics;
    g_gamepadsDirty.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_wgiLock);

    g_wgiReady.store(true, std::memory_order_release);
    return true;
}

// Acquires an AddRef'd IGamepad* for the given XInput userIndex, refreshing the
// cached vector only when hot-plug events mark g_gamepadsDirty or when 0 pads
// were previously seen and >= 1500 ms have elapsed.
ABI::Windows::Gaming::Input::IGamepad* AcquireWgiGamepadForSlot(
    uint32_t userIndex,
    ULONGLONG nowMs) noexcept {
    if (userIndex >= kMaxXInputUsers || !g_wgiReady.load(std::memory_order_acquire)) {
        return nullptr;
    }

    EnsureThreadComInitialized();

    bool needRefresh = g_gamepadsDirty.load(std::memory_order_acquire);
    if (!needRefresh) {
        AcquireSRWLockShared(&g_wgiLock);
        if (g_cachedGamepadCount == 0 && (nowMs - g_lastEmptyPollTick) >= 1500ULL) {
            needRefresh = true;
        } else if (userIndex < g_cachedGamepadCount && g_cachedGamepads[userIndex] != nullptr) {
            ABI::Windows::Gaming::Input::IGamepad* pad = g_cachedGamepads[userIndex];
            pad->AddRef();
            ReleaseSRWLockShared(&g_wgiLock);
            return pad;
        } else {
            ReleaseSRWLockShared(&g_wgiLock);
            return nullptr;
        }
        ReleaseSRWLockShared(&g_wgiLock);
    }

    AcquireSRWLockExclusive(&g_wgiLock);
    if (g_gamepadStatics != nullptr) {
        g_gamepadsDirty.store(false, std::memory_order_release);
        for (uint32_t i = 0; i < kMaxXInputUsers; ++i) {
            if (g_cachedGamepads[i] != nullptr) {
                g_cachedGamepads[i]->Release();
                g_cachedGamepads[i] = nullptr;
            }
        }
        g_cachedGamepadCount = 0;

        ABI::Windows::Foundation::Collections::IVectorView<
            ABI::Windows::Gaming::Input::Gamepad*>* view = nullptr;
        if (SUCCEEDED(g_gamepadStatics->get_Gamepads(&view)) && view != nullptr) {
            unsigned int count = 0;
            if (SUCCEEDED(view->get_Size(&count)) && count > 0) {
                const uint32_t limit = count < kMaxXInputUsers ? count : kMaxXInputUsers;
                for (uint32_t i = 0; i < limit; ++i) {
                    ABI::Windows::Gaming::Input::IGamepad* item = nullptr;
                    if (SUCCEEDED(view->GetAt(i, &item)) && item != nullptr) {
                        g_cachedGamepads[g_cachedGamepadCount++] = item;
                    }
                }
            }
            view->Release();
        }
        if (g_cachedGamepadCount == 0) {
            g_lastEmptyPollTick = nowMs;
        }
    }

    ABI::Windows::Gaming::Input::IGamepad* result = nullptr;
    if (userIndex < g_cachedGamepadCount && g_cachedGamepads[userIndex] != nullptr) {
        result = g_cachedGamepads[userIndex];
        result->AddRef();
    } else if (userIndex > 0 && g_cachedGamepadCount == 1 && g_cachedGamepads[0] != nullptr) {
        // Handle virtual XInput slot shifts where the sole physical WGI pad is mapped
        // to XInput userIndex 1..3.
        result = g_cachedGamepads[0];
        result->AddRef();
    }
    ReleaseSRWLockExclusive(&g_wgiLock);

    return result;
}

// ============================================================================
// Physics-Grounded Impulse Trigger Haptic Synthesis
// ============================================================================

void ComputeImpulseTriggerVibration(
    float ltPullNorm,
    float rtPullNorm,
    float bodyLeftLow,
    float bodyRightHigh,
    float globalScale,
    ULONGLONG nowMs,
    float* outLeftTrigger,
    float* outRightTrigger) noexcept {
    *outLeftTrigger  = 0.0f;
    *outRightTrigger = 0.0f;

    if (globalScale <= 0.001f || !IsLocalPlayerVehicleAliveSeh()) {
        return;
    }

    VehicleTelemetrySnapshot snap{};
    ULONGLONG snapTick      = 0;
    ULONGLONG gearKickUntil = 0;
    ULONGLONG collUntil     = 0;
    float collDurationMs    = 1.0f;
    float collLT            = 0.0f;
    float collRT            = 0.0f;

    AcquireSRWLockShared(&g_telemetryLock);
    snap           = g_latestTelemetry;
    snapTick       = g_latestTelemetryTick;
    gearKickUntil  = g_gearKickUntilTick;
    collUntil      = g_collisionUntilTick;
    collDurationMs = g_collisionDurationMs;
    collLT         = g_collisionLeftTrig;
    collRT         = g_collisionRightTrig;
    ReleaseSRWLockShared(&g_telemetryLock);

    // Expire cleanly when 30 Hz simulation pauses, enters Hideout/menus, or stops ticking (~5 ticks @ 30 Hz).
    if (snapTick == 0 || (nowMs > snapTick && (nowMs - snapTick) > kTelemetryStaleTimeoutMs)) {
        return;
    }

    const float speedAbs = std::fabs(snap.forwardSpeed);
    const float speedNorm = Clamp01(speedAbs * (1.0f / 62.5f)); // 62.5 m/s (~140 mph / 225 km/h) -> 1.0

    const float effThrottle = std::max(Clamp01(rtPullNorm), Clamp01(snap.throttle));
    const float effBrake    = std::max(Clamp01(ltPullNorm), Clamp01(snap.brake));

    // Sub-Nyquist (< 15 Hz) envelope oscillators sized for 30 FPS (30 Hz sampling, Nyquist = 15 Hz)
    // as well as high-FPS modes, matching real ABS valve cadence and ERM rotor response without aliasing:
    const double tSec = static_cast<double>(nowMs) * 0.001;
    const float absPulse  = 0.55f + 0.45f * static_cast<float>(std::sin(tSec * 62.83185307)); // 10.0 Hz ABS judder
    const float spinPulse = 0.72f + 0.28f * static_cast<float>(std::sin(tSec * 84.82300165)); // 13.5 Hz traction chatter
    const float boostWave = 0.78f + 0.22f * static_cast<float>(std::sin(tSec * 47.12388980)); //  7.5 Hz boost surge

    // ------------------------------------------------------------------------
    // Right Trigger: Wheelspin / Burnout + Throttle Torque + Shift Kick + NOS
    // ------------------------------------------------------------------------
    float rightTrig = 0.0f;
    if (effThrottle > 0.03f) {
        // 1. Driven-wheel traction loss / burnout / launch wheelspin.
        // Stock NFS14 scales longitudinalSlip by 0.02f (full scale = 50 m/s).
        const float throttleSlipScale = (effThrottle >= effBrake) ? 1.0f : 0.35f;
        const float posWheelSlip = std::max(
            0.0f,
            std::max(snap.maxWheelSlip, snap.longitudinalSlip * throttleSlipScale));
        const float spinNorm = Clamp01((posWheelSlip - 1.5f) * 0.045f);
        rightTrig += spinNorm * 0.58f * spinPulse * (0.35f + 0.65f * effThrottle);

        // 2. Subtle high-RPM engine load & road texture through the gas pedal.
        const float rpmNorm = Clamp01((snap.rpm - 3500.0f) * (1.0f / 5000.0f));
        rightTrig += effThrottle * rpmNorm * 0.075f;

        // 3. Road-surface roughness transmitted proportionally to throttle pull.
        const float roadRough = Clamp01(snap.surfaceHigh * 0.7f + snap.surfaceLow * 0.3f);
        rightTrig += effThrottle * speedNorm * roadRough * 0.16f;
    }

    // 4. Crisp gearshift mechanical kick (~85 ms = ~2.5 frames @ 30 FPS).
    if (nowMs < gearKickUntil && effThrottle > 0.10f) {
        rightTrig = std::max(rightTrig, 0.28f * effThrottle);
    }

    // 5. Active Nitrous / Turbo / Pursuit-Tech boost surge.
    if (snap.boostActive) {
        const float boostGate = std::max(0.45f, effThrottle);
        rightTrig += 0.26f * boostGate * boostWave;
    }

    // ------------------------------------------------------------------------
    // Left Trigger: ABS / Wheel Lockup Pulsation + High-Speed Brake Bite
    // ------------------------------------------------------------------------
    float leftTrig = 0.0f;
    if (effBrake > 0.03f && speedAbs > 1.75f) {
        // 1. Front/all-wheel brake lockup & ABS judder.
        // Negative per-wheel longitudinalSlip indicates wheel rim slower than ground;
        // combine with overall longitudinal/lateral slip weighted toward braking dominance.
        const float brakeSlipScale = (effBrake >= effThrottle) ? 0.75f : 0.25f;
        const float negWheelSlip = std::max(0.0f, -snap.minWheelSlip);
        const float overallBrakeSlip = std::max(
            negWheelSlip,
            snap.longitudinalSlip * brakeSlipScale + std::fabs(snap.lateralSlip) * 0.30f);
        const float lockupNorm = Clamp01((overallBrakeSlip - 1.2f) * 0.05f);
        leftTrig += lockupNorm * 0.65f * absPulse * (0.30f + 0.70f * effBrake);

        // 2. Progressive hydraulic / airbrake deceleration resistance at speed.
        leftTrig += effBrake * speedNorm * 0.15f;

        // 3. Off-road / rumble-strip surface feedback through the brake pedal.
        const float roadRough = Clamp01(snap.surfaceLow * 0.6f + snap.surfaceHigh * 0.4f);
        leftTrig += effBrake * speedNorm * roadRough * 0.18f;
    }

    // ------------------------------------------------------------------------
    // Heavy Collision / Weapon Shock Impulse (smooth decay + body-motor sting)
    // ------------------------------------------------------------------------
    if (nowMs < collUntil) {
        const float remNorm = Clamp01(
            static_cast<float>(collUntil - nowMs) / std::max(1.0f, collDurationMs));
        const float envelope = std::sqrt(remNorm);
        leftTrig  = std::max(leftTrig, collLT * envelope);
        rightTrig = std::max(rightTrig, collRT * envelope);
    } else if (bodyLeftLow > 0.65f || bodyRightHigh > 0.65f) {
        // Brief sympathetic trigger sting on heavy weapon/EMP/spike hits even when
        // triggered via RumbleEntityData / WeaponFiringRumble.
        const float heavyShock = Clamp01((std::max(bodyLeftLow, bodyRightHigh) - 0.65f) * 2.0f);
        leftTrig  += heavyShock * 0.14f * (0.25f + 0.75f * effBrake);
        rightTrig += heavyShock * 0.14f * (0.25f + 0.75f * effThrottle);
    }

    *outLeftTrigger  = Clamp01(leftTrig * globalScale);
    *outRightTrigger = Clamp01(rightTrig * globalScale);
}

// Sends unified 4-motor vibration through WGI for userIndex.
// Returns true when WGI owns the controller and accepted the state (so redundant
// 2-motor XInputSetState calls are suppressed and never fight WGI).
bool TryApplyWgiVibration(
    uint32_t userIndex,
    float leftMotor,
    float rightMotor,
    float leftTrigger,
    float rightTrigger,
    ULONGLONG nowMs) noexcept {
    if (userIndex >= kMaxXInputUsers) {
        return false;
    }

    ABI::Windows::Gaming::Input::IGamepad* gamepad = AcquireWgiGamepadForSlot(userIndex, nowMs);
    if (gamepad == nullptr) {
        return false;
    }

    const double lm = static_cast<double>(Clamp01(leftMotor));
    const double rm = static_cast<double>(Clamp01(rightMotor));
    const double lt = static_cast<double>(Clamp01(leftTrigger));
    const double rt = static_cast<double>(Clamp01(rightTrigger));
    const bool allZero = (lm == 0.0 && rm == 0.0 && lt == 0.0 && rt == 0.0);

    bool needSend        = true;
    bool clearXInputOnce = false;
    bool logFirstActive  = false;

    {
        AcquireSRWLockExclusive(&g_vibCacheLock);
        PadVibrationCache& cache = g_vibCache[userIndex];
        const bool wasZero = (cache.leftMotor == 0.0 && cache.rightMotor == 0.0 &&
                              cache.leftTrigger == 0.0 && cache.rightTrigger == 0.0);
        if (allZero && wasZero && !cache.xinputDirty) {
            needSend = false;
        } else if (!allZero &&
                   std::fabs(lm - cache.leftMotor) < 0.0035 &&
                   std::fabs(rm - cache.rightMotor) < 0.0035 &&
                   std::fabs(lt - cache.leftTrigger) < 0.0035 &&
                   std::fabs(rt - cache.rightTrigger) < 0.0035 &&
                   (nowMs - cache.lastSendMs) < kVibDedupKeepaliveMs) {
            needSend = false;
        }
        clearXInputOnce = cache.xinputDirty;
        if (!cache.loggedActive && (lt > 0.01 || rt > 0.01)) {
            cache.loggedActive = true;
            logFirstActive     = true;
        }
        ReleaseSRWLockExclusive(&g_vibCacheLock);
    }

    // Ensure XInput's legacy 2-motor state is zeroed once on WGI handoff so the
    // driver never blends stale XInput vibration with WGI GamepadVibration.
    if (clearXInputOnce && g_origXInputSetState != nullptr) {
        XInputVibration zeroVib{0, 0};
        (void)g_origXInputSetState(userIndex, &zeroVib);
    }

    if (!needSend) {
        gamepad->Release();
        return true;
    }

    ABI::Windows::Gaming::Input::GamepadVibration vib{};
    vib.LeftMotor    = lm;
    vib.RightMotor   = rm;
    vib.LeftTrigger  = lt;
    vib.RightTrigger = rt;

    const HRESULT hr = gamepad->put_Vibration(vib);
    gamepad->Release();

    if (FAILED(hr)) {
        g_gamepadsDirty.store(true, std::memory_order_release);
        AcquireSRWLockExclusive(&g_vibCacheLock);
        g_vibCache[userIndex].xinputDirty = true;
        ReleaseSRWLockExclusive(&g_vibCacheLock);
        return false;
    }

    AcquireSRWLockExclusive(&g_vibCacheLock);
    PadVibrationCache& cache = g_vibCache[userIndex];
    cache.leftMotor          = lm;
    cache.rightMotor         = rm;
    cache.leftTrigger        = lt;
    cache.rightTrigger       = rt;
    cache.lastSendMs         = nowMs;
    cache.xinputDirty        = false;
    ReleaseSRWLockExclusive(&g_vibCacheLock);

    if (logFirstActive) {
        ru::log::Info(
            "ImpulseTriggers: WGI 4-motor vibration active on controller slot %u (LT=%.2f, RT=%.2f).",
            userIndex,
            lt,
            rt);
    }

    return true;
}

// ============================================================================
// Hook Callbacks
// ============================================================================

void __fastcall hkVehicleContinuousRumble(
    void* vehicleEntity,
    float forwardSpeed,
    float surfaceLow,
    float surfaceHigh,
    float longitudinalSlip,
    float lateralSlip) {
    if (g_origVehicleContinuousRumble != nullptr) {
        g_origVehicleContinuousRumble(
            vehicleEntity,
            forwardSpeed,
            surfaceLow,
            surfaceHigh,
            longitudinalSlip,
            lateralSlip);
    }

    RawVehicleComponentProps props{};
    if (!ReadVehicleComponentPropsSeh(vehicleEntity, &props) || !props.valid) {
        return;
    }

    const float sFL = SanitizeFinite(props.slipFL);
    const float sFR = SanitizeFinite(props.slipFR);
    const float sRL = SanitizeFinite(props.slipRL);
    const float sRR = SanitizeFinite(props.slipRR);
    const float gear = SanitizeFinite(props.gear);
    const ULONGLONG nowMs = GetMonotonicTimeMs();

    AcquireSRWLockExclusive(&g_telemetryLock);
    g_latestTelemetry.forwardSpeed     = SanitizeFinite(forwardSpeed);
    g_latestTelemetry.surfaceLow       = Clamp01(SanitizeFinite(surfaceLow));
    g_latestTelemetry.surfaceHigh      = Clamp01(SanitizeFinite(surfaceHigh));
    g_latestTelemetry.longitudinalSlip = SanitizeFinite(longitudinalSlip);
    g_latestTelemetry.lateralSlip      = SanitizeFinite(lateralSlip);
    g_latestTelemetry.throttle         = Clamp01(SanitizeFinite(props.throttle));
    g_latestTelemetry.brake            = Clamp01(SanitizeFinite(props.brake));
    g_latestTelemetry.rpm              = std::max(0.0f, SanitizeFinite(props.rpm));
    g_latestTelemetry.gear             = gear;
    g_latestTelemetry.gearChangeTime   = std::max(0.0f, SanitizeFinite(props.gearChangeTime));
    g_latestTelemetry.frontWheelSlip   = 0.5f * (sFL + sFR);
    g_latestTelemetry.rearWheelSlip    = 0.5f * (sRL + sRR);
    g_latestTelemetry.minWheelSlip     = std::min(std::min(sFL, sFR), std::min(sRL, sRR));
    g_latestTelemetry.maxWheelSlip     = std::max(std::max(sFL, sFR), std::max(sRL, sRR));
    g_latestTelemetry.boostActive      = (SanitizeFinite(props.boostDistance) > 1e-5f);

    if (gear >= 1.0f && g_prevGear >= 1.0f && std::fabs(gear - g_prevGear) >= 0.5f) {
        g_gearKickUntilTick = nowMs + kGearShiftKickDurationMs;
    }
    g_prevGear            = gear;
    g_latestTelemetryTick = nowMs;
    ReleaseSRWLockExclusive(&g_telemetryLock);
}

void __fastcall hkVehicleCollisionRumble(
    void* vehicleEntity,
    const float* impactDirVec4,
    float impactMagnitude) {
    if (g_origVehicleCollisionRumble != nullptr) {
        g_origVehicleCollisionRumble(vehicleEntity, impactDirVec4, impactMagnitude);
    }

    RawVehicleComponentProps props{};
    if (!ReadVehicleComponentPropsSeh(vehicleEntity, &props) || !props.valid) {
        return;
    }

    // Stock 0x1407C1A0B scales impactMagnitude by 0.04f for [0..1] rumble intensity
    // and by 0.02f (clamped to 0.5s) for duration. Clamp trigger impulse duration to
    // [80 ms, 220 ms] (~2.4-6.6 frames @ 30 FPS) so light hits never expire between 30 Hz ticks.
    const float magNorm = Clamp01(SanitizeFinite(impactMagnitude) * 0.04f);
    if (magNorm <= 0.08f) {
        return;
    }

    const float durationF = std::clamp(
        SanitizeFinite(impactMagnitude) * 20.0f,
        kCollisionMinDurationMs,
        kCollisionMaxDurationMs);
    const ULONGLONG durationMs = static_cast<ULONGLONG>(durationF);
    const float trigPulse      = Clamp01(magNorm * 0.45f);
    const ULONGLONG nowMs      = GetMonotonicTimeMs();

    AcquireSRWLockExclusive(&g_telemetryLock);
    float activePeak = 0.0f;
    if (nowMs < g_collisionUntilTick) {
        const float remNorm = Clamp01(
            static_cast<float>(g_collisionUntilTick - nowMs) / std::max(1.0f, g_collisionDurationMs));
        activePeak = std::max(g_collisionLeftTrig, g_collisionRightTrig) * std::sqrt(remNorm);
    }
    if (trigPulse >= activePeak) {
        g_collisionLeftTrig   = trigPulse;
        g_collisionRightTrig  = trigPulse;
        g_collisionDurationMs = durationF;
        g_collisionUntilTick  = nowMs + durationMs;
    }
    ReleaseSRWLockExclusive(&g_telemetryLock);
}

DWORD __fastcall hkXInputPadUpdateRumble(void* self) {
    RawXInputPadFields pad{};
    if (!ReadXInputPadFieldsSeh(self, &pad) || !pad.valid) {
        return g_origXInputPadUpdateRumble ? g_origXInputPadUpdateRumble(self) : ERROR_SUCCESS;
    }

    if (pad.connectedSlotPlusOne == 0) {
        return ERROR_SUCCESS;
    }

    const uint32_t userIndex = pad.connectedSlotPlusOne - 1U;
    if (userIndex >= kMaxXInputUsers) {
        return g_origXInputPadUpdateRumble ? g_origXInputPadUpdateRumble(self) : ERROR_SUCCESS;
    }

    const RawPadRumbleState globalState = ReadGlobalRumbleStateSeh();
    const bool allowRumble = (pad.deviceRumbleEnabled != 0) &&
                             globalState.windowFocused &&
                             globalState.padRumbleEnabled;

    float leftMotor    = 0.0f;
    float rightMotor   = 0.0f;
    float leftTrigger  = 0.0f;
    float rightTrigger = 0.0f;

    const ULONGLONG nowMs = GetMonotonicTimeMs();

    if (allowRumble) {
        leftMotor  = Clamp01(SanitizeFinite(pad.leftLowMotor));
        rightMotor = Clamp01(SanitizeFinite(pad.rightHighMotor));

        const float ltPull = static_cast<float>(pad.leftTriggerByte) * (1.0f / 255.0f);
        const float rtPull = static_cast<float>(pad.rightTriggerByte) * (1.0f / 255.0f);
        ComputeImpulseTriggerVibration(
            ltPull,
            rtPull,
            leftMotor,
            rightMotor,
            globalState.scale,
            nowMs,
            &leftTrigger,
            &rightTrigger);
    }

    if (TryApplyWgiVibration(userIndex, leftMotor, rightMotor, leftTrigger, rightTrigger, nowMs)) {
        const WORD leftWord  = static_cast<WORD>(leftMotor * 65535.0f);
        const WORD rightWord = static_cast<WORD>(rightMotor * 65535.0f);
        SyncXInputPadInternalStateSeh(self, !allowRumble, leftWord, rightWord);
        return ERROR_SUCCESS;
    }

    AcquireSRWLockExclusive(&g_vibCacheLock);
    g_vibCache[userIndex].xinputDirty = true;
    ReleaseSRWLockExclusive(&g_vibCacheLock);

    return g_origXInputPadUpdateRumble ? g_origXInputPadUpdateRumble(self) : ERROR_SUCCESS;
}

// Intercepts NFS14.exe's XInputSetState IAT slot (0x1413AB148) so controller
// disconnects (0x14034379B) and XInputPad destruction/shutdown (0x1403419A5)
// cleanly zero all 4 WGI motors before forwarding to XInputSetState.
DWORD WINAPI hkXInputSetState(DWORD dwUserIndex, XInputVibration* pVibration) {
    if (dwUserIndex < kMaxXInputUsers && pVibration != nullptr) {
        const ULONGLONG nowMs = GetMonotonicTimeMs();
        if (pVibration->wLeftMotorSpeed == 0 && pVibration->wRightMotorSpeed == 0) {
            (void)TryApplyWgiVibration(dwUserIndex, 0.0f, 0.0f, 0.0f, 0.0f, nowMs);
            return g_origXInputSetState ? g_origXInputSetState(dwUserIndex, pVibration)
                                        : ERROR_SUCCESS;
        }

        const RawPadRumbleState globalState = ReadGlobalRumbleStateSeh();
        if (!globalState.windowFocused || !globalState.padRumbleEnabled) {
            (void)TryApplyWgiVibration(dwUserIndex, 0.0f, 0.0f, 0.0f, 0.0f, nowMs);
            XInputVibration zeroVib{0, 0};
            return g_origXInputSetState ? g_origXInputSetState(dwUserIndex, &zeroVib)
                                        : ERROR_SUCCESS;
        }

        const float leftMotor  = static_cast<float>(pVibration->wLeftMotorSpeed) * (1.0f / 65535.0f);
        const float rightMotor = static_cast<float>(pVibration->wRightMotorSpeed) * (1.0f / 65535.0f);
        float leftTrigger      = 0.0f;
        float rightTrigger     = 0.0f;
        ComputeImpulseTriggerVibration(
            0.0f,
            0.0f,
            leftMotor,
            rightMotor,
            globalState.scale,
            nowMs,
            &leftTrigger,
            &rightTrigger);

        if (TryApplyWgiVibration(dwUserIndex, leftMotor, rightMotor, leftTrigger, rightTrigger, nowMs)) {
            return ERROR_SUCCESS;
        }

        AcquireSRWLockExclusive(&g_vibCacheLock);
        g_vibCache[dwUserIndex].xinputDirty = true;
        ReleaseSRWLockExclusive(&g_vibCacheLock);
    }

    return g_origXInputSetState ? g_origXInputSetState(dwUserIndex, pVibration)
                                : ERROR_DEVICE_NOT_CONNECTED;
}

bool VerifyBytesMatch(uintptr_t addr, const uint8_t* expected, size_t len, const char* label) {
    if (!ru::mem::IsMemoryReadable(addr, len)) {
        ru::log::Warn("ImpulseTriggers: %s @ 0x%llX is not readable.",
                      label,
                      static_cast<unsigned long long>(addr));
        return false;
    }
    if (std::memcmp(reinterpret_cast<const void*>(addr), expected, len) != 0) {
        ru::log::Warn("ImpulseTriggers: %s @ 0x%llX signature mismatch; skipping hook.",
                      label,
                      static_cast<unsigned long long>(addr));
        return false;
    }
    return true;
}

bool VerifyPdataBounds(
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    bool expectLeafNoEntry,
    const char* label) {
    DWORD64 imageBase = 0;
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(
        static_cast<DWORD64>(expectedBegin),
        &imageBase,
        nullptr);
    if (expectLeafNoEntry) {
        if (fn != nullptr) {
            ru::log::Warn("ImpulseTriggers: %s @ 0x%llX expected x64 leaf (no .pdata), found entry.",
                          label,
                          static_cast<unsigned long long>(expectedBegin));
            return false;
        }
        return true;
    }
    if (fn == nullptr) {
        ru::log::Warn("ImpulseTriggers: %s @ 0x%llX missing .pdata entry.",
                      label,
                      static_cast<unsigned long long>(expectedBegin));
        return false;
    }
    const uintptr_t actualBegin = static_cast<uintptr_t>(imageBase) + fn->BeginAddress;
    const uintptr_t actualEnd   = static_cast<uintptr_t>(imageBase) + fn->EndAddress;
    if (actualBegin != expectedBegin || actualEnd != expectedEnd) {
        ru::log::Warn("ImpulseTriggers: %s .pdata mismatch (got 0x%llX..0x%llX, expected 0x%llX..0x%llX).",
                      label,
                      static_cast<unsigned long long>(actualBegin),
                      static_cast<unsigned long long>(actualEnd),
                      static_cast<unsigned long long>(expectedBegin),
                      static_cast<unsigned long long>(expectedEnd));
        return false;
    }
    return true;
}

} // namespace

void InstallImpulseTriggerSupport(bool enableImpulseTriggers) {
    if (!enableImpulseTriggers) {
        ru::log::Info("ImpulseTriggers: disabled by configuration (EnableImpulseTriggers=false).");
        return;
    }

    bool expectedInstalled = false;
    if (!g_installed.compare_exchange_strong(expectedInstalled, true, std::memory_order_acq_rel)) {
        return;
    }

    if (!ru::mem::IsMainExecutableRivalsX64()) {
        ru::log::Warn("ImpulseTriggers: host executable is not NFS14.exe v1.4.0.0 x64; skipping.");
        return;
    }

    if (!InitializeWinRtGamepadStatics()) {
        return;
    }

    if (!VerifyPdataBounds(kAddrXInputPadUpdateRumble, 0, true, "XInputPad::updateRumble") ||
        !VerifyPdataBounds(
            kAddrVehicleContinuousRumble,
            0x1407C7D9DULL,
            false,
            "ClientRaceVehicleEntity::setContinuousRumble") ||
        !VerifyPdataBounds(
            kAddrVehicleCollisionRumble,
            0x1407C19E7ULL,
            false,
            "ClientRaceVehicleEntity::onCollisionRumble") ||
        !VerifyBytesMatch(
            kAddrXInputPadUpdateRumble,
            kSigXInputPadUpdateRumble,
            sizeof(kSigXInputPadUpdateRumble),
            "XInputPad::updateRumble") ||
        !VerifyBytesMatch(
            kAddrVehicleContinuousRumble,
            kSigVehicleContinuousRumble,
            sizeof(kSigVehicleContinuousRumble),
            "ClientRaceVehicleEntity::setContinuousRumble") ||
        !VerifyBytesMatch(
            kAddrVehicleCollisionRumble,
            kSigVehicleCollisionRumble,
            sizeof(kSigVehicleCollisionRumble),
            "ClientRaceVehicleEntity::onCollisionRumble") ||
        !VerifyBytesMatch(
            kAddrXInputSetStateThunk,
            kSigXInputSetStateThunk,
            sizeof(kSigXInputSetStateThunk),
            "XInputSetState_thunk")) {
        return;
    }

    const MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        ru::log::Error("ImpulseTriggers: MH_Initialize failed (%d).", static_cast<int>(mhInit));
        return;
    }

    auto installInlineHook = [](uintptr_t target, void* detour, void** origOut, const char* name) -> bool {
        const MH_STATUS stCreate = MH_CreateHook(
            reinterpret_cast<LPVOID>(target),
            detour,
            origOut);
        if (stCreate != MH_OK) {
            ru::log::Error("ImpulseTriggers: MH_CreateHook(%s @ 0x%llX) failed (%d).",
                           name,
                           static_cast<unsigned long long>(target),
                           static_cast<int>(stCreate));
            return false;
        }
        const MH_STATUS stEnable = MH_EnableHook(reinterpret_cast<LPVOID>(target));
        if (stEnable != MH_OK) {
            ru::log::Error("ImpulseTriggers: MH_EnableHook(%s @ 0x%llX) failed (%d).",
                           name,
                           static_cast<unsigned long long>(target),
                           static_cast<int>(stEnable));
            (void)MH_RemoveHook(reinterpret_cast<LPVOID>(target));
            return false;
        }
        return true;
    };

    const bool patchedIat = ru::mem::PatchVtableSlot(
        kAddrXInputSetStateIatSlot,
        reinterpret_cast<void*>(&hkXInputSetState),
        reinterpret_cast<void**>(&g_origXInputSetState));
    if (!patchedIat) {
        ru::log::Warn("ImpulseTriggers: failed to patch XInputSetState IAT slot @ 0x%llX.",
                      static_cast<unsigned long long>(kAddrXInputSetStateIatSlot));
    }

    const bool okContinuous = installInlineHook(
        kAddrVehicleContinuousRumble,
        reinterpret_cast<void*>(&hkVehicleContinuousRumble),
        reinterpret_cast<void**>(&g_origVehicleContinuousRumble),
        "ClientRaceVehicleEntity::setContinuousRumble");

    const bool okCollision = installInlineHook(
        kAddrVehicleCollisionRumble,
        reinterpret_cast<void*>(&hkVehicleCollisionRumble),
        reinterpret_cast<void**>(&g_origVehicleCollisionRumble),
        "ClientRaceVehicleEntity::onCollisionRumble");

    const bool okUpdateRumble = installInlineHook(
        kAddrXInputPadUpdateRumble,
        reinterpret_cast<void*>(&hkXInputPadUpdateRumble),
        reinterpret_cast<void**>(&g_origXInputPadUpdateRumble),
        "XInputPad::updateRumble");

    if (!okUpdateRumble || !okContinuous) {
        if (patchedIat && g_origXInputSetState != nullptr) {
            (void)ru::mem::PatchVtableSlot(
                kAddrXInputSetStateIatSlot,
                reinterpret_cast<void*>(g_origXInputSetState),
                nullptr);
        }
        if (okUpdateRumble) {
            (void)MH_DisableHook(reinterpret_cast<LPVOID>(kAddrXInputPadUpdateRumble));
        }
        if (okCollision) {
            (void)MH_DisableHook(reinterpret_cast<LPVOID>(kAddrVehicleCollisionRumble));
        }
        if (okContinuous) {
            (void)MH_DisableHook(reinterpret_cast<LPVOID>(kAddrVehicleContinuousRumble));
        }
        ru::log::Error("ImpulseTriggers: aborted hook installation due to inline hook failure.");
        return;
    }

    // Perform an initial pad query purely for diagnostic startup logging.
    ABI::Windows::Gaming::Input::IGamepad* initialPad =
        AcquireWgiGamepadForSlot(0, GetMonotonicTimeMs());
    if (initialPad != nullptr) {
        initialPad->Release();
        ru::log::Info(
            "ImpulseTriggers: installed Windows.Gaming.Input 4-motor Impulse Trigger support "
            "(WGI gamepad detected on slot 0).");
    } else {
        ru::log::Info(
            "ImpulseTriggers: installed Windows.Gaming.Input 4-motor Impulse Trigger support "
            "(awaiting Xbox controller hot-plug).");
    }
}

} // namespace ru::input
