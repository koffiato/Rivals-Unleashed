// SPDX-License-Identifier: MIT
#include "input/RawInputFix.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::input {
namespace {

// Win32RawKeyboard (vtable 0x141453670, ctor 0x140340EA0, WndProc 0x14034D4F0):
// NFS14.exe reads PC keyboard input via WM_INPUT (RIM_TYPEKEYBOARD) into [self + 0x1A8],
// and vt[1] (0x14034A7B0, 51B leaf routine bounded by 0xCC at 0x14034A7AF / 0x14034A7E3)
// latches [self + 0x1A8] -> [self + 0xA8] when pollOnly (r8b) == 0 on Client::updateInput
// (30 Hz while driving; bit 0 = held, bit 1 = wentDown, bit 2 = wentUp).
constexpr uintptr_t kVtableWin32RawKeyboard   = 0x141453670ULL;
constexpr uintptr_t kAddrRawKeyboardUpdate    = 0x14034A7B0ULL;
constexpr uintptr_t kAddrRawKeyboardUpdateEnd = 0x14034A7E3ULL;

// Win32RawKeyboard::wndProc (.pdata 0x14034D4F0..0x14034D8C9):
// Key-up writes `pending[dik] = 4`, wiping bit 1 (wentDown) on taps shorter than 1 sample interval.
constexpr uintptr_t kAddrRawKbWndProcStart      = 0x14034D4F0ULL;
constexpr uintptr_t kAddrRawKbWndProcEnd        = 0x14034D8C9ULL;
constexpr uintptr_t kAddrRawKbKeyUpPauseSite    = 0x14034D74DULL; // mov byte [rbx+0x26D], 4 (7B)
constexpr uintptr_t kAddrRawKbKeyUpPauseResume  = 0x14034D754ULL; // jmp 0x14034D796
constexpr uintptr_t kAddrRawKbKeyUpSite         = 0x14034D78EULL; // mov byte [rdx+rbx+0x1A8], 4 (8B)
constexpr uintptr_t kAddrRawKbKeyUpResume       = 0x14034D796ULL; // mov r8, [rbp-0x48]

// Win32RawMouse::wndProc (.pdata 0x14034D91E..0x14034E276):
// Contiguous 5-button up/down block (0x14034DA8D..0x14034DB0A) uses the same `mov [rsi+0x10C+i], 4` bug.
constexpr uintptr_t kAddrRawMouseWndProcStart   = 0x14034D91EULL;
constexpr uintptr_t kAddrRawMouseWndProcEnd     = 0x14034E276ULL;
constexpr uintptr_t kAddrRawMouseButtonsSite    = 0x14034DA8DULL; // movzx eax, byte [rbp-0x15]
constexpr uintptr_t kAddrRawMouseButtonsResume  = 0x14034DB0AULL; // mov ecx, 0x400 (wheel test; expects ax = usButtonFlags)

// XInputPad::isConnected (.pdata 0x140347B90..0x140347BFA):
// Polls XInputGetCapabilities on every disconnected slot unconditionally and re-polls
// XInputGetCapabilities on already-connected slots on every call.
constexpr uintptr_t kAddrXInputPadIsConnected    = 0x140347B90ULL;
constexpr uintptr_t kAddrXInputPadIsConnectedEnd = 0x140347BFAULL;

// XInputPad::read (chained .pdata entry chunk 0x14034A510..0x14034A571):
// Divides 1.0f / dt without guarding dt > 0, turning dt == 0 into NaN -> sticks clamped to -32768.
// Also unconditionally polls XInputGetCapabilities when [this+0x0C] == 0.
constexpr uintptr_t kAddrXInputPadRead          = 0x14034A510ULL;
constexpr uintptr_t kAddrXInputPadReadEnd       = 0x14034A571ULL;
constexpr uint64_t  kXInputDisconnectedBackoffMs = 2000ULL;

// Verified NFS14.exe v1.4.0.0 x64 .rdata IAT slots for XGamepad.dll.
// XGamepad.dll wraps legacy 2013 ControllerManager.dll (\\.\XboxGIP client).
// On Windows 10/11, CreateFileW succeeds against inbox xboxgip.sys (skipping the 666 ms
// failure sleep), DeviceIoControl(0x40001C10) fails immediately, and the thread loops with
// zero sleep (~378k syscalls/s, 1 full CPU core) while never finding a controller.
constexpr uintptr_t kIatXGamepadTerminate  = 0x1413AB118ULL;
constexpr uintptr_t kIatXGamepadGetList    = 0x1413AB120ULL;
constexpr uintptr_t kIatXGamepadRelease    = 0x1413AB128ULL;
constexpr uintptr_t kIatXGamepadInitialize = 0x1413AB130ULL;

struct EmptyXGamepadVector {
    void* begin = nullptr;
    void* end   = nullptr;
    void* cap   = nullptr;
};
static_assert(sizeof(EmptyXGamepadVector) == 24u);

using FnXGamepadInit    = uint8_t(__fastcall*)();
using FnXGamepadTerm    = void(__fastcall*)();
using FnXGamepadGet     = void*(__fastcall*)();
using FnXGamepadRelease = void(__fastcall*)(void*);


static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
std::atomic<bool>                g_installed{false};
std::atomic<uint32_t>            g_activeInputCalls{0};
ru::NoDestruct<SafetyHookInline> g_rawKeyboardUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_xinputPadIsConnectedHook{};
ru::NoDestruct<SafetyHookInline> g_xinputPadReadHook{};
ru::NoDestruct<SafetyHookMid>    g_rawKbKeyUpPauseMidHook{};
ru::NoDestruct<SafetyHookMid>    g_rawKbKeyUpMidHook{};
ru::NoDestruct<SafetyHookMid>    g_rawMouseButtonsMidHook{};
bool g_rawKeyboardUpdateHooked  = false;
bool g_rawInputTapHooksInstalled = false;
bool g_xinputPadIsConnectedHooked = false;
bool g_xinputPadReadHooked       = false;
bool g_xgamepadBypassed          = false;

EmptyXGamepadVector            g_emptyXGamepadVec{};
std::atomic<FnXGamepadRelease> g_origXGamepadRelease{nullptr};

bool IsPointerInsideModule(HMODULE mod, uintptr_t addr) noexcept {
    if (!mod || addr == 0u) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    return ru::mem::IsRangeWithin(addr, 1u, base, base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage));
}

