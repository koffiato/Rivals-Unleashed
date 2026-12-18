// SPDX-License-Identifier: MIT
#include "input/ImpulseTriggerFix.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "display/DisplayAndInputFix.h"
#include "frostbite/Types.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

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
#include <objbase.h>
#include <type_traits>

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
//    - Foreground focus checked via Win32 GetForegroundWindow() (vanilla 0x1419FBB21 is a dead constant-1 byte)
//    - Local player ClientRaceVehicleEntity* @ [0x141D89B58]
//    - ClientRaceVehicleEntity::setContinuousRumble @ 0x1407C7D70
// 4. Trigger haptics port Criterion/Ghost Games' verified Frostbite console
//    trigger parameters extracted from NeedForSpeedUnbound.exe:
//    - 4-wheel ground-contact-gated longitudinal slip via RaceVehicle::getWheelLongitudinalSlip
//      (0x14058D570 -> ClientRaceVehicleComponent +0xF58..+0xFD0), fixing Rivals's rear-only
//      getLongitudinalSlip (0x14057F990) so front brake lockup (LT), AWD/RWD traction loss (RT),
//      and mid-air wheel cutoff behave identically to Unbound (0x141A862A1..0x141A8631B).
//    - XBSXRumbleConfigAsset (`audio/vehicles/shared/xbsx_rumble_config_default` @ 0x2B806280):
//        LowRumbleFromLongSlipThreshold    (+0x34) = 0.00f
//        LowRumbleFromLongSlipScale        (+0x38) = 0.075f  [chassis motor reference]
//        TriggerRumbleOnGearShift          (+0x40) = 0.05f   (50 ms pulse duration)
//        TriggerRumbleStartPosition        (+0x50) = 0.20f   (20% trigger-pull gate)
//        HighRumbleFromLongSlipThreshold   (+0x60) = 0.00f
//        HighRumbleFromLongSlipScale       (+0x70) = 0.120f  (active trigger slip scale)
//    - PS5RumbleConfigAsset (defaultInstance @ 0x49086808, kept for reference & gearshift target):
//        TriggerRumbleOnGearShift          (+0x38) = 0.20f   (20% linear actuator force target)
//        TriggerRumbleFromLongSlipThreshold(+0x40) = 0.00f
//        TriggerRumbleFromLongSlipScale    (+0x44) = 0.085f
//    - Gearshift ERM force-matching derivation:
//        PS5RumbleConfigAsset (+0x38 = 0.20f) targets a linear trigger actuator where force scales
//        linearly with drive command (F_linear ~ I ~ u), whereas Xbox Impulse Triggers use DC
//        eccentric rotating mass (ERM) motors whose centrifugal force scales quadratically with
//        rotational speed / normalized PWM duty (F_ERM = m * r * omega^2 ~ u_ERM^2). Driving an
//        Xbox trigger motor at 1.0f full blast for 50 ms sounds harsh; equating normalized physical
//        force (u_ERM^2 = u_linear = 0.20) yields u_ERM = sqrt(0.20) ~= 0.4472136f over 50 ms.
//    - Native RaceVehicleTransmissionController FSM (Slice #80, verified NFS14.exe v1.4.0.0 x64):
//        ClientRaceVehicleEntity (+0x618) -> ClientRaceVehicleComponent (+0x258) -> RaceVehicle*
//        (primary vtable 0x1414D0790) -> +0x1788 RaceVehicleTransmissionController (0x190 B):
//          +0x140 int32_t m_targetGear, +0x148 RaceCarTuningData* m_tuningData,
//          +0x150 int32_t m_shiftState (14-state FSM: 6..8 upshift, 10..12 downshift, 9 clutch-hold)
//        Triggers Unbound's exact 50 ms RT shift pulse on shift initiation rather than waiting
//        until the end of state 7 for ClientRaceVehicleComponent +0xAD0 float gear writes, while
//        filtering Neutral/Reverse/ClutchHold transitions.
//    - Lateral cornering/drift scrub, collisions, road surface roughness, and engine/NOS
//      vibration remain strictly on the 2 chassis motors (matching XBSXRumbleHandler
//      0x141A85D80 & 0x141A832C0 and PS5RumbleConfigAsset).

constexpr uintptr_t kAddrXInputPadUpdateRumble   = 0x14034D260ULL;
constexpr uintptr_t kAddrXInputSetStateThunk     = 0x140D0BFE2ULL;
constexpr uintptr_t kAddrXInputSetStateIatSlot   = 0x1413AB148ULL;
constexpr uintptr_t kAddrVehicleContinuousRumble = 0x1407C7D70ULL;

constexpr uintptr_t kVtableRaceVehicle           = 0x1414D0790ULL;

constexpr int32_t kShiftStateOff                 = 0;
constexpr int32_t kShiftStateUpShiftClutchOut    = 6;
constexpr int32_t kShiftStateUpShiftClutchIn     = 8;
constexpr int32_t kShiftStateClutchHold          = 9;
constexpr int32_t kShiftStateDownShiftClutchOut  = 10;
constexpr int32_t kShiftStateDownShiftClutchIn   = 12;
constexpr int32_t kShiftStateCoastingInGear      = 13;

constexpr uintptr_t kAddrPadRumbleSingletonPtr   = 0x141D037E8ULL;
constexpr uintptr_t kAddrLocalPlayerVehiclePtr   = 0x141D89B58ULL;
constexpr uintptr_t kAddrCachedClientSettingsPtr = 0x141A4A8D0ULL; // ClientSettings* (+0x84 = PCGamepadDeadZoneCenter)
constexpr uintptr_t kAddrProfileOptionsMgrPtr    = 0x141D043A8ULL; // ProfileOptionsManager* (+0xD0 = GstInput)
constexpr uintptr_t kAddrProfileOptionGetFloat   = 0x1402A15B0ULL; // ProfileOptionsCategory::getFloat
constexpr uintptr_t kAddrProfileOptionGetFloatEnd = 0x1402A166CULL;

// fb::PadRumble::addRumble (.pdata 0x14033A9B0..0x14033A9F4):
// At 0x14033A9D5 xmm0 is zeroed (`xorps xmm0, xmm0`) and untouched until 0x14033A9EC loads
// 0.1f (`[0x1413CDC98]`), clamping BOTH low and high motor intensities to [0.1f, 1.0f] even on
// single-motor (0.0f) rumble events. NOPing 0x14033A9EC lowers the clamp floor to 0.0f.
constexpr uintptr_t kAddrPadRumbleAddStart        = 0x14033A9B0ULL;
constexpr uintptr_t kAddrPadRumbleAddEnd          = 0x14033A9F4ULL;
constexpr uintptr_t kAddrPadRumbleFloorLoad       = 0x14033A9ECULL;
constexpr uint8_t   kSigPadRumbleFloorLoad[8]     = {
    0xF3, 0x0F, 0x10, 0x05, 0xA4, 0x32, 0x09, 0x01, // movss xmm0, dword ptr [0x1413CDC98] (0.1f)
};
constexpr uint8_t   kNopPadRumbleFloorLoad[8]     = {
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, // 8-byte NOP (preserves xmm0 == 0.0f)
};

// Expected unpacked prologues for safety verification prior to hooking.
constexpr uint8_t kSigXInputPadUpdateRumble[7] = {
    0x44, 0x8B, 0x41, 0x0C, // mov r8d, dword ptr [rcx + 0x0C]
    0x45, 0x85, 0xC0        // test r8d, r8d
};
constexpr uint8_t kSigVehicleContinuousRumble[11] = {
    0x48, 0x83, 0xEC, 0x68,                         // sub rsp, 0x68
    0x48, 0x3B, 0x0D, 0xDD, 0x1D, 0x5C, 0x01        // cmp rcx, [0x141D89B58]
};
constexpr uint8_t kSigXInputSetStateThunk[6] = {
    0xFF, 0x25, 0x60, 0xF1, 0x69, 0x00              // jmp qword ptr [0x1413AB148]
};
constexpr uint8_t kSigProfileOptionGetFloat[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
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
using PfnProfileOptionGetFloat = float(__fastcall*)(void* catMap, const char* key, float fallback);

PfnRoInitialize                 g_pfnRoInitialize                 = nullptr;
PfnWindowsCreateStringReference g_pfnWindowsCreateStringReference = nullptr;
PfnRoGetActivationFactory       g_pfnRoGetActivationFactory       = nullptr;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
std::atomic<PfnXInputSetState>     g_origXInputSetState{nullptr};
ru::NoDestruct<SafetyHookInline>   g_xinputPadUpdateRumbleHook{};
ru::NoDestruct<SafetyHookInline>   g_vehicleContinuousRumbleHook{};

std::atomic<bool> g_installed{false};
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_wgiReady{false};
std::atomic<bool> g_gamepadsDirty{true};
std::atomic<bool> g_iatPatched{false};
std::atomic<bool> g_padRumbleFloorPatched{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<bool> g_slot0Connected{false};
std::atomic<ULONGLONG> g_slot0LastSeenMs{0};

SRWLOCK g_wgiInitLock = SRWLOCK_INIT;
SRWLOCK g_wgiLock = SRWLOCK_INIT;
ABI::Windows::Gaming::Input::IGamepadStatics* g_gamepadStatics = nullptr;
EventRegistrationToken g_addedToken{};
EventRegistrationToken g_removedToken{};
bool g_addedTokenRegistered = false;
bool g_removedTokenRegistered = false;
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

struct PendingWgiVibration {
    double leftMotor    = 0.0;
    double rightMotor   = 0.0;
    double leftTrigger  = 0.0;
    double rightTrigger = 0.0;
    bool   hasPending   = false;
    bool   urgent       = false;
};

SRWLOCK g_vibCacheLock = SRWLOCK_INIT;
PadVibrationCache   g_vibCache[kMaxXInputUsers]{};
PendingWgiVibration g_pendingVib[kMaxXInputUsers]{};
std::atomic<bool> g_pauseXInputSilenced[kMaxXInputUsers]{};
std::atomic<bool> g_pauseTelemetryCleared{false};
std::atomic<bool> g_profileGetFloatVerified{false};

// Async WGI vibration worker state (keeps WinRT COM / HID / Bluetooth put_Vibration off the main thread).
SRWLOCK               g_wgiWorkerLock = SRWLOCK_INIT;
HANDLE                g_wgiWorkerThread = nullptr;
HANDLE                g_wgiWorkerEvent  = nullptr;
std::atomic<bool>     g_wgiWorkerRunning{false};
std::atomic<bool>     g_wgiWorkerStop{false};
std::atomic<uint32_t> g_cachedGamepadCountAtomic{0};
std::atomic<uint32_t> g_cachedDeadzoneBits{0x3E6147AEu}; // 0.22f IEEE-754
std::atomic<ULONGLONG> g_cachedDeadzoneMs{0};

void WakeWgiWorker() noexcept {
    AcquireSRWLockShared(&g_wgiWorkerLock);
    HANDLE ev = g_wgiWorkerEvent;
    if (ev != nullptr) {
        SetEvent(ev);
    }
    ReleaseSRWLockShared(&g_wgiWorkerLock);
}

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
        WakeWgiWorker();
        return S_OK;
    }
};

