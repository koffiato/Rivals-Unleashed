// SPDX-License-Identifier: MIT
#include "display/AntiLag2.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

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
// Runs once per frame on Thread 1 right after GameTime::tick() and immediately before
// Client::simulationUpdate -> Client::updateInput polls gamepad/keyboard/mouse.
constexpr uintptr_t kAddrClientUpdate    = 0x140281470ULL;
constexpr uintptr_t kAddrClientUpdateEnd = 0x140281D07ULL;
constexpr uint8_t kPrologClientUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D,
};

// Verified NFS14.exe v1.4.0.0 x64 GameTime::tick (.pdata 0x1403B7230..0x1403B78B5) Mode 4 non-sim path.
// On non-sim render frames (~80% of frames at high FPS), Mode 4 computes:
//   xmm1 = 1.0 / MaxVariableFps (or 1.0 / MaxInactiveVariableFps when minimized)
//   if (xmm1 <= xmm7) xmm1 = xmm7; // xmm7 = [GameTime + 0x298], 8-sample moving avg of 30 Hz sim frame times
//   GameTime::waitForFrameTime(this, xmm1, this);
// When Anti-Lag 2 owns frame pacing, zeroing xmm7 at 0x1403B73BB removes Frostbite's trailing ~267 ms
// sim-frame average clamp and prevents Frostbite's SleepEx(1)+QPC spin from double-pacing against Anti-Lag 2,
// while still preserving MaxInactiveVariableFps (100 ms) when the window is minimized.
constexpr uintptr_t kAddrGameTimeTick            = 0x1403B7230ULL;
constexpr uintptr_t kAddrGameTimeTickEnd         = 0x1403B78B5ULL;
constexpr uintptr_t kAddrGameTimeMode4NonSimCalc = 0x1403B73BBULL;
constexpr uint8_t kBytesGameTimeMode4NonSimCalc[11] = {
    0x0F, 0x5A, 0xC6,       // cvtps2pd xmm0, xmm6
    0x41, 0x0F, 0x28, 0xCD, // movaps   xmm1, xmm13
    0xF2, 0x0F, 0x5E, 0xC8, // divsd    xmm1, xmm0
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
constexpr char kAntiLag2ControlStr[] = "delag_next_osd_supported_in_dxxp = 1";

SRWLOCK g_initLock = SRWLOCK_INIT;
std::atomic<bool> g_hookInstalled{false};
std::atomic<bool> g_initAttempted{false};
std::atomic<bool> g_available{false};
std::atomic<IAmdDxExtAntiLagApi*> g_api{nullptr};

// Main-thread-owned applied driver state (avoid sending non-null APIData_v1 every frame).
bool g_appliedStateValid = false;
bool g_appliedEnabled    = false;
unsigned int g_appliedMaxFps = 0u;
std::atomic<bool> g_mode4ClampBypassActive{false};

ru::NoDestruct<SafetyHookInline> g_clientUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_gameTimeMode4ClampHook{};
static_assert(std::is_trivially_destructible_v<decltype(g_clientUpdateHook)>);
static_assert(std::is_trivially_destructible_v<decltype(g_gameTimeMode4ClampHook)>);
std::atomic<uint32_t> g_activeCalls{0u};

HRESULT CallAmdDxExtCreate11Seh(
    PfnAmdDxExtCreate11 fn,
    IAmdDxExtAntiLagApi*& outApi) noexcept {
    __try {
        const uint64_t magic = kAntiLag2ExtMagic;
        std::memcpy(&outApi, &magic, sizeof(magic));
        return fn(nullptr, reinterpret_cast<IAmdDxExtInterface**>(&outApi));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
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
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

ULONG CallReleaseAntiLagSeh(IAmdDxExtAntiLagApi* api) noexcept {
    if (!api) {
        return 0u;
    }
    __try {
        return api->Release();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
}

unsigned int ResolveAntiLag2MaxFps(const Config& cfg) noexcept {
    if (!cfg.antiLag2) {
        return 0u;
    }
    if (cfg.maxFps == 0) {
        return 0u; // Unlimited: Anti-Lag 2 still paces GPU-bound work without imposing an FPS cap.
    }
    if (cfg.maxFps < 0) {
        const double hz = ru::engine::GetPrimaryDisplayRefreshHz();
        const long rounded = std::lround((hz >= 30.0 && hz <= 10000.0) ? hz : 60.0);
        return static_cast<unsigned int>(std::clamp<long>(rounded, 30L, 10000L));
    }
    return static_cast<unsigned int>(std::clamp(cfg.maxFps, 30, 10000));
}

void StepAntiLag2BeforeInput() noexcept {
    IAmdDxExtAntiLagApi* api = g_api.load(std::memory_order_acquire);
    if (!api) {
        return;
    }

    const Config cfg = Config::Get();
    const bool wantEnabled = cfg.antiLag2;
    const unsigned int wantMaxFps = ResolveAntiLag2MaxFps(cfg);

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
            g_appliedStateValid = true;
            g_appliedEnabled    = wantEnabled;
            g_appliedMaxFps     = wantMaxFps;
            g_mode4ClampBypassActive.store(wantEnabled, std::memory_order_release);
            if (wantEnabled) {
                if (wantMaxFps == 0u) {
                    ru::log::Info("AntiLag2: enabled (maxFPS=Unlimited; Frostbite FPS cap bypassed).");
                } else {
                    ru::log::Info("AntiLag2: enabled (maxFPS=%u; using Anti-Lag 2 frame limiter).", wantMaxFps);
                }
            } else {
                ru::log::Info("AntiLag2: disabled (restored Frostbite frame limiter).");
            }
        } else {
            ru::log::Warn(
                "AntiLag2: UpdateAntiLagStateDx11(state) failed (hr=0x%08lX); disabling Anti-Lag 2.",
                static_cast<unsigned long>(stateHr));
            g_mode4ClampBypassActive.store(false, std::memory_order_release);
            g_available.store(false, std::memory_order_release);
            if (IAmdDxExtAntiLagApi* failedApi = g_api.exchange(nullptr, std::memory_order_acq_rel)) {
                (void)CallReleaseAntiLagSeh(failedApi);
            }
            ru::engine::RequestImmediateSettingsSync();
            return;
        }
    }

    // Insert the driver-paced pre-input latency reduction sleep (no-op when eMode == 2).
    (void)CallUpdateAntiLagStateSeh(api, nullptr);
}

void __fastcall Hooked_ClientUpdate(void* self, void* updateInfo) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_available.load(std::memory_order_acquire)) {
        StepAntiLag2BeforeInput();
    }
    if (*g_clientUpdateHook) {
        g_clientUpdateHook->call<void>(self, updateInfo);
    }
}