uint8_t __fastcall Hooked_InitializeXGamepad() noexcept {
    return 0u;
}

void __fastcall Hooked_TerminateXGamepad() noexcept {
}

void* __fastcall Hooked_GetGamepads() noexcept {
    return &g_emptyXGamepadVec;
}

void __fastcall Hooked_ReleaseGamepads(void* vec) noexcept {
    if (vec == nullptr || vec == &g_emptyXGamepadVec) {
        return;
    }
    if (const FnXGamepadRelease orig = g_origXGamepadRelease.load(std::memory_order_acquire)) {
        orig(vec);
    }
}

struct XInputSlotPollState {
    std::atomic<uint64_t> lastProbeTickMs{0u};
    std::atomic<uint32_t> lastProbeDeviceGen{0xFFFFFFFFu};
    std::atomic<bool>     verifiedConnected{false};
};
std::array<XInputSlotPollState, 4> g_xinputSlotPollState{};
std::atomic<uint32_t>              g_inputDeviceChangeGen{1u};

bool InstallInlineHookStartDisabled(
    void* target,
    void* detour,
    ru::NoDestruct<SafetyHookInline>& outHook) noexcept {
    if (!target || !detour) {
        return false;
    }
    return ru::hooks::InstallInlineHook(outHook, reinterpret_cast<uintptr_t>(target), detour, "RawInputFix");
}

SRWLOCK                             g_kbStateLock = SRWLOCK_INIT;
uint8_t                             g_rawKeyboardKeys[256]{};
uint8_t                             g_maskedRawKeys[256]{};
std::atomic<bool>                   g_hasRawKeyboardState{false};
std::atomic<KeyboardFilterCallback> g_keyboardFilterCallback{nullptr};
std::atomic<bool>                   g_suppressBufferedKeyboard{false};
std::atomic<bool>     g_mouseInputSuppressed{false};
std::atomic<bool>     g_pendingRegisterRawMouse{false};
std::atomic<bool>     g_sawRawMouseInput{false};
std::atomic<bool>     g_sawRawMouseWheel{false};
std::atomic<bool>     g_sawRawMouseButtons{false};
std::atomic<int32_t>  g_mouseDeltaX{0};
std::atomic<int32_t>  g_mouseDeltaY{0};
std::atomic<int32_t>  g_mouseWheelDelta{0};
std::atomic<uint32_t> g_mouseButtons{0};
std::atomic<uint32_t> g_mouseButtonsPressed{0};

void ClearCachedInputOnFocusLoss() noexcept {
    AcquireSRWLockExclusive(&g_kbStateLock);
    std::memset(g_rawKeyboardKeys, 0, sizeof(g_rawKeyboardKeys));
    std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
    ReleaseSRWLockExclusive(&g_kbStateLock);
    g_hasRawKeyboardState.store(false, std::memory_order_release);
    g_mouseButtons.store(0u, std::memory_order_release);
    g_mouseButtonsPressed.store(0u, std::memory_order_release);
    g_mouseDeltaX.store(0, std::memory_order_relaxed);
    g_mouseDeltaY.store(0, std::memory_order_relaxed);
    g_mouseWheelDelta.store(0, std::memory_order_relaxed);
}

