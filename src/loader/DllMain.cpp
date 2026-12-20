// SPDX-License-Identifier: MIT
#include "loader/LoaderCommon.h"
#include "loader/Version.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HangDebugger.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SehMemory.h"

#include "audio/EaAudioCoreFix.h"
#include "audio/GinsuAudioFix.h"
#include "audio/HeadphoneBinauralFix.h"
#include "display/AntiLag2.h"
#include "display/NvidiaReflex.h"
#include "display/ArOverlayFix.h"
#include "display/AutoExposureFix.h"
#include "display/D3d11Helpers.h"
#include "display/DiaphragmDof.h"
#include "display/DynamicEnvmapOpt.h"
#include "display/DisplayAndInputFix.h"
#include "display/Dx11RhiOpt.h"
#include "display/MotionBlurFix.h"
#include "display/OcclusionScaleFix.h"
#include "display/PlanarReflectionOpt.h"
#include "display/ResampleFix.h"
#include "display/SamplerBiasFix.h"
#include "display/ShadowCascadeCache.h"
#include "display/SmaaT2xFix.h"
#include "display/TiledLightsFix.h"
#include "display/Tonemapper.h"
#include "display/UnleashedShadows.h"
#include "display/Vbao.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/CasBundleCacheFix.h"
#include "frostbite/EnlightenFix.h"
#include "frostbite/HavokPhysicsFix.h"
#include "frostbite/JobSystemOpt.h"
#include "frostbite/PathfindingFix.h"
#include "frostbite/RendererParticleFix.h"
#include "frostbite/StreamingPoolFix.h"
#include "frostbite/TerrainVtFix.h"
#include "frostbite/VegetationFix.h"
#include "gameplay/DiscordRichPresence.h"
#include "gameplay/EmpTargetingFix.h"
#include "gameplay/EventSpawnerFix.h"
#include "gameplay/IntroSkipFix.h"
#include "gameplay/LoadingFix.h"
#include "gameplay/SaveIntegrityFix.h"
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
#include "ui/ScaleformFix.h"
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
    void (*init)(const Config&);
    void (*shutdown)();
};