StaticGamepadConnectionHandler g_gamepadAddedHandler;
StaticGamepadConnectionHandler g_gamepadRemovedHandler;

// ============================================================================
// Lock-Free Local Player Vehicle Telemetry Snapshot
// ============================================================================

struct VehicleTelemetrySnapshot {
    float frontWheelSlip = 0.0f; // signed ground-gated average FL/FR longitudinal slip (m/s)
    float rearWheelSlip  = 0.0f; // signed ground-gated average RL/RR longitudinal slip (m/s)
};

SRWLOCK g_telemetryLock = SRWLOCK_INIT;
VehicleTelemetrySnapshot g_latestTelemetry{};
const void* g_lastVehicleEntity      = nullptr;
ULONGLONG g_latestTelemetryTick      = 0;
int32_t g_prevShiftState             = -1;
bool g_gearShiftPending              = false;
ULONGLONG g_gearShiftDetectedTick    = 0;
ULONGLONG g_gearShiftUntilTick       = 0;
std::atomic<bool> g_loggedNativeTrans{false};

// Official Frostbite console trigger constants ported from NeedForSpeedUnbound.exe:
//   XBSXRumbleConfigAsset (`audio/vehicles/shared/xbsx_rumble_config_default` @ 0x2B806280)
//   PS5RumbleConfigAsset  (defaultInstance @ 0x49086808 — kept in comments for future reference:
//     TriggerRumbleFromLongSlipThreshold +0x40 = 0.00f,
//     TriggerRumbleFromLongSlipScale     +0x44 = 0.085f,
//     TriggerRumbleOnGearShift           +0x38 = 0.200f)
constexpr float kTriggerRumbleStartPosition         = 0.20f;  // XBSX +0x50: 20% minimum trigger pull gate
constexpr float kTriggerRumbleFromLongSlipThreshold = 0.00f;  // XBSX +0x60 (PS5 +0x40 = 0.00f)
constexpr float kTriggerRumbleFromLongSlipScale     = 0.120f; // XBSX +0x70 HighRumbleFromLongSlipScale (PS5 +0x44 = 0.085f)

// Gearshift ERM calculation:
// PS5RumbleConfigAsset::TriggerRumbleOnGearShift (+0x38 = 0.20f) specifies a 20% mechanical kick
// for a linear actuator (F ~ u), whereas Xbox Impulse Triggers are DC eccentric rotating mass (ERM)
// motors whose centrifugal force scales with the square of motor speed / duty (F_ERM = m*r*w^2 ~ u^2).
// Solving u_ERM^2 = 0.20 gives u_ERM = sqrt(0.20) ~= 0.4472136f (0.4472136^2 = 0.2000000), delivering
// the exact 20% physical shift kick over XBSXRumbleConfigAsset's 50 ms (+0x40 = 0.05s) window without
// the harshness of driving the ERM motor at 1.0f full scale.
constexpr float kTriggerRumbleOnGearShift           = 0.4472136f; // sqrt(0.20f); PS5 linear ref = 0.200f

// Timing constants:
// - Gearshift duration uses XBSXRumbleConfigAsset +0x40 = 0.05s (50 ms), latched on the first
//   active input evaluation within 50 ms of shift detection so unlocked framerates get an exact
//   50 ms pulse while 30 FPS (33.33 ms/frame) always gets 2 full frames without sim-order drops.
constexpr ULONGLONG kTelemetryStaleTimeoutMs   = 167ULL; // ~5 ticks @ 30 Hz (pause/Hideout/menu cutoff)
constexpr ULONGLONG kGearShiftPulseDurationMs  = 50ULL;  // XBSX +0x40 = 0.05s (50 ms)
constexpr ULONGLONG kGearShiftMaxLatchDelayMs  = 50ULL;  // > 1 frame @ 30 FPS (33.33 ms), expires off-throttle shifts
constexpr ULONGLONG kVibDedupKeepaliveMs       = 250ULL; // Periodic refresh while steady rumble holds
constexpr ULONGLONG kWgiMinSendIntervalMs      = 16ULL;  // ~62.5 Hz cap for continuous updates (~2x 30 Hz sim; stops/impulses bypass)
constexpr ULONGLONG kDeadzoneCacheRefreshMs    = 500ULL; // Avoid per-frame GstInput CS lock during stick steering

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

// ============================================================================
// POD SEH Readers (Zero C++ Unwind Objects Allowed in __try Functions)
// ============================================================================

struct RawVehicleComponentProps {
    const void* compPtr;
    float slipFL;
    float slipFR;
    float slipRL;
    float slipRR;
    bool valid;
};

struct RawNativeTransmissionState {
    int32_t currentGear;
    int32_t targetGear;
    int32_t shiftState;
    bool valid;
};

// Verified offsets on ClientRaceVehicleEntity (rcx == [0x141D89B58]) and its
// ClientRaceVehicleComponent ([entity + 0x618]), where each ProxyPropertyWriter<float>
// stores its live float m_value at propertyOffset + 0x18 (see 0x140822685..0x140822A80):
//   +0x258: RaceVehicle* m_vehiclePhysics (primary vtable 0x1414D0790)
//   +0xF40 (+0x18 = +0xF58): LongitudinalSlipFL
//   +0xF68 (+0x18 = +0xF80): LongitudinalSlipFR
//   +0xF90 (+0x18 = +0xFA8): LongitudinalSlipRL
//   +0xFB8 (+0x18 = +0xFD0): LongitudinalSlipRR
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

        out->compPtr  = comp;
        out->slipFL   = *reinterpret_cast<const float*>(comp + 0xF58);
        out->slipFR   = *reinterpret_cast<const float*>(comp + 0xF80);
        out->slipRL   = *reinterpret_cast<const float*>(comp + 0xFA8);
        out->slipRR   = *reinterpret_cast<const float*>(comp + 0xFD0);
        out->valid    = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->valid = false;
        return false;
    }
}

