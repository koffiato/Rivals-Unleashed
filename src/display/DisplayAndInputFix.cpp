// SPDX-License-Identifier: MIT
#include "display/DisplayAndInputFix.h"
#include "display/AntiLag2.h"
#include "display/NvidiaReflex.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HangDebugger.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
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
// 2. Live 3-Way Window Mode (Windowed / Borderless / Fullscreen) & DXGI Hooks
// ---------------------------------------------------------------------------

constexpr uintptr_t kPrimaryWindowHwndGlobalPtr = 0x1419F6108ULL;
constexpr uintptr_t kProfileOptionsMgrGlobalPtr = 0x141D043A8ULL;
constexpr uintptr_t kSettingsManagerSingleton   = 0x141CACD28ULL;
constexpr uintptr_t kDx11RenderDeviceGlobalPtr  = 0x141D37490ULL;
constexpr uintptr_t kAddrSettingsGetContainer   = 0x14016FAC0ULL;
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

// Win32RawKeyboard (vtable 0x141453670, ctor 0x140340EA0, WndProc 0x14034D4F0):
// NFS14.exe reads PC keyboard input via WM_INPUT (RIM_TYPEKEYBOARD) into [self + 0x1A8],
// and vt[1] (0x14034A7B0, 51B leaf routine bounded by 0xCC at 0x14034A7AF / 0x14034A7E3)
// latches [self + 0x1A8] -> [self + 0xA8] when pollOnly (r8b) == 0 on Client::updateInput
// (30 Hz while driving; bit 0 = held, bit 1 = wentDown, bit 2 = wentUp).
constexpr uintptr_t kVtableWin32RawKeyboard   = 0x141453670ULL;
constexpr uintptr_t kAddrRawKeyboardUpdate    = 0x14034A7B0ULL;
constexpr uintptr_t kAddrRawKeyboardUpdateEnd = 0x14034A7E3ULL;

// Win32RawKeyboard::wndProc (.pdata 0x14034D4F0..0x14034D8C9):
// Key-up writes `pending[dik] = 4`, wiping bit 1 (wentDown) on taps shorter than 1 sample interval.
constexpr uintptr_t kAddrRawKbWndProcStart      = 0x14034D4F0ULL;
constexpr uintptr_t kAddrRawKbWndProcEnd        = 0x14034D8C9ULL;
constexpr uintptr_t kAddrRawKbKeyUpPauseSite    = 0x14034D74DULL; // mov byte [rbx+0x26D], 4 (7B)
constexpr uintptr_t kAddrRawKbKeyUpPauseResume  = 0x14034D754ULL; // jmp 0x14034D796
constexpr uintptr_t kAddrRawKbKeyUpSite         = 0x14034D78EULL; // mov byte [rdx+rbx+0x1A8], 4 (8B)
constexpr uintptr_t kAddrRawKbKeyUpResume       = 0x14034D796ULL; // mov r8, [rbp-0x48]

// Win32RawMouse::wndProc (.pdata 0x14034D91E..0x14034E276):
// Contiguous 5-button up/down block (0x14034DA8D..0x14034DB0A) uses the same `mov [rsi+0x10C+i], 4` bug.
constexpr uintptr_t kAddrRawMouseWndProcStart   = 0x14034D91EULL;
constexpr uintptr_t kAddrRawMouseWndProcEnd     = 0x14034E276ULL;
constexpr uintptr_t kAddrRawMouseButtonsSite    = 0x14034DA8DULL; // movzx eax, byte [rbp-0x15]
constexpr uintptr_t kAddrRawMouseButtonsResume  = 0x14034DB0AULL; // mov ecx, 0x400 (wheel test; expects ax = usButtonFlags)

// XInputPad::isConnected (.pdata 0x140347B90..0x140347BFA):
// Polls XInputGetCapabilities on every disconnected slot unconditionally and re-polls
// XInputGetCapabilities on already-connected slots on every call.
constexpr uintptr_t kAddrXInputPadIsConnected    = 0x140347B90ULL;
constexpr uintptr_t kAddrXInputPadIsConnectedEnd = 0x140347BFAULL;

// XInputPad::read (chained .pdata entry chunk 0x14034A510..0x14034A571):
// Divides 1.0f / dt without guarding dt > 0, turning dt == 0 into NaN -> sticks clamped to -32768.
// Also unconditionally polls XInputGetCapabilities when [this+0x0C] == 0.
constexpr uintptr_t kAddrXInputPadRead          = 0x14034A510ULL;
constexpr uintptr_t kAddrXInputPadReadEnd       = 0x14034A571ULL;

constexpr uint64_t kXInputDisconnectedBackoffMs = 2000ULL;

// UICppScreen::setupViewport (chained .pdata chunk 0x14037CA54..0x14037CBC6):
// ScaleUpAndKeepAspectRatio branch at 0x14037CAA2 checks W > H instead of W > layoutW, clobbers
// layoutW (xmm1), and divides W / H (aspect ratio) instead of W / layoutW, shrinking UI at 4K
// (2160x1215 virtual instead of 1920x1080) and clipping 6.25%-10% horizontally on 16:10 displays.
constexpr uintptr_t kAddrUICppScreenSetupChunkStart = 0x14037CA54ULL;
constexpr uintptr_t kAddrUICppScreenSetupChunkEnd   = 0x14037CBC6ULL;
constexpr uintptr_t kAddrUICppScreenSetupSite       = 0x14037CAA2ULL;
constexpr uintptr_t kAddrUICppScreenSetupResume     = 0x14037CAD1ULL;

// WorldRenderer::prepareView (.pdata 0x1406CA210..0x1406CD418):
// Allocates m_uiFullResOverlayRts (color-only RGBA8_UNORM, hasDepth=0) using scaled internal
// dimensions ([rbx+0x329B0]/[rbx+0x329B4]) instead of native display dimensions, causing the
// Scaleform HUD to scale with ResolutionScale (UI-05).
constexpr uintptr_t kAddrPrepareViewStart             = 0x1406CA210ULL;
constexpr uintptr_t kAddrPrepareViewEnd               = 0x1406CD418ULL;
constexpr uintptr_t kAddrPrepareViewHudOverlayRtSite  = 0x1406CD2A6ULL;

// PostProcessSystem::drawTonemap (.pdata 0x1405CE8B0..0x1405CF21A):
// Chromostereopsis CA divides raw pixel offset ([rbx+0x98]) by W_int ([rdi+0x10] = 1/W_int) into
// cb0[33].y (swizzled .yyyy by all 96 Combine shaders), weakening CA by 50% at 4K and halving CA
// on 200% SSAA Photo Mode captures relative to live preview.
constexpr uintptr_t kAddrDrawTonemapStart           = 0x1405CE8B0ULL;
constexpr uintptr_t kAddrDrawTonemapEnd             = 0x1405CF21AULL;
constexpr uintptr_t kAddrDrawTonemapCaSite          = 0x1405CEC36ULL;

// Scaleform GFxFontCacheManager 4K glyph cache upgrade (NFS-MH-02):
// UIScaleformRenderer::initLoaderStates (.pdata 0x140660410..0x14066068E) hardcodes a 720p/1080p
// glyph atlas (1024x2048, MaxNumTextures=1, MaxSlotHeight=92, TexUpd=256x512, MaxRasterScale=1.0f,
// MaxVectorCacheSize=512). At 4K, large HUD glyphs (speedometer, headlines) exceed the 86px usable
// slot height and fall back to dynamic per-frame tessellation or thrash the single atlas texture.
constexpr uintptr_t kAddrScaleformInitLoaderStates    = 0x140660410ULL;
constexpr uintptr_t kAddrScaleformInitLoaderStatesEnd = 0x14066068EULL;
constexpr uintptr_t kAddrScaleformMaxRasterMovSite    = 0x140660637ULL; // C7 41 38 00 00 80 3F (1.0f)
constexpr uintptr_t kAddrScaleformMaxRasterImmSite    = 0x14066063AULL; // 00 00 80 3F -> 00 00 A0 3F (1.25f)
constexpr uintptr_t kAddrScaleformSetTexConfig        = 0x140BD6850ULL;
constexpr uintptr_t kAddrScaleformSetTexConfigEnd     = 0x140BD694DULL;

constexpr uint8_t kExpectedScaleformMaxRasterImm[4] = { 0x00, 0x00, 0x80, 0x3F }; // 1.0f
constexpr uint8_t kPatchedScaleformMaxRasterImm[4]  = { 0x00, 0x00, 0xA0, 0x3F }; // 1.25f

struct ScaleformFontTexConfig {
    uint32_t textureWidth;
    uint32_t textureHeight;
    uint32_t maxNumTextures;
    uint32_t maxSlotHeight;
    uint32_t slotPadding;
    uint32_t texUpdWidth;
    uint32_t texUpdHeight;
};
static_assert(sizeof(ScaleformFontTexConfig) == 28);

using CreateDXGIFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, UINT, UINT);
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain*, const DXGI_MODE_DESC*);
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
ru::NoDestruct<SafetyHookInline> g_rawKeyboardUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_xinputPadIsConnectedHook{};
ru::NoDestruct<SafetyHookInline> g_xinputPadReadHook{};
ru::NoDestruct<SafetyHookInline> g_scaleformSetTexConfigHook{};
ru::NoDestruct<SafetyHookMid>    g_postEnterFsMidHook{};
ru::NoDestruct<SafetyHookMid>    g_postMonitorSwitchFsMidHook{};
ru::NoDestruct<SafetyHookMid>    g_rawKbKeyUpPauseMidHook{};
ru::NoDestruct<SafetyHookMid>    g_rawKbKeyUpMidHook{};
ru::NoDestruct<SafetyHookMid>    g_rawMouseButtonsMidHook{};
ru::NoDestruct<SafetyHookMid>    g_uiViewportScaleMidHook{};
ru::NoDestruct<SafetyHookMid>    g_prepareViewHudRtMidHook{};
ru::NoDestruct<SafetyHookMid>    g_drawTonemapCaMidHook{};
bool g_postEnterFsHooked = false;
bool g_rawInputTapHooksInstalled = false;
bool g_xinputPadIsConnectedHooked = false;
bool g_xinputPadReadHooked = false;

