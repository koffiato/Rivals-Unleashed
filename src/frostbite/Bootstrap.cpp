// SPDX-License-Identifier: MIT
#include "frostbite/Bootstrap.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/Singletons.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ru::frostbite {
namespace {

// Verified IAT slots in NFS14.exe v1.4.0.0 x64 (.rdata):
// - MSVCR110.dll: __getmainargs (0x1413AA670), _initterm (0x1413AA6B0)
// - KERNEL32.dll: GetCommandLineA (0x1413AA1F8, called by Frostbite's Main Engine Thread
//   at 0x1401475C4 after CRT _initterm has constructed all TypeInfo/ClassInfo instances and
//   immediately before fb::ExecutionContext @ 0x14016860D).
constexpr uintptr_t kIatMsvcrGetMainArgs     = 0x1413AA670ULL;
constexpr uintptr_t kIatMsvcrInitTerm        = 0x1413AA6B0ULL;
constexpr uintptr_t kIatKernelGetCmdLineA    = 0x1413AA1F8ULL;
constexpr uintptr_t kExecutionContextBegin   = 0x1401685F0ULL;
constexpr uintptr_t kExecutionContextEnd     = 0x140168756ULL;
constexpr uintptr_t kExecutionContextMidAddr = 0x14016860DULL;
constexpr uint8_t kSigExecutionContextMid[14] = {
    0x48, 0x89, 0x74, 0x24, 0x68, // mov qword ptr [rsp + 0x68], rsi
    0x4D, 0x8B, 0xF0,             // mov r14, r8
    0x48, 0x63, 0xF2,             // movsxd rsi, edx
    0x48, 0x8B, 0xE9,             // mov rbp, rcx
};


constexpr uint32_t kSafeVtPatchSlotCount                    = 736u;       // stock 368
constexpr uint32_t kTargetAudioDataMgrMaxReadIssueCount     = 16u;       // stock 1
constexpr uint32_t kTargetAudioDataMgrMaxReadActiveCount    = 32u;       // stock 2

using FnGetMainArgs                   = int(__cdecl*)(int*, char***, char***, int, void*);
using FnInitTerm                      = void(__cdecl*)(void*, void*);
using FnGetCommandLineA               = LPSTR(WINAPI*)();

SRWLOCK g_iatHookLock = SRWLOCK_INIT;
std::atomic<FnGetMainArgs> g_origGetMainArgs{nullptr};
std::atomic<FnInitTerm> g_origInitTerm{nullptr};
std::atomic<FnGetCommandLineA> g_origGetCommandLineA{nullptr};
bool g_hookedGetMainArgs     = false;
bool g_hookedInitTerm        = false;
bool g_hookedGetCommandLineA = false;
std::atomic<bool> g_iatHooksClosed{false};
std::atomic<int> g_armedIatHookCount{0};
HANDLE g_watchdogStopEvent = nullptr;
HANDLE g_watchdogThread    = nullptr;

void (*g_onEngineReadyCallback)() = nullptr;
std::once_flag g_engineReadyOnce;
std::atomic<bool> g_engineReadyFired{false};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid>    g_executionContextHook{};
std::atomic<uint32_t>            g_activeEngineSettingsCalls{0};

ru::NoDestruct<std::vector<std::string>> g_persistedArgStrings{};
ru::NoDestruct<std::vector<char*>> g_persistedArgv{};
static_assert(std::is_trivially_destructible_v<decltype(g_persistedArgStrings)>);
static_assert(std::is_trivially_destructible_v<decltype(g_persistedArgv)>);

std::string ToLower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool IsManagedTerrainCliArg(std::string_view low) noexcept {
    return low == "-visualterrain.textureskipmipspeed" ||
           low == "-visualterrain.textureatlassamplecountxfactor" ||
           low == "-visualterrain.textureatlassamplecountyfactor" ||
           low == "-visualterrain.texturerenderjobcount" ||
           low == "-visualterrain.texturerenderjobslaunchedperframecountmax" ||
           low == "-visualterrain.textureclodframecount" ||
           low == "-visualterrain.texturestreamabletextureinstancebuffersize" ||
           low == "-visualterrain.texturecompressjobcount" ||
           low == "-visualterrain.slotreusewaitcount" ||
           low == "-visualterrain.patchslotcount" ||
           low == "-terrainstreaming.activefreestreamingdataloadjobcount" ||
           low == "-terrainstreaming.heightfieldatlassamplecountxfactor" ||
           low == "-terrainstreaming.heightfieldatlassamplecountyfactor" ||
           low == "-terrainstreaming.maskatlassamplecountxfactor" ||
           low == "-terrainstreaming.maskatlassamplecountyfactor" ||
           low == "-terrainstreaming.coloratlassamplecountxfactor" ||
           low == "-terrainstreaming.coloratlassamplecountyfactor";
}

bool IsPointerInsideModule(HMODULE mod, const void* ptr) {
    if (!mod || !ptr) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    return mem::IsRangeWithin(addr, 1, base, base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage));
}

