// SPDX-License-Identifier: MIT
#pragma once

#include "core/Logger.h"

#include <filesystem>

namespace ru {

using LogLevel = log::LogLevel;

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

enum class ReflexMode : int {
    Off = 0,
    On = 1,
    Boost = 2,
};

enum class TonemapperMode : int {
    Default = 0, // Vanilla Frostbite tonemapper (FilmicNeutral)
    AgX = 1,     // AgX (Troy Sobotka inset/outset + analytic log2 sigmoid)
    GT7 = 2,     // Gran Turismo 7 (Rec.2020 GTToneMappingCurveV2)
};

enum class AmbientOcclusionMode : int {
    Default = 0,  // Use in-game stock Ambient Occlusion tier (Off / SSAO / HBAO)
    HbaoFull = 1, // Full-resolution Frostbite HBAO (HbaoHalfResEnable = 0)
    Vbao = 2,     // Cosine-Weighted Visibility Bitmask AO + Jimenez multi-bounce
};

enum class LightingQualityMode : int {
    Default = 0,   // Use in-game stock Lighting Quality tier (Low / Medium / High / Ultra)
    Unleashed = 1, // 3072 D24S8 CSM (350m), 1024 D24S8 spot shadows, real 0.533 deg sun-disc PCSS
};

enum class ReflectionQualityMode : int {
    Default = 0,   // Use in-game stock Reflection Quality tier (Low / Medium / High / Ultra)
    Unleashed = 1, // 1024x1024 DynamicEnvmap cubemap (stock envmap shadowmap)
};

struct Config {
    int maxFps = -1;             // -1 = display refresh rate, 0 = unlimited, >=30 = custom FPS cap
    int vsync = -1;              // -1 = game default, 0 = force off, 1 = force on
    bool antiLag2 = true;        // AMD Radeon Anti-Lag 2 DX11 (auto-gated behind driver detection)
    ReflexMode nvidiaReflex = ReflexMode::On; // NVIDIA Reflex DX11 (Off / On / Boost, auto-gated behind NVIDIA GPU + driver support)
    int masterVolume = 100;      // 0..100 overall EAAudioCore DacAmplitude percentage
    AudioSpeakersMode speakers = AudioSpeakersMode::Stereo;
    WindowMode windowMode = WindowMode::Borderless;
    bool useFlipModel = true;
    AntiAliasingMode antiAliasing = AntiAliasingMode::SMAA;
    int resolutionScale = 100;
    AmbientOcclusionMode ambientOcclusion = AmbientOcclusionMode::Default;
    LightingQualityMode lightingQuality = LightingQualityMode::Default;
    ReflectionQualityMode reflectionQuality = ReflectionQualityMode::Default;
    TonemapperMode tonemapper = TonemapperMode::Default;
    bool enableImpulseTriggers = true;
    bool muteControllerRumbleOnKeyboard = true;
    int stickDeadzone = 22; // 0..30 percent (vanilla default 22%; 0 = no deadzone)
    bool skipServerShutdownPopups = true;
    char blazeRedirector[256]{}; // Empty = stock/system hosts; set hostname or IPv4 to forward Blaze hosts inside NFS14.exe
    bool skipIntro = false;
    bool singlePlayerPause = true;
    bool enableDiscordRichPresence = true;
    bool enablePhotoMode = true;
    int photoModeKeyboardKey = 0x3C;   // DirectInput8 DIK scancode (default 0x3C = F2; 1..254, excluding Esc 0x01)
    int photoModeCaptureScale = 0;     // 0 = Current Render Scale, 1 = 150%, 2 = 200%
    bool photoModeCropToGuide = true;
    float photoModeMouseSensitivity = 1.0f; // 0.1..5.0 multiplier for Photo Mode mouse look
    LogLevel logLevel = LogLevel::Info;     // Off / Error / Warn / Info / Debug (default Info)
    bool hangWatchdog = true;

    static Config Get();
    static Config GetShippedDefaults();
    static void SetIniPath(const std::filesystem::path& iniPath);
    static void Update(const Config& updated);
    static bool IsSinglePlayerPauseEnabled() noexcept;
    static void SetSinglePlayerPauseEnabled(bool enabled) noexcept;
    static void FlushLoadDiagnostics() noexcept;
    static bool Load(const std::filesystem::path& iniPath);
    static bool Save();
};

} // namespace ru
