// SPDX-License-Identifier: MIT
#include "display/AntiLag2.h"
#include "display/NvidiaReflex.h"

#include "core/Config.h"
#include "core/RuntimeState.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 Client::update bounds & prologue (.pdata 0x140281470..0x140281D07).
// Runs once per frame on Thread 1 right after GameTime::tick(), before Client::simulationUpdate
// (which calls Client::updateInput on sim ticks, and on no-tick frames when paused/UI-active).
constexpr uintptr_t kAddrClientUpdate    = 0x140281470ULL;
constexpr uintptr_t kAddrClientUpdateEnd = 0x140281D07ULL;
constexpr uint8_t kPrologClientUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D,
};

// Minimal zero-SDK runtime ABI matching AMD FidelityFX Anti-Lag 2 DX11 (MIT, amdxx64.dll!AmdDxExtCreate11).
class IAmdDxExtInterface {
public:
    virtual unsigned int AddRef() = 0;
    virtual unsigned int Release() = 0;

protected:
    IAmdDxExtInterface() = default;
    virtual ~IAmdDxExtInterface() = default;
};

struct AntiLag2ApiDataV1 {
    unsigned int uiSize;
    unsigned int uiVersion;
    unsigned int eMode; // 1 = enabled, 2 = disabled
    const char*  sControlStr;
    unsigned int uiControlStrLength;
    unsigned int maxFPS; // 0 = no driver FPS cap
};
static_assert(sizeof(AntiLag2ApiDataV1) == 32, "AntiLag2ApiDataV1 must match AMD's 32-byte ABI.");

struct IAmdDxExtAntiLagApi : public IAmdDxExtInterface {
public:
    virtual HRESULT UpdateAntiLagStateDx11(AntiLag2ApiDataV1* pApiCallbackData) = 0;
};

using PfnAmdDxExtCreate11 = HRESULT(__cdecl*)(void* pDevice, IAmdDxExtInterface** ppAntiLagApi);

constexpr uint64_t  kAntiLag2ExtMagic      = 0xbf380ebc5ab4d0a6ULL;
constexpr UINT      kPciVendorAmd          = 0x1002u;
constexpr char      kAntiLag2ControlStr[]  = "delag_next_osd_supported_in_dxxp = 1";
constexpr ULONGLONG kResumeStabilityMs     = 250ULL;
constexpr uint32_t  kTransitionDrainMs     = 50u;

SRWLOCK g_initLock    = SRWLOCK_INIT;
SRWLOCK g_apiCallLock = SRWLOCK_INIT;
std::atomic<bool> g_hookInstalled{false};
std::atomic<bool> g_initAttempted{false};
std::atomic<bool> g_available{false};
std::atomic<IAmdDxExtAntiLagApi*> g_api{nullptr};
std::atomic<bool> g_presentOccluded{false};
std::atomic<bool> g_windowActive{true};
std::atomic<uint32_t> g_swapChainTransitionDepth{0u};
std::atomic<bool> g_stateTransitionPending{false};

// Applied driver state: written exclusively on Dx11Render (outside Present) under g_apiCallLock
// exclusive, read via atomics by Client::update before issuing pre-input waits.
std::atomic<bool> g_appliedStateValid{false};
std::atomic<bool> g_appliedEnabled{false};
std::atomic<unsigned int> g_appliedMaxFps{0u};

// Dx11Render-owned transition tracking (reset under g_initLock during init/shutdown).
bool g_controlStrSent           = false;
bool g_disengagedByFocus        = false;
ULONGLONG g_foregroundStableSinceTick = 0ULL;
bool g_loggedUserStateValid     = false;
bool g_loggedUserEnabled        = false;
unsigned int g_loggedUserMaxFps = 0u;

ru::NoDestruct<SafetyHookInline> g_clientUpdateHook{};
static_assert(std::is_trivially_destructible_v<decltype(g_clientUpdateHook)>);
std::atomic<uint32_t> g_activeCalls{0u};
std::atomic<uint32_t> g_activeWaitCalls{0u};
std::atomic<uint32_t> g_activePresentSyncCalls{0u};
ru::seh::FaultSite g_driverApiFault{"AntiLag2::DriverApi"};

