// SPDX-License-Identifier: MIT
#include "profiler/BufferViewer.h"
#include "profiler/EngineProbes.h"
#include "profiler/GpuProfiler.h"
#include "profiler/HookProfiler.h"
#include "profiler/HudOverlay.h"
#include "profiler/ProfilerCore.h"

#include "core/Callbacks.h"
#include "core/Logger.h"
#include "display/JitterController.h"
#include "display/MotionVectors.h"

#include <windows.h>

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdio>
#include <filesystem>

namespace ru::profiler {
namespace {

std::filesystem::path g_moduleDir{};
std::atomic<bool>     g_cleanExited{false};
std::atomic<bool>     g_haltonTestActive{false};
std::atomic<bool>     g_refreshJitterToast{false};

const char* JitterModeDisplayName(ru::display::JitterMode mode) noexcept {
    switch (mode) {
        case ru::display::JitterMode::Off:           return "Off";
        case ru::display::JitterMode::SmaaT2x2Point: return "SMAA T2x";
        case ru::display::JitterMode::Halton23:      return "Halton(2,3)";
        default:                                     return "Unknown";
    }
}

void PublishJitterToast(bool haltonOn) noexcept {
    const auto jvs = ru::display::GetJitterViewState(0u);
    char msg[160]{};
    if (haltonOn) {
        const uint32_t phase  = (jvs.mode == ru::display::JitterMode::Halton23) ? jvs.phaseIndex : 1u;
        const uint32_t period = (jvs.mode == ru::display::JitterMode::Halton23) ? jvs.period : 8u;
        std::snprintf(msg, sizeof(msg), "Jitter: Halton(2,3) ON (phase %u/%u)", phase, period);
    } else {
        std::snprintf(msg, sizeof(msg), "Jitter: Auto (%s, phase %u/%u)",
                      JitterModeDisplayName(jvs.mode), jvs.phaseIndex, jvs.period);
    }
    ShowHudToast(msg, 2.5);
}

ru::events::WndProcResult ProfilerWndProcObserver(void*, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept {
    ru::events::WndProcResult out{};
    if (msg == WM_KEYDOWN && (lParam & (1LL << 30)) == 0) {
        if (wParam == VK_F7) {
            const bool ctrlDown  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (ctrlDown) {
                const bool enable = !g_haltonTestActive.load(std::memory_order_acquire);
                g_haltonTestActive.store(enable, std::memory_order_release);
                if (enable) {
                    ru::display::SetJitterModeOverride(ru::display::JitterMode::Halton23);
                    ru::display::SetMvConsumerActive(ru::display::MvConsumer::HaltonTest, true);
                } else {
                    ru::display::ClearJitterModeOverride();
                    ru::display::SetMvConsumerActive(ru::display::MvConsumer::HaltonTest, false);
                }
                PublishJitterToast(enable);
                g_refreshJitterToast.store(true, std::memory_order_release);
            } else {
                StepBufferViewMode(shiftDown ? -1 : 1);
            }
            out.handled = true;
            return out;
        }
        if (wParam == VK_F8) {
            ToggleOverlayEnabled();
            out.handled = true;
            return out;
        }
        if (wParam == VK_F9) {
            RequestCsvDump();
            const MvGpuTimings mv = GetMvGpuTimings();
            if (mv.valid) {
                ru::log::Info(
                    "Profiler: MV GPU pass timings (ms): MV_Camera=%.4f, MV_Dynamic=%.4f, ReactiveMask=%.4f.",
                    mv.mvCameraMs, mv.mvDynamicMs, mv.reactiveMaskMs);
            }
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
        if (g_refreshJitterToast.exchange(false, std::memory_order_acq_rel)) {
            PublishJitterToast(g_haltonTestActive.load(std::memory_order_acquire));
        }
        OnGpuFrameEnd(swapChain);
        RenderBufferViewer(swapChain);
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
    InitProfilerCore(g_moduleDir / L"profiler_captures", false);
    InstallEngineProbes();
    InstallGpuPassProbes();
    ru::display::SetMvGpuPassHook(&OnMvGpuPass);
    ru::events::RegisterPresentSwapChainObserver(&OnPresentSwapChain);
    ru::events::RegisterWndProcObserver(&ProfilerWndProcObserver);
    ru::log::Info("Profiler: embedded Tracy profiler initialized (F7 buffer viewer, Ctrl+F7 Halton jitter, F8 overlay, F9 CSV dump).");
    ru::log::Flush();
}

void OnCleanExit() noexcept {
    if (g_cleanExited.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::display::SetMvGpuPassHook(nullptr);
    if (g_haltonTestActive.exchange(false, std::memory_order_acq_rel)) {
        ru::display::ClearJitterModeOverride();
        ru::display::SetMvConsumerActive(ru::display::MvConsumer::HaltonTest, false);
    }
    ShutdownBufferViewer();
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
