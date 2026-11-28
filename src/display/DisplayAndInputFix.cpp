// SPDX-License-Identifier: MIT
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif

#include "display/DisplayAndInputFix.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"

#include <windows.h>
#include <dxgi.h>
#include <dinput.h>
#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace ru::display {
namespace {

// ---------------------------------------------------------------------------
// 1. High-DPI Awareness Fix (1440p / 4K scaling > 100%)
// ---------------------------------------------------------------------------

std::atomic<bool> g_dpiFixApplied{false};

void ApplyDpiFixInternal(bool allowLoadLibrary) {
    if (g_dpiFixApplied.load(std::memory_order_acquire)) {
        return;
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32 && allowLoadLibrary) {
        user32 = LoadLibraryW(L"user32.dll");
    }

    if (user32) {
        using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        auto setContext = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (setContext) {
            constexpr auto kPerMonitorAwareV2 = static_cast<intptr_t>(-4);
            if (setContext(reinterpret_cast<DPI_AWARENESS_CONTEXT>(kPerMonitorAwareV2))) {
                g_dpiFixApplied.store(true, std::memory_order_release);
                ru::log::Info("Display: SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2) succeeded.");
                return;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) {
                g_dpiFixApplied.store(true, std::memory_order_release);
                ru::log::Debug("Display: Process DPI awareness already set (ERROR_ACCESS_DENIED).");
                return;
            }
        }
    }

    HMODULE shcore = GetModuleHandleW(L"shcore.dll");
    if (!shcore && allowLoadLibrary) {
        shcore = LoadLibraryW(L"shcore.dll");
    }
    if (shcore) {
        using SetProcessDpiAwarenessFn = HRESULT(WINAPI*)(int);
        auto setAwareness = reinterpret_cast<SetProcessDpiAwarenessFn>(
            GetProcAddress(shcore, "SetProcessDpiAwareness"));
        if (setAwareness) {
            constexpr int kProcessPerMonitorDpiAware = 2;
            const HRESULT hr = setAwareness(kProcessPerMonitorDpiAware);
            if (SUCCEEDED(hr) || hr == E_ACCESSDENIED) {
                g_dpiFixApplied.store(true, std::memory_order_release);
                ru::log::Info("Display: Shcore!SetProcessDpiAwareness(PER_MONITOR) succeeded (hr=0x%08lX).",
                              static_cast<unsigned long>(hr));
                return;
            }
        }
    }

    if (user32) {
        using SetProcessDPIAwareFn = BOOL(WINAPI*)();
        auto setAware = reinterpret_cast<SetProcessDPIAwareFn>(
            GetProcAddress(user32, "SetProcessDPIAware"));
        if (setAware && setAware()) {
            g_dpiFixApplied.store(true, std::memory_order_release);
            ru::log::Info("Display: user32!SetProcessDPIAware() fallback succeeded.");
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// 2. Borderless Fullscreen & DXGI Alt-Tab Crash Protection
// ---------------------------------------------------------------------------

using CreateDXGIFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, UINT, UINT);
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, BOOL, IDXGIOutput*);
using GetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, BOOL*, IDXGIOutput**);
using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, const DXGI_MODE_DESC*);

CreateDXGIFactoryFn g_origCreateDXGIFactory = nullptr;
CreateDXGIFactoryFn g_origCreateDXGIFactory1 = nullptr;
CreateSwapChainFn g_origCreateSwapChain = nullptr;
PresentFn g_origPresent = nullptr;
SetFullscreenStateFn g_origSetFullscreenState = nullptr;
GetFullscreenStateFn g_origGetFullscreenState = nullptr;
ResizeTargetFn g_origResizeTarget = nullptr;
std::atomic<bool> g_loggedPresentVsync{false};

std::mutex g_dxgiHookMutex;
bool g_factoryVtableHooked = false;
bool g_swapChainVtableHooked = false;

std::mutex g_swapChainStateMutex;
std::unordered_map<IDXGISwapChain*, bool> g_virtualFullscreenState;

void SetVirtualFullscreen(IDXGISwapChain* swapChain, bool fullscreen) {
    if (!swapChain) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_swapChainStateMutex);
    g_virtualFullscreenState[swapChain] = fullscreen;
}

bool IsVirtualFullscreen(IDXGISwapChain* swapChain) {
    if (!swapChain) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_swapChainStateMutex);
    const auto it = g_virtualFullscreenState.find(swapChain);
    return it != g_virtualFullscreenState.end() && it->second;
}

struct AsyncBorderlessParams {
    HWND hwnd;
    LONG_PTR desiredStyle;
    LONG_PTR desiredExStyle;
    int x;
    int y;
    int w;
    int h;
};

