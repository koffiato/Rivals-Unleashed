// SPDX-License-Identifier: MIT
#include "profiler/BufferViewer.h"
#include "profiler/EngineProbes.h"
#include "profiler/GpuProfiler.h"
#include "profiler/HookProfiler.h"
#include "profiler/HudOverlay.h"
#include "profiler/ProfilerCore.h"
#include "profiler/ProfilerHostClient.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/ProfilerBridge.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <iterator>

namespace ru::profiler {
namespace {

constexpr uint8_t  kJitterModeOff           = 0u;
constexpr uint8_t  kJitterModeSmaaT2x2Point = 1u;
constexpr uint8_t  kJitterModeHalton23      = 2u;
constexpr uint32_t kMvConsumerHaltonTest    = 1u << 2;

HANDLE                               g_singleInstanceMutex = nullptr;
ru::NoDestruct<std::filesystem::path> g_exeDir{};
ru::NoDestruct<std::filesystem::path> g_dllDir{};
std::atomic<bool>                    g_modeClaimed{false};
std::atomic<bool>                    g_cleanExited{false};
std::atomic<bool>                    g_haltonTestActive{false};
std::atomic<bool>                    g_refreshJitterToast{false};

// ============================================================================
// Modded Host-Attached Mode (RivalsUnleashed.asi present)
// ============================================================================

bool ProvideUpscalerHudTelemetry(UpscalerHudTelemetry& out) noexcept {
    out = UpscalerHudTelemetry{};
    const auto* api = GetActiveProfilerHostApi();
    if (api == nullptr || api->getUpscalerTelemetry == nullptr) {
        return false;
    }
    ru::RuProfilerUpscalerTelemetry src{};
    api->getUpscalerTelemetry(&src);

    out.valid                   = src.valid;
    out.requestedAa             = src.requestedAa;
    out.effectiveAa             = src.effectiveAa;
    out.preset                  = src.preset;
    out.temporalKind            = src.temporalKind;
    out.fsr3Supported           = src.fsr3Supported;
    out.fsr4Supported           = src.fsr4Supported;
    out.fsr1ConditionalActive   = src.fsr1ConditionalActive;
    out.renderWidth             = src.renderWidth;
    out.renderHeight            = src.renderHeight;
    out.displayWidth            = src.displayWidth;
    out.displayHeight           = src.displayHeight;
    out.effectiveScaleFactor    = src.effectiveScaleFactor;
    out.mipBiasApplied          = src.mipBiasApplied;
    out.builtInSharpeningActive = src.builtInSharpeningActive;
    out.userSharpness           = src.userSharpness;
    std::snprintf(out.fsr3DisplayName, sizeof(out.fsr3DisplayName), "%s", src.fsr3DisplayName);
    std::snprintf(out.fsr4DisplayName, sizeof(out.fsr4DisplayName), "%s", src.fsr4DisplayName);
    return src.valid;
}

const char* JitterModeDisplayName(uint8_t mode) noexcept {
    switch (mode) {
        case kJitterModeOff:           return "Off";
        case kJitterModeSmaaT2x2Point: return "SMAA T2x";
        case kJitterModeHalton23:      return "Halton(2,3)";
        default:                       return "Unknown";
    }
}

void PublishJitterToast(bool haltonOn) noexcept {
    const auto* api = GetActiveProfilerHostApi();
    ru::RuProfilerJitterViewState jvs{};
    if (api != nullptr && api->getJitterViewState != nullptr) {
        api->getJitterViewState(0u, &jvs);
    }
    char msg[160]{};
    if (haltonOn) {
        const uint32_t phase  = (jvs.mode == kJitterModeHalton23) ? jvs.phaseIndex : 1u;
        const uint32_t period = (jvs.mode == kJitterModeHalton23) ? jvs.period : 8u;
        std::snprintf(msg, sizeof(msg), "Jitter: Halton(2,3) ON (phase %u/%u)", phase, period);
    } else {
        std::snprintf(msg, sizeof(msg), "Jitter: Auto (%s, phase %u/%u)",
                      JitterModeDisplayName(jvs.mode), jvs.phaseIndex, jvs.period);
    }
    ShowHudToast(msg, 2.5);
}

ru::RuProfilerWndProcResult ProfilerWndProcObserver(void*, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept {
    ru::RuProfilerWndProcResult out{};
    if (msg == WM_KEYDOWN && (lParam & (1LL << 30)) == 0) {
        if (wParam == VK_F7) {
            const bool ctrlDown  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (ctrlDown) {
                const bool enable = !g_haltonTestActive.load(std::memory_order_acquire);
                g_haltonTestActive.store(enable, std::memory_order_release);
                if (const auto* api = GetActiveProfilerHostApi()) {
                    if (enable) {
                        if (api->setJitterModeOverride != nullptr) {
                            api->setJitterModeOverride(kJitterModeHalton23);
                        }
                        if (api->setMvConsumerActive != nullptr) {
                            api->setMvConsumerActive(kMvConsumerHaltonTest, true);
                        }
                    } else {
                        if (api->clearJitterModeOverride != nullptr) {
                            api->clearJitterModeOverride();
                        }
                        if (api->setMvConsumerActive != nullptr) {
                            api->setMvConsumerActive(kMvConsumerHaltonTest, false);
                        }
                    }
                }
                PublishJitterToast(enable);
                g_refreshJitterToast.store(true, std::memory_order_release);
            } else {
                StepBufferViewMode(shiftDown ? -1 : 1);
            }
            out.handled = true;
            return out;
        }
        if (wParam == VK_F8) {
            ToggleOverlayEnabled();
            out.handled = true;
            return out;
        }
        if (wParam == VK_F9) {
            RequestCsvDump();
            const MvGpuTimings mv = GetMvGpuTimings();
            if (mv.valid) {
                ru::log::Info(
                    "Profiler: MV GPU pass timings (ms): MV_Camera=%.4f, MV_Dynamic=%.4f, ReactiveMask=%.4f, MotionBlur=%.4f.",
                    mv.mvCameraMs, mv.mvDynamicMs, mv.reactiveMaskMs, mv.motionBlurMs);
            }
            const TemporalGpuTimings temp = GetTemporalGpuTimings();
            if (temp.valid) {
                ru::log::Info(
                    "Profiler: Temporal/Upscaler GPU pass timings (ms): FSR1_EASU=%.4f, FSR3=%.4f, FSR4=%.4f.",
                    temp.fsr1EasuMs, temp.fsr3Ms, temp.fsr4Ms);
            }
            const EnvmapGpuTimings env = GetEnvmapGpuTimings();
            if (env.valid) {
                ru::log::Info(
                    "Profiler: Envmap GPU pass timings (ms): EnvCopy=%.4f, EnvReproj=%.4f.",
                    env.envCopyMs, env.envReprojMs);
            }
            const GpuPassTimings passes = GetGpuPassTimings();
            if (passes.valid) {
                char line[1024]{};
                size_t pos = 0;
                for (size_t i = 0; i < GpuPass_Count; ++i) {
                    if (passes.passMs[i] < 0.001) {
                        continue;
                    }
                    const int n = std::snprintf(
                        line + pos,
                        sizeof(line) - pos,
                        "%s%s=%.4f",
                        (pos > 0) ? " " : "",
                        kGpuPassShortNames[i],
                        passes.passMs[i]);
                    if (n <= 0 || static_cast<size_t>(n) >= sizeof(line) - pos) {
                        break;
                    }
                    pos += static_cast<size_t>(n);
                }
                if (pos > 0) {
                    ru::log::Info("Profiler: GPU pass timings (ms): %s", line);
                }
            }
            out.handled = true;
            return out;
        }
    }
    return out;
}

void OnPresentSwapChain(void* swapChain, bool beforePresent) noexcept {
    if (g_cleanExited.load(std::memory_order_acquire)) {
        return;
    }
    if (beforePresent) {
        if (g_refreshJitterToast.exchange(false, std::memory_order_acq_rel)) {
            PublishJitterToast(g_haltonTestActive.load(std::memory_order_acquire));
        }
        OnGpuFrameEnd(swapChain);
        RenderBufferViewer(swapChain);
        RenderHudOverlay(swapChain);
        BeginPresentFrame(swapChain);
    } else {
        EndPresentFrame(swapChain);
        OnGpuFrameBegin(swapChain);
    }
}

void OnSubsystemPreInit() noexcept {
    tracy::StartupProfiler();
    RegisterHookProfilerCallbacks();
}

void OnSubsystemPostInit() noexcept {
    InitProfilerCore(*g_exeDir / L"profiler_captures", false);
    InstallEngineProbes();
    InstallGpuPassProbes();
    if (const auto* api = GetActiveProfilerHostApi()) {
        if (api->setMvGpuPassHook != nullptr) {
            api->setMvGpuPassHook(&OnMvGpuPass);
        }
        if (api->setTemporalGpuPassHook != nullptr) {
            api->setTemporalGpuPassHook(&OnTemporalGpuPass);
        }
        if (api->setEnvmapGpuPassHook != nullptr) {
            api->setEnvmapGpuPassHook(&OnEnvmapGpuPass);
        }
        SetUpscalerHudTelemetryProvider(&ProvideUpscalerHudTelemetry);
        if (api->registerPresentSwapChainObserver != nullptr) {
            api->registerPresentSwapChainObserver(&OnPresentSwapChain);
        }
        if (api->registerWndProcObserver != nullptr) {
            api->registerWndProcObserver(&ProfilerWndProcObserver);
        }
    }
    ru::log::Info("Profiler: standalone RivalsProfiler.asi attached (F7 buffer viewer, Ctrl+F7 Halton jitter, F8 overlay, F9 CSV dump).");
    ru::log::Flush();
}

void OnModdedCleanExit() noexcept {
    if (g_cleanExited.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    SetUpscalerHudTelemetryProvider(nullptr);
    if (const auto* api = GetActiveProfilerHostApi()) {
        if (api->setEnvmapGpuPassHook != nullptr) {
            api->setEnvmapGpuPassHook(nullptr);
        }
        if (api->setTemporalGpuPassHook != nullptr) {
            api->setTemporalGpuPassHook(nullptr);
        }
        if (api->setMvGpuPassHook != nullptr) {
            api->setMvGpuPassHook(nullptr);
        }
        if (g_haltonTestActive.exchange(false, std::memory_order_acq_rel)) {
            if (api->clearJitterModeOverride != nullptr) {
                api->clearJitterModeOverride();
            }
            if (api->setMvConsumerActive != nullptr) {
                api->setMvConsumerActive(kMvConsumerHaltonTest, false);
            }
        }
    }
    ShutdownBufferViewer();
    ShutdownHudOverlay();
    ShutdownGpuProfiler();
}

// ============================================================================
// Standalone Vanilla Mode (RivalsUnleashed.asi absent)
// ============================================================================

constexpr uintptr_t kIatMsvcrGetMainArgs  = 0x1413AA670ULL;
constexpr uintptr_t kIatMsvcrInitTerm     = 0x1413AA6B0ULL;
constexpr uintptr_t kIatKernelGetCmdLineA = 0x1413AA1F8ULL;
constexpr uintptr_t kRdataStart           = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd             = 0x1419F0000ULL;
constexpr uintptr_t kGlobalPrimaryHwnd    = 0x1419F6108ULL;

using FnGetMainArgs     = int(__cdecl*)(int*, char***, char***, int, void*);
using FnInitTerm        = void(__cdecl*)(void*, void*);
using FnGetCommandLineA = LPSTR(WINAPI*)();

INIT_ONCE                      g_vanillaInitOnce = INIT_ONCE_STATIC_INIT;
std::atomic<bool>              g_vanillaReady{false};
std::atomic<bool>              g_iatClosed{false};
std::atomic<int>               g_armedIatCount{0};
SRWLOCK                        g_iatLock = SRWLOCK_INIT;
std::atomic<FnGetMainArgs>     g_origGetMainArgs{nullptr};
std::atomic<FnInitTerm>        g_origInitTerm{nullptr};
std::atomic<FnGetCommandLineA> g_origGetCmdLineA{nullptr};
bool                           g_hookedMainArgs = false;
bool                           g_hookedInitTerm = false;
bool                           g_hookedCmdLine  = false;

ru::NoDestruct<SafetyHookInline> g_presentHook{};
std::atomic<IDXGISwapChain*>     g_primarySwapChain{nullptr};
std::atomic<HWND>                g_subclassedHwnd{nullptr};
std::atomic<WNDPROC>             g_origWndProc{nullptr};
std::atomic<bool>                g_wndIsUnicode{true};

void DoVanillaCleanExit() noexcept {
    if (g_cleanExited.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ShutdownHudOverlay();
    ShutdownGpuProfiler();
    ru::log::Flush();
}

LRESULT CALLBACK VanillaProfilerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const bool isUnicode = g_wndIsUnicode.load(std::memory_order_acquire);
    const WNDPROC orig = g_origWndProc.load(std::memory_order_acquire);
    if (msg == WM_KEYDOWN && (lParam & (1LL << 30)) == 0) {
        if (wParam == VK_F8) {
            ToggleOverlayEnabled();
            return 0;
        }
        if (wParam == VK_F9) {
            RequestCsvDump();
            return 0;
        }
    } else if (msg == WM_NCDESTROY) {
        if (orig != nullptr && orig != &VanillaProfilerWndProc) {
            if (isUnicode) {
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
            } else {
                SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
            }
        }
        DoVanillaCleanExit();
    }
    if (orig != nullptr && orig != &VanillaProfilerWndProc) {
        return isUnicode ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                         : CallWindowProcA(orig, hwnd, msg, wParam, lParam);
    }
    return isUnicode ? DefWindowProcW(hwnd, msg, wParam, lParam)
                     : DefWindowProcA(hwnd, msg, wParam, lParam);
}

void EnsureWndProcHook(IDXGISwapChain* sc) noexcept {
    if (sc == nullptr ||
        g_cleanExited.load(std::memory_order_acquire) ||
        g_subclassedHwnd.load(std::memory_order_acquire) != nullptr) {
        return;
    }
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc)) || desc.OutputWindow == nullptr) {
        return;
    }
    HWND hwnd = desc.OutputWindow;
    const bool isUnicode = (IsWindowUnicode(hwnd) != FALSE);
    g_wndIsUnicode.store(isUnicode, std::memory_order_release);

