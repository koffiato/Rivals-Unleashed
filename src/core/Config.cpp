// SPDX-License-Identifier: MIT
#include "core/Config.h"
#include "core/Callbacks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace ru {
namespace {

enum class IniLoadOutcome : int {
    NotFound   = 0,
    OpenFailed = 1,
    Loaded     = 2,
};

struct IniLoadReport {
    static constexpr size_t kMaxWarnings = 16u;
    IniLoadOutcome outcome            = IniLoadOutcome::NotFound;
    DWORD          openError          = 0u;
    bool           usedLegacyDebugLog = false;
    uint32_t       warningCount       = 0u;
    uint32_t       droppedWarnings    = 0u;
    char           warnings[kMaxWarnings][256]{};
};

SRWLOCK g_configLock = SRWLOCK_INIT;
SRWLOCK g_saveLock = SRWLOCK_INIT;
Config g_config{};
IniLoadReport g_loadReport{};
std::atomic<bool> g_singlePlayerPauseEnabled{true};
ru::NoDestruct<std::filesystem::path> g_iniPath{};
static_assert(std::is_trivially_destructible_v<decltype(g_iniPath)>);

void RecordLoadWarning(
    IniLoadReport& rep,
    size_t lineNum,
    const char* keyName,
    std::string_view rawVal,
    const char* expectedHint) noexcept {
    if (rep.warningCount >= IniLoadReport::kMaxWarnings) {
        ++rep.droppedWarnings;
        return;
    }
    const int valLen = static_cast<int>((std::min)(rawVal.size(), static_cast<size_t>(80u)));
    std::snprintf(
        rep.warnings[rep.warningCount],
        sizeof(rep.warnings[0]),
        "Config: line %zu ignored invalid %s='%.*s' (%s).",
        lineNum,
        keyName,
        valLen,
        rawVal.data(),
        expectedHint);
    rep.warnings[rep.warningCount][sizeof(rep.warnings[0]) - 1u] = '\0';
    ++rep.warningCount;
}

std::string Trim(std::string_view sv) {
    size_t first = 0;
    while (first < sv.size() && std::isspace(static_cast<unsigned char>(sv[first]))) {
        ++first;
    }
    size_t last = sv.size();
    while (last > first && std::isspace(static_cast<unsigned char>(sv[last - 1]))) {
        --last;
    }
    return std::string(sv.substr(first, last - first));
}

std::string Unquote(std::string_view sv) {
    std::string s = Trim(sv);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = Trim(std::string_view(s).substr(1, s.size() - 2));
    }
    return s;
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string NormalizeToken(std::string_view sv) {
    const std::string unq = ToLowerAscii(Unquote(sv));
    std::string out;
    out.reserve(unq.size());
    for (char ch : unq) {
        if (ch != ' ' && ch != '\t' && ch != '_' && ch != '-') {
            out.push_back(ch);
        }
    }
    return out;
}

size_t FindInlineCommentPos(std::string_view line) noexcept {
    bool inQuotes = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"') {
            inQuotes = !inQuotes;
        } else if (!inQuotes && (ch == ';' || ch == '#')) {
            return i;
        }
    }
    return std::string_view::npos;
}

std::string StripInlineComment(std::string_view line) {
    const size_t commentPos = FindInlineCommentPos(line);
    if (commentPos != std::string_view::npos) {
        return Trim(line.substr(0, commentPos));
    }
    return Trim(line);
}

bool TryParseBool(std::string_view raw, bool& outVal) {
    const std::string v = ToLowerAscii(Unquote(raw));
    if (v == "1" || v == "true" || v == "yes" || v == "on") {
        outVal = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off") {
        outVal = false;
        return true;
    }
    return false;
}

bool TryParseInt(std::string_view raw, int& outVal) {
    const std::string v = Unquote(raw);
    if (v.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return false;
    }
    outVal = static_cast<int>(parsed);
    return true;
}

bool TryParseLogLevel(std::string_view raw, LogLevel& outLevel) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "off" || tok == "none" || tok == "disabled" || tok == "false" || tok == "0") {
        outLevel = LogLevel::Off;
        return true;
    }
    if (tok == "error" || tok == "err" || tok == "fatal" || tok == "1") {
        outLevel = LogLevel::Error;
        return true;
    }
    if (tok == "warn" || tok == "warning" || tok == "2") {
        outLevel = LogLevel::Warn;
        return true;
    }
    if (tok == "info" || tok == "normal" || tok == "default" || tok == "3") {
        outLevel = LogLevel::Info;
        return true;
    }
    if (tok == "debug" || tok == "verbose" || tok == "trace" || tok == "all" || tok == "4") {
        outLevel = LogLevel::Debug;
        return true;
    }
    return false;
}

bool TryParseWindowMode(std::string_view raw, WindowMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "windowed" || tok == "window" || tok == "0") {
        outMode = WindowMode::Windowed;
        return true;
    }
    if (tok == "borderless" || tok == "borderlessfullscreen" || tok == "borderlesswindowed" || tok == "1") {
        outMode = WindowMode::Borderless;
        return true;
    }
    if (tok == "fullscreen" || tok == "exclusive" || tok == "exclusivefullscreen" || tok == "2") {
        outMode = WindowMode::Fullscreen;
        return true;
    }
    return false;
}

bool TryParseAntiAliasing(std::string_view raw, AntiAliasingMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "none" || tok == "off" || tok == "false" || tok == "0") {
        outMode = AntiAliasingMode::None;
        return true;
    }
    if (tok == "fxaalow" || tok == "1") {
        outMode = AntiAliasingMode::FxaaLow;
        return true;
    }
    if (tok == "fxaamedium" || tok == "2") {
        outMode = AntiAliasingMode::FxaaMedium;
        return true;
    }
    if (tok == "fxaa" || tok == "fxaahigh" || tok == "3") {
        outMode = AntiAliasingMode::Fxaa;
        return true;
    }
    if (tok == "smaa" || tok == "smaa1x" || tok == "4") {
        outMode = AntiAliasingMode::Smaa;
        return true;
    }
    if (tok == "smaat2x" || tok == "t2x" || tok == "5") {
        outMode = AntiAliasingMode::SmaaT2x;
        return true;
    }
    if (tok == "fsr3" || tok == "fsr31" || tok == "fsr3n" || tok == "6") {
        outMode = AntiAliasingMode::Fsr3;
        return true;
    }
    if (tok == "fsr4" || tok == "fsr4n" || tok == "7") {
        outMode = AntiAliasingMode::Fsr4;
        return true;
    }
    return false;
}

bool TryParseUpscalerPreset(std::string_view raw, UpscalerPreset& outPreset) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "nativeaa" || tok == "native" || tok == "0") {
        outPreset = UpscalerPreset::NativeAA;
        return true;
    }
    if (tok == "quality" || tok == "1") {
        outPreset = UpscalerPreset::Quality;
        return true;
    }
    if (tok == "balanced" || tok == "2") {
        outPreset = UpscalerPreset::Balanced;
        return true;
    }
    if (tok == "performance" || tok == "perf" || tok == "3") {
        outPreset = UpscalerPreset::Performance;
        return true;
    }
    if (tok == "ultraperformance" || tok == "ultraperf" || tok == "ultra" || tok == "4") {
        outPreset = UpscalerPreset::UltraPerformance;
        return true;
    }
    return false;
}

bool TryParseUnitSharpness(std::string_view raw, float& outSharpness) {
    std::string v = Unquote(raw);
    bool isPercent = false;
    if (!v.empty() && v.back() == '%') {
        isPercent = true;
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    const double d = std::strtod(v.c_str(), &endPtr);
    if (endPtr == v.c_str() || *endPtr != '\0' || !std::isfinite(d) || d < 0.0) {
        return false;
    }
    const double val = isPercent ? (d / 100.0) : d;
    outSharpness = std::clamp(static_cast<float>(val), 0.0f, 1.0f);
    return true;
}

bool TryParseAudioSpeakers(std::string_view raw, AudioSpeakersMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "stereo" || tok == "2.0" || tok == "2ch" || tok == "0") {
        outMode = AudioSpeakersMode::Stereo;
        return true;
    }
    if (tok == "headphones" || tok == "headphone" || tok == "binaural" || tok == "hrtf" || tok == "1") {
        outMode = AudioSpeakersMode::Headphones;
        return true;
    }
    if (tok == "5.1" || tok == "5.1surround" || tok == "surround5.1" ||
        tok == "surround51" || tok == "51surround" || tok == "51" || tok == "6ch" || tok == "2") {
        outMode = AudioSpeakersMode::Surround51;
        return true;
    }
    if (tok == "7.1" || tok == "7.1surround" || tok == "surround7.1" ||
        tok == "surround71" || tok == "71surround" || tok == "71" || tok == "8ch" || tok == "3") {
        outMode = AudioSpeakersMode::Surround71;
        return true;
    }
    return false;
}

