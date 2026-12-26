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
#include "display/RenderPipeline.h"
#include "display/ResampleFix.h"
#include "display/SamplerBiasFix.h"
#include "display/ShadowCascadeCache.h"
#include "display/SmaaT2xFix.h"
#include "display/TemporalAa.h"
#include "display/TiledLightsFix.h"
#include "display/Tonemapper.h"
#include "display/UnleashedShadows.h"
#include "display/Upscaler.h"
#include "display/Gtao.h"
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

enum class InitPhase : uint8_t {
    Diagnostics = 0,
    Engine,
    GameplayAndAudio,
    Interpolation,
    RenderPipeline,
    WindowAndLatency,
    OverlaysAndUi,
    BackgroundWorkers,
};

struct SubsystemDesc {
    InitPhase phase;
    const char* name;
    void (*init)(const Config&);
};

constexpr SubsystemDesc kSubsystems[] = {
    // Phase 0: Diagnostics
    { InitPhase::Diagnostics,       "HangDebugger",               [](const Config&) { diag::InstallHangDebugger(); } },
    // Phase 1: Engine core and Frostbite systems
    { InitPhase::Engine,            "JobSystemOpt",               [](const Config&) { frostbite::InstallJobSystemOpt(); } },
    { InitPhase::Engine,            "PathfindingFix",             [](const Config&) { frostbite::InstallPathfindingFix(); } },
    { InitPhase::Engine,            "EngineSettings",             [](const Config&) { frostbite::InstallEngineSettings(); } },
    { InitPhase::Engine,            "EnginePatches",              [](const Config&) { frostbite::InstallEnginePatches(); } },
    { InitPhase::Engine,            "TerrainVtFix",               [](const Config&) { frostbite::InstallTerrainVtFix(); } },
    { InitPhase::Engine,            "VegetationFix",              [](const Config&) { frostbite::InstallVegetationFix(); } },
    { InitPhase::Engine,            "EnlightenFix",               [](const Config&) { frostbite::InstallEnlightenFix(); } },
    { InitPhase::Engine,            "CasBundleCacheFix",          [](const Config&) { frostbite::InstallCasBundleCacheFix(); } },
    { InitPhase::Engine,            "Lz4FastDecoder",             [](const Config&) { frostbite::InstallLz4FastDecoder(); } },
    { InitPhase::Engine,            "ShaderSystemFix",            [](const Config&) { frostbite::InstallShaderSystemFix(); } },
    { InitPhase::Engine,            "StreamingPoolFix",           [](const Config&) { frostbite::InstallStreamingPoolFix(); } },
    { InitPhase::Engine,            "RendererParticleFix",        [](const Config&) { frostbite::InstallRendererParticleFix(); } },
    { InitPhase::Engine,            "HavokPhysicsFix",            [](const Config&) { frostbite::InstallHavokPhysicsFix(); } },
    // Phase 2: Audio, UI blueprint hooks, and gameplay systems (BlueprintPatcher precedes its consumers)
    { InitPhase::GameplayAndAudio,  "EaAudioCoreFix",             [](const Config&) { audio::InstallEaAudioCoreFix(); } },
    { InitPhase::GameplayAndAudio,  "HeadphoneBinauralFix",       [](const Config&) { audio::InstallHeadphoneBinauralFix(); } },
    { InitPhase::GameplayAndAudio,  "ScaleformFix",               [](const Config&) { ui::InstallScaleformFix(); } },
    { InitPhase::GameplayAndAudio,  "EmpTargetingFix",            [](const Config&) { gameplay::InstallEmpTargetingFix(); } },
    { InitPhase::GameplayAndAudio,  "EventSpawnerFix",            [](const Config&) { gameplay::InstallEventSpawnerFix(); } },
    { InitPhase::GameplayAndAudio,  "BlueprintPatcher",           [](const Config&) { frostbite::InstallBlueprintPatcher(); } },
    { InitPhase::GameplayAndAudio,  "SettingsMenuMod",            [](const Config&) { ui::InstallSettingsMenuMod(); } },
    { InitPhase::GameplayAndAudio,  "IntroSkipFix",               [](const Config& cfg) { gameplay::InstallIntroSkipFix(cfg.skipIntro, true); } },
    { InitPhase::GameplayAndAudio,  "VideoSlotFix",               [](const Config&) { gameplay::InstallVideoSlotFix(); } },
    { InitPhase::GameplayAndAudio,  "OnlineNetworkFix",           [](const Config&) { gameplay::InstallOnlineNetworkFix(); } },
    { InitPhase::GameplayAndAudio,  "SinglePlayerPauseFix",       [](const Config&) { gameplay::InstallSinglePlayerPauseFix(); } },
    { InitPhase::GameplayAndAudio,  "LoadingFix",                 [](const Config&) { gameplay::InstallLoadingFix(true); } },
    { InitPhase::GameplayAndAudio,  "SaveIntegrityFix",           [](const Config&) { gameplay::InstallSaveIntegrityFix(); } },
    // Phase 3: Frame interpolation and dependent engine-audio timing
    { InitPhase::Interpolation,     "VehicleInterpolation",       [](const Config&) { interp::InstallVehicleInterpolation(); } },
    { InitPhase::Interpolation,     "WheelAndFxInterpolation",    [](const Config&) { interp::InstallWheelAndFxInterpolation(); } },
    { InitPhase::Interpolation,     "CameraInterpolation",        [](const Config&) { interp::InstallCameraInterpolation(); } },
    { InitPhase::Interpolation,     "DriverAndAeroInterpolation", [](const Config&) { interp::InstallDriverAndAeroInterpolation(); } },
    { InitPhase::Interpolation,     "HelicopterInterpolation",    [](const Config&) { interp::InstallHelicopterInterpolation(); } },
    { InitPhase::Interpolation,     "UiAndWorldInterpolation",    [](const Config&) { interp::InstallUiAndWorldInterpolation(); } },
    { InitPhase::Interpolation,     "WeaponInterpolation",        [](const Config&) { interp::InstallWeaponInterpolation(); } },
    { InitPhase::Interpolation,     "GinsuAudioFix",              [](const Config&) { audio::InstallGinsuAudioFix(); } },
    // Phase 4: RHI and WorldRenderer pass pipeline (TemporalAa precedes Upscaler)
    { InitPhase::RenderPipeline,    "Dx11RhiOpt",                 [](const Config&) { display::InstallDx11RhiOpt(); } },
    { InitPhase::RenderPipeline,    "ArOverlayFix",               [](const Config&) { display::InstallArOverlayFix(); } },
    { InitPhase::RenderPipeline,    "JitterController",           [](const Config&) { display::InstallJitterController(); } },
    { InitPhase::RenderPipeline,    "MotionVectors",              [](const Config&) { display::InstallMotionVectors(); } },
    { InitPhase::RenderPipeline,    "MotionBlur",                 [](const Config&) { display::InstallMotionBlur(); } },
    { InitPhase::RenderPipeline,    "RenderPipeline",             [](const Config&) { display::InstallRenderPipeline(); } },
    { InitPhase::RenderPipeline,    "SmaaT2xFix",                 [](const Config&) { display::InstallSmaaT2xFix(); } },
    { InitPhase::RenderPipeline,    "TemporalAa",                 [](const Config&) { display::InitTemporalAa(); } },
    { InitPhase::RenderPipeline,    "Upscaler",                   [](const Config&) { display::InitUpscaler(); } },
    { InitPhase::RenderPipeline,    "TiledLightsFix",             [](const Config&) { display::InstallTiledLightsFix(); } },
    { InitPhase::RenderPipeline,    "PlanarReflectionOpt",        [](const Config&) { display::InstallPlanarReflectionOpt(); } },
    { InitPhase::RenderPipeline,    "ResampleFix",                [](const Config&) { display::InstallResampleFix(); } },
    { InitPhase::RenderPipeline,    "OcclusionScaleFix",          [](const Config&) { display::InstallOcclusionScaleFix(); } },
    { InitPhase::RenderPipeline,    "SamplerBiasFix",             [](const Config&) { display::InstallSamplerBiasFix(); } },
    { InitPhase::RenderPipeline,    "DiaphragmDof",               [](const Config&) { display::InstallDiaphragmDof(); } },
    { InitPhase::RenderPipeline,    "AutoExposureFix",            [](const Config&) { display::InstallAutoExposureFix(); } },
    { InitPhase::RenderPipeline,    "Tonemapper",                 [](const Config&) { display::InstallTonemapper(); } },
    { InitPhase::RenderPipeline,    "UnleashedShadows",           [](const Config&) { display::InstallUnleashedShadows(); } },
    { InitPhase::RenderPipeline,    "ShadowCascadeCache",         [](const Config&) { display::InstallShadowCascadeCache(); } },
    { InitPhase::RenderPipeline,    "DynamicEnvmapOpt",           [](const Config&) { display::InstallDynamicEnvmapOpt(); } },
    { InitPhase::RenderPipeline,    "Gtao",                       [](const Config&) { display::InstallGtao(); } },
    // Phase 5: Windowing, swapchain hub (also initializes Reflex/Anti-Lag 2 on device creation), input, HUD
    { InitPhase::WindowAndLatency,  "DisplayHub",                 [](const Config&) { display::InstallDisplayHub(); } },
    { InitPhase::WindowAndLatency,  "RawInputFix",                [](const Config&) { input::InstallRawInputFix(); } },
    { InitPhase::WindowAndLatency,  "HudScalingFix",              [](const Config&) { display::InstallHudScalingFix(); } },
    { InitPhase::WindowAndLatency,  "AntiLag2",                   [](const Config&) { display::InstallAntiLag2(); } },
    // Phase 6: Photo Mode composition layers
    { InitPhase::OverlaysAndUi,     "PhotoModeEffects",           [](const Config&) { photomode::InstallPhotoModeEffects(); } },
    { InitPhase::OverlaysAndUi,     "PhotoModeWorld",             [](const Config&) { photomode::InstallPhotoModeWorld(); } },
    { InitPhase::OverlaysAndUi,     "PhotoModeUi",                [](const Config&) { photomode::InstallPhotoModeUi(); } },
    { InitPhase::OverlaysAndUi,     "PhotoMode",                  [](const Config&) { photomode::InstallPhotoMode(); } },
    { InitPhase::OverlaysAndUi,     "PhotoModeCapture",           [](const Config&) { photomode::InstallPhotoModeCapture(); } },
    // Phase 7: Thread-spawning subsystems (Discord IPC worker and WinRT/WGI MTA threads) run last
    // so hook installation completes before extra background threads start.
    { InitPhase::BackgroundWorkers, "DiscordRichPresence",        [](const Config& cfg) { gameplay::InstallDiscordRichPresence(cfg.enableDiscordRichPresence, nullptr); } },
    { InitPhase::BackgroundWorkers, "ImpulseTriggerFix",          [](const Config& cfg) { input::InstallImpulseTriggerFix(cfg.enableImpulseTriggers); } },
};

constexpr bool AreSubsystemsOrderedByPhase() noexcept {
    for (size_t i = 1; i < std::size(kSubsystems); ++i) {
        if (static_cast<uint8_t>(kSubsystems[i].phase) < static_cast<uint8_t>(kSubsystems[i - 1].phase)) {
            return false;
        }
    }
    return true;
}
static_assert(AreSubsystemsOrderedByPhase(), "kSubsystems entries must be ordered by InitPhase.");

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
