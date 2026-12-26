// SPDX-License-Identifier: MIT
#include "core/RuntimeState.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace ru::state {
namespace {

std::atomic<bool>     g_photoModeActive{false};
std::atomic<bool>     g_photoModeCaptureBusy{false};
std::atomic<bool>     g_simulationPaused{false};
std::atomic<uint64_t> g_pausedSceneRevision{1ULL};
std::atomic<int64_t>  g_qpcFreq{0};
std::atomic<int64_t>  g_lastGameplaySimQpc{0};
std::atomic<float>    g_smoothedFrameDelta{1.0f / 30.0f};
std::atomic<bool>     g_loadingBurstWindowActive{true};
std::atomic<bool>     g_mode0LoadingActive{false};
std::atomic<bool>     g_opaqueLoadingOverlayActive{false};
std::atomic<bool>     g_uiContextStateReady{false};
std::atomic<bool>     g_inGarageOrHideout{false};
std::atomic<bool>     g_drivingMenuOpen{false};
std::atomic<bool>     g_screenFadeActiveCached{false};
std::atomic<bool>     g_weatherStateValid{false};
std::atomic<bool>     g_weatherWet{false};
std::atomic<uint64_t> g_mainFrameSequence{0ULL};
std::atomic<bool>     g_antiLag2Available{false};
std::atomic<bool>     g_nvidiaReflexAvailable{false};
std::atomic<bool>     g_fsr3Supported{false};
std::atomic<bool>     g_fsr4Supported{false};
std::atomic<uint32_t> g_dxAsyncInFlightCount{0u};
std::atomic<bool>     g_keyboardActiveInputDevice{false};
std::atomic<uintptr_t> g_gameWindowHwnd{0};

int64_t GetQpcFrequencyCached() noexcept {
    int64_t freq = g_qpcFreq.load(std::memory_order_acquire);
    if (freq > 0) {
        return freq;
    }
    LARGE_INTEGER li{};
    if (QueryPerformanceFrequency(&li) && li.QuadPart > 0) {
        freq = li.QuadPart;
        g_qpcFreq.store(freq, std::memory_order_release);
    }
    return freq;
}

} // namespace

bool IsPhotoModeActive() noexcept {
    return g_photoModeActive.load(std::memory_order_acquire);
}

void SetPhotoModeActive(bool active) noexcept {
    g_photoModeActive.store(active, std::memory_order_release);
}

bool IsPhotoModeCaptureBusy() noexcept {
    return g_photoModeCaptureBusy.load(std::memory_order_acquire);
}

void SetPhotoModeCaptureBusy(bool busy) noexcept {
    g_photoModeCaptureBusy.store(busy, std::memory_order_release);
}

bool IsSimulationPaused() noexcept {
    return g_simulationPaused.load(std::memory_order_acquire);
}

void SetSimulationPaused(bool paused) noexcept {
    g_simulationPaused.store(paused, std::memory_order_release);
}

void NotifyPausedSceneDirty() noexcept {
    g_pausedSceneRevision.fetch_add(1ULL, std::memory_order_acq_rel);
}

uint64_t GetPausedSceneRevision() noexcept {
    return g_pausedSceneRevision.load(std::memory_order_acquire);
}

void NotifyGameplaySimTick() noexcept {
    (void)GetQpcFrequencyCached();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    g_lastGameplaySimQpc.store(now.QuadPart, std::memory_order_relaxed);
}