    const LONG_PTR prePtr = isUnicode ? GetWindowLongPtrW(hwnd, GWLP_WNDPROC)
                                      : GetWindowLongPtrA(hwnd, GWLP_WNDPROC);
    auto* preOrig = reinterpret_cast<WNDPROC>(prePtr);
    if (preOrig == &VanillaProfilerWndProc) {
        g_subclassedHwnd.store(hwnd, std::memory_order_release);
        return;
    }
    g_origWndProc.store(preOrig, std::memory_order_release);
    ru::state::SetGameWindowHwnd(hwnd);

    SetLastError(0);
    const LONG_PTR prevPtr = isUnicode
        ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&VanillaProfilerWndProc))
        : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&VanillaProfilerWndProc));
    if (prevPtr == 0 && GetLastError() != 0) {
        g_origWndProc.store(nullptr, std::memory_order_release);
        return;
    }
    auto* prevOrig = reinterpret_cast<WNDPROC>(prevPtr);
    if (prevOrig != nullptr && prevOrig != &VanillaProfilerWndProc) {
        g_origWndProc.store(prevOrig, std::memory_order_release);
    }
    g_subclassedHwnd.store(hwnd, std::memory_order_release);
}

bool IsPrimarySwapChain(IDXGISwapChain* sc) noexcept {
    if (sc == nullptr) {
        return false;
    }
    IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    if (primary != nullptr) {
        return sc == primary;
    }
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc)) ||
        desc.OutputWindow == nullptr ||
        desc.BufferDesc.Width < 256u ||
        desc.BufferDesc.Height < 256u) {
        return false;
    }
    uintptr_t rawHwnd = 0ULL;
    if (ru::seh::SafeReadPtr(kGlobalPrimaryHwnd, rawHwnd) && rawHwnd != 0ULL) {
        if (desc.OutputWindow != reinterpret_cast<HWND>(rawHwnd)) {
            return false;
        }
    }
    IDXGISwapChain* expected = nullptr;
    if (g_primarySwapChain.compare_exchange_strong(expected, sc, std::memory_order_acq_rel)) {
        return true;
    }
    return expected == sc;
}

