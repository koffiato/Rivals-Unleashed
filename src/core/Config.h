// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>

namespace ru {

struct Config {
    int maxFps = -1;             // -1 = display refresh rate, 0 = unlimited, >=30 = custom FPS cap
    int vsync = -1;              // -1 = game default, 0 = force off, 1 = force on
    bool enableVehicleAndCamera = true;
    bool enableHelicoptersAndProjectiles = true;
    bool enableUIAndHud = true;
    bool fixDriverAnimation = true;
    bool fixEngineAudio = true;
    bool borderlessFullscreen = true;
    bool fixHighDpiScaling = true;
    bool fixKeyboardInput = true;
    bool enableImpulseTriggers = true;
    bool skipServerShutdownPopups = true;
    bool skipIntro = false;
    bool skippableIntro = true;
    bool fastLoading = true;
    bool debugLog = false;
    bool hangWatchdog = true;

    static const Config& Get();
    static bool Load(const std::filesystem::path& iniPath);
};

} // namespace ru