bool ReadRawKeyboardFrameSeh(const void* rawKb, uint8_t outFrame[256]) noexcept {
    if (!rawKb || !outFrame) {
        return false;
    }
    __try {
        const auto* src = static_cast<const uint8_t*>(rawKb) + 0xA8;
        std::memcpy(outFrame, src, 256u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void WriteRawKeyboardFrameSeh(void* rawKb, const uint8_t inFrame[256]) noexcept {
    if (!rawKb || !inFrame) {
        return;
    }
    __try {
        auto* dst = static_cast<uint8_t*>(rawKb) + 0xA8;
        std::memcpy(dst, inFrame, 256u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hooked_RawKeyboardUpdate(void* self, float dt, uint8_t skipFlag) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (*g_rawKeyboardUpdateHook) {
        g_rawKeyboardUpdateHook->call<void>(self, dt, skipFlag);
    }
    if (!self || skipFlag != 0u) {
        return;
    }

    uint8_t frameKeys[256]{};
    if (!ReadRawKeyboardFrameSeh(self, frameKeys)) {
        return;
    }

    bool promotedFastTap = false;
    for (size_t i = 0; i < 256u; ++i) {
        // Key pressed and released inside one sample interval (wentDown | wentUp, held == 0).
        // Promote bit 0 (isDown) on this single latched snapshot so gameplay concepts (which poll
        // isDown via InputConcept::getLevel) observe sub-33 ms taps; pending[i] is already 0.
        if ((frameKeys[i] & 0x07u) == 0x06u) {
            frameKeys[i] |= 0x01u;
            promotedFastTap = true;
        }
    }

    uint8_t rawSnapshot[256]{};
    uint8_t mutableGameKeys[256]{};
    bool anyKeyActivity = false;
    for (size_t i = 0; i < 256u; ++i) {
        if ((frameKeys[i] & 0x03u) != 0u) {
            rawSnapshot[i]     = 0x80u;
            mutableGameKeys[i] = 0x80u;
            if (i != 0u) {
                anyKeyActivity = true;
            }
        }
    }

    if (anyKeyActivity) {
                ru::state::NotifyKeyboardActivity();
    }

    AcquireSRWLockExclusive(&g_kbStateLock);
    std::memcpy(g_rawKeyboardKeys, rawSnapshot, 256u);
    ReleaseSRWLockExclusive(&g_kbStateLock);
    g_hasRawKeyboardState.store(true, std::memory_order_release);

    if (const KeyboardFilterCallback cb = g_keyboardFilterCallback.load(std::memory_order_acquire)) {
        const bool suppressAll = cb(rawSnapshot, mutableGameKeys);
        g_suppressBufferedKeyboard.store(suppressAll, std::memory_order_release);
        if (suppressAll) {
            std::memset(frameKeys, 0, 256u);
            AcquireSRWLockExclusive(&g_kbStateLock);
            std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
            ReleaseSRWLockExclusive(&g_kbStateLock);
            WriteRawKeyboardFrameSeh(self, frameKeys);
        } else {
            bool modified = false;
            AcquireSRWLockExclusive(&g_kbStateLock);
            for (size_t i = 0; i < 256u; ++i) {
                if (rawSnapshot[i] != 0u && mutableGameKeys[i] == 0u) {
                    frameKeys[i]       = 0u;
                    g_maskedRawKeys[i] = 1u;
                    modified           = true;
                } else if (rawSnapshot[i] == 0u && g_maskedRawKeys[i] != 0u) {
                    g_maskedRawKeys[i] = 0u;
                    if (frameKeys[i] != 0u) {
                        frameKeys[i] = 0u;
                        modified     = true;
                    }
                }
            }
            ReleaseSRWLockExclusive(&g_kbStateLock);
            if (modified || promotedFastTap) {
                WriteRawKeyboardFrameSeh(self, frameKeys);
            }
        }
    } else {
        g_suppressBufferedKeyboard.store(false, std::memory_order_release);
        AcquireSRWLockExclusive(&g_kbStateLock);
        std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
        ReleaseSRWLockExclusive(&g_kbStateLock);
        if (promotedFastTap) {
            WriteRawKeyboardFrameSeh(self, frameKeys);
        }
    }
}

void PreserveWentDownOnRelease(uintptr_t byteAddr) noexcept {
    uint8_t cur = 0u;
    if (ru::seh::SafeReadU8(byteAddr, cur)) {
        (void)ru::seh::SafeWriteU8(byteAddr, static_cast<uint8_t>((cur & 0x02u) | 0x04u));
    }
}

void OnRawKbKeyUpPauseMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    PreserveWentDownOnRelease(ctx.rbx + 0x26DULL);
    ctx.rip = kAddrRawKbKeyUpPauseResume;
}

void OnRawKbKeyUpMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (ctx.rdx < 256ULL) {
        PreserveWentDownOnRelease(ctx.rbx + ctx.rdx + 0x1A8ULL);
    }
    ctx.rip = kAddrRawKbKeyUpResume;
}


void OnRawMouseButtonsMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    uint8_t lo = 0u;
    uint8_t hi = 0u;
    if (!ru::seh::SafeReadU8(ctx.rbp - 0x15ULL, lo) ||
        !ru::seh::SafeReadU8(ctx.rbp - 0x14ULL, hi)) {
        return;
    }
    const uint16_t flags = static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8u));
    for (uint32_t i = 0u; i < 5u; ++i) {
        const uint16_t downMask = static_cast<uint16_t>(1u << (i * 2u));
        const uint16_t upMask   = static_cast<uint16_t>(1u << (i * 2u + 1u));
        if ((flags & (downMask | upMask)) == 0u) {
            continue;
        }
        const uintptr_t btnAddr = ctx.rsi + 0x10CULL + i;
        uint8_t cur = 0u;
        if (ru::seh::SafeReadU8(btnAddr, cur)) {
            if ((flags & downMask) != 0u) {
                cur = static_cast<uint8_t>(cur | 0x03u);
            }
            if ((flags & upMask) != 0u) {
                cur = static_cast<uint8_t>((cur & 0x02u) | 0x04u);
            }
            (void)ru::seh::SafeWriteU8(btnAddr, cur);
        }
    }
    ctx.rax = flags;
    ctx.rip = kAddrRawMouseButtonsResume;
}

