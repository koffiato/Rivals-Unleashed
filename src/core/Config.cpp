// SPDX-License-Identifier: MIT
#include "core/Config.h"
#include "core/NoDestruct.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace ru {
namespace {

SRWLOCK g_configLock = SRWLOCK_INIT;
SRWLOCK g_saveLock = SRWLOCK_INIT;
Config g_config{};
char g_invalidBlazeRedirector[256]{};
std::atomic<bool> g_singlePlayerPauseEnabled{true};
ru::NoDestruct<std::filesystem::path> g_iniPath{};
static_assert(std::is_trivially_destructible_v<decltype(g_iniPath)>);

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

bool ParseBool(std::string_view raw, bool fallback) {
    const std::string v = ToLowerAscii(Unquote(raw));
    if (v == "1" || v == "true" || v == "yes" || v == "on") {
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off") {
        return false;
    }
    return fallback;
}

int ParseInt(std::string_view raw, int fallback) {
    const std::string v = Unquote(raw);
    if (v.empty()) {
        return fallback;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return fallback;
    }
    return static_cast<int>(parsed);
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
        outMode = AntiAliasingMode::FXAA;
        return true;
    }
    if (tok == "smaa" || tok == "smaa1x" || tok == "4") {
        outMode = AntiAliasingMode::SMAA;
        return true;
    }
    if (tok == "smaat2x" || tok == "t2x" || tok == "5") {
        outMode = AntiAliasingMode::SmaaT2x;
        return true;
    }
    return false;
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

int ParseMasterVolume(std::string_view raw, int fallback) {
    std::string v = Unquote(raw);
    if (!v.empty() && v.back() == '%') {
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return fallback;
    }
    if (v.find('.') != std::string::npos) {
        char* endPtr = nullptr;
        const double d = std::strtod(v.c_str(), &endPtr);
        if (endPtr != v.c_str() && *endPtr == '\0' && std::isfinite(d)) {
            return std::clamp(static_cast<int>(std::lround(d)), 0, 100);
        }
        return fallback;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return fallback;
    }
    return std::clamp(static_cast<int>(parsed), 0, 100);
}

int ParseStickDeadzone(std::string_view raw, int fallback) {
    std::string v = Unquote(raw);
    if (!v.empty() && v.back() == '%') {
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return fallback;
    }
    if (v.find('.') != std::string::npos) {
        char* endPtr = nullptr;
        const double d = std::strtod(v.c_str(), &endPtr);
        if (endPtr != v.c_str() && *endPtr == '\0' && std::isfinite(d) && d >= 0.0) {
            const int pct = (d <= 1.0)
                                ? static_cast<int>(std::lround(d * 100.0))
                                : static_cast<int>(std::lround(d));
            return std::clamp(pct, 0, 30);
        }
        return fallback;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return fallback;
    }
    return std::clamp(static_cast<int>(parsed), 0, 30);
}

float ParsePhotoModeMouseSensitivity(std::string_view raw, float fallback) {
    std::string v = Unquote(raw);
    bool isPercent = false;
    if (!v.empty() && v.back() == '%') {
        isPercent = true;
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return fallback;
    }
    char* endPtr = nullptr;
    const double d = std::strtod(v.c_str(), &endPtr);
    if (endPtr == v.c_str() || *endPtr != '\0' || !std::isfinite(d) || d <= 0.0) {
        return fallback;
    }
    const double val = isPercent ? (d / 100.0) : d;
    return std::clamp(static_cast<float>(val), 0.1f, 5.0f);
}

int ParseResolutionScale(std::string_view raw, int fallback) {
    std::string v = Unquote(raw);
    if (!v.empty() && v.back() == '%') {
        v = Trim(std::string_view(v).substr(0, v.size() - 1));
    }
    if (v.empty()) {
        return fallback;
    }

    if (v.find('.') != std::string::npos) {
        char* endPtr = nullptr;
        const double d = std::strtod(v.c_str(), &endPtr);
        if (endPtr != v.c_str() && *endPtr == '\0' && std::isfinite(d) && d > 0.0) {
            const int pct = (d <= 5.0)
                                ? static_cast<int>(std::lround(d * 100.0))
                                : static_cast<int>(std::lround(d));
            return std::clamp(pct, 50, 150);
        }
        return fallback;
    }

    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 10);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return fallback;
    }
    return std::clamp(static_cast<int>(parsed), 50, 150);
}

