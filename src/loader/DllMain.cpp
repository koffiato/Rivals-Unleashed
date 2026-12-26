// SPDX-License-Identifier: MIT
#include "core/Version.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HangDebugger.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/ProfilerBridge.h"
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
#include "display/DisplayHub.h"
#include "display/DynamicEnvmapOpt.h"
#include "display/Dx11RhiOpt.h"
#include "display/HudScalingFix.h"
#include "display/JitterController.h"
#include "display/MotionBlur.h"
#include "display/MotionVectors.h"
#include "display/OcclusionScaleFix.h"
#include "display/PlanarReflectionOpt.h"
#include "display/ResampleFix.h"
#include "display/SamplerBiasFix.h"
#include "display/ShadowCascadeCache.h"
#include "display/SmaaT2xFix.h"
#include "display/TemporalAa.h"
#include "display/TiledLightsFix.h"
#include "display/Tonemapper.h"
#include "display/UnleashedShadows.h"
#include "display/Upscaler.h"
#include "display/Vbao.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Bootstrap.h"
#include "frostbite/CasBundleCacheFix.h"
#include "frostbite/Lz4FastDecoder.h"
#include "frostbite/EnginePatches.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/EnlightenFix.h"
#include "frostbite/HavokPhysicsFix.h"
#include "frostbite/JobSystemOpt.h"
#include "frostbite/PathfindingFix.h"
#include "frostbite/RendererParticleFix.h"
#include "frostbite/ShaderSystemFix.h"
#include "frostbite/StreamingPoolFix.h"
#include "frostbite/TerrainVtFix.h"
#include "frostbite/VegetationFix.h"
#include "gameplay/DiscordRichPresence.h"
#include "gameplay/EmpTargetingFix.h"
#include "gameplay/EventSpawnerFix.h"
#include "gameplay/IntroSkipFix.h"
#include "gameplay/OnlineNetworkFix.h"
#include "gameplay/VideoSlotFix.h"
#include "gameplay/LoadingFix.h"
#include "gameplay/SaveIntegrityFix.h"
#include "gameplay/SinglePlayerPauseFix.h"
#include "input/ImpulseTriggerFix.h"
#include "input/RawInputFix.h"
#include "interpolation/CameraInterpolation.h"
#include "interpolation/DriverAndAeroInterpolation.h"
#include "interpolation/HelicopterInterpolation.h"
#include "interpolation/UiAndWorldInterpolation.h"
#include "interpolation/VehicleInterpolation.h"
#include "interpolation/WeaponInterpolation.h"
#include "interpolation/WheelAndFxInterpolation.h"
#include "photomode/PhotoMode.h"
#include "photomode/PhotoModeCapture.h"
#include "photomode/PhotoModeEffects.h"
#include "photomode/PhotoModeUi.h"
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
ru::NoDestruct<std::filesystem::path> g_exeDir{};

std::filesystem::path GetModuleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

const char* GetBuildTargetName() {
    return "RivalsUnleashed.asi";
}

struct SubsystemDesc {
    const char* name;
    void (*init)(const Config&);
};