struct XInputSlotPollState {
    std::atomic<uint64_t> lastProbeTickMs{0u};
    std::atomic<uint32_t> lastProbeDeviceGen{0xFFFFFFFFu};
    std::atomic<bool>     verifiedConnected{false};
};
std::array<XInputSlotPollState, 4> g_xinputSlotPollState{};
std::atomic<uint32_t>              g_inputDeviceChangeGen{1u};
bool g_uiViewportScaleHooked = false;
bool g_prepareViewHudRtHooked = false;
bool g_drawTonemapCaHooked = false;
bool g_scaleformGlyphCacheHooked = false;
std::atomic<bool> g_scaleformMaxRasterPatchApplied{false};

bool InstallInlineHookStartDisabled(
    void* target,
    void* detour,
    ru::NoDestruct<SafetyHookInline>& outHook) noexcept {
    if (!target || !detour) {
        return false;
    }
    auto res = SafetyHookInline::create(target, detour, SafetyHookInline::StartDisabled);
    if (!res) {
        return false;
    }
    outHook = std::move(*res);
    if (!outHook->enable()) {
        outHook->reset();
        return false;
    }
    return true;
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
bool g_rawKeyboardUpdateHooked = false;

// ---------------------------------------------------------------------------
// 2.5 Photo Mode Keyboard Snapshot & Raw Mouse / WndProc Subclass State
// ---------------------------------------------------------------------------

SRWLOCK                             g_kbStateLock = SRWLOCK_INIT;
uint8_t                             g_rawKeyboardKeys[256]{};
uint8_t                             g_maskedRawKeys[256]{};
std::atomic<bool>                   g_hasRawKeyboardState{false};
std::atomic<KeyboardFilterCallback> g_keyboardFilterCallback{nullptr};
std::atomic<bool>                   g_suppressBufferedKeyboard{false};
std::atomic<bool>                   g_keyboardActiveInputDevice{false};

SRWLOCK               g_wndProcLock = SRWLOCK_INIT;
HWND                  g_subclassedHwnd = nullptr;
WNDPROC               g_origGameWndProc = nullptr;
bool                  g_subclassedUnicode = false;
std::atomic<uint32_t> g_activeWndProcCalls{0};
std::atomic<bool>     g_mouseInputSuppressed{false};
std::atomic<bool>     g_pendingRegisterRawMouse{false};
std::atomic<bool>     g_sawRawMouseInput{false};
std::atomic<bool>     g_sawRawMouseWheel{false};
std::atomic<bool>     g_sawRawMouseButtons{false};
std::atomic<int32_t>  g_mouseDeltaX{0};
std::atomic<int32_t>  g_mouseDeltaY{0};
std::atomic<int32_t>  g_mouseWheelDelta{0};
std::atomic<uint32_t> g_mouseButtons{0};
std::atomic<uint32_t> g_mouseButtonsPressed{0};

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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    // eax holds HRESULT returned by SetFullscreenState(TRUE); rbx = Dx11RenderDevice*, rdi = Dx11Screen*.
    if (static_cast<int32_t>(ctx.rax & 0xFFFFFFFFULL) < 0) {
        return;
    }
    if (!g_swapChainFlipModel.load(std::memory_order_acquire)) {
        return;
    }
    if (!ctx.rbx || !ctx.rdi) {
        return;
    }
    auto rebuildRt = reinterpret_cast<RebuildDefaultRenderTargetFn>(kAddrRebuildDefaultRenderTarget);
    rebuildRt(reinterpret_cast<void*>(ctx.rbx), reinterpret_cast<void*>(ctx.rdi));
    ru::log::Debug("Display: Executed post-SetFullscreenState(TRUE) ResizeBuffers + RTV rebuild for Flip Model.");
}

void ClearCachedInputOnFocusLoss() noexcept {
    AcquireSRWLockExclusive(&g_kbStateLock);
    std::memset(g_rawKeyboardKeys, 0, sizeof(g_rawKeyboardKeys));
    std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
    ReleaseSRWLockExclusive(&g_kbStateLock);
    g_hasRawKeyboardState.store(false, std::memory_order_release);
    g_mouseButtons.store(0u, std::memory_order_release);
    g_mouseButtonsPressed.store(0u, std::memory_order_release);
    g_mouseDeltaX.store(0, std::memory_order_relaxed);
    g_mouseDeltaY.store(0, std::memory_order_relaxed);
    g_mouseWheelDelta.store(0, std::memory_order_relaxed);
}

bool ReadRawKeyboardFrameSeh(const void* rawKb, uint8_t outFrame[256]) noexcept {
    if (!rawKb || !outFrame) {
        return false;
    }
    __try {
        const auto* src = static_cast<const uint8_t*>(rawKb) + 0xA8;
        std::memcpy(outFrame, src, 256u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void WriteRawKeyboardFrameSeh(void* rawKb, const uint8_t inFrame[256]) noexcept {
    if (!rawKb || !inFrame) {
        return;
    }
    __try {
        auto* dst = static_cast<uint8_t*>(rawKb) + 0xA8;
        std::memcpy(dst, inFrame, 256u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hooked_RawKeyboardUpdate(void* self, float dt, uint8_t skipFlag) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    if (*g_rawKeyboardUpdateHook) {
        g_rawKeyboardUpdateHook->call<void>(self, dt, skipFlag);
    }
    if (!self || skipFlag != 0u) {
        return;
    }

    uint8_t frameKeys[256]{};
    if (!ReadRawKeyboardFrameSeh(self, frameKeys)) {
        return;
    }

    bool promotedFastTap = false;
    for (size_t i = 0; i < 256u; ++i) {
        // Key pressed and released inside one sample interval (wentDown | wentUp, held == 0).
        // Promote bit 0 (isDown) on this single latched snapshot so gameplay concepts (which poll
        // isDown via InputConcept::getLevel) observe sub-33 ms taps; pending[i] is already 0.
        if ((frameKeys[i] & 0x07u) == 0x06u) {
            frameKeys[i] |= 0x01u;
            promotedFastTap = true;
        }
    }

    uint8_t rawSnapshot[256]{};
    uint8_t mutableGameKeys[256]{};
    bool anyKeyActivity = false;
    for (size_t i = 0; i < 256u; ++i) {
        if ((frameKeys[i] & 0x03u) != 0u) {
            rawSnapshot[i]     = 0x80u;
            mutableGameKeys[i] = 0x80u;
            if (i != 0u) {
                anyKeyActivity = true;
            }
        }
    }

    if (anyKeyActivity) {
        g_keyboardActiveInputDevice.store(true, std::memory_order_release);
    }

    AcquireSRWLockExclusive(&g_kbStateLock);
    std::memcpy(g_rawKeyboardKeys, rawSnapshot, 256u);
    ReleaseSRWLockExclusive(&g_kbStateLock);
    g_hasRawKeyboardState.store(true, std::memory_order_release);

    if (const KeyboardFilterCallback cb = g_keyboardFilterCallback.load(std::memory_order_acquire)) {
        const bool suppressAll = cb(rawSnapshot, mutableGameKeys);
        g_suppressBufferedKeyboard.store(suppressAll, std::memory_order_release);
        if (suppressAll) {
            std::memset(frameKeys, 0, 256u);
            AcquireSRWLockExclusive(&g_kbStateLock);
            std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
            ReleaseSRWLockExclusive(&g_kbStateLock);
            WriteRawKeyboardFrameSeh(self, frameKeys);
        } else {
            bool modified = false;
            AcquireSRWLockExclusive(&g_kbStateLock);
            for (size_t i = 0; i < 256u; ++i) {
                if (rawSnapshot[i] != 0u && mutableGameKeys[i] == 0u) {
                    frameKeys[i]       = 0u;
                    g_maskedRawKeys[i] = 1u;
                    modified           = true;
                } else if (rawSnapshot[i] == 0u && g_maskedRawKeys[i] != 0u) {
                    g_maskedRawKeys[i] = 0u;
                    if (frameKeys[i] != 0u) {
                        frameKeys[i] = 0u;
                        modified     = true;
                    }
                }
            }
            ReleaseSRWLockExclusive(&g_kbStateLock);
            if (modified || promotedFastTap) {
                WriteRawKeyboardFrameSeh(self, frameKeys);
            }
        }
    } else {
        g_suppressBufferedKeyboard.store(false, std::memory_order_release);
        AcquireSRWLockExclusive(&g_kbStateLock);
        std::memset(g_maskedRawKeys, 0, sizeof(g_maskedRawKeys));
        ReleaseSRWLockExclusive(&g_kbStateLock);
        if (promotedFastTap) {
            WriteRawKeyboardFrameSeh(self, frameKeys);
        }
    }
}

void PreserveWentDownOnRelease(uintptr_t byteAddr) noexcept {
    uint8_t cur = 0u;
    if (ru::seh::SafeReadU8(byteAddr, cur)) {
        (void)ru::seh::SafeWriteU8(byteAddr, static_cast<uint8_t>((cur & 0x02u) | 0x04u));
    }
}

void OnRawKbKeyUpPauseMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    PreserveWentDownOnRelease(ctx.rbx + 0x26DULL);
    ctx.rip = kAddrRawKbKeyUpPauseResume;
}

void OnRawKbKeyUpMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    if (ctx.rdx < 256ULL) {
        PreserveWentDownOnRelease(ctx.rbx + ctx.rdx + 0x1A8ULL);
    }
    ctx.rip = kAddrRawKbKeyUpResume;
}

void OnUICppScreenSetupViewportMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    const float w       = ctx.xmm3.f32[0];
    const float h       = ctx.xmm2.f32[0];
    const float layoutW = ctx.xmm1.f32[0];
    const float layoutH = ctx.xmm4.f32[0];
    if (std::isfinite(w) && std::isfinite(h) &&
        std::isfinite(layoutW) && std::isfinite(layoutH) &&
        layoutW > 0.0f && layoutH > 0.0f &&
        w > layoutW && h > layoutH) {
        const float scaleX = w / layoutW;
        const float scaleY = h / layoutH;
        const float scale  = (scaleX < scaleY) ? scaleX : scaleY;
        if (std::isfinite(scale) && scale > 0.0f) {
            const float invScale = 1.0f / scale;
            ctx.xmm3.f32[0] = w * invScale;
            ctx.xmm2.f32[0] = h * invScale;
        }
    }
    ctx.rip = kAddrUICppScreenSetupResume;
}

void OnPrepareViewHudOverlayRtMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    // At 0x1406CD2A6 in WorldRenderer::prepareView:
    //   rcx = g_renderDevice (0x141D37498)
    //   [rbp + 0x300] = RenderTargetSetDesc (+0x04 = width, +0x08 = height)
    // Dx11RenderDevice::getScreenInfo(0) (0x1405EF970) returns [rcx + 0x38] + 0x20
    // (+0x00 = native display width, +0x04 = native display height).
    if (!ru::seh::IsPlausibleAlignedPtr(ctx.rcx, 8u) ||
        !ru::seh::IsPlausibleUserPtr(ctx.rbp + 0x300ULL)) {
        return;
    }
    uintptr_t screensPtr = 0;
    uint32_t screenW = 0;
    uint32_t screenH = 0;
    if (!ru::seh::SafeReadPtr(ctx.rcx + 0x38ULL, screensPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(screensPtr, 8u) ||
        !ru::seh::SafeReadU32(screensPtr + 0x20ULL, screenW) ||
        !ru::seh::SafeReadU32(screensPtr + 0x24ULL, screenH) ||
        screenW < 320u || screenH < 200u || screenW > 16384u || screenH > 16384u) {
        return;
    }

    uint32_t prevW = 0;
    uint32_t prevH = 0;
    (void)ru::seh::SafeReadU32(ctx.rbp + 0x304ULL, prevW);
    (void)ru::seh::SafeReadU32(ctx.rbp + 0x308ULL, prevH);
    if (prevW != screenW || prevH != screenH) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(ctx.rbp + 0x304ULL, screenW);
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(ctx.rbp + 0x308ULL, screenH);
        ru::log::Debug(
            "Display: Overrode m_uiFullResOverlayRts dimensions %ux%u -> %ux%u (native display).",
            prevW,
            prevH,
            screenW,
            screenH);
    }
}

void OnDrawTonemapCaMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    const float rawOffset = ctx.xmm0.f32[0];
    if (!std::isfinite(rawOffset) || rawOffset == 0.0f) {
        return;
    }
    float invW = 0.0f;
    if (!ru::seh::SafeReadF32(ctx.rdi + 0x10ULL, invW) ||
        !std::isfinite(invW) || invW <= 1e-6f || invW >= 0.05f) {
        return;
    }
    // Scale raw pixel offset relative to 1920px baseline so cb0[33].y = offset / 1920.0f
    // regardless of output resolution or ResolutionScale (150%/200% SSAA Photo Mode parity).
    const float wInt  = 1.0f / invW;
    const float scale = (std::clamp)(wInt / 1920.0f, 0.25f, 8.0f);
    ctx.xmm0.f32[0]   = rawOffset * scale;
}

void OnRawMouseButtonsMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    uint8_t lo = 0u;
    uint8_t hi = 0u;
    if (!ru::seh::SafeReadU8(ctx.rbp - 0x15ULL, lo) ||
        !ru::seh::SafeReadU8(ctx.rbp - 0x14ULL, hi)) {
        return;
    }
    const uint16_t flags = static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8u));
    for (uint32_t i = 0u; i < 5u; ++i) {
        const uint16_t downMask = static_cast<uint16_t>(1u << (i * 2u));
        const uint16_t upMask   = static_cast<uint16_t>(1u << (i * 2u + 1u));
        if ((flags & (downMask | upMask)) == 0u) {
            continue;
        }
        const uintptr_t btnAddr = ctx.rsi + 0x10CULL + i;
        uint8_t cur = 0u;
        if (ru::seh::SafeReadU8(btnAddr, cur)) {
            if ((flags & downMask) != 0u) {
                cur = static_cast<uint8_t>(cur | 0x03u);
            }
            if ((flags & upMask) != 0u) {
                cur = static_cast<uint8_t>((cur & 0x02u) | 0x04u);
            }
            (void)ru::seh::SafeWriteU8(btnAddr, cur);
        }
    }
    ctx.rax = flags;
    ctx.rip = kAddrRawMouseButtonsResume;
}

bool ShouldProbeDisconnectedXInputSlot(uint32_t slot, uint64_t nowMs, uint32_t devGen) noexcept {
    if (slot >= g_xinputSlotPollState.size()) {
        return true;
    }
    auto& state = g_xinputSlotPollState[slot];
    const uint32_t lastGen = state.lastProbeDeviceGen.load(std::memory_order_acquire);
    const uint64_t lastMs  = state.lastProbeTickMs.load(std::memory_order_acquire);
    if (lastGen == devGen && nowMs >= lastMs && (nowMs - lastMs) < kXInputDisconnectedBackoffMs) {
        return false;
    }
    state.lastProbeTickMs.store(nowMs, std::memory_order_release);
    state.lastProbeDeviceGen.store(devGen, std::memory_order_release);
    return true;
}

uint8_t __fastcall Hooked_XInputPadIsConnected(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    if (!*g_xinputPadIsConnectedHook) {
        return 0u;
    }
    if (!self) {
        return g_xinputPadIsConnectedHook->call<uint8_t>(self);
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(self);
    uint32_t slot = 0u;
    uint32_t handle = 0u;
    if (ru::seh::SafeReadU32(base + 0x08ULL, slot) &&
        ru::seh::SafeReadU32(base + 0x0CULL, handle) &&
        slot < g_xinputSlotPollState.size()) {
        auto& state = g_xinputSlotPollState[slot];
        const uint32_t devGen = g_inputDeviceChangeGen.load(std::memory_order_acquire);

        if (handle != 0u) {
            if (state.verifiedConnected.load(std::memory_order_acquire) &&
                state.lastProbeDeviceGen.load(std::memory_order_acquire) == devGen) {
                return 1u;
            }
            const uint8_t ok = g_xinputPadIsConnectedHook->call<uint8_t>(self);
            state.verifiedConnected.store(ok != 0u, std::memory_order_release);
            state.lastProbeDeviceGen.store(devGen, std::memory_order_release);
            state.lastProbeTickMs.store(GetTickCount64(), std::memory_order_release);
            return ok;
        }

        state.verifiedConnected.store(false, std::memory_order_release);
        if (!ShouldProbeDisconnectedXInputSlot(slot, GetTickCount64(), devGen)) {
            return 0u;
        }
        const uint8_t ok = g_xinputPadIsConnectedHook->call<uint8_t>(self);
        state.verifiedConnected.store(ok != 0u, std::memory_order_release);
        return ok;
    }

    return g_xinputPadIsConnectedHook->call<uint8_t>(self);
}

void __fastcall Hooked_XInputPadRead(void* self, float dt, uint8_t pollOnly) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    if (!std::isfinite(dt) || dt < 1e-4f) {
        dt = 1.0f / 30.0f;
    }
    if (!*g_xinputPadReadHook) {
        return;
    }

    uint32_t slot = 0xFFFFFFFFu;
    uint32_t oldHandle = 0u;
    bool hasSlotInfo = false;
    if (self) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(self);
        if (ru::seh::SafeReadU32(base + 0x08ULL, slot) &&
            ru::seh::SafeReadU32(base + 0x0CULL, oldHandle) &&
            slot < g_xinputSlotPollState.size()) {
            hasSlotInfo = true;
            if (oldHandle == 0u) {
                g_xinputSlotPollState[slot].verifiedConnected.store(false, std::memory_order_release);
                const uint32_t devGen = g_inputDeviceChangeGen.load(std::memory_order_acquire);
                if (!ShouldProbeDisconnectedXInputSlot(slot, GetTickCount64(), devGen)) {
                    return;
                }
            }
        }
    }

    g_xinputPadReadHook->call<void>(self, dt, pollOnly);

    if (hasSlotInfo) {
        uint32_t newHandle = 0u;
        if (ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(self) + 0x0CULL, newHandle)) {
            auto& state = g_xinputSlotPollState[slot];
            state.verifiedConnected.store(newHandle != 0u, std::memory_order_release);
            if (oldHandle != 0u && newHandle == 0u) {
                state.lastProbeTickMs.store(GetTickCount64(), std::memory_order_release);
                state.lastProbeDeviceGen.store(
                    g_inputDeviceChangeGen.load(std::memory_order_acquire),
                    std::memory_order_release);
            }
        }
    }
}