// Separate SEH reader for RaceVehicle::m_transmissionCtrl ([comp + 0x258] -> RaceVehicle*,
// verified vtable 0x1414D0790) so transient teardown/despawn frames skip shift detection
// cleanly without disturbing the 4-wheel longitudinal slip pipeline.
void ReadNativeTransmissionStateSeh(const void* compPtr, RawNativeTransmissionState* out) noexcept {
    if (out == nullptr) {
        return;
    }
    *out = {};
    if (compPtr == nullptr) {
        return;
    }
    __try {
        const auto* comp = static_cast<const uint8_t*>(compPtr);
        const auto* raceVehicle = *reinterpret_cast<const uint8_t* const*>(comp + 0x258);
        if (raceVehicle == nullptr ||
            *reinterpret_cast<const uintptr_t*>(raceVehicle) != kVtableRaceVehicle) {
            return;
        }

        const auto* transCtrl = *reinterpret_cast<const uint8_t* const*>(raceVehicle + 0x1788);
        if (transCtrl == nullptr) {
            return;
        }
        const void* tuningData   = *reinterpret_cast<const void* const*>(transCtrl + 0x148);
        const int32_t shiftState = *reinterpret_cast<const int32_t*>(transCtrl + 0x150);
        if (tuningData != nullptr &&
            shiftState >= kShiftStateOff &&
            shiftState <= kShiftStateCoastingInGear) {
            out->currentGear = *reinterpret_cast<const int32_t*>(raceVehicle + 0x954);
            out->targetGear  = *reinterpret_cast<const int32_t*>(transCtrl + 0x140);
            out->shiftState  = shiftState;
            out->valid       = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = {};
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
    bool padRumbleEnabled;
};

// Reads fb::PadRumble ([0x141D037E8]) user vibration settings (+0x30 scale, +0x34 enabled).
RawPadRumbleState ReadGlobalRumbleStateSeh() noexcept {
    RawPadRumbleState state{1.0f, true};
    __try {
        const auto* padRumble = *reinterpret_cast<const uint8_t* const*>(kAddrPadRumbleSingletonPtr);
        if (padRumble != nullptr) {
            state.padRumbleEnabled = (padRumble[0x34] != 0);
            const float sc = *reinterpret_cast<const float*>(padRumble + 0x30);
            state.scale = std::isfinite(sc) ? Clamp01(sc) : 1.0f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        state.padRumbleEnabled = false;
        state.scale            = 0.0f;
    }
    return state;
}

struct RawXInputPadFields {
    uint32_t connectedSlotPlusOne;
    WORD buttons;
    uint8_t leftTriggerByte;
    uint8_t rightTriggerByte;
    int16_t thumbLX;
    int16_t thumbLY;
    int16_t thumbRX;
    int16_t thumbRY;
    uint8_t deviceRumbleEnabled;
    WORD leftMotorWord;
    WORD rightMotorWord;
    float leftLowMotor;
    float rightHighMotor;
    bool valid;
};

// Verified XInputPad layout (0x14034A510, 0x14034A5E0..0x14034A66D & 0x14034D260):
//   +0x0C: uint32_t m_connectedSlotPlusOne (0 = disconnected, 1..4 = userIndex + 1)
//   +0x14: WORD     m_wButtons
//   +0x16: uint8_t  m_bLeftTrigger  (0..255)
//   +0x17: uint8_t  m_bRightTrigger (0..255)
//   +0x18: int16_t  m_sThumbLX
//   +0x1A: int16_t  m_sThumbLY
//   +0x1C: int16_t  m_sThumbRX
//   +0x1E: int16_t  m_sThumbRY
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
        out->buttons              = *reinterpret_cast<const WORD*>(bytes + 0x14);
        out->leftTriggerByte      = bytes[0x16];
        out->rightTriggerByte     = bytes[0x17];
        out->thumbLX              = *reinterpret_cast<const int16_t*>(bytes + 0x18);
        out->thumbLY              = *reinterpret_cast<const int16_t*>(bytes + 0x1A);
        out->thumbRX              = *reinterpret_cast<const int16_t*>(bytes + 0x1C);
        out->thumbRY              = *reinterpret_cast<const int16_t*>(bytes + 0x1E);
        out->leftLowMotor         = *reinterpret_cast<const float*>(bytes + 0x34);
        out->rightHighMotor       = *reinterpret_cast<const float*>(bytes + 0x38);
        out->deviceRumbleEnabled  = bytes[0x40];
        out->leftMotorWord        = *reinterpret_cast<const WORD*>(bytes + 0x42);
        out->rightMotorWord       = *reinterpret_cast<const WORD*>(bytes + 0x44);
        out->valid                = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->valid = false;
        return false;
    }
}

// Polls Frostbite's live PC stick center deadzone from the exact same sources
// used by Pad::applyStickDeadzone (0x14033ABB0 -> 0x14033AD50):
//   1. ClientSettings::PCGamepadDeadZoneCenter ([0x141A4A8D0] + 0x84, default 0.22f)
//   2. ProfileOptionsCategory("GstInput")::getFloat([0x141D043A8] + 0xD0, "DeadzoneCenter", fallback)
float ReadGameStickDeadzoneCenterSeh() noexcept {
    constexpr float kDefaultDeadzoneCenter = 0.22f; // ClientSettings::ctor (0x1412E23C0)
    float dz = kDefaultDeadzoneCenter;

    uintptr_t clientSettingsAddr = 0;
    float csDz = 0.0f;
    if (ru::seh::SafeReadPtr(kAddrCachedClientSettingsPtr, clientSettingsAddr) &&
        ru::seh::IsPlausibleAlignedPtr(clientSettingsAddr, 8u) &&
        ru::seh::SafeReadF32(clientSettingsAddr + 0x84ULL, csDz) &&
        std::isfinite(csDz)) {
        dz = Clamp01(csDz);
    }

    if (g_profileGetFloatVerified.load(std::memory_order_acquire)) {
        // Validate ProfileOptionsManager and GstInput hash-table header BEFORE calling
        // ProfileOptionsCategory::getFloat (acquires CS; SEH unwind skips unlock under /EHs).
        uintptr_t profileMgrAddr = 0;
        if (ru::seh::SafeReadPtr(kAddrProfileOptionsMgrPtr, profileMgrAddr) &&
            ru::seh::IsPlausibleAlignedPtr(profileMgrAddr, 8u)) {
            const uintptr_t gstInputAddr = profileMgrAddr + 0xD0ULL; // Category 2 = GstInput (0x10 + 2*0x60)
            uintptr_t bucketsPtr = 0;
            uint32_t bucketCount = 0;
            if (ru::seh::SafeReadPtr(gstInputAddr + 0x38ULL, bucketsPtr) &&
                ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) &&
                ru::seh::SafeReadU32(gstInputAddr + 0x40ULL, bucketCount) &&
                bucketCount > 0u && bucketCount <= 65536u) {
                const auto getFloat = reinterpret_cast<PfnProfileOptionGetFloat>(kAddrProfileOptionGetFloat);
                const float profDz = getFloat(
                    reinterpret_cast<void*>(gstInputAddr),
                    "DeadzoneCenter",
                    dz);
                if (std::isfinite(profDz)) {
                    dz = Clamp01(profDz);
                }
            }
        }
    }
    return dz;
}

float NormalizeXInputAxis(int16_t raw) noexcept {
    // Matches Frostbite XInputPad stick normalization (0x1403451F0..0x1403452B0).
    const float v = static_cast<float>(raw);
    return (v >= 0.0f) ? (v * (1.0f / 32767.0f)) : (v * (1.0f / 32768.0f));
}

float ReadCachedGameStickDeadzoneCenter(ULONGLONG nowMs) noexcept {
    const ULONGLONG lastMs = g_cachedDeadzoneMs.load(std::memory_order_acquire);
    if (lastMs != 0ULL && nowMs >= lastMs && (nowMs - lastMs) < kDeadzoneCacheRefreshMs) {
        const uint32_t bits = g_cachedDeadzoneBits.load(std::memory_order_relaxed);
        float cached = 0.22f;
        std::memcpy(&cached, &bits, sizeof(cached));
        return cached;
    }
    const float fresh = ReadGameStickDeadzoneCenterSeh();
    uint32_t bits = 0;
    std::memcpy(&bits, &fresh, sizeof(bits));
    g_cachedDeadzoneBits.store(bits, std::memory_order_relaxed);
    g_cachedDeadzoneMs.store(nowMs, std::memory_order_release);
    return fresh;
}