bool IsGameplaySimActive() noexcept {
    const int64_t qpcFreq = GetQpcFrequencyCached();
    if (qpcFreq <= 0) {
        return false;
    }
    const int64_t lastSim = g_lastGameplaySimQpc.load(std::memory_order_relaxed);
    if (lastSim <= 0) {
        return false;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    // Active if a 30 Hz vehicle simulation tick ran within the last 0.20 seconds (6 physics ticks).
    return now.QuadPart >= lastSim && (now.QuadPart - lastSim) <= (qpcFreq / 5);
}

void UpdateFrameDelta(float dtSeconds) noexcept {
    if (!std::isfinite(dtSeconds) || dtSeconds <= 0.0001f || dtSeconds >= 0.25f) {
        return;
    }
    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    const float clamped = std::clamp(dtSeconds, kMinDt, kMaxDt);
    const float prev = g_smoothedFrameDelta.load(std::memory_order_relaxed);
    const float smoothed = std::clamp(prev + 0.15f * (clamped - prev), kMinDt, kMaxDt);
    g_smoothedFrameDelta.store(smoothed, std::memory_order_relaxed);
}

float GetSmoothedFrameDelta() noexcept {
    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    return std::clamp(g_smoothedFrameDelta.load(std::memory_order_relaxed), kMinDt, kMaxDt);
}

bool IsLoadingBurstWindowActive() noexcept {
    return g_loadingBurstWindowActive.load(std::memory_order_acquire);
}

void SetLoadingBurstWindowActive(bool active) noexcept {
    g_loadingBurstWindowActive.store(active, std::memory_order_release);
}

bool IsMode0LoadingActive() noexcept {
    return g_mode0LoadingActive.load(std::memory_order_acquire);
}

void SetMode0LoadingActive(bool active) noexcept {
    g_mode0LoadingActive.store(active, std::memory_order_release);
}

bool IsOpaqueLoadingOverlayActive() noexcept {
    return g_opaqueLoadingOverlayActive.load(std::memory_order_acquire);
}

void SetOpaqueLoadingOverlayActive(bool active) noexcept {
    g_opaqueLoadingOverlayActive.store(active, std::memory_order_release);
}

bool IsUiContextStateReady() noexcept {
    return g_uiContextStateReady.load(std::memory_order_acquire);
}

void SetUiContextStateReady(bool ready) noexcept {
    g_uiContextStateReady.store(ready, std::memory_order_release);
}

bool IsInGarageOrHideout() noexcept {
    return g_inGarageOrHideout.load(std::memory_order_acquire);
}

void SetInGarageOrHideout(bool inGarage) noexcept {
    g_inGarageOrHideout.store(inGarage, std::memory_order_release);
}

bool IsDrivingMenuOpen() noexcept {
    return g_drivingMenuOpen.load(std::memory_order_acquire);
}

void SetDrivingMenuOpen(bool open) noexcept {
    g_drivingMenuOpen.store(open, std::memory_order_release);
}

bool IsScreenFadeActiveCached() noexcept {
    return g_screenFadeActiveCached.load(std::memory_order_acquire);
}

void SetScreenFadeActiveCached(bool active) noexcept {
    g_screenFadeActiveCached.store(active, std::memory_order_release);
}

bool IsWeatherStateValid() noexcept {
    return g_weatherStateValid.load(std::memory_order_acquire);
}

void SetWeatherStateValid(bool valid) noexcept {
    g_weatherStateValid.store(valid, std::memory_order_release);
}

bool IsWeatherWet() noexcept {
    return g_weatherWet.load(std::memory_order_acquire);
}

void SetWeatherWet(bool wet) noexcept {
    g_weatherWet.store(wet, std::memory_order_release);
}

uint64_t GetMainFrameSequence() noexcept {
    return g_mainFrameSequence.load(std::memory_order_acquire);
}

uint64_t IncrementMainFrameSequence() noexcept {
    return g_mainFrameSequence.fetch_add(1ULL, std::memory_order_release) + 1ULL;
}

bool IsAntiLag2Available() noexcept {
    return g_antiLag2Available.load(std::memory_order_acquire);
}

void SetAntiLag2Available(bool available) noexcept {
    g_antiLag2Available.store(available, std::memory_order_release);
}

bool IsNvidiaReflexAvailable() noexcept {
    return g_nvidiaReflexAvailable.load(std::memory_order_acquire);
}

void SetNvidiaReflexAvailable(bool available) noexcept {
    g_nvidiaReflexAvailable.store(available, std::memory_order_release);
}

bool IsFsr3Supported() noexcept {
    return g_fsr3Supported.load(std::memory_order_acquire);
}

void SetFsr3Supported(bool supported) noexcept {
    g_fsr3Supported.store(supported, std::memory_order_release);
}

bool IsFsr4Supported() noexcept {
    return g_fsr4Supported.load(std::memory_order_acquire);
}

void SetFsr4Supported(bool supported) noexcept {
    g_fsr4Supported.store(supported, std::memory_order_release);
}

uint32_t GetDxAsyncInFlightCount() noexcept {
    return g_dxAsyncInFlightCount.load(std::memory_order_relaxed);
}

void IncrementDxAsyncInFlightCount() noexcept {
    g_dxAsyncInFlightCount.fetch_add(1u, std::memory_order_relaxed);
}

void DecrementDxAsyncInFlightCount() noexcept {
    uint32_t cur = g_dxAsyncInFlightCount.load(std::memory_order_relaxed);
    while (cur > 0u) {
        if (g_dxAsyncInFlightCount.compare_exchange_weak(
                cur, cur - 1u, std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }
}

void NotifyKeyboardActivity() noexcept {
    g_keyboardActiveInputDevice.store(true, std::memory_order_release);
}

void NotifyGamepadActivity() noexcept {
    g_keyboardActiveInputDevice.store(false, std::memory_order_release);
}

bool IsKeyboardActiveInputDevice() noexcept {
    return g_keyboardActiveInputDevice.load(std::memory_order_acquire);
}

void SetGameWindowHwnd(void* hwnd) noexcept {
    g_gameWindowHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_release);
}

void* GetGameWindowHwnd() noexcept {
    return reinterpret_cast<void*>(g_gameWindowHwnd.load(std::memory_order_acquire));
}

bool IsGameWindowForeground() noexcept {
    const auto hwnd = reinterpret_cast<HWND>(g_gameWindowHwnd.load(std::memory_order_acquire));
    if (hwnd && IsWindow(hwnd)) {
        if (IsIconic(hwnd)) {
            return false;
        }
        const HWND fg = GetForegroundWindow();
        if (!fg) {
            return false;
        }
        if (fg == hwnd) {
            return true;
        }
        DWORD fgPid = 0u;
        GetWindowThreadProcessId(fg, &fgPid);
        return (fgPid == GetCurrentProcessId());
    }
    const HWND fg = GetForegroundWindow();
    if (!fg || IsIconic(fg)) {
        return false;
    }
    DWORD fgPid = 0u;
    GetWindowThreadProcessId(fg, &fgPid);
    return (fgPid == GetCurrentProcessId());
}

} // namespace ru::state
