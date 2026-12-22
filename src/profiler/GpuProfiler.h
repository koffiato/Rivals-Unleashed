// SPDX-License-Identifier: MIT
#pragma once

namespace ru::profiler {

void InstallGpuPassProbes() noexcept;
void OnGpuFrameBegin(void* swapChain) noexcept;
void OnGpuFrameEnd(void* swapChain) noexcept;
void ShutdownGpuProfiler() noexcept;

} // namespace ru::profiler