DWORD WINAPI ApplyBorderlessAsyncWorker(LPVOID param) {
    auto* p = static_cast<AsyncBorderlessParams*>(param);
    if (!p) {
        return 0;
    }

    if (p->hwnd && IsWindow(p->hwnd)) {
        const LONG_PTR curStyle = GetWindowLongPtrW(p->hwnd, GWL_STYLE);
        if (curStyle != p->desiredStyle) {
            SetWindowLongPtrW(p->hwnd, GWL_STYLE, p->desiredStyle);
        }

        const LONG_PTR curExStyle = GetWindowLongPtrW(p->hwnd, GWL_EXSTYLE);
        if (curExStyle != p->desiredExStyle) {
            SetWindowLongPtrW(p->hwnd, GWL_EXSTYLE, p->desiredExStyle);
        }

        SetWindowPos(
            p->hwnd,
            nullptr,
            p->x,
            p->y,
            p->w,
            p->h,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
    }

    delete p;
    return 0;
}

void ApplyBorderlessWindow(HWND hwnd, int width, int height, IDXGIOutput* pTarget) {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }

    RECT monRect{};
    bool haveRect = false;

    if (pTarget) {
        DXGI_OUTPUT_DESC outDesc{};
        if (SUCCEEDED(pTarget->GetDesc(&outDesc))) {
            monRect = outDesc.DesktopCoordinates;
            haveRect = true;
        }
    }

    if (!haveRect) {
        HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hMon && GetMonitorInfoW(hMon, &mi)) {
            monRect = mi.rcMonitor;
            haveRect = true;
        }
    }

    if (!haveRect) {
        monRect.left = 0;
        monRect.top = 0;
        monRect.right = GetSystemMetrics(SM_CXSCREEN);
        monRect.bottom = GetSystemMetrics(SM_CYSCREEN);
    }

    const int monW = monRect.right - monRect.left;
    const int monH = monRect.bottom - monRect.top;

    // Cover the full target monitor cleanly (1:1 at native 1440p/4K, scaled cleanly otherwise).
    const int targetW = (monW > 0) ? monW : width;
    const int targetH = (monH > 0) ? monH : height;

    const LONG_PTR curStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR desiredStyle = curStyle;
    desiredStyle &= ~static_cast<LONG_PTR>(
        WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU);
    desiredStyle |= static_cast<LONG_PTR>(WS_POPUP | WS_VISIBLE);

    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR desiredExStyle = curExStyle;
    desiredExStyle &= ~static_cast<LONG_PTR>(
        WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);

    RECT curRect{};
    const bool haveCurRect = (GetWindowRect(hwnd, &curRect) != FALSE);
    if (haveCurRect &&
        curStyle == desiredStyle &&
        curExStyle == desiredExStyle &&
        curRect.left == monRect.left &&
        curRect.top == monRect.top &&
        (curRect.right - curRect.left) == targetW &&
        (curRect.bottom - curRect.top) == targetH) {
        return;
    }

    const DWORD ownerTid = GetWindowThreadProcessId(hwnd, nullptr);
    if (ownerTid == GetCurrentThreadId()) {
        if (curStyle != desiredStyle) {
            SetWindowLongPtrW(hwnd, GWL_STYLE, desiredStyle);
        }
        if (curExStyle != desiredExStyle) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredExStyle);
        }
        SetWindowPos(
            hwnd,
            nullptr,
            monRect.left,
            monRect.top,
            targetW,
            targetH,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    } else {
        // Never send synchronous cross-thread WM_STYLECHANGED / WM_NCCALCSIZE / WM_SIZE from a DXGI
        // render thread while WinMain may be waiting on an engine/render lock during level transitions!
        auto* asyncParams = new AsyncBorderlessParams{
            hwnd,
            desiredStyle,
            desiredExStyle,
            monRect.left,
            monRect.top,
            targetW,
            targetH,
        };
        if (!QueueUserWorkItem(&ApplyBorderlessAsyncWorker, asyncParams, WT_EXECUTEDEFAULT)) {
            delete asyncParams;
            SetWindowPos(
                hwnd,
                nullptr,
                monRect.left,
                monRect.top,
                targetW,
                targetH,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
    }

    ru::log::Debug("Display: Applied borderless window rect (%ld,%ld %dx%d) for requested %dx%d.",
                   monRect.left, monRect.top, targetW, targetH, width, height);
}

HRESULT STDMETHODCALLTYPE Hooked_SetFullscreenState(
    IDXGISwapChain* pSwapChain,
    BOOL Fullscreen,
    IDXGIOutput* pTarget) {
    if (ru::Config::Get().borderlessFullscreen) {
        if (Fullscreen) {
            SetVirtualFullscreen(pSwapChain, true);
            DXGI_SWAP_CHAIN_DESC sd{};
            if (pSwapChain && SUCCEEDED(pSwapChain->GetDesc(&sd))) {
                ApplyBorderlessWindow(
                    sd.OutputWindow,
                    static_cast<int>(sd.BufferDesc.Width),
                    static_cast<int>(sd.BufferDesc.Height),
                    pTarget);
            }
            ru::log::Debug("Display: Intercepted SetFullscreenState(TRUE) -> borderless windowed.");
            return S_OK;
        }
        SetVirtualFullscreen(pSwapChain, false);
        return g_origSetFullscreenState(pSwapChain, FALSE, nullptr);
    }
    return g_origSetFullscreenState(pSwapChain, Fullscreen, pTarget);
}

HRESULT STDMETHODCALLTYPE Hooked_GetFullscreenState(
    IDXGISwapChain* pSwapChain,
    BOOL* pFullscreen,
    IDXGIOutput** ppTarget) {
    if (ru::Config::Get().borderlessFullscreen && IsVirtualFullscreen(pSwapChain)) {
        if (pFullscreen) {
            *pFullscreen = TRUE;
        }
        if (ppTarget) {
            *ppTarget = nullptr;
            if (pSwapChain) {
                pSwapChain->GetContainingOutput(ppTarget);
            }
        }
        return S_OK;
    }
    return g_origGetFullscreenState(pSwapChain, pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE Hooked_ResizeTarget(
    IDXGISwapChain* pSwapChain,
    const DXGI_MODE_DESC* pNewTargetParameters) {
    if (ru::Config::Get().borderlessFullscreen &&
        pNewTargetParameters &&
        IsVirtualFullscreen(pSwapChain)) {
        DXGI_SWAP_CHAIN_DESC sd{};
        const bool haveDesc = (pSwapChain && SUCCEEDED(pSwapChain->GetDesc(&sd)));

        DXGI_MODE_DESC sanitized = *pNewTargetParameters;
        sanitized.RefreshRate.Numerator = 0;
        sanitized.RefreshRate.Denominator = 0;

        const HRESULT hr = g_origResizeTarget(pSwapChain, &sanitized);
        if (haveDesc) {
            ApplyBorderlessWindow(
                sd.OutputWindow,
                static_cast<int>(sanitized.Width),
                static_cast<int>(sanitized.Height),
                nullptr);
        }
        return hr;
    }
    return g_origResizeTarget(pSwapChain, pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE Hooked_Present(
    IDXGISwapChain* pSwapChain,
    UINT SyncInterval,
    UINT Flags) {
    ru::engine::RefreshEngineSettings();

    const int vsyncCfg = ru::Config::Get().vsync;
    if ((Flags & DXGI_PRESENT_TEST) == 0 && (vsyncCfg == 0 || vsyncCfg == 1)) {
        const UINT desiredSync = (vsyncCfg == 1) ? 1u : 0u;
        if (!g_loggedPresentVsync.exchange(true, std::memory_order_relaxed)) {
            ru::log::Info(
                "Display: Enforcing VSync=%d (SyncInterval=%u, gameRequested=%u) in IDXGISwapChain::Present.",
                vsyncCfg,
                desiredSync,
                SyncInterval);
        }
        SyncInterval = desiredSync;
    }

    return g_origPresent(pSwapChain, SyncInterval, Flags);
}

void HookSwapChainVtable(IDXGISwapChain* pSwapChain) {
    if (!pSwapChain) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_dxgiHookMutex);
    if (g_swapChainVtableHooked) {
        return;
    }

    auto** vtable = *reinterpret_cast<void***>(pSwapChain);
    if (!vtable) {
        return;
    }

    void* presentTarget = vtable[8];
    void* setFsTarget = vtable[10];
    void* getFsTarget = vtable[11];
    void* resizeTarget = vtable[14];

    bool ok = true;
    if (MH_CreateHook(presentTarget, reinterpret_cast<LPVOID>(&Hooked_Present),
                      reinterpret_cast<void**>(&g_origPresent)) == MH_OK) {
        MH_EnableHook(presentTarget);
    } else {
        ok = false;
    }

    if (MH_CreateHook(setFsTarget, reinterpret_cast<LPVOID>(&Hooked_SetFullscreenState),
                      reinterpret_cast<void**>(&g_origSetFullscreenState)) == MH_OK) {
        MH_EnableHook(setFsTarget);
    } else {
        ok = false;
    }

    if (MH_CreateHook(getFsTarget, reinterpret_cast<LPVOID>(&Hooked_GetFullscreenState),
                      reinterpret_cast<void**>(&g_origGetFullscreenState)) == MH_OK) {
        MH_EnableHook(getFsTarget);
    } else {
        ok = false;
    }

    if (MH_CreateHook(resizeTarget, reinterpret_cast<LPVOID>(&Hooked_ResizeTarget),
                      reinterpret_cast<void**>(&g_origResizeTarget)) == MH_OK) {
        MH_EnableHook(resizeTarget);
    } else {
        ok = false;
    }

    g_swapChainVtableHooked = true;
    if (ok) {
        ru::log::Info("Display: Hooked IDXGISwapChain (Present/SetFullscreenState/GetFullscreenState/ResizeTarget).");
    } else {
        ru::log::Warn("Display: Partial failure hooking IDXGISwapChain vtable slots.");
    }
}

HRESULT STDMETHODCALLTYPE Hooked_CreateSwapChain(
    IDXGIFactory* pFactory,
    IUnknown* pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain** ppSwapChain) {
    const bool interceptFullscreen =
        ru::Config::Get().borderlessFullscreen && pDesc && !pDesc->Windowed;

    HRESULT hr = E_FAIL;
    if (interceptFullscreen) {
        DXGI_SWAP_CHAIN_DESC localDesc = *pDesc;
        localDesc.Windowed = TRUE;
        localDesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);

        ApplyBorderlessWindow(
            localDesc.OutputWindow,
            static_cast<int>(localDesc.BufferDesc.Width),
            static_cast<int>(localDesc.BufferDesc.Height),
            nullptr);

        hr = g_origCreateSwapChain(pFactory, pDevice, &localDesc, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            SetVirtualFullscreen(*ppSwapChain, true);
            ru::log::Info("Display: Created borderless windowed swapchain (%ux%u) to prevent Alt-Tab DEVICE_REMOVED.",
                          localDesc.BufferDesc.Width, localDesc.BufferDesc.Height);
        }
    } else {
        hr = g_origCreateSwapChain(pFactory, pDevice, pDesc, ppSwapChain);
        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            SetVirtualFullscreen(*ppSwapChain, false);
        }
    }

    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HookSwapChainVtable(*ppSwapChain);
    }

    return hr;
}

void HookFactoryVtable(void* pFactory) {
    if (!pFactory) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_dxgiHookMutex);
    if (g_factoryVtableHooked) {
        return;
    }

    auto** vtable = *reinterpret_cast<void***>(pFactory);
    if (!vtable) {
        return;
    }

    void* createSwapChainTarget = vtable[10];
    if (MH_CreateHook(createSwapChainTarget, reinterpret_cast<LPVOID>(&Hooked_CreateSwapChain),
                      reinterpret_cast<void**>(&g_origCreateSwapChain)) == MH_OK) {
        MH_EnableHook(createSwapChainTarget);
        g_factoryVtableHooked = true;
        ru::log::Info("Display: Hooked IDXGIFactory::CreateSwapChain.");
    } else {
        ru::log::Warn("Display: Failed to hook IDXGIFactory::CreateSwapChain.");
    }
}