HRESULT WINAPI Hooked_VanillaPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
    const bool realPresent = ((flags & DXGI_PRESENT_TEST) == 0u);
    const bool isPrimary   = realPresent &&
                             !g_cleanExited.load(std::memory_order_acquire) &&
                             IsPrimarySwapChain(sc);
    if (isPrimary) {
        EnsureWndProcHook(sc);
        OnGpuFrameEnd(sc);
        RenderHudOverlay(sc);
        BeginPresentFrame(sc);
    }
    const HRESULT hr = g_presentHook->stdcall<HRESULT>(sc, syncInterval, flags);
    if (isPrimary) {
        EndPresentFrame(sc);
        OnGpuFrameBegin(sc);
    }
    return hr;
}

bool InstallDummySwapChainPresentHook() noexcept {
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RU_VanillaProfilerDummy";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount       = 1;
    sd.BufferDesc.Width  = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow      = hwnd;
    sd.SampleDesc.Count  = 1;
    sd.Windowed          = TRUE;
    sd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION,
        &sd, &sc, &dev, nullptr, &ctx);

    bool ok = false;
    if (SUCCEEDED(hr) && sc != nullptr) {
        auto** vtbl = *reinterpret_cast<void***>(sc);
        if (vtbl != nullptr && vtbl[8] != nullptr) {
            auto res = safetyhook::InlineHook::create(
                vtbl[8],
                reinterpret_cast<void*>(&Hooked_VanillaPresent),
                safetyhook::InlineHook::StartDisabled);
            if (res) {
                g_presentHook = std::move(*res);
                if (const auto enableRes = g_presentHook->enable(); enableRes) {
                    ok = true;
                } else {
                    g_presentHook->reset();
                }
            }
        }
    }
    if (sc != nullptr) { sc->Release(); }
    if (ctx != nullptr) { ctx->Release(); }
    if (dev != nullptr) { dev->Release(); }
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