constexpr SubsystemDesc kSubsystems[] = {
    { "HangDebugger",              [](const Config&) { diag::InstallHangDebugger(); } },
    { "JobSystemOpt",              [](const Config&) { frostbite::InstallJobSystemOpt(); } },
    { "PathfindingFix",            [](const Config&) { frostbite::InstallPathfindingFix(); } },
    { "EngineSettings",            [](const Config&) { frostbite::InstallEngineSettings(); } },
    { "EnginePatches",             [](const Config&) { frostbite::InstallEnginePatches(); } },
    { "TerrainVtFix",              [](const Config&) { frostbite::InstallTerrainVtFix(); } },
    { "VegetationFix",             [](const Config&) { frostbite::InstallVegetationFix(); } },
    { "EnlightenFix",              [](const Config&) { frostbite::InstallEnlightenFix(); } },
    { "CasBundleCacheFix",         [](const Config&) { frostbite::InstallCasBundleCacheFix(); } },
    { "Lz4FastDecoder",            [](const Config&) { frostbite::InstallLz4FastDecoder(); } },
    { "ShaderSystemFix",           [](const Config&) { frostbite::InstallShaderSystemFix(); } },
    { "StreamingPoolFix",          [](const Config&) { frostbite::InstallStreamingPoolFix(); } },
    { "RendererParticleFix",       [](const Config&) { frostbite::InstallRendererParticleFix(); } },
    { "HavokPhysicsFix",           [](const Config&) { frostbite::InstallHavokPhysicsFix(); } },
    { "EaAudioCoreFix",            [](const Config&) { audio::InstallEaAudioCoreFix(); } },
    { "HeadphoneBinauralFix",      [](const Config&) { audio::InstallHeadphoneBinauralFix(); } },
    { "ScaleformFix",              [](const Config&) { ui::InstallScaleformFix(); } },
    { "EmpTargetingFix",           [](const Config&) { gameplay::InstallEmpTargetingFix(); } },
    { "EventSpawnerFix",           [](const Config&) { gameplay::InstallEventSpawnerFix(); } },
    { "BlueprintPatcher",          [](const Config&) { frostbite::InstallBlueprintPatcher(); } },
    { "SettingsMenuMod",           [](const Config&) { ui::InstallSettingsMenuMod(); } },
    { "IntroSkipFix",              [](const Config& cfg) { gameplay::InstallIntroSkipFix(cfg.skipIntro, true); } },
    { "VideoSlotFix",              [](const Config&) { gameplay::InstallVideoSlotFix(); } },
    { "OnlineNetworkFix",          [](const Config&) { gameplay::InstallOnlineNetworkFix(); } },
    { "SinglePlayerPauseFix",      [](const Config&) { gameplay::InstallSinglePlayerPauseFix(); } },
    { "LoadingFix",                [](const Config&) { gameplay::InstallLoadingFix(true); } },
    { "SaveIntegrityFix",          [](const Config&) { gameplay::InstallSaveIntegrityFix(); } },
    { "VehicleInterpolation",      [](const Config&) { interp::InstallVehicleInterpolation(); } },
    { "WheelAndFxInterpolation",   [](const Config&) { interp::InstallWheelAndFxInterpolation(); } },
    { "CameraInterpolation",       [](const Config&) { interp::InstallCameraInterpolation(); } },
    { "DriverAndAeroInterpolation",[](const Config&) { interp::InstallDriverAndAeroInterpolation(); } },
    { "HelicopterInterpolation",   [](const Config&) { interp::InstallHelicopterInterpolation(); } },
    { "UiAndWorldInterpolation",   [](const Config&) { interp::InstallUiAndWorldInterpolation(); } },
    { "WeaponInterpolation",       [](const Config&) { interp::InstallWeaponInterpolation(); } },
    { "GinsuAudioFix",             [](const Config&) { audio::InstallGinsuAudioFix(); } },
    { "Dx11RhiOpt",                [](const Config&) { display::InstallDx11RhiOpt(); } },
    { "ArOverlayFix",              [](const Config&) { display::InstallArOverlayFix(); } },
    { "JitterController",          [](const Config&) { display::InstallJitterController(); } },
    { "MotionVectors",             [](const Config&) { display::InstallMotionVectors(); } },
    { "MotionBlur",                [](const Config&) { display::InstallMotionBlur(); } },
    { "SmaaT2xFix",                [](const Config&) { display::InstallSmaaT2xFix(); } },
    { "TemporalAa",                [](const Config&) { display::InitTemporalAa(); } },
    { "Upscaler",                  [](const Config&) { display::InitUpscaler(); } },
    { "TiledLightsFix",            [](const Config&) { display::InstallTiledLightsFix(); } },
    { "PlanarReflectionOpt",       [](const Config&) { display::InstallPlanarReflectionOpt(); } },
    { "ResampleFix",               [](const Config&) { display::InstallResampleFix(); } },
    { "OcclusionScaleFix",         [](const Config&) { display::InstallOcclusionScaleFix(); } },
    { "SamplerBiasFix",            [](const Config&) { display::InstallSamplerBiasFix(); } },
    { "DiaphragmDof",              [](const Config&) { display::InstallDiaphragmDof(); } },
    { "AutoExposureFix",           [](const Config&) { display::InstallAutoExposureFix(); } },
    { "Tonemapper",                [](const Config&) { display::InstallTonemapper(); } },
    { "UnleashedShadows",          [](const Config&) { display::InstallUnleashedShadows(); } },
    { "ShadowCascadeCache",        [](const Config&) { display::InstallShadowCascadeCache(); } },
    { "DynamicEnvmapOpt",          [](const Config&) { display::InstallDynamicEnvmapOpt(); } },
    { "Vbao",                      [](const Config&) { display::InstallVbao(); } },
    { "DisplayHub",                [](const Config&) { display::InstallDisplayHub(); } },
    { "RawInputFix",               [](const Config&) { input::InstallRawInputFix(); } },
    { "HudScalingFix",             [](const Config&) { display::InstallHudScalingFix(); } },
    { "AntiLag2",                  [](const Config&) { display::InstallAntiLag2(); } },
    { "PhotoModeEffects",          [](const Config&) { photomode::InstallPhotoModeEffects(); } },
    { "PhotoModeWorld",            [](const Config&) { photomode::InstallPhotoModeWorld(); } },
    { "PhotoModeUi",               [](const Config&) { photomode::InstallPhotoModeUi(); } },
    { "PhotoMode",                 [](const Config&) { photomode::InstallPhotoMode(); } },
    { "PhotoModeCapture",          [](const Config&) { photomode::InstallPhotoModeCapture(); } },
    // Initialize thread-spawning subsystems (Discord IPC worker and WinRT/WGI MTA threads) last
    // so hook installation completes before extra background threads start.
    { "DiscordRichPresence",       [](const Config& cfg) { gameplay::InstallDiscordRichPresence(cfg.enableDiscordRichPresence, nullptr); } },
    { "ImpulseTriggerFix",         [](const Config& cfg) { input::InstallImpulseTriggerFix(cfg.enableImpulseTriggers); } },
};