HRESULT WINAPI Hooked_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    const HRESULT hr = g_origCreateDXGIFactory(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryVtable(*ppFactory);
    }
    return hr;
}

HRESULT WINAPI Hooked_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    const HRESULT hr = g_origCreateDXGIFactory1(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryVtable(*ppFactory);
    }
    return hr;
}

// ---------------------------------------------------------------------------
// 3. DirectInput8 Keyboard Dead-Input Fix (COM Wrappers + Optional API Hook)
// ---------------------------------------------------------------------------

struct DirectInputTraitsW {
    using DirectInputIface = IDirectInput8W;
    using DeviceIface = IDirectInputDevice8W;
    using CharPtr = LPCWSTR;
    using EnumDevicesCb = LPDIENUMDEVICESCALLBACKW;
    using EnumDevicesBySemanticsCb = LPDIENUMDEVICESBYSEMANTICSCBW;
    using ActionFormatPtr = LPDIACTIONFORMATW;
    using ConfigureDevicesParamsPtr = LPDICONFIGUREDEVICESPARAMSW;
    using EnumObjectsCb = LPDIENUMDEVICEOBJECTSCALLBACKW;
    using ObjectInstancePtr = LPDIDEVICEOBJECTINSTANCEW;
    using DeviceInstance = DIDEVICEINSTANCEW;
    using DeviceInstancePtr = LPDIDEVICEINSTANCEW;
    using EnumEffectsCb = LPDIENUMEFFECTSCALLBACKW;
    using EffectInfoPtr = LPDIEFFECTINFOW;
    using ImageInfoHeaderPtr = LPDIDEVICEIMAGEINFOHEADERW;

