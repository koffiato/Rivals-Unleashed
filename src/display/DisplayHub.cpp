// SPDX-License-Identifier: MIT
#include "display/DisplayHub.h"
#include "display/AntiLag2.h"
#include "display/FsrDx12Bridge.h"
#include "display/NvidiaReflex.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HangDebugger.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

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
                ru::log::Info("DisplayHub: SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2) succeeded.");
                return;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) {
                g_dpiFixApplied.store(true, std::memory_order_release);
                ru::log::Debug("DisplayHub: Process DPI awareness already set (ERROR_ACCESS_DENIED).");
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
                ru::log::Info("DisplayHub: Shcore!SetProcessDpiAwareness(PER_MONITOR) succeeded (hr=0x%08lX).",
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
            ru::log::Info("DisplayHub: user32!SetProcessDPIAware() fallback succeeded.");
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// 2. Live 3-Way Window Mode (Windowed / Borderless / Fullscreen) & DXGI Hooks
// ---------------------------------------------------------------------------

constexpr uintptr_t kPrimaryWindowHwndGlobalPtr = ru::frostbite::kGlobalPrimaryWindowHwnd;
constexpr uintptr_t kProfileOptionsMgrGlobalPtr = ru::frostbite::kGlobalProfileOptionsManager;
constexpr uintptr_t kSettingsManagerSingleton   = ru::frostbite::kGlobalSettingsManager;
constexpr uintptr_t kDx11RenderDeviceGlobalPtr  = ru::frostbite::kGlobalDx11DisplayManager;
constexpr uintptr_t kAddrSettingsGetContainer   = ru::frostbite::kAddrSettingsGetContainer;
constexpr uintptr_t kClassInfoDxDisplaySettings = 0x141F8A060ULL;

constexpr uintptr_t kAddrProfileOptionGetFloat    = 0x1402A15B0ULL;
constexpr uintptr_t kAddrProfileOptionGetFloatEnd = 0x1402A166CULL;

// Vanilla Display Apply / Revert windowed MoveWindow helper (0x14098E650..0x14098E702):
// Called at 0x14098976D when GstRender["FullscreenEnabled"] == 0, executing MoveWindow(hwnd, 0, 0, outerW, outerH, TRUE).
constexpr uintptr_t kAddrApplyWindowedMove    = 0x14098E650ULL;
constexpr uintptr_t kAddrApplyWindowedMoveEnd = 0x14098E702ULL;

// Dx11RenderDevice::presentScreens (0x1405EC9D0..0x1405ECFA2) post-SetFullscreenState(TRUE) sites:
// Frostbite calls 0x1405F44A0 (ResizeBuffers + DefaultRenderTarget RTV rebuild) BEFORE SetFullscreenState(TRUE)
// at 0x1405ECC92 / 0x1405ECC43, then jumps past RTV rebuild on success (0x1405ECCA7 / 0x1405ECC58).
// DXGI Flip Model (DXGI_SWAP_EFFECT_FLIP_DISCARD) requires ResizeBuffers AFTER SetFullscreenState(TRUE);
// calling 0x1405F44A0 right after SetFullscreenState(TRUE) succeeds prevents permanent freeze on Alt-Tab refocus.
constexpr uintptr_t kAddrPresentScreens             = 0x1405EC9D0ULL;
constexpr uintptr_t kAddrPresentScreensEnd          = 0x1405ECFA2ULL;
constexpr uintptr_t kAddrPostEnterFsCheck           = 0x1405ECCA5ULL;
constexpr uintptr_t kAddrPostMonitorSwitchFsCheck   = 0x1405ECC56ULL;
constexpr uintptr_t kAddrRebuildDefaultRenderTarget = 0x1405F44A0ULL;
constexpr uintptr_t kAddrRebuildDefaultRenderTargetEnd = 0x1405F457FULL;


using ProfileOptionGetFloatFn = float(__fastcall*)(void* catMap, const char* key, float fallback);
using SettingsGetContainerFn = void*(__fastcall*)(uintptr_t settingsMgr, const fb::TypeInfo* typeInfo);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
std::atomic<bool>     g_installed{false};
std::atomic<uint32_t> g_activeDxgiCalls{0};
ru::NoDestruct<SafetyHookInline> g_createDXGIFactoryHook{};
ru::NoDestruct<SafetyHookInline> g_createDXGIFactory1Hook{};
ru::NoDestruct<SafetyHookInline> g_createSwapChainHook{};
ru::NoDestruct<SafetyHookInline> g_presentHook{};
ru::NoDestruct<SafetyHookInline> g_setFullscreenStateHook{};
ru::NoDestruct<SafetyHookInline> g_resizeBuffersHook{};
ru::NoDestruct<SafetyHookInline> g_resizeTargetHook{};
ru::NoDestruct<SafetyHookInline> g_applyWindowedMoveHook{};
ru::NoDestruct<SafetyHookMid>    g_postEnterFsMidHook{};
ru::NoDestruct<SafetyHookMid>    g_postMonitorSwitchFsMidHook{};
bool g_postEnterFsHooked = false;

bool InstallInlineHookStartDisabled(
    void* target,
    void* detour,
    ru::NoDestruct<SafetyHookInline>& outHook) noexcept {
    if (!target || !detour) {
        return false;
    }
    return ru::hooks::InstallInlineHook(outHook, reinterpret_cast<uintptr_t>(target), detour, "DisplayHub");
}

bool CreateApiHook(
    const wchar_t* moduleName,
    const char* procName,
    void* detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    bool allowLoadLibrary = false) noexcept {
    HMODULE mod = GetModuleHandleW(moduleName);
    if (!mod && allowLoadLibrary) {
        mod = LoadLibraryW(moduleName);
    }
    if (!mod) {
        return false;
    }
    const FARPROC proc = GetProcAddress(mod, procName);
    if (!proc) {
        return false;
    }
    return InstallInlineHookStartDisabled(reinterpret_cast<void*>(proc), detour, outHook);
}

std::atomic<bool> g_loggedPresentVsync{false};
std::atomic<bool> g_triedLoadShcore{false};
std::atomic<ULONGLONG> g_nextWindowStyleCheckTick{0};
std::atomic<IDXGISwapChain*> g_primarySwapChain{nullptr};
std::atomic<uintptr_t> g_cachedSwapChainHwnd{0};
std::atomic<int> g_cachedBufferWidth{0};
std::atomic<int> g_cachedBufferHeight{0};
std::atomic<bool> g_isSwapChainExclusive{false};
std::atomic<bool> g_swapChainFlipModel{false};
std::atomic<bool> g_swapChainAllowTearing{false};
std::atomic<UINT> g_swapChainAddedFlags{0u};
std::atomic<bool> g_loggedTearingPresent{false};
std::atomic<bool> g_loggedTearingRetryFallback{false};
std::atomic<bool> g_loggedDeviceRemoved{false};
std::atomic<bool> g_probedFsrCapabilities{false};
std::atomic<uint32_t> g_desiredWindowedWidth{0};
std::atomic<uint32_t> g_desiredWindowedHeight{0};
std::atomic<bool> g_pendingWindowApplyAfterFsExit{false};
std::atomic<uint32_t> g_fsExitGuardFrames{0};

SRWLOCK g_dxgiHookLock = SRWLOCK_INIT;
struct ScopedDxgiHookLock {
    ScopedDxgiHookLock() noexcept { AcquireSRWLockExclusive(&g_dxgiHookLock); }
    ~ScopedDxgiHookLock() noexcept { ReleaseSRWLockExclusive(&g_dxgiHookLock); }
    ScopedDxgiHookLock(const ScopedDxgiHookLock&) = delete;
    ScopedDxgiHookLock& operator=(const ScopedDxgiHookLock&) = delete;
};
bool g_factoryVtableHooked = false;
bool g_swapChainVtableHooked = false;
bool g_windowedMoveHooked = false;

SRWLOCK               g_wndProcLock = SRWLOCK_INIT;
HWND                  g_subclassedHwnd = nullptr;
WNDPROC               g_origGameWndProc = nullptr;
bool                  g_subclassedUnicode = false;

// One-shot first-boot foreground focus recovery:
// Vanilla NFS14.exe only calls SetForegroundWindow inside its exclusive-fullscreen path (0x140343F42),
// relying on ShowWindow(SW_SHOWNORMAL) + SetFocus at CreateWindowExA (0x140006785..0x14000678E).
// In Borderless/Windowed mode after the 3-4s Steam -> EA App -> Activation64 unpack delay, Windows'
// foreground-lock policy can deny activation. Claim focus once on the HWND owner thread at boot,
// then permanently disarm so Alt+Tab and user window switches are never fought.
std::atomic<bool>      g_initialBootFocusDone{false};
std::atomic<bool>      g_pendingInitialBootFocus{false};
std::atomic<bool>      g_pendingFullscreenMinimize{false};
std::atomic<bool>      g_pendingFullscreenTaskbarStyle{false};
std::atomic<uint32_t>  g_initialBootFocusAttempts{0};
std::atomic<ULONGLONG> g_initialBootFocusStartTick{0};
std::atomic<ULONGLONG> g_nextInitialBootFocusTick{0};

using RebuildDefaultRenderTargetFn = void(__fastcall*)(void* dx11RenderDevice, void* dx11Screen);

void OnPostEnterFullscreenMid(SafetyHookContext& ctx) noexcept {
    // eax holds HRESULT returned by SetFullscreenState(TRUE); rbx = Dx11RenderDevice*, rdi = Dx11Screen*.
    // Frostbite sets Dx11Screen+0x14 (m_isFullscreen) strictly on hr == S_OK, not SUCCEEDED(hr);
    // positive codes like DXGI_STATUS_MODE_CHANGE_IN_PROGRESS or DXGI_STATUS_OCCLUDED mean not exclusive yet.
    if (static_cast<int32_t>(ctx.rax & 0xFFFFFFFFULL) != S_OK) {
        return;
    }
    if (!g_swapChainFlipModel.load(std::memory_order_acquire)) {
        return;
    }
    if (!ctx.rbx || !ctx.rdi) {
        return;
    }
    uint8_t isFs = 0u;
    if (!ru::seh::SafeReadU8(ctx.rdi + 0x14ULL, isFs) || isFs == 0u) {
        return;
    }
    ru::log::Flush();
    auto rebuildRt = reinterpret_cast<RebuildDefaultRenderTargetFn>(kAddrRebuildDefaultRenderTarget);
    rebuildRt(reinterpret_cast<void*>(ctx.rbx), reinterpret_cast<void*>(ctx.rdi));
    ru::log::Debug("DisplayHub: Executed post-SetFullscreenState(TRUE) ResizeBuffers + RTV rebuild for Flip Model.");
}


void ClaimInitialBootFocusOnOwnerThread(HWND hwnd) noexcept {
    if (g_initialBootFocusDone.load(std::memory_order_acquire) || !hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    if (IsIconic(hwnd)) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    if (GetForegroundWindow() == hwnd) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    const uint32_t attempt = g_initialBootFocusAttempts.fetch_add(1u, std::memory_order_acq_rel) + 1u;

    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);

    bool usedThreadAttach = false;
    if (GetForegroundWindow() != hwnd) {
        const HWND fgHwnd = GetForegroundWindow();
        const DWORD curTid = GetCurrentThreadId();
        const DWORD fgTid = fgHwnd ? GetWindowThreadProcessId(fgHwnd, nullptr) : 0u;
        if (fgHwnd != nullptr && fgTid != 0u && fgTid != curTid && !IsHungAppWindow(fgHwnd)) {
            const bool attached = (AttachThreadInput(curTid, fgTid, TRUE) != FALSE);
            usedThreadAttach = attached;
            BringWindowToTop(hwnd);
            SetForegroundWindow(hwnd);
            SetActiveWindow(hwnd);
            SetFocus(hwnd);
            if (attached) {
                AttachThreadInput(curTid, fgTid, FALSE);
            }
        }
    }

    if (GetForegroundWindow() != hwnd) {
        // Brief z-order nudge for DWM/launcher overlay races, immediately restoring non-topmost state.
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        SetActiveWindow(hwnd);
        SetFocus(hwnd);
    }

    if (GetForegroundWindow() == hwnd) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        ru::log::Info(
            "DisplayHub: Claimed initial foreground focus on boot (HWND=0x%p, attempt=%u, attach=%d).",
            static_cast<void*>(hwnd),
            attempt,
            usedThreadAttach ? 1 : 0);
        return;
    }

    constexpr uint32_t kMaxBootFocusAttempts = 3u;
    if (attempt >= kMaxBootFocusAttempts) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        ru::log::Debug(
            "DisplayHub: Deferred initial focus after %u attempt(s); respecting current foreground window.",
            attempt);
    } else {
        g_nextInitialBootFocusTick.store(GetTickCount64() + 450ULL, std::memory_order_release);
    }
}