bool HasGamepadInputActivity(const RawXInputPadFields& pad, ULONGLONG nowMs) noexcept {
    constexpr uint8_t kTriggerWakeDeadzone = 30; // XINPUT_GAMEPAD_TRIGGER_THRESHOLD
    if (pad.buttons != 0u ||
        pad.leftTriggerByte >= kTriggerWakeDeadzone ||
        pad.rightTriggerByte >= kTriggerWakeDeadzone) {
        return true;
    }

    if (pad.thumbLX == 0 && pad.thumbLY == 0 && pad.thumbRX == 0 && pad.thumbRY == 0) {
        return false;
    }

    // Match Frostbite's radial center deadzone test (0x14033ABB0 -> 0x14033AD50):
    //   sqrt(x*x + y*y) > deadzoneCenter && deadzoneCenter < 1.0f
    const float dz = ReadCachedGameStickDeadzoneCenter(nowMs);
    if (!(dz < 1.0f)) {
        return false;
    }
    const float dzSq = dz * dz;
    const float lx   = NormalizeXInputAxis(pad.thumbLX);
    const float ly   = NormalizeXInputAxis(pad.thumbLY);
    if ((lx * lx + ly * ly) > dzSq) {
        return true;
    }
    const float rx = NormalizeXInputAxis(pad.thumbRX);
    const float ry = NormalizeXInputAxis(pad.thumbRY);
    return (rx * rx + ry * ry) > dzSq;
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

void ClampXInputPadMotorFloatsSeh(void* xinputPad) noexcept {
    if (xinputPad == nullptr) {
        return;
    }
    __try {
        auto* bytes = static_cast<uint8_t*>(xinputPad);
        float* left  = reinterpret_cast<float*>(bytes + 0x34);
        float* right = reinterpret_cast<float*>(bytes + 0x38);
        const float lv = *left;
        const float rv = *right;
        if (!std::isfinite(lv) || lv < 0.0f || lv > 1.0f) {
            *left = Clamp01(fb::SanitizeFinite(lv));
        }
        if (!std::isfinite(rv) || rv < 0.0f || rv > 1.0f) {
            *right = Clamp01(fb::SanitizeFinite(rv));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ============================================================================
// Dynamic Windows.Gaming.Input Initialization & Gamepad Cache
// ============================================================================

class ScopedComInit {
public:
    ScopedComInit() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        m_shouldUninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() noexcept {
        if (m_shouldUninit) {
            CoUninitialize();
        }
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

private:
    bool m_shouldUninit = false;
};

static_assert(std::atomic<DWORD>::is_always_lock_free);
std::atomic<DWORD> g_comInitializedTids[64]{};

bool EnsureThreadComInitialized() noexcept {
    if (g_pfnRoInitialize == nullptr) {
        return false;
    }

    const DWORD tid = GetCurrentThreadId();
    if (tid != 0) {
        for (DWORD probe = 0; probe < 4U; ++probe) {
            const DWORD idx = ((tid * 2654435761U) + probe) & 63U;
            if (g_comInitializedTids[idx].load(std::memory_order_acquire) == tid) {
                return true;
            }
        }
    }

    const HRESULT hr = g_pfnRoInitialize(RO_INIT_MULTITHREADED);
    // S_OK, S_FALSE, and RPC_E_CHANGED_MODE (thread already STA) all allow agile WGI calls.
    if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
        if (tid != 0) {
            const DWORD primaryIdx = (tid * 2654435761U) & 63U;
            bool stored = false;
            for (DWORD probe = 0; probe < 4U; ++probe) {
                const DWORD idx = (primaryIdx + probe) & 63U;
                DWORD expected = 0;
                if (g_comInitializedTids[idx].compare_exchange_strong(
                        expected, tid, std::memory_order_acq_rel, std::memory_order_acquire) ||
                    expected == tid) {
                    stored = true;
                    break;
                }
            }
            if (!stored) {
                g_comInitializedTids[primaryIdx].store(tid, std::memory_order_release);
            }
        }
        return true;
    }
    return false;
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
    const HRESULT hrAdded   = statics->add_GamepadAdded(&g_gamepadAddedHandler, &addedToken);
    const HRESULT hrRemoved = statics->add_GamepadRemoved(&g_gamepadRemovedHandler, &removedToken);

    AcquireSRWLockExclusive(&g_wgiLock);
    g_gamepadStatics         = statics;
    g_addedToken             = addedToken;
    g_removedToken           = removedToken;
    g_addedTokenRegistered   = SUCCEEDED(hrAdded);
    g_removedTokenRegistered = SUCCEEDED(hrRemoved);
    g_gamepadsDirty.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_wgiLock);

    g_wgiReady.store(true, std::memory_order_release);
    return true;
}

bool EnsureWinRtGamepadStaticsInitialized() noexcept {
    if (g_wgiReady.load(std::memory_order_acquire)) {
        return true;
    }
    AcquireSRWLockExclusive(&g_wgiInitLock);
    const bool ready = g_wgiReady.load(std::memory_order_acquire) || InitializeWinRtGamepadStatics();
    ReleaseSRWLockExclusive(&g_wgiInitLock);
    return ready;
}

bool IsSlot0Connected(ULONGLONG nowMs) noexcept {
    if (!g_slot0Connected.load(std::memory_order_acquire)) {
        return false;
    }
    const ULONGLONG lastMs = g_slot0LastSeenMs.load(std::memory_order_acquire);
    if (lastMs == 0ULL || (nowMs >= lastMs && (nowMs - lastMs) > 500ULL)) {
        return false;
    }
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

    const bool slot0Connected = IsSlot0Connected(nowMs);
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
        } else if (userIndex > 0 && g_cachedGamepadCount == 1 && g_cachedGamepads[0] != nullptr && !slot0Connected) {
            ABI::Windows::Gaming::Input::IGamepad* pad = g_cachedGamepads[0];
            pad->AddRef();
            ReleaseSRWLockShared(&g_wgiLock);
            return pad;
        } else {
            ReleaseSRWLockShared(&g_wgiLock);
            return nullptr;
        }
        ReleaseSRWLockShared(&g_wgiLock);
    }

    bool refreshed = false;
    AcquireSRWLockExclusive(&g_wgiLock);
    if (g_gamepadStatics != nullptr) {
        refreshed = true;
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
        HRESULT hrView = g_gamepadStatics->get_Gamepads(&view);
        if (hrView == CO_E_NOTINITIALIZED && EnsureThreadComInitialized()) {
            hrView = g_gamepadStatics->get_Gamepads(&view);
        }
        if (SUCCEEDED(hrView) && view != nullptr) {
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
        g_cachedGamepadCountAtomic.store(g_cachedGamepadCount, std::memory_order_release);
    }

    ABI::Windows::Gaming::Input::IGamepad* result = nullptr;
    if (userIndex < g_cachedGamepadCount && g_cachedGamepads[userIndex] != nullptr) {
        result = g_cachedGamepads[userIndex];
        result->AddRef();
    } else if (userIndex > 0 && g_cachedGamepadCount == 1 && g_cachedGamepads[0] != nullptr && !slot0Connected) {
        // Handle virtual XInput slot shifts where the sole physical WGI pad is mapped
        // to XInput userIndex 1..3 while XInput slot 0 is disconnected.
        result = g_cachedGamepads[0];
        result->AddRef();
    }
    ReleaseSRWLockExclusive(&g_wgiLock);

    if (refreshed) {
        AcquireSRWLockExclusive(&g_vibCacheLock);
        for (uint32_t i = 0; i < kMaxXInputUsers; ++i) {
            g_vibCache[i].lastSendMs  = 0;
            g_vibCache[i].xinputDirty = true;
        }
        ReleaseSRWLockExclusive(&g_vibCacheLock);
    }

    return result;
}

// ============================================================================
// Official Frostbite XBSXRumbleConfigAsset Impulse Trigger Port
// ============================================================================

void ComputeImpulseTriggerVibration(
    float ltPullNorm,
    float rtPullNorm,
    float globalScale,
    ULONGLONG nowMs,
    float* outLeftTrigger,
    float* outRightTrigger) noexcept {
    *outLeftTrigger  = 0.0f;
    *outRightTrigger = 0.0f;

    if (ru::engine::IsSimulationPaused()) {
        return;
    }

    // Official TriggerRumbleStartPosition = 0.20f: triggers never vibrate unless
    // physically pulled at least 20%.
    const bool ltEngaged = (ltPullNorm >= kTriggerRumbleStartPosition);
    const bool rtEngaged = (rtPullNorm >= kTriggerRumbleStartPosition);
    if ((!ltEngaged && !rtEngaged) || globalScale <= 0.001f || !IsLocalPlayerVehicleAliveSeh()) {
        return;
    }

    VehicleTelemetrySnapshot snap{};
    ULONGLONG snapTick       = 0;
    ULONGLONG gearShiftUntil = 0;

    AcquireSRWLockExclusive(&g_telemetryLock);
    snap     = g_latestTelemetry;
    snapTick = g_latestTelemetryTick;
    if (g_gearShiftPending) {
        g_gearShiftPending = false;
        if (nowMs >= g_gearShiftDetectedTick &&
            (nowMs - g_gearShiftDetectedTick) <= kGearShiftMaxLatchDelayMs) {
            g_gearShiftUntilTick = nowMs + kGearShiftPulseDurationMs;
        }
    }
    gearShiftUntil = g_gearShiftUntilTick;
    ReleaseSRWLockExclusive(&g_telemetryLock);

    // Expire cleanly when 30 Hz simulation pauses, enters Hideout/menus, or stops ticking (~5 ticks @ 30 Hz).
    if (snapTick == 0 || (nowMs > snapTick && (nowMs - snapTick) > kTelemetryStaleTimeoutMs)) {
        return;
    }

    // Four-wheel ground-contact-gated longitudinal slip (from RaceVehicle::getWheelLongitudinalSlip
    // 0x14058D570 via ClientRaceVehicleComponent +0xF58..+0xFD0):
    // - Positive axle slip (wheelspin / launch / burnout on RWD or AWD) -> Right Trigger
    // - Negative axle slip (front-biased or 4-wheel brake lockup / reverse spin) -> Left Trigger
    // - Airborne wheels automatically report 0.0f in 0x14058D570 (`wheelInContact` @ +0xA94).
    const float posSlip = std::max(0.0f, std::max(snap.frontWheelSlip, snap.rearWheelSlip));
    const float negSlip = std::max(0.0f, std::max(-snap.frontWheelSlip, -snap.rearWheelSlip));

    float leftTrig  = 0.0f;
    float rightTrig = 0.0f;

    if (rtEngaged && posSlip > kTriggerRumbleFromLongSlipThreshold) {
        rightTrig = Clamp01(
            (posSlip - kTriggerRumbleFromLongSlipThreshold) * kTriggerRumbleFromLongSlipScale);
    }
    if (ltEngaged && negSlip > kTriggerRumbleFromLongSlipThreshold) {
        leftTrig = Clamp01(
            (negSlip - kTriggerRumbleFromLongSlipThreshold) * kTriggerRumbleFromLongSlipScale);
    }

    // Gearshift pulse (`kTriggerRumbleOnGearShift = sqrt(0.20) ~= 0.4472f` for 50 ms @ XBSX +0x40).
    if (rtEngaged && nowMs < gearShiftUntil) {
        rightTrig = std::max(rightTrig, kTriggerRumbleOnGearShift);
    }

    *outLeftTrigger  = Clamp01(leftTrig * globalScale);
    *outRightTrigger = Clamp01(rightTrig * globalScale);
}

bool HasCachedWgiGamepadForSlot(uint32_t userIndex, ULONGLONG nowMs) noexcept {
    const uint32_t count = g_cachedGamepadCountAtomic.load(std::memory_order_acquire);
    return (userIndex < count) || (userIndex > 0U && count == 1U && !IsSlot0Connected(nowMs));
}

// Worker-thread execution of a single slot's WGI put_Vibration + one-time XInput zero handoff.
bool ExecuteWgiVibrationOnWorker(
    uint32_t userIndex,
    double lm,
    double rm,
    double lt,
    double rt,
    bool clearXInputOnce,
    ULONGLONG nowMs) noexcept {
    ABI::Windows::Gaming::Input::IGamepad* gamepad = AcquireWgiGamepadForSlot(userIndex, nowMs);
    if (gamepad == nullptr) {
        AcquireSRWLockExclusive(&g_vibCacheLock);
        g_vibCache[userIndex].xinputDirty = true;
        ReleaseSRWLockExclusive(&g_vibCacheLock);
        return false;
    }

    // Ensure XInput's legacy 2-motor state is zeroed once on WGI handoff so the
    // driver never blends stale XInput vibration with WGI GamepadVibration.
    const auto origSetState = g_origXInputSetState.load(std::memory_order_acquire);
    if (clearXInputOnce && origSetState != nullptr) {
        XInputVibration zeroVib{0, 0};
        (void)origSetState(userIndex, &zeroVib);
    }

    if (!g_enabled.load(std::memory_order_acquire)) {
        lm = 0.0;
        rm = 0.0;
        lt = 0.0;
        rt = 0.0;
    }

    ABI::Windows::Gaming::Input::GamepadVibration vib{};
    vib.LeftMotor    = lm;
    vib.RightMotor   = rm;
    vib.LeftTrigger  = lt;
    vib.RightTrigger = rt;

    HRESULT hr = gamepad->put_Vibration(vib);
    if (hr == CO_E_NOTINITIALIZED && EnsureThreadComInitialized()) {
        hr = gamepad->put_Vibration(vib);
    }
    gamepad->Release();

    if (FAILED(hr)) {
        g_gamepadsDirty.store(true, std::memory_order_release);
        g_cachedGamepadCountAtomic.store(0, std::memory_order_release);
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
    return true;
}

DWORD WINAPI WgiVibrationWorkerProc(LPVOID /*param*/) {
    ScopedComInit comGuard;
    (void)EnsureThreadComInitialized();

    // Perform an initial cache population on the worker thread so slot 0 is ready immediately.
    if (g_wgiReady.load(std::memory_order_acquire)) {
        if (ABI::Windows::Gaming::Input::IGamepad* pad = AcquireWgiGamepadForSlot(0, GetMonotonicTimeMs())) {
            pad->Release();
        }
    }

    while (!g_wgiWorkerStop.load(std::memory_order_acquire)) {
        const ULONGLONG nowMs = GetMonotonicTimeMs();

        if (g_wgiReady.load(std::memory_order_acquire)) {
            if (g_gamepadsDirty.load(std::memory_order_acquire) ||
                g_cachedGamepadCountAtomic.load(std::memory_order_acquire) == 0U) {
                if (ABI::Windows::Gaming::Input::IGamepad* pad = AcquireWgiGamepadForSlot(0, nowMs)) {
                    pad->Release();
                }
            }
        }

        DWORD waitMs = (g_cachedGamepadCountAtomic.load(std::memory_order_acquire) == 0U)
                           ? 1500U
                           : INFINITE;

        for (uint32_t slot = 0; slot < kMaxXInputUsers; ++slot) {
            if (g_wgiWorkerStop.load(std::memory_order_acquire)) {
                break;
            }

            bool doSend          = false;
            bool clearXInputOnce = false;
            double lm = 0.0, rm = 0.0, lt = 0.0, rt = 0.0;

            AcquireSRWLockExclusive(&g_vibCacheLock);
            PendingWgiVibration& pend = g_pendingVib[slot];
            PadVibrationCache& cache  = g_vibCache[slot];
            if (pend.hasPending) {
                lm = pend.leftMotor;
                rm = pend.rightMotor;
                lt = pend.leftTrigger;
                rt = pend.rightTrigger;
                const bool allZero = (lm == 0.0 && rm == 0.0 && lt == 0.0 && rt == 0.0);
                const bool wasZero = (cache.leftMotor == 0.0 && cache.rightMotor == 0.0 &&
                                      cache.leftTrigger == 0.0 && cache.rightTrigger == 0.0);
                const double maxDiff = std::max(
                    std::max(std::fabs(lm - cache.leftMotor), std::fabs(rm - cache.rightMotor)),
                    std::max(std::fabs(lt - cache.leftTrigger), std::fabs(rt - cache.rightTrigger)));
                const ULONGLONG elapsed =
                    (nowMs >= cache.lastSendMs) ? (nowMs - cache.lastSendMs) : kVibDedupKeepaliveMs;

                if (allZero && wasZero && !cache.xinputDirty) {
                    pend.hasPending = false;
                    pend.urgent     = false;
                } else if (!allZero && !cache.xinputDirty && maxDiff < 0.0035 &&
                           elapsed < kVibDedupKeepaliveMs) {
                    pend.hasPending = false;
                    pend.urgent     = false;
                } else if (!allZero && !pend.urgent && !cache.xinputDirty &&
                           maxDiff < 0.20 && elapsed < kWgiMinSendIntervalMs) {
                    // Coalesce continuous 60-240 Hz rumble onto a ~62.5 Hz cadence so Bluetooth/HID
                    // output queues never back up; stops and large impulses still fire immediately.
                    const DWORD remain = static_cast<DWORD>(kWgiMinSendIntervalMs - elapsed);
                    if (remain < waitMs) {
                        waitMs = (remain > 0U) ? remain : 1U;
                    }
                } else {
                    doSend          = true;
                    clearXInputOnce = cache.xinputDirty;
                    pend.hasPending = false;
                    pend.urgent     = false;
                }
            }
            ReleaseSRWLockExclusive(&g_vibCacheLock);

            if (doSend) {
                (void)ExecuteWgiVibrationOnWorker(slot, lm, rm, lt, rt, clearXInputOnce, nowMs);
            }
        }

        if (g_wgiWorkerStop.load(std::memory_order_acquire)) {
            break;
        }

        AcquireSRWLockShared(&g_wgiWorkerLock);
        HANDLE ev = g_wgiWorkerEvent;
        ReleaseSRWLockShared(&g_wgiWorkerLock);
        if (ev != nullptr) {
            (void)WaitForSingleObject(ev, waitMs);
        } else {
            break;
        }
    }

    g_wgiWorkerRunning.store(false, std::memory_order_release);
    return 0;
}

bool EnsureWgiWorkerStarted() noexcept {
    if (g_wgiWorkerRunning.load(std::memory_order_acquire)) {
        return true;
    }

    AcquireSRWLockExclusive(&g_wgiWorkerLock);
    if (g_wgiWorkerRunning.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_wgiWorkerLock);
        return true;
    }
    if (g_wgiWorkerEvent == nullptr) {
        g_wgiWorkerEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_wgiWorkerEvent == nullptr) {
            ReleaseSRWLockExclusive(&g_wgiWorkerLock);
            return false;
        }
    }
    g_wgiWorkerStop.store(false, std::memory_order_release);
    if (g_wgiWorkerThread != nullptr) {
        CloseHandle(g_wgiWorkerThread);
        g_wgiWorkerThread = nullptr;
    }
    HANDLE hThread = CreateThread(nullptr, 0, &WgiVibrationWorkerProc, nullptr, 0, nullptr);
    if (hThread == nullptr) {
        ReleaseSRWLockExclusive(&g_wgiWorkerLock);
        return false;
    }
    g_wgiWorkerThread = hThread;
    g_wgiWorkerRunning.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_wgiWorkerLock);
    return true;
}