    static const IID& DirectInputIID() { return IID_IDirectInput8W; }
    static const IID& DeviceIID() { return IID_IDirectInputDevice8W; }
};

struct DirectInputTraitsA {
    using DirectInputIface = IDirectInput8A;
    using DeviceIface = IDirectInputDevice8A;
    using CharPtr = LPCSTR;
    using EnumDevicesCb = LPDIENUMDEVICESCALLBACKA;
    using EnumDevicesBySemanticsCb = LPDIENUMDEVICESBYSEMANTICSCBA;
    using ActionFormatPtr = LPDIACTIONFORMATA;
    using ConfigureDevicesParamsPtr = LPDICONFIGUREDEVICESPARAMSA;
    using EnumObjectsCb = LPDIENUMDEVICEOBJECTSCALLBACKA;
    using ObjectInstancePtr = LPDIDEVICEOBJECTINSTANCEA;
    using DeviceInstance = DIDEVICEINSTANCEA;
    using DeviceInstancePtr = LPDIDEVICEINSTANCEA;
    using EnumEffectsCb = LPDIENUMEFFECTSCALLBACKA;
    using EffectInfoPtr = LPDIEFFECTINFOA;
    using ImageInfoHeaderPtr = LPDIDEVICEIMAGEINFOHEADERA;

