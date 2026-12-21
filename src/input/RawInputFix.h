// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::input {

using KeyboardFilterCallback = bool (*)(const uint8_t rawKeys[256], uint8_t mutableGameKeys[256]) noexcept;

struct RawMouseState {
    int32_t  deltaX = 0;
    int32_t  deltaY = 0;
    int32_t  wheelDelta = 0;
    uint32_t buttons = 0;        // Bit 0=LMB, Bit 1=RMB, Bit 2=MMB (currently held)
    uint32_t buttonsPressed = 0; // Bit 0=LMB, Bit 1=RMB, Bit 2=MMB (pressed since last consume)
    bool     hasRawInput = false;
};

// Installs Raw Input keyboard/mouse hooks, XInput disconnect backoff + NaN guard,
// and registers the WndProc observer for Photo Mode raw mouse and focus handling.
void InstallRawInputFix();

void SetKeyboardFilterCallback(KeyboardFilterCallback callback) noexcept;
bool GetRawKeyboardState(uint8_t outKeys[256]) noexcept;
RawMouseState ConsumeRawMouseState() noexcept;
void SetMouseInputSuppressed(bool suppressed) noexcept;

} // namespace ru::input