void RestoreEarlyIatHooks() {
    AcquireSRWLockExclusive(&g_iatHookLock);
    g_iatHooksClosed.store(true, std::memory_order_release);
    if (g_hookedGetMainArgs) {
        if (const FnGetMainArgs orig = g_origGetMainArgs.load(std::memory_order_acquire)) {
            mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedGetMainArgs = false;
    }
    if (g_hookedInitTerm) {
        if (const FnInitTerm orig = g_origInitTerm.load(std::memory_order_acquire)) {
            mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedInitTerm = false;
    }
    if (g_hookedGetCommandLineA) {
        if (const FnGetCommandLineA orig = g_origGetCommandLineA.load(std::memory_order_acquire)) {
            mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedGetCommandLineA = false;
    }
    g_armedIatHookCount.store(0, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatHookLock);
}

void OnExecutionContextCtor(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEngineSettingsCalls);
    const int argcOld = static_cast<int>(ctx.rdx);
    char** const argvOld = reinterpret_cast<char**>(ctx.r8);

    if (argcOld <= 0 || argcOld > 512 || !argvOld) {
        log::Warn("Bootstrap: ExecutionContext hook saw unexpected argc=%d argv=%p; skipping arg injection", argcOld, argvOld);
        return;
    }

    const Config& cfg = Config::Get();
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argcOld) + 64);
    std::string detectedDataPath;

    // Preserve argv[0] (executable path)
    args.emplace_back(argvOld[0] ? argvOld[0] : "NFS14.exe");

    auto isOptionValueToken = [](const char* tok) noexcept -> bool {
        if (!tok || tok[0] == '\0') {
            return false;
        }
        if (tok[0] != '-') {
            return true;
        }
        return std::isdigit(static_cast<unsigned char>(tok[1])) != 0;
    };

    for (int i = 1; i < argcOld; ++i) {
        if (!argvOld[i]) {
            continue;
        }
        const std::string_view tok(argvOld[i]);
        const std::string low = ToLower(tok);

        // Strip physics-breaking simulation rate overrides that conflict with 30 Hz simulation.
        if (low == "-gametime.maxsimfps" || low == "-gametime.forcesimrate") {
            log::Warn(
                "Bootstrap: removed conflicting launch argument '%.*s' so Frostbite physics remain locked at 30 Hz.",
                static_cast<int>(tok.size()),
                tok.data());
            if (i + 1 < argcOld && isOptionValueToken(argvOld[i + 1])) {
                ++i;
            }
            continue;
        }

        // Deduplicate settings managed by RivalsUnleashed.ini so INI settings take clean precedence.
        const bool managedFlag =
            low == "-gametime.maxvariablefps" ||
            low == "-gametime.doublenotickwait" ||
            low == "-client.visualframeinterpolation" ||
            low == "-disable-client-correction" ||
            low == "-gamerender.resolutionscale" ||
            low == "-render.resolutionscale" ||
            low == "-worldrender.postprocessantialiasingmode" ||
            IsManagedTerrainCliArg(low) ||
            low == "-renderdevice.vsyncenable" ||
            low == "-dxdisplay.vsyncenable" ||
            low == "-client.vsyncenable" ||
            low == "-gamerender.forcevsyncenable" ||
            (low == "-window.posx" ||
             low == "-window.posy" ||
             low == "-window.width" ||
             low == "-window.height" ||
             low == "-window.bordersenable" ||
             low == "-window.autosize" ||
             low == "-window.fullscreenautosize" ||
             low == "-renderdevice.fullscreenmodeenable" ||
             low == "-renderdevice.fullscreen" ||
             low == "-dxdisplay.fullscreenmodeenable" ||
             low == "-dxdisplay.fullscreen" ||
             low == "-gamerender.fullscreen" ||
             low == "-ant.interpolateposes" ||
             low == "-ant.forceposeupdate");

        if (managedFlag) {
            if (i + 1 < argcOld && isOptionValueToken(argvOld[i + 1])) {
                ++i;
            }
            continue;
        }

        // Keep all other arguments (e.g. Frosty's `-dataPath ModData/Default`, `-Render.ForceFov`, etc.).
        if (low == "-datapath" && i + 1 < argcOld && argvOld[i + 1] != nullptr) {
            detectedDataPath.assign(argvOld[i + 1]);
        } else if (low.size() > 10 && low.compare(0, 10, "-datapath=") == 0) {
            detectedDataPath.assign(tok.substr(10));
        }
        args.emplace_back(tok);
    }

    const float desiredStartupFps = ResolveDesiredMaxVariableFps(cfg, nullptr, true);
    const int effectiveCliMaxFps  = static_cast<int>(std::lround(desiredStartupFps));
    const uint32_t waitFrames     = ComputeTerrainWaitFrames(cfg, desiredStartupFps);
    SetTerrainVtSlotWaitFrames(waitFrames);

    if (cfg.maxFps == 0) {
        log::Info("Bootstrap: Framerate MaxFps=0 -> unlimited framerate active.");
    }

    args.emplace_back("-disable-client-correction");
    args.emplace_back("false");

    args.emplace_back("-Client.VisualFrameInterpolation");
    args.emplace_back("1");

    args.emplace_back("-GameTime.MaxVariableFps");
    args.emplace_back(std::to_string(effectiveCliMaxFps));

    // Prevent GameTime::tick Mode 4 (0x1403B73E6) from sleeping a second time on non-sim frames
    // whenever a 30 Hz simulation tick runs slower than non-sim frames.
    args.emplace_back("-GameTime.DoubleNoTickWait");
    args.emplace_back("0");

    if (cfg.windowMode == WindowMode::Borderless) {
        RECT monRect{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        HMONITOR hPrimary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hPrimary && GetMonitorInfoW(hPrimary, &mi)) {
            monRect = mi.rcMonitor;
        }
        const int monW = monRect.right - monRect.left;
        const int monH = monRect.bottom - monRect.top;

        args.emplace_back("-Window.PosX");
        args.emplace_back(std::to_string(monRect.left));
        args.emplace_back("-Window.PosY");
        args.emplace_back(std::to_string(monRect.top));
        if (monW > 0 && monH > 0) {
            args.emplace_back("-Window.Width");
            args.emplace_back(std::to_string(monW));
            args.emplace_back("-Window.Height");
            args.emplace_back(std::to_string(monH));
        }
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("0");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("1");
        args.emplace_back("-RenderDevice.FullscreenModeEnable");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.Fullscreen");
        args.emplace_back("0");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("0");
    } else if (cfg.windowMode == WindowMode::Windowed) {
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("1");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.FullscreenModeEnable");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.Fullscreen");
        args.emplace_back("0");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("0");
    } else if (cfg.windowMode == WindowMode::Fullscreen) {
        args.emplace_back("-Window.BordersEnable");
        args.emplace_back("0");
        args.emplace_back("-Window.FullscreenAutoSize");
        args.emplace_back("0");
        args.emplace_back("-RenderDevice.FullscreenModeEnable");
        args.emplace_back("1");
        args.emplace_back("-RenderDevice.Fullscreen");
        args.emplace_back("1");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("1");
    }

    {
        const int aaMode = std::clamp(static_cast<int>(cfg.antiAliasing), 0, 5);
        args.emplace_back("-WorldRender.PostProcessAntialiasingMode");
        args.emplace_back(std::to_string(aaMode));

        const int clampedScalePct = std::clamp(cfg.resolutionScale, 50, 150);
        char scaleBuf[32]{};
        std::snprintf(scaleBuf, sizeof(scaleBuf), "%.2f", static_cast<double>(clampedScalePct) / 100.0);
        args.emplace_back("-GameRender.ResolutionScale");
        args.emplace_back(scaleBuf);
    }

    // GameRenderer::ctor (0x14029420D) registers DxDisplaySettings under "RenderDevice"
    // (Scripts/Game.cfg:615 sets RenderDevice.VsyncEnable 1; ClientSettings.VsyncEnable +0xC9 is dead).
    args.emplace_back("-RenderDevice.VSyncEnable");
    args.emplace_back(cfg.vsync ? "1" : "0");
    if (!cfg.vsync) {
        args.emplace_back("-GameRender.ForceVSyncEnable");
        args.emplace_back("0");
    }

    args.emplace_back("-Ant.InterpolatePoses");
    args.emplace_back("0");
    args.emplace_back("-Ant.ForcePoseUpdate");
    args.emplace_back("1");

    // High-FPS / high-speed VisualTerrain & TerrainStreaming settings (preventing distant mountain VT
    // atlas tile thrashing, mip-skip square artifacts, 4-bit CLOD nibble overflow, fixed node pool
    // exhaustion, and CAS job starvation):
    args.emplace_back("-VisualTerrain.TextureSkipMipSpeed");
    args.emplace_back("120");
    args.emplace_back("-VisualTerrain.TextureAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-VisualTerrain.TextureAtlasSampleCountYFactor");
    args.emplace_back("2");
    args.emplace_back("-VisualTerrain.TextureRenderJobCount");
    args.emplace_back("8");
    args.emplace_back("-VisualTerrain.TextureRenderJobsLaunchedPerFrameCountMax");
    args.emplace_back("8");
    args.emplace_back("-VisualTerrain.TextureClodFrameCount");
    args.emplace_back("15");
    args.emplace_back("-VisualTerrain.TextureStreamableTextureInstanceBufferSize");
    args.emplace_back("1048576");
    args.emplace_back("-VisualTerrain.TextureCompressJobCount");
    args.emplace_back("8");
    args.emplace_back("-VisualTerrain.SlotReuseWaitCount");
    args.emplace_back(std::to_string(waitFrames));
    args.emplace_back("-VisualTerrain.PatchSlotCount");
    args.emplace_back(std::to_string(kSafeVtPatchSlotCount));

    args.emplace_back("-TerrainStreaming.ActiveFreeStreamingDataLoadJobCount");
    args.emplace_back("8");
    args.emplace_back("-TerrainStreaming.HeightfieldAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.HeightfieldAtlasSampleCountYFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.MaskAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.MaskAtlasSampleCountYFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.ColorAtlasSampleCountXFactor");
    args.emplace_back("2");
    args.emplace_back("-TerrainStreaming.ColorAtlasSampleCountYFactor");
    args.emplace_back("2");

    // Un-choke SoundDataManager chunk I/O issue/active caps (stock 1 issue/frame, 2 active reads)
    // so first-load UI waves in Hideout are not starved behind world/texture/mesh CAS streaming.
    // Note: vanilla Win32 initfs_Win32 already overrides Audio.DataManagerCacheSize to 104857600 (100 MiB);
    // do not override DataManagerCacheSize downward because HP2 mounts >32 MiB of bundle audio.
    args.emplace_back("-Audio.DataManagerMaxReadIssueCount");
    args.emplace_back(std::to_string(kTargetAudioDataMgrMaxReadIssueCount));
    args.emplace_back("-Audio.DataManagerMaxReadActiveCount");
    args.emplace_back(std::to_string(kTargetAudioDataMgrMaxReadActiveCount));

    *g_persistedArgStrings = std::move(args);
    g_persistedArgv->clear();
    g_persistedArgv->reserve(g_persistedArgStrings->size() + 1);

    std::string summary;
    for (size_t i = 0; i < g_persistedArgStrings->size(); ++i) {
        g_persistedArgv->push_back((*g_persistedArgStrings)[i].data());
        if (i > 0) {
            if (!summary.empty()) {
                summary += ' ';
            }
            summary += (*g_persistedArgStrings)[i];
        }
    }
    g_persistedArgv->push_back(nullptr);

    ctx.rdx = static_cast<uintptr_t>(g_persistedArgStrings->size());
    ctx.r8 = reinterpret_cast<uintptr_t>(g_persistedArgv->data());

    log::Info("Bootstrap: applied ExecutionContext arguments (%zu tokens).", g_persistedArgStrings->size());
    if (!detectedDataPath.empty()) {
        log::Info("Bootstrap: ExecutionContext preserving -dataPath '%s'.", detectedDataPath.c_str());
    }
    log::Debug("Bootstrap: ExecutionContext args: %s", summary.c_str());
    log::Flush();
}

