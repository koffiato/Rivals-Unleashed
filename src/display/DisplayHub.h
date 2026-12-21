// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::display {

// Applies Per-Monitor DPI Awareness V2 before any game window is created.
void ApplyEarlyDpiFix();

// Installs DXGI factory/swapchain hooks, 3-way window mode state machine,
// and WndProc subclass dispatching to registered observers and clean-exit hooks.
void InstallDisplayHub();

// Immediately applies current window mode / VSync / target resolution configuration.
void ApplyWindowAndVSyncConfig(uint32_t targetWidth = 0, uint32_t targetHeight = 0);

} // namespace ru::display
