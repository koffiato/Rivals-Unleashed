// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <unknwn.h>
#include <windows.h>

namespace ru::display {

// Raw relative mouse snapshot accumulated from WM_INPUT / WndProc subclassing.
struct RawMouseState {
    int32_t  deltaX         = 0;
    int32_t  deltaY         = 0;
    int32_t  wheelDelta     = 0; // WHEEL_DELTA units (120 per notch)
    uint32_t buttons        = 0; // Live held mask: bit 0 = LMB, bit 1 = RMB, bit 2 = MMB
    uint32_t buttonsPressed = 0; // Latched down-edge mask consumed once per frame (never misses fast clicks)
    bool     hasRawInput    = false;
};

// Callback invoked right after DirectInput8 reads the live 256-byte keyboard array
// (DIK_* scancodes, bit 0x80 = pressed).
// Return true to zero the entire 256-byte state and buffered events returned to NFS14.exe;
// return false after optionally clearing specific keys in mutableGameKeys.
using KeyboardFilterCallback = bool (*)(const uint8_t rawKeys[256], uint8_t mutableGameKeys[256]) noexcept;

void ApplyEarlyDpiFix();
void InstallDisplayAndInputHooks();
void ShutdownDisplayAndInputHooks(bool inDllMain = false) noexcept;
void WrapDirectInput8Interface(const IID& riid, void** ppvOut);
void ApplyWindowAndVSyncConfig(uint32_t targetWidth = 0, uint32_t targetHeight = 0);

// Photo Mode keyboard & mouse input routing API
void SetKeyboardFilterCallback(KeyboardFilterCallback callback) noexcept;
bool GetRawKeyboardState(uint8_t outKeys[256]) noexcept;
RawMouseState ConsumeRawMouseState() noexcept;
void SetMouseInputSuppressed(bool suppressed) noexcept;

// Active input device tracking (keyboard vs gamepad) for rumble suppression
void NotifyGamepadActivity() noexcept;
bool IsKeyboardActiveInputDevice() noexcept;

// Returns true when the game window is active, non-minimized, and owns Win32 foreground focus.
bool IsGameWindowForeground() noexcept;

} // namespace ru::display
