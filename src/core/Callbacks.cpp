// SPDX-License-Identifier: MIT
#include "core/Callbacks.h"
#include "core/Logger.h"

#include <atomic>
#include <cstddef>

namespace ru::events {
namespace {

template <typename Fn, size_t Capacity>
struct CallbackList {
    const char*         name = "unnamed";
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
        } else {
            ru::log::Error(
                "Callbacks: %s registry capacity (%zu) exceeded; callback dropped.",
                name,
                Capacity);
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

constexpr size_t kMaxPresentCallbacks          = 16u;
constexpr size_t kMaxPresentSwapChainCallbacks = 8u;
constexpr size_t kMaxPeriodicCallbacks         = 16u;
constexpr size_t kMaxWorldRenderCallbacks      = 16u;
constexpr size_t kMaxPostProcessCallbacks      = 16u;
constexpr size_t kMaxConfigChangedCallbacks    = 24u;
constexpr size_t kMaxPreTransparentCallbacks   = 8u;
constexpr size_t kMaxWndProcObservers          = 8u;
constexpr size_t kMaxCleanExitCallbacks        = 32u;
constexpr size_t kMaxLifecycleCallbacks        = 8u;

CallbackList<VoidCallback, kMaxPresentCallbacks>                           g_presentCallbacks{"PresentFrame"};
CallbackList<PresentSwapChainCallback, kMaxPresentSwapChainCallbacks>      g_presentSwapChainCallbacks{"PresentSwapChain"};
CallbackList<VoidCallback, kMaxPeriodicCallbacks>                          g_periodicCallbacks{"PeriodicTick"};
CallbackList<WorldRenderSyncCallback, kMaxWorldRenderCallbacks>            g_worldRenderCallbacks{"WorldRenderSettingsSync"};
CallbackList<PostProcessAoCallback, kMaxPostProcessCallbacks>              g_postProcessCallbacks{"PostProcessAoSync"};
CallbackList<ConfigChangedCallback, kMaxConfigChangedCallbacks>            g_configChangedCallbacks{"ConfigChanged"};
CallbackList<PreTransparentStageCallback, kMaxPreTransparentCallbacks>     g_preTransparentBeforeRadialCallbacks{"PreTransparentBeforeRadial"};
CallbackList<PreTransparentStageCallback, kMaxPreTransparentCallbacks>     g_preTransparentAfterRadialCallbacks{"PreTransparentAfterRadial"};
CallbackList<WndProcObserver, kMaxWndProcObservers>                        g_wndProcObservers{"WndProcObservers"};
CallbackList<VoidCallback, kMaxCleanExitCallbacks>                         g_cleanExitCallbacks{"CleanExit"};
CallbackList<VoidCallback, kMaxLifecycleCallbacks>                         g_subsystemPreInitCallbacks{"SubsystemPreInit"};
CallbackList<VoidCallback, kMaxLifecycleCallbacks>                         g_subsystemPostInitCallbacks{"SubsystemPostInit"};
std::atomic<MidHookWrapCallback>                                           g_midHookWrapCallback{nullptr};
std::atomic<HookRecordCallback>                                            g_hookRecordCallback{nullptr};
std::atomic<ScopedRegionWrapCallback>                                      g_antiLagWaitWrapCallback{nullptr};
std::atomic<bool>                                                          g_cleanExitDispatched{false};

} // namespace

void RegisterOnPresentFrame(VoidCallback fn) noexcept {
    g_presentCallbacks.Register(fn);
}

void DispatchPresentFrame() noexcept {
    g_presentCallbacks.ForEach([](VoidCallback fn) { fn(); });
}

void RegisterPresentSwapChainObserver(PresentSwapChainCallback fn) noexcept {
    g_presentSwapChainCallbacks.Register(fn);
}

void DispatchPresentSwapChain(void* swapChain, bool beforePresent) noexcept {
    g_presentSwapChainCallbacks.ForEach([swapChain, beforePresent](PresentSwapChainCallback fn) {
        fn(swapChain, beforePresent);
    });
}

void SetMidHookWrapCallback(MidHookWrapCallback fn) noexcept {
    g_midHookWrapCallback.store(fn, std::memory_order_release);
}

void* WrapMidHookIfObserved(uintptr_t target, void* origDetour, const char* label) noexcept {
    const MidHookWrapCallback fn = g_midHookWrapCallback.load(std::memory_order_acquire);
    if (fn != nullptr) {
        void* wrapped = fn(target, origDetour, label);
        if (wrapped != nullptr) {
            return wrapped;
        }
    }
    return origDetour;
}

void SetHookRecordCallback(HookRecordCallback fn) noexcept {
    g_hookRecordCallback.store(fn, std::memory_order_release);
}

void NotifyHookInstalled(uint8_t kind, uintptr_t target, const char* label) noexcept {
    const HookRecordCallback fn = g_hookRecordCallback.load(std::memory_order_acquire);
    if (fn != nullptr) {
        fn(kind, target, label);
    }
}

void SetAntiLagWaitWrapCallback(ScopedRegionWrapCallback fn) noexcept {
    g_antiLagWaitWrapCallback.store(fn, std::memory_order_release);
}

void InvokeAntiLagWait(void (*fn)(void*), void* ctx) noexcept {
    if (fn == nullptr) {
        return;
    }
    const ScopedRegionWrapCallback wrap = g_antiLagWaitWrapCallback.load(std::memory_order_acquire);
    if (wrap != nullptr) {
        wrap(fn, ctx);
    } else {
        fn(ctx);
    }
}

void RegisterSubsystemPreInit(VoidCallback fn) noexcept {
    g_subsystemPreInitCallbacks.Register(fn);
}

void DispatchSubsystemPreInit() noexcept {
    g_subsystemPreInitCallbacks.ForEach([](VoidCallback fn) { fn(); });
}

void RegisterSubsystemPostInit(VoidCallback fn) noexcept {
    g_subsystemPostInitCallbacks.Register(fn);
}

void DispatchSubsystemPostInit() noexcept {
    g_subsystemPostInitCallbacks.ForEach([](VoidCallback fn) { fn(); });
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

void RegisterOnConfigChanged(ConfigChangedCallback fn) noexcept {
    g_configChangedCallbacks.Register(fn);
}

void DispatchConfigChanged(const ru::Config& cfg) noexcept {
    g_configChangedCallbacks.ForEach([&cfg](ConfigChangedCallback fn) { fn(cfg); });
}

void RegisterOnPreTransparentBeforeRadial(PreTransparentStageCallback fn) noexcept {
    g_preTransparentBeforeRadialCallbacks.Register(fn);
}

void DispatchPreTransparentBeforeRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept {
    g_preTransparentBeforeRadialCallbacks.ForEach(
        [worldRenderer, view, renderCtx, drawViewOutput](PreTransparentStageCallback fn) {
            fn(worldRenderer, view, renderCtx, drawViewOutput);
        });
}

void RegisterOnPreTransparentAfterRadial(PreTransparentStageCallback fn) noexcept {
    g_preTransparentAfterRadialCallbacks.Register(fn);
}

void DispatchPreTransparentAfterRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept {
    g_preTransparentAfterRadialCallbacks.ForEach(
        [worldRenderer, view, renderCtx, drawViewOutput](PreTransparentStageCallback fn) {
            fn(worldRenderer, view, renderCtx, drawViewOutput);
        });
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