void RestoreIatHooks() noexcept {
    AcquireSRWLockExclusive(&g_iatLock);
    g_iatClosed.store(true, std::memory_order_release);
    if (g_hookedMainArgs) {
        if (auto orig = g_origGetMainArgs.load(std::memory_order_acquire)) {
            ru::mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedMainArgs = false;
    }
    if (g_hookedInitTerm) {
        if (auto orig = g_origInitTerm.load(std::memory_order_acquire)) {
            ru::mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedInitTerm = false;
    }
    if (g_hookedCmdLine) {
        if (auto orig = g_origGetCmdLineA.load(std::memory_order_acquire)) {
            ru::mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(orig), nullptr);
        }
        g_hookedCmdLine = false;
    }
    g_armedIatCount.store(0, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatLock);
}

BOOL CALLBACK VanillaInitOnceCallback(PINIT_ONCE, PVOID param, PVOID*) noexcept {
    const auto* src = static_cast<const char*>(param);
    RestoreIatHooks();
    (void)safetyhook::Allocator::global();
    ru::log::Info("RivalsProfiler: unpack barrier passed via %s (vanilla mode).", src ? src : "unknown");
    tracy::StartupProfiler();
    InitProfilerCore(*g_exeDir / L"profiler_captures", true);
    InstallEngineProbes();
    InstallGpuPassProbes();
    if (!InstallDummySwapChainPresentHook()) {
        ru::log::Warn("RivalsProfiler: failed to hook DXGI Present via dummy swapchain.");
    }
    g_vanillaReady.store(true, std::memory_order_release);
    ru::log::Info("RivalsProfiler: vanilla profiler ready (F8 overlay, F9 CSV dump).");
    ru::log::Flush();
    return TRUE;
}

void FireVanillaProfilerInit(const char* src) noexcept {
    InitOnceExecuteOnce(&g_vanillaInitOnce, &VanillaInitOnceCallback, const_cast<char*>(src), nullptr);
}

void __cdecl Hooked_InitTerm(void* pfbegin, void* pfend) {
    const auto orig = g_origInitTerm.load(std::memory_order_acquire);
    if (orig) {
        orig(pfbegin, pfend);
    }
    const auto beginAddr = reinterpret_cast<uintptr_t>(pfbegin);
    if (!g_vanillaReady.load(std::memory_order_acquire) &&
        ru::mem::IsRangeWithin(beginAddr, sizeof(void*), kRdataStart, kRdataEnd) &&
        ru::mem::IsExecutableUnpacked()) {
        FireVanillaProfilerInit("MSVCR110!_initterm");
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (!g_vanillaReady.load(std::memory_order_acquire) && ru::mem::IsExecutableUnpacked()) {
        FireVanillaProfilerInit("MSVCR110!__getmainargs");
    }
    const auto orig = g_origGetMainArgs.load(std::memory_order_acquire);
    return orig ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

LPSTR WINAPI Hooked_GetCommandLineA() {
    const auto orig = g_origGetCmdLineA.load(std::memory_order_acquire);
    LPSTR cmd = orig ? orig() : nullptr;
    if (!g_vanillaReady.load(std::memory_order_acquire) && ru::mem::IsExecutableUnpacked()) {
        FireVanillaProfilerInit("KERNEL32!GetCommandLineA");
    }
    return cmd;
}

bool IsPtrInModule(HMODULE mod, const void* ptr) noexcept {
    if (!mod || !ptr) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    return ru::mem::IsRangeWithin(
        reinterpret_cast<uintptr_t>(ptr), 1, base, base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage));
}

void TryArmIatHooks() noexcept {
    if (g_vanillaReady.load(std::memory_order_acquire) || g_iatClosed.load(std::memory_order_acquire)) {
        return;
    }
    AcquireSRWLockExclusive(&g_iatLock);
    if (g_vanillaReady.load(std::memory_order_acquire) || g_iatClosed.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_iatLock);
        return;
    }
    if (HMODULE msvcr = GetModuleHandleW(L"MSVCR110.dll")) {
        if (!g_hookedInitTerm && ru::mem::IsMemoryReadable(kIatMsvcrInitTerm, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrInitTerm);
            if (IsPtrInModule(msvcr, cur)) {
                g_origInitTerm.store(reinterpret_cast<FnInitTerm>(cur), std::memory_order_release);
                void* orig = nullptr;
                if (ru::mem::PatchVtableSlot(kIatMsvcrInitTerm, reinterpret_cast<void*>(&Hooked_InitTerm), &orig)) {
                    if (orig) { g_origInitTerm.store(reinterpret_cast<FnInitTerm>(orig), std::memory_order_release); }
                    g_hookedInitTerm = true;
                }
            }
        }
        if (!g_hookedMainArgs && ru::mem::IsMemoryReadable(kIatMsvcrGetMainArgs, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrGetMainArgs);
            if (IsPtrInModule(msvcr, cur)) {
                g_origGetMainArgs.store(reinterpret_cast<FnGetMainArgs>(cur), std::memory_order_release);
                void* orig = nullptr;
                if (ru::mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(&Hooked_GetMainArgs), &orig)) {
                    if (orig) { g_origGetMainArgs.store(reinterpret_cast<FnGetMainArgs>(orig), std::memory_order_release); }
                    g_hookedMainArgs = true;
                }
            }
        }
    }
    if (HMODULE k32 = GetModuleHandleW(L"KERNEL32.dll")) {
        if (!g_hookedCmdLine && ru::mem::IsMemoryReadable(kIatKernelGetCmdLineA, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatKernelGetCmdLineA);
            if (IsPtrInModule(k32, cur)) {
                g_origGetCmdLineA.store(reinterpret_cast<FnGetCommandLineA>(cur), std::memory_order_release);
                void* orig = nullptr;
                if (ru::mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(&Hooked_GetCommandLineA), &orig)) {
                    if (orig) { g_origGetCmdLineA.store(reinterpret_cast<FnGetCommandLineA>(orig), std::memory_order_release); }
                    g_hookedCmdLine = true;
                }
            }
        }
    }
    g_armedIatCount.store(
        (g_hookedInitTerm ? 1 : 0) + (g_hookedMainArgs ? 1 : 0) + (g_hookedCmdLine ? 1 : 0),
        std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatLock);
}