bool TryParseReflexMode(std::string_view raw, ReflexMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "off" || tok == "false" || tok == "0" || tok == "no" || tok == "disabled") {
        outMode = ReflexMode::Off;
        return true;
    }
    if (tok == "on" || tok == "true" || tok == "1" || tok == "yes" || tok == "enabled") {
        outMode = ReflexMode::On;
        return true;
    }
    if (tok == "boost" || tok == "on+boost" || tok == "onboost" || tok == "2") {
        outMode = ReflexMode::Boost;
        return true;
    }
    return false;
}

bool TryParseTonemapper(std::string_view raw, TonemapperMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "default" || tok == "vanilla" || tok == "frostbite" || tok == "filmicneutral" || tok == "off" || tok == "0") {
        outMode = TonemapperMode::Default;
        return true;
    }
    if (tok == "agx" || tok == "1") {
        outMode = TonemapperMode::AgX;
        return true;
    }
    if (tok == "gt7" || tok == "granturismo7" || tok == "granturismo" || tok == "2") {
        outMode = TonemapperMode::GT7;
        return true;
    }
    return false;
}

const char* FormatTonemapperValue(TonemapperMode mode) {
    switch (mode) {
    case TonemapperMode::AgX: return "AgX";
    case TonemapperMode::GT7: return "GT7";
    case TonemapperMode::Default:
    default:                  return "Default";
    }
}

bool TryParseAmbientOcclusion(std::string_view raw, AmbientOcclusionMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "default" || tok == "stock" || tok == "vanilla" || tok == "off" || tok == "hbao" || tok == "0") {
        outMode = AmbientOcclusionMode::Default;
        return true;
    }
    if (tok == "hbaofull" || tok == "full" || tok == "fullhbao" || tok == "1") {
        outMode = AmbientOcclusionMode::HbaoFull;
        return true;
    }
    if (tok == "vbao" || tok == "gtao" || tok == "gtaovb" || tok == "xegtaovb" || tok == "2") {
        outMode = AmbientOcclusionMode::Vbao;
        return true;
    }
    return false;
}

const char* FormatAmbientOcclusionValue(AmbientOcclusionMode mode) noexcept {
    switch (mode) {
    case AmbientOcclusionMode::HbaoFull: return "HbaoFull";
    case AmbientOcclusionMode::Vbao:     return "VBAO";
    case AmbientOcclusionMode::Default:
    default:                             return "Default";
    }
}

bool TryParseLightingQuality(std::string_view raw, LightingQualityMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "default" || tok == "stock" || tok == "vanilla" || tok == "off" || tok == "ultra" || tok == "0") {
        outMode = LightingQualityMode::Default;
        return true;
    }
    if (tok == "unleashed" || tok == "pcss" || tok == "on" || tok == "true" || tok == "1") {
        outMode = LightingQualityMode::Unleashed;
        return true;
    }
    return false;
}

const char* FormatLightingQualityValue(LightingQualityMode mode) noexcept {
    switch (mode) {
    case LightingQualityMode::Unleashed: return "Unleashed";
    case LightingQualityMode::Default:
    default:                             return "Default";
    }
}

bool TryParseReflectionQuality(std::string_view raw, ReflectionQualityMode& outMode) {
    const std::string tok = NormalizeToken(raw);
    if (tok == "default" || tok == "stock" || tok == "vanilla" || tok == "off" || tok == "ultra" || tok == "0") {
        outMode = ReflectionQualityMode::Default;
        return true;
    }
    if (tok == "unleashed" || tok == "1024" || tok == "on" || tok == "true" || tok == "1") {
        outMode = ReflectionQualityMode::Unleashed;
        return true;
    }
    return false;
}

const char* FormatReflectionQualityValue(ReflectionQualityMode mode) noexcept {
    switch (mode) {
    case ReflectionQualityMode::Unleashed: return "Unleashed";
    case ReflectionQualityMode::Default:
    default:                               return "Default";
    }
}

bool TryParseMasterVolume(std::string_view raw, int& outVol) {
    std::string v = Unquote(raw);
    if (!v.empty() && v.back() == '%') {
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return false;
    }
    if (v.find('.') != std::string::npos) {
        char* endPtr = nullptr;
        const double d = std::strtod(v.c_str(), &endPtr);
        if (endPtr != v.c_str() && *endPtr == '\0' && std::isfinite(d)) {
            outVol = std::clamp(static_cast<int>(std::lround(d)), 0, 100);
            return true;
        }
        return false;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return false;
    }
    outVol = std::clamp(static_cast<int>(parsed), 0, 100);
    return true;
}

bool TryParseStickDeadzone(std::string_view raw, int& outDeadzone) {
    std::string v = Unquote(raw);
    if (!v.empty() && v.back() == '%') {
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return false;
    }
    if (v.find('.') != std::string::npos) {
        char* endPtr = nullptr;
        const double d = std::strtod(v.c_str(), &endPtr);
        if (endPtr != v.c_str() && *endPtr == '\0' && std::isfinite(d) && d >= 0.0) {
            const int pct = (d <= 1.0)
                                ? static_cast<int>(std::lround(d * 100.0))
                                : static_cast<int>(std::lround(d));
            outDeadzone = std::clamp(pct, 0, 30);
            return true;
        }
        return false;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return false;
    }
    outDeadzone = std::clamp(static_cast<int>(parsed), 0, 30);
    return true;
}

bool TryParsePhotoModeMouseSensitivity(std::string_view raw, float& outSens) {
    std::string v = Unquote(raw);
    bool isPercent = false;
    if (!v.empty() && v.back() == '%') {
        isPercent = true;
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    const double d = std::strtod(v.c_str(), &endPtr);
    if (endPtr == v.c_str() || *endPtr != '\0' || !std::isfinite(d) || d <= 0.0) {
        return false;
    }
    const double val = isPercent ? (d / 100.0) : d;
    outSens = std::clamp(static_cast<float>(val), 0.1f, 5.0f);
    return true;
}

bool TryParseResolutionScale(std::string_view raw, int& outScale) {
    std::string v = Unquote(raw);
    if (!v.empty() && v.back() == '%') {
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return false;
    }

    if (v.find('.') != std::string::npos) {
        char* endPtr = nullptr;
        const double d = std::strtod(v.c_str(), &endPtr);
        if (endPtr != v.c_str() && *endPtr == '\0' && std::isfinite(d) && d > 0.0) {
            const int pct = (d <= 5.0)
                                ? static_cast<int>(std::lround(d * 100.0))
                                : static_cast<int>(std::lround(d));
            outScale = std::clamp(pct, 50, 150);
            return true;
        }
        return false;
    }

    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return false;
    }
    outScale = std::clamp(static_cast<int>(parsed), 50, 150);
    return true;
}

bool TryParsePhotoModeKeyboardKey(std::string_view raw, int& outKey) {
    const std::string v = Unquote(raw);
    if (v.empty()) {
        return false;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 0);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return false;
    }
    if (parsed < 2 || parsed > 0xFE) {
        return false;
    }
    outKey = static_cast<int>(parsed);
    return true;
}

void ParseBlazeRedirector(std::string_view raw, char (&out)[256]) noexcept {
    std::memset(out, 0, sizeof(out));
    const std::string v = Unquote(raw);
    if (v.empty() || v.size() > 253u) {
        return;
    }
    // Accept only bare DNS hostnames or IPv4 literals (no port/scheme/path/whitespace).
    if (v.front() == '.' || v.front() == '-' || v.back() == '-' || v.back() == '.') {
        return;
    }
    char prev = '\0';
    for (char ch : v) {
        const unsigned char u = static_cast<unsigned char>(ch);
        const bool ok =
            (u >= 'a' && u <= 'z') ||
            (u >= 'A' && u <= 'Z') ||
            (u >= '0' && u <= '9') ||
            u == '.' || u == '-';
        if (!ok || (ch == '.' && prev == '.')) {
            return;
        }
        prev = ch;
    }
    std::memcpy(out, v.data(), v.size());
    out[v.size()] = '\0';
}

std::string FormatHexByteValue(int value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    const unsigned int u = static_cast<unsigned int>(value) & 0xFFu;
    std::string out = "0x00";
    out[2] = kHex[(u >> 4) & 0x0Fu];
    out[3] = kHex[u & 0x0Fu];
    return out;
}

bool TryParsePhotoModeCaptureScale(std::string_view raw, int& outScale) {
    std::string tok = NormalizeToken(raw);
    if (!tok.empty() && tok.back() == '%') {
        tok.pop_back();
    }
    if (tok == "current" || tok == "native" || tok == "default" || tok == "100" || tok == "0") {
        outScale = 0;
        return true;
    }
    if (tok == "150" || tok == "1.5" || tok == "1.5x" || tok == "1") {
        outScale = 1;
        return true;
    }
    if (tok == "200" || tok == "2.0" || tok == "2x" || tok == "2") {
        outScale = 2;
        return true;
    }
    int parsed = 0;
    if (TryParseInt(raw, parsed)) {
        outScale = std::clamp(parsed, 0, 2);
        return true;
    }
    return false;
}

