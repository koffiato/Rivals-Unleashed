// SPDX-License-Identifier: MIT
#include "core/EngineSettings.h"
#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Types.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ru::engine {
namespace {

// Verified IAT slots in NFS14.exe v1.4.0.0 x64 (.rdata):
// - MSVCR110.dll: __getmainargs (0x1413AA670), _initterm (0x1413AA6B0)
// - KERNEL32.dll: GetCommandLineA (0x1413AA1F8 — called by Frostbite's Main Engine Thread
//   at 0x1401475C4 after CRT _initterm has constructed all TypeInfo/ClassInfo instances and
//   immediately before fb::ExecutionContext @ 0x14016860D).
constexpr uintptr_t kIatMsvcrGetMainArgs   = 0x1413AA670ULL;
constexpr uintptr_t kIatMsvcrInitTerm      = 0x1413AA6B0ULL;
constexpr uintptr_t kIatKernelGetCmdLineA  = 0x1413AA1F8ULL;
constexpr uintptr_t kExecutionContextMidAddr = 0x14016860DULL;

// Frostbite 3 SettingsManager singleton & leaf lookup routine in NFS14.exe v1.4.0.0 x64:
// NOTE: 0x14016FAC0 is a leaf function (no .pdata entry), so we NEVER inline-hook it with MinHook;
// instead we invoke it directly once Frostbite has initialized ClientSettings (*0x141A4A8D0 != 0).
constexpr uintptr_t kSettingsManagerSingleton   = 0x141CACD28ULL;
constexpr uintptr_t kCachedClientSettingsGlobal = 0x141A4A8D0ULL;
constexpr uintptr_t kAddrSettingsGetContainer   = 0x14016FAC0ULL;

// Exact live-verified ClassInfo addresses in NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000):
constexpr uintptr_t kClassInfoAntSettings        = 0x141F317F0ULL;
constexpr uintptr_t kClassInfoGameRenderSettings = 0x141F49760ULL;
constexpr uintptr_t kClassInfoWindowSettings     = 0x141F6B480ULL;
constexpr uintptr_t kClassInfoGameTimeSettings   = 0x141F6B540ULL;
constexpr uintptr_t kClassInfoClientSettings     = 0x141F717F0ULL;
constexpr uintptr_t kClassInfoDxDisplaySettings  = 0x141F8A060ULL;

// NFS14.exe section bounds for overflow-safe reflection validation:
constexpr uintptr_t kExeScanStart  = 0x140000000ULL;
constexpr uintptr_t kExeScanEnd    = 0x1420BD000ULL;
constexpr uintptr_t kRdataStart    = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd      = 0x1419F0288ULL;
constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

// Frostbite 3's GameTime variable-FPS limiter computes minFrameTime = 1.0f / MaxVariableFps while
// requiring MaxVariableFps > MaxSimFps (30.0f) to keep sub-step VisualFrameInterpolation active.
// Using 10000.0f (0.1 ms min frame time) for MaxFps = 0 gives zero limiter sleep at any real GPU
// framerate while keeping variable-frame interpolation 100% active.
constexpr float kUnlimitedMaxVariableFps = 10000.0f;

using FnGetMainArgs     = int(__cdecl*)(int*, char***, char***, int, void*);
using FnInitTerm        = void(__cdecl*)(void*, void*);
using FnGetCommandLineA = LPSTR(WINAPI*)();
using FnGetContainer    = void*(__fastcall*)(uintptr_t settingsMgr, const fb::TypeInfo* typeInfo);

SRWLOCK g_iatHookLock = SRWLOCK_INIT;
FnGetMainArgs g_origGetMainArgs         = nullptr;
FnInitTerm g_origInitTerm               = nullptr;
FnGetCommandLineA g_origGetCommandLineA = nullptr;
bool g_hookedGetMainArgs     = false;
bool g_hookedInitTerm        = false;
bool g_hookedGetCommandLineA = false;
std::atomic<int> g_armedIatHookCount{0};

void (*g_onEngineReadyCallback)() = nullptr;
std::once_flag g_engineReadyOnce;
std::atomic<bool> g_engineReadyFired{false};

SafetyHookMid g_executionContextHook{};
std::vector<std::string> g_persistedArgStrings;
std::vector<char*> g_persistedArgv;

std::atomic<float> g_smoothedFrameDelta{1.0f / 60.0f};

// Verified SettingsManager reflection metadata (resolved lazily once engine is live):
struct SettingsReflectionCache {
    const fb::ClassInfo* ciGameTimeSettings   = nullptr;
    size_t offMaxVariableFps                  = 0; // +0x34 (Float32)
    size_t offMaxSimFps                       = 0; // +0x2C (Float32)
    size_t offForceSimRate                    = 0; // +0x30 (Uint32)

    const fb::ClassInfo* ciClientSettings     = nullptr;
    size_t offVisualFrameInterp               = 0; // +0xCA (Boolean)
    size_t offClientVsyncEnable               = 0; // +0xC9 (Boolean)

    const fb::ClassInfo* ciAntSettings        = nullptr;
    size_t offInterpolatePoses                = 0; // +0x47 (Boolean)
    size_t offForcePoseUpdate                 = 0; // +0x4A (Boolean)

    const fb::ClassInfo* ciWindowSettings     = nullptr;
    size_t offBordersEnable                   = 0; // +0x30 (Boolean)
    size_t offFullscreenAutoSize              = 0; // +0x32 (Boolean)

    const fb::ClassInfo* ciDxDisplaySettings  = nullptr;
    size_t offDxFullscreenModeEnable          = 0; // +0x70 (Boolean)
    size_t offDxFullscreen                    = 0; // +0x71 (Boolean)
    size_t offDxVsyncEnable                   = 0; // +0x72 (Boolean)