HRESULT CallAmdDxExtCreate11Seh(
    PfnAmdDxExtCreate11 fn,
    IAmdDxExtAntiLagApi*& outApi) noexcept {
    __try {
        const uint64_t magic = kAntiLag2ExtMagic;
        std::memcpy(&outApi, &magic, sizeof(magic));
        return fn(nullptr, reinterpret_cast<IAmdDxExtInterface**>(&outApi));
    } __except (ru::seh::RecordFaultFilter(g_driverApiFault, GetExceptionCode())) {
        outApi = nullptr;
        return E_FAIL;
    }
}

HRESULT CallUpdateAntiLagStateSeh(
    IAmdDxExtAntiLagApi* api,
    AntiLag2ApiDataV1* data) noexcept {
    if (!api) {
        return E_POINTER;
    }
    __try {
        return api->UpdateAntiLagStateDx11(data);
    } __except (ru::seh::RecordFaultFilter(g_driverApiFault, GetExceptionCode())) {
        return E_FAIL;
    }
}

ULONG CallReleaseAntiLagSeh(IAmdDxExtAntiLagApi* api) noexcept {
    if (!api) {
        return 0u;
    }
    __try {
        return api->Release();
    } __except (ru::seh::RecordFaultFilter(g_driverApiFault, GetExceptionCode())) {
        return 0u;
    }
}

unsigned int ResolveAntiLag2MaxFps(const Config& cfg) noexcept {
    if (!cfg.antiLag2) {
        return 0u;
    }
    return ResolveDriverTargetFps(cfg);
}

bool IsProcessWindowActiveForeground() noexcept {
    const HWND fg = GetForegroundWindow();
    if (!fg || IsIconic(fg)) {
        return false;
    }
    DWORD fgPid = 0u;
    GetWindowThreadProcessId(fg, &fgPid);
    return (fgPid == GetCurrentProcessId());
}

void FlushD3d11ContextFromSwapChainSeh(IUnknown* pSwapChainUnk) noexcept {
    if (!pSwapChainUnk) {
        return;
    }
    __try {
        IDXGISwapChain* swapChain = nullptr;
        if (FAILED(pSwapChainUnk->QueryInterface(
                __uuidof(IDXGISwapChain), reinterpret_cast<void**>(&swapChain))) ||
            !swapChain) {
            return;
        }
        ID3D11Device* device = nullptr;
        const HRESULT devHr = swapChain->GetDevice(
            __uuidof(ID3D11Device), reinterpret_cast<void**>(&device));
        swapChain->Release();
        if (FAILED(devHr) || !device) {
            return;
        }
        ID3D11DeviceContext* ctx = nullptr;
        device->GetImmediateContext(&ctx);
        device->Release();
        if (ctx) {
            ctx->Flush();
            ctx->Release();
        }
    } __except (ru::seh::RecordFaultFilter(g_driverApiFault, GetExceptionCode())) {
    }
}