// Enqueues unified 4-motor vibration onto the async WGI worker thread for userIndex.
// Returns true when WGI owns the controller (so redundant 2-motor XInputSetState calls
// are suppressed without blocking the main thread on WinRT COM / HID / Bluetooth I/O).
bool TryApplyWgiVibration(
    uint32_t userIndex,
    float leftMotor,
    float rightMotor,
    float leftTrigger,
    float rightTrigger,
    ULONGLONG nowMs) noexcept {
    if (userIndex >= kMaxXInputUsers || !g_wgiReady.load(std::memory_order_acquire)) {
        return false;
    }

    if (!g_wgiWorkerRunning.load(std::memory_order_acquire)) {
        if (!g_enabled.load(std::memory_order_acquire) || !EnsureWgiWorkerStarted()) {
            return false;
        }
    }

    if (!HasCachedWgiGamepadForSlot(userIndex, nowMs)) {
        if (g_gamepadsDirty.load(std::memory_order_acquire)) {
            WakeWgiWorker();
        }
        return false;
    }

    const double lm = static_cast<double>(Clamp01(leftMotor));
    const double rm = static_cast<double>(Clamp01(rightMotor));
    const double lt = static_cast<double>(Clamp01(leftTrigger));
    const double rt = static_cast<double>(Clamp01(rightTrigger));
    const bool allZero = (lm == 0.0 && rm == 0.0 && lt == 0.0 && rt == 0.0);

    bool shouldWake     = false;
    bool logFirstActive = false;

    {
        AcquireSRWLockExclusive(&g_vibCacheLock);
        PadVibrationCache& cache  = g_vibCache[userIndex];
        PendingWgiVibration& pend = g_pendingVib[userIndex];
        const bool wasZero = (cache.leftMotor == 0.0 && cache.rightMotor == 0.0 &&
                              cache.leftTrigger == 0.0 && cache.rightTrigger == 0.0);
        const bool pendNonZero = pend.hasPending &&
                                 (pend.leftMotor != 0.0 || pend.rightMotor != 0.0 ||
                                  pend.leftTrigger != 0.0 || pend.rightTrigger != 0.0);
        const double maxDiff = std::max(
            std::max(std::fabs(lm - cache.leftMotor), std::fabs(rm - cache.rightMotor)),
            std::max(std::fabs(lt - cache.leftTrigger), std::fabs(rt - cache.rightTrigger)));
        const ULONGLONG elapsed =
            (nowMs >= cache.lastSendMs) ? (nowMs - cache.lastSendMs) : kVibDedupKeepaliveMs;

        if (!cache.loggedActive && (lt > 0.01 || rt > 0.01)) {
            cache.loggedActive = true;
            logFirstActive     = true;
        }

        if (allZero && wasZero && !pendNonZero && !cache.xinputDirty) {
            pend.hasPending = false;
            pend.urgent     = false;
        } else {
            const bool needUpdate =
                allZero || cache.xinputDirty || maxDiff >= 0.0035 || elapsed >= kVibDedupKeepaliveMs;
            if (needUpdate) {
                const bool wasPending = pend.hasPending;
                pend.leftMotor    = lm;
                pend.rightMotor   = rm;
                pend.leftTrigger  = lt;
                pend.rightTrigger = rt;
                pend.hasPending   = true;
                if (allZero || maxDiff >= 0.20) {
                    pend.urgent = true;
                }
                // Wake immediately on first pending sample, stop transition, or sharp impulse;
                // otherwise the worker is already awake on its 16 ms coalescing timer.
                shouldWake = !wasPending || pend.urgent || cache.xinputDirty;
            }
        }
        ReleaseSRWLockExclusive(&g_vibCacheLock);
    }

    if (shouldWake) {
        WakeWgiWorker();
    }

    if (logFirstActive) {
        ru::log::Info(
            "ImpulseTriggers: WGI 4-motor vibration active on controller slot %u (LT=%.2f, RT=%.2f).",
            userIndex,
            lt,
            rt);
    }

    return true;
}

