// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::events {

struct WorldRenderSyncEvent {
    bool wantUnleashedShadows = false;
    bool shadowTargetsChanged = false;
    bool envmapTargetsChanged = false;
    bool needResample         = false;
};

struct WndProcResult {
    bool     handled = false;
    intptr_t lresult = 0;
};

using VoidCallback           = void (*)();
using WorldRenderSyncCallback = void (*)(const WorldRenderSyncEvent& evt);
using PostProcessAoCallback  = void (*)(bool vbaoActive);
using WndProcObserver        = WndProcResult (*)(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam);

// Append-only, fixed-capacity, trivially destructible callback registries.
// Safe to register during single-threaded bootstrap and dispatch concurrently.

void RegisterOnPresentFrame(VoidCallback fn) noexcept;
void DispatchPresentFrame() noexcept;

void RegisterOnPeriodicTick(VoidCallback fn) noexcept;
void DispatchPeriodicTick() noexcept;

void RegisterOnWorldRenderSettingsSync(WorldRenderSyncCallback fn) noexcept;
void DispatchWorldRenderSettingsSync(const WorldRenderSyncEvent& evt) noexcept;

void RegisterOnPostProcessAoSync(PostProcessAoCallback fn) noexcept;
void DispatchPostProcessAoSync(bool vbaoActive) noexcept;

void RegisterWndProcObserver(WndProcObserver fn) noexcept;
WndProcResult DispatchWndProcObservers(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept;

// Runs registered clean-exit hooks at most once (triggered on game window teardown).
void RegisterOnCleanExit(VoidCallback fn) noexcept;
void DispatchCleanExit() noexcept;

} // namespace ru::events