void SyncAntiLag2StateOnRenderThread(IUnknown* pSwapChain) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> syncGuard(g_activePresentSyncCalls);
    if (!g_available.load(std::memory_order_acquire) ||
        g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u ||
        !g_api.load(std::memory_order_acquire)) {
        return;
    }

    const Config cfg              = Config::Get();
    const bool userWantsEnabled   = cfg.antiLag2;
    const unsigned int userMaxFps = ResolveAntiLag2MaxFps(cfg);
    const bool occluded           = g_presentOccluded.load(std::memory_order_acquire);
    const bool windowActive       = g_windowActive.load(std::memory_order_acquire);
    const bool foregroundActive   = !occluded && windowActive && IsProcessWindowActiveForeground();

    const bool userConfigChanged =
        !g_loggedUserStateValid ||
        g_loggedUserEnabled != userWantsEnabled ||
        g_loggedUserMaxFps != userMaxFps;
    if (userConfigChanged) {
        g_disengagedByFocus         = false;
        g_foregroundStableSinceTick = 0ULL;
    }

    // Disengage immediately (eMode = 2) when unfocused/occluded, and require a short uninterrupted
    // foreground window before re-engaging so transient overlays (e.g. Win+PrtScn dim flash) do not
    // thrash amdxx64.dll's PAL fence-watcher thread mid-capture.
    bool wantEnabled = userWantsEnabled && foregroundActive;
    if (wantEnabled && g_disengagedByFocus) {
        const ULONGLONG now = GetTickCount64();
        if (g_foregroundStableSinceTick == 0ULL) {
            g_foregroundStableSinceTick = now;
            wantEnabled = false;
        } else if (now - g_foregroundStableSinceTick < kResumeStabilityMs) {
            wantEnabled = false;
        } else {
            g_disengagedByFocus         = false;
            g_foregroundStableSinceTick = 0ULL;
        }
    } else if (!foregroundActive) {
        g_foregroundStableSinceTick = 0ULL;
    }

    const unsigned int wantMaxFps = wantEnabled ? userMaxFps : 0u;

    const bool appliedValid          = g_appliedStateValid.load(std::memory_order_acquire);
    const bool appliedEnabled        = g_appliedEnabled.load(std::memory_order_acquire);
    const unsigned int appliedMaxFps = g_appliedMaxFps.load(std::memory_order_acquire);

    if (appliedValid && appliedEnabled == wantEnabled && appliedMaxFps == wantMaxFps && !userConfigChanged) {
        g_stateTransitionPending.store(false, std::memory_order_release);
        return;
    }

    // Stop Client::update (Thread 1) from starting new UpdateAntiLagStateDx11(nullptr) waits while
    // Dx11Render transitions driver state on this Present boundary.
    g_stateTransitionPending.store(true, std::memory_order_release);

    // Non-blocking exclusive lock: if Thread 1 is currently mid-sleep inside UpdateAntiLagStateDx11(nullptr),
    // never stall Present(); defer to SyncAntiLag2StateAfterPresent or the next Present boundary.
    if (TryAcquireSRWLockExclusive(&g_apiCallLock) == 0) {
        return;
    }

    IAmdDxExtAntiLagApi* api = g_api.load(std::memory_order_acquire);
    if (!api || !g_available.load(std::memory_order_acquire)) {
        g_stateTransitionPending.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_apiCallLock);
        return;
    }

    const bool prevAppliedEnabled = g_appliedEnabled.load(std::memory_order_relaxed);
    if (prevAppliedEnabled && !wantEnabled) {
        // Kick any queued D3D11 immediate-context commands (including Delag DDI timestamp queries
        // recorded earlier in the frame) before transitioning amdxx64.dll to eMode = 2.
        FlushD3d11ContextFromSwapChainSeh(pSwapChain);
    }

    // Send the OSD capability control string once on first enable; keep sControlStr null on
    // subsequent mode/cap transitions so amdxx64.dll skips mutating its global std::string and
    // re-parsing control options.
    const bool sendControlStr = wantEnabled && !g_controlStrSent;
    AntiLag2ApiDataV1 data{};
    data.uiSize             = sizeof(data);
    data.uiVersion          = 1u;
    data.eMode              = wantEnabled ? 1u : 2u;
    data.sControlStr        = sendControlStr ? kAntiLag2ControlStr : nullptr;
    data.uiControlStrLength = sendControlStr ? static_cast<unsigned int>(sizeof(kAntiLag2ControlStr) - 1u) : 0u;
    data.maxFPS             = wantMaxFps;

    const HRESULT stateHr = CallUpdateAntiLagStateSeh(api, &data);
    if (SUCCEEDED(stateHr)) {
        if (sendControlStr) {
            g_controlStrSent = true;
        }
        if (prevAppliedEnabled && !wantEnabled && userWantsEnabled && !foregroundActive) {
            g_disengagedByFocus         = true;
            g_foregroundStableSinceTick = 0ULL;
        }
        g_appliedStateValid.store(true, std::memory_order_release);
        g_appliedEnabled.store(wantEnabled, std::memory_order_release);
        g_appliedMaxFps.store(wantMaxFps, std::memory_order_release);
        g_loggedUserStateValid = true;
        g_loggedUserEnabled    = userWantsEnabled;
        g_loggedUserMaxFps     = userMaxFps;
        g_stateTransitionPending.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_apiCallLock);

        if (userConfigChanged) {
            if (userWantsEnabled) {
                if (userMaxFps == 0u) {
                    ru::log::Info("AntiLag2: enabled (maxFPS=Unlimited; Frostbite FPS cap bypassed).");
                } else {
                    ru::log::Info("AntiLag2: enabled (maxFPS=%u; using Anti-Lag 2 frame limiter).", userMaxFps);
                }
            } else {
                ru::log::Info("AntiLag2: disabled (restored Frostbite frame limiter).");
            }
        } else if (prevAppliedEnabled && !wantEnabled) {
            ru::log::Debug("AntiLag2: disengaged (eMode=2) while window unfocused/occluded.");
        } else if (!prevAppliedEnabled && wantEnabled) {
            ru::log::Debug("AntiLag2: resumed (eMode=1, maxFPS=%u) on foreground return.", wantMaxFps);
        }
    } else {
        g_available.store(false, std::memory_order_release);
        ru::state::SetAntiLag2Available(false);
        g_appliedStateValid.store(false, std::memory_order_release);
        g_appliedEnabled.store(false, std::memory_order_release);
        g_appliedMaxFps.store(0u, std::memory_order_release);
        g_stateTransitionPending.store(false, std::memory_order_release);
        IAmdDxExtAntiLagApi* failedApi = g_api.exchange(nullptr, std::memory_order_acq_rel);
        ReleaseSRWLockExclusive(&g_apiCallLock);

        ru::log::Warn(
            "AntiLag2: UpdateAntiLagStateDx11(state) failed (hr=0x%08lX); disabling Anti-Lag 2.",
            static_cast<unsigned long>(stateHr));
        if (failedApi) {
            (void)CallReleaseAntiLagSeh(failedApi);
        }
        ru::engine::RequestImmediateSettingsSync();
    }
}

