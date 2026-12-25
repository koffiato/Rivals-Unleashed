// SPDX-License-Identifier: MIT
#include "profiler/EngineProbes.h"
#include "profiler/GpuProfiler.h"
#include "profiler/HudOverlay.h"
#include "profiler/ProfilerCore.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <mutex>

namespace {

constexpr uintptr_t kIatMsvcrGetMainArgs  = 0x1413AA670ULL;
constexpr uintptr_t kIatMsvcrInitTerm     = 0x1413AA6B0ULL;
constexpr uintptr_t kIatKernelGetCmdLineA = 0x1413AA1F8ULL;
constexpr uintptr_t kRdataStart           = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd             = 0x1419F0000ULL;

using FnGetMainArgs     = int(__cdecl*)(int*, char***, char***, int, void*);
using FnInitTerm        = void(__cdecl*)(void*, void*);
using FnGetCommandLineA = LPSTR(WINAPI*)();
using FnPresent         = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);

HANDLE                  g_mutex = nullptr;
std::atomic<bool>       g_rivalsActive{false};
std::atomic<bool>       g_readyFired{false};
std::atomic<bool>       g_iatClosed{false};
std::atomic<int>        g_armedIatCount{0};
std::once_flag          g_initOnce;
std::filesystem::path   g_exeDir{};

SRWLOCK                        g_iatLock = SRWLOCK_INIT;
std::atomic<FnGetMainArgs>     g_origGetMainArgs{nullptr};
std::atomic<FnInitTerm>        g_origInitTerm{nullptr};
std::atomic<FnGetCommandLineA> g_origGetCmdLineA{nullptr};
bool                           g_hookedMainArgs = false;
bool                           g_hookedInitTerm = false;
bool                           g_hookedCmdLine  = false;

constexpr uintptr_t kGlobalPrimaryHwnd = 0x1419F6108ULL;

ru::NoDestruct<SafetyHookInline> g_presentHook{};
std::atomic<IDXGISwapChain*>     g_primarySwapChain{nullptr};
std::atomic<HWND>                g_subclassedHwnd{nullptr};
std::atomic<WNDPROC>             g_origWndProc{nullptr};
std::atomic<bool>                g_wndIsUnicode{true};
std::atomic<bool>                g_cleanExited{false};

const char* GetBuildTargetName() {
#if defined(RU_PROXY_DINPUT8)
    return "dinput8.dll proxy";
#elif defined(RU_TARGET_ASI)
    return "RivalsUnleashed.asi";
#else
    return "VanillaProfiler";
#endif
}