void FireEngineReadyInternal(const char* triggerSource) {
    std::call_once(g_engineReadyOnce, [triggerSource]() {
        RestoreEarlyIatHooks();

        log::Info("Bootstrap: engine unpack barrier passed via %s; installing hooks.", triggerSource ? triggerSource : "unknown");

        // Pre-warm SafetyHook's global allocator on this single bootstrap thread before
        // installing any hook (mitigates /Zc:threadSafeInit- static init races).
        (void)safetyhook::Allocator::global();

        // Detect legacy FramerateUnlocker.asi or any pre-existing JMP hook on ExecutionContext::ctor (+0x0D).
        {
            const bool hasLegacyAsi = (GetModuleHandleW(L"FramerateUnlocker.asi") != nullptr);
            uint8_t hookBytes[5]{};
            bool hasPreHook = false;
            uintptr_t jumpTarget = 0u;
            if (mem::IsMemoryReadable(kExecutionContextMidAddr, sizeof(hookBytes))) {
                std::memcpy(hookBytes, reinterpret_cast<const void*>(kExecutionContextMidAddr), sizeof(hookBytes));
                if (hookBytes[0] == 0xE9) {
                    int32_t rel = 0;
                    std::memcpy(&rel, hookBytes + 1, sizeof(rel));
                    jumpTarget = static_cast<uintptr_t>(
                        static_cast<intptr_t>(kExecutionContextMidAddr + 5u) + static_cast<intptr_t>(rel));
                    hasPreHook = true;
                }
            }
            if (hasLegacyAsi || hasPreHook) {
                if (hasPreHook) {
                    log::Error(
                        "Bootstrap: CONFLICT DETECTED: Legacy FramerateUnlocker.asi=%d, ExecutionContext hook @ 0x%llX already patched (jmp -> 0x%llX). "
                        "Remove FramerateUnlocker.asi, any standalone ASI loader, commands.txt, and RivalsUnlocked.fbpack.",
                        hasLegacyAsi ? 1 : 0,
                        static_cast<unsigned long long>(kExecutionContextMidAddr),
                        static_cast<unsigned long long>(jumpTarget));
                } else {
                    log::Error(
                        "Bootstrap: CONFLICT DETECTED: Legacy FramerateUnlocker.asi is loaded alongside Rivals Unleashed. "
                        "Remove FramerateUnlocker.asi, any standalone ASI loader, commands.txt, and RivalsUnlocked.fbpack.");
                }
                log::WriteCrashLine(
                    "RivalsUnleashed: CONFLICT DETECTED (legacy FramerateUnlocker.asi or pre-hooked ExecutionContext 0x14016860D).\n");
            }
        }

        if (ru::hooks::VerifyFunctionPdataContaining(
                kExecutionContextMidAddr,
                kExecutionContextBegin,
                kExecutionContextEnd,
                "fb::ExecutionContext::ctor",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeEngineSettingsCalls, 200);
            if (tx.AddMidVerified(
                    g_executionContextHook,
                    kExecutionContextMidAddr,
                    kSigExecutionContextMid,
                    sizeof(kSigExecutionContextMid),
                    &OnExecutionContextCtor,
                    "fb::ExecutionContext::ctor")) {
                tx.Commit();
                log::Info("Bootstrap: installed ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            } else {
                tx.Rollback();
                log::Error("Bootstrap: failed to install ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            }
        } else {
            log::Error("Bootstrap: ExecutionContext .pdata verification failed for 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
        }

        if (g_onEngineReadyCallback) {
            g_onEngineReadyCallback();
        }
        g_engineReadyFired.store(true, std::memory_order_release);
    });
}

void __cdecl Hooked_InitTerm(void* pfbegin, void* pfend) {
    const FnInitTerm orig = g_origInitTerm.load(std::memory_order_acquire);
    if (orig) {
        orig(pfbegin, pfend);
    }
    // Only fire AFTER C++ static initializers (__xc_a..__xc_z in .rdata) have finished running.
    const auto beginAddr = reinterpret_cast<uintptr_t>(pfbegin);
    if (!g_engineReadyFired.load(std::memory_order_acquire) &&
        mem::IsRangeWithin(beginAddr, sizeof(void*), ru::frostbite::kRdataStart, ru::frostbite::kRdataEnd) &&
        mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!_initterm");
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!__getmainargs");
    }
    const FnGetMainArgs orig = g_origGetMainArgs.load(std::memory_order_acquire);
    return orig ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

LPSTR WINAPI Hooked_GetCommandLineA() {
    const FnGetCommandLineA orig = g_origGetCommandLineA.load(std::memory_order_acquire);
    LPSTR cmd = orig ? orig() : nullptr;
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("KERNEL32!GetCommandLineA");
    }
    return cmd;
}

int TryArmEarlyIatHooks(bool logDiagnostics) {
    if (g_engineReadyFired.load(std::memory_order_acquire) ||
        g_iatHooksClosed.load(std::memory_order_acquire)) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_iatHookLock);
    if (g_engineReadyFired.load(std::memory_order_acquire) ||
        g_iatHooksClosed.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_iatHookLock);
        return 0;
    }

    int newlyArmed = 0;
    HMODULE hMsvcr = GetModuleHandleW(L"MSVCR110.dll");
    if (hMsvcr) {
        if (!g_hookedInitTerm && mem::IsMemoryReadable(kIatMsvcrInitTerm, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrInitTerm);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                g_origInitTerm.store(reinterpret_cast<FnInitTerm>(cur), std::memory_order_release);
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(&Hooked_InitTerm), &orig)) {
                    if (orig) {
                        g_origInitTerm.store(reinterpret_cast<FnInitTerm>(orig), std::memory_order_release);
                    }
                    g_hookedInitTerm = true;
                    ++newlyArmed;
                } else {
                    g_origInitTerm.store(nullptr, std::memory_order_release);
                }
            }
        }

        if (!g_hookedGetMainArgs && mem::IsMemoryReadable(kIatMsvcrGetMainArgs, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrGetMainArgs);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                g_origGetMainArgs.store(reinterpret_cast<FnGetMainArgs>(cur), std::memory_order_release);
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(&Hooked_GetMainArgs), &orig)) {
                    if (orig) {
                        g_origGetMainArgs.store(reinterpret_cast<FnGetMainArgs>(orig), std::memory_order_release);
                    }
                    g_hookedGetMainArgs = true;
                    ++newlyArmed;
                } else {
                    g_origGetMainArgs.store(nullptr, std::memory_order_release);
                }
            }
        }
    }

    HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.dll");
    if (hKernel32 && !g_hookedGetCommandLineA && mem::IsMemoryReadable(kIatKernelGetCmdLineA, sizeof(void*))) {
        void* cur = *reinterpret_cast<void* const*>(kIatKernelGetCmdLineA);
        if (IsPointerInsideModule(hKernel32, cur)) {
            g_origGetCommandLineA.store(reinterpret_cast<FnGetCommandLineA>(cur), std::memory_order_release);
            void* orig = nullptr;
            if (mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(&Hooked_GetCommandLineA), &orig)) {
                if (orig) {
                    g_origGetCommandLineA.store(reinterpret_cast<FnGetCommandLineA>(orig), std::memory_order_release);
                }
                g_hookedGetCommandLineA = true;
                ++newlyArmed;
            } else {
                g_origGetCommandLineA.store(nullptr, std::memory_order_release);
            }
        }
    }

    const int totalArmed =
        (g_hookedInitTerm ? 1 : 0) +
        (g_hookedGetMainArgs ? 1 : 0) +
        (g_hookedGetCommandLineA ? 1 : 0);
    g_armedIatHookCount.store(totalArmed, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatHookLock);

    if (logDiagnostics) {
        log::Info("Bootstrap: armed %d early IAT hook(s).", totalArmed);
    } else if (newlyArmed > 0) {
        log::Info("Bootstrap: armed %d deferred IAT hook(s) (total=%d).", newlyArmed, totalArmed);
    }

    return totalArmed;
}