int ParsePhotoModeKeyboardKey(std::string_view raw, int fallback) {
    const std::string v = Unquote(raw);
    if (v.empty()) {
        return fallback;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(v.c_str(), &endPtr, 0);
    if (endPtr == v.c_str() || *endPtr != '\0') {
        return fallback;
    }
    if (parsed < 2 || parsed > 0xFE) {
        return fallback;
    }
    return static_cast<int>(parsed);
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

int ParsePhotoModeCaptureScale(std::string_view raw, int fallback) {
    std::string tok = NormalizeToken(raw);
    if (!tok.empty() && tok.back() == '%') {
        tok.pop_back();
    }
    if (tok == "current" || tok == "native" || tok == "default" || tok == "100" || tok == "0") {
        return 0;
    }
    if (tok == "150" || tok == "1.5" || tok == "1.5x" || tok == "1") {
        return 1;
    }
    if (tok == "200" || tok == "2.0" || tok == "2x" || tok == "2") {
        return 2;
    }
    const int parsed = ParseInt(raw, fallback);
    return std::clamp(parsed, 0, 2);
}

Config SanitizeConfig(Config cfg) noexcept {
    if (cfg.maxFps < 0) {
        cfg.maxFps = -1;
    } else if (cfg.maxFps == 0) {
        cfg.maxFps = 0;
    } else {
        cfg.maxFps = std::clamp(cfg.maxFps, 30, 10000);
    }

    cfg.vsync = std::clamp(cfg.vsync, -1, 1);

    const int wm = static_cast<int>(cfg.windowMode);
    if (wm < static_cast<int>(WindowMode::Windowed) || wm > static_cast<int>(WindowMode::Fullscreen)) {
        cfg.windowMode = WindowMode::Borderless;
    }

    const int aa = static_cast<int>(cfg.antiAliasing);
    if (aa < static_cast<int>(AntiAliasingMode::None) || aa > static_cast<int>(AntiAliasingMode::SmaaT2x)) {
        cfg.antiAliasing = AntiAliasingMode::SMAA;
    }

    cfg.resolutionScale = std::clamp(cfg.resolutionScale, 50, 150);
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
        case AntiAliasingMode::FXAA:       return "fxaa";
        case AntiAliasingMode::SMAA:       return "smaa";
        case AntiAliasingMode::SmaaT2x:    return "smaat2x";
        default:                           return "smaa";
    }
}

const char* FormatBoolValue(bool v) noexcept {
    return v ? "true" : "false";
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

bool Config::ConsumeInvalidBlazeRedirector(char* outBuf, size_t outCap) noexcept {
    AcquireSRWLockExclusive(&g_configLock);
    const bool hadInvalid = (g_invalidBlazeRedirector[0] != '\0');
    if (hadInvalid && outBuf && outCap > 0) {
        const size_t len = std::strlen(g_invalidBlazeRedirector);
        const size_t copyLen = (len < outCap - 1u) ? len : (outCap - 1u);
        std::memcpy(outBuf, g_invalidBlazeRedirector, copyLen);
        outBuf[copyLen] = '\0';
    }
    g_invalidBlazeRedirector[0] = '\0';
    ReleaseSRWLockExclusive(&g_configLock);
    return hadInvalid;
}

bool Config::Load(const std::filesystem::path& iniPath) {
    Config loaded{};
    char rejectedRedirector[256]{};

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
        AcquireSRWLockExclusive(&g_configLock);
        g_config = loaded;
        g_singlePlayerPauseEnabled.store(loaded.singlePlayerPause, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_configLock);
        return false;
    }

    std::ifstream file(iniPath, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        AcquireSRWLockExclusive(&g_configLock);
        g_config = loaded;
        g_singlePlayerPauseEnabled.store(loaded.singlePlayerPause, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_configLock);
        return false;
    }

    std::string section;
    std::string line;
    bool firstLine = true;
    bool sawWindowMode = false;
    bool sawLegacyBorderlessKey = false;
    bool legacyBorderlessVal = true;

    while (std::getline(file, line)) {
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
            (section == "displayandinput" || section == "graphics" ||
             section == "framerate" || section.empty());

        if (isDisplayGraphicsOrFramerate) {
            if (key == "windowmode") {
                WindowMode parsedMode = loaded.windowMode;
                if (TryParseWindowMode(val, parsedMode)) {
                    loaded.windowMode = parsedMode;
                    sawWindowMode = true;
                }
                continue;
            }
            if (key == "antialiasing" || key == "antialiasingpost" || key == "postprocessaa") {
                AntiAliasingMode parsedAa = loaded.antiAliasing;
                if (TryParseAntiAliasing(val, parsedAa)) {
                    loaded.antiAliasing = parsedAa;
                }
                continue;
            }
            if (key == "resolutionscale" || key == "renderscale") {
                loaded.resolutionScale = ParseResolutionScale(val, loaded.resolutionScale);
                continue;
            }
            if (key == "hbaofull") {
                loaded.hbaoFull = ParseBool(val, loaded.hbaoFull);
                continue;
            }
            if (key == "antilag2" || key == "amdantilag2" || key == "enableantilag2") {
                loaded.antiLag2 = ParseBool(val, loaded.antiLag2);
                continue;
            }
            if (key == "nvidiareflex" || key == "reflex" || key == "enablereflex") {
                ReflexMode parsedReflex = loaded.nvidiaReflex;
                if (TryParseReflexMode(val, parsedReflex)) {
                    loaded.nvidiaReflex = parsedReflex;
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

                int fps = ParseInt(val, loaded.maxFps);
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
                continue;
            }
            if (key == "vsync") {
                const std::string lowVal = ToLowerAscii(Unquote(val));
                if (lowVal == "true" || lowVal == "on" || lowVal == "yes") {
                    loaded.vsync = 1;
                } else if (lowVal == "false" || lowVal == "off" || lowVal == "no") {
                    loaded.vsync = 0;
                } else {
                    const int vs = ParseInt(val, loaded.vsync);
                    loaded.vsync = std::clamp(vs, -1, 1);
                }
                continue;
            }
        }

        if (section == "audio" || section.empty()) {
            if (key == "mastervolume" || key == "volume") {
                loaded.masterVolume = ParseMasterVolume(val, loaded.masterVolume);
                continue;
            }
            if (key == "speakers" || key == "speakermode" || key == "audiomix") {
                AudioSpeakersMode parsedSpeakers = loaded.speakers;
                if (TryParseAudioSpeakers(val, parsedSpeakers)) {
                    loaded.speakers = parsedSpeakers;
                }
                continue;
            }
        }

        if (section == "displayandinput" || section.empty()) {
            if (key == "borderlessfullscreen") {
                // Legacy key migration only; WindowMode is the single source of truth.
                legacyBorderlessVal = ParseBool(val, legacyBorderlessVal);
                sawLegacyBorderlessKey = true;
                continue;
            }
            if (key == "useflipmodel" || key == "flipmodel") {
                loaded.useFlipModel = ParseBool(val, loaded.useFlipModel);
                continue;
            }
            if (key == "enableimpulsetriggers" || key == "impulsetriggers") {
                loaded.enableImpulseTriggers = ParseBool(val, loaded.enableImpulseTriggers);
                continue;
            }
            if (key == "mutecontrollerrumbleonkeyboard" || key == "muterumbleonkeyboard") {
                loaded.muteControllerRumbleOnKeyboard = ParseBool(val, loaded.muteControllerRumbleOnKeyboard);
                continue;
            }
            if (key == "stickdeadzone" || key == "deadzone") {
                loaded.stickDeadzone = ParseStickDeadzone(val, loaded.stickDeadzone);
                continue;
            }
        }

        if (section == "gameplay" || section.empty()) {
            if (key == "skipservershutdownpopups") {
                loaded.skipServerShutdownPopups = ParseBool(val, loaded.skipServerShutdownPopups);
                continue;
            }
            if (key == "blazeredirector") {
                ParseBlazeRedirector(val, loaded.blazeRedirector);
                const std::string unquoted = Unquote(val);
                if (!unquoted.empty() && loaded.blazeRedirector[0] == '\0') {
                    const size_t copyLen = (std::min)(unquoted.size(), sizeof(rejectedRedirector) - 1u);
                    std::memcpy(rejectedRedirector, unquoted.data(), copyLen);
                    rejectedRedirector[copyLen] = '\0';
                } else {
                    rejectedRedirector[0] = '\0';
                }
                continue;
            }
            if (key == "skipintro") {
                loaded.skipIntro = ParseBool(val, loaded.skipIntro);
                continue;
            }
            if (key == "singleplayerpause" || key == "pauseinsingleplayer") {
                loaded.singlePlayerPause = ParseBool(val, loaded.singlePlayerPause);
                continue;
            }
            if (key == "enablediscordrichpresence" || key == "discordrichpresence") {
                loaded.enableDiscordRichPresence = ParseBool(val, loaded.enableDiscordRichPresence);
                continue;
            }
        }

        if (section == "discord") {
            if (key == "enablediscordrichpresence" || key == "discordrichpresence" || key == "enabled") {
                loaded.enableDiscordRichPresence = ParseBool(val, loaded.enableDiscordRichPresence);
                continue;
            }
        }

        if (section == "photomode" || section.empty()) {
            if (key == "enablephotomode") {
                loaded.enablePhotoMode = ParseBool(val, loaded.enablePhotoMode);
                continue;
            }
            if (key == "photomodekeyboardkey" || key == "keyboardkey" || key == "keybind") {
                loaded.photoModeKeyboardKey =
                    ParsePhotoModeKeyboardKey(val, loaded.photoModeKeyboardKey);
                continue;
            }
            if (key == "photomodecapturescale" || key == "capturescale") {
                loaded.photoModeCaptureScale =
                    ParsePhotoModeCaptureScale(val, loaded.photoModeCaptureScale);
                continue;
            }
            if (key == "photomodecroptoguide" || key == "croptoguide") {
                loaded.photoModeCropToGuide = ParseBool(val, loaded.photoModeCropToGuide);
                continue;
            }
            if (key == "photomodemousesensitivity" || key == "mousesensitivity") {
                loaded.photoModeMouseSensitivity =
                    ParsePhotoModeMouseSensitivity(val, loaded.photoModeMouseSensitivity);
                continue;
            }
        }

        if (section == "diagnostics" || section.empty()) {
            if (key == "debuglog") {
                loaded.debugLog = ParseBool(val, loaded.debugLog);
                continue;
            }
            if (key == "hangwatchdog") {
                loaded.hangWatchdog = ParseBool(val, loaded.hangWatchdog);
                continue;
            }
        }
    }

    if (!sawWindowMode && sawLegacyBorderlessKey) {
        loaded.windowMode = legacyBorderlessVal
                                ? WindowMode::Borderless
                                : WindowMode::Fullscreen;
    }
    loaded = SanitizeConfig(loaded);

    AcquireSRWLockExclusive(&g_configLock);
    g_config = loaded;
    std::memcpy(g_invalidBlazeRedirector, rejectedRedirector, sizeof(g_invalidBlazeRedirector));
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
    const std::string valVsync           = std::to_string(snap.vsync);
    const std::string valAntiLag2        = FormatBoolValue(snap.antiLag2);
    const std::string valNvidiaReflex    = FormatReflexModeValue(snap.nvidiaReflex);
    const std::string valWindowMode      = FormatWindowModeValue(snap.windowMode);
    const std::string valAntiAliasing    = FormatAntiAliasingValue(snap.antiAliasing);
    const std::string valResolutionScale = std::to_string(snap.resolutionScale);
    const std::string valHbaoFull        = FormatBoolValue(snap.hbaoFull);
    const std::string valMasterVolume    = std::to_string(snap.masterVolume);
    const std::string valSpeakers        = FormatAudioSpeakersValue(snap.speakers);
    const std::string valImpulseTriggers         = FormatBoolValue(snap.enableImpulseTriggers);
    const std::string valStickDeadzone           = std::to_string(snap.stickDeadzone);
    const std::string valSkipServerShutdownPopups = FormatBoolValue(snap.skipServerShutdownPopups);
    const std::string valBlazeRedirector          = snap.blazeRedirector;
    const std::string valSkipIntro               = FormatBoolValue(snap.skipIntro);
    const std::string valSinglePlayerPause       = FormatBoolValue(snap.singlePlayerPause);
    const std::string valEnableDiscordRP         = FormatBoolValue(snap.enableDiscordRichPresence);
    const std::string valEnablePhotoMode         = FormatBoolValue(snap.enablePhotoMode);
    const std::string valPhotoModeKeyboardKey    = FormatHexByteValue(snap.photoModeKeyboardKey);
    const std::string valPhotoModeCaptureScale   = std::to_string(snap.photoModeCaptureScale);
    const std::string valPhotoModeCropToGuide    = FormatBoolValue(snap.photoModeCropToGuide);

    std::string rawContent;
    {
        std::error_code ec;
        if (std::filesystem::exists(targetPath, ec) && !ec) {
            std::ifstream in(targetPath, std::ios::in | std::ios::binary);
            if (!in.is_open()) {
                return false;
            }
            in.seekg(0, std::ios::end);
            const std::streamoff sz = in.tellg();
            if (sz < 0 || sz >= (4 * 1024 * 1024)) {
                return false;
            }
            if (sz > 0) {
                rawContent.resize(static_cast<size_t>(sz));
                in.seekg(0, std::ios::beg);
                if (!in.read(rawContent.data(), sz) || in.gcount() != sz) {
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
    bool updatedResolutionScale = false;
    bool updatedHbaoFull        = false;
    bool updatedMasterVolume    = false;
    bool updatedSpeakers        = false;
    bool updatedImpulseTriggers          = false;
    bool updatedStickDeadzone            = false;
    bool updatedSkipServerShutdownPopups = false;
    bool updatedBlazeRedirector          = false;
    bool updatedSkipIntro                = false;
    bool updatedSinglePlayerPause      = false;
    bool updatedEnableDiscordRP        = false;
    bool updatedEnablePhotoMode        = false;
    bool updatedPhotoModeKeyboardKey   = false;
    bool updatedPhotoModeCaptureScale  = false;
    bool updatedPhotoModeCropToGuide   = false;
    bool hasGraphicsSection            = false;

    size_t writeIdx = 0;
    std::string section;
    for (size_t readIdx = 0; readIdx < lines.size(); ++readIdx) {
        std::string& line = lines[readIdx];
        bool dropLine = false;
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
                    (section == "displayandinput" || section == "graphics" ||
                     section == "framerate" || section.empty());

                if ((section == "framerate" || section.empty()) && key == "maxfps") {
                    line = ReplaceKeyLineValue(line, "MaxFps", valMaxFps);
                    updatedMaxFps = true;
                } else if ((section == "framerate" || section.empty()) && key == "vsync") {
                    line = ReplaceKeyLineValue(line, "VSync", valVsync);
                    updatedVsync = true;
                } else if (isDisplayGraphicsOrFramerate &&
                           (key == "antilag2" || key == "amdantilag2" || key == "enableantilag2")) {
                    line = ReplaceKeyLineValue(line, "AntiLag2", valAntiLag2);
                    updatedAntiLag2 = true;
                } else if (isDisplayGraphicsOrFramerate &&
                           (key == "nvidiareflex" || key == "reflex" || key == "enablereflex")) {
                    line = ReplaceKeyLineValue(line, "NvidiaReflex", valNvidiaReflex);
                    updatedNvidiaReflex = true;
                } else if (isDisplayGraphicsOrFramerate && key == "windowmode") {
                    line = ReplaceKeyLineValue(line, "WindowMode", valWindowMode);
                    updatedWindowMode = true;
                } else if ((section == "displayandinput" || section.empty()) && key == "borderlessfullscreen") {
                    // Strip obsolete legacy BorderlessFullscreen key; WindowMode is the single source of truth.
                    dropLine = true;
                } else if (isDisplayGraphicsOrFramerate &&
                           (key == "antialiasing" || key == "antialiasingpost" || key == "postprocessaa")) {
                    line = ReplaceKeyLineValue(line, "AntiAliasing", valAntiAliasing);
                    updatedAntiAliasing = true;
                } else if (isDisplayGraphicsOrFramerate &&
                           (key == "resolutionscale" || key == "renderscale")) {
                    line = ReplaceKeyLineValue(line, "ResolutionScale", valResolutionScale);
                    updatedResolutionScale = true;
                } else if (isDisplayGraphicsOrFramerate && key == "hbaofull") {
                    line = ReplaceKeyLineValue(line, "HbaoFull", valHbaoFull);
                    updatedHbaoFull = true;
                } else if ((section == "displayandinput" || section.empty()) &&
                           (key == "enableimpulsetriggers" || key == "impulsetriggers")) {
                    line = ReplaceKeyLineValue(line, "EnableImpulseTriggers", valImpulseTriggers);
                    updatedImpulseTriggers = true;
                } else if ((section == "displayandinput" || section.empty()) &&
                           (key == "stickdeadzone" || key == "deadzone")) {
                    line = ReplaceKeyLineValue(line, "StickDeadzone", valStickDeadzone);
                    updatedStickDeadzone = true;
                } else if ((section == "audio" || section.empty()) &&
                           (key == "mastervolume" || key == "volume")) {
                    line = ReplaceKeyLineValue(line, "MasterVolume", valMasterVolume);
                    updatedMasterVolume = true;
                } else if ((section == "audio" || section.empty()) &&
                           (key == "speakers" || key == "speakermode" || key == "audiomix")) {
                    line = ReplaceKeyLineValue(line, "Speakers", valSpeakers);
                    updatedSpeakers = true;
                } else if ((section == "audio" || section.empty()) &&
                           (key == "fixheadphonedrybypass" || key == "headphonedrybypass" || key == "drybypassnonspatial" ||
                            key == "fixlfeeffectsrouting" || key == "fixlferouting" || key == "lfeeffectsroutingfix")) {
                    // Strip obsolete sub-toggles folded into FixHeadphoneBinaural.
                    dropLine = true;
                } else if ((section == "gameplay" || section.empty()) &&
                           key == "skipservershutdownpopups") {
                    line = ReplaceKeyLineValue(
                        line, "SkipServerShutdownPopups", valSkipServerShutdownPopups);
                    updatedSkipServerShutdownPopups = true;
                } else if ((section == "gameplay" || section.empty()) &&
                           key == "blazeredirector") {
                    line = ReplaceKeyLineValue(line, "BlazeRedirector", valBlazeRedirector);
                    updatedBlazeRedirector = true;
                } else if ((section == "gameplay" || section.empty()) && key == "skipintro") {
                    line = ReplaceKeyLineValue(line, "SkipIntro", valSkipIntro);
                    updatedSkipIntro = true;
                } else if ((section == "gameplay" || section.empty()) &&
                           (key == "singleplayerpause" || key == "pauseinsingleplayer")) {
                    line = ReplaceKeyLineValue(line, "SinglePlayerPause", valSinglePlayerPause);
                    updatedSinglePlayerPause = true;
                } else if ((section == "discord" || section == "gameplay" || section.empty()) &&
                           (key == "enablediscordrichpresence" || key == "discordrichpresence" ||
                            (section == "discord" && key == "enabled"))) {
                    line = ReplaceKeyLineValue(line, "EnableDiscordRichPresence", valEnableDiscordRP);
                    updatedEnableDiscordRP = true;
                } else if ((section == "photomode" || section.empty()) && key == "enablephotomode") {
                    line = ReplaceKeyLineValue(line, "EnablePhotoMode", valEnablePhotoMode);
                    updatedEnablePhotoMode = true;
                } else if ((section == "photomode" || section.empty()) &&
                           (key == "photomodekeyboardkey" || key == "keyboardkey" || key == "keybind")) {
                    line = ReplaceKeyLineValue(line, "PhotoModeKeyboardKey", valPhotoModeKeyboardKey);
                    updatedPhotoModeKeyboardKey = true;
                } else if ((section == "photomode" || section.empty()) &&
                           (key == "photomodecontrollerbutton" || key == "controllerbutton" || key == "padbutton")) {
                    // Strip obsolete legacy PhotoModeControllerButton key; L3 is fixed as the controller shortcut.
                    dropLine = true;
                } else if ((section == "photomode" || section.empty()) &&
                           (key == "photomodecapturescale" || key == "capturescale")) {
                    line = ReplaceKeyLineValue(line, "PhotoModeCaptureScale", valPhotoModeCaptureScale);
                    updatedPhotoModeCaptureScale = true;
                } else if ((section == "photomode" || section.empty()) &&
                           (key == "photomodecroptoguide" || key == "croptoguide")) {
                    line = ReplaceKeyLineValue(line, "PhotoModeCropToGuide", valPhotoModeCropToGuide);
                    updatedPhotoModeCropToGuide = true;
                }
            }
        }

        if (!dropLine) {
            if (writeIdx != readIdx) {
                lines[writeIdx] = std::move(line);
            }
            ++writeIdx;
        }
    }
    lines.resize(writeIdx);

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
        insertUnderSection("Framerate", "framerate", "NvidiaReflex = " + valNvidiaReflex);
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
    if (!updatedHbaoFull) {
        if (hasGraphicsSection) {
            insertUnderSection("Graphics", "graphics", "HbaoFull = " + valHbaoFull);
        } else {
            insertUnderSection("DisplayAndInput", "displayandinput", "HbaoFull = " + valHbaoFull);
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
                    return true;
                }
            } else {
                tmpOut.close();
            }
            std::error_code rmEc;
            std::filesystem::remove(tmpPath, rmEc);
        }
    }

    std::ofstream directOut(targetPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!directOut.is_open()) {
        return false;
    }
    directOut.write(outBytes.data(), static_cast<std::streamsize>(outBytes.size()));
    directOut.flush();
    return directOut.good();
}

} // namespace ru