void RequestInitialBootFocusIfNeeded(HWND hwnd) noexcept {
    if (g_initialBootFocusDone.load(std::memory_order_acquire) || !hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    if (GetForegroundWindow() == hwnd) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    const ULONGLONG now = GetTickCount64();
    ULONGLONG startTick = g_initialBootFocusStartTick.load(std::memory_order_relaxed);
    if (startTick == 0ULL) {
        if (g_initialBootFocusStartTick.compare_exchange_strong(
                startTick, now, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            startTick = now;
        }
    }

    // Only attempt during the first 3.5s after swapchain creation so later Alt+Tab is never touched.
    if (now - startTick > 3500ULL) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    const ULONGLONG nextTick = g_nextInitialBootFocusTick.load(std::memory_order_acquire);
    if (now < nextTick) {
        return;
    }

    if (!g_pendingInitialBootFocus.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(hwnd, WM_NULL, 0, 0);
    }
}


bool IsGameWindowForeground(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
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

void ClearPendingAsyncWindowPos() noexcept;

bool ComputeFullscreenTaskbarStyles(
    LONG_PTR curStyle,
    LONG_PTR curExStyle,
    bool forceVisible,
    LONG_PTR& outStyle,
    LONG_PTR& outExStyle) noexcept {
    LONG_PTR desiredStyle = curStyle;
    // Match ApplyBorderlessWindow's borderless popup flags: native -Window.BordersEnable 0 creates
    // a bare WS_POPUP (ex=0) without WS_SYSMENU or WS_EX_APPWINDOW, which causes Windows 10/11
    // taskbar and Alt-Tab restore to refuse focus once the fullscreen window is minimized.
    desiredStyle &= ~static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX);
    desiredStyle |= static_cast<LONG_PTR>(WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX);
    if (forceVisible) {
        desiredStyle |= static_cast<LONG_PTR>(WS_VISIBLE);
    }

    LONG_PTR desiredExStyle = curExStyle;
    desiredExStyle &= ~static_cast<LONG_PTR>(
        WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE |
        WS_EX_TOOLWINDOW);
    desiredExStyle |= static_cast<LONG_PTR>(WS_EX_APPWINDOW);

    outStyle   = desiredStyle;
    outExStyle = desiredExStyle;
    return (curStyle != desiredStyle) || (curExStyle != desiredExStyle);
}

void EnsureFullscreenTaskbarStyleOnOwnerThread(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) ||
        g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        return;
    }
    const LONG_PTR curStyle   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR desiredStyle     = 0;
    LONG_PTR desiredExStyle   = 0;
    if (!ComputeFullscreenTaskbarStyles(curStyle, curExStyle, false, desiredStyle, desiredExStyle)) {
        return;
    }
    if (curStyle != desiredStyle) {
        SetWindowLongPtrW(hwnd, GWL_STYLE, desiredStyle);
    }
    if (curExStyle != desiredExStyle) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredExStyle);
    }
    SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void RequestFullscreenTaskbarStyleOnOwnerThread(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }
    g_pendingFullscreenTaskbarStyle.store(true, std::memory_order_release);
    PostMessageW(hwnd, WM_NULL, 0, 0);
}

LRESULT CALLBACK Hooked_GameWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto getOrigProc = [&](bool& outUnicode) noexcept -> WNDPROC {
        AcquireSRWLockShared(&g_wndProcLock);
        WNDPROC proc = (g_subclassedHwnd == hwnd) ? g_origGameWndProc : nullptr;
        outUnicode   = (g_subclassedHwnd == hwnd) ? g_subclassedUnicode : (IsWindowUnicode(hwnd) != FALSE);
        ReleaseSRWLockShared(&g_wndProcLock);
        return proc;
    };

    auto callOrigOrDef = [&](UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
        bool isUnicode = false;
        WNDPROC origProc = getOrigProc(isUnicode);
        if (origProc) {
            return isUnicode ? CallWindowProcW(origProc, hwnd, m, wp, lp)
                             : CallWindowProcA(origProc, hwnd, m, wp, lp);
        }
        return isUnicode ? DefWindowProcW(hwnd, m, wp, lp)
                         : DefWindowProcA(hwnd, m, wp, lp);
    };

    if (HandleNvidiaReflexWindowMessage(msg)) {
        return 0;
    }

    if (msg != WM_NCDESTROY) {
        const ru::events::WndProcResult obs = ru::events::DispatchWndProcObservers(
            hwnd, static_cast<uint32_t>(msg), static_cast<uintptr_t>(wParam), static_cast<intptr_t>(lParam));
        if (obs.handled) {
            return static_cast<LRESULT>(obs.lresult);
        }
    }

    if (g_pendingInitialBootFocus.exchange(false, std::memory_order_acq_rel)) {
        ClaimInitialBootFocusOnOwnerThread(hwnd);
    }

    if (g_pendingFullscreenTaskbarStyle.exchange(false, std::memory_order_acq_rel)) {
        const Config cfg = ru::Config::Get();
        if (cfg.windowMode == WindowMode::Fullscreen &&
            g_installed.load(std::memory_order_acquire) &&
            !g_isSwapChainExclusive.load(std::memory_order_acquire)) {
            EnsureFullscreenTaskbarStyleOnOwnerThread(hwnd);
        }
    }

    if (g_pendingFullscreenMinimize.load(std::memory_order_acquire) &&
        !g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        if (g_pendingFullscreenMinimize.exchange(false, std::memory_order_acq_rel)) {
            const Config cfg = ru::Config::Get();
            if (cfg.windowMode == WindowMode::Fullscreen &&
                g_installed.load(std::memory_order_acquire) &&
                IsWindow(hwnd) &&
                !IsIconic(hwnd) &&
                !IsGameWindowForeground(hwnd)) {
                ClearPendingAsyncWindowPos();
                EnsureFullscreenTaskbarStyleOnOwnerThread(hwnd);
                ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
            }
        }
    }

    switch (msg) {
        case WM_ACTIVATEAPP:
            if (wParam != FALSE) {
                NotifyAntiLag2WindowActive(true);
                g_pendingFullscreenMinimize.store(false, std::memory_order_release);
                g_initialBootFocusDone.store(true, std::memory_order_release);
            } else {
                NotifyAntiLag2WindowActive(false);
                const Config cfg = ru::Config::Get();
                if (cfg.windowMode == WindowMode::Fullscreen &&
                    g_installed.load(std::memory_order_acquire) &&
                    !IsIconic(hwnd)) {
                    g_pendingFullscreenMinimize.store(true, std::memory_order_release);
                    if (!g_isSwapChainExclusive.load(std::memory_order_acquire)) {
                        PostMessageW(hwnd, WM_NULL, 0, 0);
                    }
                }
            }
            break;
        case WM_NCDESTROY: {
            ru::events::DispatchCleanExit();
            WNDPROC origProc = nullptr;
            bool isUnicode = false;
            AcquireSRWLockExclusive(&g_wndProcLock);
            if (g_subclassedHwnd == hwnd) {
                origProc            = g_origGameWndProc;
                isUnicode           = g_subclassedUnicode;
                g_subclassedHwnd    = nullptr;
                g_origGameWndProc   = nullptr;
                g_subclassedUnicode = false;
                NotifyAntiLag2WindowActive(true);
            }
            ReleaseSRWLockExclusive(&g_wndProcLock);
            if (origProc) {
                if (isUnicode) {
                    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
                    return CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
                }
                SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
                return CallWindowProcA(origProc, hwnd, msg, wParam, lParam);
            }
            return (IsWindowUnicode(hwnd) != FALSE)
                       ? DefWindowProcW(hwnd, msg, wParam, lParam)
                       : DefWindowProcA(hwnd, msg, wParam, lParam);
        }
        default:
            break;
    }

    return callOrigOrDef(msg, wParam, lParam);
}

void EnsureGameWindowSubclassed(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    AcquireSRWLockShared(&g_wndProcLock);
    const bool alreadyDone = (g_subclassedHwnd == hwnd && g_origGameWndProc != nullptr);
    ReleaseSRWLockShared(&g_wndProcLock);
    if (alreadyDone) {
        return;
    }

    AcquireSRWLockExclusive(&g_wndProcLock);
    if (g_subclassedHwnd == nullptr && IsWindow(hwnd)) {
        NotifyAntiLag2WindowActive(true);
        const bool isUnicode = (IsWindowUnicode(hwnd) != FALSE);
        const LONG_PTR prev = isUnicode
                                  ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hooked_GameWndProc))
                                  : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hooked_GameWndProc));
        if (prev != 0 && prev != reinterpret_cast<LONG_PTR>(&Hooked_GameWndProc)) {
            g_subclassedHwnd    = hwnd;
            g_origGameWndProc   = reinterpret_cast<WNDPROC>(prev);
            g_subclassedUnicode = isUnicode;
            ru::state::SetGameWindowHwnd(hwnd);
            ru::log::Info(
                "DisplayHub: Subclassed game HWND 0x%p WndProc (%s) for Photo Mode raw mouse input.",
                static_cast<void*>(hwnd),
                isUnicode ? "Unicode" : "ANSI");
        }
    }
    ReleaseSRWLockExclusive(&g_wndProcLock);
}

