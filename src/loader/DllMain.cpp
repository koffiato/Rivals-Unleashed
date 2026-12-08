// SPDX-License-Identifier: MIT
#include "loader/LoaderCommon.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HangDebugger.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SehMemory.h"

#include "audio/GinsuAudioFix.h"
#include "audio/HeadphoneBinauralFix.h"
#include "display/AntiLag2.h"
#include "display/ArOverlayFix.h"
#include "display/DiaphragmDof.h"
#include "display/DisplayAndInputFix.h"
#include "display/SmaaT2xFix.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/PathfindingFix.h"
#include "frostbite/TerrainVtFix.h"
#include "gameplay/DiscordRichPresence.h"
#include "gameplay/EventSpawnerFix.h"
#include "gameplay/IntroSkipFix.h"
#include "gameplay/LoadingFix.h"
#include "gameplay/SinglePlayerPauseFix.h"
#include "input/ImpulseTriggerFix.h"
#include "interpolation/CameraInterpolation.h"
#include "interpolation/DriverAndAero.h"
#include "interpolation/HelicopterInterpolation.h"
#include "interpolation/UIAndWorldInterpolation.h"
#include "interpolation/VehicleInterpolation.h"
#include "interpolation/WeaponInterpolation.h"
#include "interpolation/WheelAndFxInterpolation.h"
#include "photomode/PhotoMode.h"
#include "photomode/PhotoModeCapture.h"
#include "photomode/PhotoModeEffects.h"
#include "photomode/PhotoModeUI.h"
#include "photomode/PhotoModeWorld.h"
#include "ui/SettingsMenuMod.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <windows.h>

#include <array>
#include <atomic>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <string>