void StepAntiLag2BeforeInput() noexcept {
    if (!g_api.load(std::memory_order_acquire) ||
        g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u ||
        g_stateTransitionPending.load(std::memory_order_acquire) ||
        !g_appliedEnabled.load(std::memory_order_acquire) ||
        g_presentOccluded.load(std::memory_order_acquire) ||
        !g_windowActive.load(std::memory_order_acquire) ||
        !Config::Get().antiLag2 ||
        !IsProcessWindowActiveForeground()) {
        return;
    }

    // Non-blocking shared lock paired with Dx11Render's exclusive state-transition lock:
    // if Dx11Render is applying an eMode/maxFPS change, skip this frame's sleep instead of
    // blocking or racing UpdateAntiLagStateDx11(&data).
    if (TryAcquireSRWLockShared(&g_apiCallLock) == 0) {
        return;
    }
    ru::hooks::ScopedActiveCall<uint32_t> waitGuard(g_activeWaitCalls);
    if (g_available.load(std::memory_order_acquire) &&
        g_swapChainTransitionDepth.load(std::memory_order_acquire) == 0u &&
        !g_stateTransitionPending.load(std::memory_order_acquire) &&
        g_appliedEnabled.load(std::memory_order_acquire) &&
        !g_presentOccluded.load(std::memory_order_acquire) &&
        g_windowActive.load(std::memory_order_acquire)) {
        if (IAmdDxExtAntiLagApi* api = g_api.load(std::memory_order_acquire)) {
            (void)CallUpdateAntiLagStateSeh(api, nullptr);
        }
    }
    ReleaseSRWLockShared(&g_apiCallLock);
}