HWND ReadPrimaryGameHwndSeh() noexcept {
    if (ru::mem::IsMainExecutableRivalsX64()) {
        __try {
            const HWND primary = *reinterpret_cast<HWND const*>(kPrimaryWindowHwndGlobalPtr);
            if (primary != nullptr && IsWindow(primary)) {
                return primary;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return nullptr;
}

HWND ResolveGameWindowHwnd() noexcept {
    const HWND cached = reinterpret_cast<HWND>(g_cachedSwapChainHwnd.load(std::memory_order_relaxed));
    if (cached != nullptr && IsWindow(cached)) {
        return cached;
    }
    return ReadPrimaryGameHwndSeh();
}

bool TryReadGstRenderResolutionSeh(uint32_t& outWidth, uint32_t& outHeight) noexcept {
    outWidth  = 0;
    outHeight = 0;
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return false;
    }

    static constexpr uint8_t kSigGetFloat[16] = {
        0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
        0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
    };

    if (!ru::hooks::VerifyFunctionPdata(kAddrProfileOptionGetFloat, kAddrProfileOptionGetFloatEnd, "ProfileOptionsCategory::getFloat", true) ||
        !ru::mem::IsMemoryReadable(kAddrProfileOptionGetFloat, sizeof(kSigGetFloat)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrProfileOptionGetFloat), kSigGetFloat, sizeof(kSigGetFloat)) != 0) {
        return false;
    }

    // Validate ProfileOptionsManager and GstRender hash-table header BEFORE calling
    // ProfileOptionsCategory::getFloat (acquires CS; SEH unwind skips unlock under /EHs).
    uintptr_t mgr = 0;
    if (!ru::seh::SafeReadPtr(kProfileOptionsMgrGlobalPtr, mgr) ||
        !ru::seh::IsPlausibleAlignedPtr(mgr, 8u)) {
        return false;
    }
    // Category 1 = GstRender (mgr + 1*0x60 + 0x10 = mgr + 0x70, verified @ 0x1402A984A & 0x140984337).
    const uintptr_t gstRenderAddr = mgr + 0x70ULL;
    uintptr_t bucketsPtr = 0;
    uint32_t bucketCount = 0;
    if (!ru::seh::SafeReadPtr(gstRenderAddr + 0x38ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(gstRenderAddr + 0x40ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return false;
    }

    auto getFloat = reinterpret_cast<ProfileOptionGetFloatFn>(kAddrProfileOptionGetFloat);
    void* const gstRenderMap = reinterpret_cast<void*>(gstRenderAddr);
    const float w = getFloat(gstRenderMap, "ResolutionWidth", 0.0f);
    const float h = getFloat(gstRenderMap, "ResolutionHeight", 0.0f);
    if (std::isfinite(w) && std::isfinite(h) && w >= 320.0f && h >= 200.0f && w <= 16384.0f && h <= 16384.0f) {
        outWidth  = static_cast<uint32_t>(std::lround(w));
        outHeight = static_cast<uint32_t>(std::lround(h));
        return true;
    }
    return false;
}

bool SyncDxDisplaySettingsResolutionSeh(uint32_t& ioWidth, uint32_t& ioHeight, bool writeTarget) noexcept {
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return false;
    }
    // Validate SettingsManager and its hash-table header (+0xA8 buckets, +0xB0 bucketCount)
    // BEFORE calling SettingsManager::getContainer (acquires +0x40 CS; SEH unwind skips unlock under /EHs).
    uintptr_t settingsMgr = 0;
    uintptr_t bucketsPtr  = 0;
    uint32_t bucketCount  = 0;
    if (!ru::seh::SafeReadPtr(kSettingsManagerSingleton, settingsMgr) ||
        !ru::seh::IsPlausibleAlignedPtr(settingsMgr, 8u) ||
        !ru::seh::SafeReadPtr(settingsMgr + 0xA8ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(settingsMgr + 0xB0ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return false;
    }

    auto getContainer = reinterpret_cast<SettingsGetContainerFn>(kAddrSettingsGetContainer);
    auto* dxDisp = static_cast<uint8_t*>(
        getContainer(settingsMgr, reinterpret_cast<const fb::TypeInfo*>(kClassInfoDxDisplaySettings)));
    const auto addr = reinterpret_cast<uintptr_t>(dxDisp);
    if (!ru::seh::IsPlausibleAlignedPtr(addr, 8u)) {
        return false;
    }

    // Verified DxDisplaySettings offsets (#209): +0x28 FullscreenHeight, +0x2C FullscreenWidth, +0x72 VSyncEnable.
    if (writeTarget && ioWidth >= 320u && ioHeight >= 200u) {
        const bool okRes = ru::seh::WriteFieldSafeNoProtect<uint32_t>(addr + 0x2CULL, ioWidth) &&
                           ru::seh::WriteFieldSafeNoProtect<uint32_t>(addr + 0x28ULL, ioHeight);
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(addr + 0x72ULL, ru::Config::Get().vsync ? 1u : 0u);
        return okRes;
    }
    uint32_t fsHeight = 0;
    uint32_t fsWidth  = 0;
    if (ru::seh::SafeReadU32(addr + 0x28ULL, fsHeight) &&
        ru::seh::SafeReadU32(addr + 0x2CULL, fsWidth) &&
        fsWidth >= 320u && fsHeight >= 200u && fsWidth <= 16384u && fsHeight <= 16384u) {
        ioWidth  = fsWidth;
        ioHeight = fsHeight;
        return true;
    }
    return false;
}

struct AsyncWindowPosParams {
    HWND hwnd;
    HWND insertAfter;
    LONG_PTR desiredStyle;
    LONG_PTR desiredExStyle;
    int x;
    int y;
    int w;
    int h;
    UINT swpFlags;
    bool skipIfExclusive;
};

SRWLOCK g_windowPosLock = SRWLOCK_INIT;
AsyncWindowPosParams g_pendingWindowPos{};
bool g_hasPendingWindowPos = false;
bool g_windowWorkerActive = false;
PTP_WORK g_windowPosWork = nullptr;
std::atomic<bool> g_shuttingDownWindowWorker{false};

void ClearPendingAsyncWindowPos() noexcept {
    AcquireSRWLockExclusive(&g_windowPosLock);
    g_hasPendingWindowPos = false;
    ReleaseSRWLockExclusive(&g_windowPosLock);
}

VOID CALLBACK ApplyWindowPosWorkCallback(
    PTP_CALLBACK_INSTANCE /*instance*/,
    PVOID /*context*/,
    PTP_WORK /*work*/) {
    for (;;) {
        AsyncWindowPosParams p{};
        AcquireSRWLockExclusive(&g_windowPosLock);
        if (!g_hasPendingWindowPos || g_shuttingDownWindowWorker.load(std::memory_order_acquire)) {
            g_windowWorkerActive = false;
            g_hasPendingWindowPos = false;
            ReleaseSRWLockExclusive(&g_windowPosLock);
            return;
        }
        p = g_pendingWindowPos;
        g_hasPendingWindowPos = false;
        ReleaseSRWLockExclusive(&g_windowPosLock);

        if (p.skipIfExclusive && g_isSwapChainExclusive.load(std::memory_order_acquire)) {
            continue;
        }

        if (p.hwnd && IsWindow(p.hwnd) && !IsIconic(p.hwnd)) {
            const LONG_PTR curStyle = GetWindowLongPtrW(p.hwnd, GWL_STYLE);
            if (curStyle != p.desiredStyle) {
                SetWindowLongPtrW(p.hwnd, GWL_STYLE, p.desiredStyle);
            }

            const LONG_PTR curExStyle = GetWindowLongPtrW(p.hwnd, GWL_EXSTYLE);
            if (curExStyle != p.desiredExStyle) {
                SetWindowLongPtrW(p.hwnd, GWL_EXSTYLE, p.desiredExStyle);
            }

            SetWindowPos(
                p.hwnd,
                p.insertAfter,
                p.x,
                p.y,
                p.w,
                p.h,
                p.swpFlags | SWP_ASYNCWINDOWPOS);
        }
    }
}

void DispatchWindowStyleAndPos(
    HWND hwnd,
    HWND insertAfter,
    LONG_PTR desiredStyle,
    LONG_PTR desiredExStyle,
    int x,
    int y,
    int w,
    int h,
    UINT swpFlags,
    bool skipIfExclusive = false) {
    const LONG_PTR curStyle   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    const DWORD ownerTid = GetWindowThreadProcessId(hwnd, nullptr);
    if (ownerTid == GetCurrentThreadId()) {
        ClearPendingAsyncWindowPos();

        if (skipIfExclusive && g_isSwapChainExclusive.load(std::memory_order_acquire)) {
            return;
        }
        if (curStyle != desiredStyle) {
            SetWindowLongPtrW(hwnd, GWL_STYLE, desiredStyle);
        }
        if (curExStyle != desiredExStyle) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredExStyle);
        }
        SetWindowPos(hwnd, insertAfter, x, y, w, h, swpFlags);
    } else {
        // Never send synchronous cross-thread WM_STYLECHANGED / WM_NCCALCSIZE / WM_SIZE from a DXGI
        // render thread while WinMain may be waiting on an engine/render lock during level transitions.
        // Use a latest-wins SRWLOCK mailbox so back-to-back style/rect updates are never dropped.
        // SubmitThreadpoolWork runs under g_windowPosLock so CloseThreadpoolWork in shutdown can
        // never race an in-flight submit.
        bool fallbackSync = false;
        AcquireSRWLockExclusive(&g_windowPosLock);
        if (!g_shuttingDownWindowWorker.load(std::memory_order_acquire)) {
            g_pendingWindowPos = AsyncWindowPosParams{
                hwnd,
                insertAfter,
                desiredStyle,
                desiredExStyle,
                x,
                y,
                w,
                h,
                swpFlags,
                skipIfExclusive,
            };
            g_hasPendingWindowPos = true;
            if (!g_windowWorkerActive) {
                if (!g_windowPosWork) {
                    g_windowPosWork = CreateThreadpoolWork(&ApplyWindowPosWorkCallback, nullptr, nullptr);
                }
                if (g_windowPosWork) {
                    g_windowWorkerActive = true;
                    SubmitThreadpoolWork(g_windowPosWork);
                } else {
                    g_hasPendingWindowPos = false;
                    fallbackSync = true;
                }
            }
        }
        ReleaseSRWLockExclusive(&g_windowPosLock);

        if (fallbackSync) {
            SetWindowPos(hwnd, insertAfter, x, y, w, h, swpFlags | SWP_ASYNCWINDOWPOS);
        }
    }
}

void GetMonitorBoundsForWindow(HWND hwnd, IDXGIOutput* pTarget, RECT& outMonRect, RECT& outWorkRect) noexcept {
    bool haveRect = false;

    if (pTarget) {
        DXGI_OUTPUT_DESC outDesc{};
        if (SUCCEEDED(pTarget->GetDesc(&outDesc))) {
            outMonRect  = outDesc.DesktopCoordinates;
            outWorkRect = outDesc.DesktopCoordinates;
            haveRect    = true;
        }
    }

    HMONITOR hMon = (hwnd && IsWindow(hwnd))
                        ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        if (!haveRect) {
            outMonRect = mi.rcMonitor;
            haveRect   = true;
        }
        outWorkRect = mi.rcWork;
    } else if (!haveRect) {
        outMonRect  = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        outWorkRect = outMonRect;
    }
}

void ApplyBorderlessWindow(
    HWND hwnd,
    int width,
    int height,
    IDXGIOutput* pTarget,
    bool forceApply = false,
    bool allowActivate = false) {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }

    RECT monRect{};
    RECT workRect{};
    GetMonitorBoundsForWindow(hwnd, pTarget, monRect, workRect);

    const int monW = monRect.right - monRect.left;
    const int monH = monRect.bottom - monRect.top;

    // Cover the full target monitor cleanly (1:1 at native 1440p/4K, scaled cleanly otherwise).
    const int targetW = (monW > 0) ? monW : width;
    const int targetH = (monH > 0) ? monH : height;

    const LONG_PTR curStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR desiredStyle = curStyle;
    // Strip frame/border bits while ensuring WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX so Windows 10/11
    // Alt-Tab and taskbar restore work cleanly (native -Window.BordersEnable 0 omits WS_SYSMENU and
    // WS_EX_APPWINDOW) with zero non-client border pixels (DirectFlip / Independent Flip preserved).
    desiredStyle &= ~static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX);
    desiredStyle |= static_cast<LONG_PTR>(WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX);

    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR desiredExStyle = curExStyle;
    desiredExStyle &= ~static_cast<LONG_PTR>(
        WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE |
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW);
    desiredExStyle |= static_cast<LONG_PTR>(WS_EX_APPWINDOW);

    RECT curRect{};
    const bool haveCurRect = (GetWindowRect(hwnd, &curRect) != FALSE);
    if (!forceApply &&
        haveCurRect &&
        curStyle == desiredStyle &&
        curExStyle == desiredExStyle &&
        curRect.left == monRect.left &&
        curRect.top == monRect.top &&
        (curRect.right - curRect.left) == targetW &&
        (curRect.bottom - curRect.top) == targetH) {
        return;
    }

    const bool needClearTopmost = (curExStyle & static_cast<LONG_PTR>(WS_EX_TOPMOST)) != 0;
    const UINT swpFlags = (allowActivate ? 0u : static_cast<UINT>(SWP_NOACTIVATE)) |
                          ((allowActivate || needClearTopmost) ? 0u : static_cast<UINT>(SWP_NOZORDER)) |
                          SWP_FRAMECHANGED | SWP_SHOWWINDOW;
    DispatchWindowStyleAndPos(
        hwnd,
        HWND_NOTOPMOST,
        desiredStyle,
        desiredExStyle,
        monRect.left,
        monRect.top,
        targetW,
        targetH,
        swpFlags);

    ru::log::Debug(
        "DisplayHub: Applied borderless window rect (%ld,%ld %dx%d, style=0x%08lX->0x%08lX, ex=0x%08lX->0x%08lX) for requested %dx%d.",
        monRect.left, monRect.top, targetW, targetH,
        static_cast<unsigned long>(curStyle), static_cast<unsigned long>(desiredStyle),
        static_cast<unsigned long>(curExStyle), static_cast<unsigned long>(desiredExStyle),
        width, height);
}