void MidHook_GameTimeMode4Clamp(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_mode4ClampBypassActive.load(std::memory_order_acquire)) {
        ctx.xmm7.f64[0] = 0.0;
    }
}

} // namespace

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

    bool mode4BypassArmed = false;
    if (ru::hooks::VerifyFunctionPdata(
            kAddrGameTimeTick,
            kAddrGameTimeTickEnd,
            "GameTime::tick (AntiLag2 Mode 4 clamp bypass)",
            true) &&
        tx.AddMidVerified(
            g_gameTimeMode4ClampHook,
            kAddrGameTimeMode4NonSimCalc,
            kBytesGameTimeMode4NonSimCalc,
            sizeof(kBytesGameTimeMode4NonSimCalc),
            &MidHook_GameTimeMode4Clamp,
            "GameTime::tick Mode 4 avgSimFrameTime clamp bypass")) {
        mode4BypassArmed = true;
    } else {
        ru::log::Warn(
            "AntiLag2: failed to hook GameTime::tick Mode 4 clamp @ 0x1403B73BB; continuing without Mode 4 clamp bypass.");
    }

    tx.Commit();
    g_hookInstalled.store(true, std::memory_order_release);
    ru::log::Debug(
        "AntiLag2: armed Client::update pre-input hook @ 0x140281470 (Mode 4 clamp bypass: %s).",
        mode4BypassArmed ? "armed" : "unavailable");
}

bool TryInitAntiLag2() noexcept {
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

    g_appliedStateValid = false;
    g_appliedEnabled    = false;
    g_appliedMaxFps     = 0u;
    g_api.store(api, std::memory_order_release);
    g_available.store(true, std::memory_order_release);
    g_initAttempted.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_initLock);

    ru::log::Info("AntiLag2: AMD Radeon Anti-Lag 2 DX11 detected and initialized via amdxx64.dll.");
    return true;
}

bool IsAntiLag2Available() noexcept {
    return g_available.load(std::memory_order_acquire);
}

bool IsAntiLag2LimiterActive() noexcept {
    return g_available.load(std::memory_order_acquire) && Config::Get().antiLag2;
}

void ShutdownAntiLag2(bool inDllMain) noexcept {
    g_mode4ClampBypassActive.store(false, std::memory_order_release);
    g_available.store(false, std::memory_order_release);
    g_hookInstalled.store(false, std::memory_order_release);

    if (*g_gameTimeMode4ClampHook) {
        g_gameTimeMode4ClampHook->disable();
    }
    if (*g_clientUpdateHook) {
        g_clientUpdateHook->disable();
    }
    const bool drained = ru::hooks::DrainActiveCalls(g_activeCalls, inDllMain ? 0u : 200u);
    if (drained) {
        if (*g_gameTimeMode4ClampHook) {
            g_gameTimeMode4ClampHook->reset();
        }
        if (*g_clientUpdateHook) {
            g_clientUpdateHook->reset();
        }
    }

    AcquireSRWLockExclusive(&g_initLock);
    IAmdDxExtAntiLagApi* api = g_api.exchange(nullptr, std::memory_order_acq_rel);
    g_appliedStateValid = false;
    g_appliedEnabled    = false;
    g_appliedMaxFps     = 0u;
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