    const fb::ClassInfo* ciGameRenderSettings = nullptr;
    size_t offRenderFullscreen                = 0; // +0x94 (Boolean)
    size_t offForceVsyncEnable                = 0; // +0x95 (Boolean)
};

SettingsReflectionCache g_settingsMeta{};
std::once_flag g_resolveMetadataOnce;
std::atomic<bool> g_metadataValid{false};
SRWLOCK g_settingsSyncLock = SRWLOCK_INIT;
std::atomic<bool> g_settingsSyncInstalled{false};
std::atomic<int64_t> g_nextRefreshQpc{0};
std::atomic<int64_t> g_lastGameplaySimQpc{0};
std::atomic<uintptr_t> g_targetWindowHwnd{0};
SRWLOCK g_refreshRateCacheLock = SRWLOCK_INIT;
HMONITOR g_cachedRefreshMonitor = nullptr;
float g_cachedRefreshRateHz     = 0.0f;
bool g_loggedUnlimitedMode      = false;
int64_t g_qpcFreq = 0;
bool g_loggedSimRateBaseline        = false;
bool g_loggedClientSettingsBaseline = false;

float QueryMonitorRefreshRateUncached(HMONITOR hMon) noexcept {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    const bool haveMonInfo = (hMon != nullptr && GetMonitorInfoW(hMon, &mi) != FALSE);

    // 1. Prefer QueryDisplayConfig so fractional/high refresh rates (e.g. 164.92 / 165.00 / 239.76 Hz)
    // are resolved to exact hardware float precision rather than truncated integers.
    if (haveMonInfo) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) == ERROR_SUCCESS &&
            pathCount > 0 && pathCount <= 64) {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
            if (QueryDisplayConfig(
                    QDC_ONLY_ACTIVE_PATHS,
                    &pathCount,
                    paths.data(),
                    &modeCount,
                    modes.data(),
                    nullptr) == ERROR_SUCCESS) {
                for (UINT32 i = 0; i < pathCount; ++i) {
                    const auto& path = paths[i];
                    const UINT32 num = path.targetInfo.refreshRate.Numerator;
                    const UINT32 den = path.targetInfo.refreshRate.Denominator;
                    if (den == 0) {
                        continue;
                    }
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
                    srcName.header.type      = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    srcName.header.size      = sizeof(srcName);
                    srcName.header.adapterId = path.sourceInfo.adapterId;
                    srcName.header.id        = path.sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&srcName.header) == ERROR_SUCCESS &&
                        _wcsicmp(srcName.viewGdiDeviceName, mi.szDevice) == 0) {
                        const float hz = static_cast<float>(num) / static_cast<float>(den);
                        if (std::isfinite(hz) && hz >= 30.0f && hz <= 1000.0f) {
                            return hz;
                        }
                    }
                }
            }
        }
    }

    // 2. Fallback to EnumDisplaySettingsW on the target monitor (or primary display).
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (haveMonInfo && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) != FALSE &&
        dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
        return static_cast<float>(dm.dmDisplayFrequency);
    }
    dm = DEVMODEW{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) != FALSE &&
        dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
        return static_cast<float>(dm.dmDisplayFrequency);
    }

    return 60.0f;
}

float GetTargetDisplayRefreshRate(HWND hwnd, bool forceRequery = false) {
    HMONITOR hMon = nullptr;
    if (hwnd != nullptr && IsWindow(hwnd)) {
        hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    }
    if (hMon == nullptr) {
        hMon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }

    if (!forceRequery) {
        AcquireSRWLockShared(&g_refreshRateCacheLock);
        if (hMon == g_cachedRefreshMonitor && g_cachedRefreshRateHz >= 30.0f) {
            const float cached = g_cachedRefreshRateHz;
            ReleaseSRWLockShared(&g_refreshRateCacheLock);
            return cached;
        }
        ReleaseSRWLockShared(&g_refreshRateCacheLock);
    }

    const float queriedHz = QueryMonitorRefreshRateUncached(hMon);

    bool changed = false;
    AcquireSRWLockExclusive(&g_refreshRateCacheLock);
    if (hMon != g_cachedRefreshMonitor || std::fabs(queriedHz - g_cachedRefreshRateHz) > 0.05f) {
        g_cachedRefreshMonitor = hMon;
        g_cachedRefreshRateHz  = queriedHz;
        changed = true;
    }
    ReleaseSRWLockExclusive(&g_refreshRateCacheLock);

    if (changed) {
        log::Info("Framerate: MaxFps=-1 -> detected active display refresh rate %.2f Hz.", queriedHz);
    }
    return queriedHz;
}

float ResolveDesiredMaxVariableFps(const Config& cfg, HWND hwnd, bool forceDisplayRequery = false) {
    if (cfg.maxFps < 0) {
        return GetTargetDisplayRefreshRate(hwnd, forceDisplayRequery);
    }
    if (cfg.maxFps == 0) {
        return kUnlimitedMaxVariableFps;
    }
    return static_cast<float>(cfg.maxFps);
}

std::string ToLower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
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
    if (g_hookedGetMainArgs && g_origGetMainArgs) {
        mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(g_origGetMainArgs), nullptr);
        g_hookedGetMainArgs = false;
    }
    if (g_hookedInitTerm && g_origInitTerm) {
        mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(g_origInitTerm), nullptr);
        g_hookedInitTerm = false;
    }
    if (g_hookedGetCommandLineA && g_origGetCommandLineA) {
        mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(g_origGetCommandLineA), nullptr);
        g_hookedGetCommandLineA = false;
    }
    g_armedIatHookCount.store(0, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatHookLock);
}