void ZeroAllWgiMotorsAndHandBackToXInput() noexcept {
    ScopedComInit comGuard;
    AcquireSRWLockExclusive(&g_telemetryLock);
    g_gearShiftPending   = false;
    g_gearShiftUntilTick = 0;
    ReleaseSRWLockExclusive(&g_telemetryLock);

    // Clear any queued non-zero samples so the worker cannot re-apply rumble after disable.
    AcquireSRWLockExclusive(&g_vibCacheLock);
    for (uint32_t slot = 0; slot < kMaxXInputUsers; ++slot) {
        g_pendingVib[slot] = PendingWgiVibration{};
    }
    ReleaseSRWLockExclusive(&g_vibCacheLock);

    if (g_wgiReady.load(std::memory_order_acquire)) {
        const ULONGLONG nowMs = GetMonotonicTimeMs();
        ABI::Windows::Gaming::Input::GamepadVibration zeroVib{0.0, 0.0, 0.0, 0.0};
        for (uint32_t slot = 0; slot < kMaxXInputUsers; ++slot) {
            ABI::Windows::Gaming::Input::IGamepad* pad = AcquireWgiGamepadForSlot(slot, nowMs);
            if (pad != nullptr) {
                (void)pad->put_Vibration(zeroVib);
                pad->Release();
            }
        }
    }

    AcquireSRWLockExclusive(&g_vibCacheLock);
    for (uint32_t slot = 0; slot < kMaxXInputUsers; ++slot) {
        PadVibrationCache& cache = g_vibCache[slot];
        cache.leftMotor    = 0.0;
        cache.rightMotor   = 0.0;
        cache.leftTrigger  = 0.0;
        cache.rightTrigger = 0.0;
        cache.lastSendMs   = 0;
        cache.xinputDirty  = true;
        g_pendingVib[slot] = PendingWgiVibration{};
    }
    ReleaseSRWLockExclusive(&g_vibCacheLock);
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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (*g_vehicleContinuousRumbleHook) {
        g_vehicleContinuousRumbleHook->call<void>(
            vehicleEntity,
            forwardSpeed,
            surfaceLow,
            surfaceHigh,
            longitudinalSlip,
            lateralSlip);
    }

    if (!g_enabled.load(std::memory_order_acquire) || ru::engine::IsSimulationPaused()) {
        return;
    }

    RawVehicleComponentProps props{};
    if (!ReadVehicleComponentPropsSeh(vehicleEntity, &props) || !props.valid) {
        return;
    }

    RawNativeTransmissionState trans{};
    ReadNativeTransmissionStateSeh(props.compPtr, &trans);
    if (trans.valid && !g_loggedNativeTrans.exchange(true, std::memory_order_acq_rel)) {
        ru::log::Info("ImpulseTriggers: native RaceVehicleTransmissionController FSM attached.");
    }

    const float sFL       = fb::SanitizeFinite(props.slipFL);
    const float sFR       = fb::SanitizeFinite(props.slipFR);
    const float sRL       = fb::SanitizeFinite(props.slipRL);
    const float sRR       = fb::SanitizeFinite(props.slipRR);
    const ULONGLONG nowMs = GetMonotonicTimeMs();

    AcquireSRWLockExclusive(&g_telemetryLock);
    const bool vehicleSwapped = (g_lastVehicleEntity != vehicleEntity);
    const bool wasStale =
        vehicleSwapped ||
        (g_latestTelemetryTick == 0) ||
        (nowMs > g_latestTelemetryTick && (nowMs - g_latestTelemetryTick) > kTelemetryStaleTimeoutMs);
    if (wasStale) {
        g_lastVehicleEntity  = vehicleEntity;
        g_prevShiftState     = trans.valid ? trans.shiftState : -1;
        g_gearShiftPending   = false;
        g_gearShiftUntilTick = 0;
    }

    g_latestTelemetry.frontWheelSlip = 0.5f * (sFL + sFR);
    g_latestTelemetry.rearWheelSlip  = 0.5f * (sRL + sRR);

    if (trans.valid) {
        const int32_t curState = trans.shiftState;
        if (!wasStale && g_prevShiftState >= kShiftStateOff) {
            const bool wasUpshifting =
                (g_prevShiftState >= kShiftStateUpShiftClutchOut &&
                 g_prevShiftState <= kShiftStateUpShiftClutchIn);
            const bool isUpshifting =
                (curState >= kShiftStateUpShiftClutchOut &&
                 curState <= kShiftStateUpShiftClutchIn);

            const bool wasDownshifting =
                (g_prevShiftState >= kShiftStateDownShiftClutchOut &&
                 g_prevShiftState <= kShiftStateDownShiftClutchIn);
            const bool isDownshifting =
                (curState >= kShiftStateDownShiftClutchOut &&
                 curState <= kShiftStateDownShiftClutchIn);

            const bool upshiftTriggered =
                !wasUpshifting && isUpshifting &&
                (trans.currentGear >= 2 || trans.targetGear >= 2);
            const bool downshiftTriggered =
                !wasDownshifting && isDownshifting &&
                trans.targetGear >= 2 &&
                ((g_prevShiftState != kShiftStateClutchHold) ||
                 (trans.currentGear >= 2 && trans.targetGear < trans.currentGear));

            if (upshiftTriggered || downshiftTriggered) {
                g_gearShiftPending      = true;
                g_gearShiftDetectedTick = nowMs;
            }
        }
        g_prevShiftState = curState;
    } else {
        g_prevShiftState = -1;
    }

    g_latestTelemetryTick = nowMs;
    ReleaseSRWLockExclusive(&g_telemetryLock);
}

void ClearTelemetryForSimulationPauseOnce() noexcept {
    if (!g_pauseTelemetryCleared.exchange(true, std::memory_order_acq_rel)) {
        AcquireSRWLockExclusive(&g_telemetryLock);
        g_latestTelemetry     = {};
        g_lastVehicleEntity   = nullptr;
        g_latestTelemetryTick = 0;
        g_prevShiftState      = -1;
        g_gearShiftPending    = false;
        g_gearShiftUntilTick  = 0;
        ReleaseSRWLockExclusive(&g_telemetryLock);
    }
}

DWORD __fastcall hkXInputPadUpdateRumble(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    auto callOrigUpdate = [&](void* padSelf) noexcept -> DWORD {
        // UI-01: XInputPad::updateRumble (0x14034D287/0x14034D299) multiplies [rcx+0x34/+0x38]
        // by 65535.0f into uint16_t without clamping; clamp to [0, 1] to prevent uint16 wrap.
        ClampXInputPadMotorFloatsSeh(padSelf);
        return *g_xinputPadUpdateRumbleHook
                   ? g_xinputPadUpdateRumbleHook->call<DWORD>(padSelf)
                   : ERROR_SUCCESS;
    };
    const auto origSetState = g_origXInputSetState.load(std::memory_order_acquire);

    const bool simPaused = ru::engine::IsSimulationPaused();
    const bool enabled   = g_enabled.load(std::memory_order_acquire);

    if (simPaused) {
        ClearTelemetryForSimulationPauseOnce();
    } else if (g_pauseTelemetryCleared.load(std::memory_order_relaxed)) {
        g_pauseTelemetryCleared.store(false, std::memory_order_release);
    }

    const ULONGLONG nowMs = GetMonotonicTimeMs();

    RawXInputPadFields pad{};
    const bool hasPad = ReadXInputPadFieldsSeh(self, &pad) && pad.valid;
    if (hasPad && pad.connectedSlotPlusOne != 0 && HasGamepadInputActivity(pad, nowMs)) {
        ru::display::NotifyGamepadActivity();
    }

    const bool windowFocused = ru::display::IsGameWindowForeground();
    const bool muteOnKeyboard =
        ru::display::IsKeyboardActiveInputDevice() && Config::Get().muteControllerRumbleOnKeyboard;
    const bool suppressRumble = simPaused || muteOnKeyboard || !windowFocused;
    if (!suppressRumble && hasPad && pad.connectedSlotPlusOne > 0 &&
        (pad.connectedSlotPlusOne - 1U) < kMaxXInputUsers) {
        g_pauseXInputSilenced[pad.connectedSlotPlusOne - 1U].store(false, std::memory_order_release);
    }

    if (!enabled) {
        if (suppressRumble && hasPad) {
            if (pad.connectedSlotPlusOne == 0) {
                return ERROR_SUCCESS;
            }
            const uint32_t userIndex = pad.connectedSlotPlusOne - 1U;
            if (userIndex == 0U) {
                g_slot0LastSeenMs.store(nowMs, std::memory_order_release);
                g_slot0Connected.store(true, std::memory_order_release);
            }
            if (userIndex < kMaxXInputUsers) {
                const bool firstSilence =
                    !g_pauseXInputSilenced[userIndex].exchange(true, std::memory_order_acq_rel);
                SyncXInputPadInternalStateSeh(self, /*zeroFloatChannels=*/true, 0, 0);
                if ((firstSilence || pad.leftMotorWord != 0 || pad.rightMotorWord != 0) &&
                    origSetState != nullptr) {
                    XInputVibration zeroVib{0, 0};
                    (void)origSetState(userIndex, &zeroVib);
                }
                return ERROR_SUCCESS;
            }
        }
        return callOrigUpdate(self);
    }

    const bool wgiAvailable =
        g_wgiReady.load(std::memory_order_acquire) || EnsureWinRtGamepadStaticsInitialized();

    if (!hasPad) {
        return callOrigUpdate(self);
    }

    if (pad.connectedSlotPlusOne == 0) {
        return ERROR_SUCCESS;
    }

    const uint32_t userIndex = pad.connectedSlotPlusOne - 1U;
    if (userIndex >= kMaxXInputUsers) {
        return callOrigUpdate(self);
    }

    if (userIndex == 0U) {
        g_slot0LastSeenMs.store(nowMs, std::memory_order_release);
        g_slot0Connected.store(true, std::memory_order_release);
    }

    const RawPadRumbleState globalState = ReadGlobalRumbleStateSeh();
    const bool allowRumble = !suppressRumble &&
                             (pad.deviceRumbleEnabled != 0) &&
                             globalState.padRumbleEnabled;

    float leftMotor    = 0.0f;
    float rightMotor   = 0.0f;
    float leftTrigger  = 0.0f;
    float rightTrigger = 0.0f;

    if (allowRumble) {
        leftMotor  = Clamp01(fb::SanitizeFinite(pad.leftLowMotor));
        rightMotor = Clamp01(fb::SanitizeFinite(pad.rightHighMotor));

        const float ltPull = static_cast<float>(pad.leftTriggerByte) * (1.0f / 255.0f);
        const float rtPull = static_cast<float>(pad.rightTriggerByte) * (1.0f / 255.0f);
        ComputeImpulseTriggerVibration(
            ltPull,
            rtPull,
            globalState.scale,
            nowMs,
            &leftTrigger,
            &rightTrigger);
    }

    if (wgiAvailable &&
        TryApplyWgiVibration(userIndex, leftMotor, rightMotor, leftTrigger, rightTrigger, nowMs)) {
        const WORD leftWord  = static_cast<WORD>(leftMotor * 65535.0f);
        const WORD rightWord = static_cast<WORD>(rightMotor * 65535.0f);
        SyncXInputPadInternalStateSeh(self, !allowRumble, leftWord, rightWord);
        return ERROR_SUCCESS;
    }

    if (suppressRumble) {
        const bool firstSilence =
            !g_pauseXInputSilenced[userIndex].exchange(true, std::memory_order_acq_rel);
        SyncXInputPadInternalStateSeh(self, /*zeroFloatChannels=*/true, 0, 0);
        if ((firstSilence || pad.leftMotorWord != 0 || pad.rightMotorWord != 0) &&
            origSetState != nullptr) {
            XInputVibration zeroVib{0, 0};
            (void)origSetState(userIndex, &zeroVib);
        }
        return ERROR_SUCCESS;
    }

    AcquireSRWLockExclusive(&g_vibCacheLock);
    g_vibCache[userIndex].xinputDirty = true;
    ReleaseSRWLockExclusive(&g_vibCacheLock);

    return callOrigUpdate(self);
}

