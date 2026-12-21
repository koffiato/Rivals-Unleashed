// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Arms a Loader-Lock-safe early bootstrap hook so onEngineReadyCallback() fires on the main
// thread outside the Windows Loader Lock once Core/Activation64.dll has unpacked NFS14.exe
// and before Frostbite's fb::ExecutionContext parses command-line settings.
void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)());

// Opportunistic trigger called from proxy entrypoints or deferred watchdog once unpacked.
void TriggerEngineReadyIfUnpacked();

} // namespace ru::frostbite