void OnExecutionContextCtor(SafetyHookContext& ctx) {
    const int argcOld = static_cast<int>(ctx.rdx);
    char** const argvOld = reinterpret_cast<char**>(ctx.r8);

    if (argcOld <= 0 || argcOld > 512 || !argvOld) {
        log::Warn("ExecutionContext hook saw unexpected argc=%d argv=%p; skipping arg injection", argcOld, argvOld);
        return;
    }

    const Config& cfg = Config::Get();
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argcOld) + 20);

    // Preserve argv[0] (executable path)
    args.emplace_back(argvOld[0] ? argvOld[0] : "NFS14.exe");

    for (int i = 1; i < argcOld; ++i) {
        if (!argvOld[i]) {
            continue;
        }
        const std::string_view tok(argvOld[i]);
        const std::string low = ToLower(tok);

        // Strip physics-breaking simulation rate overrides that conflict with 30 Hz simulation.
        if (low == "-gametime.maxsimfps" || low == "-gametime.forcesimrate") {
            log::Warn(
                "Removed conflicting launch argument '%.*s' so Frostbite physics remain locked at 30 Hz.",
                static_cast<int>(tok.size()),
                tok.data());
            if (i + 1 < argcOld && argvOld[i + 1] && argvOld[i + 1][0] != '-') {
                ++i;
            }
            continue;
        }

        // Deduplicate settings managed by RivalsUnleashed.ini so INI settings take clean precedence.
        const bool managedFlag =
            low == "-gametime.maxvariablefps" ||
            low == "-client.visualframeinterpolation" ||
            low == "-disable-client-correction" ||
            (cfg.vsync != -1 && (EqualsIgnoreCase(tok, "-RenderDevice.VSyncEnable") ||
                                 EqualsIgnoreCase(tok, "-DxDisplay.VSyncEnable") ||
                                 EqualsIgnoreCase(tok, "-Client.VsyncEnable") ||
                                 EqualsIgnoreCase(tok, "-GameRender.ForceVSyncEnable"))) ||
            (cfg.borderlessFullscreen && (low == "-window.posx" ||
                                          low == "-window.posy" ||
                                          low == "-window.width" ||
                                          low == "-window.height" ||
                                          low == "-window.bordersenable" ||
                                          low == "-window.autosize" ||
                                          low == "-window.fullscreenautosize" ||
                                          low == "-dxdisplay.fullscreenmodeenable" ||
                                          low == "-dxdisplay.fullscreen" ||
                                          low == "-gamerender.fullscreen")) ||
            (cfg.fixDriverAnimation && (low == "-ant.interpolateposes" || low == "-ant.forceposeupdate"));

        if (managedFlag) {
            if (i + 1 < argcOld && argvOld[i + 1] && argvOld[i + 1][0] != '-') {
                ++i;
            }
            continue;
        }

        // Keep all other arguments (e.g. Frosty's `-dataPath ModData/Default`, `-Render.ForceFov`, etc.).
        args.emplace_back(tok);
    }

    const float desiredStartupFps = ResolveDesiredMaxVariableFps(cfg, nullptr, true);
    const int effectiveCliMaxFps  = static_cast<int>(std::lround(desiredStartupFps));
    if (cfg.maxFps == 0) {
        log::Info("Framerate: MaxFps=0 -> unlimited framerate active.");
    }

    args.emplace_back("-disable-client-correction");
    args.emplace_back("false");

    args.emplace_back("-Client.VisualFrameInterpolation");
    args.emplace_back("1");

    args.emplace_back("-GameTime.MaxVariableFps");
    args.emplace_back(std::to_string(effectiveCliMaxFps));

    if (cfg.borderlessFullscreen) {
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
        args.emplace_back("-DxDisplay.FullscreenModeEnable");
        args.emplace_back("0");
        args.emplace_back("-DxDisplay.Fullscreen");
        args.emplace_back("0");
        args.emplace_back("-GameRender.Fullscreen");
        args.emplace_back("0");
    }

    if (cfg.vsync == 0) {
        args.emplace_back("-DxDisplay.VSyncEnable");
        args.emplace_back("0");
        args.emplace_back("-Client.VsyncEnable");
        args.emplace_back("0");
    } else if (cfg.vsync == 1) {
        args.emplace_back("-DxDisplay.VSyncEnable");
        args.emplace_back("1");
        args.emplace_back("-Client.VsyncEnable");
        args.emplace_back("1");
    }

    if (cfg.fixDriverAnimation) {
        args.emplace_back("-Ant.InterpolatePoses");
        args.emplace_back("0");
        args.emplace_back("-Ant.ForcePoseUpdate");
        args.emplace_back("1");
    }

    g_persistedArgStrings = std::move(args);
    g_persistedArgv.clear();
    g_persistedArgv.reserve(g_persistedArgStrings.size() + 1);

    std::string summary;
    for (size_t i = 0; i < g_persistedArgStrings.size(); ++i) {
        g_persistedArgv.push_back(g_persistedArgStrings[i].data());
        if (i > 0) {
            if (!summary.empty()) {
                summary += ' ';
            }
            summary += g_persistedArgStrings[i];
        }
    }
    g_persistedArgv.push_back(nullptr);

    ctx.rdx = static_cast<uintptr_t>(g_persistedArgStrings.size());
    ctx.r8 = reinterpret_cast<uintptr_t>(g_persistedArgv.data());

    log::Info("Applied ExecutionContext arguments (%zu tokens): %s", g_persistedArgStrings.size(), summary.c_str());
}

