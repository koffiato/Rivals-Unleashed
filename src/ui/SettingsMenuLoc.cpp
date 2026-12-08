// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuInternal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace ru::ui::detail {
namespace {

using FnGetStringById = void(__fastcall*)(const char*, char*, uint32_t);

// ============================================================================
// Localization Table ("ID_RU_*" -> UTF-8)
// ============================================================================

struct LocEntry {
    std::string_view key;
    const char* value;
};

constexpr LocEntry kCustomStrings[] = {
    // GAME Settings
    {"ID_RU_IMPULSE_TRIGGERS", "Impulse Triggers"},
    {"ID_RU_IMPULSE_TRIGGERS_HELP",
     "Enables trigger vibration feedback for throttle, braking, wheel slip, and impacts on Xbox controllers."},
    {"ID_RU_STICK_DEADZONE", "Stick Deadzone"},
    {"ID_RU_STICK_DEADZONE_HELP",
     "Adjusts controller thumbstick deadzone from 0% to 50% in 1% steps. Set to 0% for TMR or Hall-effect sticks, or 22% for the default."},
    {"ID_RU_SKIP_INTRO", "Skip Intro"},
    {"ID_RU_SKIP_INTRO_HELP",
     "Automatically skips the startup logos and opening intro video when launching the game."},
    {"ID_RU_SP_PAUSE", "Pause in Single-Player"},
    {"ID_RU_SP_PAUSE_HELP",
     "Pauses gameplay simulation and world audio when opening the Pause Menu while driving in Single-Player mode."},
    {"ID_RU_DISCORD_RP", "Discord Rich Presence"},
    {"ID_RU_DISCORD_RP_HELP",
     "Shows your live Redview County activity and vehicle on Discord. Automatically connects or reconnects if Discord starts or restarts while playing."},

    // GAME Settings - Photo Mode
    {"ID_RU_PHOTO_MODE_ENABLE", "Photo Mode"},
    {"ID_RU_PHOTO_MODE_ENABLE_HELP",
     "Enables native Frostbite 3 Photo Mode with optical prime lenses, post-processing, world controls, and lossless PNG snapshots."},
    {"ID_RU_PHOTO_MODE_BUTTON", "Photo Mode Button"},
    {"ID_RU_PHOTO_MODE_BUTTON_HELP",
     "Selects the controller stick button for Quick Snapshot (tap) and Photo Mode (hold). The keyboard key can be rebound in Controls > Keyboard."},
    {"ID_RU_PHOTO_MODE_BTN_L3", "L3"},
    {"ID_RU_PHOTO_MODE_BTN_R3", "R3 (NFS 2015)"},
    {"ID_RU_PHOTO_MODE_CAPTURE_RES", "Photo Capture Resolution"},
    {"ID_RU_PHOTO_MODE_CAPTURE_RES_HELP",
     "Sets the internal super-sampling scale used when taking Photo Mode snapshots."},
    {"ID_RU_PHOTO_MODE_SCALE_CURRENT", "Render Scale"},
    {"ID_RU_PHOTO_MODE_SCALE_150", "150%"},
    {"ID_RU_PHOTO_MODE_SCALE_200", "200%"},
    {"ID_RU_PHOTO_MODE_CROP_GUIDE", "Crop Photo to Guide"},
    {"ID_RU_PHOTO_MODE_CROP_GUIDE_HELP",
     "Automatically crops saved PNG snapshots to match the active 2.39:1 Cinemascope or 4:5 Portrait composition guide."},

    // Controls Configuration - Keyboard virtual row
    {"ID_RU_CTRL_KB_PHOTO_MODE", "Photo Mode / Quick Snapshot"},

    // Photo Mode UI - Tabs
    {"ID_RU_PHOTO_MODE_TAB_FILTERS", "FILTERS"},
    {"ID_RU_PHOTO_MODE_TAB_CAMERA", "CAMERA"},
    {"ID_RU_PHOTO_MODE_TAB_COLOR", "COLOR"},
    {"ID_RU_PHOTO_MODE_TAB_WORLD", "WORLD & CAR"},

    // Photo Mode UI - Sliders & Selectors
    {"ID_RU_PHOTO_MODE_LUT", "Color Filter (LUT)"},
    {"ID_RU_PHOTO_MODE_LUT_STRENGTH", "Filter Strength"},
    {"ID_RU_PHOTO_MODE_CAMERA_MODE", "Camera Mode"},
    {"ID_RU_PHOTO_MODE_CAM_ORBIT", "Orbit"},
    {"ID_RU_PHOTO_MODE_CAM_FREEFLY", "Free-Fly"},
    {"ID_RU_PHOTO_MODE_FOCAL_LENGTH", "Focal Length"},
    {"ID_RU_PHOTO_MODE_ROLL", "Camera Roll"},
    {"ID_RU_PHOTO_MODE_DOF_ENABLE", "Depth of Field"},
    {"ID_RU_PHOTO_MODE_DOF_MODE", "DoF Method"},
    {"ID_RU_PHOTO_MODE_DOF_BOKEH", "Bokeh"},
    {"ID_RU_PHOTO_MODE_DOF_GAUSSIAN", "Gaussian Near+Far"},
    {"ID_RU_PHOTO_MODE_APERTURE", "Aperture"},
    {"ID_RU_PHOTO_MODE_FOCUS_MODE", "Focus Mode"},
    {"ID_RU_PHOTO_MODE_FOCUS_AF", "Auto Focus"},
    {"ID_RU_PHOTO_MODE_FOCUS_MF", "Manual Focus"},
    {"ID_RU_PHOTO_MODE_FOCUS_DIST", "Focus Distance"},
    {"ID_RU_PHOTO_MODE_VIGNETTE", "Vignette"},
    {"ID_RU_PHOTO_MODE_FILM_GRAIN", "Film Grain"},
    {"ID_RU_PHOTO_MODE_CHROMATIC_AB", "Chromatic Aberration"},
    {"ID_RU_PHOTO_MODE_LENS_DISTORT", "Lens Distortion"},
    {"ID_RU_PHOTO_MODE_LENS_FLARE", "Lens Flare"},
    {"ID_RU_PHOTO_MODE_EXPOSURE", "Exposure (EV)"},
    {"ID_RU_PHOTO_MODE_CONTRAST", "Contrast"},
    {"ID_RU_PHOTO_MODE_BRIGHTNESS", "Brightness"},
    {"ID_RU_PHOTO_MODE_SATURATION", "Saturation"},
    {"ID_RU_PHOTO_MODE_HUE", "Hue Shift"},
    {"ID_RU_PHOTO_MODE_TINT_R", "Red Tint"},
    {"ID_RU_PHOTO_MODE_TINT_G", "Green Tint"},
    {"ID_RU_PHOTO_MODE_TINT_B", "Blue Tint"},
    {"ID_RU_PHOTO_MODE_BLOOM", "Bloom Scale"},
    {"ID_RU_PHOTO_MODE_TONEMAPPER", "Tonemapper"},
    {"ID_RU_PHOTO_MODE_WORLD_PAUSE", "World Simulation"},
    {"ID_RU_PHOTO_MODE_TIME_SCALE", "Slow-Motion"},
    {"ID_RU_PHOTO_MODE_TOD", "Time of Day"},
    {"ID_RU_PHOTO_MODE_WEATHER", "Weather"},
    {"ID_RU_PHOTO_MODE_DRIVER", "Driver Visibility"},
    {"ID_RU_PHOTO_MODE_LIGHTS", "Vehicle Lights"},
    {"ID_RU_PHOTO_MODE_AERO", "Active Aero"},
    {"ID_RU_PHOTO_MODE_GUIDE", "Composition Guide"},
    {"ID_RU_PHOTO_MODE_GUIDE_OFF", "Off"},
    {"ID_RU_PHOTO_MODE_GUIDE_THIRDS", "Rule of Thirds"},
    {"ID_RU_PHOTO_MODE_GUIDE_GOLDEN", "Golden Ratio"},
    {"ID_RU_PHOTO_MODE_GUIDE_239", "2.39:1 Cinemascope"},
    {"ID_RU_PHOTO_MODE_GUIDE_45", "4:5 Portrait"},
    {"ID_RU_PHOTO_MODE_RESET_ALL", "Reset Effects"},

    // Photo Mode UI - Optical Primes & F-Stops
    {"ID_RU_PHOTO_MODE_PRIME_14", "14mm"},
    {"ID_RU_PHOTO_MODE_PRIME_18", "18mm"},
    {"ID_RU_PHOTO_MODE_PRIME_24", "24mm"},
    {"ID_RU_PHOTO_MODE_PRIME_28", "28mm"},
    {"ID_RU_PHOTO_MODE_PRIME_35", "35mm"},
    {"ID_RU_PHOTO_MODE_PRIME_50", "50mm"},
    {"ID_RU_PHOTO_MODE_PRIME_55", "55mm"},
    {"ID_RU_PHOTO_MODE_PRIME_85", "85mm"},
    {"ID_RU_PHOTO_MODE_PRIME_105", "105mm"},
    {"ID_RU_PHOTO_MODE_PRIME_135", "135mm"},
    {"ID_RU_PHOTO_MODE_PRIME_200", "200mm"},
    {"ID_RU_PHOTO_MODE_FSTOP_OFF", "OFF"},
    {"ID_RU_PHOTO_MODE_FSTOP_14", "f/1.4"},
    {"ID_RU_PHOTO_MODE_FSTOP_20", "f/2.0"},
    {"ID_RU_PHOTO_MODE_FSTOP_28", "f/2.8"},
    {"ID_RU_PHOTO_MODE_FSTOP_40", "f/4.0"},
    {"ID_RU_PHOTO_MODE_FSTOP_56", "f/5.6"},
    {"ID_RU_PHOTO_MODE_FSTOP_80", "f/8.0"},
    {"ID_RU_PHOTO_MODE_FSTOP_11", "f/11"},
    {"ID_RU_PHOTO_MODE_FSTOP_16", "f/16"},
    {"ID_RU_PHOTO_MODE_FSTOP_22", "f/22"},

    // Photo Mode UI - Controls Legend, Prompts & Toasts
    {"ID_RU_PHOTO_MODE_CTRL_TITLE", "CAMERA & UI CONTROLS"},
    {"ID_RU_PHOTO_MODE_PROMPT_SNAP", "TAKE SNAPSHOT"},
    {"ID_RU_PHOTO_MODE_PROMPT_EFFECTS", "EFFECTS"},
    {"ID_RU_PHOTO_MODE_PROMPT_CONTROLS", "CONTROLS"},
    {"ID_RU_PHOTO_MODE_PROMPT_HIDE_UI", "HIDE UI"},
    {"ID_RU_PHOTO_MODE_PROMPT_PAUSE", "PAUSE / +1 TICK"},
    {"ID_RU_PHOTO_MODE_PROMPT_RESET", "RESET CAMERA"},
    {"ID_RU_PHOTO_MODE_PROMPT_EXIT", "EXIT"},
    {"ID_RU_PHOTO_MODE_BADGE_PAUSED", "PAUSED"},
    {"ID_RU_PHOTO_MODE_BADGE_LIVE", "LIVE"},
    {"ID_RU_PHOTO_MODE_TOAST_SAVED", "SNAPSHOT SAVED"},
    {"ID_RU_PHOTO_MODE_TOAST_LIVE", "LIVE SESSION — PAUSE DISABLED"},

    // AUDIO Settings
    {"ID_RU_AUDIO_SPEAKERS_HELP",
     "Selects the audio output mix: Stereo downmix for two-speaker setups, Headphones for binaural virtual surround, or discrete 5.1 and 7.1 Surround."},
    {"ID_RU_AUDIO_STEREO", "Stereo"},
    {"ID_RU_AUDIO_SURROUND_51", "5.1 Surround"},
    {"ID_RU_AUDIO_SURROUND_71", "7.1 Surround"},
    {"ID_MENU_CONTENT_AUDIO_DYNAMICS_HELPTEXT",
     "Controls audio dynamic range. Lower values compress loud and quiet sounds for late-night listening, while 100 delivers full dynamic range."},

    // PC SETTINGS - Custom Options
    {"ID_RU_WINDOW_MODE", "Window Mode"},
    {"ID_RU_WINDOW_MODE_HELP",
     "Selects between Windowed, Borderless, and Fullscreen display modes."},
    {"ID_RU_WM_WINDOWED", "Windowed"},
    {"ID_RU_WM_BORDERLESS", "Borderless"},
    {"ID_RU_WM_FULLSCREEN", "Fullscreen"},

    {"ID_RU_VSYNC", "VSync"},
    {"ID_RU_VSYNC_HELP",
     "Synchronizes frame delivery with your display refresh rate to prevent screen tearing."},

    {"ID_RU_LIMIT_FPS", "Limit FPS"},
    {"ID_RU_LIMIT_FPS_HELP",
     "Limits the maximum frame rate to match your display, keep frame pacing consistent, or run uncapped."},
    {"ID_RU_FPS_UNLIMITED", "Unlimited"},

    {"ID_RU_ANTILAG2", "AMD Anti-Lag 2"},
    {"ID_RU_ANTILAG2_HELP",
     "Uses AMD Radeon Anti-Lag 2 to reduce input latency and pace the frame rate limit directly in the driver."},

    {"ID_RU_RESOLUTION_SCALE", "Resolution Scale"},
    {"ID_RU_RESOLUTION_SCALE_HELP",
     "Scales internal 3D rendering resolution from 50% to 150% while keeping menus and HUD elements sharp."},

    {"ID_RU_GRAPHICS_PRESET", "Graphics Preset"},
    {"ID_RU_GRAPHICS_PRESET_HELP",
     "Applies an overall visual quality preset across all graphics settings, or shows Custom when individual options are adjusted."},
    {"ID_RU_PRESET_CUSTOM", "Custom"},

    {"ID_RU_ANTIALIASING", "Anti-Aliasing"},
    {"ID_RU_ANTIALIASING_HELP",
     "Smooths jagged edges and shimmering. FXAA is fast, SMAA stays crisp, and SMAA T2x adds 2x temporal anti-aliasing."},
    {"ID_RU_AA_NONE", "None"},
    {"ID_RU_AA_FXAA_LOW", "FXAA Low"},
    {"ID_RU_AA_FXAA_MED", "FXAA Medium"},
    {"ID_RU_AA_FXAA", "FXAA"},
    {"ID_RU_AA_SMAA", "SMAA"},
    {"ID_RU_AA_SMAA_T2X", "SMAA T2x"},

    // PC SETTINGS - Restored & Polished Quality Descriptions
    {"ID_MENU_CONTENT_SETTINGS_HEADLIGHT_SHADOWS_HELPTEXT",
     "Casts dynamic shadows from car headlights onto the road, traffic, and roadside objects at night."},
    {"ID_RU_TEXTURE_QUALITY", "Texture Quality"},
    {"ID_RU_TEXTURE_QUALITY_HELP",
     "Adjusts surface texture sharpness and material clarity across vehicles, roads, and environments."},
    {"ID_RU_MESH_QUALITY", "Mesh Quality"},
    {"ID_RU_MESH_QUALITY_HELP",
     "Adjusts 3D model detail and draw distance for cars, buildings, and roadside objects."},
    {"ID_RU_TERRAIN_QUALITY", "Terrain Quality"},
    {"ID_RU_TERRAIN_QUALITY_HELP",
     "Adjusts surface detail and geometric smoothness across roads, hills, and distant landscapes."},
    {"ID_RU_UNDERGROWTH_QUALITY", "Undergrowth Quality"},
    {"ID_RU_UNDERGROWTH_QUALITY_HELP",
     "Adjusts the density and draw distance of grass, shrubs, and roadside foliage."},
    {"ID_RU_HBAO_FULL", "HBAO Full"},

    // EXTRAS - Rivals Unleashed Easter Egg Page
    {"ID_RU_EXTRAS_BTN", "RIVALS UNLEASHED"},
    {"ID_RU_EXTRAS_BTN_HELP",
     "Read the story behind Rivals Unleashed and how Redview County was freed from its 30 FPS lock."},
    {"ID_RU_EXTRAS_TITLE", "RIVALS UNLEASHED"},

    {"ID_RU_CH1_TITLE", "ABOUT RIVALS UNLEASHED"},
    {"ID_RU_CH1_BODY",
     "Welcome to Redview County, unbound.\n\n"
     "When Need for Speed Rivals launched in November 2013, Ghost Games built a breathtaking "
     "storm-swept playground of coastal highways, snowy peaks, and relentless pursuits, "
     "yet locked its entire simulation and presentation to 30 frames per second.\n\n"
     "Rivals Unleashed is a labor of love crafted to let this Frostbite 3 classic breathe "
     "at modern refresh rates without losing an ounce of its original soul."},

    {"ID_RU_CH2_TITLE", "BREAKING THE 30 FPS BARRIER"},
    {"ID_RU_CH2_BODY",
     "Simply raising the frame rate cap in Rivals originally caused sped-up gameplay, "
     "camera judder, broken pursuit tech timing, and physics instability.\n\n"
     "Under the hood, Rivals Unleashed decouples rendering from the fixed simulation tick "
     "and smoothly interpolates vehicle transforms, chase cameras, world-space HUD reticles, "
     "and EMP lock-on tracking across every single frame.\n\n"
     "Whether you cruise at 60 Hz, 144 Hz, or beyond, every drift and takedown feels razor-sharp."},

    {"ID_RU_CH3_TITLE", "RESTORED ENGINE TECH"},
    {"ID_RU_CH3_BODY",
     "Deep inside Frostbite 3 lay genuine PC features that never surfaced in the original menus.\n\n"
     "Rivals Unleashed unlocks native subpixel morphological anti-aliasing, internal resolution scaling "
     "with Lanczos resampling, borderless fullscreen, and the four hidden PC quality tiers "
     "(texture, mesh, terrain, and undergrowth quality), alongside stabilized mountain terrain "
     "streaming and native Xbox controller impulse trigger feedback."},

    {"ID_RU_CH4_TITLE", "THANK YOU FOR PLAYING"},
    {"ID_RU_CH4_BODY",
     "Great racing games deserve to outlive the hardware limits of their launch era.\n\n"
     "Thank you to the original developers who poured their craft into Redview County's "
     "dynamic weather, roaring engines, and high-stakes cop-versus-racer chases, "
     "and thank you for strapping in and keeping Need for Speed Rivals alive.\n\n"
     "See you on Kingfisher Road. Drive safe, or don't."},
};

const char* LookupCustomString(const char* sid) noexcept {
    if (!sid || sid[0] != 'I' || sid[1] != 'D' || sid[2] != '_') {
        return nullptr;
    }
    if (!((sid[3] == 'R' && sid[4] == 'U' && sid[5] == '_') ||
          (sid[3] == 'M' && sid[4] == 'E' && sid[5] == 'N'))) {
        return nullptr;
    }
    const std::string_view target{sid};
    for (const auto& entry : kCustomStrings) {
        if (entry.key == target) {
            return entry.value;
        }
    }
    return nullptr;
}


enum class DynamicPadSid : uint8_t {
    None = 0,
    L3   = 1,
    R3   = 2,
};

DynamicPadSid ClassifyDynamicPadSidSeh(const char* sid) noexcept {
    if (!sid) {
        return DynamicPadSid::None;
    }
    __try {
        if (sid[0] != 'I' || sid[1] != 'D' || sid[2] != '_' ||
            sid[3] != 'R' || sid[4] != 'U' || sid[5] != '_') {
            return DynamicPadSid::None;
        }
        if (std::strcmp(sid, "ID_RU_CTRL_PAD_L3") == 0) {
            return DynamicPadSid::L3;
        }
        if (std::strcmp(sid, "ID_RU_CTRL_PAD_R3") == 0) {
            return DynamicPadSid::R3;
        }
        return DynamicPadSid::None;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return DynamicPadSid::None;
    }
}

bool CopyLiteralToOutBufSeh(const char* text, char* outBuf, uint32_t bufSize) noexcept {
    if (!text || !outBuf || bufSize == 0) {
        return false;
    }
    __try {
        const size_t len = std::strlen(text);
        const size_t copyLen = std::min<size_t>(len, static_cast<size_t>(bufSize - 1U));
        if (copyLen > 0) {
            std::memcpy(outBuf, text, copyLen);
        }
        outBuf[copyLen] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

bool SafeCopyCustomStringSeh(const char* sid, char* outBuf, uint32_t bufSize) noexcept {
    if (!sid || !outBuf || bufSize == 0) {
        return false;
    }
    __try {
        const char* resolved = LookupCustomString(sid);
        if (!resolved) {
            return false;
        }
        const size_t len = std::strlen(resolved);
        const size_t copyLen = std::min<size_t>(len, static_cast<size_t>(bufSize - 1U));
        if (copyLen > 0) {
            std::memcpy(outBuf, resolved, copyLen);
        }
        outBuf[copyLen] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ResolveCustomStringOrFallbackSeh(const char*& ioSid, char* outBuf, uint32_t bufSize) noexcept {
    if (!ioSid || !outBuf || bufSize == 0) {
        return false;
    }
    const DynamicPadSid padSid = ClassifyDynamicPadSidSeh(ioSid);
    if (padSid != DynamicPadSid::None) {
        const Config cfg = Config::Get();
        if (padSid == DynamicPadSid::L3) {
            if (cfg.enablePhotoMode && cfg.photoModeControllerButton == 0) {
                return CopyLiteralToOutBufSeh("Photo Mode", outBuf, bufSize);
            }
            return CopyLiteralToOutBufSeh("", outBuf, bufSize);
        }
        // DynamicPadSid::R3
        if (cfg.enablePhotoMode && cfg.photoModeControllerButton == 1) {
            return CopyLiteralToOutBufSeh("Photo Mode", outBuf, bufSize);
        }
        ioSid = "ID_MENU_CONTENT_CONTROLLER_HONK";
        return false;
    }
    return SafeCopyCustomStringSeh(ioSid, outBuf, bufSize);
}


void LocalizeSidToBuffer(const char* sid, char* outBuf, uint32_t bufSize) noexcept {
    if (!outBuf || bufSize == 0) {
        return;
    }
    outBuf[0] = '\0';
    if (!sid || sid[0] == '\0') {
        return;
    }
    const char* effectiveSid = sid;
    if (ResolveCustomStringOrFallbackSeh(effectiveSid, outBuf, bufSize)) {
        return;
    }
    __try {
        const auto fn = reinterpret_cast<FnGetStringById>(kAddrGetStringById);
        fn(effectiveSid, outBuf, bufSize);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::snprintf(outBuf, bufSize, "%s", effectiveSid);
    }
}

} // namespace ru::ui::detail
