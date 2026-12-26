// SPDX-License-Identifier: MIT
#pragma once

#include "core/Logger.h"

#include <algorithm>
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
    Fxaa = 3,       // PostProcessAAMode_FxaaHigh (3)
    Smaa = 4,       // PostProcessAAMode_Smaa1x (4)
    SmaaT2x = 5,    // PostProcessAAMode_SmaaT2x (5) with FP32 depth reprojection + temporal clamp
    Fsr3 = 6,       // AMD FidelityFX Super Resolution 3.x (DX12 bridge)
    Fsr4 = 7,       // AMD FidelityFX Super Resolution 4.x (DX12 bridge)
};

constexpr bool IsFidelityFxTemporalUpscaler(AntiAliasingMode mode) noexcept {
    return mode == AntiAliasingMode::Fsr3 ||
           mode == AntiAliasingMode::Fsr4;
}

constexpr int GetMinManualResolutionScale(AntiAliasingMode /*mode*/) noexcept {
    return 50;
}

constexpr bool IsConditionalFsr1Mode(AntiAliasingMode mode) noexcept {
    return mode == AntiAliasingMode::SmaaT2x;
}

enum class UpscalerPreset : uint8_t {
    NativeAA = 0,         // 100% (1.00x)
    Quality = 1,          //  67% (1.50x)
    Balanced = 2,         //  59% (1.70x)
    Performance = 3,      //  50% (2.00x)
    UltraPerformance = 4, //  33% (3.00x)
};

constexpr float GetUpscalerPresetRatio(UpscalerPreset preset) noexcept {
    switch (preset) {
    case UpscalerPreset::NativeAA:         return 1.0f;
    case UpscalerPreset::Quality:          return 1.5f;
    case UpscalerPreset::Balanced:         return 1.7f;
    case UpscalerPreset::Performance:      return 2.0f;
    case UpscalerPreset::UltraPerformance: return 3.0f;
    default:                               return 1.0f;
    }
}

constexpr float GetUpscalerPresetScaleFactor(UpscalerPreset preset) noexcept {
    switch (preset) {
    case UpscalerPreset::NativeAA:         return 1.0f;
    case UpscalerPreset::Quality:          return 1.0f / 1.5f;
    case UpscalerPreset::Balanced:         return 1.0f / 1.7f;
    case UpscalerPreset::Performance:      return 0.5f;
    case UpscalerPreset::UltraPerformance: return 1.0f / 3.0f;
    default:                               return 1.0f;
    }
}

constexpr int GetUpscalerPresetScalePercent(UpscalerPreset preset) noexcept {
    switch (preset) {
    case UpscalerPreset::NativeAA:         return 100;
    case UpscalerPreset::Quality:          return 67;
    case UpscalerPreset::Balanced:         return 59;
    case UpscalerPreset::Performance:      return 50;
    case UpscalerPreset::UltraPerformance: return 33;
    default:                               return 100;
    }
}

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
    bool vsync = true;           // Vertical Sync (true = On, false = Off)
    bool antiLag2 = true;        // AMD Radeon Anti-Lag 2 DX11 (auto-gated behind driver detection)
    ReflexMode nvidiaReflex = ReflexMode::On; // NVIDIA Reflex DX11 (Off / On / Boost, auto-gated behind NVIDIA GPU + driver support)
    int masterVolume = 100;      // 0..100 overall EAAudioCore DacAmplitude percentage
    AudioSpeakersMode speakers = AudioSpeakersMode::Stereo;
    WindowMode windowMode = WindowMode::Borderless;
    bool useFlipModel = true;
    AntiAliasingMode antiAliasing = AntiAliasingMode::Smaa;
    int resolutionScale = 100;
    UpscalerPreset upscalerPreset = UpscalerPreset::Quality;
    float upscalerSharpness = 0.50f; // 0.0..1.0 FidelityFX sharpening (FSR 3/4 all presets, FSR 1 on SMAA T2x < 100%)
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
    // Updates Config under internal lock, then synchronously dispatches OnConfigChanged after unlocking.
    // Callers must not hold subsystem locks that an OnConfigChanged listener might acquire.
    static void Update(const Config& updated);
    static bool IsSinglePlayerPauseEnabled() noexcept;
    static void SetSinglePlayerPauseEnabled(bool enabled) noexcept;
    static void FlushLoadDiagnostics() noexcept;
    static bool Load(const std::filesystem::path& iniPath);
    static bool Save();
};

inline UpscalerPreset NormalizeFidelityFxPreset(UpscalerPreset preset) noexcept {
    return (static_cast<uint8_t>(preset) <= static_cast<uint8_t>(UpscalerPreset::UltraPerformance))
               ? preset
               : UpscalerPreset::Quality;
}

inline float GetEffectiveRenderScale(const Config& cfg) noexcept {
    if (IsFidelityFxTemporalUpscaler(cfg.antiAliasing)) {
        return GetUpscalerPresetScaleFactor(NormalizeFidelityFxPreset(cfg.upscalerPreset));
    }
    const int minPct = GetMinManualResolutionScale(cfg.antiAliasing);
    return std::clamp(
        static_cast<float>(cfg.resolutionScale) / 100.0f,
        static_cast<float>(minPct) / 100.0f,
        1.50f);
}

inline int GetEffectiveRenderScalePercent(const Config& cfg) noexcept {
    if (IsFidelityFxTemporalUpscaler(cfg.antiAliasing)) {
        return GetUpscalerPresetScalePercent(NormalizeFidelityFxPreset(cfg.upscalerPreset));
    }
    return std::clamp(cfg.resolutionScale, GetMinManualResolutionScale(cfg.antiAliasing), 150);
}

inline bool IsSharpnessApplicable(AntiAliasingMode mode, int manualResScale) noexcept {
    if (IsFidelityFxTemporalUpscaler(mode)) {
        return true;
    }
    return IsConditionalFsr1Mode(mode) && (manualResScale < 100);
}

inline float GetEffectiveSharpness(const Config& cfg) noexcept {
    if (IsSharpnessApplicable(cfg.antiAliasing, GetEffectiveRenderScalePercent(cfg))) {
        return std::clamp(cfg.upscalerSharpness, 0.0f, 1.0f);
    }
    return 0.0f;
}

AntiAliasingMode ResolveEffectiveAntiAliasingMode(const Config& cfg) noexcept;

} // namespace ru