void __fastcall Hooked_ScaleformSetTextureConfig(void* self, const ScaleformFontTexConfig* cfg) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    if (!*g_scaleformSetTexConfigHook) {
        return;
    }

    if (self && cfg &&
        cfg->textureWidth == 1024u &&
        cfg->textureHeight == 2048u &&
        cfg->maxNumTextures == 1u &&
        cfg->maxSlotHeight == 92u) {
        ScaleformFontTexConfig upgraded = *cfg;
        upgraded.textureWidth   = 2048u;
        upgraded.textureHeight  = 2048u;
        upgraded.maxNumTextures = 3u;
        upgraded.maxSlotHeight  = 184u;
        upgraded.texUpdWidth    = 512u;
        upgraded.texUpdHeight   = 512u;

        // Upgrade GFxFontCacheManager::MaxVectorCacheSize (+0x40, vanilla 512) before SetTextureConfig
        // mirrors it into impl+0xD68 at 0x140BD68C8.
        uint32_t curVecCache = 0u;
        const uintptr_t vecCacheAddr = reinterpret_cast<uintptr_t>(self) + 0x40ULL;
        if (ru::seh::SafeReadU32(vecCacheAddr, curVecCache) && curVecCache < 1024u) {
            (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(vecCacheAddr, 1024u);
        }

        ru::log::Info(
            "Display: Upgraded Scaleform glyph cache 1024x2048x1 (slotH=92, upd=%ux%u) -> 2048x2048x3 (slotH=184, upd=512x512, vecCache=1024).",
            cfg->texUpdWidth,
            cfg->texUpdHeight);
        g_scaleformSetTexConfigHook->call<void>(self, &upgraded);
        return;
    }

    g_scaleformSetTexConfigHook->call<void>(self, cfg);
}

void ClaimInitialBootFocusOnOwnerThread(HWND hwnd) noexcept {
    if (g_initialBootFocusDone.load(std::memory_order_acquire) || !hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (Config::Get().windowMode == WindowMode::Fullscreen ||
        g_isSwapChainExclusive.load(std::memory_order_acquire)) {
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
            "Display: Claimed initial foreground focus on boot (HWND=0x%p, attempt=%u, attach=%d).",
            static_cast<void*>(hwnd),
            attempt,
            usedThreadAttach ? 1 : 0);
        return;
    }

    constexpr uint32_t kMaxBootFocusAttempts = 3u;
    if (attempt >= kMaxBootFocusAttempts) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        ru::log::Debug(
            "Display: Deferred initial focus after %u attempt(s); respecting current foreground window.",
            attempt);
    } else {
        g_nextInitialBootFocusTick.store(GetTickCount64() + 450ULL, std::memory_order_release);
    }
}

void RequestInitialBootFocusIfNeeded(HWND hwnd) noexcept {
    if (g_initialBootFocusDone.load(std::memory_order_acquire) || !hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (Config::Get().windowMode == WindowMode::Fullscreen ||
        g_isSwapChainExclusive.load(std::memory_order_acquire)) {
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

void EnsureRawMouseRegisteredOnOwnerThread(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    UINT deviceCount = 0;
    if (GetRegisteredRawInputDevices(nullptr, &deviceCount, sizeof(RAWINPUTDEVICE)) == 0 && deviceCount > 0 && deviceCount <= 32) {
        RAWINPUTDEVICE existing[32]{};
        UINT fetched = deviceCount;
        if (GetRegisteredRawInputDevices(existing, &fetched, sizeof(RAWINPUTDEVICE)) != static_cast<UINT>(-1)) {
            for (UINT i = 0; i < fetched; ++i) {
                if (existing[i].usUsagePage == 0x01 && existing[i].usUsage == 0x02 &&
                    (existing[i].hwndTarget == hwnd || existing[i].hwndTarget == nullptr)) {
                    return; // Mouse raw input already registered for this window
                }
            }
        }
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage     = 0x02; // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags     = 0;
    rid.hwndTarget  = hwnd;
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        ru::log::Debug("Input: Registered mouse Raw Input on game HWND 0x%p for Photo Mode.", static_cast<void*>(hwnd));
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
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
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
    struct ScopedWndProcCall {
        ScopedWndProcCall() noexcept { g_activeWndProcCalls.fetch_add(1u, std::memory_order_acq_rel); }
        ~ScopedWndProcCall() noexcept { g_activeWndProcCalls.fetch_sub(1u, std::memory_order_release); }
    } callGuard;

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

    if (g_pendingRegisterRawMouse.exchange(false, std::memory_order_acq_rel)) {
        EnsureRawMouseRegisteredOnOwnerThread(hwnd);
    }

    if (g_pendingInitialBootFocus.exchange(false, std::memory_order_acq_rel)) {
        ClaimInitialBootFocusOnOwnerThread(hwnd);
    }

    if (g_pendingFullscreenTaskbarStyle.exchange(false, std::memory_order_acq_rel)) {
        const Config cfg = ru::Config::Get();
        if (cfg.windowMode == WindowMode::Fullscreen &&
            g_installed.load(std::memory_order_acquire)) {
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

    const bool suppressed = g_mouseInputSuppressed.load(std::memory_order_acquire);

    switch (msg) {
        case WM_INPUT: {
            UINT size = 0;
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) == 0 &&
                size > 0 && size <= 128) {
                alignas(8) uint8_t buf[128]{};
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size) {
                    const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
                    if (raw->header.dwType == RIM_TYPEMOUSE) {
                        const RAWMOUSE& m = raw->data.mouse;
                        if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                            if (m.lLastX != 0) {
                                g_mouseDeltaX.fetch_add(static_cast<int32_t>(m.lLastX), std::memory_order_relaxed);
                            }
                            if (m.lLastY != 0) {
                                g_mouseDeltaY.fetch_add(static_cast<int32_t>(m.lLastY), std::memory_order_relaxed);
                            }
                            g_sawRawMouseInput.store(true, std::memory_order_release);
                        }
                        if (m.usButtonFlags != 0) {
                            constexpr uint32_t kRawBtnMask =
                                RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP |
                                RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP |
                                RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_UP;
                            if ((m.usButtonFlags & kRawBtnMask) != 0) {
                                g_sawRawMouseButtons.store(true, std::memory_order_release);
                                uint32_t btns    = g_mouseButtons.load(std::memory_order_relaxed);
                                uint32_t pressed = 0u;
                                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN)   { btns |= 0x1u; pressed |= 0x1u; }
                                if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP)     { btns &= ~0x1u; }
                                if (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)  { btns |= 0x2u; pressed |= 0x2u; }
                                if (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_UP)    { btns &= ~0x2u; }
                                if (m.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_DOWN) { btns |= 0x4u; pressed |= 0x4u; }
                                if (m.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_UP)   { btns &= ~0x4u; }
                                g_mouseButtons.store(btns, std::memory_order_release);
                                if (pressed != 0u) {
                                    g_mouseButtonsPressed.fetch_or(pressed, std::memory_order_release);
                                }
                            }

                            if (m.usButtonFlags & RI_MOUSE_WHEEL) {
                                const int16_t wheel = static_cast<int16_t>(m.usButtonData);
                                g_mouseWheelDelta.fetch_add(static_cast<int32_t>(wheel), std::memory_order_relaxed);
                                g_sawRawMouseWheel.store(true, std::memory_order_release);
                            }
                        }
                        if (suppressed) {
                            bool isUnicode = false;
                            (void)getOrigProc(isUnicode);
                            return isUnicode ? DefWindowProcW(hwnd, msg, wParam, lParam)
                                             : DefWindowProcA(hwnd, msg, wParam, lParam);
                        }
                    }
                }
            }
            break;
        }
        case WM_LBUTTONDOWN:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_or(0x1u, std::memory_order_release);
                g_mouseButtonsPressed.fetch_or(0x1u, std::memory_order_release);
            }
            if (suppressed) return 0;
            break;
        case WM_LBUTTONUP:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_and(~0x1u, std::memory_order_release);
            }
            if (suppressed) return 0;
            break;
        case WM_RBUTTONDOWN:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_or(0x2u, std::memory_order_release);
                g_mouseButtonsPressed.fetch_or(0x2u, std::memory_order_release);
            }
            if (suppressed) return 0;
            break;
        case WM_RBUTTONUP:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_and(~0x2u, std::memory_order_release);
            }
            if (suppressed) return 0;
            break;
        case WM_MBUTTONDOWN:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_or(0x4u, std::memory_order_release);
                g_mouseButtonsPressed.fetch_or(0x4u, std::memory_order_release);
            }
            if (suppressed) return 0;
            break;
        case WM_MBUTTONUP:
            if (!g_sawRawMouseButtons.load(std::memory_order_acquire)) {
                g_mouseButtons.fetch_and(~0x4u, std::memory_order_release);
            }
            if (suppressed) return 0;
            break;
        case WM_MOUSEWHEEL: {
            if (!g_sawRawMouseWheel.load(std::memory_order_acquire)) {
                const int16_t wheel = static_cast<int16_t>(GET_WHEEL_DELTA_WPARAM(wParam));
                g_mouseWheelDelta.fetch_add(static_cast<int32_t>(wheel), std::memory_order_relaxed);
            }
            if (suppressed) return 0;
            break;
        }
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR:
            if (g_suppressBufferedKeyboard.load(std::memory_order_acquire)) {
                return 0;
            }
            break;
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
            if (g_suppressBufferedKeyboard.load(std::memory_order_acquire) && wParam != VK_F4) {
                return 0;
            }
            break;
        case WM_DEVICECHANGE:
            g_inputDeviceChangeGen.fetch_add(1u, std::memory_order_acq_rel);
            break;
        case WM_KILLFOCUS:
            ClearCachedInputOnFocusLoss();
            break;
        case WM_ACTIVATEAPP:
            if (wParam != FALSE) {
                NotifyAntiLag2WindowActive(true);
                g_pendingFullscreenMinimize.store(false, std::memory_order_release);
                g_initialBootFocusDone.store(true, std::memory_order_release);
            } else {
                NotifyAntiLag2WindowActive(false);
                ClearCachedInputOnFocusLoss();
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
            ru::log::Info(
                "Input: Subclassed game HWND 0x%p WndProc (%s) for Photo Mode raw mouse input.",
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
        // render thread while WinMain may be waiting on an engine/render lock during level transitions!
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
        "Display: Applied borderless window rect (%ld,%ld %dx%d, style=0x%08lX->0x%08lX, ex=0x%08lX->0x%08lX) for requested %dx%d.",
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

    ru::log::Info("Display: Applied centered Windowed mode (%dx%d client, outer %dx%d at %d,%d).",
                  reqW, reqH, outerW, outerH, posX, posY);
}

void __fastcall Hooked_ApplyWindowedMove(int width, int height) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    const HWND hwnd = ResolveGameWindowHwnd();

    if (mode == WindowMode::Borderless) {
        // Prevent Display Apply / 15s Revert (0x14098976D -> 0x14098E650) from shrinking the
        // monitor-covering DirectFlip window to MoveWindow(0, 0, resW, resH) when FullscreenEnabled == 0.
        if (hwnd) {
            ApplyBorderlessWindow(hwnd, width, height, nullptr, false);
        }
        ru::log::Debug("Display: Blocked vanilla MoveWindow(%d, %d) in Borderless mode.", width, height);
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

struct ScopedAntiLag2SwapChainTransition {
    ScopedAntiLag2SwapChainTransition() noexcept { BeginAntiLag2SwapChainTransition(); }
    ~ScopedAntiLag2SwapChainTransition() noexcept { EndAntiLag2SwapChainTransition(); }
    ScopedAntiLag2SwapChainTransition(const ScopedAntiLag2SwapChainTransition&) = delete;
    ScopedAntiLag2SwapChainTransition& operator=(const ScopedAntiLag2SwapChainTransition&) = delete;
};

HRESULT STDMETHODCALLTYPE Hooked_SetFullscreenState(
    IDXGISwapChain* pSwapChain,
    BOOL Fullscreen,
    IDXGIOutput* pTarget) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_setFullscreenStateHook)
                   ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, Fullscreen, pTarget)
                   : E_FAIL;
    }

    ScopedAntiLag2SwapChainTransition al2Guard;

    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    if (mode == WindowMode::Fullscreen) {
        DXGI_SWAP_CHAIN_DESC sd{};
        if (pSwapChain && SUCCEEDED(pSwapChain->GetDesc(&sd)) && sd.OutputWindow) {
            g_cachedSwapChainHwnd.store(reinterpret_cast<uintptr_t>(sd.OutputWindow), std::memory_order_relaxed);
            g_cachedBufferWidth.store(static_cast<int>(sd.BufferDesc.Width), std::memory_order_relaxed);
            g_cachedBufferHeight.store(static_cast<int>(sd.BufferDesc.Height), std::memory_order_relaxed);
        }
        const HRESULT hr = (*g_setFullscreenStateHook)
                               ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, Fullscreen, pTarget)
                               : E_FAIL;
        if (SUCCEEDED(hr)) {
            g_isSwapChainExclusive.store(Fullscreen != FALSE, std::memory_order_release);
            if (Fullscreen != FALSE && sd.OutputWindow) {
                RequestFullscreenTaskbarStyleOnOwnerThread(sd.OutputWindow);
            }
        }
        return hr;
    }

    if (Fullscreen) {
        // Keep DXGI's real swapchain state honestly windowed in Borderless and Windowed modes
        // (NEVER spoof IDXGISwapChain::GetFullscreenState, which deadlocks dxgi.dll / overlays!).
        // Critically, return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE (not S_OK!) so:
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
            ru::engine::ForceRefreshEngineSettings(sd.OutputWindow);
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
            ru::engine::ForceRefreshEngineSettings(ResolveGameWindowHwnd());
        }
        ru::log::Info(
            "Display: Rejected SetFullscreenState(TRUE) in %s mode (returning DXGI_ERROR_NOT_CURRENTLY_AVAILABLE; exitHr=0x%08lX).",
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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_resizeBuffersHook)
                   ? g_resizeBuffersHook->stdcall<HRESULT>(
                         pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags)
                   : E_FAIL;
    }

    ScopedAntiLag2SwapChainTransition al2Guard;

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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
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
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_presentHook)
                   ? g_presentHook->stdcall<HRESULT>(pSwapChain, SyncInterval, Flags)
                   : E_FAIL;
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

    ru::engine::RefreshEngineSettings(cachedHwnd);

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
                "Display: Armed Dx11Screen resize sync (%ux%u -> %ux%u) to keep backbuffer and UI viewport aligned.",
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
                "Display: Enforcing VSync=%u (SyncInterval=%u, gameRequested=%u) in IDXGISwapChain::Present.",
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
            ru::log::Info("Display: Presenting with DXGI_PRESENT_ALLOW_TEARING (VSync=0, Flip Model).");
        }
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
            ru::log::Debug("Display: Present with DXGI_PRESENT_ALLOW_TEARING returned DXGI_ERROR_INVALID_CALL; retrying without tearing.");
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
                "Display: IDXGISwapChain::Present failed with 0x%08lX (DeviceRemovedReason=0x%08lX).",
                static_cast<unsigned long>(hr),
                static_cast<unsigned long>(reason));
        }
        SetAntiLag2PresentOccluded(hr == DXGI_STATUS_OCCLUDED || deviceLost);
    }
    SyncAntiLag2StateAfterPresent(pSwapChain);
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
    // query GetFullscreenState internally during Present/ResizeBuffers and lock up when lied to!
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
        ru::log::Info("Display: Hooked IDXGISwapChain (Present/SetFullscreenState/ResizeBuffers/ResizeTarget; honest windowed state).");
    } else {
        ru::log::Warn("Display: Partial failure hooking IDXGISwapChain vtable slots.");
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
        ru::log::Info("Display: Set IDXGIDevice1::SetMaximumFrameLatency(2).");
    } else {
        ru::log::Debug("Display: IDXGIDevice1::SetMaximumFrameLatency(2) returned hr=0x%08lX.",
                       static_cast<unsigned long>(hr));
    }
}

