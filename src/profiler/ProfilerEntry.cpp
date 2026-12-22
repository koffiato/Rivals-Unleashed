// SPDX-License-Identifier: MIT
#include "profiler/EngineProbes.h"
#include "profiler/GpuProfiler.h"
#include "profiler/HookProfiler.h"
#include "profiler/HudOverlay.h"
#include "profiler/ProfilerCore.h"
#include "profiler/SymbolResolver.h"

#include "core/Callbacks.h"
#include "core/Logger.h"

#include <windows.h>

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <atomic>
#include <filesystem>

namespace ru::profiler {
namespace {

std::filesystem::path g_moduleDir{};
std::atomic<bool>     g_cleanExited{false};

ru::events::WndProcResult ProfilerWndProcObserver(void*, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept {
    ru::events::WndProcResult out{};
    if (msg == WM_KEYDOWN && (lParam & (1LL << 30)) == 0) {
        if (wParam == VK_F8) {
            ToggleOverlayEnabled();
            out.handled = true;
            return out;
        }
        if (wParam == VK_F9) {
            RequestCsvDump();
            out.handled = true;
            return out;
        }
    }
    return out;
}

void OnPresentSwapChain(void* swapChain, bool beforePresent) noexcept {
    if (g_cleanExited.load(std::memory_order_acquire)) {
        return;
    }
    if (beforePresent) {
        OnGpuFrameEnd(swapChain);
        RenderHudOverlay(swapChain);
        BeginPresentFrame(swapChain);
    } else {
        EndPresentFrame(swapChain);
        OnGpuFrameBegin(swapChain);
    }
}

void OnSubsystemPreInit() noexcept {
    tracy::StartupProfiler();
    RegisterHookProfilerCallbacks();
}

void OnSubsystemPostInit() noexcept {
    InitializeSymbols(g_moduleDir);
    InitProfilerCore(g_moduleDir / L"profiler_captures", false);
    InstallEngineProbes();
    InstallGpuPassProbes();
    ru::events::RegisterPresentSwapChainObserver(&OnPresentSwapChain);
    ru::events::RegisterWndProcObserver(&ProfilerWndProcObserver);
    ru::log::Info("Profiler: embedded Tracy profiler initialized (F8 overlay, F9 CSV dump).");
    ru::log::Flush();
}

void OnCleanExit() noexcept {
    if (g_cleanExited.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ShutdownHudOverlay();
    ShutdownGpuProfiler();
    ShutdownProfilerCore();
}

} // namespace

void RegisterEmbeddedProfiler(const std::filesystem::path& exeDir) {
    g_moduleDir = exeDir;
    ru::events::RegisterSubsystemPreInit(&OnSubsystemPreInit);
    ru::events::RegisterSubsystemPostInit(&OnSubsystemPostInit);
    ru::events::RegisterOnCleanExit(&OnCleanExit);
}

} // namespace ru::profiler