void AdjustWindowRectForTargetMonitor(HWND hwnd, RECT& rect, DWORD style, DWORD exStyle) noexcept {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    using AdjustWindowRectExForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    auto adjustForDpi = user32
                            ? reinterpret_cast<AdjustWindowRectExForDpiFn>(
                                  GetProcAddress(user32, "AdjustWindowRectExForDpi"))
                            : nullptr;

    if (adjustForDpi) {
        UINT dpi = 0;

        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (!shcore && !g_triedLoadShcore.exchange(true, std::memory_order_acq_rel)) {
            shcore = LoadLibraryW(L"shcore.dll");
        }
        if (shcore) {
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            auto getDpiForMonitor = reinterpret_cast<GetDpiForMonitorFn>(
                GetProcAddress(shcore, "GetDpiForMonitor"));
            if (getDpiForMonitor) {
                HMONITOR hMon = (hwnd && IsWindow(hwnd))
                                    ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                                    : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
                UINT dpiX = 0;
                UINT dpiY = 0;
                constexpr int kMdtEffectiveDpi = 0;
                if (hMon && SUCCEEDED(getDpiForMonitor(hMon, kMdtEffectiveDpi, &dpiX, &dpiY)) && dpiX > 0U) {
                    dpi = dpiX;
                }
            }
        }

        if (dpi == 0U && user32 && hwnd && IsWindow(hwnd)) {
            using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
            auto getDpiForWindow = reinterpret_cast<GetDpiForWindowFn>(
                GetProcAddress(user32, "GetDpiForWindow"));
            if (getDpiForWindow) {
                const UINT winDpi = getDpiForWindow(hwnd);
                if (winDpi > 0U) {
                    dpi = winDpi;
                }
            }
        }

        if (dpi > 0U && adjustForDpi(&rect, style, FALSE, exStyle, dpi)) {
            return;
        }
    }

    AdjustWindowRectEx(&rect, style, FALSE, exStyle);
}

void ApplyWindowedMode(
    HWND hwnd,
    int clientWidth,
    int clientHeight,
    bool forceApply = false,
    bool allowActivate = false) {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }

    RECT monRect{};
    RECT workRect{};
    GetMonitorBoundsForWindow(hwnd, nullptr, monRect, workRect);

    const int monW = monRect.right - monRect.left;
    const int monH = monRect.bottom - monRect.top;
    const int reqW = (clientWidth >= 320) ? clientWidth : ((monW > 0) ? monW : 1280);
    const int reqH = (clientHeight >= 200) ? clientHeight : ((monH > 0) ? monH : 720);

    const LONG_PTR curStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR desiredStyle = (curStyle & ~static_cast<LONG_PTR>(WS_POPUP)) |
                            static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW | WS_VISIBLE);

    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR desiredExStyle = (curExStyle | static_cast<LONG_PTR>(WS_EX_WINDOWEDGE)) &
                              ~static_cast<LONG_PTR>(WS_EX_TOPMOST);

    RECT adjRect{0, 0, reqW, reqH};
    AdjustWindowRectForTargetMonitor(
        hwnd,
        adjRect,
        static_cast<DWORD>(desiredStyle),
        static_cast<DWORD>(desiredExStyle));
    const int outerW = adjRect.right - adjRect.left;
    const int outerH = adjRect.bottom - adjRect.top;

    const int workW = workRect.right - workRect.left;
    const int workH = workRect.bottom - workRect.top;
    const int posX = (workW > outerW) ? (workRect.left + (workW - outerW) / 2) : workRect.left;
    const int posY = (workH > outerH) ? (workRect.top + (workH - outerH) / 2) : workRect.top;

    RECT curClient{};
    const bool haveCurClient = (GetClientRect(hwnd, &curClient) != FALSE);
    if (!forceApply &&
        haveCurClient &&
        curStyle == desiredStyle &&
        curExStyle == desiredExStyle &&
        (curClient.right - curClient.left) == reqW &&
        (curClient.bottom - curClient.top) == reqH) {
        return;
    }

    const UINT swpFlags = (allowActivate ? 0u : static_cast<UINT>(SWP_NOACTIVATE)) |
                          SWP_FRAMECHANGED | SWP_SHOWWINDOW;
    DispatchWindowStyleAndPos(
        hwnd,
        HWND_NOTOPMOST,
        desiredStyle,
        desiredExStyle,
        posX,
        posY,
        outerW,
        outerH,
        swpFlags);

    ru::log::Info("DisplayHub: Applied centered Windowed mode (%dx%d client, outer %dx%d at %d,%d).",
                  reqW, reqH, outerW, outerH, posX, posY);
}

void __fastcall Hooked_ApplyWindowedMove(int width, int height) {
    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    const HWND hwnd = ResolveGameWindowHwnd();

    if (mode == WindowMode::Borderless) {
        // Prevent Display Apply / 15s Revert (0x14098976D -> 0x14098E650) from shrinking the
        // monitor-covering DirectFlip window to MoveWindow(0, 0, resW, resH) when FullscreenEnabled == 0.
        if (hwnd) {
            ApplyBorderlessWindow(hwnd, width, height, nullptr, false);
        }
        ru::log::Debug("DisplayHub: Blocked vanilla MoveWindow(%d, %d) in Borderless mode.", width, height);
        return;
    }

    if (mode == WindowMode::Windowed && hwnd) {
        ApplyWindowedMode(hwnd, width, height, true);
        return;
    }

    if (*g_applyWindowedMoveHook) {
        g_applyWindowedMoveHook->call<void>(width, height);
    }
}

struct ScopedLowLatencySwapChainTransition {
    explicit ScopedLowLatencySwapChainTransition(IUnknown* pSwapChain) noexcept {
        BeginAntiLag2SwapChainTransition(pSwapChain);
        BeginNvidiaReflexSwapChainTransition();
    }
    ~ScopedLowLatencySwapChainTransition() noexcept {
        EndNvidiaReflexSwapChainTransition();
        EndAntiLag2SwapChainTransition();
    }
    ScopedLowLatencySwapChainTransition(const ScopedLowLatencySwapChainTransition&) = delete;
    ScopedLowLatencySwapChainTransition& operator=(const ScopedLowLatencySwapChainTransition&) = delete;
};