Config SanitizeConfig(Config cfg) noexcept {
    if (cfg.maxFps < 0) {
        cfg.maxFps = -1;
    } else if (cfg.maxFps == 0) {
        cfg.maxFps = 0;
    } else {
        cfg.maxFps = std::clamp(cfg.maxFps, 30, 10000);
    }

    const int rx = static_cast<int>(cfg.nvidiaReflex);
    if (rx < static_cast<int>(ReflexMode::Off) || rx > static_cast<int>(ReflexMode::Boost)) {
        cfg.nvidiaReflex = ReflexMode::On;
    }

    const int wm = static_cast<int>(cfg.windowMode);
    if (wm < static_cast<int>(WindowMode::Windowed) || wm > static_cast<int>(WindowMode::Fullscreen)) {
        cfg.windowMode = WindowMode::Borderless;
    }

    const int aa = static_cast<int>(cfg.antiAliasing);
    if (aa < static_cast<int>(AntiAliasingMode::None) || aa > static_cast<int>(AntiAliasingMode::Fsr4)) {
        cfg.antiAliasing = AntiAliasingMode::Smaa;
    }

    const uint8_t up = static_cast<uint8_t>(cfg.upscalerPreset);
    if (up > static_cast<uint8_t>(UpscalerPreset::UltraPerformance)) {
        cfg.upscalerPreset = UpscalerPreset::Quality;
    }

    if (!std::isfinite(cfg.upscalerSharpness)) {
        cfg.upscalerSharpness = 0.50f;
    } else {
        cfg.upscalerSharpness = std::clamp(cfg.upscalerSharpness, 0.0f, 1.0f);
    }

    const int tm = static_cast<int>(cfg.tonemapper);
    if (tm < static_cast<int>(TonemapperMode::Default) || tm > static_cast<int>(TonemapperMode::GT7)) {
        cfg.tonemapper = TonemapperMode::Default;
    }

    const int ao = static_cast<int>(cfg.ambientOcclusion);
    if (ao < static_cast<int>(AmbientOcclusionMode::Default) || ao > static_cast<int>(AmbientOcclusionMode::Vbao)) {
        cfg.ambientOcclusion = AmbientOcclusionMode::Default;
    }

    const int lq = static_cast<int>(cfg.lightingQuality);
    if (lq < static_cast<int>(LightingQualityMode::Default) || lq > static_cast<int>(LightingQualityMode::Unleashed)) {
        cfg.lightingQuality = LightingQualityMode::Default;
    }

    const int rq = static_cast<int>(cfg.reflectionQuality);
    if (rq < static_cast<int>(ReflectionQualityMode::Default) || rq > static_cast<int>(ReflectionQualityMode::Unleashed)) {
        cfg.reflectionQuality = ReflectionQualityMode::Default;
    }

    cfg.resolutionScale = std::clamp(cfg.resolutionScale, GetMinManualResolutionScale(cfg.antiAliasing), 150);
    cfg.masterVolume = std::clamp(cfg.masterVolume, 0, 100);
    cfg.stickDeadzone = std::clamp(cfg.stickDeadzone, 0, 30);
    if (!std::isfinite(cfg.photoModeMouseSensitivity)) {
        cfg.photoModeMouseSensitivity = 1.0f;
    } else {
        cfg.photoModeMouseSensitivity = std::clamp(cfg.photoModeMouseSensitivity, 0.1f, 5.0f);
    }

    const int spk = static_cast<int>(cfg.speakers);
    if (spk < static_cast<int>(AudioSpeakersMode::Stereo) ||
        spk > static_cast<int>(AudioSpeakersMode::Surround71)) {
        cfg.speakers = AudioSpeakersMode::Stereo;
    }

    if (cfg.photoModeKeyboardKey < 2 || cfg.photoModeKeyboardKey > 0xFE) {
        cfg.photoModeKeyboardKey = 0x3C; // DIK_F2
    }
    const int ll = static_cast<int>(cfg.logLevel);
    if (ll < static_cast<int>(LogLevel::Off) || ll > static_cast<int>(LogLevel::Debug)) {
        cfg.logLevel = LogLevel::Info;
    }

    cfg.photoModeCaptureScale = std::clamp(cfg.photoModeCaptureScale, 0, 2);
    cfg.blazeRedirector[sizeof(cfg.blazeRedirector) - 1u] = '\0';
    char sanitizedRedirector[256]{};
    ParseBlazeRedirector(cfg.blazeRedirector, sanitizedRedirector);
    std::memcpy(cfg.blazeRedirector, sanitizedRedirector, sizeof(cfg.blazeRedirector));
    return cfg;
}

const char* FormatAudioSpeakersValue(AudioSpeakersMode mode) noexcept {
    switch (mode) {
        case AudioSpeakersMode::Stereo:     return "Stereo";
        case AudioSpeakersMode::Headphones: return "Headphones";
        case AudioSpeakersMode::Surround51: return "5.1";
        case AudioSpeakersMode::Surround71: return "7.1";
        default:                            return "Stereo";
    }
}

const char* FormatWindowModeValue(WindowMode mode) noexcept {
    switch (mode) {
        case WindowMode::Windowed:   return "windowed";
        case WindowMode::Borderless: return "borderless";
        case WindowMode::Fullscreen: return "fullscreen";
        default:                     return "borderless";
    }
}

const char* FormatAntiAliasingValue(AntiAliasingMode mode) noexcept {
    switch (mode) {
        case AntiAliasingMode::None:       return "none";
        case AntiAliasingMode::FxaaLow:    return "fxaalow";
        case AntiAliasingMode::FxaaMedium: return "fxaamedium";
        case AntiAliasingMode::Fxaa:       return "fxaa";
        case AntiAliasingMode::Smaa:       return "smaa";
        case AntiAliasingMode::SmaaT2x:    return "smaat2x";
        case AntiAliasingMode::Fsr3:       return "fsr3";
        case AntiAliasingMode::Fsr4:       return "fsr4";
        default:                           return "smaa";
    }
}

const char* FormatUpscalerPresetValue(UpscalerPreset preset) noexcept {
    switch (preset) {
        case UpscalerPreset::NativeAA:         return "NativeAA";
        case UpscalerPreset::Quality:          return "Quality";
        case UpscalerPreset::Balanced:         return "Balanced";
        case UpscalerPreset::Performance:      return "Performance";
        case UpscalerPreset::UltraPerformance: return "UltraPerformance";
        default:                               return "Quality";
    }
}

const char* FormatBoolValue(bool v) noexcept {
    return v ? "true" : "false";
}

std::string FormatFixedFloatValue(float v) {
    const float clamped = std::isfinite(v) ? v : 1.0f;
    const int scaled    = static_cast<int>(std::lround(static_cast<double>(clamped) * 100.0));
    const bool neg      = (scaled < 0);
    const int absScaled = neg ? -scaled : scaled;
    const int whole     = absScaled / 100;
    const int frac      = absScaled % 100;
    std::string out;
    if (neg && absScaled > 0) {
        out.push_back('-');
    }
    out += std::to_string(whole);
    out.push_back('.');
    out.push_back(static_cast<char>('0' + (frac / 10)));
    if ((frac % 10) != 0) {
        out.push_back(static_cast<char>('0' + (frac % 10)));
    }
    return out;
}

const char* FormatReflexModeValue(ReflexMode mode) noexcept {
    switch (mode) {
        case ReflexMode::Off:   return "Off";
        case ReflexMode::Boost: return "Boost";
        case ReflexMode::On:
        default:                return "On";
    }
}

std::filesystem::path ResolveDefaultIniPath() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return std::filesystem::path(L"RivalsUnleashed.ini");
    }
    return std::filesystem::path(buf).parent_path() / L"RivalsUnleashed.ini";
}

std::string ReplaceKeyLineValue(std::string_view rawLine, std::string_view canonicalKey, std::string_view newVal) {
    // Preserve leading indentation and any trailing inline comment (`; ...` or `# ...`).
    size_t indentEnd = 0;
    while (indentEnd < rawLine.size() &&
           (rawLine[indentEnd] == ' ' || rawLine[indentEnd] == '\t')) {
        ++indentEnd;
    }
    const std::string_view leading = rawLine.substr(0, indentEnd);

    const size_t commentPos = FindInlineCommentPos(rawLine);
    std::string suffix;
    if (commentPos != std::string_view::npos) {
        size_t wsStart = commentPos;
        while (wsStart > indentEnd &&
               (rawLine[wsStart - 1] == ' ' || rawLine[wsStart - 1] == '\t')) {
            --wsStart;
        }
        if (wsStart < commentPos) {
            suffix = std::string(rawLine.substr(wsStart));
        } else {
            suffix = " " + std::string(rawLine.substr(commentPos));
        }
    }

    std::string rebuilt;
    rebuilt.reserve(leading.size() + canonicalKey.size() + 3 + newVal.size() + suffix.size());
    rebuilt.append(leading);
    rebuilt.append(canonicalKey);
    rebuilt.append(newVal.empty() ? " =" : " = ");
    rebuilt.append(newVal);
    rebuilt.append(suffix);
    return rebuilt;
}