HRESULT STDMETHODCALLTYPE Hooked_CreateSwapChain(
    IDXGIFactory* pFactory,
    IUnknown* pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain** ppSwapChain) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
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
                "Display: Passing through secondary/dummy swapchain creation (%ux%u, hwnd=0x%llX).",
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
            canTryFlip && QueryDxgiTearingSupport(pFactory);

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
                        "Display: FLIP_DISCARD+ALLOW_TEARING CreateSwapChain failed (hr=0x%08lX); retrying FLIP_DISCARD without ALLOW_TEARING.",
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
                        "Display: FLIP_DISCARD CreateSwapChain failed (hr=0x%08lX); falling back to legacy swap effect.",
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
            const bool lowLatencyReady = TryInitAntiLag2(pDevice) || TryInitNvidiaReflex(pDevice);
            if (lowLatencyReady) {
                ru::engine::ForceRefreshEngineSettings(localDesc.OutputWindow);
            }

            const char* modeLabel = (mode == WindowMode::Borderless)
                                        ? "borderless windowed"
                                        : (mode == WindowMode::Windowed ? "windowed" : "fullscreen");
            ru::log::Info(
                "Display: Created %s swapchain (%ux%u, buffers=%u, swapEffect=%s, tearing=%d, gameRequestedWindowed=%d).",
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
        ru::log::Info("Display: Hooked IDXGIFactory::CreateSwapChain.");
    } else {
        ru::log::Warn("Display: Failed to hook IDXGIFactory::CreateSwapChain.");
    }
}

HRESULT WINAPI Hooked_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
    const HRESULT hr = (*g_createDXGIFactoryHook)
                           ? g_createDXGIFactoryHook->stdcall<HRESULT>(riid, ppFactory)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryVtable(*ppFactory);
    }
    return hr;
}

HRESULT WINAPI Hooked_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDxgiCalls);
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