// Intercepts NFS14.exe's XInputSetState IAT slot (0x1413AB148) so controller
// disconnects (0x14034379B), simulation pause, keyboard-active play, and
// XInputPad destruction/shutdown (0x1403419A5) cleanly zero all 4 WGI motors
// and XInput rumble before forwarding.
DWORD WINAPI hkXInputSetState(DWORD dwUserIndex, XInputVibration* pVibration) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    const auto origSetState = g_origXInputSetState.load(std::memory_order_acquire);

    const bool simPaused      = ru::engine::IsSimulationPaused();
    const bool windowFocused  = ru::display::IsGameWindowForeground();
    const bool muteOnKeyboard =
        ru::display::IsKeyboardActiveInputDevice() && Config::Get().muteControllerRumbleOnKeyboard;
    const bool suppressRumble = simPaused || muteOnKeyboard || !windowFocused;
    if (!g_enabled.load(std::memory_order_acquire)) {
        if (dwUserIndex < kMaxXInputUsers && pVibration != nullptr) {
            if (suppressRumble) {
                if (g_wgiReady.load(std::memory_order_acquire)) {
                    (void)TryApplyWgiVibration(dwUserIndex, 0.0f, 0.0f, 0.0f, 0.0f, GetMonotonicTimeMs());
                }
                XInputVibration zeroVib{0, 0};
                return origSetState ? origSetState(dwUserIndex, &zeroVib)
                                    : ERROR_SUCCESS;
            }
            if (pVibration->wLeftMotorSpeed == 0 &&
                pVibration->wRightMotorSpeed == 0 &&
                g_wgiReady.load(std::memory_order_acquire)) {
                (void)TryApplyWgiVibration(dwUserIndex, 0.0f, 0.0f, 0.0f, 0.0f, GetMonotonicTimeMs());
            }
        }
        return origSetState ? origSetState(dwUserIndex, pVibration)
                            : ERROR_DEVICE_NOT_CONNECTED;
    }

    if (dwUserIndex < kMaxXInputUsers && pVibration != nullptr) {
        const ULONGLONG nowMs = GetMonotonicTimeMs();
        if (suppressRumble || (pVibration->wLeftMotorSpeed == 0 && pVibration->wRightMotorSpeed == 0)) {
            (void)TryApplyWgiVibration(dwUserIndex, 0.0f, 0.0f, 0.0f, 0.0f, nowMs);
            XInputVibration zeroVib{0, 0};
            return origSetState ? origSetState(dwUserIndex, &zeroVib)
                                : ERROR_SUCCESS;
        }

        const RawPadRumbleState globalState = ReadGlobalRumbleStateSeh();
        if (!globalState.padRumbleEnabled) {
            (void)TryApplyWgiVibration(dwUserIndex, 0.0f, 0.0f, 0.0f, 0.0f, nowMs);
            XInputVibration zeroVib{0, 0};
            return origSetState ? origSetState(dwUserIndex, &zeroVib)
                                : ERROR_SUCCESS;
        }

        const float leftMotor  = static_cast<float>(pVibration->wLeftMotorSpeed) * (1.0f / 65535.0f);
        const float rightMotor = static_cast<float>(pVibration->wRightMotorSpeed) * (1.0f / 65535.0f);
        if (TryApplyWgiVibration(dwUserIndex, leftMotor, rightMotor, 0.0f, 0.0f, nowMs)) {
            return ERROR_SUCCESS;
        }

        AcquireSRWLockExclusive(&g_vibCacheLock);
        g_vibCache[dwUserIndex].xinputDirty = true;
        ReleaseSRWLockExclusive(&g_vibCacheLock);
    }

    return origSetState ? origSetState(dwUserIndex, pVibration)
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
    g_enabled.store(enableImpulseTriggers, std::memory_order_release);

    bool expectedInstalled = false;
    if (!g_installed.compare_exchange_strong(expectedInstalled, true, std::memory_order_acq_rel)) {
        if (enableImpulseTriggers) {
            (void)EnsureWinRtGamepadStaticsInitialized();
        }
        return;
    }

    if (!ru::mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Warn("ImpulseTriggers: host executable is not NFS14.exe v1.4.0.0 x64; skipping.");
        return;
    }

    if (!VerifyPdataBounds(kAddrXInputPadUpdateRumble, 0, true, "XInputPad::updateRumble") ||
        !VerifyPdataBounds(
            kAddrVehicleContinuousRumble,
            0x1407C7D9DULL,
            false,
            "ClientRaceVehicleEntity::setContinuousRumble") ||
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
            kAddrXInputSetStateThunk,
            kSigXInputSetStateThunk,
            sizeof(kSigXInputSetStateThunk),
            "XInputSetState_thunk")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool profileGetFloatOk =
        VerifyPdataBounds(
            kAddrProfileOptionGetFloat,
            kAddrProfileOptionGetFloatEnd,
            false,
            "ProfileOptionsCategory::getFloat") &&
        VerifyBytesMatch(
            kAddrProfileOptionGetFloat,
            kSigProfileOptionGetFloat,
            sizeof(kSigProfileOptionGetFloat),
            "ProfileOptionsCategory::getFloat");
    g_profileGetFloatVerified.store(profileGetFloatOk, std::memory_order_release);

    void* origXInputPtr = nullptr;
    if (ru::mem::IsMemoryReadable(kAddrXInputSetStateIatSlot, sizeof(void*))) {
        origXInputPtr = *reinterpret_cast<void* const*>(kAddrXInputSetStateIatSlot);
        g_origXInputSetState.store(reinterpret_cast<PfnXInputSetState>(origXInputPtr), std::memory_order_release);
    }
    const bool patchedIat = ru::mem::PatchVtableSlot(
        kAddrXInputSetStateIatSlot,
        reinterpret_cast<void*>(&hkXInputSetState),
        &origXInputPtr);
    if (patchedIat && origXInputPtr != nullptr) {
        g_origXInputSetState.store(reinterpret_cast<PfnXInputSetState>(origXInputPtr), std::memory_order_release);
    } else if (!patchedIat) {
        g_origXInputSetState.store(nullptr, std::memory_order_release);
    }
    g_iatPatched.store(patchedIat, std::memory_order_release);
    if (!patchedIat) {
        ru::log::Warn("ImpulseTriggers: failed to patch XInputSetState IAT slot @ 0x%llX.",
                      static_cast<unsigned long long>(kAddrXInputSetStateIatSlot));
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 100);
    if (!tx.AddInline(
            g_vehicleContinuousRumbleHook,
            kAddrVehicleContinuousRumble,
            reinterpret_cast<void*>(&hkVehicleContinuousRumble),
            "ClientRaceVehicleEntity::setContinuousRumble") ||
        !tx.AddInline(
            g_xinputPadUpdateRumbleHook,
            kAddrXInputPadUpdateRumble,
            reinterpret_cast<void*>(&hkXInputPadUpdateRumble),
            "XInputPad::updateRumble")) {
        g_enabled.store(false, std::memory_order_release);
        tx.Rollback();
        if (g_iatPatched.exchange(false, std::memory_order_acq_rel)) {
            if (const auto origSetState = g_origXInputSetState.load(std::memory_order_acquire)) {
                (void)ru::mem::PatchVtableSlot(
                    kAddrXInputSetStateIatSlot,
                    reinterpret_cast<void*>(origSetState),
                    nullptr);
            }
        }
        (void)ru::hooks::DrainActiveCalls(g_activeHookCalls, 100);
        g_origXInputSetState.store(nullptr, std::memory_order_release);
        g_installed.store(false, std::memory_order_release);
        ru::log::Error("ImpulseTriggers: aborted hook installation due to inline hook failure.");
        return;
    }
    tx.Commit();

    if (VerifyPdataBounds(kAddrPadRumbleAddStart, kAddrPadRumbleAddEnd, false, "PadRumble::addRumble") &&
        ru::mem::PatchBytesVerified(
            kAddrPadRumbleFloorLoad,
            kSigPadRumbleFloorLoad,
            kNopPadRumbleFloorLoad,
            sizeof(kSigPadRumbleFloorLoad),
            "PadRumble::addRumble(floor=0.0f)")) {
        g_padRumbleFloorPatched.store(true, std::memory_order_release);
        ru::log::Info("ImpulseTriggers: patched PadRumble::addRumble at 0x%llX to remove 10%% cross-motor floor.",
                      static_cast<unsigned long long>(kAddrPadRumbleFloorLoad));
    } else {
        ru::log::Warn("ImpulseTriggers: skipped PadRumble::addRumble floor patch due to .pdata/signature mismatch.");
    }

    if (!enableImpulseTriggers) {
        ru::log::Info("ImpulseTriggers: hooks armed in standby (EnableImpulseTriggers=false; ready for live toggle).");
        return;
    }

    if (!EnsureWinRtGamepadStaticsInitialized()) {
        return;
    }

    (void)EnsureWgiWorkerStarted();

    // Perform an initial pad query purely for diagnostic startup logging.
    ABI::Windows::Gaming::Input::IGamepad* initialPad =
        AcquireWgiGamepadForSlot(0, GetMonotonicTimeMs());
    if (initialPad != nullptr) {
        initialPad->Release();
        ru::log::Info(
            "ImpulseTriggers: installed Windows.Gaming.Input 4-motor Impulse Trigger support "
            "(slipScale=%.3f, shiftAmp=%.3f, shiftMs=%llu, WGI gamepad detected on slot 0).",
            kTriggerRumbleFromLongSlipScale,
            kTriggerRumbleOnGearShift,
            static_cast<unsigned long long>(kGearShiftPulseDurationMs));
    } else {
        ru::log::Info(
            "ImpulseTriggers: installed Windows.Gaming.Input 4-motor Impulse Trigger support "
            "(slipScale=%.3f, shiftAmp=%.3f, shiftMs=%llu, awaiting Xbox controller hot-plug).",
            kTriggerRumbleFromLongSlipScale,
            kTriggerRumbleOnGearShift,
            static_cast<unsigned long long>(kGearShiftPulseDurationMs));
    }
}