void __fastcall Hooked_ClientUpdate(void* self, void* updateInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    bool reflexMarked = false;
    if (g_available.load(std::memory_order_acquire)) {
        StepAntiLag2BeforeInput();
    } else if (IsNvidiaReflexAvailable()) {
        reflexMarked = StepNvidiaReflexBeforeInput();
    }
    if (*g_clientUpdateHook) {
        g_clientUpdateHook->call<void>(self, updateInfo);
    }
    if (reflexMarked) {
        EndNvidiaReflexSimulation();
    }
}

} // namespace

bool IsLowLatencyHookArmed() noexcept {
    return g_hookInstalled.load(std::memory_order_acquire);
}

bool QueryDxgiAdapterInfoSeh(
    IUnknown* pDevice,
    unsigned int& outVendorId,
    unsigned int& outDeviceId,
    char (&outDesc)[128]) noexcept {
    outVendorId = 0u;
    outDeviceId = 0u;
    outDesc[0]  = '\0';
    if (!pDevice) {
        return false;
    }

    __try {
        IDXGIDevice* dxgiDevice = nullptr;
        if (FAILED(pDevice->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) ||
            !dxgiDevice) {
            return false;
        }

        IDXGIAdapter* adapter = nullptr;
        const HRESULT adapterHr = dxgiDevice->GetAdapter(&adapter);
        dxgiDevice->Release();
        if (FAILED(adapterHr) || !adapter) {
            return false;
        }

        DXGI_ADAPTER_DESC desc{};
        const HRESULT descHr = adapter->GetDesc(&desc);
        adapter->Release();
        if (FAILED(descHr)) {
            return false;
        }

        outVendorId = static_cast<unsigned int>(desc.VendorId);
        outDeviceId = static_cast<unsigned int>(desc.DeviceId);
        size_t i    = 0;
        for (; i + 1 < sizeof(outDesc) && desc.Description[i] != L'\0'; ++i) {
            const wchar_t wc = desc.Description[i];
            outDesc[i] = (wc >= 0x20 && wc <= 0x7E) ? static_cast<char>(wc) : '?';
        }
        outDesc[i] = '\0';
        return true;
    } __except (ru::seh::RecordFaultFilter(g_driverApiFault, GetExceptionCode())) {
        outVendorId = 0u;
        outDeviceId = 0u;
        outDesc[0]  = '\0';
        return false;
    }
}

unsigned int ResolveDriverTargetFps(const Config& cfg) noexcept {
    if (cfg.maxFps == 0) {
        return 0u;
    }
    if (cfg.maxFps < 0) {
        const double hz    = ru::engine::GetPrimaryDisplayRefreshHz();
        const long rounded = std::lround((hz >= 30.0 && hz <= 10000.0) ? hz : 60.0);
        return static_cast<unsigned int>(std::clamp<long>(rounded, 30L, 10000L));
    }
    return static_cast<unsigned int>(std::clamp(cfg.maxFps, 30, 10000));
}

void InstallAntiLag2Hooks() {
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200u);
    if (!tx.AddInlineVerified(
            g_clientUpdateHook,
            kAddrClientUpdate,
            kAddrClientUpdateEnd,
            kPrologClientUpdate,
            sizeof(kPrologClientUpdate),
            reinterpret_cast<void*>(&Hooked_ClientUpdate),
            "Client::update (AntiLag2)",
            true)) {
        tx.Rollback();
        ru::log::Warn("AntiLag2: failed to hook Client::update @ 0x140281470; Anti-Lag 2 disabled.");
        return;
    }

    tx.Commit();
    g_hookInstalled.store(true, std::memory_order_release);
    ru::log::Debug("AntiLag2: armed Client::update pre-input hook @ 0x140281470 (awaiting DX11 driver probe).");
}