void InitializeAllSubsystems() {
    // Pre-warm SafetyHook's global allocator on this single bootstrap thread before
    // any concurrent subsystem installs hooks (mitigates /Zc:threadSafeInit- static init).
    (void)safetyhook::Allocator::global();

    const Config& cfg = Config::Get();
    log::Info(
        "Initializing Rivals-Unleashed (%s): MaxFps=%d, VSync=%d, AntiLag2=%d, Reflex=%d, MasterVol=%d, Speakers=%d, WinMode=%d, FlipModel=%d, AA=%d, ResScale=%d, AO=%d, Tonemapper=%d, Lighting=%d, Reflections=%d, ImpulseTriggers=%d, MuteKbRumble=%d, Deadzone=%d%%, SkipPopups=%d, BlazeRedirector=%s, SkipIntro=%d, SPPause=%d, DiscordRP=%d, PhotoMode=%d, PhotoKey=0x%02X, PhotoRes=%d, PhotoCrop=%d, PhotoSens=%.2f, LogLevel=%s, Watchdog=%d",
        GetBuildTargetName(),
        cfg.maxFps,
        cfg.vsync ? 1 : 0,
        cfg.antiLag2 ? 1 : 0,
        static_cast<int>(cfg.nvidiaReflex),
        cfg.masterVolume,
        static_cast<int>(cfg.speakers),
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
        cfg.enablePhotoMode ? 1 : 0,
        cfg.photoModeKeyboardKey,
        cfg.photoModeCaptureScale,
        cfg.photoModeCropToGuide ? 1 : 0,
        static_cast<double>(cfg.photoModeMouseSensitivity),
        log::FormatLogLevel(cfg.logLevel),
        cfg.hangWatchdog ? 1 : 0);

    ru::AttachProfilerIfLoaded(g_exeDir->c_str());
    ru::events::DispatchSubsystemPreInit();
    for (size_t i = 0; i < std::size(kSubsystems); ++i) {
        if (kSubsystems[i].init != nullptr) {
            kSubsystems[i].init(cfg);
        }
    }
    ru::events::DispatchSubsystemPostInit();

    log::Info("All enabled Rivals-Unleashed subsystems initialized.");
    log::Flush();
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
    *g_exeDir = exeDir;

    std::filesystem::path iniPath;
    bool iniFound = false;
    if (!dllDir.empty()) {
        iniPath = dllDir / L"RivalsUnleashed.ini";
        iniFound = Config::Load(iniPath);
    }
    if (!iniFound && !exeDir.empty() && exeDir != dllDir) {
        iniPath = exeDir / L"RivalsUnleashed.ini";
        iniFound = Config::Load(iniPath);
    }
    const std::filesystem::path defaultDir = !dllDir.empty() ? dllDir : exeDir;
    if (!iniFound && !defaultDir.empty()) {
        Config::SetIniPath(defaultDir / L"RivalsUnleashed.ini");
    }

    const Config& cfg = Config::Get();
    log::Init(defaultDir / L"RivalsUnleashed.log", cfg.logLevel);
    log::Info("Rivals-Unleashed v" RU_VERSION_STRING " attached via %s (PID=%lu)", GetBuildTargetName(), GetCurrentProcessId());
    Config::FlushLoadDiagnostics();

    ru::events::RegisterOnCleanExit([]() {
        ru::seh::DumpFaultSummary();
        log::Info("Rivals-Unleashed: game window closing; flushing log.");
        log::Flush();
    });

    // Apply Per-Monitor DPI Awareness V2 immediately before any game window is created
    display::ApplyEarlyDpiFix();

    // Arm Loader-Lock-safe deferred initialization (never suspends threads or installs hooks inside DllMain)
    frostbite::InstallEarlyExecutionContextHook(&InitializeAllSubsystems);
}

void OnProcessDetach(LPVOID lpvReserved) {
    // Module is pinned via GET_MODULE_HANDLE_EX_FLAG_PIN for the lifetime of the process,
    // so dynamic FreeLibrary unload cannot occur. Clean-exit diagnostics run from the
    // WM_NCDESTROY callback before process termination. On exit (lpvReserved != nullptr),
    // return immediately without touching locks or threads.
    if (lpvReserved != nullptr) {
        return;
    }

    if (g_singleInstanceMutex) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
}

} // namespace

} // namespace ru::loader

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        ru::loader::OnProcessAttach(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        ru::loader::OnProcessDetach(lpvReserved);
    }
    return TRUE;
}
