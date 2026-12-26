// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru {
struct Config;
}

namespace ru::events {

struct WorldRenderSyncEvent {
    bool  wantUnleashedShadows = false;
    bool  shadowTargetsChanged = false;
    bool  envmapTargetsChanged = false;
    bool  needResample         = false;
    bool  jitterRatioChanged   = false;
    float jitterRatio          = 1.0f;
    bool  fidelityFxMipBias    = false;
};

struct WndProcResult {
    bool     handled = false;
    intptr_t lresult = 0;
};

using VoidCallback                = void (*)();
using ConfigChangedCallback       = void (*)(const ru::Config& cfg);
using WorldRenderSyncCallback     = void (*)(const WorldRenderSyncEvent& evt);
using PostProcessAoCallback       = void (*)(bool vbaoActive);
using PreTransparentStageCallback = void (*)(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput);
using WndProcObserver          = WndProcResult (*)(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam);
using PresentSwapChainCallback = void (*)(void* swapChain, bool beforePresent);
using MidHookWrapCallback      = void* (*)(uintptr_t target, void* origDetour, const char* label);
using HookRecordCallback       = void (*)(uint8_t kind, uintptr_t target, const char* label);
using ScopedRegionWrapCallback = void (*)(void (*fn)(void*), void* ctx);

// Append-only, fixed-capacity, trivially destructible callback registries.
// Safe to register during single-threaded bootstrap and dispatch concurrently.

void RegisterOnPresentFrame(VoidCallback fn) noexcept;
void DispatchPresentFrame() noexcept;

void RegisterPresentSwapChainObserver(PresentSwapChainCallback fn) noexcept;
void DispatchPresentSwapChain(void* swapChain, bool beforePresent) noexcept;

void SetMidHookWrapCallback(MidHookWrapCallback fn) noexcept;
void* WrapMidHookIfObserved(uintptr_t target, void* origDetour, const char* label) noexcept;

// Hook kinds: 0 = Inline, 1 = Mid, 2 = Vtable.
void SetHookRecordCallback(HookRecordCallback fn) noexcept;
void NotifyHookInstalled(uint8_t kind, uintptr_t target, const char* label) noexcept;

void SetAntiLagWaitWrapCallback(ScopedRegionWrapCallback fn) noexcept;
void InvokeAntiLagWait(void (*fn)(void*), void* ctx) noexcept;

void RegisterSubsystemPreInit(VoidCallback fn) noexcept;
void DispatchSubsystemPreInit() noexcept;

void RegisterSubsystemPostInit(VoidCallback fn) noexcept;
void DispatchSubsystemPostInit() noexcept;

void RegisterOnPeriodicTick(VoidCallback fn) noexcept;
void DispatchPeriodicTick() noexcept;

void RegisterOnWorldRenderSettingsSync(WorldRenderSyncCallback fn) noexcept;
void DispatchWorldRenderSettingsSync(const WorldRenderSyncEvent& evt) noexcept;

void RegisterOnPostProcessAoSync(PostProcessAoCallback fn) noexcept;
void DispatchPostProcessAoSync(bool vbaoActive) noexcept;

// Dispatched synchronously on the Config::Update caller thread after g_configLock is released.
// Listeners must be idempotent, non-recursive (never call Config::Update), and safe on UI/main threads.
void RegisterOnConfigChanged(ConfigChangedCallback fn) noexcept;
void DispatchConfigChanged(const ru::Config& cfg) noexcept;

void RegisterOnPreTransparentBeforeRadial(PreTransparentStageCallback fn) noexcept;
void DispatchPreTransparentBeforeRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept;

void RegisterOnPreTransparentAfterRadial(PreTransparentStageCallback fn) noexcept;
void DispatchPreTransparentAfterRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept;

void RegisterWndProcObserver(WndProcObserver fn) noexcept;
WndProcResult DispatchWndProcObservers(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept;

// Runs registered clean-exit hooks at most once (triggered on game window teardown).
void RegisterOnCleanExit(VoidCallback fn) noexcept;
void DispatchCleanExit() noexcept;

} // namespace ru::events
