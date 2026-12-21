// SPDX-License-Identifier: MIT
#include "core/Callbacks.h"

#include <atomic>
#include <cstddef>

namespace ru::events {
namespace {

template <typename Fn, size_t Capacity>
struct CallbackList {
    std::atomic<Fn>     slots[Capacity]{};
    std::atomic<size_t> count{0u};

    void Register(Fn fn) noexcept {
        if (fn == nullptr) {
            return;
        }
        const size_t current = count.load(std::memory_order_acquire);
        for (size_t i = 0u; i < current && i < Capacity; ++i) {
            if (slots[i].load(std::memory_order_acquire) == fn) {
                return;
            }
        }
        const size_t idx = count.fetch_add(1u, std::memory_order_acq_rel);
        if (idx < Capacity) {
            slots[idx].store(fn, std::memory_order_release);
        }
    }

    template <typename InvokeFn>
    void ForEach(InvokeFn&& invoke) const noexcept {
        size_t n = count.load(std::memory_order_acquire);
        if (n > Capacity) {
            n = Capacity;
        }
        for (size_t i = 0u; i < n; ++i) {
            Fn fn = slots[i].load(std::memory_order_acquire);
            if (fn != nullptr) {
                invoke(fn);
            }
        }
    }
};

constexpr size_t kMaxPresentCallbacks     = 16u;
constexpr size_t kMaxPeriodicCallbacks    = 16u;
constexpr size_t kMaxWorldRenderCallbacks = 16u;
constexpr size_t kMaxPostProcessCallbacks = 16u;
constexpr size_t kMaxWndProcObservers     = 8u;
constexpr size_t kMaxCleanExitCallbacks   = 16u;

CallbackList<VoidCallback, kMaxPresentCallbacks>               g_presentCallbacks{};
CallbackList<VoidCallback, kMaxPeriodicCallbacks>              g_periodicCallbacks{};
CallbackList<WorldRenderSyncCallback, kMaxWorldRenderCallbacks> g_worldRenderCallbacks{};
CallbackList<PostProcessAoCallback, kMaxPostProcessCallbacks>  g_postProcessCallbacks{};
CallbackList<WndProcObserver, kMaxWndProcObservers>            g_wndProcObservers{};
CallbackList<VoidCallback, kMaxCleanExitCallbacks>             g_cleanExitCallbacks{};
std::atomic<bool>                                              g_cleanExitDispatched{false};

} // namespace

void RegisterOnPresentFrame(VoidCallback fn) noexcept {
    g_presentCallbacks.Register(fn);
}

void DispatchPresentFrame() noexcept {
    g_presentCallbacks.ForEach([](VoidCallback fn) { fn(); });
}

void RegisterOnPeriodicTick(VoidCallback fn) noexcept {
    g_periodicCallbacks.Register(fn);
}

void DispatchPeriodicTick() noexcept {
    g_periodicCallbacks.ForEach([](VoidCallback fn) { fn(); });
}

void RegisterOnWorldRenderSettingsSync(WorldRenderSyncCallback fn) noexcept {
    g_worldRenderCallbacks.Register(fn);
}

void DispatchWorldRenderSettingsSync(const WorldRenderSyncEvent& evt) noexcept {
    g_worldRenderCallbacks.ForEach([&evt](WorldRenderSyncCallback fn) { fn(evt); });
}

void RegisterOnPostProcessAoSync(PostProcessAoCallback fn) noexcept {
    g_postProcessCallbacks.Register(fn);
}

void DispatchPostProcessAoSync(bool vbaoActive) noexcept {
    g_postProcessCallbacks.ForEach([vbaoActive](PostProcessAoCallback fn) { fn(vbaoActive); });
}

void RegisterWndProcObserver(WndProcObserver fn) noexcept {
    g_wndProcObservers.Register(fn);
}

WndProcResult DispatchWndProcObservers(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept {
    WndProcResult out{};
    size_t n = g_wndProcObservers.count.load(std::memory_order_acquire);
    if (n > kMaxWndProcObservers) {
        n = kMaxWndProcObservers;
    }
    for (size_t i = 0u; i < n; ++i) {
        WndProcObserver fn = g_wndProcObservers.slots[i].load(std::memory_order_acquire);
        if (fn != nullptr) {
            const WndProcResult r = fn(hwnd, msg, wParam, lParam);
            if (r.handled) {
                return r;
            }
        }
    }
    return out;
}

void RegisterOnCleanExit(VoidCallback fn) noexcept {
    g_cleanExitCallbacks.Register(fn);
}

void DispatchCleanExit() noexcept {
    if (g_cleanExitDispatched.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    g_cleanExitCallbacks.ForEach([](VoidCallback fn) { fn(); });
}

} // namespace ru::events