HRESULT STDMETHODCALLTYPE Hooked_SetFullscreenState(
    IDXGISwapChain* pSwapChain,
    BOOL Fullscreen,
    IDXGIOutput* pTarget) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_setFullscreenStateHook)
                   ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, Fullscreen, pTarget)
                   : E_FAIL;
    }

    ScopedLowLatencySwapChainTransition lowLatencyGuard(pSwapChain);

    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    if (mode == WindowMode::Fullscreen) {
        DXGI_SWAP_CHAIN_DESC sd{};
        if (pSwapChain && SUCCEEDED(pSwapChain->GetDesc(&sd)) && sd.OutputWindow) {
            g_cachedSwapChainHwnd.store(reinterpret_cast<uintptr_t>(sd.OutputWindow), std::memory_order_relaxed);
            g_cachedBufferWidth.store(static_cast<int>(sd.BufferDesc.Width), std::memory_order_relaxed);
            g_cachedBufferHeight.store(static_cast<int>(sd.BufferDesc.Height), std::memory_order_relaxed);
        }
        ru::log::Flush();
        const HRESULT hr = (*g_setFullscreenStateHook)
                               ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, Fullscreen, pTarget)
                               : E_FAIL;
        // Match Frostbite's Dx11Screen::setFullscreenStateWorker (0x1405F6073): m_isFullscreen is
        // true iff hr == S_OK when entering, and false iff hr == S_OK when exiting.
        if (Fullscreen != FALSE) {
            if (hr == S_OK) {
                g_isSwapChainExclusive.store(true, std::memory_order_release);
            } else {
                g_isSwapChainExclusive.store(false, std::memory_order_release);
                ru::log::Warn(
                    "DisplayHub: SetFullscreenState(TRUE) returned 0x%08lX; keeping windowed state.",
                    static_cast<unsigned long>(hr));
                ru::log::Flush();
            }
        } else if (hr == S_OK) {
            g_isSwapChainExclusive.store(false, std::memory_order_release);
        }
        return hr;
    }

    if (Fullscreen) {
        // Keep DXGI's real swapchain state honestly windowed in Borderless and Windowed modes
        // (NEVER spoof IDXGISwapChain::GetFullscreenState, which deadlocks dxgi.dll / overlays).
        // Critically, return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE (not S_OK) so:
        //   1) 0x1405F6020 keeps [Dx11Screen+0x14] (m_isFullscreen) == 0, AND
        //   2) Dx11RenderDevice::presentScreens (0x1405ECCA7 -> 0x1405ECD41) immediately runs its native
        //      negative-HRESULT rollback on the same frame: clearing DxDisplaySettings.Fullscreen = 0 and
        //      resizing backbuffer (+0x20/+0x24) + UI safe-rect (+0x44/+0x46) back to GetClientRect(hwnd).
        // Returning S_OK previously set m_isFullscreen = 1 and skipped rollback, leaving m_backbuffer/m_uiSafeRect
        // stuck at FullscreenWidthxHeight (e.g. 1920x1080) inside a 2560x1440 HWND, shrinking all UI to 75%.
        HRESULT exitHr = S_OK;
        if (g_isSwapChainExclusive.load(std::memory_order_acquire) && (*g_setFullscreenStateHook)) {
            exitHr = g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, FALSE, nullptr);
        }
        if (SUCCEEDED(exitHr)) {
            g_isSwapChainExclusive.store(false, std::memory_order_release);
        }
        g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);

        DXGI_SWAP_CHAIN_DESC sd{};
        if (pSwapChain && SUCCEEDED(pSwapChain->GetDesc(&sd)) && sd.OutputWindow) {
            g_cachedSwapChainHwnd.store(reinterpret_cast<uintptr_t>(sd.OutputWindow), std::memory_order_relaxed);
            g_cachedBufferWidth.store(static_cast<int>(sd.BufferDesc.Width), std::memory_order_relaxed);
            g_cachedBufferHeight.store(static_cast<int>(sd.BufferDesc.Height), std::memory_order_relaxed);
            ru::frostbite::ForceRefreshEngineSettings(sd.OutputWindow);
            if (mode == WindowMode::Borderless) {
                ApplyBorderlessWindow(
                    sd.OutputWindow,
                    static_cast<int>(sd.BufferDesc.Width),
                    static_cast<int>(sd.BufferDesc.Height),
                    pTarget,
                    true);
            } else {
                const uint32_t desW = g_desiredWindowedWidth.load(std::memory_order_acquire);
                const uint32_t desH = g_desiredWindowedHeight.load(std::memory_order_acquire);
                const int winW = (desW >= 320u) ? static_cast<int>(desW) : static_cast<int>(sd.BufferDesc.Width);
                const int winH = (desH >= 200u) ? static_cast<int>(desH) : static_cast<int>(sd.BufferDesc.Height);
                ApplyWindowedMode(sd.OutputWindow, winW, winH, true);
            }
        } else {
            ru::frostbite::ForceRefreshEngineSettings(ResolveGameWindowHwnd());
        }
        ru::log::Info(
            "DisplayHub: Rejected SetFullscreenState(TRUE) in %s mode (returning DXGI_ERROR_NOT_CURRENTLY_AVAILABLE; exitHr=0x%08lX).",
            mode == WindowMode::Borderless ? "Borderless" : "Windowed",
            static_cast<unsigned long>(exitHr));
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    const HRESULT hr = (*g_setFullscreenStateHook)
                           ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, FALSE, pTarget)
                           : E_FAIL;
    if (SUCCEEDED(hr)) {
        g_isSwapChainExclusive.store(false, std::memory_order_release);
    }

    const bool pendingFsExit = g_pendingWindowApplyAfterFsExit.load(std::memory_order_acquire);
    if (const HWND hwnd = ResolveGameWindowHwnd()) {
        if (mode == WindowMode::Borderless) {
            ApplyBorderlessWindow(
                hwnd,
                g_cachedBufferWidth.load(std::memory_order_relaxed),
                g_cachedBufferHeight.load(std::memory_order_relaxed),
                pTarget,
                pendingFsExit);
            if (pendingFsExit) {
                g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
                g_fsExitGuardFrames.store(0u, std::memory_order_release);
            }
        } else if (mode == WindowMode::Windowed) {
            const uint32_t desW = g_desiredWindowedWidth.load(std::memory_order_acquire);
            const uint32_t desH = g_desiredWindowedHeight.load(std::memory_order_acquire);
            const int winW = (desW >= 320u) ? static_cast<int>(desW) : g_cachedBufferWidth.load(std::memory_order_relaxed);
            const int winH = (desH >= 200u) ? static_cast<int>(desH) : g_cachedBufferHeight.load(std::memory_order_relaxed);
            ApplyWindowedMode(hwnd, winW, winH, true);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_ResizeBuffers(
    IDXGISwapChain* pSwapChain,
    UINT BufferCount,
    UINT Width,
    UINT Height,
    DXGI_FORMAT NewFormat,
    UINT SwapChainFlags) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_resizeBuffersHook)
                   ? g_resizeBuffersHook->stdcall<HRESULT>(
                         pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags)
                   : E_FAIL;
    }

    ScopedLowLatencySwapChainTransition lowLatencyGuard(pSwapChain);

    // Preserve any swapchain flags added at creation (e.g. DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING),
    // because NFS14.exe's ResizeBuffers worker (0x1405F5469) hardcodes SwapChainFlags = 2
    // (DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) and aborts via fatalError on INVALID_CALL.
    const UINT addedFlags = g_swapChainAddedFlags.load(std::memory_order_acquire);
    const UINT effectiveFlags = SwapChainFlags | addedFlags;
    const HRESULT hr = (*g_resizeBuffersHook)
                           ? g_resizeBuffersHook->stdcall<HRESULT>(
                                 pSwapChain, BufferCount, Width, Height, NewFormat, effectiveFlags)
                           : E_FAIL;
    if (SUCCEEDED(hr) && Width >= 320u && Height >= 200u) {
        g_cachedBufferWidth.store(static_cast<int>(Width), std::memory_order_relaxed);
        g_cachedBufferHeight.store(static_cast<int>(Height), std::memory_order_relaxed);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_ResizeTarget(
    IDXGISwapChain* pSwapChain,
    const DXGI_MODE_DESC* pNewTargetParameters) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_resizeTargetHook)
                   ? g_resizeTargetHook->stdcall<HRESULT>(pSwapChain, pNewTargetParameters)
                   : E_FAIL;
    }

    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    if (mode == WindowMode::Fullscreen) {
        ScopedLowLatencySwapChainTransition lowLatencyGuard(pSwapChain);
        return (*g_resizeTargetHook)
                   ? g_resizeTargetHook->stdcall<HRESULT>(pSwapChain, pNewTargetParameters)
                   : S_OK;
    }

    if (mode == WindowMode::Borderless) {
        if (const HWND hwnd = ResolveGameWindowHwnd()) {
            const int reqW = pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Width) : 0;
            const int reqH = pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Height) : 0;
            ApplyBorderlessWindow(hwnd, reqW, reqH, nullptr);
        }
        return S_OK;
    }

    // WindowMode::Windowed: route through deadlock-free DispatchWindowStyleAndPos instead of
    // g_origResizeTarget (which invokes synchronous cross-thread SetWindowPos from Dx11Render).
    if (const HWND hwnd = ResolveGameWindowHwnd()) {
        const bool consumedExit = g_pendingWindowApplyAfterFsExit.exchange(false, std::memory_order_acq_rel);
        const bool inExitGuard  = (g_fsExitGuardFrames.load(std::memory_order_acquire) > 0u);
        if (consumedExit || inExitGuard) {
            const uint32_t desW = g_desiredWindowedWidth.load(std::memory_order_acquire);
            const uint32_t desH = g_desiredWindowedHeight.load(std::memory_order_acquire);
            const int winW = (desW >= 320u)
                                 ? static_cast<int>(desW)
                                 : (pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Width) : 1280);
            const int winH = (desH >= 200u)
                                 ? static_cast<int>(desH)
                                 : (pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Height) : 720);
            ApplyWindowedMode(hwnd, winW, winH, true);
        } else if (pNewTargetParameters &&
                   pNewTargetParameters->Width >= 320u &&
                   pNewTargetParameters->Height >= 200u) {
            ApplyWindowedMode(
                hwnd,
                static_cast<int>(pNewTargetParameters->Width),
                static_cast<int>(pNewTargetParameters->Height),
                false);
        }
    }
    return S_OK;
}

