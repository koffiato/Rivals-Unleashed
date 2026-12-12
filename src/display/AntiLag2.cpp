// SPDX-License-Identifier: MIT
#include "display/AntiLag2.h"
#include "display/NvidiaReflex.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>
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

constexpr uint64_t kAntiLag2ExtMagic = 0xbf380ebc5ab4d0a6ULL;
constexpr UINT     kPciVendorAmd      = 0x1002u;
constexpr char     kAntiLag2ControlStr[] = "delag_next_osd_supported_in_dxxp = 1";

SRWLOCK g_initLock = SRWLOCK_INIT;
std::atomic<bool> g_hookInstalled{false};
std::atomic<bool> g_initAttempted{false};
std::atomic<bool> g_available{false};
std::atomic<IAmdDxExtAntiLagApi*> g_api{nullptr};
std::atomic<bool> g_presentOccluded{false};
std::atomic<uint32_t> g_swapChainTransitionDepth{0u};

// Main-thread-owned applied driver state (avoid sending non-null APIData_v1 every frame).
bool g_appliedStateValid = false;
bool g_appliedEnabled    = false;
unsigned int g_appliedMaxFps = 0u;
bool g_loggedUserStateValid = false;
bool g_loggedUserEnabled    = false;
unsigned int g_loggedUserMaxFps = 0u;

ru::NoDestruct<SafetyHookInline> g_clientUpdateHook{};
static_assert(std::is_trivially_destructible_v<decltype(g_clientUpdateHook)>);
std::atomic<uint32_t> g_activeCalls{0u};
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

void StepAntiLag2BeforeInput() noexcept {
    IAmdDxExtAntiLagApi* api = g_api.load(std::memory_order_acquire);
    if (!api) {
        return;
    }

    // Do not call into amdxx64.dll concurrently with ResizeBuffers / SetFullscreenState.
    if (g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
        return;
    }

    const Config cfg = Config::Get();
    const bool userWantsEnabled = cfg.antiLag2;
    const unsigned int userMaxFps = ResolveAntiLag2MaxFps(cfg);
    const bool occluded = g_presentOccluded.load(std::memory_order_acquire);
    const bool foregroundActive = !occluded && IsProcessWindowActiveForeground();

    // Explicitly transition amdxx64.dll to eMode = 2 (disabled) whenever unfocused or occluded
    // instead of silently dropping UpdateAntiLagStateDx11(nullptr) calls while eMode = 1 stays
    // armed inside amdxx64.dll's Present hook (prevents Alt-Tab / background 10 FPS desync TDRs).
    const bool wantEnabled        = userWantsEnabled && foregroundActive;
    const unsigned int wantMaxFps = wantEnabled ? userMaxFps : 0u;

    if (!g_appliedStateValid || g_appliedEnabled != wantEnabled || g_appliedMaxFps != wantMaxFps) {
        AntiLag2ApiDataV1 data{};
        data.uiSize             = sizeof(data);
        data.uiVersion          = 1u;
        data.eMode              = wantEnabled ? 1u : 2u;
        data.sControlStr        = kAntiLag2ControlStr;
        data.uiControlStrLength = static_cast<unsigned int>(sizeof(kAntiLag2ControlStr) - 1u);
        data.maxFPS             = wantMaxFps;

        const HRESULT stateHr = CallUpdateAntiLagStateSeh(api, &data);
        if (SUCCEEDED(stateHr)) {
            const bool prevAppliedEnabled = g_appliedEnabled;
            const bool userConfigChanged =
                !g_loggedUserStateValid ||
                g_loggedUserEnabled != userWantsEnabled ||
                g_loggedUserMaxFps != userMaxFps;
            g_appliedStateValid    = true;
            g_appliedEnabled       = wantEnabled;
            g_appliedMaxFps        = wantMaxFps;
            g_loggedUserStateValid = true;
            g_loggedUserEnabled    = userWantsEnabled;
            g_loggedUserMaxFps     = userMaxFps;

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
            ru::log::Warn(
                "AntiLag2: UpdateAntiLagStateDx11(state) failed (hr=0x%08lX); disabling Anti-Lag 2.",
                static_cast<unsigned long>(stateHr));
            g_available.store(false, std::memory_order_release);
            if (IAmdDxExtAntiLagApi* failedApi = g_api.exchange(nullptr, std::memory_order_acq_rel)) {
                (void)CallReleaseAntiLagSeh(failedApi);
            }
            ru::engine::RequestImmediateSettingsSync();
            return;
        }
    }

    // Insert the driver-paced pre-input latency reduction sleep only while actively enabled in foreground.
    if (wantEnabled) {
        (void)CallUpdateAntiLagStateSeh(api, nullptr);
    }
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

    g_appliedStateValid    = false;
    g_appliedEnabled       = false;
    g_appliedMaxFps        = 0u;
    g_loggedUserStateValid = false;
    g_loggedUserEnabled    = false;
    g_loggedUserMaxFps     = 0u;
    g_api.store(api, std::memory_order_release);
    g_available.store(true, std::memory_order_release);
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

void BeginAntiLag2SwapChainTransition() noexcept {
    g_swapChainTransitionDepth.fetch_add(1u, std::memory_order_acq_rel);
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
    g_presentOccluded.store(false, std::memory_order_release);
    g_swapChainTransitionDepth.store(0u, std::memory_order_release);

    if (*g_clientUpdateHook) {
        g_clientUpdateHook->disable();
    }
    const bool drained = ru::hooks::DrainActiveCalls(g_activeCalls, inDllMain ? 0u : 200u);
    if (drained && *g_clientUpdateHook) {
        g_clientUpdateHook->reset();
    }

    AcquireSRWLockExclusive(&g_initLock);
    IAmdDxExtAntiLagApi* api = g_api.exchange(nullptr, std::memory_order_acq_rel);
    g_appliedStateValid    = false;
    g_appliedEnabled       = false;
    g_appliedMaxFps        = 0u;
    g_loggedUserStateValid = false;
    g_loggedUserEnabled    = false;
    g_loggedUserMaxFps     = 0u;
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
