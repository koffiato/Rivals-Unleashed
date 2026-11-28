// SPDX-License-Identifier: MIT
#pragma once

namespace ru::engine {

// Arms a Loader-Lock-safe early bootstrap hook so onEngineReadyCallback() fires on the main
// thread outside the Windows Loader Lock once Core/Activation64.dll has unpacked NFS14.exe
// and before Frostbite's fb::ExecutionContext parses command-line settings.
void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)());

// Opportunistic trigger called from proxy entrypoints or deferred watchdog once unpacked.
void TriggerEngineReadyIfUnpacked();

// Updates and retrieves the exponentially smoothed render frame delta (clamped to [1/240s, 1/30s]).
void UpdateFrameDelta(float dtSeconds);
float GetSmoothedFrameDelta();

} // namespace ru::engine