void FireEngineReadyInternal(const char* triggerSource) {
    std::call_once(g_engineReadyOnce, [triggerSource]() {
        g_engineReadyFired.store(true, std::memory_order_release);
        RestoreEarlyIatHooks();

        log::Info("Engine unpack barrier passed via %s; installing hooks.", triggerSource ? triggerSource : "unknown");

        if (mem::IsMemoryReadable(kExecutionContextMidAddr, 16)) {
            g_executionContextHook = safetyhook::create_mid(
                reinterpret_cast<void*>(kExecutionContextMidAddr),
                &OnExecutionContextCtor);
            if (g_executionContextHook) {
                log::Info("Installed ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            } else {
                log::Error("Failed to install ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            }
        } else {
            log::Error("ExecutionContext address 0x%llX is not readable", static_cast<unsigned long long>(kExecutionContextMidAddr));
        }

        if (g_onEngineReadyCallback) {
            g_onEngineReadyCallback();
        }
    });
}

void __cdecl Hooked_InitTerm(void* pfbegin, void* pfend) {
    const FnInitTerm orig = g_origInitTerm;
    if (orig) {
        orig(pfbegin, pfend);
    }
    // Only fire AFTER C++ static initializers (__xc_a..__xc_z in .rdata) have finished running!
    const auto beginAddr = reinterpret_cast<uintptr_t>(pfbegin);
    if (!g_engineReadyFired.load(std::memory_order_acquire) &&
        mem::IsRangeWithin(beginAddr, sizeof(void*), kRdataStart, kRdataEnd) &&
        mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!_initterm");
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!__getmainargs");
    }
    const FnGetMainArgs orig = g_origGetMainArgs;
    return orig ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

LPSTR WINAPI Hooked_GetCommandLineA() {
    const FnGetCommandLineA orig = g_origGetCommandLineA;
    LPSTR cmd = orig ? orig() : nullptr;
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("KERNEL32!GetCommandLineA");
    }
    return cmd;
}

int TryArmEarlyIatHooks(bool logDiagnostics) {
    if (g_engineReadyFired.load(std::memory_order_acquire)) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_iatHookLock);
    if (g_engineReadyFired.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_iatHookLock);
        return 0;
    }

    int newlyArmed = 0;
    HMODULE hMsvcr = GetModuleHandleW(L"MSVCR110.dll");
    if (hMsvcr) {
        if (!g_hookedInitTerm && mem::IsMemoryReadable(kIatMsvcrInitTerm, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrInitTerm);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(&Hooked_InitTerm), &orig)) {
                    g_origInitTerm = reinterpret_cast<FnInitTerm>(orig);
                    g_hookedInitTerm = true;
                    ++newlyArmed;
                }
            }
        }

        if (!g_hookedGetMainArgs && mem::IsMemoryReadable(kIatMsvcrGetMainArgs, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrGetMainArgs);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(&Hooked_GetMainArgs), &orig)) {
                    g_origGetMainArgs = reinterpret_cast<FnGetMainArgs>(orig);
                    g_hookedGetMainArgs = true;
                    ++newlyArmed;
                }
            }
        }
    }

    HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.dll");
    if (hKernel32 && !g_hookedGetCommandLineA && mem::IsMemoryReadable(kIatKernelGetCmdLineA, sizeof(void*))) {
        void* cur = *reinterpret_cast<void* const*>(kIatKernelGetCmdLineA);
        if (IsPointerInsideModule(hKernel32, cur)) {
            void* orig = nullptr;
            if (mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(&Hooked_GetCommandLineA), &orig)) {
                g_origGetCommandLineA = reinterpret_cast<FnGetCommandLineA>(orig);
                g_hookedGetCommandLineA = true;
                ++newlyArmed;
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
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
            return 0;
        }
        Sleep(5);
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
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
            const ULONGLONG graceMs = hasIatHooks ? 2500ULL : 500ULL;

            if (elapsedMs >= graceMs) {
                FireEngineReadyInternal("DeferredUnpackWatchdog");
                return 0;
            }
        }
    }

    if (!g_engineReadyFired.load(std::memory_order_acquire)) {
        log::Warn("Deferred unpack watchdog timed out waiting for NFS14.exe .text unpack.");
    }
    return 0;
}

// ============================================================================
// Overflow-Safe & SEH-Guarded Direct fb::SettingsManager Synchronization
// ============================================================================

bool IsValidRdataCString(const mem::ReadableRangeCache& cache, const char* str) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(str);
    if (!mem::IsRangeWithin(addr, 2, kRdataStart, kRdataEnd)) {
        return false;
    }
    const size_t maxLen = std::min<size_t>(128, kRdataEnd - addr);
    if (!cache.IsReadable(addr, maxLen) || str[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < maxLen; ++i) {
        const unsigned char c = static_cast<unsigned char>(str[i]);
        if (c == '\0') {
            return i >= 2;
        }
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return false;
}

const char* SafeGetTypeInfoName(const mem::ReadableRangeCache& cache, const fb::TypeInfo* ti) noexcept {
    const auto tiAddr = reinterpret_cast<uintptr_t>(ti);
    const bool inKnownRange =
        mem::IsRangeWithin(tiAddr, sizeof(fb::TypeInfo), kTypeInfoStart, kTypeInfoEnd) ||
        mem::IsRangeWithin(tiAddr, sizeof(fb::TypeInfo), kDataStart, kDataEnd);
    if (!inKnownRange || !cache.IsReadable(tiAddr, sizeof(fb::TypeInfo))) {
        return nullptr;
    }

    const fb::TypeInfo::TypeInfoData* data = ti->getTypeInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    const bool validDataRange =
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kTypeInfoStart, kTypeInfoEnd) ||
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kDataStart, kDataEnd) ||
        mem::IsRangeWithin(dataAddr, sizeof(fb::TypeInfo::TypeInfoData), kRdataStart, kRdataEnd);
    if (!validDataRange || !cache.IsReadable(dataAddr, sizeof(fb::TypeInfo::TypeInfoData))) {
        return nullptr;
    }
    return IsValidRdataCString(cache, data->name) ? data->name : nullptr;
}