void SetImpulseTriggersEnabled(bool enabled) {
    const bool prev = g_enabled.exchange(enabled, std::memory_order_acq_rel);

    if (enabled) {
        if (!g_installed.load(std::memory_order_acquire) && ru::mem::IsExecutableUnpacked()) {
            InstallImpulseTriggerSupport(true);
            return;
        }
        if (EnsureWinRtGamepadStaticsInitialized()) {
            (void)EnsureWgiWorkerStarted();
        }
        if (!prev) {
            ru::log::Info("ImpulseTriggers: enabled at runtime.");
        }
    } else {
        if (prev) {
            ZeroAllWgiMotorsAndHandBackToXInput();
            ru::log::Info("ImpulseTriggers: disabled at runtime; zeroed WGI 4-motor vibration and handed back to XInput.");
        }
    }
}

void ShutdownImpulseTriggerSupport(bool inDllMain) {
    g_enabled.store(false, std::memory_order_release);

    const bool wasInstalled = g_installed.exchange(false, std::memory_order_acq_rel);
    if (!wasInstalled && !g_wgiReady.load(std::memory_order_acquire)) {
        return;
    }

    // 1. Restore NFS14.exe's XInputSetState IAT slot (0x1413AB148), PadRumble floor, and disable SafetyHooks first.
    if (g_padRumbleFloorPatched.exchange(false, std::memory_order_acq_rel)) {
        (void)ru::mem::PatchBytesVerified(
            kAddrPadRumbleFloorLoad,
            kNopPadRumbleFloorLoad,
            kSigPadRumbleFloorLoad,
            sizeof(kSigPadRumbleFloorLoad),
            "PadRumble::addRumble(restoreFloor=0.1f)");
    }
    if (g_iatPatched.exchange(false, std::memory_order_acq_rel)) {
        if (const auto origSetState = g_origXInputSetState.load(std::memory_order_acquire)) {
            (void)ru::mem::PatchVtableSlot(
                kAddrXInputSetStateIatSlot,
                reinterpret_cast<void*>(origSetState),
                nullptr);
        }
    }

    if (*g_xinputPadUpdateRumbleHook) {
        g_xinputPadUpdateRumbleHook->disable();
    }
    if (*g_vehicleContinuousRumbleHook) {
        g_vehicleContinuousRumbleHook->disable();
    }

    // Drain active hook calls BEFORE resetting trampolines and zeroing WGI motors.
    if (!inDllMain) {
        if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 100)) {
            g_origXInputSetState.store(nullptr, std::memory_order_release);
            if (*g_xinputPadUpdateRumbleHook) {
                g_xinputPadUpdateRumbleHook->reset();
            }
            if (*g_vehicleContinuousRumbleHook) {
                g_vehicleContinuousRumbleHook->reset();
            }
        } else {
            log::Warn("ImpulseTriggerFix: shutdown drain timed out; retaining disabled trampolines.");
        }
    }

    // 2. Skip WinRT / COM teardown and thread joins inside DllMain(DLL_PROCESS_DETACH) to avoid loader-lock deadlocks.
    if (inDllMain) {
        g_wgiWorkerStop.store(true, std::memory_order_release);
        WakeWgiWorker();
        g_wgiReady.store(false, std::memory_order_release);
        g_cachedGamepadCountAtomic.store(0, std::memory_order_release);
        g_slot0Connected.store(false, std::memory_order_release);
        return;
    }

    // 3. Stop the async WGI worker thread before zeroing motors and releasing COM refs.
    g_wgiWorkerStop.store(true, std::memory_order_release);
    WakeWgiWorker();
    HANDLE workerThread = nullptr;
    AcquireSRWLockExclusive(&g_wgiWorkerLock);
    workerThread      = g_wgiWorkerThread;
    g_wgiWorkerThread = nullptr;
    ReleaseSRWLockExclusive(&g_wgiWorkerLock);
    bool workerExited = true;
    if (workerThread != nullptr) {
        workerExited = (WaitForSingleObject(workerThread, 500U) == WAIT_OBJECT_0);
        CloseHandle(workerThread);
    }
    if (workerExited) {
        AcquireSRWLockExclusive(&g_wgiWorkerLock);
        if (g_wgiWorkerEvent != nullptr) {
            CloseHandle(g_wgiWorkerEvent);
            g_wgiWorkerEvent = nullptr;
        }
        ReleaseSRWLockExclusive(&g_wgiWorkerLock);
    }
    g_wgiWorkerRunning.store(false, std::memory_order_release);
    g_cachedGamepadCountAtomic.store(0, std::memory_order_release);

    // 4. Silence active WGI motors, then unregister hotplug handlers and release COM refs.
    ScopedComInit comGuard;
    ZeroAllWgiMotorsAndHandBackToXInput();

    ABI::Windows::Gaming::Input::IGamepadStatics* statics = nullptr;
    EventRegistrationToken addedToken{};
    EventRegistrationToken removedToken{};
    bool addedRegistered   = false;
    bool removedRegistered = false;
    ABI::Windows::Gaming::Input::IGamepad* cachedPads[kMaxXInputUsers]{};

    AcquireSRWLockExclusive(&g_wgiInitLock);
    g_wgiReady.store(false, std::memory_order_release);
    AcquireSRWLockExclusive(&g_wgiLock);
    statics                  = g_gamepadStatics;
    g_gamepadStatics         = nullptr;
    addedToken               = g_addedToken;
    removedToken             = g_removedToken;
    addedRegistered          = g_addedTokenRegistered;
    removedRegistered        = g_removedTokenRegistered;
    g_addedToken             = {};
    g_removedToken           = {};
    g_addedTokenRegistered   = false;
    g_removedTokenRegistered = false;
    for (uint32_t i = 0; i < kMaxXInputUsers; ++i) {
        cachedPads[i]       = g_cachedGamepads[i];
        g_cachedGamepads[i] = nullptr;
    }
    g_cachedGamepadCount = 0;
    g_lastEmptyPollTick  = 0;
    ReleaseSRWLockExclusive(&g_wgiLock);
    ReleaseSRWLockExclusive(&g_wgiInitLock);

    if (statics != nullptr) {
        if (addedRegistered) {
            (void)statics->remove_GamepadAdded(addedToken);
        }
        if (removedRegistered) {
            (void)statics->remove_GamepadRemoved(removedToken);
        }
    }
    for (uint32_t i = 0; i < kMaxXInputUsers; ++i) {
        if (cachedPads[i] != nullptr) {
            cachedPads[i]->Release();
        }
    }
    if (statics != nullptr) {
        statics->Release();
    }

    g_slot0Connected.store(false, std::memory_order_release);
    g_slot0LastSeenMs.store(0ULL, std::memory_order_release);
    g_pauseTelemetryCleared.store(false, std::memory_order_release);
    g_loggedNativeTrans.store(false, std::memory_order_release);
    for (auto& flag : g_pauseXInputSilenced) {
        flag.store(false, std::memory_order_release);
    }

    AcquireSRWLockExclusive(&g_telemetryLock);
    g_latestTelemetry       = {};
    g_lastVehicleEntity     = nullptr;
    g_latestTelemetryTick   = 0;
    g_prevShiftState        = -1;
    g_gearShiftPending      = false;
    g_gearShiftDetectedTick = 0;
    g_gearShiftUntilTick    = 0;
    ReleaseSRWLockExclusive(&g_telemetryLock);
}

} // namespace ru::input
