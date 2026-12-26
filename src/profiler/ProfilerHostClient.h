// SPDX-License-Identifier: MIT
#pragma once

#include "core/ProfilerBridge.h"
#include "core/RuntimeState.h"

#include <atomic>

namespace ru::profiler {

namespace detail {
inline std::atomic<const ru::RuProfilerHostApi*> g_hostApi{nullptr};
} // namespace detail

inline void SetActiveProfilerHostApi(const ru::RuProfilerHostApi* api) noexcept {
    detail::g_hostApi.store(api, std::memory_order_release);
}

inline const ru::RuProfilerHostApi* GetActiveProfilerHostApi() noexcept {
    return detail::g_hostApi.load(std::memory_order_acquire);
}

inline bool HostIsPhotoModeActive() noexcept {
    if (const auto* api = GetActiveProfilerHostApi(); api != nullptr && api->isPhotoModeActive != nullptr) {
        return api->isPhotoModeActive();
    }
    return ru::state::IsPhotoModeActive();
}

inline bool HostIsInGarageOrHideout() noexcept {
    if (const auto* api = GetActiveProfilerHostApi(); api != nullptr && api->isInGarageOrHideout != nullptr) {
        return api->isInGarageOrHideout();
    }
    return ru::state::IsInGarageOrHideout();
}

inline bool HostIsSimulationPaused() noexcept {
    if (const auto* api = GetActiveProfilerHostApi(); api != nullptr && api->isSimulationPaused != nullptr) {
        return api->isSimulationPaused();
    }
    return ru::state::IsSimulationPaused();
}

inline bool HostIsGameWindowForeground() noexcept {
    if (const auto* api = GetActiveProfilerHostApi(); api != nullptr && api->isGameWindowForeground != nullptr) {
        return api->isGameWindowForeground();
    }
    return ru::state::IsGameWindowForeground();
}

} // namespace ru::profiler