// Safety net on the Dx11Render thread: in windowed / Borderless / Modern Flip Fullscreen modes,
// UICppScreen::setupViewport (0x14037C8B0) pairs Dx11Screen+0x28/+0x2C (GetClientRect) with
// Dx11Screen+0x44/+0x46 (m_uiSafeRect = m_backbufferWidth/Height). If backbuffer dimensions ever
// drift out of sync with the live client rect without a WM_SIZE, arm [Dx11Screen+0x1A] (m_needResize)
// so Dx11RenderDevice::presentScreens (0x1405ECD88 -> 0x1405F44A0) cleanly resizes on the next frame.
void SyncWindowedDx11ScreenDimensionsSeh(
    IDXGISwapChain* pSwapChain,
    HWND hwnd,
    bool& outTriggeredResize,
    uint32_t& outOldW,
    uint32_t& outOldH,
    uint32_t& outNewW,
    uint32_t& outNewH) noexcept {
    outTriggeredResize = false;
    if (!pSwapChain || !hwnd || !ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }

    __try {
        const uintptr_t dev = *reinterpret_cast<const uintptr_t*>(kDx11RenderDeviceGlobalPtr);
        if (dev < 0x10000ULL || dev > 0x00007FFFFFFEFFFFULL) {
            return;
        }
        const uint32_t screenCount = *reinterpret_cast<const uint32_t*>(dev + 0x30ULL);
        const uintptr_t screens = *reinterpret_cast<const uintptr_t*>(dev + 0x38ULL);
        if (screenCount == 0u || screenCount > 8u ||
            screens < 0x10000ULL || screens > 0x00007FFFFFFEFFFFULL) {
            return;
        }
        for (uint32_t i = 0u; i < screenCount; ++i) {
            auto* scr = reinterpret_cast<uint8_t*>(screens + static_cast<uintptr_t>(i) * 0xF0ULL);
            const auto scrHwnd = *reinterpret_cast<const HWND*>(scr + 0x00ULL);
            const auto scrSwap = *reinterpret_cast<IDXGISwapChain* const*>(scr + 0xB0ULL);
            if (scrHwnd != hwnd || scrSwap != pSwapChain) {
                continue;
            }
            const uint8_t isFs = *reinterpret_cast<const uint8_t*>(scr + 0x14ULL);
            if (isFs != 0u) {
                break;
            }
            const uint32_t bbW  = *reinterpret_cast<const uint32_t*>(scr + 0x20ULL);
            const uint32_t bbH  = *reinterpret_cast<const uint32_t*>(scr + 0x24ULL);
            const uint32_t winW = *reinterpret_cast<const uint32_t*>(scr + 0x28ULL);
            const uint32_t winH = *reinterpret_cast<const uint32_t*>(scr + 0x2CULL);
            if (winW >= 320u && winH >= 200u && winW <= 16384u && winH <= 16384u) {
                if (bbW != winW || bbH != winH) {
                    auto* needResize = reinterpret_cast<uint8_t*>(scr + 0x1AULL);
                    if (*needResize == 0u) {
                        *needResize = 1u;
                        outTriggeredResize = true;
                        outOldW = bbW;
                        outOldH = bbH;
                        outNewW = winW;
                        outNewH = winH;
                    }
                } else {
                    auto* safeX = reinterpret_cast<uint16_t*>(scr + 0x40ULL);
                    auto* safeY = reinterpret_cast<uint16_t*>(scr + 0x42ULL);
                    auto* safeW = reinterpret_cast<uint16_t*>(scr + 0x44ULL);
                    auto* safeH = reinterpret_cast<uint16_t*>(scr + 0x46ULL);
                    const auto targetW = static_cast<uint16_t>(bbW);
                    const auto targetH = static_cast<uint16_t>(bbH);
                    if (*safeX != 0u || *safeY != 0u || *safeW != targetW || *safeH != targetH) {
                        *reinterpret_cast<uint8_t*>(scr + 0x38ULL) = 0u;
                        *safeX = 0u;
                        *safeY = 0u;
                        *safeW = targetW;
                        *safeH = targetH;
                    }
                }
            }
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

HRESULT STDMETHODCALLTYPE Hooked_Present(
    IDXGISwapChain* pSwapChain,
    UINT SyncInterval,
    UINT Flags) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_presentHook)
                   ? g_presentHook->stdcall<HRESULT>(pSwapChain, SyncInterval, Flags)
                   : E_FAIL;
    }

    if (!g_probedFsrCapabilities.load(std::memory_order_acquire) && pSwapChain != nullptr) {
        ID3D11Device* d3d11Dev = nullptr;
        if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d11Dev))) &&
            d3d11Dev != nullptr) {
            StartAsyncProbeFsrDx12Support(d3d11Dev);
            d3d11Dev->Release();
            g_probedFsrCapabilities.store(true, std::memory_order_release);
        }
    }

    const HWND cachedHwnd = reinterpret_cast<HWND>(g_cachedSwapChainHwnd.load(std::memory_order_relaxed));
    if (cachedHwnd != nullptr) {
        EnsureGameWindowSubclassed(cachedHwnd);
        if (!g_initialBootFocusDone.load(std::memory_order_acquire) && (Flags & DXGI_PRESENT_TEST) == 0) {
            RequestInitialBootFocusIfNeeded(cachedHwnd);
        }
    }
    if ((Flags & DXGI_PRESENT_TEST) == 0) {
        ru::diag::NotifyPresentFrame(cachedHwnd);
        ru::events::DispatchPresentFrame();
        if (!g_isSwapChainExclusive.load(std::memory_order_acquire)) {
            uint32_t guard = g_fsExitGuardFrames.load(std::memory_order_relaxed);
            while (guard > 0u) {
                if (g_fsExitGuardFrames.compare_exchange_weak(
                        guard, guard - 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    if (guard == 1u) {
                        g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
                    }
                    break;
                }
            }
        }
    }

    if (ConsumeFsrProbeCompletionDirty()) {
        ru::frostbite::ForceRefreshEngineSettings(cachedHwnd);
    }
    ru::frostbite::RefreshEngineSettings(cachedHwnd);

    const Config cfg = ru::Config::Get();
    if (cfg.windowMode == WindowMode::Fullscreen &&
        !g_isSwapChainExclusive.load(std::memory_order_acquire) &&
        g_pendingFullscreenMinimize.load(std::memory_order_acquire) &&
        cachedHwnd && IsWindow(cachedHwnd) && !IsIconic(cachedHwnd) &&
        !IsGameWindowForeground(cachedHwnd)) {
        // Frostbite's presentScreens (0x1405ECCBD) just exited exclusive fullscreen on focus loss
        // without minimizing (MakeWindowAssociation(hwnd, 7) suppresses DXGI auto-minimize).
        // Wake Hooked_GameWndProc on the window owner thread to minimize cleanly to the taskbar.
        PostMessageW(cachedHwnd, WM_NULL, 0, 0);
    }

    if (cfg.windowMode != WindowMode::Fullscreen &&
        !g_isSwapChainExclusive.load(std::memory_order_acquire) &&
        cachedHwnd && (Flags & DXGI_PRESENT_TEST) == 0 &&
        IsWindow(cachedHwnd) && !IsIconic(cachedHwnd)) {
        bool triggeredResize = false;
        uint32_t oldW = 0u, oldH = 0u, newW = 0u, newH = 0u;
        SyncWindowedDx11ScreenDimensionsSeh(
            pSwapChain, cachedHwnd, triggeredResize, oldW, oldH, newW, newH);
        if (triggeredResize) {
            ru::log::Info(
                "DisplayHub: Armed Dx11Screen resize sync (%ux%u -> %ux%u) to keep backbuffer and UI viewport aligned.",
                oldW, oldH, newW, newH);
        }
    }

    if (cfg.windowMode == WindowMode::Borderless &&
        cachedHwnd && (Flags & DXGI_PRESENT_TEST) == 0) {
        const ULONGLONG now = GetTickCount64();
        ULONGLONG nextTick = g_nextWindowStyleCheckTick.load(std::memory_order_relaxed);
        if (now >= nextTick &&
            g_nextWindowStyleCheckTick.compare_exchange_strong(
                nextTick, now + 1000ULL, std::memory_order_relaxed, std::memory_order_relaxed)) {
            if (IsWindow(cachedHwnd) && !IsIconic(cachedHwnd)) {
                const LONG_PTR style = GetWindowLongPtrW(cachedHwnd, GWL_STYLE);
                if ((style & (WS_CAPTION | WS_THICKFRAME)) != 0) {
                    ApplyBorderlessWindow(
                        cachedHwnd,
                        g_cachedBufferWidth.load(std::memory_order_relaxed),
                        g_cachedBufferHeight.load(std::memory_order_relaxed),
                        nullptr);
                }
            }
        }
    }

    const UINT desiredSyncInterval = cfg.vsync ? 1u : 0u;
    if ((Flags & DXGI_PRESENT_TEST) == 0) {
        if (!g_loggedPresentVsync.exchange(true, std::memory_order_relaxed)) {
            ru::log::Info(
                "DisplayHub: Enforcing VSync=%u (SyncInterval=%u, gameRequested=%u) in IDXGISwapChain::Present.",
                desiredSyncInterval,
                desiredSyncInterval,
                SyncInterval);
        }
        SyncInterval = desiredSyncInterval;
    }

    bool addedTearingFlag = false;
    if (SyncInterval == 0u &&
        (Flags & DXGI_PRESENT_TEST) == 0u &&
        (Flags & DXGI_PRESENT_ALLOW_TEARING) == 0u &&
        g_swapChainAllowTearing.load(std::memory_order_acquire) &&
        !g_isSwapChainExclusive.load(std::memory_order_acquire) &&
        IsGameWindowForeground(cachedHwnd)) {
        Flags |= DXGI_PRESENT_ALLOW_TEARING;
        addedTearingFlag = true;
        if (!g_loggedTearingPresent.exchange(true, std::memory_order_relaxed)) {
            ru::log::Info("DisplayHub: Presenting with DXGI_PRESENT_ALLOW_TEARING (VSync=0, Flip Model).");
        }
    }

    if ((Flags & DXGI_PRESENT_TEST) == 0u) {
        ru::events::DispatchPresentSwapChain(pSwapChain, true);
    }
    SyncAntiLag2StateBeforePresent(pSwapChain);
    const bool markedReflexPresent =
        ((Flags & DXGI_PRESENT_TEST) == 0u) && NotifyNvidiaReflexPresentStart();
    HRESULT hr = (*g_presentHook)
                     ? g_presentHook->stdcall<HRESULT>(pSwapChain, SyncInterval, Flags)
                     : E_FAIL;
    if (addedTearingFlag && hr == DXGI_ERROR_INVALID_CALL && (*g_presentHook)) {
        // Defensive fallback if an OS/Alt+Tab/overlay fullscreen transition desynced g_isSwapChainExclusive.
        if (!g_loggedTearingRetryFallback.exchange(true, std::memory_order_relaxed)) {
            ru::log::Debug("DisplayHub: Present with DXGI_PRESENT_ALLOW_TEARING returned DXGI_ERROR_INVALID_CALL; retrying without tearing.");
        }
        hr = g_presentHook->stdcall<HRESULT>(pSwapChain, SyncInterval, Flags & ~DXGI_PRESENT_ALLOW_TEARING);
    }
    if ((Flags & DXGI_PRESENT_TEST) == 0u) {
        const bool deviceLost =
            (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG);
        if (deviceLost && !g_loggedDeviceRemoved.exchange(true, std::memory_order_acq_rel)) {
            HRESULT reason = S_OK;
            ID3D11Device* dev = nullptr;
            if (pSwapChain && SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
                reason = dev->GetDeviceRemovedReason();
                dev->Release();
            }
            ru::log::Error(
                "DisplayHub: IDXGISwapChain::Present failed with 0x%08lX (DeviceRemovedReason=0x%08lX).",
                static_cast<unsigned long>(hr),
                static_cast<unsigned long>(reason));
        }
        SetAntiLag2PresentOccluded(hr == DXGI_STATUS_OCCLUDED || deviceLost);
    }
    SyncAntiLag2StateAfterPresent(pSwapChain);
    if ((Flags & DXGI_PRESENT_TEST) == 0u) {
        ru::events::DispatchPresentSwapChain(pSwapChain, false);
    }
    if (markedReflexPresent) {
        NotifyNvidiaReflexPresentEnd();
    }
    return hr;
}

void HookSwapChainVtable(IDXGISwapChain* pSwapChain) {
    if (!pSwapChain) {
        return;
    }

    ScopedDxgiHookLock lock;
    if (g_swapChainVtableHooked || !g_installed.load(std::memory_order_acquire)) {
        return;
    }

    auto** vtable = *reinterpret_cast<void***>(pSwapChain);
    if (!vtable) {
        return;
    }

    // Hook Present (slot 8), SetFullscreenState (slot 10), ResizeBuffers (slot 13), and ResizeTarget (slot 14).
    // NEVER hook GetFullscreenState (slot 11): dxgi.dll, IGO64.dll (EA App overlay), and amdxx64.dll
    // query GetFullscreenState internally during Present/ResizeBuffers and lock up when lied to.
    void* presentTarget      = vtable[8];
    void* setFsTarget        = vtable[10];
    void* resizeBuffersSlot13 = vtable[13];
    void* resizeTargetSlot14 = vtable[14];

    bool ok = true;
    ok = InstallInlineHookStartDisabled(presentTarget, reinterpret_cast<void*>(&Hooked_Present), g_presentHook) && ok;
    ok = InstallInlineHookStartDisabled(setFsTarget, reinterpret_cast<void*>(&Hooked_SetFullscreenState), g_setFullscreenStateHook) && ok;
    ok = InstallInlineHookStartDisabled(resizeBuffersSlot13, reinterpret_cast<void*>(&Hooked_ResizeBuffers), g_resizeBuffersHook) && ok;
    ok = InstallInlineHookStartDisabled(resizeTargetSlot14, reinterpret_cast<void*>(&Hooked_ResizeTarget), g_resizeTargetHook) && ok;

    g_swapChainVtableHooked = true;
    if (ok) {
        ru::log::Info("DisplayHub: Hooked IDXGISwapChain (Present/SetFullscreenState/ResizeBuffers/ResizeTarget; honest windowed state).");
    } else {
        ru::log::Warn("DisplayHub: Partial failure hooking IDXGISwapChain vtable slots.");
    }
}

bool QueryDxgiTearingSupport(IDXGIFactory* pFactory) noexcept {
    if (!pFactory) {
        return false;
    }
    IDXGIFactory5* factory5 = nullptr;
    if (FAILED(pFactory->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&factory5))) || !factory5) {
        return false;
    }
    BOOL allowTearing = FALSE;
    const HRESULT hr = factory5->CheckFeatureSupport(
        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
    factory5->Release();
    return SUCCEEDED(hr) && allowTearing != FALSE;
}