struct ScopedExclusiveSrwLock {
    SRWLOCK* lock;
    explicit ScopedExclusiveSrwLock(SRWLOCK* l) noexcept : lock(l) {
        AcquireSRWLockExclusive(lock);
    }
    ~ScopedExclusiveSrwLock() {
        ReleaseSRWLockExclusive(lock);
    }
    ScopedExclusiveSrwLock(const ScopedExclusiveSrwLock&) = delete;
    ScopedExclusiveSrwLock& operator=(const ScopedExclusiveSrwLock&) = delete;
};

} // namespace

Config Config::Get() {
    AcquireSRWLockShared(&g_configLock);
    const Config snap = g_config;
    ReleaseSRWLockShared(&g_configLock);
    return snap;
}

Config Config::GetShippedDefaults() {
    return Config{};
}

void Config::SetIniPath(const std::filesystem::path& iniPath) {
    AcquireSRWLockExclusive(&g_configLock);
    *g_iniPath = iniPath;
    ReleaseSRWLockExclusive(&g_configLock);
}

void Config::Update(const Config& updated) {
    const Config sanitized = SanitizeConfig(updated);
    AcquireSRWLockExclusive(&g_configLock);
    g_config = sanitized;
    g_singlePlayerPauseEnabled.store(sanitized.singlePlayerPause, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_configLock);
    ru::state::NotifyPausedSceneDirty();
    events::DispatchConfigChanged(sanitized);
}

bool Config::IsSinglePlayerPauseEnabled() noexcept {
    return g_singlePlayerPauseEnabled.load(std::memory_order_acquire);
}

void Config::SetSinglePlayerPauseEnabled(bool enabled) noexcept {
    AcquireSRWLockExclusive(&g_configLock);
    g_config.singlePlayerPause = enabled;
    g_singlePlayerPauseEnabled.store(enabled, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_configLock);
}

void Config::FlushLoadDiagnostics() noexcept {
    IniLoadReport report{};
    Config snap{};
    std::filesystem::path iniPathSnap{};
    {
        AcquireSRWLockExclusive(&g_configLock);
        report = g_loadReport;
        snap   = g_config;
        try {
            iniPathSnap = *g_iniPath;
        } catch (...) {
        }
        g_loadReport.warningCount       = 0u;
        g_loadReport.droppedWarnings    = 0u;
        g_loadReport.usedLegacyDebugLog = false;
        ReleaseSRWLockExclusive(&g_configLock);
    }

    std::string pathUtf8;
    try {
        pathUtf8 = ru::mem::WideToUtf8(iniPathSnap.native());
    } catch (...) {
    }
    const char* const pathStr = pathUtf8.empty() ? "RivalsUnleashed.ini" : pathUtf8.c_str();
    if (report.outcome == IniLoadOutcome::OpenFailed) {
        log::Error(
            "Config: failed to open '%s' (err=%lu); using built-in defaults (LogLevel=%s, MaxFps=%d).",
            pathStr,
            static_cast<unsigned long>(report.openError),
            log::FormatLogLevel(snap.logLevel),
            snap.maxFps);
    } else if (report.outcome == IniLoadOutcome::NotFound) {
        log::Info(
            "RivalsUnleashed.ini not found; using built-in defaults (LogLevel=%s, MaxFps=%d).",
            log::FormatLogLevel(snap.logLevel),
            snap.maxFps);
    } else {
        log::Info(
            "Loaded configuration from %s (LogLevel=%s).",
            pathStr,
            log::FormatLogLevel(snap.logLevel));
    }

    if (report.usedLegacyDebugLog) {
        log::Debug(
            "Config: mapped legacy DebugLog key to LogLevel=%s (prefer LogLevel = Off|Error|Warn|Info|Debug under [Diagnostics]).",
            log::FormatLogLevel(snap.logLevel));
    }
    for (uint32_t i = 0; i < report.warningCount; ++i) {
        log::Warn("%s", report.warnings[i]);
    }
    if (report.droppedWarnings > 0u) {
        log::Warn("Config: %u additional INI warning(s) omitted.", report.droppedWarnings);
    }
}