bool FileExistsW(const std::filesystem::path& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

bool IsModHostPresent() noexcept {
    if (GetModuleHandleW(L"RivalsUnleashed.asi") != nullptr) {
        return true;
    }
    if (!g_dllDir->empty() && FileExistsW(*g_dllDir / L"RivalsUnleashed.asi")) {
        return true;
    }
    if (!g_exeDir->empty() && FileExistsW(*g_exeDir / L"RivalsUnleashed.asi")) {
        return true;
    }
    return false;
}

std::filesystem::path GetModuleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

DWORD WINAPI ProfilerBootstrapThread(LPVOID) {
    // If RivalsUnleashed.asi is loaded or present on disk, let it own the unpack barrier
    // and attach via RuProfilerAttachHost without touching NFS14.exe IAT slots.
    if (IsModHostPresent()) {
        return 0;
    }

    if (g_modeClaimed.exchange(true, std::memory_order_acq_rel)) {
        return 0;
    }

    ru::log::Init(*g_exeDir / L"RivalsProfiler.log", ru::log::LogLevel::Info);
    ru::log::Info("RivalsProfiler: attached standalone (PID=%lu, vanilla mode).", GetCurrentProcessId());

    TryArmIatHooks();
    ULONGLONG unpackTick = 0;
    for (int i = 0; i < 12000; ++i) {
        if (g_vanillaReady.load(std::memory_order_acquire) || g_iatClosed.load(std::memory_order_acquire)) {
            return 0;
        }
        Sleep(5);
        if (g_armedIatCount.load(std::memory_order_acquire) < 3) {
            TryArmIatHooks();
        }
        if (ru::mem::IsExecutableUnpacked()) {
            const ULONGLONG now = GetTickCount64();
            if (unpackTick == 0) {
                unpackTick = now;
            }
            const ULONGLONG grace = (g_armedIatCount.load(std::memory_order_acquire) > 0) ? 15000ULL : 500ULL;
            if (now - unpackTick >= grace) {
                FireVanillaProfilerInit("Watchdog");
                return 0;
            }
        }
    }
    return 0;
}

void OnProcessAttach(HINSTANCE hinst) {
    DisableThreadLibraryCalls(hinst);
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }

    wchar_t mutexName[96]{};
    std::swprintf(mutexName, std::size(mutexName), L"Local\\RivalsProfiler_Loaded_%lu", GetCurrentProcessId());
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, mutexName);
    if (!hMutex) {
        return;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return;
    }
    g_singleInstanceMutex = hMutex;

    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&OnProcessAttach),
            &pinned)) {
        CloseHandle(hMutex);
        g_singleInstanceMutex = nullptr;
        return;
    }

    *g_exeDir = GetModuleDirectory(nullptr);
    *g_dllDir = GetModuleDirectory(hinst);

    HANDLE thread = CreateThread(nullptr, 0, &ProfilerBootstrapThread, nullptr, 0, nullptr);
    if (thread != nullptr) {
        CloseHandle(thread);
    }
}

