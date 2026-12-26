// SPDX-License-Identifier: MIT
#pragma once

#include "profiler/ProfilerCommon.h"

#include <cstdint>

namespace ru::profiler {

struct MvGpuTimings {
    double mvCameraMs     = 0.0;
    double mvDynamicMs    = 0.0;
    double reactiveMaskMs = 0.0;
    double motionBlurMs   = 0.0;
    bool   valid          = false;
};

struct TemporalGpuTimings {
    double fsr1EasuMs = 0.0;
    double fsr3Ms     = 0.0;
    double fsr4Ms     = 0.0;
    bool   valid      = false;
};

struct EnvmapGpuTimings {
    double envCopyMs   = 0.0;
    double envReprojMs = 0.0;
    bool   valid       = false;
};

struct GpuPassTimings {
    double passMs[GpuPass_Count]{};
    bool   valid = false;
};

void InstallGpuPassProbes() noexcept;
void OnGpuFrameBegin(void* swapChain) noexcept;
void OnGpuFrameEnd(void* swapChain) noexcept;
void OnMvGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;
void OnTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;
void OnEnvmapGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;
MvGpuTimings GetMvGpuTimings() noexcept;
TemporalGpuTimings GetTemporalGpuTimings() noexcept;
EnvmapGpuTimings GetEnvmapGpuTimings() noexcept;
GpuPassTimings GetGpuPassTimings() noexcept;
void ShutdownGpuProfiler() noexcept;

} // namespace ru::profiler