std::filesystem::path GetModuleDirectory(HMODULE mod) {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

void DoCleanExit() noexcept {
    if (g_cleanExited.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::profiler::ShutdownHudOverlay();
    ru::profiler::ShutdownGpuProfiler();
    ru::profiler::ShutdownProfilerCore();
    ru::log::Flush();
}

LRESULT CALLBACK VanillaProfilerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const bool isUnicode = g_wndIsUnicode.load(std::memory_order_acquire);
    const WNDPROC orig = g_origWndProc.load(std::memory_order_acquire);
    if (msg == WM_KEYDOWN && (lParam & (1LL << 30)) == 0) {
        if (wParam == VK_F8) {
            ru::profiler::ToggleOverlayEnabled();
            return 0;
        }
        if (wParam == VK_F9) {
            ru::profiler::RequestCsvDump();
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
        DoCleanExit();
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
        ru::profiler::OnGpuFrameEnd(sc);
        ru::profiler::RenderHudOverlay(sc);
        ru::profiler::BeginPresentFrame(sc);
    }
    const HRESULT hr = g_presentHook->stdcall<HRESULT>(sc, syncInterval, flags);
    if (isPrimary) {
        ru::profiler::EndPresentFrame(sc);
        ru::profiler::OnGpuFrameBegin(sc);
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

void FireVanillaProfilerInit(const char* src) noexcept {
    std::call_once(g_initOnce, [src]() {
        RestoreIatHooks();
        (void)safetyhook::Allocator::global();
        ru::log::Info("VanillaProfiler: unpack barrier passed via %s.", src ? src : "unknown");
        tracy::StartupProfiler();
        ru::profiler::InitProfilerCore(g_exeDir / L"profiler_captures", true);
        ru::profiler::InstallEngineProbes();
        ru::profiler::InstallGpuPassProbes();
        if (!InstallDummySwapChainPresentHook()) {
            ru::log::Warn("VanillaProfiler: failed to hook DXGI Present via dummy swapchain.");
        }
        g_readyFired.store(true, std::memory_order_release);
        ru::log::Info("VanillaProfiler: ready (F8 overlay, F9 CSV dump).");
        ru::log::Flush();
    });
}

void __cdecl Hooked_InitTerm(void* pfbegin, void* pfend) {
    const auto orig = g_origInitTerm.load(std::memory_order_acquire);
    if (orig) {
        orig(pfbegin, pfend);
    }
    const auto beginAddr = reinterpret_cast<uintptr_t>(pfbegin);
    if (!g_readyFired.load(std::memory_order_acquire) &&
        ru::mem::IsRangeWithin(beginAddr, sizeof(void*), kRdataStart, kRdataEnd) &&
        ru::mem::IsExecutableUnpacked()) {
        FireVanillaProfilerInit("MSVCR110!_initterm");
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (!g_readyFired.load(std::memory_order_acquire) && ru::mem::IsExecutableUnpacked()) {
        FireVanillaProfilerInit("MSVCR110!__getmainargs");
    }
    const auto orig = g_origGetMainArgs.load(std::memory_order_acquire);
    return orig ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

LPSTR WINAPI Hooked_GetCommandLineA() {
    const auto orig = g_origGetCmdLineA.load(std::memory_order_acquire);
    LPSTR cmd = orig ? orig() : nullptr;
    if (!g_readyFired.load(std::memory_order_acquire) && ru::mem::IsExecutableUnpacked()) {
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
    if (g_readyFired.load(std::memory_order_acquire) || g_iatClosed.load(std::memory_order_acquire)) {
        return;
    }
    AcquireSRWLockExclusive(&g_iatLock);
    if (g_readyFired.load(std::memory_order_acquire) || g_iatClosed.load(std::memory_order_acquire)) {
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

DWORD WINAPI WatchdogProc(LPVOID) {
    ULONGLONG unpackTick = 0;
    for (int i = 0; i < 12000; ++i) {
        if (g_readyFired.load(std::memory_order_acquire) || g_iatClosed.load(std::memory_order_acquire)) {
            return 0;
        }
        Sleep(5);
        if (g_armedIatCount.load(std::memory_order_acquire) < 3) {
            TryArmIatHooks();
        }
        if (ru::mem::IsExecutableUnpacked()) {
            const ULONGLONG now = GetTickCount64();
            if (unpackTick == 0) { unpackTick = now; }
            const ULONGLONG grace = (g_armedIatCount.load(std::memory_order_acquire) > 0) ? 15000ULL : 500ULL;
            if (now - unpackTick >= grace) {
                FireVanillaProfilerInit("Watchdog");
                return 0;
            }
        }
    }
    return 0;
}

void OnAttach(HINSTANCE hinst) {
    DisableThreadLibraryCalls(hinst);
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }
    wchar_t name[96]{};
    std::swprintf(name, std::size(name), L"Local\\RivalsVanillaProfiler_%lu", GetCurrentProcessId());
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, name);
    if (!hMutex) {
        return;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return;
    }
    g_mutex = hMutex;

    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&OnAttach),
            &pinned)) {
        CloseHandle(hMutex);
        g_mutex = nullptr;
        return;
    }

    g_exeDir = GetModuleDirectory(nullptr);
    ru::log::Init(g_exeDir / L"VanillaProfiler.log", ru::log::LogLevel::Info);
    ru::log::Info("VanillaProfiler attached via %s (PID=%lu).", GetBuildTargetName(), GetCurrentProcessId());
    g_rivalsActive.store(true, std::memory_order_release);

    TryArmIatHooks();
    HANDLE t = CreateThread(nullptr, 0, &WatchdogProc, nullptr, 0, nullptr);
    if (t != nullptr) {
        CloseHandle(t);
    }
}

} // namespace

namespace ru::loader {
bool IsRivalsActiveForProcess() {
    return g_rivalsActive.load(std::memory_order_acquire);
}
} // namespace ru::loader

namespace ru::frostbite {
void TriggerEngineReadyIfUnpacked() {
    if (!g_readyFired.load(std::memory_order_acquire) && ru::mem::IsExecutableUnpacked()) {
        FireVanillaProfilerInit("ProxyEntrypoint");
    }
}
} // namespace ru::frostbite

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        OnAttach(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH && lpvReserved == nullptr && g_mutex != nullptr) {
        CloseHandle(g_mutex);
        g_mutex = nullptr;
    }
    return TRUE;
}