namespace ru::loader {
namespace {

HANDLE g_singleInstanceMutex = nullptr;
std::atomic<bool> g_isRivalsActive{false};

std::filesystem::path GetModuleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

std::string WideToUtf8(const std::wstring& wide) noexcept {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    return out;
}

const char* GetBuildTargetName() {
#if defined(RU_PROXY_DINPUT8)
    return "dinput8.dll proxy";
#elif defined(RU_TARGET_ASI)
    return "RivalsUnleashed.asi";
#else
    return "RivalsUnleashed";
#endif
}

struct SubsystemDesc {
    const char* name;
    bool (*isEnabled)(const Config&) noexcept;
    void (*init)(const Config&);
    void (*shutdown)();
};

constexpr SubsystemDesc kSubsystems[] = {
    {
        "HangDebugger",
        nullptr,
        [](const Config&) { diag::InstallHangDebugger(); },
        []() { diag::ShutdownHangDebugger(true); },
    },
    {
        "PathfindingFix",
        nullptr,
        [](const Config&) { pathfinding::InstallPathfindingFix(); },
        []() { pathfinding::ShutdownPathfindingFix(); },
    },
    {
        "EngineSettings",
        nullptr,
        [](const Config&) { engine::InstallSettingsManagerSync(); },
        []() { engine::ShutdownEngineSettings(true); },
    },
    {
        "TerrainVtFix",
        nullptr,
        [](const Config&) { frostbite::InstallVisualTerrainHooks(); },
        []() { frostbite::ShutdownVisualTerrainHooks(); },
    },
    {
        "EventSpawnerFix",
        nullptr,
        [](const Config&) { gameplay::InstallEventSpawnerFix(); },
        []() { gameplay::ShutdownEventSpawnerFix(); },
    },
    {
        "BlueprintPatcher",
        nullptr,
        [](const Config&) { fb_patch::InstallBlueprintPatcher(); },
        []() { fb_patch::ShutdownBlueprintPatcher(); },
    },
    {
        "SettingsMenuMod",
        nullptr,
        [](const Config&) { ui::InstallSettingsMenuMod(); },
        []() { ui::ShutdownSettingsMenuMod(); },
    },
    {
        "IntroSkipFix",
        nullptr,
        [](const Config& cfg) { gameplay::InstallIntroSkipFixes(cfg.skipIntro, cfg.skippableIntro); },
        nullptr,
    },
    {
        "StartupPopupBypass",
        nullptr,
        [](const Config&) { gameplay::InstallStartupPopupBypassHook(); },
        []() { gameplay::ShutdownStartupPopupBypassHook(); },
    },
    {
        "SinglePlayerPauseFix",
        nullptr,
        [](const Config&) { gameplay::InstallSinglePlayerPauseFix(); },
        []() { gameplay::ShutdownSinglePlayerPauseFix(); },
    },
    {
        "DiscordRichPresence",
        nullptr,
        [](const Config& cfg) { gameplay::InstallDiscordRichPresence(cfg.enableDiscordRichPresence, cfg.discordClientId); },
        []() { gameplay::ShutdownDiscordRichPresence(true); },
    },
    {
        "LoadingFix",
        nullptr,
        [](const Config& cfg) { gameplay::InstallLoadingFixes(cfg.fastLoading); },
        []() { gameplay::ShutdownLoadingFixes(); },
    },
    {
        "ImpulseTriggerFix",
        nullptr,
        [](const Config& cfg) { input::InstallImpulseTriggerSupport(cfg.enableImpulseTriggers); },
        []() { input::ShutdownImpulseTriggerSupport(true); },
    },
    {
        "VehicleInterpolation",
        [](const Config& cfg) noexcept { return cfg.enableVehicleAndCamera; },
        [](const Config&) { interp::ApplyVehicleInterpolation(); },
        nullptr,
    },
    {
        "WheelAndFxInterpolation",
        nullptr,
        [](const Config&) { interp::ApplyWheelAndFxInterpolation(); },
        []() { interp::ShutdownWheelAndFxInterpolation(); },
    },
    {
        "CameraInterpolation",
        nullptr,
        [](const Config&) { interp::ApplyCameraInterpolation(); },
        nullptr,
    },
    {
        "DriverAndAeroInterpolation",
        [](const Config& cfg) noexcept { return cfg.enableVehicleAndCamera || cfg.fixDriverAnimation; },
        [](const Config&) { interp::ApplyDriverAndAeroInterpolation(); },
        nullptr,
    },
    {
        "HelicopterInterpolation",
        [](const Config& cfg) noexcept { return cfg.enableHelicoptersAndProjectiles; },
        [](const Config&) { interp::ApplyHelicopterInterpolation(); },
        []() { interp::ShutdownHelicopterInterpolation(); },
    },
    {
        "UIAndWorldInterpolation",
        [](const Config& cfg) noexcept { return cfg.enableVehicleAndCamera || cfg.enableUIAndHud; },
        [](const Config&) { interp::ApplyUIAndWorldInterpolation(); },
        nullptr,
    },
    {
        "WeaponInterpolation",
        [](const Config& cfg) noexcept { return cfg.enableVehicleAndCamera || cfg.enableUIAndHud; },
        [](const Config&) { interp::ApplyWeaponInterpolation(); },
        nullptr,
    },
    {
        "GinsuAudioFix",
        [](const Config& cfg) noexcept { return cfg.fixEngineAudio; },
        [](const Config&) { audio::ApplyGinsuAudioFixes(); },
        []() { audio::ShutdownGinsuAudioFixes(); },
    },
    {
        "HeadphoneBinauralFix",
        [](const Config& cfg) noexcept { return cfg.fixHeadphoneBinaural; },
        [](const Config&) { audio::InstallHeadphoneBinauralFix(); },
        []() { audio::ShutdownHeadphoneBinauralFix(); },
    },
    {
        "ArOverlayFix",
        nullptr,
        [](const Config&) { display::InstallArOverlayFix(); },
        []() { display::ShutdownArOverlayFix(); },
    },
    {
        "SmaaT2xFix",
        nullptr,
        [](const Config&) { display::InstallSmaaT2xFix(); },
        []() { display::ShutdownSmaaT2xFix(); },
    },
    {
        "DiaphragmDof",
        nullptr,
        [](const Config&) { display::InstallDiaphragmDof(); },
        []() { display::ShutdownDiaphragmDof(); },
    },
    {
        "DisplayAndInputFix",
        nullptr,
        [](const Config&) { display::InstallDisplayAndInputHooks(); },
        []() { display::ShutdownDisplayAndInputHooks(true); },
    },
    {
        "AntiLag2",
        nullptr,
        [](const Config&) { display::InstallAntiLag2Hooks(); },
        []() { display::ShutdownAntiLag2(true); },
    },
    {
        "PhotoModeEffects",
        nullptr,
        [](const Config&) { photomode::InstallPhotoModeEffects(); },
        []() { photomode::ShutdownPhotoModeEffects(); },
    },
    {
        "PhotoModeWorld",
        nullptr,
        [](const Config&) { photomode::InstallPhotoModeWorld(); },
        []() { photomode::ShutdownPhotoModeWorld(); },
    },
    {
        "PhotoModeUI",
        nullptr,
        [](const Config&) { photomode::InstallPhotoModeUI(); },
        []() { photomode::ShutdownPhotoModeUI(); },
    },
    {
        "PhotoMode",
        nullptr,
        [](const Config&) { photomode::InstallPhotoMode(); },
        []() { photomode::ShutdownPhotoMode(); },
    },
    {
        "PhotoModeCapture",
        nullptr,
        [](const Config&) { photomode::InstallPhotoModeCapture(); },
        []() { photomode::ShutdownPhotoModeCapture(true); },
    },
};

std::array<std::atomic<bool>, std::size(kSubsystems)> g_subsystemInitialized{};

void InitializeAllSubsystems() {
    // Pre-warm SafetyHook's global allocator on this single bootstrap thread before
    // any concurrent subsystem installs hooks (mitigates /Zc:threadSafeInit- static init).
    (void)safetyhook::Allocator::global();

    const Config& cfg = Config::Get();
    log::Info(
        "Initializing Rivals-Unleashed (%s): MaxFps=%d, VSync=%d, AntiLag2=%d, VehCam=%d, Heli=%d, UI=%d, Driver=%d, Audio=%d, Binaural=%d, WinMode=%d, AA=%d, ResScale=%d, HighDPI=%d, Keyboard=%d, ImpulseTriggers=%d, SkipPopups=%d, SkipIntro=%d, SkippableIntro=%d, FastLoad=%d, SPPause=%d, DiscordRP=%d, Watchdog=%d",
        GetBuildTargetName(),
        cfg.maxFps,
        cfg.vsync,
        cfg.antiLag2 ? 1 : 0,
        cfg.enableVehicleAndCamera ? 1 : 0,
        cfg.enableHelicoptersAndProjectiles ? 1 : 0,
        cfg.enableUIAndHud ? 1 : 0,
        cfg.fixDriverAnimation ? 1 : 0,
        cfg.fixEngineAudio ? 1 : 0,
        cfg.fixHeadphoneBinaural ? 1 : 0,
        static_cast<int>(cfg.windowMode),
        static_cast<int>(cfg.antiAliasing),
        cfg.resolutionScale,
        cfg.fixHighDpiScaling ? 1 : 0,
        cfg.fixKeyboardInput ? 1 : 0,
        cfg.enableImpulseTriggers ? 1 : 0,
        cfg.skipServerShutdownPopups ? 1 : 0,
        cfg.skipIntro ? 1 : 0,
        cfg.skippableIntro ? 1 : 0,
        cfg.fastLoading ? 1 : 0,
        cfg.singlePlayerPause ? 1 : 0,
        cfg.enableDiscordRichPresence ? 1 : 0,
        cfg.hangWatchdog ? 1 : 0);

    for (size_t i = 0; i < std::size(kSubsystems); ++i) {
        const SubsystemDesc& desc = kSubsystems[i];
        if (desc.isEnabled != nullptr && !desc.isEnabled(cfg)) {
            continue;
        }
        g_subsystemInitialized[i].store(true, std::memory_order_release);
        desc.init(cfg);
    }

    log::Info("All enabled Rivals-Unleashed subsystems initialized.");
}

void OnProcessAttach(HINSTANCE hinstDLL) {
    DisableThreadLibraryCalls(hinstDLL);

    // Quick check before creating mutex/log: ignore helper processes like ActivationUI.exe
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // Single-instance per-process guard (prevents double-hooking if both dinput8.dll and .asi exist)
    wchar_t mutexName[96]{};
    std::swprintf(mutexName, std::size(mutexName), L"Local\\RivalsUnleashed_Loaded_%lu", GetCurrentProcessId());
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, mutexName);
    if (!hMutex) {
        return;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return;
    }
    g_singleInstanceMutex = hMutex;