bool TryInitAntiLag2(IUnknown* pDevice) noexcept {
    if (!g_hookInstalled.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_available.load(std::memory_order_acquire)) {
        return true;
    }
    if (g_initAttempted.load(std::memory_order_acquire)) {
        return false;
    }

    AcquireSRWLockExclusive(&g_initLock);
    if (g_available.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_initLock);
        return true;
    }
    if (g_initAttempted.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_initLock);
        return false;
    }

    if (!pDevice) {
        ReleaseSRWLockExclusive(&g_initLock);
        return false;
    }

    UINT vendorId = 0u;
    UINT deviceId = 0u;
    char adapterName[128]{};
    if (!QueryDxgiAdapterInfoSeh(pDevice, vendorId, deviceId, adapterName)) {
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        ru::log::Debug("AntiLag2: failed to query active DXGI adapter from D3D11 device; Anti-Lag 2 disabled.");
        return false;
    }

    if (vendorId != kPciVendorAmd) {
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        ru::log::Info(
            "AntiLag2: active DXGI adapter is non-AMD (vendor=0x%04X, device=0x%04X, '%s'); AMD Anti-Lag 2 DX11 disabled.",
            vendorId,
            deviceId,
            adapterName);
        return false;
    }

    HMODULE hAmdDx = GetModuleHandleW(L"amdxx64.dll");
    if (!hAmdDx) {
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        ru::log::Debug("AntiLag2: amdxx64.dll not loaded; AMD Anti-Lag 2 DX11 unavailable.");
        return false;
    }

    const auto createExt = reinterpret_cast<PfnAmdDxExtCreate11>(
        GetProcAddress(hAmdDx, "AmdDxExtCreate11"));
    if (!createExt) {
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        ru::log::Debug("AntiLag2: amdxx64.dll!AmdDxExtCreate11 export missing; Anti-Lag 2 unavailable.");
        return false;
    }

    IAmdDxExtAntiLagApi* api = nullptr;
    HRESULT hr = CallAmdDxExtCreate11Seh(createExt, api);
    const uintptr_t apiVal = reinterpret_cast<uintptr_t>(api);
    if (hr != S_OK || api == nullptr || apiVal == static_cast<uintptr_t>(kAntiLag2ExtMagic)) {
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        ru::log::Debug(
            "AntiLag2: AmdDxExtCreate11 did not provide Anti-Lag 2 DX11 interface (hr=0x%08lX).",
            static_cast<unsigned long>(hr));
        return false;
    }

    // Probe interface per AMD specification: initialize in disabled mode (eMode = 2, maxFPS = 0).
    AntiLag2ApiDataV1 initData{};
    initData.uiSize             = sizeof(initData);
    initData.uiVersion          = 1u;
    initData.eMode              = 2u;
    initData.sControlStr        = nullptr;
    initData.uiControlStrLength = 0u;
    initData.maxFPS             = 0u;

    hr = CallUpdateAntiLagStateSeh(api, &initData);
    if (hr != S_OK) {
        (void)CallReleaseAntiLagSeh(api);
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        ru::log::Debug(
            "AntiLag2: initial UpdateAntiLagStateDx11 probe failed (hr=0x%08lX); driver does not support Anti-Lag 2.",
            static_cast<unsigned long>(hr));
        return false;
    }

    g_appliedStateValid.store(false, std::memory_order_release);
    g_appliedEnabled.store(false, std::memory_order_release);
    g_appliedMaxFps.store(0u, std::memory_order_release);
    g_stateTransitionPending.store(false, std::memory_order_release);
    g_controlStrSent            = false;
    g_disengagedByFocus         = false;
    g_foregroundStableSinceTick = 0ULL;
    g_loggedUserStateValid      = false;
    g_loggedUserEnabled         = false;
    g_loggedUserMaxFps          = 0u;
    g_api.store(api, std::memory_order_release);
    g_available.store(true, std::memory_order_release);
    ru::state::SetAntiLag2Available(true);
    g_initAttempted.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_initLock);

    ru::log::Info(
        "AntiLag2: AMD Radeon Anti-Lag 2 DX11 detected and initialized via amdxx64.dll (vendor=0x%04X, device=0x%04X, '%s').",
        vendorId,
        deviceId,
        adapterName);
    return true;
}

