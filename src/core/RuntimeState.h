// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::state {

// Read-only / producer-updated atomic runtime snapshots shared across layers
// without cross-directory feature dependencies.

bool IsPhotoModeActive() noexcept;
void SetPhotoModeActive(bool active) noexcept;

bool IsPhotoModeCaptureBusy() noexcept;
void SetPhotoModeCaptureBusy(bool busy) noexcept;

bool IsSimulationPaused() noexcept;
void SetSimulationPaused(bool paused) noexcept;

void NotifyPausedSceneDirty() noexcept;
uint64_t GetPausedSceneRevision() noexcept;

void NotifyGameplaySimTick() noexcept;
bool IsGameplaySimActive() noexcept;

void UpdateFrameDelta(float dtSeconds) noexcept;
float GetSmoothedFrameDelta() noexcept;

// Defaults to true until LoadingFix clears the initial boot burst window.
bool IsLoadingBurstWindowActive() noexcept;
void SetLoadingBurstWindowActive(bool active) noexcept;

bool IsMode0LoadingActive() noexcept;
void SetMode0LoadingActive(bool active) noexcept;

bool IsOpaqueLoadingOverlayActive() noexcept;
void SetOpaqueLoadingOverlayActive(bool active) noexcept;

bool IsUiContextStateReady() noexcept;
void SetUiContextStateReady(bool ready) noexcept;

bool IsInGarageOrHideout() noexcept;
void SetInGarageOrHideout(bool inGarage) noexcept;

bool IsDrivingMenuOpen() noexcept;
void SetDrivingMenuOpen(bool open) noexcept;

bool IsScreenFadeActiveCached() noexcept;
void SetScreenFadeActiveCached(bool active) noexcept;

bool IsWeatherStateValid() noexcept;
void SetWeatherStateValid(bool valid) noexcept;

bool IsWeatherWet() noexcept;
void SetWeatherWet(bool wet) noexcept;

uint64_t GetMainFrameSequence() noexcept;
uint64_t IncrementMainFrameSequence() noexcept;

bool IsAntiLag2Available() noexcept;
void SetAntiLag2Available(bool available) noexcept;

bool IsNvidiaReflexAvailable() noexcept;
void SetNvidiaReflexAvailable(bool available) noexcept;

bool IsFsr3Supported() noexcept;
void SetFsr3Supported(bool supported) noexcept;

bool IsFsr4Supported() noexcept;
void SetFsr4Supported(bool supported) noexcept;

uint32_t GetDxAsyncInFlightCount() noexcept;
void IncrementDxAsyncInFlightCount() noexcept;
void DecrementDxAsyncInFlightCount() noexcept;

void NotifyKeyboardActivity() noexcept;
void NotifyGamepadActivity() noexcept;
bool IsKeyboardActiveInputDevice() noexcept;

void SetGameWindowHwnd(void* hwnd) noexcept;
void* GetGameWindowHwnd() noexcept;
bool IsGameWindowForeground() noexcept;

} // namespace ru::state