    // Pin our module immediately in process attach so external FreeLibrary calls
    // cannot unmap early IAT detours, the unpack watchdog thread, or cloned strings.
    HMODULE pinnedMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&OnProcessAttach),
            &pinnedMod)) {
        CloseHandle(hMutex);
        g_singleInstanceMutex = nullptr;
        return;
    }

    const std::filesystem::path exeDir = GetModuleDirectory(nullptr);
    const std::filesystem::path dllDir = GetModuleDirectory(hinstDLL);

    std::filesystem::path iniPath = exeDir / L"RivalsUnleashed.ini";
    bool iniFound = Config::Load(iniPath);
    if (!iniFound && !dllDir.empty() && dllDir != exeDir) {
        iniPath = dllDir / L"RivalsUnleashed.ini";
        iniFound = Config::Load(iniPath);
    }
    if (!iniFound && !exeDir.empty()) {
        Config::SetIniPath(exeDir / L"RivalsUnleashed.ini");
    }

    const Config& cfg = Config::Get();
    log::Init(exeDir / L"RivalsUnleashed.log", cfg.debugLog);
    log::Info("Rivals-Unleashed v1.4.0 attached via %s (PID=%lu)", GetBuildTargetName(), GetCurrentProcessId());
    if (iniFound) {
        log::Info("Loaded configuration from %s", WideToUtf8(iniPath.native()).c_str());
    } else {
        log::Info("RivalsUnleashed.ini not found; using built-in defaults (MaxFps=%d)", cfg.maxFps);
    }

    g_isRivalsActive.store(true, std::memory_order_release);

    // Apply Per-Monitor DPI Awareness V2 immediately before any game window is created
    if (cfg.fixHighDpiScaling) {
        display::ApplyEarlyDpiFix();
    }

    // Arm Loader-Lock-safe deferred initialization (never suspends threads or installs hooks inside DllMain)
    engine::InstallEarlyExecutionContextHook(&InitializeAllSubsystems);
}