void ConfigureDxgiMaxFrameLatency(IUnknown* pDevice) noexcept {
    if (!pDevice) {
        return;
    }
    IDXGIDevice1* dxgiDevice1 = nullptr;
    if (FAILED(pDevice->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDevice1))) || !dxgiDevice1) {
        return;
    }
    // Align DXGI's present queue with Frostbite's RenderAheadLimit=2 instead of Windows' default 3.
    const HRESULT hr = dxgiDevice1->SetMaximumFrameLatency(2u);
    dxgiDevice1->Release();
    if (SUCCEEDED(hr)) {
        ru::log::Info("DisplayHub: Set IDXGIDevice1::SetMaximumFrameLatency(2).");
    } else {
        ru::log::Debug("DisplayHub: IDXGIDevice1::SetMaximumFrameLatency(2) returned hr=0x%08lX.",
                       static_cast<unsigned long>(hr));
    }
}

HRESULT STDMETHODCALLTYPE Hooked_CreateSwapChain(
    IDXGIFactory* pFactory,
    IUnknown* pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain** ppSwapChain) {
    const HWND gamePrimaryHwnd = ReadPrimaryGameHwndSeh();
    const bool matchesGamePrimaryHwnd =
        (pDesc != nullptr && pDesc->OutputWindow != nullptr &&
         gamePrimaryHwnd != nullptr && pDesc->OutputWindow == gamePrimaryHwnd);
    const HWND existingHwnd = reinterpret_cast<HWND>(g_cachedSwapChainHwnd.load(std::memory_order_acquire));
    const bool hasValidExistingHwnd = (existingHwnd != nullptr && IsWindow(existingHwnd) != FALSE);
    const bool isExplicitSmallProbe =
        (pDesc != nullptr) &&
        ((pDesc->BufferDesc.Width > 0u && pDesc->BufferDesc.Width < 320u) ||
         (pDesc->BufferDesc.Height > 0u && pDesc->BufferDesc.Height < 200u));
    const bool isDifferentHwnd =
        (pDesc != nullptr && pDesc->OutputWindow != nullptr) &&
        ((gamePrimaryHwnd != nullptr && pDesc->OutputWindow != gamePrimaryHwnd) ||
         (hasValidExistingHwnd && pDesc->OutputWindow != existingHwnd));
    const bool isDummyOrSecondary =
        (pDesc == nullptr) ||
        (!matchesGamePrimaryHwnd && (isExplicitSmallProbe || isDifferentHwnd));
    if (isDummyOrSecondary) {
        if (pDesc != nullptr) {
            ru::log::Debug(
                "DisplayHub: Passing through secondary/dummy swapchain creation (%ux%u, hwnd=0x%llX).",
                pDesc->BufferDesc.Width,
                pDesc->BufferDesc.Height,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pDesc->OutputWindow)));
        }
        return (*g_createSwapChainHook)
                   ? g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, pDesc, ppSwapChain)
                   : E_FAIL;
    }

    HRESULT hr = E_FAIL;
    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;

    {
        DXGI_SWAP_CHAIN_DESC localDesc = *pDesc;
        const bool wasExclusive = !localDesc.Windowed;

        if (mode != WindowMode::Fullscreen) {
            // Keep DXGI windowed in Borderless and Windowed modes.
            localDesc.Windowed = TRUE;

            const bool initialBootActivate = !g_initialBootFocusDone.load(std::memory_order_acquire);
            if (mode == WindowMode::Borderless) {
                ApplyBorderlessWindow(
                    localDesc.OutputWindow,
                    static_cast<int>(localDesc.BufferDesc.Width),
                    static_cast<int>(localDesc.BufferDesc.Height),
                    nullptr,
                    false,
                    initialBootActivate);
            } else {
                ApplyWindowedMode(
                    localDesc.OutputWindow,
                    static_cast<int>(localDesc.BufferDesc.Width),
                    static_cast<int>(localDesc.BufferDesc.Height),
                    false,
                    initialBootActivate);
            }
        }

        // Upgrade legacy BitBlt DISCARD swapchains to DXGI_SWAP_EFFECT_FLIP_DISCARD (+ ALLOW_TEARING
        // when supported) for Independent Flip / DWM bypass and lower latency. Keep BufferCount=3
        // (TripleBufferingEnable=1) intact so Flip Model never stalls against scanout under RenderAheadLimit=2.
        const bool wantFlipModel = cfg.useFlipModel;
        const bool canTryFlip =
            wantFlipModel &&
            localDesc.Windowed != FALSE &&
            localDesc.SampleDesc.Count <= 1u &&
            localDesc.BufferCount >= 2u &&
            (localDesc.SwapEffect == DXGI_SWAP_EFFECT_DISCARD ||
             localDesc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL);
        const bool tearingSupported =
            canTryFlip && (mode != WindowMode::Fullscreen) && QueryDxgiTearingSupport(pFactory);

        bool usedFlipModel = false;
        bool usedAllowTearing = false;
        UINT acceptedAddedFlags = 0u;

        if (*g_createSwapChainHook) {
            if (canTryFlip) {
                DXGI_SWAP_CHAIN_DESC flipDesc = localDesc;
                flipDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                if (tearingSupported) {
                    flipDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                }

                hr = g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, &flipDesc, ppSwapChain);
                if (SUCCEEDED(hr)) {
                    usedFlipModel = true;
                    usedAllowTearing = tearingSupported;
                    acceptedAddedFlags = tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
                } else if (tearingSupported) {
                    ru::log::Debug(
                        "DisplayHub: FLIP_DISCARD+ALLOW_TEARING CreateSwapChain failed (hr=0x%08lX); retrying FLIP_DISCARD without ALLOW_TEARING.",
                        static_cast<unsigned long>(hr));
                    flipDesc.Flags = localDesc.Flags;
                    hr = g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, &flipDesc, ppSwapChain);
                    if (SUCCEEDED(hr)) {
                        usedFlipModel = true;
                    }
                }
            }

            if (FAILED(hr)) {
                if (canTryFlip) {
                    ru::log::Warn(
                        "DisplayHub: FLIP_DISCARD CreateSwapChain failed (hr=0x%08lX); falling back to legacy swap effect.",
                        static_cast<unsigned long>(hr));
                }
                hr = g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, &localDesc, ppSwapChain);
            }
        }

        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            g_primarySwapChain.store(*ppSwapChain, std::memory_order_release);
            g_swapChainFlipModel.store(usedFlipModel, std::memory_order_release);
            g_swapChainAllowTearing.store(usedAllowTearing, std::memory_order_release);
            g_swapChainAddedFlags.store(acceptedAddedFlags, std::memory_order_release);
            g_loggedTearingPresent.store(false, std::memory_order_relaxed);
            g_loggedTearingRetryFallback.store(false, std::memory_order_relaxed);
            g_isSwapChainExclusive.store(
                mode == WindowMode::Fullscreen && localDesc.Windowed == FALSE,
                std::memory_order_release);

            ConfigureDxgiMaxFrameLatency(pDevice);
            if (pDevice != nullptr) {
                ID3D11Device* d3d11Dev = nullptr;
                if (SUCCEEDED(pDevice->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d11Dev))) &&
                    d3d11Dev != nullptr) {
                    StartAsyncProbeFsrDx12Support(d3d11Dev);
                    d3d11Dev->Release();
                    g_probedFsrCapabilities.store(true, std::memory_order_release);
                }
            }
            const bool lowLatencyReady = TryInitAntiLag2(pDevice) || TryInitNvidiaReflex(pDevice);
            if (lowLatencyReady) {
                ru::frostbite::ForceRefreshEngineSettings(localDesc.OutputWindow);
            }

            const char* modeLabel = (mode == WindowMode::Borderless)
                                        ? "borderless windowed"
                                        : (mode == WindowMode::Windowed ? "windowed" : "fullscreen");
            ru::log::Info(
                "DisplayHub: Created %s swapchain (%ux%u, buffers=%u, swapEffect=%s, tearing=%d, gameRequestedWindowed=%d).",
                modeLabel,
                localDesc.BufferDesc.Width,
                localDesc.BufferDesc.Height,
                localDesc.BufferCount,
                usedFlipModel ? "FLIP_DISCARD" : "DISCARD",
                usedAllowTearing ? 1 : 0,
                wasExclusive ? 0 : 1);
        }
    }

    if (pDesc->OutputWindow) {
        g_cachedSwapChainHwnd.store(reinterpret_cast<uintptr_t>(pDesc->OutputWindow), std::memory_order_release);
        if (pDesc->BufferDesc.Width >= 320u && pDesc->BufferDesc.Height >= 200u) {
            g_cachedBufferWidth.store(static_cast<int>(pDesc->BufferDesc.Width), std::memory_order_relaxed);
            g_cachedBufferHeight.store(static_cast<int>(pDesc->BufferDesc.Height), std::memory_order_relaxed);
        }
        EnsureGameWindowSubclassed(pDesc->OutputWindow);
        if (SUCCEEDED(hr) && mode == WindowMode::Fullscreen) {
            RequestFullscreenTaskbarStyleOnOwnerThread(pDesc->OutputWindow);
        }
        if (SUCCEEDED(hr) && !g_initialBootFocusDone.load(std::memory_order_acquire)) {
            RequestInitialBootFocusIfNeeded(pDesc->OutputWindow);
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
    ScopedDxgiHookLock lock;
    if (g_factoryVtableHooked || !g_installed.load(std::memory_order_acquire)) {
        return;
    }

    auto** vtable = *reinterpret_cast<void***>(pFactory);
    if (!vtable) {
        return;
    }

    void* createSwapChainTarget = vtable[10];
    if (InstallInlineHookStartDisabled(
            createSwapChainTarget, reinterpret_cast<void*>(&Hooked_CreateSwapChain), g_createSwapChainHook)) {
        g_factoryVtableHooked = true;
        ru::log::Info("DisplayHub: Hooked IDXGIFactory::CreateSwapChain.");
    } else {
        ru::log::Warn("DisplayHub: Failed to hook IDXGIFactory::CreateSwapChain.");
    }
}

HRESULT WINAPI Hooked_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    const HRESULT hr = (*g_createDXGIFactoryHook)
                           ? g_createDXGIFactoryHook->stdcall<HRESULT>(riid, ppFactory)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryVtable(*ppFactory);
    }
    return hr;
}

HRESULT WINAPI Hooked_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    const HRESULT hr = (*g_createDXGIFactory1Hook)
                           ? g_createDXGIFactory1Hook->stdcall<HRESULT>(riid, ppFactory)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryVtable(*ppFactory);
    }
    return hr;
}

} // namespace

void ApplyEarlyDpiFix() {
    // Safe to call from DllMain: never invokes LoadLibraryW.
    ApplyDpiFixInternal(false);
}