const char* SafeGetClassInfoName(const mem::ReadableRangeCache& cache, const fb::ClassInfo* ci) noexcept {
    const auto ciAddr = reinterpret_cast<uintptr_t>(ci);
    if (!mem::IsRangeWithin(ciAddr, sizeof(fb::ClassInfo), kTypeInfoStart, kTypeInfoEnd) ||
        !cache.IsReadable(ciAddr, sizeof(fb::ClassInfo))) {
        return nullptr;
    }

    const fb::ClassInfoData* data = ci->getClassInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    if (!mem::IsRangeWithin(dataAddr, sizeof(fb::ClassInfoData), kTypeInfoStart, kTypeInfoEnd) ||
        !cache.IsReadable(dataAddr, sizeof(fb::ClassInfoData))) {
        return nullptr;
    }
    return IsValidRdataCString(cache, data->basicInfo.name) ? data->basicInfo.name : nullptr;
}

size_t FindVerifiedFieldOffset(
    const mem::ReadableRangeCache& cache,
    const fb::ClassInfo* ci,
    const char* expectedClassName,
    const char* fieldName,
    const char* expectedTypeName) noexcept {
    const char* cname = SafeGetClassInfoName(cache, ci);
    if (!cname || std::strcmp(cname, expectedClassName) != 0) {
        return 0;
    }

    const fb::ClassInfoData* data = ci->getClassInfoData();
    const fb::u16 totalSize = data->basicInfo.totalSize;
    const fb::u8 count = data->basicInfo.fieldCount;
    const fb::FieldInfoData* fields = data->fields;
    const auto fieldsAddr = reinterpret_cast<uintptr_t>(fields);

    if (count == 0 || !fields) {
        return 0;
    }

    const size_t span = static_cast<size_t>(count) * sizeof(fb::FieldInfoData);
    if (!mem::IsRangeWithin(fieldsAddr, span, kFieldInfStart, kFieldInfEnd) ||
        !cache.IsReadable(fieldsAddr, span)) {
        return 0;
    }

    for (fb::u8 i = 0; i < count; ++i) {
        const char* fname = fields[i].name;
        if (!IsValidRdataCString(cache, fname) || std::strcmp(fname, fieldName) != 0) {
            continue;
        }
        const size_t off = static_cast<size_t>(fields[i].fieldOffset);
        if (off < sizeof(fb::DataContainer) || (totalSize > 0 && off >= totalSize)) {
            continue;
        }
        if (expectedTypeName != nullptr && fields[i].fieldTypePtr != nullptr) {
            const char* ftype = SafeGetTypeInfoName(cache, fields[i].fieldTypePtr);
            if (!ftype || std::strcmp(ftype, expectedTypeName) != 0) {
                continue;
            }
        }
        return off;
    }
    return 0;
}

void PopulateSettingsMetadataBody(const mem::ReadableRangeCache* cache) noexcept {
    const auto* ciTime   = reinterpret_cast<const fb::ClassInfo*>(kClassInfoGameTimeSettings);
    const auto* ciClient = reinterpret_cast<const fb::ClassInfo*>(kClassInfoClientSettings);
    const auto* ciAnt    = reinterpret_cast<const fb::ClassInfo*>(kClassInfoAntSettings);
    const auto* ciWin    = reinterpret_cast<const fb::ClassInfo*>(kClassInfoWindowSettings);
    const auto* ciDx     = reinterpret_cast<const fb::ClassInfo*>(kClassInfoDxDisplaySettings);
    const auto* ciRender = reinterpret_cast<const fb::ClassInfo*>(kClassInfoGameRenderSettings);

    g_settingsMeta.offMaxVariableFps = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "MaxVariableFps", "Float32");
    g_settingsMeta.offMaxSimFps      = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "MaxSimFps", "Float32");
    g_settingsMeta.offForceSimRate   = FindVerifiedFieldOffset(*cache, ciTime, "GameTimeSettings", "ForceSimRate", "Uint32");
    if (g_settingsMeta.offMaxVariableFps != 0) {
        g_settingsMeta.ciGameTimeSettings = ciTime;
    }

    g_settingsMeta.offVisualFrameInterp = FindVerifiedFieldOffset(*cache, ciClient, "ClientSettings", "VisualFrameInterpolation", "Boolean");
    g_settingsMeta.offClientVsyncEnable = FindVerifiedFieldOffset(*cache, ciClient, "ClientSettings", "VsyncEnable", "Boolean");
    if (g_settingsMeta.offVisualFrameInterp != 0) {
        g_settingsMeta.ciClientSettings = ciClient;
    }

    g_settingsMeta.offInterpolatePoses = FindVerifiedFieldOffset(*cache, ciAnt, "AntSettings", "InterpolatePoses", "Boolean");
    g_settingsMeta.offForcePoseUpdate  = FindVerifiedFieldOffset(*cache, ciAnt, "AntSettings", "ForcePoseUpdate", "Boolean");
    if (g_settingsMeta.offInterpolatePoses != 0 && g_settingsMeta.offForcePoseUpdate != 0) {
        g_settingsMeta.ciAntSettings = ciAnt;
    }

    g_settingsMeta.offBordersEnable      = FindVerifiedFieldOffset(*cache, ciWin, "WindowSettings", "BordersEnable", "Boolean");
    g_settingsMeta.offFullscreenAutoSize = FindVerifiedFieldOffset(*cache, ciWin, "WindowSettings", "FullscreenAutoSize", "Boolean");
    if (g_settingsMeta.offBordersEnable != 0) {
        g_settingsMeta.ciWindowSettings = ciWin;
    }

    g_settingsMeta.offDxFullscreenModeEnable = FindVerifiedFieldOffset(*cache, ciDx, "DxDisplaySettings", "FullscreenModeEnable", "Boolean");
    g_settingsMeta.offDxFullscreen           = FindVerifiedFieldOffset(*cache, ciDx, "DxDisplaySettings", "Fullscreen", "Boolean");
    g_settingsMeta.offDxVsyncEnable          = FindVerifiedFieldOffset(*cache, ciDx, "DxDisplaySettings", "VSyncEnable", "Boolean");
    if (g_settingsMeta.offDxVsyncEnable != 0 || g_settingsMeta.offDxFullscreen != 0) {
        g_settingsMeta.ciDxDisplaySettings = ciDx;
    }

    g_settingsMeta.offRenderFullscreen = FindVerifiedFieldOffset(*cache, ciRender, "GameRenderSettings", "Fullscreen", "Boolean");
    g_settingsMeta.offForceVsyncEnable = FindVerifiedFieldOffset(*cache, ciRender, "GameRenderSettings", "ForceVSyncEnable", "Boolean");
    if (g_settingsMeta.offForceVsyncEnable != 0 || g_settingsMeta.offRenderFullscreen != 0) {
        g_settingsMeta.ciGameRenderSettings = ciRender;
    }
}