bool ShouldProbeDisconnectedXInputSlot(uint32_t slot, uint64_t nowMs, uint32_t devGen) noexcept {
    if (slot >= g_xinputSlotPollState.size()) {
        return true;
    }
    auto& state = g_xinputSlotPollState[slot];
    const uint32_t lastGen = state.lastProbeDeviceGen.load(std::memory_order_acquire);
    const uint64_t lastMs  = state.lastProbeTickMs.load(std::memory_order_acquire);
    if (lastGen == devGen && nowMs >= lastMs && (nowMs - lastMs) < kXInputDisconnectedBackoffMs) {
        return false;
    }
    state.lastProbeTickMs.store(nowMs, std::memory_order_release);
    state.lastProbeDeviceGen.store(devGen, std::memory_order_release);
    return true;
}

uint8_t __fastcall Hooked_XInputPadIsConnected(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (!*g_xinputPadIsConnectedHook) {
        return 0u;
    }
    if (!self) {
        return g_xinputPadIsConnectedHook->call<uint8_t>(self);
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(self);
    uint32_t slot = 0u;
    uint32_t handle = 0u;
    if (ru::seh::SafeReadU32(base + 0x08ULL, slot) &&
        ru::seh::SafeReadU32(base + 0x0CULL, handle) &&
        slot < g_xinputSlotPollState.size()) {
        auto& state = g_xinputSlotPollState[slot];
        const uint32_t devGen = g_inputDeviceChangeGen.load(std::memory_order_acquire);

        if (handle != 0u) {
            if (state.verifiedConnected.load(std::memory_order_acquire) &&
                state.lastProbeDeviceGen.load(std::memory_order_acquire) == devGen) {
                return 1u;
            }
            const uint8_t ok = g_xinputPadIsConnectedHook->call<uint8_t>(self);
            state.verifiedConnected.store(ok != 0u, std::memory_order_release);
            state.lastProbeDeviceGen.store(devGen, std::memory_order_release);
            state.lastProbeTickMs.store(GetTickCount64(), std::memory_order_release);
            return ok;
        }

        state.verifiedConnected.store(false, std::memory_order_release);
        if (!ShouldProbeDisconnectedXInputSlot(slot, GetTickCount64(), devGen)) {
            return 0u;
        }
        const uint8_t ok = g_xinputPadIsConnectedHook->call<uint8_t>(self);
        state.verifiedConnected.store(ok != 0u, std::memory_order_release);
        return ok;
    }

    return g_xinputPadIsConnectedHook->call<uint8_t>(self);
}

void __fastcall Hooked_XInputPadRead(void* self, float dt, uint8_t pollOnly) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeInputCalls);
    if (!std::isfinite(dt) || dt < 1e-4f) {
        dt = 1.0f / 30.0f;
    }
    if (!*g_xinputPadReadHook) {
        return;
    }

    uint32_t slot = 0xFFFFFFFFu;
    uint32_t oldHandle = 0u;
    bool hasSlotInfo = false;
    if (self) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(self);
        if (ru::seh::SafeReadU32(base + 0x08ULL, slot) &&
            ru::seh::SafeReadU32(base + 0x0CULL, oldHandle) &&
            slot < g_xinputSlotPollState.size()) {
            hasSlotInfo = true;
            if (oldHandle == 0u) {
                g_xinputSlotPollState[slot].verifiedConnected.store(false, std::memory_order_release);
                const uint32_t devGen = g_inputDeviceChangeGen.load(std::memory_order_acquire);
                if (!ShouldProbeDisconnectedXInputSlot(slot, GetTickCount64(), devGen)) {
                    return;
                }
            }
        }
    }

    g_xinputPadReadHook->call<void>(self, dt, pollOnly);

    if (hasSlotInfo) {
        uint32_t newHandle = 0u;
        if (ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(self) + 0x0CULL, newHandle)) {
            auto& state = g_xinputSlotPollState[slot];
            state.verifiedConnected.store(newHandle != 0u, std::memory_order_release);
            if (oldHandle != 0u && newHandle == 0u) {
                state.lastProbeTickMs.store(GetTickCount64(), std::memory_order_release);
                state.lastProbeDeviceGen.store(
                    g_inputDeviceChangeGen.load(std::memory_order_acquire),
                    std::memory_order_release);
            }
        }
    }
}