    static const IID& DirectInputIID() { return IID_IDirectInput8A; }
    static const IID& DeviceIID() { return IID_IDirectInputDevice8A; }
};

template <typename Traits>
class WrappedDirectInputDevice8T final : public Traits::DeviceIface {
public:
    using DeviceIface = typename Traits::DeviceIface;

    explicit WrappedDirectInputDevice8T(DeviceIface* realDevice)
        : m_real(realDevice), m_refCount(1) {}

    ~WrappedDirectInputDevice8T() {
        if (m_real) {
            m_real->Release();
            m_real = nullptr;
        }
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* ppvObj) override {
        if (!ppvObj) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, Traits::DeviceIID())) {
            *ppvObj = this;
            AddRef();
            return S_OK;
        }
        return m_real->QueryInterface(riid, ppvObj);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG ref =
            static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (ref == 0) {
            delete this;
        }
        return ref;
    }

    // IDirectInputDevice8
    HRESULT STDMETHODCALLTYPE GetCapabilities(LPDIDEVCAPS lpDIDevCaps) override {
        return m_real->GetCapabilities(lpDIDevCaps);
    }

    HRESULT STDMETHODCALLTYPE EnumObjects(
        typename Traits::EnumObjectsCb lpCallback, LPVOID pvRef, DWORD dwFlags) override {
        return m_real->EnumObjects(lpCallback, pvRef, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE GetProperty(REFGUID rguidProp, LPDIPROPHEADER pdiph) override {
        return m_real->GetProperty(rguidProp, pdiph);
    }

    HRESULT STDMETHODCALLTYPE SetProperty(REFGUID rguidProp, LPCDIPROPHEADER pdiph) override {
        return m_real->SetProperty(rguidProp, pdiph);
    }

    HRESULT STDMETHODCALLTYPE Acquire() override {
        return m_real->Acquire();
    }

    HRESULT STDMETHODCALLTYPE Unacquire() override {
        return m_real->Unacquire();
    }

    HRESULT STDMETHODCALLTYPE GetDeviceState(DWORD cbData, LPVOID lpvData) override {
        HRESULT hr = m_real->GetDeviceState(cbData, lpvData);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
            if (SUCCEEDED(m_real->Acquire())) {
                hr = m_real->GetDeviceState(cbData, lpvData);
            }
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetDeviceData(
        DWORD cbObjectData,
        LPDIDEVICEOBJECTDATA rgdod,
        LPDWORD pdwInOut,
        DWORD dwFlags) override {
        const DWORD origCount = pdwInOut ? *pdwInOut : 0;
        HRESULT hr = m_real->GetDeviceData(cbObjectData, rgdod, pdwInOut, dwFlags);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
            if (SUCCEEDED(m_real->Acquire())) {
                if (pdwInOut) {
                    *pdwInOut = origCount;
                }
                hr = m_real->GetDeviceData(cbObjectData, rgdod, pdwInOut, dwFlags);
            }
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE SetDataFormat(LPCDIDATAFORMAT lpdf) override {
        return m_real->SetDataFormat(lpdf);
    }

    HRESULT STDMETHODCALLTYPE SetEventNotification(HANDLE hEvent) override {
        return m_real->SetEventNotification(hEvent);
    }

    HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND hwnd, DWORD dwFlags) override {
        DWORD adjusted = (dwFlags & ~static_cast<DWORD>(DISCL_EXCLUSIVE)) | DISCL_NONEXCLUSIVE;
        if ((adjusted & (DISCL_FOREGROUND | DISCL_BACKGROUND)) == 0) {
            adjusted |= DISCL_FOREGROUND;
        }
        HRESULT hr = m_real->SetCooperativeLevel(hwnd, adjusted);
        if (FAILED(hr)) {
            ru::log::Debug("Input: Keyboard SetCooperativeLevel(0x%08lX) failed (hr=0x%08lX); falling back to NONEXCLUSIVE|BACKGROUND.",
                           static_cast<unsigned long>(adjusted),
                           static_cast<unsigned long>(hr));
            hr = m_real->SetCooperativeLevel(hwnd, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetObjectInfo(
        typename Traits::ObjectInstancePtr pdidoi, DWORD dwObj, DWORD dwHow) override {
        return m_real->GetObjectInfo(pdidoi, dwObj, dwHow);
    }

    HRESULT STDMETHODCALLTYPE GetDeviceInfo(typename Traits::DeviceInstancePtr pdidi) override {
        return m_real->GetDeviceInfo(pdidi);
    }

    HRESULT STDMETHODCALLTYPE RunControlPanel(HWND hwndOwner, DWORD dwFlags) override {
        return m_real->RunControlPanel(hwndOwner, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE hinst, DWORD dwVersion, REFGUID rguid) override {
        return m_real->Initialize(hinst, dwVersion, rguid);
    }

    HRESULT STDMETHODCALLTYPE CreateEffect(
        REFGUID rguid,
        LPCDIEFFECT lpeff,
        LPDIRECTINPUTEFFECT* ppdeff,
        LPUNKNOWN punkOuter) override {
        return m_real->CreateEffect(rguid, lpeff, ppdeff, punkOuter);
    }

    HRESULT STDMETHODCALLTYPE EnumEffects(
        typename Traits::EnumEffectsCb lpCallback, LPVOID pvRef, DWORD dwEffType) override {
        return m_real->EnumEffects(lpCallback, pvRef, dwEffType);
    }

    HRESULT STDMETHODCALLTYPE GetEffectInfo(
        typename Traits::EffectInfoPtr pdei, REFGUID rguid) override {
        return m_real->GetEffectInfo(pdei, rguid);
    }

    HRESULT STDMETHODCALLTYPE GetForceFeedbackState(LPDWORD pdwOut) override {
        return m_real->GetForceFeedbackState(pdwOut);
    }

    HRESULT STDMETHODCALLTYPE SendForceFeedbackCommand(DWORD dwFlags) override {
        return m_real->SendForceFeedbackCommand(dwFlags);
    }

    HRESULT STDMETHODCALLTYPE EnumCreatedEffectObjects(
        LPDIENUMCREATEDEFFECTOBJECTSCALLBACK lpCallback, LPVOID pvRef, DWORD fl) override {
        return m_real->EnumCreatedEffectObjects(lpCallback, pvRef, fl);
    }

    HRESULT STDMETHODCALLTYPE Escape(LPDIEFFESCAPE pesc) override {
        return m_real->Escape(pesc);
    }

    HRESULT STDMETHODCALLTYPE Poll() override {
        return m_real->Poll();
    }

    HRESULT STDMETHODCALLTYPE SendDeviceData(
        DWORD cbObjectData,
        LPCDIDEVICEOBJECTDATA rgdod,
        LPDWORD pdwInOut,
        DWORD fl) override {
        return m_real->SendDeviceData(cbObjectData, rgdod, pdwInOut, fl);
    }

    HRESULT STDMETHODCALLTYPE EnumEffectsInFile(
        typename Traits::CharPtr lpszFileName,
        LPDIENUMEFFECTSINFILECALLBACK pec,
        LPVOID pvRef,
        DWORD dwFlags) override {
        return m_real->EnumEffectsInFile(lpszFileName, pec, pvRef, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE WriteEffectToFile(
        typename Traits::CharPtr lpszFileName,
        DWORD dwEntries,
        LPDIFILEEFFECT rgDiFileEft,
        DWORD dwFlags) override {
        return m_real->WriteEffectToFile(lpszFileName, dwEntries, rgDiFileEft, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE BuildActionMap(
        typename Traits::ActionFormatPtr lpdiaf,
        typename Traits::CharPtr lpszUserName,
        DWORD dwFlags) override {
        return m_real->BuildActionMap(lpdiaf, lpszUserName, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE SetActionMap(
        typename Traits::ActionFormatPtr lpdiActionFormat,
        typename Traits::CharPtr lptszUserName,
        DWORD dwFlags) override {
        return m_real->SetActionMap(lpdiActionFormat, lptszUserName, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE GetImageInfo(
        typename Traits::ImageInfoHeaderPtr lpdiDevImageInfoHeader) override {
        return m_real->GetImageInfo(lpdiDevImageInfoHeader);
    }

private:
    DeviceIface* m_real;
    std::atomic<LONG> m_refCount;
};

template <typename Traits>
class WrappedDirectInput8T final : public Traits::DirectInputIface {
public:
    using DirectInputIface = typename Traits::DirectInputIface;
    using DeviceIface = typename Traits::DeviceIface;

    explicit WrappedDirectInput8T(DirectInputIface* realDI)
        : m_real(realDI), m_refCount(1) {}

    ~WrappedDirectInput8T() {
        if (m_real) {
            m_real->Release();
            m_real = nullptr;
        }
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID* ppvObj) override {
        if (!ppvObj) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, Traits::DirectInputIID())) {
            *ppvObj = this;
            AddRef();
            return S_OK;
        }
        return m_real->QueryInterface(riid, ppvObj);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG ref =
            static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (ref == 0) {
            delete this;
        }
        return ref;
    }

    // IDirectInput8
    HRESULT STDMETHODCALLTYPE CreateDevice(
        REFGUID rguid,
        DeviceIface** lplpDirectInputDevice,
        LPUNKNOWN pUnkOuter) override {
        const HRESULT hr = m_real->CreateDevice(rguid, lplpDirectInputDevice, pUnkOuter);
        if (SUCCEEDED(hr) && lplpDirectInputDevice && *lplpDirectInputDevice) {
            bool isKeyboard = (IsEqualGUID(rguid, GUID_SysKeyboard) != FALSE);
            if (!isKeyboard) {
                typename Traits::DeviceInstance devInfo{};
                devInfo.dwSize = sizeof(devInfo);
                if (SUCCEEDED((*lplpDirectInputDevice)->GetDeviceInfo(&devInfo))) {
                    isKeyboard = ((devInfo.dwDevType & 0xFFu) == DI8DEVTYPE_KEYBOARD);
                }
            }

            if (isKeyboard) {
                *lplpDirectInputDevice =
                    new WrappedDirectInputDevice8T<Traits>(*lplpDirectInputDevice);
                ru::log::Info("Input: Wrapped DirectInput8 keyboard device (non-exclusive + auto-reacquire).");
            }
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE EnumDevices(
        DWORD dwDevType,
        typename Traits::EnumDevicesCb lpCallback,
        LPVOID pvRef,
        DWORD dwFlags) override {
        return m_real->EnumDevices(dwDevType, lpCallback, pvRef, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE GetDeviceStatus(REFGUID rguidInstance) override {
        return m_real->GetDeviceStatus(rguidInstance);
    }

    HRESULT STDMETHODCALLTYPE RunControlPanel(HWND hwndOwner, DWORD dwFlags) override {
        return m_real->RunControlPanel(hwndOwner, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE hinst, DWORD dwVersion) override {
        return m_real->Initialize(hinst, dwVersion);
    }

    HRESULT STDMETHODCALLTYPE FindDevice(
        REFGUID rguidClass,
        typename Traits::CharPtr ptszName,
        LPGUID pguidInstance) override {
        return m_real->FindDevice(rguidClass, ptszName, pguidInstance);
    }

    HRESULT STDMETHODCALLTYPE EnumDevicesBySemantics(
        typename Traits::CharPtr ptszUserName,
        typename Traits::ActionFormatPtr lpdiActionFormat,
        typename Traits::EnumDevicesBySemanticsCb lpCallback,
        LPVOID pvRef,
        DWORD dwFlags) override {
        return m_real->EnumDevicesBySemantics(
            ptszUserName, lpdiActionFormat, lpCallback, pvRef, dwFlags);
    }

    HRESULT STDMETHODCALLTYPE ConfigureDevices(
        LPDICONFIGUREDEVICESCALLBACK lpdiCallback,
        typename Traits::ConfigureDevicesParamsPtr lpdiCDParams,
        DWORD dwFlags,
        LPVOID pvRefData) override {
        return m_real->ConfigureDevices(lpdiCallback, lpdiCDParams, dwFlags, pvRefData);
    }

private:
    DirectInputIface* m_real;
    std::atomic<LONG> m_refCount;
};

using WrappedDirectInputDevice8W = WrappedDirectInputDevice8T<DirectInputTraitsW>;
using WrappedDirectInputDevice8A = WrappedDirectInputDevice8T<DirectInputTraitsA>;
using WrappedDirectInput8W = WrappedDirectInput8T<DirectInputTraitsW>;
using WrappedDirectInput8A = WrappedDirectInput8T<DirectInputTraitsA>;

#ifndef RU_PROXY_DINPUT8
using DirectInput8CreateFn = HRESULT(WINAPI*)(
    HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

DirectInput8CreateFn g_origDirectInput8Create = nullptr;

HRESULT WINAPI Hooked_DirectInput8Create(
    HINSTANCE hinst,
    DWORD dwVersion,
    REFIID riidltf,
    LPVOID* ppvOut,
    LPUNKNOWN punkOuter) {
    const HRESULT hr = g_origDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
    if (SUCCEEDED(hr) && ppvOut && *ppvOut && ru::Config::Get().fixKeyboardInput) {
        WrapDirectInput8Interface(riidltf, ppvOut);
    }
    return hr;
}
#endif

} // namespace

void ApplyEarlyDpiFix() {
    if (!ru::Config::Get().fixHighDpiScaling) {
        return;
    }
    // Safe to call from DllMain: never invokes LoadLibraryW.
    ApplyDpiFixInternal(false);
}

void InstallDisplayAndInputHooks() {
    const auto& cfg = ru::Config::Get();

    if (cfg.fixHighDpiScaling && !g_dpiFixApplied.load(std::memory_order_acquire)) {
        ApplyDpiFixInternal(true);
    }

    // Always hook DXGI factory creation so IDXGISwapChain::Present enforces VSync and
    // SettingsManager sync even when BorderlessFullscreen is disabled.
    {
        void* target0 = nullptr;
        if (MH_CreateHookApiEx(
                L"dxgi.dll",
                "CreateDXGIFactory",
                reinterpret_cast<LPVOID>(&Hooked_CreateDXGIFactory),
                reinterpret_cast<void**>(&g_origCreateDXGIFactory),
                &target0) == MH_OK) {
            MH_EnableHook(target0);
            ru::log::Info("Display: Hooked dxgi.dll!CreateDXGIFactory.");
        } else {
            ru::log::Warn("Display: Failed to hook dxgi.dll!CreateDXGIFactory.");
        }

        void* target1 = nullptr;
        if (MH_CreateHookApiEx(
                L"dxgi.dll",
                "CreateDXGIFactory1",
                reinterpret_cast<LPVOID>(&Hooked_CreateDXGIFactory1),
                reinterpret_cast<void**>(&g_origCreateDXGIFactory1),
                &target1) == MH_OK) {
            MH_EnableHook(target1);
            ru::log::Info("Display: Hooked dxgi.dll!CreateDXGIFactory1.");
        } else {
            ru::log::Warn("Display: Failed to hook dxgi.dll!CreateDXGIFactory1.");
        }
    }

#ifndef RU_PROXY_DINPUT8
    if (cfg.fixKeyboardInput) {
        // Because DisplayAndInputFix.cpp is linked via ru_common into all targets,
        // verify at runtime that dinput8.dll is NOT our own module before hooking it.
        HMODULE selfModule = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&InstallDisplayAndInputHooks),
            &selfModule);

        HMODULE dinput8Mod = GetModuleHandleW(L"dinput8.dll");
        if (!dinput8Mod) {
            dinput8Mod = LoadLibraryW(L"dinput8.dll");
        }

        if (dinput8Mod && dinput8Mod != selfModule) {
            void* diTarget = nullptr;
            if (MH_CreateHookApiEx(
                    L"dinput8.dll",
                    "DirectInput8Create",
                    reinterpret_cast<LPVOID>(&Hooked_DirectInput8Create),
                    reinterpret_cast<void**>(&g_origDirectInput8Create),
                    &diTarget) == MH_OK) {
                MH_EnableHook(diTarget);
                ru::log::Info("Input: Hooked dinput8.dll!DirectInput8Create for keyboard fix.");
            } else {
                ru::log::Warn("Input: Failed to hook dinput8.dll!DirectInput8Create.");
            }
        } else if (dinput8Mod == selfModule) {
            ru::log::Debug("Input: Running as dinput8.dll proxy; DirectInput8Create handled directly by proxy.");
        }
    }
#endif
}

void WrapDirectInput8Interface(const IID& riid, void** ppvOut) {
    if (!ppvOut || !*ppvOut || !ru::Config::Get().fixKeyboardInput) {
        return;
    }

    if (IsEqualIID(riid, IID_IDirectInput8W)) {
        auto* realDI = static_cast<IDirectInput8W*>(*ppvOut);
        *ppvOut = new WrappedDirectInput8W(realDI);
        ru::log::Info("Input: Wrapped IDirectInput8W interface.");
    } else if (IsEqualIID(riid, IID_IDirectInput8A)) {
        auto* realDI = static_cast<IDirectInput8A*>(*ppvOut);
        *ppvOut = new WrappedDirectInput8A(realDI);
        ru::log::Info("Input: Wrapped IDirectInput8A interface.");
    }
}

} // namespace ru::display