void OnProcessDetach(LPVOID lpvReserved) {
    // When lpvReserved != nullptr, the process is terminating: do NOT unhook or touch locks
    // across potentially terminated threads (prevents exit-time crashes).
    // Note: OnProcessAttach pins this module via GET_MODULE_HANDLE_EX_FLAG_PIN so dynamic
    // FreeLibrary cannot unmap it (making nullptr shutdowns for pinned interpolation/intro
    // hooks safe). Any subsystem shutdown invoked here still receives inDllMain=true so it
    // never blocks on worker threads or threadpool callbacks under LdrpLoaderLock.
    if (lpvReserved != nullptr) {
        return;
    }

    for (size_t idx = std::size(kSubsystems); idx > 0; --idx) {
        const size_t i = idx - 1u;
        if (g_subsystemInitialized[i].exchange(false, std::memory_order_acq_rel) &&
            kSubsystems[i].shutdown != nullptr) {
            kSubsystems[i].shutdown();
        }
    }

    if (g_isRivalsActive.exchange(false, std::memory_order_acq_rel)) {
        ru::seh::DumpFaultSummary();
        log::Info("Rivals-Unleashed detaching cleanly.");
        log::Shutdown();
    }

    if (g_singleInstanceMutex) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
}

} // namespace

bool IsRivalsActiveForProcess() {
    return g_isRivalsActive.load(std::memory_order_acquire);
}

} // namespace ru::loader

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        ru::loader::OnProcessAttach(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        ru::loader::OnProcessDetach(lpvReserved);
    }
    return TRUE;
}