void InstallDisplayAndInputHooks() {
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
            ru::log::Info("Display: Hooked dxgi.dll!CreateDXGIFactory.");
        } else {
            ru::log::Warn("Display: Failed to hook dxgi.dll!CreateDXGIFactory.");
        }

        if (CreateApiHook(
                L"dxgi.dll",
                "CreateDXGIFactory1",
                reinterpret_cast<void*>(&Hooked_CreateDXGIFactory1),
                g_createDXGIFactory1Hook,
                true)) {
            ru::log::Info("Display: Hooked dxgi.dll!CreateDXGIFactory1.");
        } else {
            ru::log::Warn("Display: Failed to hook dxgi.dll!CreateDXGIFactory1.");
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
                ru::log::Info("Display: Hooked vanilla windowed MoveWindow helper at 0x%llX.",
                              static_cast<unsigned long long>(kAddrApplyWindowedMove));
            } else {
                ru::log::Warn("Display: Failed to hook MoveWindow helper at 0x%llX.",
                              static_cast<unsigned long long>(kAddrApplyWindowedMove));
            }
        } else {
            ru::log::Warn("Display: .pdata or prologue mismatch at 0x%llX; skipping MoveWindow guard.",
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
            auto h1 = safetyhook::MidHook::create(
                reinterpret_cast<void*>(kAddrPostEnterFsCheck),
                &OnPostEnterFullscreenMid);
            bool ok = static_cast<bool>(h1);
            if (ok) {
                g_postEnterFsMidHook = std::move(*h1);
                g_postEnterFsHooked = true;
            }
            bool ok2 = false;
            if (ok && sig2Ok) {
                auto h2 = safetyhook::MidHook::create(
                    reinterpret_cast<void*>(kAddrPostMonitorSwitchFsCheck),
                    &OnPostEnterFullscreenMid);
                if (h2) {
                    g_postMonitorSwitchFsMidHook = std::move(*h2);
                    ok2 = true;
                }
            }
            if (ok) {
                ru::log::Info("Display: Armed post-SetFullscreenState(TRUE) Flip Model ResizeBuffers hooks (enter=1, monSwitch=%d).",
                              ok2 ? 1 : 0);
            } else {
                ru::log::Warn("Display: Failed to arm post-SetFullscreenState(TRUE) mid-hook at 0x%llX.",
                              static_cast<unsigned long long>(kAddrPostEnterFsCheck));
            }
        } else {
            ru::log::Warn("Display: .pdata or signature mismatch at 0x%llX; skipping post-SetFullscreenState ResizeBuffers hook.",
                          static_cast<unsigned long long>(kAddrPostEnterFsCheck));
        }
    }

    // Hook Win32RawKeyboard::update (0x14034A7B0, vtable 0x141453670 slot 1) so Photo Mode
    // receives live Raw Input keyboard state, masks its toggle key, and suppresses gameplay keys
    // cleanly while active (NFS14.exe uses WM_INPUT RIM_TYPEKEYBOARD rather than DirectInput8
    // GetDeviceState for PC keyboard polling).
    if (!g_rawKeyboardUpdateHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigRawKeyboardUpdate[16] = {
            0x45, 0x84, 0xC0, 0x75, 0x2C, 0x48, 0x8D, 0x81,
            0xA8, 0x01, 0x00, 0x00, 0xBA, 0x00, 0x01, 0x00,
        };
        const bool vtableOk =
            ru::mem::IsMemoryReadable(kVtableWin32RawKeyboard + 0x08ULL, sizeof(uintptr_t)) &&
            (*reinterpret_cast<const uintptr_t*>(kVtableWin32RawKeyboard + 0x08ULL) == kAddrRawKeyboardUpdate);
        const bool leafBoundsOk =
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdate - 1ULL, 1u) &&
            (*reinterpret_cast<const uint8_t*>(kAddrRawKeyboardUpdate - 1ULL) == 0xCCu) &&
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdateEnd, 1u) &&
            (*reinterpret_cast<const uint8_t*>(kAddrRawKeyboardUpdateEnd) == 0xCCu);
        const bool prologOk =
            ru::mem::IsMemoryReadable(kAddrRawKeyboardUpdate, sizeof(kSigRawKeyboardUpdate)) &&
            (std::memcmp(
                 reinterpret_cast<const void*>(kAddrRawKeyboardUpdate),
                 kSigRawKeyboardUpdate,
                 sizeof(kSigRawKeyboardUpdate)) == 0);
        if (vtableOk && leafBoundsOk && prologOk) {
            if (InstallInlineHookStartDisabled(
                    reinterpret_cast<void*>(kAddrRawKeyboardUpdate),
                    reinterpret_cast<void*>(&Hooked_RawKeyboardUpdate),
                    g_rawKeyboardUpdateHook)) {
                g_rawKeyboardUpdateHooked = true;
                ru::log::Info("Input: Hooked Win32RawKeyboard::update at 0x%llX.",
                              static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
            } else {
                ru::log::Warn("Input: Failed to hook Win32RawKeyboard::update at 0x%llX.",
                              static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
            }
        } else {
            ru::log::Warn("Input: Signature/vtable mismatch at Win32RawKeyboard::update (0x%llX); skipping hook.",
                          static_cast<unsigned long long>(kAddrRawKeyboardUpdate));
        }
    }

    // Preserve bit 1 (wentDown) on key-up and mouse button-up inside Win32RawKeyboard::wndProc
    // (0x14034D74D, 0x14034D78E) and Win32RawMouse::wndProc (0x14034DA8D..0x14034DB0A) so fast
    // taps shorter than one 33.3 ms sample window are not dropped.
    if (!g_rawInputTapHooksInstalled && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigRawKbKeyUpPause[9] = {
            0xC6, 0x83, 0x6D, 0x02, 0x00, 0x00, 0x04, 0xEB, 0x40,
        };
        static constexpr uint8_t kSigRawKbKeyUp[8] = {
            0xC6, 0x84, 0x1A, 0xA8, 0x01, 0x00, 0x00, 0x04,
        };
        static constexpr uint8_t kSigRawMouseButtons[10] = {
            0x0F, 0xB6, 0x45, 0xEB, 0xA8, 0x01, 0x74, 0x07, 0x80, 0x8E,
        };
        static constexpr uint8_t kSigRawMouseResume[5] = {
            0xB9, 0x00, 0x04, 0x00, 0x00,
        };

        const bool kbPdataOk = ru::hooks::VerifyFunctionPdata(
            kAddrRawKbWndProcStart, kAddrRawKbWndProcEnd, "Win32RawKeyboard::wndProc", true);
        const bool mousePdataOk = ru::hooks::VerifyFunctionPdata(
            kAddrRawMouseWndProcStart, kAddrRawMouseWndProcEnd, "Win32RawMouse::wndProc", true);
        const bool mouseResumeOk =
            ru::mem::IsMemoryReadable(kAddrRawMouseButtonsResume, sizeof(kSigRawMouseResume)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrRawMouseButtonsResume),
                kSigRawMouseResume,
                sizeof(kSigRawMouseResume)) == 0;

        if (kbPdataOk && mousePdataOk && mouseResumeOk) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeDxgiCalls, 200);
            if (tx.AddMidVerified(
                    g_rawKbKeyUpPauseMidHook,
                    kAddrRawKbKeyUpPauseSite,
                    kSigRawKbKeyUpPause,
                    sizeof(kSigRawKbKeyUpPause),
                    &OnRawKbKeyUpPauseMid,
                    "Win32RawKeyboard::wndProc Pause key-up") &&
                tx.AddMidVerified(
                    g_rawKbKeyUpMidHook,
                    kAddrRawKbKeyUpSite,
                    kSigRawKbKeyUp,
                    sizeof(kSigRawKbKeyUp),
                    &OnRawKbKeyUpMid,
                    "Win32RawKeyboard::wndProc DIK key-up") &&
                tx.AddMidVerified(
                    g_rawMouseButtonsMidHook,
                    kAddrRawMouseButtonsSite,
                    kSigRawMouseButtons,
                    sizeof(kSigRawMouseButtons),
                    &OnRawMouseButtonsMid,
                    "Win32RawMouse::wndProc button-up")) {
                tx.Commit();
                g_rawInputTapHooksInstalled = true;
                ru::log::Info("Input: Installed raw keyboard/mouse fast-tap preservation hooks.");
            } else {
                tx.Rollback();
                ru::log::Warn("Input: Failed to install raw keyboard/mouse fast-tap preservation hooks.");
            }
        } else {
            ru::log::Warn("Input: .pdata or signature mismatch for raw keyboard/mouse tap hooks; skipping.");
        }
    }

    // Gate XInputPad::isConnected (0x140347B90) to skip redundant XInputGetCapabilities probes
    // on disconnected slots (until WM_DEVICECHANGE or 2s backoff) and already-connected slots.
    if (!g_xinputPadIsConnectedHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigXInputPadIsConnected[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
            0xEC, 0x20, 0x33, 0xFF, 0x48, 0x8B, 0xD9, 0x39,
        };
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeDxgiCalls, 200);
        if (tx.AddInlineVerified(
                g_xinputPadIsConnectedHook,
                kAddrXInputPadIsConnected,
                kAddrXInputPadIsConnectedEnd,
                kSigXInputPadIsConnected,
                sizeof(kSigXInputPadIsConnected),
                reinterpret_cast<void*>(&Hooked_XInputPadIsConnected),
                "XInputPad::isConnected",
                true)) {
            tx.Commit();
            g_xinputPadIsConnectedHooked = true;
            ru::log::Info("Input: Hooked XInputPad::isConnected at 0x%llX (WM_DEVICECHANGE + 2s disconnected backoff).",
                          static_cast<unsigned long long>(kAddrXInputPadIsConnected));
        } else {
            tx.Rollback();
            ru::log::Warn("Input: Failed to hook XInputPad::isConnected at 0x%llX.",
                          static_cast<unsigned long long>(kAddrXInputPadIsConnected));
        }
    }

    // Guard XInputPad::read (0x14034A510) against dt <= 0 before 1.0f / dt so zero-dt calls
    // never produce NaN and slam stick axes to -32768 / triggers to 0, and gate disconnected probes.
    if (!g_xinputPadReadHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigXInputPadRead[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
            0xEC, 0x60, 0x0F, 0x29, 0x7C, 0x24, 0x40, 0x48,
        };
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeDxgiCalls, 200);
        if (tx.AddInlineVerified(
                g_xinputPadReadHook,
                kAddrXInputPadRead,
                kAddrXInputPadReadEnd,
                kSigXInputPadRead,
                sizeof(kSigXInputPadRead),
                reinterpret_cast<void*>(&Hooked_XInputPadRead),
                "XInputPad::read",
                true)) {
            tx.Commit();
            g_xinputPadReadHooked = true;
            ru::log::Info("Input: Hooked XInputPad::read at 0x%llX (zero-dt NaN guard).",
                          static_cast<unsigned long long>(kAddrXInputPadRead));
        } else {
            tx.Rollback();
            ru::log::Warn("Input: Failed to hook XInputPad::read at 0x%llX.",
                          static_cast<unsigned long long>(kAddrXInputPadRead));
        }
    }

    // Fix UICppScreen::setupViewport (0x14037CAA2) aspect-ratio typo (W / H instead of W / layoutW)
    // that shrinks UI at 4K and clips 6.25%-10% horizontally on 16:10 displays.
    if (!g_uiViewportScaleHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigUICppScreenSetup[13] = {
            0x0F, 0x2F, 0xDA,             // comiss xmm3, xmm2
            0x76, 0x2A,                   // jbe    0x14037cad1
            0x0F, 0x2F, 0xD4,             // comiss xmm2, xmm4
            0x76, 0x25,                   // jbe    0x14037cad1
            0x0F, 0x28, 0xC3,             // movaps xmm0, xmm3
        };
        static constexpr uint8_t kSigUICppScreenResume[4] = {
            0x49, 0x8B, 0x46, 0x10,       // mov rax, qword ptr [r14 + 0x10]
        };
        const bool pdataOk = ru::hooks::VerifyFunctionPdataContaining(
            kAddrUICppScreenSetupSite,
            kAddrUICppScreenSetupChunkStart,
            kAddrUICppScreenSetupChunkEnd,
            "UICppScreen::setupViewport",
            true);
        const bool resumeOk =
            ru::mem::IsMemoryReadable(kAddrUICppScreenSetupResume, sizeof(kSigUICppScreenResume)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrUICppScreenSetupResume),
                kSigUICppScreenResume,
                sizeof(kSigUICppScreenResume)) == 0;
        if (pdataOk && resumeOk) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeDxgiCalls, 200);
            if (tx.AddMidVerified(
                    g_uiViewportScaleMidHook,
                    kAddrUICppScreenSetupSite,
                    kSigUICppScreenSetup,
                    sizeof(kSigUICppScreenSetup),
                    &OnUICppScreenSetupViewportMid,
                    "UICppScreen::setupViewport scale-up")) {
                tx.Commit();
                g_uiViewportScaleHooked = true;
                ru::log::Info("Display: Installed UICppScreen::setupViewport 4K/16:10 scaling fix at 0x%llX.",
                              static_cast<unsigned long long>(kAddrUICppScreenSetupSite));
            } else {
                tx.Rollback();
                ru::log::Warn("Display: Failed to install UICppScreen::setupViewport scaling fix.");
            }
        } else {
            ru::log::Warn("Display: .pdata or resume mismatch for UICppScreen::setupViewport; skipping.");
        }
    }

    // Keep WorldRenderer::prepareView's color-only m_uiFullResOverlayRts at native display
    // resolution instead of scaled internal resolution so the HUD stays crisp regardless of
    // ResolutionScale (UI-05).
    if (!g_prepareViewHudRtHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigPrepareViewHudOverlayRt[17] = {
            0x4C, 0x8D, 0x85, 0x00, 0x03, 0x00, 0x00, // lea  r8, [rbp + 0x300]
            0x48, 0x8B, 0x56, 0x10,                   // mov  rdx, qword ptr [rsi + 0x10]
            0xFF, 0x90, 0x80, 0x00, 0x00, 0x00,       // call qword ptr [rax + 0x80]
        };
        if (ru::hooks::VerifyFunctionPdataContaining(
                kAddrPrepareViewHudOverlayRtSite,
                kAddrPrepareViewStart,
                kAddrPrepareViewEnd,
                "WorldRenderer::prepareView",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeDxgiCalls, 200);
            if (tx.AddMidVerified(
                    g_prepareViewHudRtMidHook,
                    kAddrPrepareViewHudOverlayRtSite,
                    kSigPrepareViewHudOverlayRt,
                    sizeof(kSigPrepareViewHudOverlayRt),
                    &OnPrepareViewHudOverlayRtMid,
                    "WorldRenderer::prepareView HUD overlay RT")) {
                tx.Commit();
                g_prepareViewHudRtHooked = true;
                ru::log::Info(
                    "Display: Installed WorldRenderer::prepareView native-res HUD RT fix at 0x%llX.",
                    static_cast<unsigned long long>(kAddrPrepareViewHudOverlayRtSite));
            } else {
                tx.Rollback();
                ru::log::Warn("Display: Failed to install WorldRenderer::prepareView native-res HUD RT fix.");
            }
        } else {
            ru::log::Warn("Display: .pdata mismatch for WorldRenderer::prepareView; skipping HUD RT fix.");
        }
    }

    // Make PostProcessSystem::drawTonemap Chromostereopsis CA resolution- and ResolutionScale-invariant
    // (1920px baseline) so 4K and 150%/200% SSAA Photo Mode captures preserve preview dispersion.
    if (!g_drawTonemapCaHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigDrawTonemapCa[13] = {
            0x0F, 0x28, 0xD0,             // movaps xmm2, xmm0
            0xF3, 0x0F, 0x59, 0x47, 0x14, // mulss  xmm0, dword ptr [rdi + 0x14]
            0xF3, 0x0F, 0x59, 0x57, 0x10, // mulss  xmm2, dword ptr [rdi + 0x10]
        };
        if (ru::hooks::VerifyFunctionPdataContaining(
                kAddrDrawTonemapCaSite,
                kAddrDrawTonemapStart,
                kAddrDrawTonemapEnd,
                "PostProcessSystem::drawTonemap",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeDxgiCalls, 200);
            if (tx.AddMidVerified(
                    g_drawTonemapCaMidHook,
                    kAddrDrawTonemapCaSite,
                    kSigDrawTonemapCa,
                    sizeof(kSigDrawTonemapCa),
                    &OnDrawTonemapCaMid,
                    "PostProcessSystem::drawTonemap Chromostereopsis CA")) {
                tx.Commit();
                g_drawTonemapCaHooked = true;
                ru::log::Info("Display: Installed drawTonemap Chromostereopsis CA resolution-scaling fix at 0x%llX.",
                              static_cast<unsigned long long>(kAddrDrawTonemapCaSite));
            } else {
                tx.Rollback();
                ru::log::Warn("Display: Failed to install drawTonemap CA scaling fix.");
            }
        } else {
            ru::log::Warn("Display: .pdata mismatch for PostProcessSystem::drawTonemap; skipping CA fix.");
        }
    }

    // Upgrade Scaleform GFxFontCacheManager atlas & raster scale for 4K UI (2048x2048x3,
    // MaxSlotHeight=184, TexUpd=512x512, MaxVectorCacheSize=1024, MaxRasterScale=1.25f).
    if (!g_scaleformGlyphCacheHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigScaleformSetTexConfig[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
            0xEC, 0x50, 0x8B, 0x02, 0x48, 0x8B, 0xF9, 0x0F,
        };
        static constexpr uint8_t kSigScaleformInitLoaderStates[16] = {
            0x40, 0x53, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC,
            0x68, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF,
        };
        static constexpr uint8_t kSigScaleformMaxRasterMov[7] = {
            0xC7, 0x41, 0x38, 0x00, 0x00, 0x80, 0x3F, // mov dword ptr [rcx + 0x38], 0x3f800000 (1.0f)
        };

        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeDxgiCalls, 200);
        if (tx.AddInlineVerified(
                g_scaleformSetTexConfigHook,
                kAddrScaleformSetTexConfig,
                kAddrScaleformSetTexConfigEnd,
                kSigScaleformSetTexConfig,
                sizeof(kSigScaleformSetTexConfig),
                reinterpret_cast<void*>(&Hooked_ScaleformSetTextureConfig),
                "Scaleform::GFxFontCacheManager::SetTextureConfig",
                true)) {
            bool patchedRasterScale = false;
            if (ru::hooks::VerifyFunctionPdataAndPrologue(
                    kAddrScaleformInitLoaderStates,
                    kAddrScaleformInitLoaderStatesEnd,
                    kSigScaleformInitLoaderStates,
                    sizeof(kSigScaleformInitLoaderStates),
                    "UIScaleformRenderer::initLoaderStates",
                    true) &&
                ru::hooks::VerifyPrologueBytes(
                    kAddrScaleformMaxRasterMovSite,
                    kSigScaleformMaxRasterMov,
                    sizeof(kSigScaleformMaxRasterMov),
                    "UIScaleformRenderer::initLoaderStates MaxRasterScale")) {
                patchedRasterScale = tx.AddBytePatchVerified(
                    kAddrScaleformMaxRasterImmSite,
                    kExpectedScaleformMaxRasterImm,
                    kPatchedScaleformMaxRasterImm,
                    sizeof(kPatchedScaleformMaxRasterImm),
                    "Scaleform MaxRasterScale 1.0f -> 1.25f");
            }
            tx.Commit();
            g_scaleformGlyphCacheHooked = true;
            g_scaleformMaxRasterPatchApplied.store(patchedRasterScale, std::memory_order_release);
            ru::log::Info(
                "Display: Installed Scaleform 4K glyph cache upgrade (SetTextureConfig=1, MaxRasterScale125=%d).",
                patchedRasterScale ? 1 : 0);
        } else {
            tx.Rollback();
            ru::log::Warn("Display: Failed to hook Scaleform::GFxFontCacheManager::SetTextureConfig.");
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
    ru::engine::RequestImmediateSettingsSync();

    if (!hwnd) {
        return;
    }

    const bool wasExclusive = g_isSwapChainExclusive.load(std::memory_order_acquire);

    if (cfg.windowMode == WindowMode::Windowed) {
        g_pendingFullscreenMinimize.store(false, std::memory_order_release);
        g_pendingFullscreenTaskbarStyle.store(false, std::memory_order_release);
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

    // True Exclusive Fullscreen (hardware mode switching): strip window borders on HWND before
    // entering exclusive fullscreen; Frostbite's Dx11Render thread (0x1405ECC79 / 0x1405ECD47)
    // observes DxDisplaySettings.Fullscreen (+0x71) == 1 and executes FindClosestMatchingMode +
    // ResizeTarget + SetFullscreenState(TRUE) + post-FS ResizeBuffers.
    g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
    g_fsExitGuardFrames.store(0u, std::memory_order_release);
    if (!IsIconic(hwnd)) {
        if (wasExclusive) {
            RequestFullscreenTaskbarStyleOnOwnerThread(hwnd);
        } else {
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

            DispatchWindowStyleAndPos(
                hwnd,
                nullptr,
                desiredStyle,
                desiredExStyle,
                monRect.left,
                monRect.top,
                monW,
                monH,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW,
                /*skipIfExclusive=*/true);
        }
    }
    ru::log::Info("Display: Staged Exclusive Fullscreen (%ux%u) for Dx11Render transition.", resW, resH);
}

void SetKeyboardFilterCallback(KeyboardFilterCallback callback) noexcept {
    g_keyboardFilterCallback.store(callback, std::memory_order_release);
    if (callback == nullptr) {
        g_suppressBufferedKeyboard.store(false, std::memory_order_release);
    }
}

bool GetRawKeyboardState(uint8_t outKeys[256]) noexcept {
    if (!outKeys) {
        return false;
    }
    if (!g_hasRawKeyboardState.load(std::memory_order_acquire)) {
        std::memset(outKeys, 0, 256u);
        return false;
    }
    AcquireSRWLockShared(&g_kbStateLock);
    std::memcpy(outKeys, g_rawKeyboardKeys, 256u);
    ReleaseSRWLockShared(&g_kbStateLock);
    return true;
}

RawMouseState ConsumeRawMouseState() noexcept {
    RawMouseState state{};
    state.deltaX         = g_mouseDeltaX.exchange(0, std::memory_order_acq_rel);
    state.deltaY         = g_mouseDeltaY.exchange(0, std::memory_order_acq_rel);
    state.wheelDelta     = g_mouseWheelDelta.exchange(0, std::memory_order_acq_rel);
    state.buttons        = g_mouseButtons.load(std::memory_order_acquire);
    state.buttonsPressed = g_mouseButtonsPressed.exchange(0u, std::memory_order_acq_rel);
    state.hasRawInput    = g_sawRawMouseInput.load(std::memory_order_acquire);
    return state;
}

void SetMouseInputSuppressed(bool suppressed) noexcept {
    const bool prev = g_mouseInputSuppressed.exchange(suppressed, std::memory_order_acq_rel);
    // Reset accumulated deltas on mode edge so no stale movement leaps on entry or exit.
    if (prev != suppressed) {
        g_mouseDeltaX.store(0, std::memory_order_relaxed);
        g_mouseDeltaY.store(0, std::memory_order_relaxed);
        g_mouseWheelDelta.store(0, std::memory_order_relaxed);
        g_mouseButtonsPressed.store(0u, std::memory_order_release);
    }
    if (suppressed) {
        if (const HWND hwnd = ResolveGameWindowHwnd()) {
            EnsureGameWindowSubclassed(hwnd);
            if (!g_sawRawMouseInput.load(std::memory_order_acquire)) {
                g_pendingRegisterRawMouse.store(true, std::memory_order_release);
                PostMessageW(hwnd, WM_NULL, 0, 0);
            }
        }
    }
}

void NotifyGamepadActivity() noexcept {
    g_keyboardActiveInputDevice.store(false, std::memory_order_release);
}

bool IsKeyboardActiveInputDevice() noexcept {
    return g_keyboardActiveInputDevice.load(std::memory_order_acquire);
}

bool IsGameWindowForeground() noexcept {
    const HWND hwnd = ResolveGameWindowHwnd();
    if (hwnd) {
        return IsGameWindowForeground(hwnd);
    }
    const HWND fg = GetForegroundWindow();
    if (!fg || IsIconic(fg)) {
        return false;
    }
    DWORD fgPid = 0u;
    GetWindowThreadProcessId(fg, &fgPid);
    return (fgPid == GetCurrentProcessId());
}

void ShutdownDisplayAndInputHooks(bool inDllMain) noexcept {
    g_installed.store(false, std::memory_order_release);
    g_shuttingDownWindowWorker.store(true, std::memory_order_release);
    g_initialBootFocusDone.store(true, std::memory_order_release);
    g_pendingInitialBootFocus.store(false, std::memory_order_release);
    g_pendingFullscreenMinimize.store(false, std::memory_order_release);
    g_pendingFullscreenTaskbarStyle.store(false, std::memory_order_release);
    g_keyboardFilterCallback.store(nullptr, std::memory_order_release);
    g_suppressBufferedKeyboard.store(false, std::memory_order_release);
    g_mouseInputSuppressed.store(false, std::memory_order_release);

    if (g_scaleformMaxRasterPatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)ru::mem::PatchBytes(
            kAddrScaleformMaxRasterImmSite,
            kExpectedScaleformMaxRasterImm,
            sizeof(kExpectedScaleformMaxRasterImm));
    }

    ru::NoDestruct<SafetyHookInline>* const kHooks[] = {
        &g_createDXGIFactoryHook,
        &g_createDXGIFactory1Hook,
        &g_createSwapChainHook,
        &g_presentHook,
        &g_setFullscreenStateHook,
        &g_resizeBuffersHook,
        &g_resizeTargetHook,
        &g_applyWindowedMoveHook,
        &g_rawKeyboardUpdateHook,
        &g_xinputPadIsConnectedHook,
        &g_xinputPadReadHook,
        &g_scaleformSetTexConfigHook,
    };
    ru::NoDestruct<SafetyHookMid>* const kMidHooks[] = {
        &g_postEnterFsMidHook,
        &g_postMonitorSwitchFsMidHook,
        &g_rawKbKeyUpPauseMidHook,
        &g_rawKbKeyUpMidHook,
        &g_rawMouseButtonsMidHook,
        &g_uiViewportScaleMidHook,
        &g_prepareViewHudRtMidHook,
        &g_drawTonemapCaMidHook,
    };
    for (auto* hook : kHooks) {
        if (hook && **hook) {
            (*hook)->disable();
        }
    }
    for (auto* hook : kMidHooks) {
        if (hook && **hook) {
            (*hook)->disable();
        }
    }

    if (ru::hooks::DrainActiveCalls(g_activeDxgiCalls, 200)) {
        for (auto* hook : kHooks) {
            if (hook && **hook) {
                (*hook)->reset();
            }
        }
        for (auto* hook : kMidHooks) {
            if (hook && **hook) {
                (*hook)->reset();
            }
        }
    }

    PTP_WORK workToClose = nullptr;
    AcquireSRWLockExclusive(&g_windowPosLock);
    g_hasPendingWindowPos = false;
    workToClose = g_windowPosWork;
    g_windowPosWork = nullptr;
    ReleaseSRWLockExclusive(&g_windowPosLock);
    if (workToClose && !inDllMain) {
        WaitForThreadpoolWorkCallbacks(workToClose, TRUE);
        CloseThreadpoolWork(workToClose);
    }
    {
        ScopedDxgiHookLock lock;
        g_factoryVtableHooked = false;
        g_swapChainVtableHooked = false;
        g_windowedMoveHooked = false;
        g_rawKeyboardUpdateHooked = false;
        g_postEnterFsHooked = false;
        g_rawInputTapHooksInstalled = false;
        g_xinputPadIsConnectedHooked = false;
        g_xinputPadReadHooked = false;
        g_uiViewportScaleHooked = false;
        g_prepareViewHudRtHooked = false;
        g_drawTonemapCaHooked = false;
        g_scaleformGlyphCacheHooked = false;
    }
    g_primarySwapChain.store(nullptr, std::memory_order_release);
    g_swapChainFlipModel.store(false, std::memory_order_release);
    g_swapChainAllowTearing.store(false, std::memory_order_release);
    g_swapChainAddedFlags.store(0u, std::memory_order_release);
    g_loggedTearingPresent.store(false, std::memory_order_relaxed);
    g_loggedTearingRetryFallback.store(false, std::memory_order_relaxed);

    HWND hwnd = nullptr;
    WNDPROC origProc = nullptr;
    bool isUnicode = false;
    AcquireSRWLockShared(&g_wndProcLock);
    hwnd      = g_subclassedHwnd;
    origProc  = g_origGameWndProc;
    isUnicode = g_subclassedUnicode;
    ReleaseSRWLockShared(&g_wndProcLock);

    if (hwnd && origProc && IsWindow(hwnd)) {
        const LONG_PTR cur = isUnicode ? GetWindowLongPtrW(hwnd, GWLP_WNDPROC)
                                       : GetWindowLongPtrA(hwnd, GWLP_WNDPROC);
        if (cur == reinterpret_cast<LONG_PTR>(&Hooked_GameWndProc)) {
            if (isUnicode) {
                (void)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
            } else {
                (void)SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
            }
        }
    }

    (void)ru::hooks::DrainActiveCalls(g_activeWndProcCalls, 50);

    AcquireSRWLockExclusive(&g_wndProcLock);
    if (g_subclassedHwnd == hwnd && g_origGameWndProc == origProc) {
        g_subclassedHwnd    = nullptr;
        g_origGameWndProc   = nullptr;
        g_subclassedUnicode = false;
    } else if (!hwnd || !IsWindow(hwnd)) {
        g_subclassedHwnd    = nullptr;
        g_origGameWndProc   = nullptr;
        g_subclassedUnicode = false;
    }
    ReleaseSRWLockExclusive(&g_wndProcLock);
}

} // namespace ru::display
