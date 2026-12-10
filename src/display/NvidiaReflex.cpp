// SPDX-License-Identifier: MIT
#include "display/NvidiaReflex.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "display/AntiLag2.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ru::display {
namespace {

// Zero-dependency NVIDIA Reflex DX11 runtime ABI via nvapi64.dll!nvapi_QueryInterface.
// Struct layouts & version macros match NVIDIA nvapi.h (#pragma pack(push, 8)).
constexpr unsigned int kPciVendorNvidia = 0x10DEu;

constexpr uint32_t kNvApiIdInitialize          = 0x0150E828u;
constexpr uint32_t kNvApiIdUnload              = 0xD22BDD7Eu;
constexpr uint32_t kNvApiIdD3dSetSleepMode     = 0xAC1CA9E0u;
constexpr uint32_t kNvApiIdD3dSleep            = 0x852CD1D2u;
constexpr uint32_t kNvApiIdD3dSetLatencyMarker = 0xD9984C05u;

constexpr int32_t  kNvApiOk              = 0;
constexpr uint32_t kMarkerSimStart       = 0u;
constexpr uint32_t kMarkerSimEnd         = 1u;

#pragma pack(push, 8)
struct NvSetSleepModeParamsV1 {
    uint32_t version;
    uint8_t  bLowLatencyMode;
    uint8_t  bLowLatencyBoost;
    uint32_t minimumIntervalUs;
    uint8_t  bUseMarkersToOptimize;
    uint8_t  bUseMinQueueTime;
    uint8_t  rsvd[30];
};

struct NvLatencyMarkerParamsV1 {
    uint32_t version;
    uint64_t frameID;
    uint32_t markerType;
    uint64_t rsvd0;
    uint8_t  rsvd[56];
};
#pragma pack(pop)

static_assert(sizeof(NvSetSleepModeParamsV1) == 44, "NvSetSleepModeParamsV1 size mismatch vs nvapi.h!");
static_assert(offsetof(NvSetSleepModeParamsV1, minimumIntervalUs) == 8);
static_assert(offsetof(NvSetSleepModeParamsV1, bUseMarkersToOptimize) == 12);
static_assert(offsetof(NvSetSleepModeParamsV1, rsvd) == 14);

static_assert(sizeof(NvLatencyMarkerParamsV1) == 88, "NvLatencyMarkerParamsV1 size mismatch vs nvapi.h!");
static_assert(offsetof(NvLatencyMarkerParamsV1, frameID) == 8);
static_assert(offsetof(NvLatencyMarkerParamsV1, markerType) == 16);
static_assert(offsetof(NvLatencyMarkerParamsV1, rsvd0) == 24);
static_assert(offsetof(NvLatencyMarkerParamsV1, rsvd) == 32);

constexpr uint32_t kNvSetSleepModeParamsVer1  = static_cast<uint32_t>(sizeof(NvSetSleepModeParamsV1) | (1u << 16));
constexpr uint32_t kNvLatencyMarkerParamsVer1 = static_cast<uint32_t>(sizeof(NvLatencyMarkerParamsV1) | (1u << 16));

using PfnNvApiQueryInterface     = void*(__cdecl*)(uint32_t id);
using PfnNvApiInitialize         = int32_t(__cdecl*)();
using PfnNvApiUnload             = int32_t(__cdecl*)();
using PfnNvApiD3dSetSleepMode    = int32_t(__cdecl*)(IUnknown* pDev, NvSetSleepModeParamsV1* pParams);
using PfnNvApiD3dSleep           = int32_t(__cdecl*)(IUnknown* pDev);
using PfnNvApiD3dSetLatencyMarker = int32_t(__cdecl*)(IUnknown* pDev, NvLatencyMarkerParamsV1* pParams);

SRWLOCK g_initLock   = SRWLOCK_INIT;
SRWLOCK g_deviceLock = SRWLOCK_INIT;

std::atomic<bool>     g_initAttempted{false};
std::atomic<bool>     g_available{false};
std::atomic<uint32_t> g_activeCalls{0u};

HMODULE                     g_nvapiModule      = nullptr;
bool                        g_nvapiLoadedByUs  = false;
bool                        g_nvapiInitialized = false;
PfnNvApiUnload              g_nvUnload         = nullptr;
PfnNvApiD3dSetSleepMode     g_setSleepMode     = nullptr;
PfnNvApiD3dSleep            g_d3dSleep         = nullptr;
PfnNvApiD3dSetLatencyMarker g_setLatencyMarker = nullptr;
ID3D11Device*               g_device           = nullptr;

// Thread-1-owned applied state (all updates occur from Hooked_ClientUpdate).
bool       g_appliedStateValid    = false;
ReflexMode g_appliedMode          = ReflexMode::Off;
uint32_t   g_appliedMinIntervalUs = 0u;
uint64_t   g_nextFrameId          = 0u;

struct ActiveSimMarkerState {
    ID3D11Device* device  = nullptr;
    uint64_t      frameId = 0u;
};
ActiveSimMarkerState g_activeSimMarker{};

void* QueryNvApiFnSeh(PfnNvApiQueryInterface qi, uint32_t id) noexcept {
    if (!qi) {
        return nullptr;
    }
    __try {
        return qi(id);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

int32_t CallNvApiNoArgSeh(int32_t(__cdecl* fn)()) noexcept {
    if (!fn) {
        return -1;
    }
    __try {
        return fn();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

int32_t CallSetSleepModeSeh(
    PfnNvApiD3dSetSleepMode fn,
    IUnknown* dev,
    NvSetSleepModeParamsV1* params) noexcept {
    if (!fn || !dev || !params) {
        return -1;
    }
    __try {
        return fn(dev, params);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

int32_t CallD3dSleepSeh(PfnNvApiD3dSleep fn, IUnknown* dev) noexcept {
    if (!fn || !dev) {
        return -1;
    }
    __try {
        return fn(dev);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

int32_t CallSetLatencyMarkerSeh(
    PfnNvApiD3dSetLatencyMarker fn,
    IUnknown* dev,
    NvLatencyMarkerParamsV1* params) noexcept {
    if (!fn || !dev || !params) {
        return -1;
    }
    __try {
        return fn(dev, params);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

ID3D11Device* QueryD3d11DeviceSeh(IUnknown* pDevice) noexcept {
    if (!pDevice) {
        return nullptr;
    }
    __try {
        ID3D11Device* d3dDevice = nullptr;
        if (FAILED(pDevice->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3dDevice)))) {
            return nullptr;
        }
        return d3dDevice;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void SafeReleaseDeviceSeh(ID3D11Device* dev) noexcept {
    if (!dev) {
        return;
    }
    __try {
        dev->Release();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

ID3D11Device* AcquireActiveDeviceRef() noexcept {
    AcquireSRWLockShared(&g_deviceLock);
    ID3D11Device* dev = g_device;
    if (dev) {
        __try {
            dev->AddRef();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            dev = nullptr;
        }
    }
    ReleaseSRWLockShared(&g_deviceLock);
    return dev;
}

NvSetSleepModeParamsV1 BuildSleepModeParams(ReflexMode mode, uint32_t minIntervalUs) noexcept {
    NvSetSleepModeParamsV1 p{};
    p.version               = kNvSetSleepModeParamsVer1;
    p.bLowLatencyMode       = (mode != ReflexMode::Off) ? 1u : 0u;
    p.bLowLatencyBoost      = (mode == ReflexMode::Boost) ? 1u : 0u;
    p.minimumIntervalUs     = (mode != ReflexMode::Off) ? minIntervalUs : 0u;
    p.bUseMarkersToOptimize = 0u;
    p.bUseMinQueueTime      = 0u;
    return p;
}

uint32_t ResolveReflexMinIntervalUs(const Config& cfg) noexcept {
    if (cfg.nvidiaReflex == ReflexMode::Off) {
        return 0u;
    }
    const unsigned int fps = ResolveDriverTargetFps(cfg);
    if (fps == 0u) {
        return 0u;
    }
    const double us = 1000000.0 / static_cast<double>(fps);
    const long rounded = std::lround(us);
    return static_cast<uint32_t>((rounded > 0L) ? rounded : 1L);
}

const char* DescribeReflexMode(ReflexMode mode) noexcept {
    switch (mode) {
        case ReflexMode::Off:   return "Off";
        case ReflexMode::Boost: return "On + Boost";
        case ReflexMode::On:
        default:                return "On";
    }
}

void EmitLatencyMarker(ID3D11Device* dev, uint64_t frameId, uint32_t markerType) noexcept {
    PfnNvApiD3dSetLatencyMarker markerFn = g_setLatencyMarker;
    if (!markerFn || !dev) {
        return;
    }
    NvLatencyMarkerParamsV1 mp{};
    mp.version    = kNvLatencyMarkerParamsVer1;
    mp.frameID    = frameId;
    mp.markerType = markerType;
    (void)CallSetLatencyMarkerSeh(markerFn, dev, &mp);
}

void DisableAndReleaseDevice(ID3D11Device* dev, bool disableSleepMode) noexcept {
    if (!dev) {
        return;
    }
    if (disableSleepMode && g_setSleepMode) {
        NvSetSleepModeParamsV1 offParams = BuildSleepModeParams(ReflexMode::Off, 0u);
        (void)CallSetSleepModeSeh(g_setSleepMode, dev, &offParams);
    }
    SafeReleaseDeviceSeh(dev);
}

} // namespace

bool TryInitNvidiaReflex(IUnknown* pDevice) noexcept {
    if (!IsLowLatencyHookArmed() || !pDevice) {
        return false;
    }

    ID3D11Device* candidateDev = QueryD3d11DeviceSeh(pDevice);
    if (!candidateDev) {
        return false;
    }

    // Fast path if the exact same device was already probed and initialized.
    AcquireSRWLockShared(&g_deviceLock);
    const bool sameDevice = (g_device == candidateDev);
    ReleaseSRWLockShared(&g_deviceLock);
    if (sameDevice && g_initAttempted.load(std::memory_order_acquire)) {
        SafeReleaseDeviceSeh(candidateDev);
        return g_available.load(std::memory_order_acquire);
    }

    AcquireSRWLockExclusive(&g_initLock);

    AcquireSRWLockShared(&g_deviceLock);
    const bool lockedSameDevice = (g_device == candidateDev);
    ReleaseSRWLockShared(&g_deviceLock);
    if (lockedSameDevice && g_initAttempted.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_initLock);
        SafeReleaseDeviceSeh(candidateDev);
        return g_available.load(std::memory_order_acquire);
    }

    unsigned int vendorId = 0u;
    unsigned int deviceId = 0u;
    char adapterName[128]{};
    if (!QueryDxgiAdapterInfoSeh(pDevice, vendorId, deviceId, adapterName)) {
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        SafeReleaseDeviceSeh(candidateDev);
        ru::log::Debug("NvidiaReflex: failed to query active DXGI adapter from D3D11 device; Reflex disabled.");
        return false;
    }

    if (vendorId != kPciVendorNvidia) {
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        SafeReleaseDeviceSeh(candidateDev);
        ru::log::Debug(
            "NvidiaReflex: active DXGI adapter is non-NVIDIA (vendor=0x%04X, device=0x%04X, '%s'); NVIDIA Reflex disabled.",
            vendorId,
            deviceId,
            adapterName);
        return false;
    }

    if (!g_nvapiModule) {
        HMODULE mod = GetModuleHandleW(L"nvapi64.dll");
        if (mod) {
            g_nvapiModule     = mod;
            g_nvapiLoadedByUs = false;
        } else {
            mod = LoadLibraryW(L"nvapi64.dll");
            if (!mod) {
                g_initAttempted.store(true, std::memory_order_release);
                ReleaseSRWLockExclusive(&g_initLock);
                SafeReleaseDeviceSeh(candidateDev);
                ru::log::Debug("NvidiaReflex: nvapi64.dll not present; NVIDIA Reflex unavailable.");
                return false;
            }
            g_nvapiModule     = mod;
            g_nvapiLoadedByUs = true;
        }
    }

    if (!g_setSleepMode || !g_d3dSleep) {
        const auto qi = reinterpret_cast<PfnNvApiQueryInterface>(
            GetProcAddress(g_nvapiModule, "nvapi_QueryInterface"));
        if (!qi) {
            g_initAttempted.store(true, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_initLock);
            SafeReleaseDeviceSeh(candidateDev);
            ru::log::Debug("NvidiaReflex: nvapi64.dll!nvapi_QueryInterface export missing; Reflex unavailable.");
            return false;
        }

        const auto nvInit = reinterpret_cast<PfnNvApiInitialize>(QueryNvApiFnSeh(qi, kNvApiIdInitialize));
        const auto nvUnload = reinterpret_cast<PfnNvApiUnload>(QueryNvApiFnSeh(qi, kNvApiIdUnload));
        const auto setSleep = reinterpret_cast<PfnNvApiD3dSetSleepMode>(
            QueryNvApiFnSeh(qi, kNvApiIdD3dSetSleepMode));
        const auto d3dSleep = reinterpret_cast<PfnNvApiD3dSleep>(QueryNvApiFnSeh(qi, kNvApiIdD3dSleep));
        const auto setMarker = reinterpret_cast<PfnNvApiD3dSetLatencyMarker>(
            QueryNvApiFnSeh(qi, kNvApiIdD3dSetLatencyMarker));

        if (!nvInit || !setSleep || !d3dSleep) {
            g_initAttempted.store(true, std::memory_order_release);
            ReleaseSRWLockExclusive(&g_initLock);
            SafeReleaseDeviceSeh(candidateDev);
            ru::log::Debug("NvidiaReflex: required NVAPI Reflex entry points unavailable in nvapi64.dll.");
            return false;
        }

        if (!g_nvapiInitialized) {
            const int32_t initStatus = CallNvApiNoArgSeh(nvInit);
            if (initStatus != kNvApiOk) {
                g_initAttempted.store(true, std::memory_order_release);
                ReleaseSRWLockExclusive(&g_initLock);
                SafeReleaseDeviceSeh(candidateDev);
                ru::log::Debug(
                    "NvidiaReflex: NvAPI_Initialize failed (status=%d); NVIDIA Reflex unavailable.",
                    initStatus);
                return false;
            }
            g_nvapiInitialized = true;
        }

        g_nvUnload         = nvUnload;
        g_setSleepMode     = setSleep;
        g_d3dSleep         = d3dSleep;
        g_setLatencyMarker = setMarker;
    }

    // Capability probe on the active ID3D11Device in disabled state.
    NvSetSleepModeParamsV1 probeParams = BuildSleepModeParams(ReflexMode::Off, 0u);
    const int32_t probeStatus          = CallSetSleepModeSeh(g_setSleepMode, candidateDev, &probeParams);
    if (probeStatus != kNvApiOk) {
        g_available.store(false, std::memory_order_release);
        g_initAttempted.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_initLock);
        SafeReleaseDeviceSeh(candidateDev);
        ru::log::Info(
            "NvidiaReflex: GPU/driver does not support Reflex DX11 (vendor=0x%04X, device=0x%04X, '%s', status=%d); feature hidden.",
            vendorId,
            deviceId,
            adapterName,
            probeStatus);
        return false;
    }

    ID3D11Device* prevDev = nullptr;
    AcquireSRWLockExclusive(&g_deviceLock);
    prevDev  = g_device;
    g_device = candidateDev;
    ReleaseSRWLockExclusive(&g_deviceLock);

    g_appliedStateValid    = false;
    g_appliedMode          = ReflexMode::Off;
    g_appliedMinIntervalUs = 0u;

    g_available.store(true, std::memory_order_release);
    g_initAttempted.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_initLock);

    if (prevDev) {
        DisableAndReleaseDevice(prevDev, true);
    }

    ru::log::Info(
        "NvidiaReflex: NVIDIA Reflex DX11 detected and initialized via nvapi64.dll (vendor=0x%04X, device=0x%04X, '%s', markers=%d).",
        vendorId,
        deviceId,
        adapterName,
        g_setLatencyMarker ? 1 : 0);
    return true;
}

bool IsNvidiaReflexAvailable() noexcept {
    return g_available.load(std::memory_order_acquire);
}

bool IsNvidiaReflexLimiterActive() noexcept {
    return g_available.load(std::memory_order_acquire) &&
           Config::Get().nvidiaReflex != ReflexMode::Off;
}

bool StepNvidiaReflexBeforeInput() noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_available.load(std::memory_order_acquire)) {
        return false;
    }

    ID3D11Device* dev = AcquireActiveDeviceRef();
    if (!dev) {
        return false;
    }

    const Config cfg = Config::Get();
    const ReflexMode wantMode = cfg.nvidiaReflex;
    const uint32_t wantMinIntervalUs = ResolveReflexMinIntervalUs(cfg);

    if (!g_appliedStateValid ||
        g_appliedMode != wantMode ||
        g_appliedMinIntervalUs != wantMinIntervalUs) {
        NvSetSleepModeParamsV1 params = BuildSleepModeParams(wantMode, wantMinIntervalUs);
        const int32_t status          = CallSetSleepModeSeh(g_setSleepMode, dev, &params);
        if (status == kNvApiOk) {
            g_appliedStateValid    = true;
            g_appliedMode          = wantMode;
            g_appliedMinIntervalUs = wantMinIntervalUs;
            if (wantMode != ReflexMode::Off) {
                const unsigned int targetFps = ResolveDriverTargetFps(cfg);
                if (wantMinIntervalUs == 0u || targetFps == 0u) {
                    ru::log::Info(
                        "NvidiaReflex: mode=%s (FPS limit=Unlimited; Frostbite FPS cap bypassed).",
                        DescribeReflexMode(wantMode));
                } else {
                    ru::log::Info(
                        "NvidiaReflex: mode=%s (FPS limit=%u, interval=%u us; using Reflex frame limiter).",
                        DescribeReflexMode(wantMode),
                        targetFps,
                        wantMinIntervalUs);
                }
            } else {
                ru::log::Info("NvidiaReflex: mode=Off (restored Frostbite frame limiter).");
            }
        } else {
            ru::log::Warn(
                "NvidiaReflex: NvAPI_D3D_SetSleepMode failed (status=%d); disabling NVIDIA Reflex.",
                status);
            g_available.store(false, std::memory_order_release);
            DisableAndReleaseDevice(dev, false);
            ru::engine::RequestImmediateSettingsSync();
            return false;
        }
    }

    bool emittedSimStart = false;
    if (wantMode != ReflexMode::Off) {
        const int32_t sleepStatus = CallD3dSleepSeh(g_d3dSleep, dev);
        if (sleepStatus != kNvApiOk) {
            ru::log::Warn(
                "NvidiaReflex: NvAPI_D3D_Sleep failed (status=%d); disabling NVIDIA Reflex.",
                sleepStatus);
            g_available.store(false, std::memory_order_release);
            SafeReleaseDeviceSeh(dev);
            ru::engine::RequestImmediateSettingsSync();
            return false;
        }

        if (g_setLatencyMarker) {
            const uint64_t frameId    = ++g_nextFrameId;
            g_activeSimMarker.device  = dev; // Keeps ref until EndNvidiaReflexSimulation() on Thread 1.
            g_activeSimMarker.frameId = frameId;
            EmitLatencyMarker(dev, frameId, kMarkerSimStart);
            emittedSimStart = true;
        }
    }

    if (!emittedSimStart) {
        SafeReleaseDeviceSeh(dev);
    }
    return emittedSimStart;
}

void EndNvidiaReflexSimulation() noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    ID3D11Device* dev      = g_activeSimMarker.device;
    const uint64_t frameId = g_activeSimMarker.frameId;
    g_activeSimMarker.device  = nullptr;
    g_activeSimMarker.frameId = 0u;
    if (!dev) {
        return;
    }

    if (g_available.load(std::memory_order_acquire)) {
        EmitLatencyMarker(dev, frameId, kMarkerSimEnd);
    }
    SafeReleaseDeviceSeh(dev);
}

void ShutdownNvidiaReflex(bool inDllMain) noexcept {
    g_available.store(false, std::memory_order_release);
    (void)ru::hooks::DrainActiveCalls(g_activeCalls, inDllMain ? 0u : 200u);

    AcquireSRWLockExclusive(&g_initLock);
    AcquireSRWLockExclusive(&g_deviceLock);
    ID3D11Device* dev = g_device;
    g_device = nullptr;
    ReleaseSRWLockExclusive(&g_deviceLock);

    const bool drained     = (g_activeCalls.load(std::memory_order_acquire) == 0u);
    const bool didInit     = g_nvapiInitialized;
    const bool loadedByUs  = g_nvapiLoadedByUs;
    HMODULE nvMod          = g_nvapiModule;
    PfnNvApiUnload unload  = g_nvUnload;

    g_appliedStateValid    = false;
    g_appliedMode          = ReflexMode::Off;
    g_appliedMinIntervalUs = 0u;
    g_initAttempted.store(false, std::memory_order_release);

    if (!inDllMain && drained) {
        g_nvapiInitialized = false;
        g_nvapiLoadedByUs  = false;
        g_nvapiModule      = nullptr;
        g_nvUnload         = nullptr;
        g_setSleepMode     = nullptr;
        g_d3dSleep         = nullptr;
        g_setLatencyMarker = nullptr;
    }
    ReleaseSRWLockExclusive(&g_initLock);

    if (inDllMain || !drained) {
        return;
    }

    if (dev) {
        DisableAndReleaseDevice(dev, true);
    }
    if (didInit && unload) {
        (void)CallNvApiNoArgSeh(unload);
    }
    if (loadedByUs && nvMod) {
        FreeLibrary(nvMod);
    }
}

} // namespace ru::display
