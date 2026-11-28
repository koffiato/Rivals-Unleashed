// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>

namespace ru {

struct Config {
    int maxFps = 165;            // 0 = uncapped, >0 = cap (if >0 && <30, clamp to 30)
    int vsync = 0;               // -1 = game default, 0 = force off, 1 = force on
    bool enableVehicleAndCamera = true;
    bool enableHelicoptersAndProjectiles = true;
    bool enableUIAndHud = true;
    bool fixDriverAnimation = true;
    bool fixEngineAudio = true;
    bool borderlessFullscreen = true;
    bool fixHighDpiScaling = true;
    bool fixKeyboardInput = true;
    bool debugLog = false;
    bool hangWatchdog = true;

    static const Config& Get();
    static bool Load(const std::filesystem::path& iniPath);
};

} // namespace ru