void EnsureRawMouseRegisteredOnOwnerThread(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    UINT deviceCount = 0;
    if (GetRegisteredRawInputDevices(nullptr, &deviceCount, sizeof(RAWINPUTDEVICE)) == 0 && deviceCount > 0 && deviceCount <= 32) {
        RAWINPUTDEVICE existing[32]{};
        UINT fetched = deviceCount;
        if (GetRegisteredRawInputDevices(existing, &fetched, sizeof(RAWINPUTDEVICE)) != static_cast<UINT>(-1)) {
            for (UINT i = 0; i < fetched; ++i) {
                if (existing[i].usUsagePage == 0x01 && existing[i].usUsage == 0x02 &&
                    (existing[i].hwndTarget == hwnd || existing[i].hwndTarget == nullptr)) {
                    return; // Mouse raw input already registered for this window
                }
            }
        }
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage     = 0x02; // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags     = 0;
    rid.hwndTarget  = hwnd;
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        ru::log::Debug("RawInputFix: Registered mouse Raw Input on game HWND 0x%p for Photo Mode.", static_cast<void*>(hwnd));
    }
}

ru::events::WndProcResult RawInputWndProcObserver(void* rawHwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam) {
    ru::events::WndProcResult res{};
    const auto hwnd = static_cast<HWND>(rawHwnd);
    if (!hwnd) {
        return res;
    }

    if (g_pendingRegisterRawMouse.exchange(false, std::memory_order_acq_rel)) {
        EnsureRawMouseRegisteredOnOwnerThread(hwnd);
    }

    const bool suppressed = g_mouseInputSuppressed.load(std::memory_order_acquire);

    switch (msg) {
        case WM_INPUT: {
            UINT size = 0;
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) == 0 &&
                size > 0 && size <= 128) {
                alignas(8) uint8_t buf[128]{};
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size) {
                    const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
                    if (raw->header.dwType == RIM_TYPEMOUSE) {
                        const RAWMOUSE& m = raw->data.mouse;
                        if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                            if (m.lLastX != 0) {
                                g_mouseDeltaX.fetch_add(static_cast<int32_t>(m.lLastX), std::memory_order_relaxed);
                            }
                            if (m.lLastY != 0) {
                                g_mouseDeltaY.fetch_add(static_cast<int32_t>(m.lLastY), std::memory_order_relaxed);
                            }
                            g_sawRawMouseInput.store(true, std::memory_order_release);
                        }
                        if (m.usButtonFlags != 0) {
                            constexpr uint32_t kRawBtnMask =
                                RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP |
                                RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP |
                                RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_UP;
                            if ((m.usButtonFlags & kRawBtnMask) != 0) {
                                g_sawRawMouseButtons.store(true, std::memory_order_release);
                                uint32_t btns    = g_mouseButtons.load(std::memory_order_relaxed);
                                uint32_t pressed = 0u;
                                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN)   { btns |= 0x1u; pressed |= 0x1u; }
                                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP)     { btns &= ~0x1u; }
                                if (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)  { btns |= 0x2u; pressed |= 0x2u; }
                                if (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_UP)    { btns &= ~0x2u; }
                                if (m.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_DOWN) { btns |= 0x4u; pressed |= 0x4u; }
                                if (m.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_UP)   { btns &= ~0x4u; }
                                g_mouseButtons.store(btns, std::memory_order_release);
                                if (pressed != 0u) {
                                    g_mouseButtonsPressed.fetch_or(pressed, std::memory_order_release);
                                }
                            }
                            if (m.usButtonFlags & RI_MOUSE_WHEEL) {
                                const int16_t wheel = static_cast<int16_t>(m.usButtonData);
                                g_mouseWheelDelta.fetch_add(static_cast<int32_t>(wheel), std::memory_order_relaxed);
                                g_sawRawMouseWheel.store(true, std::memory_order_release);
                            }
                        }
                        if (suppressed) {
                            res.handled = true;
                            res.lresult = (IsWindowUnicode(hwnd) != FALSE)
                                              ? DefWindowProcW(hwnd, msg, wParam, lParam)
                                              : DefWindowProcA(hwnd, msg, wParam, lParam);
                            return res;
                        }
                    }
                }
            }
            break;
        }
        case WM_LBUTTONDOWN:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_or(0x1u, std::memory_order_release);
                g_mouseButtonsPressed.fetch_or(0x1u, std::memory_order_release);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        case WM_LBUTTONUP:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_and(~0x1u, std::memory_order_release);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        case WM_RBUTTONDOWN:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_or(0x2u, std::memory_order_release);
                g_mouseButtonsPressed.fetch_or(0x2u, std::memory_order_release);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        case WM_RBUTTONUP:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_and(~0x2u, std::memory_order_release);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        case WM_MBUTTONDOWN:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_or(0x4u, std::memory_order_release);
                g_mouseButtonsPressed.fetch_or(0x4u, std::memory_order_release);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        case WM_MBUTTONUP:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_and(~0x4u, std::memory_order_release);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        case WM_MOUSEWHEEL: {
            if (!g_sawRawMouseWheel.load(std::memory_order_acquire)) {
                const int16_t wheel = static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wParam));
                g_mouseWheelDelta.fetch_add(static_cast<int32_t>(wheel), std::memory_order_relaxed);
            }
            if (suppressed) { res.handled = true; res.lresult = 0; return res; }
            break;
        }
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR:
            if (g_suppressBufferedKeyboard.load(std::memory_order_acquire)) {
                res.handled = true;
                res.lresult = 0;
                return res;
            }
            break;
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
            if (g_suppressBufferedKeyboard.load(std::memory_order_acquire) && wParam != VK_F4) {
                res.handled = true;
                res.lresult = 0;
                return res;
            }
            break;
        case WM_DEVICECHANGE:
            g_inputDeviceChangeGen.fetch_add(1u, std::memory_order_acq_rel);
            break;
        case WM_KILLFOCUS:
            ClearCachedInputOnFocusLoss();
            break;
        case WM_ACTIVATEAPP:
            if (wParam == FALSE) {
                ClearCachedInputOnFocusLoss();
            }
            break;
        default:
            break;
    }
    return res;
}

} // namespace

void InstallRawInputFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterWndProcObserver(&RawInputWndProcObserver);
    // Hook Win32RawKeyboard::update (0x14034A7B0, vtable 0x141453670 slot 1) so Photo Mode
    // receives live Raw Input keyboard state, masks its toggle key, and suppresses gameplay keys
    // cleanly while active (NFS14.exe uses WM_INPUT RIM_TYPEKEYBOARD rather than DirectInput8
    // GetDeviceState for PC keyboard polling).
    if (!g_rawKeyboardUpdateHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigRawKeyboardUpdate[16] = {
            0x45, 0x84, 0xC0, 0x75, 0x2C, 0x48, 0x8D, 0x81,
            0xA8, 0x01, 0x00, 0x00, 0xBA, 0x00, 0x01, 0x00,
        };
        const bool vtableOk =
            ru::mem::IsMemoryReadable(kVtableWin32RawKeyboard + 0x08ULL, sizeof(uintptr_t)) &&
            (*reinterpret_cast<const uintptr_t*>(kVtableWin32RawKeyboard + 0x08ULL) == kAddrRawKeyboardUpdate);
        const bool leafBoundsOk =
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdate - 1ULL, 1u) &&
            (*reinterpret_cast<const uint8_t*>(kAddrRawKeyboardUpdate - 1ULL) == 0xCCu) &&
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdateEnd, 1u) &&
            (*reinterpret_cast<const uint8_t*>(kAddrRawKeyboardUpdateEnd) == 0xCCu);
        const bool prologOk =
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdate, sizeof(kSigRawKeyboardUpdate)) &&
            (std::memcmp(
                 reinterpret_cast<const void*>(kAddrRawKeyboardUpdate),
                 kSigRawKeyboardUpdate,
                 sizeof(kSigRawKeyboardUpdate)) == 0);
        if (vtableOk && leafBoundsOk && prologOk) {
            if (InstallInlineHookStartDisabled(
                    reinterpret_cast<void*>(kAddrRawKeyboardUpdate),
                    reinterpret_cast<void*>(&Hooked_RawKeyboardUpdate),
                    g_rawKeyboardUpdateHook)) {
                g_rawKeyboardUpdateHooked = true;
                ru::log::Info("RawInputFix: Hooked Win32RawKeyboard::update at 0x%llX.",
                              static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
            } else {
                ru::log::Warn("RawInputFix: Failed to hook Win32RawKeyboard::update at 0x%llX.",
                              static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
            }
        } else {
            ru::log::Warn("RawInputFix: Signature/vtable mismatch at Win32RawKeyboard::update (0x%llX); skipping hook.",
                          static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
        }
    }

    // Preserve bit 1 (wentDown) on key-up and mouse button-up inside Win32RawKeyboard::wndProc
    // (0x14034D74D, 0x14034D78E) and Win32RawMouse::wndProc (0x14034DA8D..0x14034DB0A) so fast
    // taps shorter than one 33.3 ms sample window are not dropped.
    if (!g_rawInputTapHooksInstalled && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigRawKbKeyUpPause[9] = {
            0xC6, 0x83, 0x6D, 0x02, 0x00, 0x00, 0x04, 0xEB, 0x40,
        };
        static constexpr uint8_t kSigRawKbKeyUp[8] = {
            0xC6, 0x84, 0x1A, 0xA8, 0x01, 0x00, 0x00, 0x04,
        };
        static constexpr uint8_t kSigRawMouseButtons[10] = {
            0x0F, 0xB6, 0x45, 0xEB, 0xA8, 0x01, 0x74, 0x07, 0x80, 0x8E,
        };
        static constexpr uint8_t kSigRawMouseResume[5] = {
            0xB9, 0x00, 0x04, 0x00, 0x00,
        };

        const bool kbPdataOk = ru::hooks::VerifyFunctionPdata(
            kAddrRawKbWndProcStart, kAddrRawKbWndProcEnd, "Win32RawKeyboard::wndProc", true);
        const bool mousePdataOk = ru::hooks::VerifyFunctionPdata(
            kAddrRawMouseWndProcStart, kAddrRawMouseWndProcEnd, "Win32RawMouse::wndProc", true);
        const bool mouseResumeOk =
            ru::mem::IsMemoryReadable(kAddrRawMouseButtonsResume, sizeof(kSigRawMouseResume)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrRawMouseButtonsResume),
                kSigRawMouseResume,
                sizeof(kSigRawMouseResume)) == 0;

        if (kbPdataOk && mousePdataOk && mouseResumeOk) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeInputCalls, 200);
            if (tx.AddMidVerified(
                    g_rawKbKeyUpPauseMidHook,
                    kAddrRawKbKeyUpPauseSite,
                    kSigRawKbKeyUpPause,
                    sizeof(kSigRawKbKeyUpPause),
                    &OnRawKbKeyUpPauseMid,
                    "Win32RawKeyboard::wndProc Pause key-up") &&
                tx.AddMidVerified(
                    g_rawKbKeyUpMidHook,
                    kAddrRawKbKeyUpSite,
                    kSigRawKbKeyUp,
                    sizeof(kSigRawKbKeyUp),
                    &OnRawKbKeyUpMid,
                    "Win32RawKeyboard::wndProc DIK key-up") &&
                tx.AddMidVerified(
                    g_rawMouseButtonsMidHook,
                    kAddrRawMouseButtonsSite,
                    kSigRawMouseButtons,
                    sizeof(kSigRawMouseButtons),
                    &OnRawMouseButtonsMid,
                    "Win32RawMouse::wndProc button-up")) {
                tx.Commit();
                g_rawInputTapHooksInstalled = true;
                ru::log::Info("RawInputFix: Installed raw keyboard/mouse fast-tap preservation hooks.");
            } else {
                tx.Rollback();
                ru::log::Warn("RawInputFix: Failed to install raw keyboard/mouse fast-tap preservation hooks.");
            }
        } else {
            ru::log::Warn("RawInputFix: .pdata or signature mismatch for raw keyboard/mouse tap hooks; skipping.");
        }
    }

    // Gate XInputPad::isConnected (0x140347B90) to skip redundant XInputGetCapabilities probes
    // on disconnected slots (until WM_DEVICECHANGE or 2s backoff) and already-connected slots.
    if (!g_xinputPadIsConnectedHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigXInputPadIsConnected[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
            0xEC, 0x20, 0x33, 0xFF, 0x48, 0x8B, 0xD9, 0x39,
        };
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeInputCalls, 200);
        if (tx.AddInlineVerified(
                g_xinputPadIsConnectedHook,
                kAddrXInputPadIsConnected,
                kAddrXInputPadIsConnectedEnd,
                kSigXInputPadIsConnected,
                sizeof(kSigXInputPadIsConnected),
                reinterpret_cast<void*>(&Hooked_XInputPadIsConnected),
                "XInputPad::isConnected",
                true)) {
            tx.Commit();
            g_xinputPadIsConnectedHooked = true;
            ru::log::Info("RawInputFix: Hooked XInputPad::isConnected at 0x%llX (WM_DEVICECHANGE + 2s disconnected backoff).",
                          static_cast<unsigned long long>(kAddrXInputPadIsConnected));
        } else {
            tx.Rollback();
            ru::log::Warn("RawInputFix: Failed to hook XInputPad::isConnected at 0x%llX.",
                          static_cast<unsigned long long>(kAddrXInputPadIsConnected));
        }
    }

    // Guard XInputPad::read (0x14034A510) against dt <= 0 before 1.0f / dt so zero-dt calls
    // never produce NaN and slam stick axes to -32768 / triggers to 0, and gate disconnected probes.
    if (!g_xinputPadReadHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigXInputPadRead[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
            0xEC, 0x60, 0x0F, 0x29, 0x7C, 0x24, 0x40, 0x48,
        };
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeInputCalls, 200);
        if (tx.AddInlineVerified(
                g_xinputPadReadHook,
                kAddrXInputPadRead,
                kAddrXInputPadReadEnd,
                kSigXInputPadRead,
                sizeof(kSigXInputPadRead),
                reinterpret_cast<void*>(&Hooked_XInputPadRead),
                "XInputPad::read",
                true)) {
            tx.Commit();
            g_xinputPadReadHooked = true;
            ru::log::Info("RawInputFix: Hooked XInputPad::read at 0x%llX (zero-dt NaN guard).",
                          static_cast<unsigned long long>(kAddrXInputPadRead));
        } else {
            tx.Rollback();
            ru::log::Warn("RawInputFix: Failed to hook XInputPad::read at 0x%llX.",
                          static_cast<unsigned long long>(kAddrXInputPadRead));
        }
    }

    // Bypass legacy XGamepad.dll / ControllerManager.dll XboxGIP backend via IAT slots.
    if (!g_xgamepadBypassed && ru::mem::IsMainExecutableRivalsX64()) {
        HMODULE hXGamepad = GetModuleHandleW(L"XGamepad.dll");
        uintptr_t pInit = 0;
        uintptr_t pTerm = 0;
        uintptr_t pGet  = 0;
        uintptr_t pRel  = 0;
        if (hXGamepad != nullptr &&
            ru::seh::SafeReadPtr(kIatXGamepadInitialize, pInit) && IsPointerInsideModule(hXGamepad, pInit) &&
            ru::seh::SafeReadPtr(kIatXGamepadTerminate, pTerm) && IsPointerInsideModule(hXGamepad, pTerm) &&
            ru::seh::SafeReadPtr(kIatXGamepadGetList, pGet) && IsPointerInsideModule(hXGamepad, pGet) &&
            ru::seh::SafeReadPtr(kIatXGamepadRelease, pRel) && IsPointerInsideModule(hXGamepad, pRel)) {
            g_origXGamepadRelease.store(reinterpret_cast<FnXGamepadRelease>(pRel), std::memory_order_release);
            void* origInit = nullptr;
            void* origTerm = nullptr;
            void* origGet  = nullptr;
            void* origRel  = nullptr;

            ru::hooks::HookTransaction tx;
            const bool ok =
                tx.AddVtablePatch(kIatXGamepadInitialize, reinterpret_cast<void*>(&Hooked_InitializeXGamepad), &origInit, "XGamepad::InitializeXGamepad") &&
                tx.AddVtablePatch(kIatXGamepadTerminate, reinterpret_cast<void*>(&Hooked_TerminateXGamepad), &origTerm, "XGamepad::TerminateXGamepad") &&
                tx.AddVtablePatch(kIatXGamepadGetList, reinterpret_cast<void*>(&Hooked_GetGamepads), &origGet, "XGamepad::GetGamepads") &&
                tx.AddVtablePatch(kIatXGamepadRelease, reinterpret_cast<void*>(&Hooked_ReleaseGamepads), &origRel, "XGamepad::ReleaseGamepads");
            if (ok) {
                tx.Commit();
                if (origRel != nullptr) {
                    g_origXGamepadRelease.store(reinterpret_cast<FnXGamepadRelease>(origRel), std::memory_order_release);
                }
                g_xgamepadBypassed = true;
                ru::log::Info("RawInputFix: Bypassed legacy XGamepad/ControllerManager XboxGIP backend (4/4 IAT hooks armed).");
            } else {
                tx.Rollback();
                g_origXGamepadRelease.store(nullptr, std::memory_order_release);
                ru::log::Warn("RawInputFix: Failed to bypass XGamepad.dll IAT slots; rolled back.");
            }
        }
    }
}

