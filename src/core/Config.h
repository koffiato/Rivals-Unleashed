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
    SmaaT2x = 5,    // PostProcessAAMode_SmaaT2x (5) with FP32 depth reprojection + YCoCg 3x3 clamp
};

enum class AudioSpeakersMode : int {
    Stereo = 0,     // EAAudioCore Dac mode 1 (ITU 8ch -> 2ch stereo matrix downmix)
    Headphones = 1, // EAAudioCore Dac mode 6 (48-tap HRIR binaural virtual surround)
    Surround51 = 2, // EAAudioCore Dac mode 3 (8ch -> 6ch 5.1 surround)
    Surround71 = 3, // EAAudioCore Dac mode 4 (discrete 8ch 7.1 surround)
};

struct Config {
    int maxFps = -1;             // -1 = display refresh rate, 0 = unlimited, >=30 = custom FPS cap
    int vsync = -1;              // -1 = game default, 0 = force off, 1 = force on
    bool enableVehicleAndCamera = true;
    bool enableHelicoptersAndProjectiles = true;
    bool enableUIAndHud = true;
    bool fixDriverAnimation = true;
    bool fixEngineAudio = true;
    bool fixHeadphoneBinaural = true;
    bool fixHeadphoneDryBypass = true;
    bool fixLfeEffectsRouting = true;
    int masterVolume = 100;      // 0..100 overall EAAudioCore DacAmplitude percentage
    AudioSpeakersMode speakers = AudioSpeakersMode::Stereo;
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
    bool singlePlayerPause = true;
    bool debugLog = false;
    bool hangWatchdog = true;

    static Config Get();
    static Config GetShippedDefaults();
    static void SetIniPath(const std::filesystem::path& iniPath);
    static void Update(const Config& updated);
    static bool IsSinglePlayerPauseEnabled() noexcept;
    static void SetSinglePlayerPauseEnabled(bool enabled) noexcept;
    static bool IsHeadphoneBinauralEnabled() noexcept;
    static bool IsHeadphoneDryBypassEnabled() noexcept;
    static bool IsLfeEffectsRoutingEnabled() noexcept;
    static bool Load(const std::filesystem::path& iniPath);
    static bool Save();
};

} // namespace ru