DWORD WINAPI DeferredUnpackWatchdogThread(LPVOID) {
    ULONGLONG unpackDetectedTick = 0;

    for (int attempt = 0; attempt < 12000; ++attempt) {
        if (g_engineReadyFired.load(std::memory_order_acquire) ||
            g_iatHooksClosed.load(std::memory_order_acquire)) {
            return 0;
        }
        if (g_watchdogStopEvent != nullptr) {
            if (WaitForSingleObject(g_watchdogStopEvent, 5) != WAIT_TIMEOUT) {
                return 0;
            }
        } else {
            Sleep(5);
        }
        if (g_engineReadyFired.load(std::memory_order_acquire) ||
            g_iatHooksClosed.load(std::memory_order_acquire)) {
            return 0;
        }

        if (g_armedIatHookCount.load(std::memory_order_acquire) < 3) {
            TryArmEarlyIatHooks(false);
        }

        if (mem::IsExecutableUnpacked()) {
            const ULONGLONG now = GetTickCount64();
            if (unpackDetectedTick == 0) {
                unpackDetectedTick = now;
            }
            const ULONGLONG elapsedMs = now - unpackDetectedTick;
            const bool hasIatHooks = g_armedIatHookCount.load(std::memory_order_acquire) > 0;
            const ULONGLONG graceMs = hasIatHooks ? 15000ULL : 500ULL;

            if (elapsedMs >= graceMs) {
                FireEngineReadyInternal("DeferredUnpackWatchdog");
                return 0;
            }
        }
    }

    if (!g_engineReadyFired.load(std::memory_order_acquire)) {
        log::Warn("Bootstrap: deferred unpack watchdog timed out waiting for NFS14.exe .text unpack.");
    }
    return 0;
}

} // namespace

void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)()) {
    g_onEngineReadyCallback = onEngineReadyCallback;

    TryArmEarlyIatHooks(true);

    if (g_watchdogStopEvent == nullptr) {
        g_watchdogStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    g_watchdogThread = CreateThread(nullptr, 0, &DeferredUnpackWatchdogThread, nullptr, 0, nullptr);
    if (g_watchdogThread == nullptr && g_watchdogStopEvent != nullptr) {
        CloseHandle(g_watchdogStopEvent);
        g_watchdogStopEvent = nullptr;
    }
}

void TriggerEngineReadyIfUnpacked() {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("ProxyEntrypoint");
    }
}

} // namespace ru::frostbite
