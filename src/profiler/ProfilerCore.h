// SPDX-License-Identifier: MIT
#pragma once

#include "profiler/ProfilerCommon.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace ru::profiler {

struct HitchRecord {
    uint64_t    frameIndex = 0;
    double      frameMs    = 0.0;
    double      medianMs   = 0.0;
    const char* topSubsys  = "";
    double      topSubMs   = 0.0;
    char        topHook[64]{};
    double      topHookMs  = 0.0;
};

struct HudSnapshot {
    bool     overlayEnabled   = true;
    bool     tracyConnected   = false;
    double   instantFps       = 0.0;
    double   avgFps           = 0.0;
    double   low1Fps          = 0.0;
    double   low01Fps         = 0.0;
    double   frameMs          = 0.0;
    double   mainMs           = 0.0;
    double   renderJobMs      = 0.0;
    double   gpuMs            = 0.0;
    double   havokMs          = 0.0;
    double   streamingMs      = 0.0;
    double   uiMs             = 0.0;
    double   ruMidHookMs      = 0.0;
    double   lockWaitMs       = 0.0;
    double   fsr1EasuMs       = 0.0;
    double   fsr3Ms           = 0.0;
    double   fsr4Ms           = 0.0;
    uint32_t hitchCount       = 0;
    double   sparklineMs[180]{};
    uint8_t  sparklineHitch[180]{};
    size_t   sparklineCount   = 0;
    char     toastText[160]{};
    bool     showToast        = false;
};

void InitProfilerCore(const std::filesystem::path& outputDir, bool isVanillaMode) noexcept;

void AddSubsystemTicks(SubsystemId id, int64_t ticks) noexcept;
void SetHavokCounts(uint32_t wakeupQueue, uint32_t primaryIslands, uint32_t effectIslands, uint32_t toiQueue) noexcept;
void AddAllocStat(uint64_t bytes) noexcept;
void AddLockWaitTicks(int64_t ticks) noexcept;
void SetMemoryStats(double vramUsedMb, double vramBudgetMb, double workingSetMb) noexcept;
void SetLastGpuFrame(
    double        gpuMs,
    bool          valid,
    double        mvCamMs     = 0.0,
    double        mvDynMs     = 0.0,
    double        mvReactMs   = 0.0,
    double        mvBlurMs    = 0.0,
    double        fsr1EasuMs  = 0.0,
    double        fsr3Ms      = 0.0,
    double        fsr4Ms      = 0.0,
    double        envCopyMs   = 0.0,
    double        envReprojMs = 0.0,
    const double* gpuPassMs   = nullptr) noexcept;

using UpscalerHudTelemetryProviderFn = bool(*)(UpscalerHudTelemetry& out) noexcept;
void SetUpscalerHudTelemetryProvider(UpscalerHudTelemetryProviderFn fn) noexcept;
bool GetUpscalerHudTelemetry(UpscalerHudTelemetry& out) noexcept;

// Called once per Present on the render thread.
void BeginPresentFrame(void* swapChain) noexcept;
void EndPresentFrame(void* swapChain) noexcept;

bool IsOverlayEnabled() noexcept;
void ToggleOverlayEnabled() noexcept;
void RequestCsvDump() noexcept;
void GetHudSnapshot(HudSnapshot& out) noexcept;

} // namespace ru::profiler