void SetKeyboardFilterCallback(KeyboardFilterCallback callback) noexcept {
    g_keyboardFilterCallback.store(callback, std::memory_order_release);
    if (callback == nullptr) {
        g_suppressBufferedKeyboard.store(false, std::memory_order_release);
    }
}

bool GetRawKeyboardState(uint8_t outKeys[256]) noexcept {
    if (!outKeys) {
        return false;
    }
    if (!g_hasRawKeyboardState.load(std::memory_order_acquire)) {
        std::memset(outKeys, 0, 256u);
        return false;
    }
    AcquireSRWLockShared(&g_kbStateLock);
    std::memcpy(outKeys, g_rawKeyboardKeys, 256u);
    ReleaseSRWLockShared(&g_kbStateLock);
    return true;
}

RawMouseState ConsumeRawMouseState() noexcept {
    RawMouseState state{};
    state.deltaX         = g_mouseDeltaX.exchange(0, std::memory_order_acq_rel);
    state.deltaY         = g_mouseDeltaY.exchange(0, std::memory_order_acq_rel);
    state.wheelDelta     = g_mouseWheelDelta.exchange(0, std::memory_order_acq_rel);
    state.buttons        = g_mouseButtons.load(std::memory_order_acquire);
    state.buttonsPressed = g_mouseButtonsPressed.exchange(0u, std::memory_order_acq_rel);
    state.hasRawInput    = g_sawRawMouseInput.load(std::memory_order_acquire);
    return state;
}

void SetMouseInputSuppressed(bool suppressed) noexcept {
    const bool prev = g_mouseInputSuppressed.exchange(suppressed, std::memory_order_acq_rel);
    // Reset accumulated deltas on mode edge so no stale movement leaps on entry or exit.
    if (prev != suppressed) {
        g_mouseDeltaX.store(0, std::memory_order_relaxed);
        g_mouseDeltaY.store(0, std::memory_order_relaxed);
        g_mouseWheelDelta.store(0, std::memory_order_relaxed);
        g_mouseButtonsPressed.store(0u, std::memory_order_release);
    }
    if (suppressed) {
        if (const auto hwnd = static_cast<HWND>(ru::state::GetGameWindowHwnd())) {
            if (!g_sawRawMouseInput.load(std::memory_order_acquire)) {
                g_pendingRegisterRawMouse.store(true, std::memory_order_release);
                PostMessageW(hwnd, WM_NULL, 0, 0);
            }
        }
    }
}

} // namespace ru::input
