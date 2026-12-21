// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru {
struct Config;
}

namespace ru::frostbite {

// Installs direct in-memory fb::SettingsManager container synchronization and
// LuaOptionSetManager / SettingsManager / Console flush hooks.
void InstallSettingsManagerSync();

// Fast QPC-throttled settings re-verification safe to invoke once per Present frame.
void RefreshEngineSettings(void* hwnd = nullptr);

// Unthrottled settings re-verification invoked when intercepting profile fullscreen transitions.
void ForceRefreshEngineSettings(void* hwnd = nullptr);

// Queries the active/primary display refresh rate in Hz (exact float/double precision).
double GetPrimaryDisplayRefreshHz();

// Shared target FPS and VisualTerrain slot-wait helpers used by Bootstrap and TerrainVtFix.
float ResolveDesiredMaxVariableFps(const Config& cfg, void* hwnd = nullptr, bool forceDisplayRequery = false);
uint32_t ComputeTerrainWaitFrames(const Config& cfg, float desiredMaxVariableFps) noexcept;

// Resolves the active game HWND (candidate, cached target HWND, or engine global).
void* ResolveKnownGameHwnd(void* candidate = nullptr) noexcept;

// Immediately synchronizes all managed Frostbite settings containers and resets Present throttle.
void RequestImmediateSettingsSync();

// Sets or clears a temporary ResolutionScale override (e.g. for Photo Mode shutter capture up to 2.00f).
// Values <= 0.0f clear the override and restore user config + WorldRenderSettings resample state.
void SetTemporaryResolutionScaleOverride(float scale) noexcept;
float GetTemporaryResolutionScaleOverride() noexcept;

// Shared VisualTerrain slot-reuse wait-frame count and locked settings clamp helper
// used by TerrainVtFix's VisualTerrain::applySettings hook.
uint32_t GetTerrainVtSlotWaitFrames() noexcept;
void SetTerrainVtSlotWaitFrames(uint32_t waitFrames) noexcept;
void ClampVisualTerrainSettings(uint8_t* bytes, uint32_t waitFrames, const char* sourceTag);

} // namespace ru::frostbite