bool PopulateSettingsMetadataSeh(const mem::ReadableRangeCache* cache) noexcept {
    __try {
        PopulateSettingsMetadataBody(cache);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void EnsureSettingsMetadataResolved() {
    std::call_once(g_resolveMetadataOnce, []() {
        mem::ReadableRangeCache cache;
        cache.Build(kExeScanStart, kExeScanEnd);

        if (!PopulateSettingsMetadataSeh(&cache)) {
            log::Warn("SettingsManager reflection: SEH caught exception during metadata verification; skipping direct sync.");
            return;
        }

        log::Info(
            "SettingsManager reflection verified: GameTime=%p(MaxVarFps=+0x%zX,MaxSim=+0x%zX,ForceSim=+0x%zX), "
            "Client=%p(VFI=+0x%zX,Vsync=+0x%zX), Ant=%p(Interp=+0x%zX,Force=+0x%zX), "
            "Window=%p(Borders=+0x%zX,FsAuto=+0x%zX), DxDisplay=%p(FsMode=+0x%zX,Fs=+0x%zX,VSync=+0x%zX), "
            "GameRender=%p(Fs=+0x%zX,ForceVSync=+0x%zX)",
            reinterpret_cast<const void*>(g_settingsMeta.ciGameTimeSettings),
            g_settingsMeta.offMaxVariableFps,
            g_settingsMeta.offMaxSimFps,
            g_settingsMeta.offForceSimRate,
            reinterpret_cast<const void*>(g_settingsMeta.ciClientSettings),
            g_settingsMeta.offVisualFrameInterp,
            g_settingsMeta.offClientVsyncEnable,
            reinterpret_cast<const void*>(g_settingsMeta.ciAntSettings),
            g_settingsMeta.offInterpolatePoses,
            g_settingsMeta.offForcePoseUpdate,
            reinterpret_cast<const void*>(g_settingsMeta.ciWindowSettings),
            g_settingsMeta.offBordersEnable,
            g_settingsMeta.offFullscreenAutoSize,
            reinterpret_cast<const void*>(g_settingsMeta.ciDxDisplaySettings),
            g_settingsMeta.offDxFullscreenModeEnable,
            g_settingsMeta.offDxFullscreen,
            g_settingsMeta.offDxVsyncEnable,
            reinterpret_cast<const void*>(g_settingsMeta.ciGameRenderSettings),
            g_settingsMeta.offRenderFullscreen,
            g_settingsMeta.offForceVsyncEnable);

        g_metadataValid.store(g_settingsMeta.ciGameTimeSettings != nullptr, std::memory_order_release);
    });
}

void* QuerySettingsContainerSeh(uintptr_t settingsMgr, const fb::ClassInfo* ci) noexcept {
    __try {
        auto getContainer = reinterpret_cast<FnGetContainer>(kAddrSettingsGetContainer);
        return getContainer(settingsMgr, ci);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void ApplySettingsToContainer(const fb::ClassInfo* typeInfo, void* rawContainer, bool forceDisplayRequery) {
    if (!typeInfo || !rawContainer) {
        return;
    }

    auto* bytes = static_cast<uint8_t*>(rawContainer);
    const Config& cfg = Config::Get();

    if (typeInfo == g_settingsMeta.ciGameTimeSettings) {
        const HWND targetHwnd = reinterpret_cast<HWND>(g_targetWindowHwnd.load(std::memory_order_relaxed));
        const float desiredMaxFps = ResolveDesiredMaxVariableFps(cfg, targetHwnd, forceDisplayRequery);

        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (cfg.maxFps == 0 && !g_loggedUnlimitedMode) {
            g_loggedUnlimitedMode = true;
        }
        if (!g_loggedSimRateBaseline) {
            const float curSim = (g_settingsMeta.offMaxSimFps != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offMaxSimFps)
                                     : -1.0f;
            const uint32_t curForce = (g_settingsMeta.offForceSimRate != 0)
                                          ? *reinterpret_cast<const uint32_t*>(bytes + g_settingsMeta.offForceSimRate)
                                          : 0u;
            const float curVar = (g_settingsMeta.offMaxVariableFps != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offMaxVariableFps)
                                     : -1.0f;
            if (cfg.maxFps == 0) {
                log::Info(
                    "SettingsManager: live GameTimeSettings (MaxVariableFps=Unlimited[%.0f], MaxSimFps=%.1f, ForceSimRate=%u)",
                    curVar,
                    curSim,
                    curForce);
            } else {
                log::Info(
                    "SettingsManager: live GameTimeSettings (MaxVariableFps=%.2f, MaxSimFps=%.1f, ForceSimRate=%u)",
                    curVar,
                    curSim,
                    curForce);
            }
            g_loggedSimRateBaseline = true;
        }

        if (g_settingsMeta.offMaxVariableFps != 0) {
            auto* maxVarPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offMaxVariableFps);
            if (std::fabs(*maxVarPtr - desiredMaxFps) > 0.05f) {
                const float prev = *maxVarPtr;
                *maxVarPtr = desiredMaxFps;
                if (cfg.maxFps == 0) {
                    log::Info("SettingsManager: set GameTimeSettings.MaxVariableFps: %.2f -> Unlimited (%.0f)", prev, desiredMaxFps);
                } else {
                    log::Info("SettingsManager: set GameTimeSettings.MaxVariableFps: %.2f -> %.2f", prev, desiredMaxFps);
                }
            }
        }

        // Guard against external user.cfg / launch option >30 Hz physics overrides.
        if (g_settingsMeta.offMaxSimFps != 0) {
            auto* maxSimPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offMaxSimFps);
            if (*maxSimPtr > 30.5f) {
                const float prev = *maxSimPtr;
                *maxSimPtr = 30.0f;
                log::Warn("SettingsManager: clamped GameTimeSettings.MaxSimFps: %.1f -> 30.0", prev);
            }
        }
        if (g_settingsMeta.offForceSimRate != 0) {
            auto* forceSimPtr = reinterpret_cast<uint32_t*>(bytes + g_settingsMeta.offForceSimRate);
            if (*forceSimPtr > 30u) {
                const uint32_t prev = *forceSimPtr;
                *forceSimPtr = 0u;
                log::Warn("SettingsManager: reset GameTimeSettings.ForceSimRate: %u -> 0", prev);
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciClientSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (!g_loggedClientSettingsBaseline) {
            const unsigned curVfi = (g_settingsMeta.offVisualFrameInterp != 0)
                                        ? *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offVisualFrameInterp)
                                        : 0u;
            const unsigned curVs = (g_settingsMeta.offClientVsyncEnable != 0)
                                       ? *reinterpret_cast<const uint8_t*>(bytes + g_settingsMeta.offClientVsyncEnable)
                                       : 0u;
            log::Info(
                "SettingsManager: live ClientSettings (VisualFrameInterpolation=%u, VsyncEnable=%u)",
                curVfi,
                curVs);
            g_loggedClientSettingsBaseline = true;
        }
        if (g_settingsMeta.offVisualFrameInterp != 0) {
            auto* vfiPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offVisualFrameInterp);
            if (*vfiPtr != 1) {
                *vfiPtr = 1;
                log::Info("SettingsManager: enabled ClientSettings.VisualFrameInterpolation=1");
            }
        }
        if (cfg.vsync != -1 && g_settingsMeta.offClientVsyncEnable != 0) {
            const uint8_t want = (cfg.vsync == 1) ? 1u : 0u;
            auto* vsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offClientVsyncEnable);
            if (*vsPtr != want) {
                *vsPtr = want;
                log::Info("SettingsManager: set ClientSettings.VsyncEnable=%u", static_cast<unsigned>(want));
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciAntSettings && cfg.fixDriverAnimation) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offInterpolatePoses != 0) {
            auto* ipPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offInterpolatePoses);
            if (*ipPtr != 0) {
                *ipPtr = 0;
                log::Info("SettingsManager: set AntSettings.InterpolatePoses=0");
            }
        }
        if (g_settingsMeta.offForcePoseUpdate != 0) {
            auto* fpPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offForcePoseUpdate);
            if (*fpPtr != 1) {
                *fpPtr = 1;
                log::Info("SettingsManager: set AntSettings.ForcePoseUpdate=1");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciWindowSettings && cfg.borderlessFullscreen) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offBordersEnable != 0) {
            auto* bordersPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offBordersEnable);
            if (*bordersPtr != 0) {
                *bordersPtr = 0;
                log::Info("SettingsManager: set WindowSettings.BordersEnable=0 (native borderless)");
            }
        }
        if (g_settingsMeta.offFullscreenAutoSize != 0) {
            auto* fsAutoPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offFullscreenAutoSize);
            if (*fsAutoPtr != 1) {
                *fsAutoPtr = 1;
                log::Info("SettingsManager: set WindowSettings.FullscreenAutoSize=1");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciDxDisplaySettings && (cfg.vsync != -1 || cfg.borderlessFullscreen)) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (cfg.borderlessFullscreen) {
            if (g_settingsMeta.offDxFullscreenModeEnable != 0) {
                auto* fsModePtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxFullscreenModeEnable);
                if (*fsModePtr != 0) {
                    *fsModePtr = 0;
                    log::Info("SettingsManager: set DxDisplaySettings.FullscreenModeEnable=0");
                }
            }
            if (g_settingsMeta.offDxFullscreen != 0) {
                auto* fsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxFullscreen);
                if (*fsPtr != 0) {
                    *fsPtr = 0;
                    log::Info("SettingsManager: set DxDisplaySettings.Fullscreen=0 (native borderless)");
                }
            }
        }
        if (cfg.vsync != -1 && g_settingsMeta.offDxVsyncEnable != 0) {
            // Frostbite intentionally sets DxDisplaySettings.VSyncEnable=1 during loading screens so
            // the render thread yields on VBlank while streaming world bundles; only force VSync=0
            // during active gameplay (or always when VSync=1 is explicitly requested).
            if (cfg.vsync == 1 || IsGameplaySimActive()) {
                const uint8_t want = (cfg.vsync == 1) ? 1u : 0u;
                auto* vsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxVsyncEnable);
                if (*vsPtr != want) {
                    *vsPtr = want;
                    log::Info("SettingsManager: set DxDisplaySettings.VSyncEnable=%u", static_cast<unsigned>(want));
                }
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciGameRenderSettings && (cfg.vsync == 0 || cfg.borderlessFullscreen)) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (cfg.borderlessFullscreen && g_settingsMeta.offRenderFullscreen != 0) {
            auto* rfsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offRenderFullscreen);
            if (*rfsPtr != 0) {
                *rfsPtr = 0;
                log::Info("SettingsManager: set GameRenderSettings.Fullscreen=0");
            }
        }
        if (cfg.vsync == 0 && g_settingsMeta.offForceVsyncEnable != 0) {
            auto* fvsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offForceVsyncEnable);
            if (*fvsPtr != 0) {
                *fvsPtr = 0;
                log::Info("SettingsManager: cleared GameRenderSettings.ForceVSyncEnable=0");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
    }
}