void OnProcessDetach(LPVOID lpvReserved) {
    if (lpvReserved != nullptr) {
        return;
    }
    if (g_singleInstanceMutex != nullptr) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
}

} // namespace
} // namespace ru::profiler

extern "C" __declspec(dllexport) bool __cdecl RuProfilerAttachHost(
    const ru::RuProfilerHostApi* api,
    const wchar_t* exeDir) noexcept {
    if (api == nullptr ||
        api->abiVersion != ru::kProfilerBridgeAbiVersion ||
        api->structSize < sizeof(ru::RuProfilerHostApi)) {
        return false;
    }
    if (ru::profiler::g_modeClaimed.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }

    ru::profiler::SetActiveProfilerHostApi(api);
    ru::log::SetExternalSink(api->logMessage, api->logFlush);
    if (exeDir != nullptr && exeDir[0] != L'\0') {
        *ru::profiler::g_exeDir = exeDir;
    }

    if (api->registerSubsystemPreInit != nullptr) {
        api->registerSubsystemPreInit(&ru::profiler::OnSubsystemPreInit);
    }
    if (api->registerSubsystemPostInit != nullptr) {
        api->registerSubsystemPostInit(&ru::profiler::OnSubsystemPostInit);
    }
    if (api->registerOnCleanExit != nullptr) {
        api->registerOnCleanExit(&ru::profiler::OnModdedCleanExit);
    }
    return true;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        ru::profiler::OnProcessAttach(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        ru::profiler::OnProcessDetach(lpvReserved);
    }
    return TRUE;
}
