// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>

namespace ru {

enum class WindowMode : int {
    Windowed = 0,
    Borderless = 1,
    Fullscreen = 2,
};

enum class AntiAliasingMode : int {
    None = 0,       // PostProcessAAMode_None (0)
    FxaaLow = 1,    // PostProcessAAMode_FxaaLow (1) - INI power-user option
    FxaaMedium = 2, // PostProcessAAMode_FxaaMedium (2) - INI power-user option
    FXAA = 3,       // PostProcessAAMode_FxaaHigh (3)
    SMAA = 4,       // PostProcessAAMode_Smaa1x (4)
};

struct Config {
    int maxFps = -1;             // -1 = display refresh rate, 0 = unlimited, >=30 = custom FPS cap
    int vsync = -1;              // -1 = game default, 0 = force off, 1 = force on
    bool enableVehicleAndCamera = true;
    bool enableHelicoptersAndProjectiles = true;
    bool enableUIAndHud = true;
    bool fixDriverAnimation = true;
    bool fixEngineAudio = true;
    bool borderlessFullscreen = true;
    WindowMode windowMode = WindowMode::Borderless;
    AntiAliasingMode antiAliasing = AntiAliasingMode::SMAA;
    int resolutionScale = 100;
    bool fixHighDpiScaling = true;
    bool fixKeyboardInput = true;
    bool enableImpulseTriggers = true;
    bool skipServerShutdownPopups = true;
    bool skipIntro = false;
    bool skippableIntro = true;
    bool fastLoading = true;
    bool debugLog = false;
    bool hangWatchdog = true;

    static Config Get();
    static Config GetShippedDefaults();
    static void SetIniPath(const std::filesystem::path& iniPath);
    static void Update(const Config& updated);
    static bool Load(const std::filesystem::path& iniPath);
    static bool Save();
};

} // namespace ru