void InstallDisplayHub() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    g_shuttingDownWindowWorker.store(false, std::memory_order_release);

    if (!g_dpiFixApplied.load(std::memory_order_acquire)) {
        ApplyDpiFixInternal(true);
    }

    // Always hook DXGI factory creation so IDXGISwapChain::Present enforces VSync,
    // SettingsManager sync, and live WindowMode switching regardless of startup mode.
    {
        if (CreateApiHook(
                L"dxgi.dll",
                "CreateDXGIFactory",
                reinterpret_cast<void*>(&Hooked_CreateDXGIFactory),
                g_createDXGIFactoryHook,
                true)) {
            ru::log::Info("DisplayHub: Hooked dxgi.dll!CreateDXGIFactory.");
        } else {
            ru::log::Warn("DisplayHub: Failed to hook dxgi.dll!CreateDXGIFactory.");
        }

        if (CreateApiHook(
                L"dxgi.dll",
                "CreateDXGIFactory1",
                reinterpret_cast<void*>(&Hooked_CreateDXGIFactory1),
                g_createDXGIFactory1Hook,
                true)) {
            ru::log::Info("DisplayHub: Hooked dxgi.dll!CreateDXGIFactory1.");
        } else {
            ru::log::Warn("DisplayHub: Failed to hook dxgi.dll!CreateDXGIFactory1.");
        }
    }

    // Hook 0x14098E650 (vanilla Display Apply / Revert MoveWindow helper) so Borderless windows
    // are never shrunk to (0, 0, resW, resH) when FullscreenEnabled == 0.
    if (!g_windowedMoveHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigApplyWindowedMove[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C,
            0x24, 0x20, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83,
        };
        if (ru::hooks::VerifyFunctionPdata(kAddrApplyWindowedMove, kAddrApplyWindowedMoveEnd, "ApplyWindowedMove", true) &&
            ru::mem::IsMemoryReadable(kAddrApplyWindowedMove, sizeof(kSigApplyWindowedMove)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrApplyWindowedMove),
                kSigApplyWindowedMove,
                sizeof(kSigApplyWindowedMove)) == 0) {
            if (InstallInlineHookStartDisabled(
                    reinterpret_cast<void*>(kAddrApplyWindowedMove),
                    reinterpret_cast<void*>(&Hooked_ApplyWindowedMove),
                    g_applyWindowedMoveHook)) {
                g_windowedMoveHooked = true;
                ru::log::Info("DisplayHub: Hooked vanilla windowed MoveWindow helper at 0x%llX.",
                              static_cast<unsigned long long>(kAddrApplyWindowedMove));
            } else {
                ru::log::Warn("DisplayHub: Failed to hook MoveWindow helper at 0x%llX.",
                              static_cast<unsigned long long>(kAddrApplyWindowedMove));
            }
        } else {
            ru::log::Warn("DisplayHub: .pdata or prologue mismatch at 0x%llX; skipping MoveWindow guard.",
                          static_cast<unsigned long long>(kAddrApplyWindowedMove));
        }
    }

    // Hook presentScreens post-SetFullscreenState(TRUE) check sites (0x1405ECCA5 & 0x1405ECC56)
    // so Flip Model swapchains execute 0x1405F44A0 (ResizeBuffers + RTV rebuild) immediately after
    // entering true exclusive fullscreen (preventing permanent frozen frame on Alt-Tab refocus).
    if (!g_postEnterFsHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigPostEnterFs[8] = {
            0x85, 0xC0, 0x0F, 0x89, 0xAA, 0x00, 0x00, 0x00,
        };
        static constexpr uint8_t kSigPostMonitorSwitchFs[8] = {
            0x85, 0xC0, 0x0F, 0x89, 0x35, 0x01, 0x00, 0x00,
        };
        const bool pdataOk =
            ru::hooks::VerifyFunctionPdata(kAddrPresentScreens, kAddrPresentScreensEnd, "presentScreens", true) &&
            ru::hooks::VerifyFunctionPdata(
                kAddrRebuildDefaultRenderTarget, kAddrRebuildDefaultRenderTargetEnd, "rebuildDefaultRenderTarget", true);
        const bool sig1Ok =
            ru::mem::IsMemoryReadable(kAddrPostEnterFsCheck, sizeof(kSigPostEnterFs)) &&
            std::memcmp(reinterpret_cast<const void*>(kAddrPostEnterFsCheck), kSigPostEnterFs, sizeof(kSigPostEnterFs)) == 0;
        const bool sig2Ok =
            ru::mem::IsMemoryReadable(kAddrPostMonitorSwitchFsCheck, sizeof(kSigPostMonitorSwitchFs)) &&
            std::memcmp(reinterpret_cast<const void*>(kAddrPostMonitorSwitchFsCheck), kSigPostMonitorSwitchFs, sizeof(kSigPostMonitorSwitchFs)) == 0;
        if (pdataOk && sig1Ok) {
            const bool ok = ru::hooks::InstallMidHook(
                g_postEnterFsMidHook,
                kAddrPostEnterFsCheck,
                &OnPostEnterFullscreenMid,
                "Dx11RenderDevice::presentScreens(postEnterFs)");
            if (ok) {
                g_postEnterFsHooked = true;
            }
            bool ok2 = false;
            if (ok && sig2Ok) {
                ok2 = ru::hooks::InstallMidHook(
                    g_postMonitorSwitchFsMidHook,
                    kAddrPostMonitorSwitchFsCheck,
                    &OnPostEnterFullscreenMid,
                    "Dx11RenderDevice::presentScreens(postMonitorSwitchFs)");
            }
            if (ok) {
                ru::log::Info("DisplayHub: Armed post-SetFullscreenState(TRUE) Flip Model ResizeBuffers hooks (enter=1, monSwitch=%d).",
                              ok2 ? 1 : 0);
            } else {
                ru::log::Warn("DisplayHub: Failed to arm post-SetFullscreenState(TRUE) mid-hook at 0x%llX.",
                              static_cast<unsigned long long>(kAddrPostEnterFsCheck));
            }
        } else {
            ru::log::Warn("DisplayHub: .pdata or signature mismatch at 0x%llX; skipping post-SetFullscreenState ResizeBuffers hook.",
                          static_cast<unsigned long long>(kAddrPostEnterFsCheck));
        }
    }
}

void ApplyWindowAndVSyncConfig(uint32_t targetWidth, uint32_t targetHeight) {
    g_loggedPresentVsync.store(false, std::memory_order_relaxed);

    const Config cfg = ru::Config::Get();
    const HWND hwnd = ResolveGameWindowHwnd();

    uint32_t resW = (targetWidth >= 320u && targetWidth <= 16384u) ? targetWidth : 0u;
    uint32_t resH = (targetHeight >= 200u && targetHeight <= 16384u) ? targetHeight : 0u;

    if (resW == 0u || resH == 0u) {
        uint32_t gstW = 0u;
        uint32_t gstH = 0u;
        if (TryReadGstRenderResolutionSeh(gstW, gstH)) {
            resW = gstW;
            resH = gstH;
        }
    }
    if (resW == 0u || resH == 0u) {
        uint32_t dxW = 0u;
        uint32_t dxH = 0u;
        if (SyncDxDisplaySettingsResolutionSeh(dxW, dxH, false)) {
            resW = dxW;
            resH = dxH;
        }
    }
    if (resW == 0u || resH == 0u) {
        const int bufW = g_cachedBufferWidth.load(std::memory_order_relaxed);
        const int bufH = g_cachedBufferHeight.load(std::memory_order_relaxed);
        if (bufW >= 320 && bufH >= 200) {
            resW = static_cast<uint32_t>(bufW);
            resH = static_cast<uint32_t>(bufH);
        } else {
            RECT monRect{};
            RECT workRect{};
            GetMonitorBoundsForWindow(hwnd, nullptr, monRect, workRect);
            resW = static_cast<uint32_t>(std::max<LONG>(1280, monRect.right - monRect.left));
            resH = static_cast<uint32_t>(std::max<LONG>(720, monRect.bottom - monRect.top));
        }
    }

    g_desiredWindowedWidth.store(resW, std::memory_order_release);
    g_desiredWindowedHeight.store(resH, std::memory_order_release);

    uint32_t syncW = resW;
    uint32_t syncH = resH;
    (void)SyncDxDisplaySettingsResolutionSeh(syncW, syncH, true);

    if (!hwnd) {
        ru::frostbite::RequestImmediateSettingsSync();
        return;
    }

    const bool wasExclusive = g_isSwapChainExclusive.load(std::memory_order_acquire);

    if (cfg.windowMode == WindowMode::Windowed) {
        g_pendingFullscreenMinimize.store(false, std::memory_order_release);
        g_pendingFullscreenTaskbarStyle.store(false, std::memory_order_release);
        ru::frostbite::RequestImmediateSettingsSync();
        if (wasExclusive) {
            // Let Frostbite's Dx11Render thread (0x1405ECCCB) exit exclusive fullscreen cleanly
            // so [Dx11Screen+0x14] stays in sync; Hooked_SetFullscreenState / Hooked_ResizeTarget
            // immediately apply ApplyWindowedMode(hwnd, resW, resH, true).
            g_fsExitGuardFrames.store(2u, std::memory_order_release);
            g_pendingWindowApplyAfterFsExit.store(true, std::memory_order_release);
        } else {
            g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
            g_fsExitGuardFrames.store(0u, std::memory_order_release);
            ApplyWindowedMode(hwnd, static_cast<int>(resW), static_cast<int>(resH), true);
        }
        return;
    }

    if (cfg.windowMode == WindowMode::Borderless) {
        g_pendingFullscreenMinimize.store(false, std::memory_order_release);
        g_pendingFullscreenTaskbarStyle.store(false, std::memory_order_release);
        ru::frostbite::RequestImmediateSettingsSync();
        if (wasExclusive) {
            // Let Frostbite's Dx11Render thread (0x1405ECCCB) exit exclusive fullscreen cleanly
            // so [Dx11Screen+0x14] stays in sync; Hooked_SetFullscreenState immediately applies
            // ApplyBorderlessWindow(hwnd, resW, resH, nullptr, true).
            g_fsExitGuardFrames.store(2u, std::memory_order_release);
            g_pendingWindowApplyAfterFsExit.store(true, std::memory_order_release);
        } else {
            g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
            g_fsExitGuardFrames.store(0u, std::memory_order_release);
            ApplyBorderlessWindow(hwnd, static_cast<int>(resW), static_cast<int>(resH), nullptr, true);
        }
        return;
    }

    // True Exclusive Fullscreen (hardware mode switching): stage resolution and strip window
    // borders synchronously BEFORE signaling DxDisplaySettings.Fullscreen (+0x71) == 1 so
    // Dx11Render never starts ResizeTarget/SetFullscreenState against stale dimensions or a
    // racing threadpool SetWindowPos.
    ClearPendingAsyncWindowPos();
    g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
    g_pendingFullscreenTaskbarStyle.store(false, std::memory_order_release);
    g_fsExitGuardFrames.store(0u, std::memory_order_release);
    if (!wasExclusive && !IsIconic(hwnd)) {
        if (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) {
            RECT monRect{};
            RECT workRect{};
            GetMonitorBoundsForWindow(hwnd, nullptr, monRect, workRect);
            const int monW = std::max<int>(static_cast<int>(resW), monRect.right - monRect.left);
            const int monH = std::max<int>(static_cast<int>(resH), monRect.bottom - monRect.top);

            const LONG_PTR curStyle   = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            LONG_PTR desiredStyle     = 0;
            LONG_PTR desiredExStyle   = 0;
            (void)ComputeFullscreenTaskbarStyles(curStyle, curExStyle, true, desiredStyle, desiredExStyle);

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
                monW,
                monH,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        } else {
            RequestFullscreenTaskbarStyleOnOwnerThread(hwnd);
        }
    }
    ru::log::Info("DisplayHub: Staged Exclusive Fullscreen (%ux%u) for Dx11Render transition.", resW, resH);
    ru::log::Flush();
    ru::frostbite::RequestImmediateSettingsSync();
}

} // namespace ru::display