bool Config::Load(const std::filesystem::path& iniPath) {
    Config loaded{};
    IniLoadReport report{};

    std::error_code ec;
    const bool fileExists = std::filesystem::exists(iniPath, ec) && !ec;

    {
        AcquireSRWLockExclusive(&g_configLock);
        if (fileExists || g_iniPath->empty()) {
            *g_iniPath = iniPath;
        }
        ReleaseSRWLockExclusive(&g_configLock);
    }

    if (!fileExists) {
        report.outcome = IniLoadOutcome::NotFound;
        AcquireSRWLockExclusive(&g_configLock);
        g_config     = loaded;
        g_loadReport = report;
        g_singlePlayerPauseEnabled.store(loaded.singlePlayerPause, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_configLock);
        return false;
    }

    std::ifstream file(iniPath, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        report.outcome   = IniLoadOutcome::OpenFailed;
        report.openError = GetLastError();
        AcquireSRWLockExclusive(&g_configLock);
        g_config     = loaded;
        g_loadReport = report;
        g_singlePlayerPauseEnabled.store(loaded.singlePlayerPause, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_configLock);
        return false;
    }

    report.outcome = IniLoadOutcome::Loaded;

    std::string section;
    std::string line;
    size_t lineNum = 0;
    bool firstLine = true;
    bool hasAmbientOcclusionKey = false;
    bool hasLogLevelKey = false;

    while (std::getline(file, line)) {
        ++lineNum;
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        const std::string cleaned = StripInlineComment(line);
        if (cleaned.empty()) {
            continue;
        }

        if (cleaned.front() == '[' && cleaned.back() == ']') {
            section = ToLowerAscii(Trim(std::string_view(cleaned).substr(1, cleaned.size() - 2)));
            continue;
        }

        const size_t eqPos = cleaned.find('=');
        if (eqPos == std::string::npos) {
            continue;
        }

        const std::string key = ToLowerAscii(Trim(std::string_view(cleaned).substr(0, eqPos)));
        const std::string val = Trim(std::string_view(cleaned).substr(eqPos + 1));

        const bool isDisplayGraphicsOrFramerate =
            (section == "displayandinput" || section == "display" || section == "graphics" ||
             section == "framerate" || section.empty());

        if (isDisplayGraphicsOrFramerate) {
            if (key == "windowmode") {
                WindowMode parsedMode = loaded.windowMode;
                if (TryParseWindowMode(val, parsedMode)) {
                    loaded.windowMode = parsedMode;
                } else {
                    RecordLoadWarning(report, lineNum, "WindowMode", val, "expected windowed|borderless|fullscreen");
                }
                continue;
            }
            if (key == "antialiasing") {
                AntiAliasingMode parsedAa = loaded.antiAliasing;
                if (TryParseAntiAliasing(val, parsedAa)) {
                    loaded.antiAliasing = parsedAa;
                } else {
                    RecordLoadWarning(report, lineNum, "AntiAliasing", val, "expected none|fxaalow|fxaamedium|fxaa|smaa|smaat2x|fsr3|fsr4");
                }
                continue;
            }
            if (key == "resolutionscale") {
                int parsedScale = loaded.resolutionScale;
                if (TryParseResolutionScale(val, parsedScale)) {
                    loaded.resolutionScale = parsedScale;
                } else {
                    RecordLoadWarning(report, lineNum, "ResolutionScale", val, "expected 50..150 or 0.50..1.50");
                }
                continue;
            }
            if (key == "upscalerpreset") {
                UpscalerPreset parsedPreset = loaded.upscalerPreset;
                if (TryParseUpscalerPreset(val, parsedPreset)) {
                    loaded.upscalerPreset = parsedPreset;
                } else {
                    RecordLoadWarning(report, lineNum, "UpscalerPreset", val, "expected NativeAA|Quality|Balanced|Performance|UltraPerformance");
                }
                continue;
            }
            if (key == "upscalersharpness") {
                float parsedSharp = loaded.upscalerSharpness;
                if (TryParseUnitSharpness(val, parsedSharp)) {
                    loaded.upscalerSharpness = parsedSharp;
                } else {
                    RecordLoadWarning(report, lineNum, "UpscalerSharpness", val, "expected 0.0..1.0");
                }
                continue;
            }
            if (key == "fsr1sharpness" || key == "fsr3sharpness" || key == "fsr4sharpness") {
                continue;
            }
            if (key == "ambientocclusion") {
                AmbientOcclusionMode parsedAo = loaded.ambientOcclusion;
                if (TryParseAmbientOcclusion(val, parsedAo)) {
                    loaded.ambientOcclusion = parsedAo;
                    hasAmbientOcclusionKey = true;
                } else {
                    RecordLoadWarning(report, lineNum, "AmbientOcclusion", val, "expected Default|HbaoFull|VBAO");
                }
                continue;
            }
            if (key == "hbaofull") {
                if (!hasAmbientOcclusionKey) {
                    bool legacyFull = false;
                    if (TryParseBool(val, legacyFull)) {
                        loaded.ambientOcclusion = legacyFull ? AmbientOcclusionMode::HbaoFull : AmbientOcclusionMode::Default;
                    } else {
                        RecordLoadWarning(report, lineNum, "HbaoFull", val, "expected true|false");
                    }
                }
                continue;
            }
            if (key == "tonemapper") {
                TonemapperMode parsedTm = loaded.tonemapper;
                if (TryParseTonemapper(val, parsedTm)) {
                    loaded.tonemapper = parsedTm;
                } else {
                    RecordLoadWarning(report, lineNum, "Tonemapper", val, "expected Default|AgX|GT7");
                }
                continue;
            }
            if (key == "lightingquality" || key == "shadowquality") {
                LightingQualityMode parsedLq = loaded.lightingQuality;
                if (TryParseLightingQuality(val, parsedLq)) {
                    loaded.lightingQuality = parsedLq;
                } else {
                    RecordLoadWarning(report, lineNum, "LightingQuality", val, "expected Default|Unleashed");
                }
                continue;
            }
            if (key == "reflectionquality") {
                ReflectionQualityMode parsedRq = loaded.reflectionQuality;
                if (TryParseReflectionQuality(val, parsedRq)) {
                    loaded.reflectionQuality = parsedRq;
                } else {
                    RecordLoadWarning(report, lineNum, "ReflectionQuality", val, "expected Default|Unleashed");
                }
                continue;
            }
            if (key == "antilag2") {
                bool b = loaded.antiLag2;
                if (TryParseBool(val, b)) {
                    loaded.antiLag2 = b;
                } else {
                    RecordLoadWarning(report, lineNum, "AntiLag2", val, "expected true|false");
                }
                continue;
            }
            if (key == "reflex") {
                ReflexMode parsedReflex = loaded.nvidiaReflex;
                if (TryParseReflexMode(val, parsedReflex)) {
                    loaded.nvidiaReflex = parsedReflex;
                } else {
                    RecordLoadWarning(report, lineNum, "Reflex", val, "expected Off|On|Boost");
                }
                continue;
            }
        }

        if (section == "framerate" || section.empty()) {
            if (key == "maxfps") {
                const std::string lowVal = ToLowerAscii(Unquote(val));
                if (lowVal == "auto" || lowVal == "display" || lowVal == "monitor" ||
                    lowVal == "refresh" || lowVal == "refreshrate" || lowVal == "native") {
                    loaded.maxFps = -1;
                    continue;
                }
                if (lowVal == "unlimited" || lowVal == "uncapped" || lowVal == "none" || lowVal == "off") {
                    loaded.maxFps = 0;
                    continue;
                }

                int fps = 0;
                if (TryParseInt(val, fps)) {
                    if (fps < 0) {
                        fps = -1;
                    } else if (fps == 0) {
                        fps = 0;
                    } else if (fps < 30) {
                        fps = 30;
                    } else if (fps > 10000) {
                        fps = 10000;
                    }
                    loaded.maxFps = fps;
                } else {
                    RecordLoadWarning(report, lineNum, "MaxFps", val, "expected -1, 0, >=30, auto, or unlimited");
                }
                continue;
            }
            if (key == "vsync") {
                bool parsedVsync = loaded.vsync;
                if (TryParseBool(val, parsedVsync)) {
                    loaded.vsync = parsedVsync;
                } else {
                    int legacyVs = 0;
                    if (TryParseInt(val, legacyVs) && legacyVs == -1) {
                        // Legacy -1 ("game default (on)") migrates silently to true.
                        loaded.vsync = true;
                    } else {
                        RecordLoadWarning(report, lineNum, "VSync", val, "expected true|false|1|0");
                    }
                }
                continue;
            }
        }

        if (section == "audio" || section.empty()) {
            if (key == "mastervolume") {
                int vol = loaded.masterVolume;
                if (TryParseMasterVolume(val, vol)) {
                    loaded.masterVolume = vol;
                } else {
                    RecordLoadWarning(report, lineNum, "MasterVolume", val, "expected 0..100");
                }
                continue;
            }
            if (key == "speakers") {
                AudioSpeakersMode parsedSpeakers = loaded.speakers;
                if (TryParseAudioSpeakers(val, parsedSpeakers)) {
                    loaded.speakers = parsedSpeakers;
                } else {
                    RecordLoadWarning(report, lineNum, "Speakers", val, "expected Stereo|Headphones|5.1|7.1");
                }
                continue;
            }
        }

        if (section == "displayandinput" || section.empty()) {
            if (key == "useflipmodel") {
                bool b = loaded.useFlipModel;
                if (TryParseBool(val, b)) {
                    loaded.useFlipModel = b;
                } else {
                    RecordLoadWarning(report, lineNum, "UseFlipModel", val, "expected true|false");
                }
                continue;
            }
            if (key == "enableimpulsetriggers") {
                bool b = loaded.enableImpulseTriggers;
                if (TryParseBool(val, b)) {
                    loaded.enableImpulseTriggers = b;
                } else {
                    RecordLoadWarning(report, lineNum, "EnableImpulseTriggers", val, "expected true|false");
                }
                continue;
            }
            if (key == "mutecontrollerrumbleonkeyboard") {
                bool b = loaded.muteControllerRumbleOnKeyboard;
                if (TryParseBool(val, b)) {
                    loaded.muteControllerRumbleOnKeyboard = b;
                } else {
                    RecordLoadWarning(report, lineNum, "MuteControllerRumbleOnKeyboard", val, "expected true|false");
                }
                continue;
            }
            if (key == "stickdeadzone") {
                int dz = loaded.stickDeadzone;
                if (TryParseStickDeadzone(val, dz)) {
                    loaded.stickDeadzone = dz;
                } else {
                    RecordLoadWarning(report, lineNum, "StickDeadzone", val, "expected 0..30");
                }
                continue;
            }
        }

        if (section == "gameplay" || section.empty()) {
            if (key == "skipservershutdownpopups") {
                bool b = loaded.skipServerShutdownPopups;
                if (TryParseBool(val, b)) {
                    loaded.skipServerShutdownPopups = b;
                } else {
                    RecordLoadWarning(report, lineNum, "SkipServerShutdownPopups", val, "expected true|false");
                }
                continue;
            }
            if (key == "blazeredirector") {
                ParseBlazeRedirector(val, loaded.blazeRedirector);
                const std::string unquoted = Unquote(val);
                if (!unquoted.empty() && loaded.blazeRedirector[0] == '\0') {
                    RecordLoadWarning(report, lineNum, "BlazeRedirector", unquoted, "expected bare hostname or IPv4 without scheme or port");
                }
                continue;
            }
            if (key == "skipintro") {
                bool b = loaded.skipIntro;
                if (TryParseBool(val, b)) {
                    loaded.skipIntro = b;
                } else {
                    RecordLoadWarning(report, lineNum, "SkipIntro", val, "expected true|false");
                }
                continue;
            }
            if (key == "singleplayerpause") {
                bool b = loaded.singlePlayerPause;
                if (TryParseBool(val, b)) {
                    loaded.singlePlayerPause = b;
                } else {
                    RecordLoadWarning(report, lineNum, "SinglePlayerPause", val, "expected true|false");
                }
                continue;
            }
        }

        if (section == "discord" || section.empty()) {
            if (key == "enablediscordrichpresence") {
                bool b = loaded.enableDiscordRichPresence;
                if (TryParseBool(val, b)) {
                    loaded.enableDiscordRichPresence = b;
                } else {
                    RecordLoadWarning(report, lineNum, "EnableDiscordRichPresence", val, "expected true|false");
                }
                continue;
            }
        }

        if (section == "photomode" || section.empty()) {
            if (key == "enablephotomode") {
                bool b = loaded.enablePhotoMode;
                if (TryParseBool(val, b)) {
                    loaded.enablePhotoMode = b;
                } else {
                    RecordLoadWarning(report, lineNum, "EnablePhotoMode", val, "expected true|false");
                }
                continue;
            }
            if (key == "photomodekeyboardkey") {
                int k = loaded.photoModeKeyboardKey;
                if (TryParsePhotoModeKeyboardKey(val, k)) {
                    loaded.photoModeKeyboardKey = k;
                } else {
                    RecordLoadWarning(report, lineNum, "PhotoModeKeyboardKey", val, "expected DIK scancode 0x02..0xFE");
                }
                continue;
            }
            if (key == "photomodecapturescale") {
                int cs = loaded.photoModeCaptureScale;
                if (TryParsePhotoModeCaptureScale(val, cs)) {
                    loaded.photoModeCaptureScale = cs;
                } else {
                    RecordLoadWarning(report, lineNum, "PhotoModeCaptureScale", val, "expected 0|1|2 or 100|150|200");
                }
                continue;
            }
            if (key == "photomodecroptoguide") {
                bool b = loaded.photoModeCropToGuide;
                if (TryParseBool(val, b)) {
                    loaded.photoModeCropToGuide = b;
                } else {
                    RecordLoadWarning(report, lineNum, "PhotoModeCropToGuide", val, "expected true|false");
                }
                continue;
            }
            if (key == "photomodemousesensitivity") {
                float sens = loaded.photoModeMouseSensitivity;
                if (TryParsePhotoModeMouseSensitivity(val, sens)) {
                    loaded.photoModeMouseSensitivity = sens;
                } else {
                    RecordLoadWarning(report, lineNum, "PhotoModeMouseSensitivity", val, "expected 0.1..5.0");
                }
                continue;
            }
        }

        if (section == "diagnostics" || section.empty()) {
            if (key == "loglevel") {
                LogLevel parsedLevel = loaded.logLevel;
                if (TryParseLogLevel(val, parsedLevel)) {
                    loaded.logLevel = parsedLevel;
                    hasLogLevelKey = true;
                    report.usedLegacyDebugLog = false;
                } else {
                    RecordLoadWarning(report, lineNum, "LogLevel", val, "expected Off|Error|Warn|Info|Debug");
                }
                continue;
            }
            if (key == "debuglog") {
                if (!hasLogLevelKey) {
                    bool dbg = false;
                    if (TryParseBool(val, dbg)) {
                        loaded.logLevel = dbg ? LogLevel::Debug : LogLevel::Info;
                        report.usedLegacyDebugLog = true;
                    } else {
                        RecordLoadWarning(report, lineNum, "DebugLog", val, "expected true|false");
                    }
                }
                continue;
            }
            if (key == "hangwatchdog") {
                bool b = loaded.hangWatchdog;
                if (TryParseBool(val, b)) {
                    loaded.hangWatchdog = b;
                } else {
                    RecordLoadWarning(report, lineNum, "HangWatchdog", val, "expected true|false");
                }
                continue;
            }
        }
    }

    loaded = SanitizeConfig(loaded);

    AcquireSRWLockExclusive(&g_configLock);
    g_config     = loaded;
    g_loadReport = report;
    g_singlePlayerPauseEnabled.store(loaded.singlePlayerPause, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_configLock);
    return true;
}