bool IsAntiLag2Available() noexcept {
    return g_available.load(std::memory_order_acquire);
}

bool IsAntiLag2LimiterActive() noexcept {
    return g_available.load(std::memory_order_acquire) && Config::Get().antiLag2;
}

void SetAntiLag2PresentOccluded(bool occluded) noexcept {
    g_presentOccluded.store(occluded, std::memory_order_release);
}

void NotifyAntiLag2WindowActive(bool active) noexcept {
    g_windowActive.store(active, std::memory_order_release);
}

void SyncAntiLag2StateBeforePresent(IUnknown* pSwapChain) noexcept {
    SyncAntiLag2StateOnRenderThread(pSwapChain);
}

void SyncAntiLag2StateAfterPresent(IUnknown* pSwapChain) noexcept {
    if (g_stateTransitionPending.load(std::memory_order_acquire) ||
        (g_presentOccluded.load(std::memory_order_acquire) &&
         g_appliedEnabled.load(std::memory_order_acquire))) {
        SyncAntiLag2StateOnRenderThread(pSwapChain);
    }
}

void BeginAntiLag2SwapChainTransition() noexcept {
    g_swapChainTransitionDepth.fetch_add(1u, std::memory_order_acq_rel);
    // Wait briefly for any in-flight Client::update driver wait to exit before DXGI enters
    // ResizeBuffers or SetFullscreenState (bounded so a stalled main thread cannot deadlock).
    (void)ru::hooks::DrainActiveCalls(g_activeWaitCalls, kTransitionDrainMs);
}

void EndAntiLag2SwapChainTransition() noexcept {
    uint32_t cur = g_swapChainTransitionDepth.load(std::memory_order_relaxed);
    while (cur > 0u && !g_swapChainTransitionDepth.compare_exchange_weak(
                           cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

void ShutdownAntiLag2(bool inDllMain) noexcept {
    g_available.store(false, std::memory_order_release);
    g_hookInstalled.store(false, std::memory_order_release);
    g_stateTransitionPending.store(true, std::memory_order_release);
    g_presentOccluded.store(false, std::memory_order_release);
    g_windowActive.store(true, std::memory_order_release);
    g_swapChainTransitionDepth.store(0u, std::memory_order_release);

    if (*g_clientUpdateHook) {
        g_clientUpdateHook->disable();
    }
    const uint32_t drainTimeoutMs = inDllMain ? 0u : 200u;
    const bool drainedClient  = ru::hooks::DrainActiveCalls(g_activeCalls, drainTimeoutMs);
    const bool drainedPresent = ru::hooks::DrainActiveCalls(g_activePresentSyncCalls, drainTimeoutMs);
    const bool drained        = drainedClient && drainedPresent;
    if (drainedClient && *g_clientUpdateHook) {
        g_clientUpdateHook->reset();
    }

    AcquireSRWLockExclusive(&g_initLock);
    IAmdDxExtAntiLagApi* api = g_api.exchange(nullptr, std::memory_order_acq_rel);
    g_appliedStateValid.store(false, std::memory_order_release);
    g_appliedEnabled.store(false, std::memory_order_release);
    g_appliedMaxFps.store(0u, std::memory_order_release);
    g_stateTransitionPending.store(false, std::memory_order_release);
    g_controlStrSent            = false;
    g_disengagedByFocus         = false;
    g_foregroundStableSinceTick = 0ULL;
    g_loggedUserStateValid      = false;
    g_loggedUserEnabled         = false;
    g_loggedUserMaxFps          = 0u;
    g_initAttempted.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_initLock);

    if (api && drained && !inDllMain) {
        AntiLag2ApiDataV1 offData{};
        offData.uiSize    = sizeof(offData);
        offData.uiVersion = 1u;
        offData.eMode     = 2u;
        offData.maxFPS    = 0u;
        (void)CallUpdateAntiLagStateSeh(api, &offData);
        (void)CallReleaseAntiLagSeh(api);
    }
}

} // namespace ru::display
