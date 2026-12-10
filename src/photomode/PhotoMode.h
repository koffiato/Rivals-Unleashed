// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::photomode {

// Per-frame edge-triggered & continuous input snapshot forwarded to Phase 3 Native UI.
struct UiInputSnapshot {
    bool  navUp         = false;
    bool  navDown       = false;
    bool  navLeft       = false;
    bool  navRight      = false;
    bool  tabPrev       = false;
    bool  tabNext       = false;
    bool  accept        = false;
    bool  cancel        = false;
    bool  toggleUi      = false;
    bool  toggleDrawer  = false;
    bool  shutter       = false;
    bool  toggleCamMode = false;
    bool  togglePause   = false;
    float sliderDelta   = 0.0f; // legacy field (always 0.0f; sliders use discrete step/repeat via navLeft/navRight)
    bool  usingGamepad  = false;
};

// Installs Photo Mode input hooks (XInputGetState IAT 0x1413AB150, InputCache::getLevel 0x14028AB50),
// keyboard/mouse routing callbacks, and camera override callback.
void InstallPhotoMode() noexcept;

// Cleanly exits Photo Mode if active, restores all hooks/IAT slots, and drains active hook calls.
void ShutdownPhotoMode() noexcept;

// Fast lock-free state query.
bool IsPhotoModeActive() noexcept;

} // namespace ru::photomode
