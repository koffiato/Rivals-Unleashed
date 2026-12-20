// SPDX-License-Identifier: MIT
#pragma once

namespace ru::photomode {

// Tab 4 native Frostbite 3 World & Vehicle Staging controls.
struct PhotoModeWorldState {
    // Time of Day (ClientTimeOfDayEntity clean keyframe/VE controller + blendVE NaN guard)
    bool  overrideTod = false;
    float todHours    = 12.0f; // 0.0f..24.0f hours

    // Weather & Car Wetness (WeatherGlobalEntity + WeatherQueryEntityUpdater + EffectEntity Stage 3
    // + ClientFxComponent + VisualEnvironmentManager::updateStates Car Wetness ShaderParams)
    bool  overrideWeather = false;
    float rain            = 0.0f; // 0.0f..1.0f
    float snow            = 0.0f; // 0.0f..1.0f
    float carWetness      = 0.0f; // 0.0f..1.0f (live GPU Car Wetness ShaderParams + WeatherGlobalEntity, pause-safe)

    // Driver visibility toggle (ClientStaticModelEntity::m_hidden + SpatialEntity::setRenderable)
    bool showDriver = true;

    // Vehicle Lights & Sirens (ClientRaceLightComponent ProxyPropertyWriters + component events)
    int  headlightsMode  = 0; // 0 = Auto, 1 = On, 2 = Off
    int  brakeLightsMode = 0; // 0 = Auto, 1 = On, 2 = Off
    int  hazardsMode     = 0; // 0 = Auto, 1 = On, 2 = Off (Emergency 4-way flashers)
    int  sirensMode      = 0; // 0 = Auto, 1 = On, 2 = Off (Cop vehicles only)

    // Active Aero / Spoiler staging (ClientAnimationComponent 8 channels + DriverAndAero history sync)
    int aeroMode = 0; // 0 = Auto, 1 = Retracted, 2 = Deployed, 3 = Airbrake Full
};

// Human-readable labels for Tab 4 selectors.
const char* GetLightModeLabel(int mode) noexcept;
const char* GetAeroModeLabel(int mode) noexcept;

// Live active-aero capabilities probed from the local player vehicle's
// ClientAnimationComponent ProxyPropertyWriter<float> connections (zero LUT).
struct PlayerVehicleAeroCapabilities {
    bool hasActiveAero = false; // Any ClientAnimationComponent channel 0..7 has a live outgoing connection
    bool hasAirbrake   = false; // Any airbrake channel 2..7 has a live outgoing connection
};

// Optional read-only queries so Photo Mode UI can initialize sliders to the live scene state on enter.
bool TryReadCurrentTimeOfDayHours(float& outHours) noexcept;
bool TryReadCurrentWeather(float& outRain, float& outSnow, float& outCarWetness) noexcept;
bool IsPlayerVehicleCop() noexcept;
PlayerVehicleAeroCapabilities QueryPlayerVehicleAeroCapabilities() noexcept;

// Installs native world/vehicle staging hooks (ClientTimeOfDayEntity::update/blendVE,
// WeatherGlobalEntity::onPropertyChanged, ClientAnimatedDriverComponent::onPostPhysicsUpdateSync,
// ClientRaceLightComponent::onPostPhysicsUpdateSync, and ClientAnimationComponent::onPostPhysicsUpdateSync
// fallback when DriverAndAero is disabled). Live GPU Car Wetness ShaderParams updates
// run via OnVemUpdateStatesPostHook invoked from PhotoModeEffects' single hook on 0x1406F3F60.
void InstallPhotoModeWorld() noexcept;

// Post-hook callback invoked from PhotoModeEffects::Hook_Vem_UpdateStates (0x1406F3F60)
// right after vanilla VisualEnvironmentManager::updateStates populates vem + 0x1150.
void OnVemUpdateStatesPostHook(void* vem) noexcept;

// Advances the per-frame vehicle SH scaling deduplication epoch once per rendered Present frame.
void NotifyVehicleShRenderFrame() noexcept;

// Restores any active Photo Mode world/vehicle overrides and tears down hooks cleanly.
void ShutdownPhotoModeWorld() noexcept;

// Snapshots Time of Day, Weather, Lights/Sirens, and Active Aero state on Photo Mode enter.
void OnPhotoModeEnterWorld() noexcept;

// Restores all snapshotted world & vehicle state (always restoring driver visibility!) on Photo Mode exit.
void OnPhotoModeExitWorld() noexcept;

// Applies Tab 4 native world & vehicle staging controls (works while Main::m_isPaused == true).
void ApplyPhotoModeWorld(const PhotoModeWorldState& state) noexcept;

} // namespace ru::photomode
