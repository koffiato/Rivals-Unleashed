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
#include "display/DiaphragmDof.h"
#include "display/DisplayAndInputFix.h"
#include "display/SmaaT2xFix.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/PathfindingFix.h"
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
#include "photomode/PhotoModeLutLoader.h"
#include "photomode/PhotoModeUI.h"
#include "photomode/PhotoModeWorld.h"
#include "ui/SettingsMenuMod.h"

#include <windows.h>
#include <MinHook.h>

#include <atomic>
#include <cwchar>
#include <filesystem>
#include <string>

namespace ru::loader {
namespace {

HANDLE g_singleInstanceMutex = nullptr;
std::atomic<bool> g_isRivalsActive{false};
std::atomic<bool> g_minHookInitialized{false};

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

void InitializeAllSubsystems() {
    // Pin our module for the lifetime of the process so COM CoFreeUnusedLibraries or
    // external FreeLibrary calls cannot unmap active detours, vtable patches, or cloned strings.
    HMODULE pinnedMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&InitializeAllSubsystems),
            &pinnedMod)) {
        log::Error("Failed to pin Rivals-Unleashed module in memory (err=%lu); aborting hook installation.",
                   GetLastError());
        return;
    }

    const MH_STATUS mhStatus = MH_Initialize();
    if (mhStatus == MH_OK || mhStatus == MH_ERROR_ALREADY_INITIALIZED) {
        g_minHookInitialized.store(mhStatus == MH_OK, std::memory_order_release);
    } else {
        log::Error("MinHook initialization failed with status %d", static_cast<int>(mhStatus));
        return;
    }

    const Config& cfg = Config::Get();
    log::Info(
        "Initializing Rivals-Unleashed (%s): MaxFps=%d, VSync=%d, VehCam=%d, Heli=%d, UI=%d, Driver=%d, Audio=%d, Binaural=%d, WinMode=%d, AA=%d, ResScale=%d, HighDPI=%d, Keyboard=%d, ImpulseTriggers=%d, SkipPopups=%d, SkipIntro=%d, SkippableIntro=%d, FastLoad=%d, SPPause=%d, Watchdog=%d",
        GetBuildTargetName(),
        cfg.maxFps,
        cfg.vsync,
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
        cfg.hangWatchdog ? 1 : 0);

    diag::InstallHangDebugger();
    display::InstallDisplayAndInputHooks();
    display::InstallSmaaT2xFix();
    display::InstallDiaphragmDof();
    engine::InstallSettingsManagerSync();
    fb_patch::InstallBlueprintPatcher();
    ui::InstallSettingsMenuMod();
    pathfinding::InstallPathfindingFix();
    gameplay::InstallIntroSkipFixes(cfg.skipIntro, cfg.skippableIntro);
    gameplay::InstallSinglePlayerPauseFix();
    gameplay::InstallLoadingFixes(cfg.fastLoading);
    input::InstallImpulseTriggerSupport(cfg.enableImpulseTriggers);

    if (cfg.enableVehicleAndCamera) {
        interp::ApplyVehicleInterpolation();
        interp::ApplyWheelAndFxInterpolation();
    }

    // Always invoke ApplyCameraInterpolation so the Hideout camera reset fix is armed
    // even when EnableVehicleAndCamera=0 (camera interpolation itself checks the flag).
    interp::ApplyCameraInterpolation();

    if (cfg.enableVehicleAndCamera || cfg.fixDriverAnimation) {
        interp::ApplyDriverAndAeroInterpolation();
    }

    if (cfg.enableHelicoptersAndProjectiles) {
        interp::ApplyHelicopterInterpolation();
    }

    if (cfg.enableVehicleAndCamera || cfg.enableUIAndHud) {
        interp::ApplyUIAndWorldInterpolation();
        interp::ApplyWeaponInterpolation();
    }

    if (cfg.fixEngineAudio) {
        audio::ApplyGinsuAudioFixes();
    }

    if (cfg.fixHeadphoneBinaural) {
        audio::InstallHeadphoneBinauralFix();
    }

    photomode::InstallPhotoModeCapture();
    photomode::InstallPhotoModeEffects();
    photomode::InstallPhotoModeWorld();
    photomode::InstallPhotoModeUI();
    photomode::InstallPhotoMode();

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

    // Arm Loader-Lock-safe deferred initialization (never suspends threads or calls MinHook inside DllMain)
    engine::InstallEarlyExecutionContextHook(&InitializeAllSubsystems);
}

void OnProcessDetach(LPVOID lpvReserved) {
    // When lpvReserved != nullptr, the process is terminating: do NOT unhook or touch locks
    // across potentially terminated threads (prevents exit-time crashes).
    if (lpvReserved != nullptr) {
        return;
    }

    photomode::ShutdownPhotoModeCapture();
    photomode::ShutdownPhotoMode();
    photomode::ShutdownPhotoModeUI();
    photomode::ShutdownPhotoModeWorld();
    photomode::ShutdownPhotoModeEffects();
    photomode::ShutdownShippedLuts();
    display::ShutdownDisplayAndInputHooks();
    input::ShutdownImpulseTriggerSupport(true);
    audio::ShutdownGinsuAudioFixes();
    interp::ShutdownHelicopterInterpolation();
    audio::ShutdownHeadphoneBinauralFix();
    display::ShutdownDiaphragmDof();
    display::ShutdownSmaaT2xFix();
    gameplay::ShutdownSinglePlayerPauseFix();
    gameplay::ShutdownLoadingFixes();
    engine::ShutdownEngineSettings();
    pathfinding::ShutdownPathfindingFix();
    diag::ShutdownHangDebugger();

    if (g_minHookInitialized.exchange(false, std::memory_order_acq_rel)) {
        MH_Uninitialize();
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