bool Config::Save() {
    ScopedExclusiveSrwLock saveGuard(&g_saveLock);

    Config snap{};
    std::filesystem::path targetPath{};
    {
        AcquireSRWLockShared(&g_configLock);
        snap = g_config;
        targetPath = *g_iniPath;
        ReleaseSRWLockShared(&g_configLock);
    }

    snap = SanitizeConfig(snap);
    if (targetPath.empty()) {
        targetPath = ResolveDefaultIniPath();
        AcquireSRWLockExclusive(&g_configLock);
        if (g_iniPath->empty()) {
            *g_iniPath = targetPath;
        } else {
            targetPath = *g_iniPath;
        }
        ReleaseSRWLockExclusive(&g_configLock);
    }

    const std::string valMaxFps          = std::to_string(snap.maxFps);
    const std::string valVsync           = FormatBoolValue(snap.vsync);
    const std::string valAntiLag2        = FormatBoolValue(snap.antiLag2);
    const std::string valNvidiaReflex    = FormatReflexModeValue(snap.nvidiaReflex);
    const std::string valWindowMode      = FormatWindowModeValue(snap.windowMode);
    const std::string valAntiAliasing    = FormatAntiAliasingValue(snap.antiAliasing);
    const std::string valResolutionScale  = std::to_string(snap.resolutionScale);
    const std::string valUpscalerPreset    = FormatUpscalerPresetValue(snap.upscalerPreset);
    const std::string valUpscalerSharpness = FormatFixedFloatValue(snap.upscalerSharpness);
    const std::string valAmbientOcclusion = FormatAmbientOcclusionValue(snap.ambientOcclusion);
    const std::string valLegacyHbaoFull   = FormatBoolValue(snap.ambientOcclusion == AmbientOcclusionMode::HbaoFull);
    const std::string valLightingQuality    = FormatLightingQualityValue(snap.lightingQuality);
    const std::string valReflectionQuality  = FormatReflectionQualityValue(snap.reflectionQuality);
    const std::string valTonemapper       = FormatTonemapperValue(snap.tonemapper);
    const std::string valMasterVolume    = std::to_string(snap.masterVolume);
    const std::string valSpeakers        = FormatAudioSpeakersValue(snap.speakers);
    const std::string valImpulseTriggers         = FormatBoolValue(snap.enableImpulseTriggers);
    const std::string valStickDeadzone           = std::to_string(snap.stickDeadzone);
    const std::string valSkipServerShutdownPopups = FormatBoolValue(snap.skipServerShutdownPopups);
    const std::string valBlazeRedirector          = snap.blazeRedirector;
    const std::string valSkipIntro               = FormatBoolValue(snap.skipIntro);
    const std::string valSinglePlayerPause       = FormatBoolValue(snap.singlePlayerPause);
    const std::string valEnableDiscordRP         = FormatBoolValue(snap.enableDiscordRichPresence);
    const std::string valEnablePhotoMode          = FormatBoolValue(snap.enablePhotoMode);
    const std::string valPhotoModeKeyboardKey     = FormatHexByteValue(snap.photoModeKeyboardKey);
    const std::string valPhotoModeCaptureScale    = std::to_string(snap.photoModeCaptureScale);
    const std::string valPhotoModeCropToGuide     = FormatBoolValue(snap.photoModeCropToGuide);
    const std::string valPhotoModeMouseSensitivity = FormatFixedFloatValue(snap.photoModeMouseSensitivity);

    std::string rawContent;
    {
        std::error_code ec;
        if (std::filesystem::exists(targetPath, ec) && !ec) {
            std::ifstream in(targetPath, std::ios::in | std::ios::binary);
            if (!in.is_open()) {
                log::Error(
                    "Config: failed to read existing INI '%s' before save (err=%lu).",
                    ru::mem::WideToUtf8(targetPath.native()).c_str(),
                    static_cast<unsigned long>(GetLastError()));
                return false;
            }
            in.seekg(0, std::ios::end);
            const std::streamoff sz = in.tellg();
            if (sz < 0 || sz >= (4 * 1024 * 1024)) {
                log::Error(
                    "Config: refusing to overwrite invalid/oversized INI '%s' (%lld bytes).",
                    ru::mem::WideToUtf8(targetPath.native()).c_str(),
                    static_cast<long long>(sz));
                return false;
            }
            if (sz > 0) {
                rawContent.resize(static_cast<size_t>(sz));
                in.seekg(0, std::ios::beg);
                if (!in.read(rawContent.data(), sz) || in.gcount() != sz) {
                    log::Error(
                        "Config: short read while loading '%s' before save.",
                        ru::mem::WideToUtf8(targetPath.native()).c_str());
                    return false;
                }
            }
        }
    }

    bool hasUtf8Bom = false;
    if (rawContent.size() >= 3 &&
        static_cast<unsigned char>(rawContent[0]) == 0xEF &&
        static_cast<unsigned char>(rawContent[1]) == 0xBB &&
        static_cast<unsigned char>(rawContent[2]) == 0xBF) {
        hasUtf8Bom = true;
        rawContent.erase(0, 3);
    }

    const bool useCrLf = (rawContent.empty() || rawContent.find("\r\n") != std::string::npos);
    const std::string_view newline = useCrLf ? "\r\n" : "\n";
    const bool hadTrailingNewline = (!rawContent.empty() && rawContent.back() == '\n');

    std::vector<std::string> lines;
    if (!rawContent.empty()) {
        size_t pos = 0;
        while (pos < rawContent.size()) {
            const size_t nl = rawContent.find('\n', pos);
            if (nl == std::string::npos) {
                std::string tail = rawContent.substr(pos);
                if (!tail.empty() && tail.back() == '\r') {
                    tail.pop_back();
                }
                lines.push_back(std::move(tail));
                break;
            }
            std::string seg = rawContent.substr(pos, nl - pos);
            if (!seg.empty() && seg.back() == '\r') {
                seg.pop_back();
            }
            lines.push_back(std::move(seg));
            pos = nl + 1;
        }
    }

    bool updatedMaxFps          = false;
    bool updatedVsync           = false;
    bool updatedAntiLag2        = false;
    bool updatedNvidiaReflex    = false;
    bool updatedWindowMode      = false;
    bool updatedAntiAliasing    = false;
    bool updatedResolutionScale  = false;
    bool updatedUpscalerPreset    = false;
    bool updatedUpscalerSharpness = false;
    bool updatedAmbientOcclusion = false;
    bool updatedLightingQuality    = false;
    bool updatedReflectionQuality  = false;
    bool updatedTonemapper       = false;
    bool updatedMasterVolume    = false;
    bool updatedSpeakers        = false;
    bool updatedImpulseTriggers          = false;
    bool updatedStickDeadzone            = false;
    bool updatedSkipServerShutdownPopups = false;
    bool updatedBlazeRedirector          = false;
    bool updatedSkipIntro                = false;
    bool updatedSinglePlayerPause      = false;
    bool updatedEnableDiscordRP        = false;
    bool updatedEnablePhotoMode          = false;
    bool updatedPhotoModeKeyboardKey     = false;
    bool updatedPhotoModeCaptureScale    = false;
    bool updatedPhotoModeCropToGuide     = false;
    bool updatedPhotoModeMouseSensitivity = false;
    bool hasGraphicsSection            = false;

    std::string section;
    std::vector<size_t> legacyLinesToStrip;
    for (size_t lineIdx = 0; lineIdx < lines.size(); ++lineIdx) {
        std::string& line = lines[lineIdx];
        const std::string cleaned = StripInlineComment(line);
        if (!cleaned.empty()) {
            if (cleaned.front() == '[' && cleaned.back() == ']') {
                section = ToLowerAscii(Trim(std::string_view(cleaned).substr(1, cleaned.size() - 2)));
                if (section == "graphics") {
                    hasGraphicsSection = true;
                }
            } else if (const size_t eqPos = cleaned.find('='); eqPos != std::string::npos) {
                const std::string rawKey = Trim(std::string_view(cleaned).substr(0, eqPos));
                const std::string key    = ToLowerAscii(rawKey);
                const bool isDisplayGraphicsOrFramerate =
                    (section == "displayandinput" || section == "display" || section == "graphics" ||
                     section == "framerate" || section.empty());

                if ((section == "framerate" || section.empty()) && key == "maxfps") {
                    line = ReplaceKeyLineValue(line, "MaxFps", valMaxFps);
                    updatedMaxFps = true;
                } else if ((section == "framerate" || section.empty()) && key == "vsync") {
                    line = ReplaceKeyLineValue(line, "VSync", valVsync);
                    updatedVsync = true;
                } else if (isDisplayGraphicsOrFramerate && key == "antilag2") {
                    line = ReplaceKeyLineValue(line, "AntiLag2", valAntiLag2);
                    updatedAntiLag2 = true;
                } else if (isDisplayGraphicsOrFramerate && key == "reflex") {
                    line = ReplaceKeyLineValue(line, "Reflex", valNvidiaReflex);
                    updatedNvidiaReflex = true;
                } else if (isDisplayGraphicsOrFramerate && key == "windowmode") {
                    line = ReplaceKeyLineValue(line, "WindowMode", valWindowMode);
                    updatedWindowMode = true;
                } else if (isDisplayGraphicsOrFramerate && key == "antialiasing") {
                    line = ReplaceKeyLineValue(line, "AntiAliasing", valAntiAliasing);
                    updatedAntiAliasing = true;
                } else if (isDisplayGraphicsOrFramerate && key == "resolutionscale") {
                    line = ReplaceKeyLineValue(line, "ResolutionScale", valResolutionScale);
                    updatedResolutionScale = true;
                } else if (isDisplayGraphicsOrFramerate &&
                           (key == "upscalerbackend" || key == "upscaler" || key == "taasharpness" ||
                            key == "fsr1sharpness" || key == "fsr3sharpness" || key == "fsr4sharpness")) {
                    legacyLinesToStrip.push_back(lineIdx);
                } else if (isDisplayGraphicsOrFramerate && key == "upscalerpreset") {
                    line = ReplaceKeyLineValue(line, "UpscalerPreset", valUpscalerPreset);
                    updatedUpscalerPreset = true;
                } else if (isDisplayGraphicsOrFramerate && key == "upscalersharpness") {
                    line = ReplaceKeyLineValue(line, "UpscalerSharpness", valUpscalerSharpness);
                    updatedUpscalerSharpness = true;
                } else if (isDisplayGraphicsOrFramerate && key == "ambientocclusion") {
                    line = ReplaceKeyLineValue(line, "AmbientOcclusion", valAmbientOcclusion);
                    updatedAmbientOcclusion = true;
                } else if (isDisplayGraphicsOrFramerate && key == "hbaofull") {
                    line = ReplaceKeyLineValue(line, "HbaoFull", valLegacyHbaoFull);
                } else if (isDisplayGraphicsOrFramerate && (key == "lightingquality" || key == "shadowquality")) {
                    line = ReplaceKeyLineValue(line, "LightingQuality", valLightingQuality);
                    updatedLightingQuality = true;
                } else if (isDisplayGraphicsOrFramerate && key == "reflectionquality") {
                    line = ReplaceKeyLineValue(line, "ReflectionQuality", valReflectionQuality);
                    updatedReflectionQuality = true;
                } else if (isDisplayGraphicsOrFramerate && key == "tonemapper") {
                    line = ReplaceKeyLineValue(line, "Tonemapper", valTonemapper);
                    updatedTonemapper = true;
                } else if ((section == "displayandinput" || section.empty()) && key == "enableimpulsetriggers") {
                    line = ReplaceKeyLineValue(line, "EnableImpulseTriggers", valImpulseTriggers);
                    updatedImpulseTriggers = true;
                } else if ((section == "displayandinput" || section.empty()) && key == "stickdeadzone") {
                    line = ReplaceKeyLineValue(line, "StickDeadzone", valStickDeadzone);
                    updatedStickDeadzone = true;
                } else if ((section == "audio" || section.empty()) && key == "mastervolume") {
                    line = ReplaceKeyLineValue(line, "MasterVolume", valMasterVolume);
                    updatedMasterVolume = true;
                } else if ((section == "audio" || section.empty()) && key == "speakers") {
                    line = ReplaceKeyLineValue(line, "Speakers", valSpeakers);
                    updatedSpeakers = true;
                } else if ((section == "gameplay" || section.empty()) && key == "skipservershutdownpopups") {
                    line = ReplaceKeyLineValue(
                        line, "SkipServerShutdownPopups", valSkipServerShutdownPopups);
                    updatedSkipServerShutdownPopups = true;
                } else if ((section == "gameplay" || section.empty()) && key == "blazeredirector") {
                    line = ReplaceKeyLineValue(line, "BlazeRedirector", valBlazeRedirector);
                    updatedBlazeRedirector = true;
                } else if ((section == "gameplay" || section.empty()) && key == "skipintro") {
                    line = ReplaceKeyLineValue(line, "SkipIntro", valSkipIntro);
                    updatedSkipIntro = true;
                } else if ((section == "gameplay" || section.empty()) && key == "singleplayerpause") {
                    line = ReplaceKeyLineValue(line, "SinglePlayerPause", valSinglePlayerPause);
                    updatedSinglePlayerPause = true;
                } else if ((section == "discord" || section.empty()) && key == "enablediscordrichpresence") {
                    line = ReplaceKeyLineValue(line, "EnableDiscordRichPresence", valEnableDiscordRP);
                    updatedEnableDiscordRP = true;
                } else if ((section == "photomode" || section.empty()) && key == "enablephotomode") {
                    line = ReplaceKeyLineValue(line, "EnablePhotoMode", valEnablePhotoMode);
                    updatedEnablePhotoMode = true;
                } else if ((section == "photomode" || section.empty()) && key == "photomodekeyboardkey") {
                    line = ReplaceKeyLineValue(line, "PhotoModeKeyboardKey", valPhotoModeKeyboardKey);
                    updatedPhotoModeKeyboardKey = true;
                } else if ((section == "photomode" || section.empty()) && key == "photomodecapturescale") {
                    line = ReplaceKeyLineValue(line, "PhotoModeCaptureScale", valPhotoModeCaptureScale);
                    updatedPhotoModeCaptureScale = true;
                } else if ((section == "photomode" || section.empty()) && key == "photomodecroptoguide") {
                    line = ReplaceKeyLineValue(line, "PhotoModeCropToGuide", valPhotoModeCropToGuide);
                    updatedPhotoModeCropToGuide = true;
                } else if ((section == "photomode" || section.empty()) && key == "photomodemousesensitivity") {
                    line = ReplaceKeyLineValue(line, "PhotoModeMouseSensitivity", valPhotoModeMouseSensitivity);
                    updatedPhotoModeMouseSensitivity = true;
                }
            }
        }
    }

    auto insertUnderSection = [&](std::string_view sectionTitle,
                                  std::string_view sectionLower,
                                  const std::string& kvLine) {
        size_t secHeaderIdx = lines.size();
        size_t nextSecIdx   = lines.size();

        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string cleaned = StripInlineComment(lines[i]);
            if (cleaned.size() >= 2 && cleaned.front() == '[' && cleaned.back() == ']') {
                const std::string s = ToLowerAscii(Trim(std::string_view(cleaned).substr(1, cleaned.size() - 2)));
                if (secHeaderIdx == lines.size()) {
                    if (s == sectionLower) {
                        secHeaderIdx = i;
                    }
                } else {
                    nextSecIdx = i;
                    break;
                }
            }
        }

        if (secHeaderIdx == lines.size()) {
            if (!lines.empty() && !Trim(lines.back()).empty()) {
                lines.emplace_back("");
            }
            lines.push_back("[" + std::string(sectionTitle) + "]");
            lines.push_back(kvLine);
            return;
        }

        // Insert right after the last key=value entry inside this section so trailing blank/comment
        // blocks preceding the next section remain intact.
        size_t insertPos = secHeaderIdx + 1;
        for (size_t i = secHeaderIdx + 1; i < nextSecIdx; ++i) {
            const std::string cleaned = StripInlineComment(lines[i]);
            if (!cleaned.empty() && cleaned.find('=') != std::string::npos) {
                insertPos = i + 1;
            }
        }
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertPos), kvLine);
    };

    for (auto it = legacyLinesToStrip.rbegin(); it != legacyLinesToStrip.rend(); ++it) {
        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(*it));
    }

    if (!updatedMaxFps) {
        insertUnderSection("Framerate", "framerate", "MaxFps = " + valMaxFps);
    }
    if (!updatedVsync) {
        insertUnderSection("Framerate", "framerate", "VSync = " + valVsync);
    }
    if (!updatedAntiLag2) {
        insertUnderSection("Framerate", "framerate", "AntiLag2 = " + valAntiLag2);
    }
    if (!updatedNvidiaReflex) {
        insertUnderSection("Framerate", "framerate", "Reflex = " + valNvidiaReflex);
    }
    if (!updatedWindowMode) {
        insertUnderSection("DisplayAndInput", "displayandinput", "WindowMode = " + valWindowMode);
    }
    if (!updatedAntiAliasing) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "AntiAliasing = " + valAntiAliasing);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "AntiAliasing = " + valAntiAliasing);
        }
    }
    if (!updatedResolutionScale) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "ResolutionScale = " + valResolutionScale);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "ResolutionScale = " + valResolutionScale);
        }
    }
    if (!updatedUpscalerPreset) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "UpscalerPreset = " + valUpscalerPreset);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "UpscalerPreset = " + valUpscalerPreset);
        }
    }
    if (!updatedUpscalerSharpness) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "UpscalerSharpness = " + valUpscalerSharpness);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "UpscalerSharpness = " + valUpscalerSharpness);
        }
    }
    if (!updatedAmbientOcclusion) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "AmbientOcclusion = " + valAmbientOcclusion);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "AmbientOcclusion = " + valAmbientOcclusion);
        }
    }
    if (!updatedLightingQuality) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "LightingQuality = " + valLightingQuality);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "LightingQuality = " + valLightingQuality);
        }
    }
    if (!updatedReflectionQuality) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "ReflectionQuality = " + valReflectionQuality);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "ReflectionQuality = " + valReflectionQuality);
        }
    }
    if (!updatedTonemapper) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "Tonemapper = " + valTonemapper);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "Tonemapper = " + valTonemapper);
        }
    }
    if (!updatedMasterVolume) {
        insertUnderSection("Audio", "audio", "MasterVolume = " + valMasterVolume);
    }
    if (!updatedSpeakers) {
        insertUnderSection("Audio", "audio", "Speakers = " + valSpeakers);
    }
    if (!updatedImpulseTriggers) {
        insertUnderSection("DisplayAndInput", "displayandinput", "EnableImpulseTriggers = " + valImpulseTriggers);
    }
    if (!updatedStickDeadzone) {
        insertUnderSection("DisplayAndInput", "displayandinput", "StickDeadzone = " + valStickDeadzone);
    }
    // Persist SkipServerShutdownPopups under [Gameplay]; when true, dead official EA
    // Blaze sign-in at boot is skipped automatically unless gosredirector.ea.com
    // resolves to an active custom server.
    if (!updatedSkipServerShutdownPopups) {
        insertUnderSection(
            "Gameplay",
            "gameplay",
            "SkipServerShutdownPopups = " + valSkipServerShutdownPopups +
                " ; When true, skips dead official EA Blaze sign-in at boot unless gosredirector.ea.com resolves to an active custom server");
    }
    if (!updatedBlazeRedirector && !valBlazeRedirector.empty()) {
        insertUnderSection("Gameplay", "gameplay", "BlazeRedirector = " + valBlazeRedirector);
    }
    if (!updatedSkipIntro) {
        insertUnderSection("Gameplay", "gameplay", "SkipIntro = " + valSkipIntro);
    }
    if (!updatedSinglePlayerPause) {
        insertUnderSection("Gameplay", "gameplay", "SinglePlayerPause = " + valSinglePlayerPause);
    }
    if (!updatedEnableDiscordRP) {
        insertUnderSection("Discord", "discord", "EnableDiscordRichPresence = " + valEnableDiscordRP);
    }
    if (!updatedEnablePhotoMode) {
        insertUnderSection("PhotoMode", "photomode", "EnablePhotoMode = " + valEnablePhotoMode);
    }
    if (!updatedPhotoModeKeyboardKey) {
        insertUnderSection("PhotoMode", "photomode", "PhotoModeKeyboardKey = " + valPhotoModeKeyboardKey);
    }
    if (!updatedPhotoModeCaptureScale) {
        insertUnderSection("PhotoMode", "photomode", "PhotoModeCaptureScale = " + valPhotoModeCaptureScale);
    }
    if (!updatedPhotoModeCropToGuide) {
        insertUnderSection("PhotoMode", "photomode", "PhotoModeCropToGuide = " + valPhotoModeCropToGuide);
    }
    if (!updatedPhotoModeMouseSensitivity) {
        insertUnderSection("PhotoMode", "photomode", "PhotoModeMouseSensitivity = " + valPhotoModeMouseSensitivity);
    }

    std::string outBytes;
    outBytes.reserve(rawContent.size() + 256);
    if (hasUtf8Bom) {
        outBytes.append("\xEF\xBB\xBF", 3);
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        outBytes.append(lines[i]);
        if (i + 1 < lines.size() || hadTrailingNewline || rawContent.empty()) {
            outBytes.append(newline);
        }
    }

    std::error_code dirEc;
    if (targetPath.has_parent_path()) {
        std::filesystem::create_directories(targetPath.parent_path(), dirEc);
    }

    std::filesystem::path tmpPath = targetPath;
    tmpPath += L".tmp";
    DWORD atomicSaveErr = 0u;
    {
        std::ofstream tmpOut(tmpPath, std::ios::out | std::ios::binary | std::ios::trunc);
        if (tmpOut.is_open()) {
            tmpOut.write(outBytes.data(), static_cast<std::streamsize>(outBytes.size()));
            tmpOut.flush();
            if (tmpOut.good()) {
                tmpOut.close();
                if (MoveFileExW(
                        tmpPath.c_str(),
                        targetPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
                    log::Debug("Config: saved settings to %s.", ru::mem::WideToUtf8(targetPath.native()).c_str());
                    return true;
                }
                atomicSaveErr = GetLastError();
            } else {
                atomicSaveErr = GetLastError();
                tmpOut.close();
            }
            std::error_code rmEc;
            std::filesystem::remove(tmpPath, rmEc);
        } else {
            atomicSaveErr = GetLastError();
        }
    }

    log::Warn(
        "Config: atomic INI save to '%s' failed (err=%lu); falling back to direct write.",
        ru::mem::WideToUtf8(targetPath.native()).c_str(),
        static_cast<unsigned long>(atomicSaveErr));

    std::ofstream directOut(targetPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!directOut.is_open()) {
        log::Error(
            "Config: failed to write '%s' (err=%lu).",
            ru::mem::WideToUtf8(targetPath.native()).c_str(),
            static_cast<unsigned long>(GetLastError()));
        return false;
    }
    directOut.write(outBytes.data(), static_cast<std::streamsize>(outBytes.size()));
    directOut.flush();
    if (!directOut.good()) {
        log::Error(
            "Config: write error while flushing '%s' (err=%lu).",
            ru::mem::WideToUtf8(targetPath.native()).c_str(),
            static_cast<unsigned long>(GetLastError()));
        return false;
    }
    log::Debug("Config: saved settings directly to %s.", ru::mem::WideToUtf8(targetPath.native()).c_str());
    return true;
}

AntiAliasingMode ResolveEffectiveAntiAliasingMode(const Config& cfg) noexcept {
    if (cfg.antiAliasing == AntiAliasingMode::Fsr3) {
        return state::IsFsr3Supported() ? AntiAliasingMode::Fsr3 : AntiAliasingMode::SmaaT2x;
    }
    if (cfg.antiAliasing == AntiAliasingMode::Fsr4) {
        return state::IsFsr4Supported() ? AntiAliasingMode::Fsr4 : AntiAliasingMode::SmaaT2x;
    }
    return cfg.antiAliasing;
}

} // namespace ru
