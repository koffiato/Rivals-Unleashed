// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::profiler {

struct MvGpuTimings {
    double mvCameraMs     = 0.0;
    double mvDynamicMs    = 0.0;
    double reactiveMaskMs = 0.0;
    bool   valid          = false;
};

void InstallGpuPassProbes() noexcept;
void OnGpuFrameBegin(void* swapChain) noexcept;
void OnGpuFrameEnd(void* swapChain) noexcept;
void OnMvGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;
MvGpuTimings GetMvGpuTimings() noexcept;
void ShutdownGpuProfiler() noexcept;

} // namespace ru::profiler
