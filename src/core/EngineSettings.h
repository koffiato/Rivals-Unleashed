// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::engine {

// Arms a Loader-Lock-safe early bootstrap hook so onEngineReadyCallback() fires on the main
// thread outside the Windows Loader Lock once Core/Activation64.dll has unpacked NFS14.exe
// and before Frostbite's fb::ExecutionContext parses command-line settings.
void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)());

// Opportunistic trigger called from proxy entrypoints or deferred watchdog once unpacked.
void TriggerEngineReadyIfUnpacked();

// Installs direct in-memory fb::SettingsManager container synchronization, high-FPS
// VisualTerrain / TerrainTextureTree streaming & VT atlas retirement fixes, and the optional
// dead-server startup popup bypass hook once NFS14.exe has unpacked.
void InstallSettingsManagerSync();

// Fast QPC-throttled settings re-verification safe to invoke once per Present frame.
void RefreshEngineSettings(void* hwnd = nullptr);

// Unthrottled settings re-verification invoked when intercepting profile fullscreen transitions.
void ForceRefreshEngineSettings(void* hwnd = nullptr);

// Queries the active/primary display refresh rate in Hz (exact float/double precision).
double GetPrimaryDisplayRefreshHz();

// Immediately synchronizes all managed Frostbite settings containers and resets Present throttle.
void RequestImmediateSettingsSync();

// Sets or clears a temporary ResolutionScale override (e.g. for Photo Mode shutter capture up to 2.00f).
// Values <= 0.0f clear the override and restore user config + WorldRenderSettings resample state.
void SetTemporaryResolutionScaleOverride(float scale) noexcept;
float GetTemporaryResolutionScaleOverride() noexcept;

// Marks that a 30 Hz gameplay vehicle simulation tick occurred, distinguishing live gameplay from loading screens.
void NotifyGameplaySimTick() noexcept;
bool IsGameplaySimActive() noexcept;

// Tracks whether native Single-Player simulation pause is currently engaged.
bool IsSimulationPaused() noexcept;
void SetSimulationPaused(bool paused) noexcept;

// Updates and retrieves the exponentially smoothed render frame delta (clamped to [1/240s, 1/30s]).
void UpdateFrameDelta(float dtSeconds);
float GetSmoothedFrameDelta();

// Shared VisualTerrain slot-reuse wait-frame count and locked settings clamp helper
// used by TerrainVtFix's VisualTerrain::applySettings hook.
uint32_t GetTerrainVtSlotWaitFrames() noexcept;
void ClampVisualTerrainSettings(uint8_t* bytes, uint32_t waitFrames, const char* sourceTag);

// Releases cached D3D11 resources and drains active EngineSettings hooks on clean DLL detach.
void ShutdownEngineSettings(bool inDllMain = false);

} // namespace ru::engine