constexpr SubsystemDesc kSubsystems[] = {
    {
        "HangDebugger",
        [](const Config&) { diag::InstallHangDebugger(); },
        []() { diag::ShutdownHangDebugger(true); },
    },
    {
        "JobSystemOpt",
        [](const Config&) { frostbite::InstallJobSystemOpt(); },
        []() { frostbite::ShutdownJobSystemOpt(); },
    },
    {
        "PathfindingFix",
        [](const Config&) { pathfinding::InstallPathfindingFix(); },
        []() { pathfinding::ShutdownPathfindingFix(); },
    },
    {
        "EngineSettings",
        [](const Config&) { engine::InstallSettingsManagerSync(); },
        []() { engine::ShutdownEngineSettings(true); },
    },
    {
        "TerrainVtFix",
        [](const Config&) { frostbite::InstallVisualTerrainHooks(); },
        []() { frostbite::ShutdownVisualTerrainHooks(); },
    },
    {
        "VegetationFix",
        [](const Config&) { frostbite::InstallVegetationFixes(); },
        []() { frostbite::ShutdownVegetationFixes(); },
    },
    {
        "EnlightenFix",
        [](const Config&) { frostbite::InstallEnlightenHooks(); },
        []() { frostbite::ShutdownEnlightenHooks(); },
    },
    {
        "CasBundleCacheFix",
        [](const Config&) { frostbite::InstallCasBundleCacheFix(); },
        []() { frostbite::ShutdownCasBundleCacheFix(); },
    },
    {
        "StreamingPoolFix",
        [](const Config&) { frostbite::InstallStreamingPoolFixes(); },
        []() { frostbite::ShutdownStreamingPoolFixes(); },
    },
    {
        "RendererParticleFix",
        [](const Config&) { frostbite::InstallRendererParticleFixes(); },
        []() { frostbite::ShutdownRendererParticleFixes(); },
    },
    {
        "HavokPhysicsFix",
        [](const Config&) { frostbite::InstallHavokPhysicsFixes(); },
        []() { frostbite::ShutdownHavokPhysicsFixes(); },
    },
    {
        "EaAudioCoreFix",
        [](const Config&) { audio::InstallEaAudioCoreFixes(); },
        []() { audio::ShutdownEaAudioCoreFixes(); },
    },
    {
        "ScaleformFix",
        [](const Config&) { ui::InstallScaleformFixes(); },
        []() { ui::ShutdownScaleformFixes(); },
    },
    {
        "EmpTargetingFix",
        [](const Config&) { gameplay::InstallEmpTargetingFix(); },
        []() { gameplay::ShutdownEmpTargetingFix(); },
    },
    {
        "EventSpawnerFix",
        [](const Config&) { gameplay::InstallEventSpawnerFix(); },
        []() { gameplay::ShutdownEventSpawnerFix(); },
    },
    {
        "BlueprintPatcher",
        [](const Config&) { fb_patch::InstallBlueprintPatcher(); },
        []() { fb_patch::ShutdownBlueprintPatcher(); },
    },
    {
        "SettingsMenuMod",
        [](const Config&) { ui::InstallSettingsMenuMod(); },
        []() { ui::ShutdownSettingsMenuMod(); },
    },
    {
        "IntroSkipFix",
        [](const Config& cfg) { gameplay::InstallIntroSkipFixes(cfg.skipIntro, true); },
        nullptr,
    },
    {
        "StartupPopupBypass",
        [](const Config&) { gameplay::InstallStartupPopupBypassHook(); },
        []() { gameplay::ShutdownStartupPopupBypassHook(); },
    },
    {
        "SinglePlayerPauseFix",
        [](const Config&) { gameplay::InstallSinglePlayerPauseFix(); },
        []() { gameplay::ShutdownSinglePlayerPauseFix(); },
    },
    {
        "DiscordRichPresence",
        [](const Config& cfg) { gameplay::InstallDiscordRichPresence(cfg.enableDiscordRichPresence, nullptr); },
        []() { gameplay::ShutdownDiscordRichPresence(true); },
    },
    {
        "LoadingFix",
        [](const Config&) { gameplay::InstallLoadingFixes(true); },
        []() { gameplay::ShutdownLoadingFixes(); },
    },
    {
        "SaveIntegrityFix",
        [](const Config&) { gameplay::InstallSaveIntegrityFix(); },
        []() { gameplay::ShutdownSaveIntegrityFix(true); },
    },
    {
        "ImpulseTriggerFix",
        [](const Config& cfg) { input::InstallImpulseTriggerSupport(cfg.enableImpulseTriggers); },
        []() { input::ShutdownImpulseTriggerSupport(true); },
    },
    {
        "VehicleInterpolation",
        [](const Config&) { interp::ApplyVehicleInterpolation(); },
        []() { interp::ShutdownVehicleInterpolation(); },
    },
    {
        "WheelAndFxInterpolation",
        [](const Config&) { interp::ApplyWheelAndFxInterpolation(); },
        []() { interp::ShutdownWheelAndFxInterpolation(); },
    },
    {
        "CameraInterpolation",
        [](const Config&) { interp::ApplyCameraInterpolation(); },
        []() { interp::ShutdownCameraInterpolation(); },
    },
    {
        "DriverAndAeroInterpolation",
        [](const Config&) { interp::ApplyDriverAndAeroInterpolation(); },
        []() { interp::ShutdownDriverAndAeroInterpolation(); },
    },
    {
        "HelicopterInterpolation",
        [](const Config&) { interp::ApplyHelicopterInterpolation(); },
        []() { interp::ShutdownHelicopterInterpolation(); },
    },
    {
        "UIAndWorldInterpolation",
        [](const Config&) { interp::ApplyUIAndWorldInterpolation(); },
        []() { interp::ShutdownUIAndWorldInterpolation(); },
    },
    {
        "WeaponInterpolation",
        [](const Config&) { interp::ApplyWeaponInterpolation(); },
        []() { interp::ShutdownWeaponInterpolation(); },
    },
    {
        "GinsuAudioFix",
        [](const Config&) { audio::ApplyGinsuAudioFixes(); },
        []() { audio::ShutdownGinsuAudioFixes(); },
    },
    {
        "HeadphoneBinauralFix",
        [](const Config&) { audio::InstallHeadphoneBinauralFix(); },
        []() { audio::ShutdownHeadphoneBinauralFix(); },
    },
    {
        "D3d11ShaderCache",
        nullptr,
        []() { display::ShutdownD3d11ShaderCache(true); },
    },
    {
        "Dx11RhiOpt",
        [](const Config&) { display::InstallDx11RhiOpt(); },
        []() { display::ShutdownDx11RhiOpt(); },
    },
    {
        "ArOverlayFix",
        [](const Config&) { display::InstallArOverlayFix(); },
        []() { display::ShutdownArOverlayFix(); },
    },
    {
        "SmaaT2xFix",
        [](const Config&) { display::InstallSmaaT2xFix(); },
        []() { display::ShutdownSmaaT2xFix(); },
    },
    {
        "TiledLightsFix",
        [](const Config&) { display::InstallTiledLightsFix(); },
        []() { display::ShutdownTiledLightsFix(); },
    },
    {
        "PlanarReflectionOpt",
        [](const Config&) { display::InstallPlanarReflectionOpt(); },
        []() { display::ShutdownPlanarReflectionOpt(); },
    },
    {
        "ResampleFix",
        [](const Config&) { display::InstallResampleFix(); },
        []() { display::ShutdownResampleFix(); },
    },
    {
        "MotionBlurFix",
        [](const Config&) { display::InstallMotionBlurFix(); },
        []() { display::ShutdownMotionBlurFix(); },
    },
    {
        "OcclusionScaleFix",
        [](const Config&) { display::InstallOcclusionScaleFix(); },
        []() { display::ShutdownOcclusionScaleFix(); },
    },
    {
        "SamplerBiasFix",
        [](const Config&) { display::InstallSamplerBiasFix(); },
        []() { display::ShutdownSamplerBiasFix(); },
    },
    {
        "DiaphragmDof",
        [](const Config&) { display::InstallDiaphragmDof(); },
        []() { display::ShutdownDiaphragmDof(); },
    },
    {
        "AutoExposureFix",
        [](const Config&) { display::InstallAutoExposureFix(); },
        []() { display::ShutdownAutoExposureFix(); },
    },
    {
        "Tonemapper",
        [](const Config&) { display::InstallTonemapper(); },
        []() { display::ShutdownTonemapper(); },
    },
    {
        "UnleashedShadows",
        [](const Config&) { display::InstallUnleashedShadows(); },
        []() { display::ShutdownUnleashedShadows(); },
    },
    {
        "ShadowCascadeCache",
        [](const Config&) { display::InstallShadowCascadeCache(); },
        []() { display::ShutdownShadowCascadeCache(); },
    },
    {
        "DynamicEnvmapOpt",
        [](const Config&) { display::InstallDynamicEnvmapOpt(); },
        []() { display::ShutdownDynamicEnvmapOpt(); },
    },
    {
        "Vbao",
        [](const Config&) { display::InstallVbao(); },
        []() { display::ShutdownVbao(); },
    },
    {
        "DisplayAndInputFix",
        [](const Config&) { display::InstallDisplayAndInputHooks(); },
        []() { display::ShutdownDisplayAndInputHooks(true); },
    },
    {
        "NvidiaReflex",
        nullptr,
        []() { display::ShutdownNvidiaReflex(true); },
    },
    {
        "AntiLag2",
        [](const Config&) { display::InstallAntiLag2Hooks(); },
        []() { display::ShutdownAntiLag2(true); },
    },
    {
        "PhotoModeEffects",
        [](const Config&) { photomode::InstallPhotoModeEffects(); },
        []() { photomode::ShutdownPhotoModeEffects(); },
    },
    {
        "PhotoModeWorld",
        [](const Config&) { photomode::InstallPhotoModeWorld(); },
        []() { photomode::ShutdownPhotoModeWorld(); },
    },
    {
        "PhotoModeUI",
        [](const Config&) { photomode::InstallPhotoModeUI(); },
        []() { photomode::ShutdownPhotoModeUI(); },
    },
    {
        "PhotoMode",
        [](const Config&) { photomode::InstallPhotoMode(); },
        []() { photomode::ShutdownPhotoMode(); },
    },
    {
        "PhotoModeCapture",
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
        "Initializing Rivals-Unleashed (%s): MaxFps=%d, VSync=%d, AntiLag2=%d, Reflex=%d, WinMode=%d, FlipModel=%d, AA=%d, ResScale=%d, AO=%d, Tonemapper=%d, Lighting=%d, Reflections=%d, ImpulseTriggers=%d, MuteKbRumble=%d, Deadzone=%d%%, SkipPopups=%d, BlazeRedirector=%s, SkipIntro=%d, SPPause=%d, DiscordRP=%d, LogLevel=%s, Watchdog=%d",
        GetBuildTargetName(),
        cfg.maxFps,
        cfg.vsync ? 1 : 0,
        cfg.antiLag2 ? 1 : 0,
        static_cast<int>(cfg.nvidiaReflex),
        static_cast<int>(cfg.windowMode),
        cfg.useFlipModel ? 1 : 0,
        static_cast<int>(cfg.antiAliasing),
        cfg.resolutionScale,
        static_cast<int>(cfg.ambientOcclusion),
        static_cast<int>(cfg.tonemapper),
        static_cast<int>(cfg.lightingQuality),
        static_cast<int>(cfg.reflectionQuality),
        cfg.enableImpulseTriggers ? 1 : 0,
        cfg.muteControllerRumbleOnKeyboard ? 1 : 0,
        cfg.stickDeadzone,
        cfg.skipServerShutdownPopups ? 1 : 0,
        cfg.blazeRedirector[0] != '\0' ? cfg.blazeRedirector : "auto",
        cfg.skipIntro ? 1 : 0,
        cfg.singlePlayerPause ? 1 : 0,
        cfg.enableDiscordRichPresence ? 1 : 0,
        log::FormatLogLevel(cfg.logLevel),
        cfg.hangWatchdog ? 1 : 0);

    for (size_t i = 0; i < std::size(kSubsystems); ++i) {
        const SubsystemDesc& desc = kSubsystems[i];
        g_subsystemInitialized[i].store(true, std::memory_order_release);
        if (desc.init != nullptr) {
            desc.init(cfg);
        }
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
    log::Init(exeDir / L"RivalsUnleashed.log", cfg.logLevel);
    log::Info("Rivals-Unleashed v" RU_VERSION_STRING " attached via %s (PID=%lu)", GetBuildTargetName(), GetCurrentProcessId());
    Config::FlushLoadDiagnostics();

    g_isRivalsActive.store(true, std::memory_order_release);

    // Apply Per-Monitor DPI Awareness V2 immediately before any game window is created
    display::ApplyEarlyDpiFix();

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
