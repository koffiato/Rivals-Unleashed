// SPDX-License-Identifier: MIT
#include "core/Config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>

namespace ru {
namespace {

Config g_config{};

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

std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string StripInlineComment(std::string_view line) {
    bool inQuotes = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == '"') {
            inQuotes = !inQuotes;
        } else if (!inQuotes && (ch == ';' || ch == '#')) {
            return Trim(line.substr(0, i));
        }
    }
    return Trim(line);
}

bool ParseBool(std::string_view raw, bool fallback) {
    std::string v = ToLowerAscii(Trim(raw));
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        v = Trim(std::string_view(v).substr(1, v.size() - 2));
    }
    if (v == "1" || v == "true" || v == "yes" || v == "on") {
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off") {
        return false;
    }
    return fallback;
}

int ParseInt(std::string_view raw, int fallback) {
    std::string v = Trim(raw);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        v = Trim(std::string_view(v).substr(1, v.size() - 2));
    }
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

} // namespace

const Config& Config::Get() {
    return g_config;
}

bool Config::Load(const std::filesystem::path& iniPath) {
    Config loaded{};

    std::error_code ec;
    if (!std::filesystem::exists(iniPath, ec) || ec) {
        g_config = loaded;
        return false;
    }

    std::ifstream file(iniPath, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        g_config = loaded;
        return false;
    }

    std::string section;
    std::string line;
    bool firstLine = true;

    while (std::getline(file, line)) {
        if (firstLine) {
            firstLine = false;
            // Strip UTF-8 BOM if present
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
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

        if (section == "framerate" || section.empty()) {
            if (key == "maxfps") {
                std::string lowVal = ToLowerAscii(val);
                if (lowVal.size() >= 2 && lowVal.front() == '"' && lowVal.back() == '"') {
                    lowVal = Trim(std::string_view(lowVal).substr(1, lowVal.size() - 2));
                }
                if (lowVal == "auto" || lowVal == "display" || lowVal == "monitor" ||
                    lowVal == "refresh" || lowVal == "refreshrate") {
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
                const std::string lowVal = ToLowerAscii(val);
                if (lowVal == "true" || lowVal == "on" || lowVal == "yes") {
                    loaded.vsync = 1;
                } else if (lowVal == "false" || lowVal == "off" || lowVal == "no") {
                    loaded.vsync = 0;
                } else {
                    int vs = ParseInt(val, loaded.vsync);
                    loaded.vsync = std::clamp(vs, -1, 1);
                }
                continue;
            }
        }

        if (section == "interpolation" || section.empty()) {
            if (key == "enablevehicleandcamera") {
                loaded.enableVehicleAndCamera = ParseBool(val, loaded.enableVehicleAndCamera);
                continue;
            }
            if (key == "enablehelicoptersandprojectiles") {
                loaded.enableHelicoptersAndProjectiles = ParseBool(val, loaded.enableHelicoptersAndProjectiles);
                continue;
            }
            if (key == "enableuiandhud") {
                loaded.enableUIAndHud = ParseBool(val, loaded.enableUIAndHud);
                continue;
            }
            if (key == "fixdriveranimation") {
                loaded.fixDriverAnimation = ParseBool(val, loaded.fixDriverAnimation);
                continue;
            }
        }

        if (section == "audio" || section.empty()) {
            if (key == "fixengineaudio") {
                loaded.fixEngineAudio = ParseBool(val, loaded.fixEngineAudio);
                continue;
            }
        }

        if (section == "displayandinput" || section.empty()) {
            if (key == "borderlessfullscreen") {
                loaded.borderlessFullscreen = ParseBool(val, loaded.borderlessFullscreen);
                continue;
            }
            if (key == "fixhighdpiscaling") {
                loaded.fixHighDpiScaling = ParseBool(val, loaded.fixHighDpiScaling);
                continue;
            }
            if (key == "fixkeyboardinput") {
                loaded.fixKeyboardInput = ParseBool(val, loaded.fixKeyboardInput);
                continue;
            }
            if (key == "enableimpulsetriggers" || key == "impulsetriggers") {
                loaded.enableImpulseTriggers = ParseBool(val, loaded.enableImpulseTriggers);
                continue;
            }
        }

        if (section == "gameplay" || section.empty()) {
            if (key == "skipservershutdownpopups") {
                loaded.skipServerShutdownPopups = ParseBool(val, loaded.skipServerShutdownPopups);
                continue;
            }
            if (key == "skipintro") {
                loaded.skipIntro = ParseBool(val, loaded.skipIntro);
                continue;
            }
            if (key == "skippableintro" || key == "introskippablewithanykey") {
                loaded.skippableIntro = ParseBool(val, loaded.skippableIntro);
                continue;
            }
            if (key == "fastloading") {
                loaded.fastLoading = ParseBool(val, loaded.fastLoading);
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

    g_config = loaded;
    return true;
}

} // namespace ru
