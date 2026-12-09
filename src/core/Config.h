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
    Headphones = 1, // EAAudioCore Dac mode 6 (64-tap SADIE II D1 Planar-7.1 binaural virtual surround)
    Surround51 = 2, // EAAudioCore Dac mode 3 (8ch -> 6ch 5.1 surround)
    Surround71 = 3, // EAAudioCore Dac mode 4 (discrete 8ch 7.1 surround)
};

struct Config {
    int maxFps = -1;             // -1 = display refresh rate, 0 = unlimited, >=30 = custom FPS cap
    int vsync = -1;              // -1 = game default, 0 = force off, 1 = force on
    bool antiLag2 = true;        // AMD Radeon Anti-Lag 2 DX11 (auto-gated behind driver detection)
    bool enableVehicleAndCamera = true;
    bool enableHelicoptersAndProjectiles = true;
    bool enableUIAndHud = true;
    bool fixDriverAnimation = true;
    bool fixEngineAudio = true;
    bool fixHeadphoneBinaural = true;
    int masterVolume = 100;      // 0..100 overall EAAudioCore DacAmplitude percentage
    AudioSpeakersMode speakers = AudioSpeakersMode::Stereo;
    WindowMode windowMode = WindowMode::Borderless;
    bool useFlipModel = true;
    AntiAliasingMode antiAliasing = AntiAliasingMode::SMAA;
    int resolutionScale = 100;
    bool hbaoFull = false;
    bool fixHighDpiScaling = true;
    bool fixKeyboardInput = true;
    bool enableImpulseTriggers = true;
    bool muteControllerRumbleOnKeyboard = true;
    int stickDeadzone = 22; // 0..30 percent (vanilla default 22%; 0 = no deadzone)
    bool skipServerShutdownPopups = true;
    bool skipIntro = false;
    bool skippableIntro = true;
    bool fastLoading = true;
    bool singlePlayerPause = true;
    bool enableDiscordRichPresence = true;
    char discordClientId[32]{};
    bool enablePhotoMode = true;
    int photoModeKeyboardKey = 0x3C;   // DirectInput8 DIK scancode (default 0x3C = F2; 1..254, excluding Esc 0x01)
    int photoModeControllerButton = 0; // 0 = L3 (unbound in vanilla), 1 = R3 (NFS 2015), 2 = Off
    int photoModeCaptureScale = 0;     // 0 = Current Render Scale, 1 = 150%, 2 = 200%
    bool photoModeCropToGuide = false;
    float photoModeMouseSensitivity = 1.0f; // 0.1..5.0 multiplier for Photo Mode mouse look
    bool debugLog = false;
    bool hangWatchdog = true;

    static Config Get();
    static Config GetShippedDefaults();
    static void SetIniPath(const std::filesystem::path& iniPath);
    static void Update(const Config& updated);
    static bool IsSinglePlayerPauseEnabled() noexcept;
    static void SetSinglePlayerPauseEnabled(bool enabled) noexcept;
    static bool Load(const std::filesystem::path& iniPath);
    static bool Save();
};

} // namespace ru
