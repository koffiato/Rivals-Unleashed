// SPDX-License-Identifier: MIT
#pragma once

#include "profiler/ProfilerCommon.h"

#include <cstddef>
#include <cstdint>

namespace ru::profiler {

void RegisterHookProfilerCallbacks() noexcept;

void* WrapMidHook(uintptr_t target, void* origDetour, const char* label) noexcept;
void RecordInstalledHook(uint8_t kind, uintptr_t target, const char* label) noexcept;

size_t GetRegisteredHookCount() noexcept;
size_t GetMidHookSlotCount() noexcept;
size_t CopyInstalledHooks(InstalledHookRecord* out, size_t maxCount) noexcept;

// Resets per-frame counters and returns the top mid-hooks sorted by frame time.
void ConsumeFrameMidHookSummary(
    MidHookStatSnapshot* outTop,
    size_t maxCount,
    size_t& outTopCount,
    uint64_t& outTotalCalls,
    double& outTotalMs,
    size_t& outActiveHooks) noexcept;

} // namespace ru::profiler