bool ReadSettingsManagerPtrSeh(uintptr_t& outMgr) noexcept {
    __try {
        const uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(kSettingsManagerSingleton);
        if (mgr < 0x10000ULL || mgr > 0x00007FFFFFFEFFFFULL) {
            return false;
        }
        (void)*reinterpret_cast<const volatile uintptr_t*>(mgr);
        outMgr = mgr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ValidateSettingsContainerSeh(uintptr_t contAddr, size_t totalSize, uintptr_t& outVft) noexcept {
    if (contAddr < 0x10000ULL || contAddr > 0x00007FFFFFFEFFFFULL || totalSize < sizeof(uintptr_t)) {
        return false;
    }
    __try {
        outVft = *reinterpret_cast<const uintptr_t*>(contAddr);
        (void)*reinterpret_cast<const volatile uint8_t*>(contAddr + totalSize - 1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void SyncKnownSettingsContainersNow(bool forceDisplayRequery = false) {
    // Zero-syscall SEH validation (eliminates VirtualQuery syscalls on Dx11Render Present thread).
    uintptr_t settingsMgr = 0;
    if (!ReadSettingsManagerPtrSeh(settingsMgr)) {
        return;
    }

    EnsureSettingsMetadataResolved();
    if (!g_metadataValid.load(std::memory_order_acquire)) {
        return;
    }

    const fb::ClassInfo* const targets[] = {
        g_settingsMeta.ciGameTimeSettings,
        g_settingsMeta.ciClientSettings,
        g_settingsMeta.ciAntSettings,
        g_settingsMeta.ciWindowSettings,
        g_settingsMeta.ciDxDisplaySettings,
        g_settingsMeta.ciGameRenderSettings,
    };

    for (const fb::ClassInfo* ci : targets) {
        if (!ci) {
            continue;
        }
        void* container = QuerySettingsContainerSeh(settingsMgr, ci);
        const auto contAddr = reinterpret_cast<uintptr_t>(container);
        uintptr_t contVft = 0;
        if (ValidateSettingsContainerSeh(contAddr, ci->getSize(), contVft) &&
            mem::IsRangeWithin(contVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            ApplySettingsToContainer(ci, container, forceDisplayRequery);
        }
    }
}

} // namespace

void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)()) {
    g_onEngineReadyCallback = onEngineReadyCallback;

    TryArmEarlyIatHooks(true);

    HANDLE hThread = CreateThread(nullptr, 0, &DeferredUnpackWatchdogThread, nullptr, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    }
}

void TriggerEngineReadyIfUnpacked() {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("ProxyEntrypoint");
    }
}

void InstallSettingsManagerSync() {
    if (g_settingsSyncInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcFreq = freq.QuadPart;
    }

    // Metadata resolution and SettingsManager container sync run lazily on Present once
    // Frostbite's SettingsManager is live (zero inline hook on leaf 0x14016FAC0).
    log::Info("Armed deferred SettingsManager container sync.");
}

void RefreshEngineSettings(void* hwnd) {
    if (hwnd != nullptr) {
        g_targetWindowHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
    }
    if (!g_settingsSyncInstalled.load(std::memory_order_acquire) || g_qpcFreq <= 0) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t nextAllowed = g_nextRefreshQpc.load(std::memory_order_relaxed);
    if (now.QuadPart < nextAllowed) {
        return;
    }

    // Throttle container re-verification to once every 0.5 seconds so Present overhead is zero.
    const int64_t interval = g_qpcFreq / 2;
    if (g_nextRefreshQpc.compare_exchange_strong(
            nextAllowed,
            now.QuadPart + interval,
            std::memory_order_relaxed,
            std::memory_order_relaxed)) {
        SyncKnownSettingsContainersNow(false);
    }
}

void ForceRefreshEngineSettings(void* hwnd) {
    if (hwnd != nullptr) {
        g_targetWindowHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
    }
    if (!g_settingsSyncInstalled.load(std::memory_order_acquire)) {
        return;
    }
    SyncKnownSettingsContainersNow(true);
}

void NotifyGameplaySimTick() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    g_lastGameplaySimQpc.store(now.QuadPart, std::memory_order_relaxed);
}

bool IsGameplaySimActive() noexcept {
    if (g_qpcFreq <= 0) {
        return false;
    }
    const int64_t lastSim = g_lastGameplaySimQpc.load(std::memory_order_relaxed);
    if (lastSim <= 0) {
        return false;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    // Active if a 30 Hz vehicle simulation tick ran within the last 0.20 seconds (6 physics ticks),
    // allowing VSync to yield immediately when simulation pauses for sector streaming.
    return now.QuadPart >= lastSim && (now.QuadPart - lastSim) <= (g_qpcFreq / 5);
}

void UpdateFrameDelta(float dtSeconds) {
    if (!std::isfinite(dtSeconds) || dtSeconds <= 0.0001f || dtSeconds >= 0.25f) {
        return;
    }

    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    const float clamped = std::clamp(dtSeconds, kMinDt, kMaxDt);

    const float prev = g_smoothedFrameDelta.load(std::memory_order_relaxed);
    const float smoothed = std::clamp(prev + 0.15f * (clamped - prev), kMinDt, kMaxDt);
    g_smoothedFrameDelta.store(smoothed, std::memory_order_relaxed);
}

float GetSmoothedFrameDelta() {
    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    return std::clamp(g_smoothedFrameDelta.load(std::memory_order_relaxed), kMinDt, kMaxDt);
}

} // namespace ru::engine
