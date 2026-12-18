// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::frostbite {

// Unlocks CoreSettings.MaxProcessorCount up to 16, raises JobThreadPriority from
// BELOW_NORMAL (-1) to NORMAL (0) (+1 for Render Job1 and Server Job5), and avoids
// SMT-clustering ideal-processor hints on 8+ thread CPUs.
void InstallJobSystemOpt() noexcept;

// Cleanly disables hooks, restores static CoreSettings bytes, and drains active calls.
void ShutdownJobSystemOpt() noexcept;

// Returns the expected/observed EA::Jobs worker thread count (for sizing Havok workers).
uint32_t GetConfiguredJobWorkerCount() noexcept;

} // namespace ru::frostbite
