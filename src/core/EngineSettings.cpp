// SPDX-License-Identifier: MIT
#include "core/EngineSettings.h"
#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ru::engine {
namespace {

// Verified IAT slots in NFS14.exe v1.4.0.0 x64 for MSVCR110.dll (ImportDesc[6]):
// ImportDesc[6] is resolved by Core/Activation64.dll BEFORE DINPUT8.dll (ImportDesc[9])
// and d3d11.dll (ImportDesc[12]), and __set_app_type / __getmainargs are called by
// __tmainCRTStartup immediately after LoadLibrary finishes (outside the Loader Lock)
// and strictly BEFORE WinMain / fb::ExecutionContext (0x14016860D).
constexpr uintptr_t kIatMsvcrGetMainArgs = 0x1413AA670ULL;
constexpr uintptr_t kIatMsvcrSetAppType = 0x1413AA678ULL;
constexpr uintptr_t kExecutionContextMidAddr = 0x14016860DULL;

using FnSetAppType = void(__cdecl*)(int);
using FnGetMainArgs = int(__cdecl*)(int*, char***, char***, int, void*);

FnSetAppType g_origSetAppType = nullptr;
FnGetMainArgs g_origGetMainArgs = nullptr;
bool g_hookedSetAppType = false;
bool g_hookedGetMainArgs = false;

void (*g_onEngineReadyCallback)() = nullptr;
std::once_flag g_engineReadyOnce;
std::atomic<bool> g_engineReadyFired{false};

SafetyHookMid g_executionContextHook{};
std::vector<std::string> g_persistedArgStrings;
std::vector<char*> g_persistedArgv;

std::atomic<float> g_smoothedFrameDelta{1.0f / 60.0f};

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
    return addr >= base && addr < (base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage));
}

void RestoreEarlyIatHooks() {
    if (g_hookedSetAppType && g_origSetAppType) {
        mem::PatchVtableSlot(kIatMsvcrSetAppType, reinterpret_cast<void*>(g_origSetAppType), nullptr);
        g_hookedSetAppType = false;
    }
    if (g_hookedGetMainArgs && g_origGetMainArgs) {
        mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(g_origGetMainArgs), nullptr);
        g_hookedGetMainArgs = false;
    }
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
    args.reserve(static_cast<size_t>(argcOld) + 16);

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
            (cfg.vsync != -1 && EqualsIgnoreCase(tok, "-RenderDevice.VsyncEnable")) ||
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

    const int effectiveMaxFps = (cfg.maxFps == 0) ? 1000 : cfg.maxFps;

    args.emplace_back("-disable-client-correction");
    args.emplace_back("false");

    args.emplace_back("-Client.VisualFrameInterpolation");
    args.emplace_back("1");

    args.emplace_back("-GameTime.MaxVariableFps");
    args.emplace_back(std::to_string(effectiveMaxFps));

    if (cfg.vsync == 0) {
        args.emplace_back("-RenderDevice.VsyncEnable");
        args.emplace_back("0");
    } else if (cfg.vsync == 1) {
        args.emplace_back("-RenderDevice.VsyncEnable");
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

void FireEngineReadyInternal() {
    std::call_once(g_engineReadyOnce, []() {
        g_engineReadyFired.store(true, std::memory_order_release);
        RestoreEarlyIatHooks();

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

void __cdecl Hooked_SetAppType(int appType) {
    const FnSetAppType orig = g_origSetAppType;
    if (orig) {
        orig(appType);
    }
    if (mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal();
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal();
    }
    const FnGetMainArgs orig = g_origGetMainArgs;
    return orig ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

DWORD WINAPI DeferredUnpackWatchdogThread(LPVOID) {
    // Runs only after OS releases the Loader Lock. Handles late ASI injection scenarios
    // where __tmainCRTStartup already executed before our module loaded.
    for (int attempt = 0; attempt < 6000; ++attempt) {
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
            return 0;
        }
        Sleep(10);
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
            return 0;
        }
        if (attempt >= 2 && mem::IsExecutableUnpacked()) {
            log::Debug("Deferred watchdog detected unpacked executable; triggering subsystem init.");
            FireEngineReadyInternal();
            return 0;
        }
    }
    log::Warn("Deferred unpack watchdog timed out waiting for NFS14.exe .text unpack.");
    return 0;
}

} // namespace

void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)()) {
    g_onEngineReadyCallback = onEngineReadyCallback;

    HMODULE hMsvcr = GetModuleHandleW(L"MSVCR110.dll");
    if (hMsvcr) {
        if (mem::IsMemoryReadable(kIatMsvcrSetAppType, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrSetAppType);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrSetAppType, reinterpret_cast<void*>(&Hooked_SetAppType), &orig)) {
                    g_origSetAppType = reinterpret_cast<FnSetAppType>(orig);
                    g_hookedSetAppType = true;
                    log::Debug("Armed early CRT __set_app_type IAT bootstrap hook.");
                }
            }
        }

        if (mem::IsMemoryReadable(kIatMsvcrGetMainArgs, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrGetMainArgs);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(&Hooked_GetMainArgs), &orig)) {
                    g_origGetMainArgs = reinterpret_cast<FnGetMainArgs>(orig);
                    g_hookedGetMainArgs = true;
                    log::Debug("Armed early CRT __getmainargs IAT bootstrap hook.");
                }
            }
        }
    }

    // Spawn lightweight fallback watchdog for late-injected ASI loaders (does not execute until Loader Lock releases).
    HANDLE hThread = CreateThread(nullptr, 0, &DeferredUnpackWatchdogThread, nullptr, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    }
}

void TriggerEngineReadyIfUnpacked() {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal();
    }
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
