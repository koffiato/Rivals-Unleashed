// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::profiler {

void InstallEngineProbes() noexcept;
uint32_t GetRenderThreadId() noexcept;
uint32_t GetMainThreadId() noexcept;
uint32_t GetServerJobThreadId() noexcept;

} // namespace ru::profiler
