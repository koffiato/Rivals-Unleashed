// SPDX-License-Identifier: MIT
#include "display/NvidiaReflex.h"

#include "core/Config.h"
#include "core/RuntimeState.h"
#include "frostbite/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "display/AntiLag2.h"

#include <windows.h>
#include <d3d11.h>
#include <evntrace.h>
#include <TraceLoggingProvider.h>

#pragma comment(lib, "advapi32.lib")

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <array>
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

constexpr int32_t  kNvApiOk                 = 0;
constexpr uint32_t kMarkerSimStart          = 0u;
constexpr uint32_t kMarkerSimEnd            = 1u;
constexpr uint32_t kMarkerRenderSubmitStart = 2u;
constexpr uint32_t kMarkerRenderSubmitEnd   = 3u;
constexpr uint32_t kMarkerPresentStart      = 4u;
constexpr uint32_t kMarkerPresentEnd        = 5u;
constexpr uint32_t kMarkerInputSample       = 6u;
constexpr uint32_t kMarkerPcLatencyPing     = 8u;

// Official NVIDIA PCLStats TraceLogging ETW provider ({0D216F06-82A6-4D49-BC4F-8F38AE56EFAB})
// consumed by NVIDIA App Overlay, GeForce Experience, FrameView, and PresentMon to display
// live PC Latency (PCL) metrics without external SDK DLLs.
TRACELOGGING_DEFINE_PROVIDER(
    g_pclStatsProvider,
    "PCLStatsTraceLoggingProvider",
    (0x0d216f06, 0x82a6, 0x4d49, 0xbc, 0x4f, 0x8f, 0x38, 0xae, 0x56, 0xef, 0xab));

constexpr wchar_t kPclStatsPingMsgName[] = L"PC_Latency_Stats_Ping";

// Verified NFS14.exe v1.4.0.0 x64 addresses, .pdata bounds, vtable slots & signatures.
constexpr uintptr_t kAddrClientUpdateInput       = 0x14027C3B0ULL;
constexpr uintptr_t kAddrClientUpdateInputEnd    = 0x14027C49CULL;
constexpr uint8_t   kSigClientUpdateInput[16]    = {
    0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74,
    0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x0F,
};

constexpr uintptr_t kAddrBeginFrame              = 0x14029CFE0ULL;
constexpr uintptr_t kAddrBeginFrameEnd           = 0x14029D699ULL;
constexpr uintptr_t kAddrBeginFrameDispatch      = 0x14029D49BULL; // Post-skip inline/worker dispatch point
constexpr uint8_t   kSigBeginFrameDispatch[16]   = {
    0x44, 0x38, 0xA6, 0x80, 0x00, 0x00, 0x00, 0x0F,
    0x84, 0x21, 0x01, 0x00, 0x00, 0xE8, 0xD3, 0xB6,
};

constexpr uintptr_t kAddrGameRendererRender      = 0x1402A6B70ULL;
constexpr uintptr_t kAddrGameRendererRenderEnd   = 0x1402A72BEULL;
constexpr size_t    kOffGameRendererFenceFlag    = 0x81ULL;
constexpr uint8_t   kSigGameRendererRender[16]   = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0xB8,
};

constexpr uintptr_t kVtableDx11RenderDevice       = 0x1414E5400ULL;
constexpr uintptr_t kExpectedDx11DeviceVt0       = 0x1405E3210ULL;
constexpr uintptr_t kVtableSlotDx11FenceWait     = 0x1414E5420ULL; // vt[4]
constexpr uintptr_t kAddrDx11FenceWait           = 0x1405E5360ULL;
constexpr uintptr_t kAddrDx11FenceWaitEnd        = 0x1405E53A1ULL; // Chained .pdata [0x1405E5360..0x1405E564A)
constexpr uint8_t   kSigDx11FenceWait[16]        = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C,
    0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x70, 0x48,
};

constexpr uintptr_t kVtableSlotDx11PresentScreens = 0x1414E5428ULL; // vt[5]
constexpr uintptr_t kAddrDx11PresentScreens       = 0x1405EC9D0ULL;
constexpr uintptr_t kAddrDx11PresentScreensEnd    = 0x1405ECFA2ULL;
constexpr uint8_t   kSigDx11PresentScreens[16]    = {
    0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x90,
};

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

using PfnNvApiQueryInterface      = void*(__cdecl*)(uint32_t id);
using PfnNvApiInitialize          = int32_t(__cdecl*)();
using PfnNvApiUnload              = int32_t(__cdecl*)();
using PfnNvApiD3dSetSleepMode     = int32_t(__cdecl*)(IUnknown* pDev, NvSetSleepModeParamsV1* pParams);
using PfnNvApiD3dSleep            = int32_t(__cdecl*)(IUnknown* pDev);
using PfnNvApiD3dSetLatencyMarker = int32_t(__cdecl*)(IUnknown* pDev, NvLatencyMarkerParamsV1* pParams);

using FnDx11FenceWait      = void(__fastcall*)(void* self, uint32_t frameParam);
using FnDx11PresentScreens = void(__fastcall*)(void* self, uint8_t doPresent);

SRWLOCK g_initLock   = SRWLOCK_INIT;
SRWLOCK g_deviceLock = SRWLOCK_INIT;
SRWLOCK g_fifoLock   = SRWLOCK_INIT;

std::atomic<bool>     g_initAttempted{false};
std::atomic<bool>     g_available{false};
std::atomic<bool>     g_markerHooksAttempted{false};
std::atomic<bool>     g_markerPipelineReady{false};
std::atomic<uint32_t>  g_activeCalls{0u};
std::atomic<uint32_t>  g_activeDriverCalls{0u};
std::atomic<uint32_t>  g_swapChainTransitionDepth{0u};
std::atomic<ULONGLONG> g_lastTransitionEndTick{0ULL};
std::atomic<uint32_t>  g_consecutiveSleepErrors{0u};
std::atomic<bool>      g_loggedMarkerErrorOnce{false};
constexpr uint32_t     kTransitionDrainMs = 50u;
constexpr uint32_t     kMaxConsecutiveSleepErrors = 3u;
constexpr ULONGLONG    kPostTransitionSleepGraceMs = 1500ULL;

// PCLStats ETW & PC_Latency_Stats_Ping thread state
SRWLOCK               g_pclLock = SRWLOCK_INIT;
std::atomic<bool>     g_pclStatsEnabled{false};
std::atomic<UINT>     g_pclPingMessage{0u};
bool                  g_pclProviderRegistered = false;
HANDLE                g_pclQuitEvent          = nullptr;
HANDLE                g_pclPingThread         = nullptr;

HMODULE                     g_nvapiModule      = nullptr;
bool                        g_nvapiLoadedByUs  = false;
bool                        g_nvapiInitialized = false;
PfnNvApiUnload              g_nvUnload         = nullptr;
PfnNvApiD3dSetSleepMode     g_setSleepMode     = nullptr;
PfnNvApiD3dSleep            g_d3dSleep         = nullptr;
PfnNvApiD3dSetLatencyMarker g_setLatencyMarker = nullptr;
ID3D11Device*               g_device           = nullptr;

// Lazy Reflex-only marker hooks (never armed on non-NVIDIA / Reflex-incapable systems)
ru::NoDestruct<SafetyHookInline> g_updateInputHook{};
ru::NoDestruct<SafetyHookMid>    g_beginFrameDispatchHook{};
ru::NoDestruct<SafetyHookInline> g_gameRendererRenderHook{};
std::atomic<bool>                g_fenceVtableHooked{false};
std::atomic<bool>                g_presentScreensVtableHooked{false};
std::atomic<FnDx11FenceWait>     g_origDx11FenceWait{nullptr};
std::atomic<FnDx11PresentScreens> g_origDx11PresentScreens{nullptr};

// Main-thread (Thread 1) simulation/input tracking
bool       g_appliedStateValid    = false;
ReflexMode g_appliedMode          = ReflexMode::Off;
uint32_t   g_appliedMinIntervalUs = 0u;
uint64_t   g_nextFrameId          = 0u;
std::atomic<uint64_t> g_mainFrameId{0u};
std::atomic<uint64_t> g_inputSampledFrameId{0u};

ru::seh::FaultSite g_nvApiFault{"NvidiaReflex::NvApi"};
ru::seh::FaultSite g_d3dDevFault{"NvidiaReflex::D3dDevice"};

struct ActiveFrameMarker {
    ID3D11Device* device  = nullptr;
    uint64_t      frameId = 0u;
};
ActiveFrameMarker g_activeSimMarker{};
ActiveFrameMarker g_activePresentMarker{};

// Fixed-size FIFO passing exact main-thread frameIDs into GameRenderer::render
constexpr size_t kRenderFifoCap = 16u;
std::array<uint64_t, kRenderFifoCap> g_renderFrameFifo{};
size_t g_fifoHead  = 0u;
size_t g_fifoTail  = 0u;
size_t g_fifoCount = 0u;

// Render-thread state for the currently executing GameRenderer::render invocation
std::atomic<DWORD>    g_renderThreadId{0u};
std::atomic<uint64_t> g_renderActiveFrameId{0u};
std::atomic<bool>     g_renderWaitingFence{false};
std::atomic<bool>     g_renderSubmitStarted{false};
std::atomic<bool>     g_insidePresentScreens{false};
std::atomic<bool>     g_presentMarkedThisFrame{false};

void PushRenderFrameId(uint64_t frameId) noexcept {
    AcquireSRWLockExclusive(&g_fifoLock);
    if (g_fifoCount == kRenderFifoCap) {
        g_fifoHead = (g_fifoHead + 1u) % kRenderFifoCap;
        --g_fifoCount;
    }
    g_renderFrameFifo[g_fifoTail] = frameId;
    g_fifoTail                    = (g_fifoTail + 1u) % kRenderFifoCap;
    ++g_fifoCount;
    ReleaseSRWLockExclusive(&g_fifoLock);
}

uint64_t PopRenderFrameId() noexcept {
    uint64_t out = 0u;
    AcquireSRWLockExclusive(&g_fifoLock);
    if (g_fifoCount > 0u) {
        out        = g_renderFrameFifo[g_fifoHead];
        g_fifoHead = (g_fifoHead + 1u) % kRenderFifoCap;
        --g_fifoCount;
    }
    ReleaseSRWLockExclusive(&g_fifoLock);
    return out;
}

void ClearRenderFrameFifo() noexcept {
    AcquireSRWLockExclusive(&g_fifoLock);
    g_fifoHead  = 0u;
    g_fifoTail  = 0u;
    g_fifoCount = 0u;
    ReleaseSRWLockExclusive(&g_fifoLock);
}

void* QueryNvApiFnSeh(PfnNvApiQueryInterface qi, uint32_t id) noexcept {
    if (!qi) {
        return nullptr;
    }
    __try {
        return qi(id);
    } __except (ru::seh::RecordFaultFilter(g_nvApiFault, GetExceptionCode())) {
        return nullptr;
    }
}

int32_t CallNvApiNoArgSeh(int32_t(__cdecl* fn)()) noexcept {
    if (!fn) {
        return -1;
    }
    __try {
        return fn();
    } __except (ru::seh::RecordFaultFilter(g_nvApiFault, GetExceptionCode())) {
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
    } __except (ru::seh::RecordFaultFilter(g_nvApiFault, GetExceptionCode())) {
        return -1;
    }
}

int32_t CallD3dSleepSeh(PfnNvApiD3dSleep fn, IUnknown* dev) noexcept {
    if (!fn || !dev) {
        return -1;
    }
    __try {
        return fn(dev);
    } __except (ru::seh::RecordFaultFilter(g_nvApiFault, GetExceptionCode())) {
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
    } __except (ru::seh::RecordFaultFilter(g_nvApiFault, GetExceptionCode())) {
        return -1;
    }
}

uint8_t ReadByteSeh(uintptr_t addr, uint8_t fallback) noexcept {
    if (addr < 0x10000ULL) {
        return fallback;
    }
    __try {
        return *reinterpret_cast<const uint8_t*>(addr);
    } __except (ru::seh::RecordFaultFilter(g_d3dDevFault, GetExceptionCode())) {
        return fallback;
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
    } __except (ru::seh::RecordFaultFilter(g_d3dDevFault, GetExceptionCode())) {
        return nullptr;
    }
}

void SafeReleaseDeviceSeh(ID3D11Device* dev) noexcept {
    if (!dev) {
        return;
    }
    __try {
        dev->Release();
    } __except (ru::seh::RecordFaultFilter(g_d3dDevFault, GetExceptionCode())) {
    }
}

ID3D11Device* AcquireActiveDeviceRef() noexcept {
    AcquireSRWLockShared(&g_deviceLock);
    ID3D11Device* dev = g_device;
    if (dev) {
        __try {
            dev->AddRef();
        } __except (ru::seh::RecordFaultFilter(g_d3dDevFault, GetExceptionCode())) {
            dev = nullptr;
        }
    }
    ReleaseSRWLockShared(&g_deviceLock);
    return dev;
}

NvSetSleepModeParamsV1 BuildSleepModeParams(ReflexMode mode, uint32_t minIntervalUs) noexcept {
    const bool enable = (mode != ReflexMode::Off);
    NvSetSleepModeParamsV1 p{};
    p.version               = kNvSetSleepModeParamsVer1;
    p.bLowLatencyMode       = enable ? 1u : 0u;
    p.bLowLatencyBoost      = (mode == ReflexMode::Boost) ? 1u : 0u;
    p.minimumIntervalUs     = enable ? minIntervalUs : 0u;
    p.bUseMarkersToOptimize = (enable && g_markerPipelineReady.load(std::memory_order_acquire)) ? 1u : 0u;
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
    const double us    = 1000000.0 / static_cast<double>(fps);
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

void EmitPclStatsMarker(uint32_t markerType, uint64_t frameId) noexcept {
    // PCLStats deprecates INPUT_SAMPLE (6); emit all standard Reflex/PCL pipeline markers + PC_LATENCY_PING (8).
    if (frameId == 0u || markerType == kMarkerInputSample || !g_pclStatsEnabled.load(std::memory_order_acquire)) {
        return;
    }
    TraceLoggingWrite(
        g_pclStatsProvider,
        "PCLStatsEvent",
        TraceLoggingUInt32(markerType, "Marker"),
        TraceLoggingUInt64(frameId, "FrameID"));
}

void WINAPI PclStatsProviderCallback(
    LPCGUID /*sourceId*/,
    ULONG controlCode,
    UCHAR /*level*/,
    ULONGLONG /*matchAnyKeyword*/,
    ULONGLONG /*matchAllKeyword*/,
    PEVENT_FILTER_DESCRIPTOR /*filterData*/,
    PVOID /*callbackContext*/) noexcept {
    switch (controlCode) {
        case EVENT_CONTROL_CODE_ENABLE_PROVIDER:
            g_pclStatsEnabled.store(true, std::memory_order_release);
            break;
        case EVENT_CONTROL_CODE_DISABLE_PROVIDER:
            g_pclStatsEnabled.store(false, std::memory_order_release);
            break;
        case EVENT_CONTROL_CODE_CAPTURE_STATE:
            TraceLoggingWrite(
                g_pclStatsProvider,
                "PCLStatsFlags",
                TraceLoggingUInt32(0u, "Flags"));
            break;
        default:
            break;
    }
}

DWORD WINAPI PclStatsPingThreadProc(LPVOID param) noexcept {
    const HANDLE quitEvent             = static_cast<HANDLE>(param);
    constexpr DWORD kMinPingIntervalMs = 100u;
    constexpr DWORD kPingRangeMs       = 200u; // 100..299 ms randomized interval matching NVIDIA pclstats.h
    uint32_t rngState                  = static_cast<uint32_t>(GetTickCount64() ^ GetCurrentThreadId());
    if (rngState == 0u) {
        rngState = 0x9E3779B9u;
    }

    for (;;) {
        rngState ^= rngState << 13;
        rngState ^= rngState >> 17;
        rngState ^= rngState << 5;
        const DWORD waitMs = kMinPingIntervalMs + (rngState % kPingRangeMs);

        if (!quitEvent || WaitForSingleObject(quitEvent, waitMs) != WAIT_TIMEOUT) {
            break;
        }
        if (!g_pclStatsEnabled.load(std::memory_order_acquire)) {
            continue;
        }
        const UINT pingMsg = g_pclPingMessage.load(std::memory_order_acquire);
        if (pingMsg == 0u) {
            break;
        }
        const HWND fgHwnd = GetForegroundWindow();
        if (!fgHwnd) {
            continue;
        }
        DWORD fgPid = 0u;
        (void)GetWindowThreadProcessId(fgHwnd, &fgPid);
        if (fgPid == GetCurrentProcessId()) {
            TraceLoggingWrite(
                g_pclStatsProvider,
                "PCLStatsInput",
                TraceLoggingUInt32(pingMsg, "MsgId"));
            PostMessageW(fgHwnd, pingMsg, 0, 0);
        }
    }
    return 0u;
}

void StartPclStatsOnce() noexcept {
    AcquireSRWLockExclusive(&g_pclLock);
    if (g_pclProviderRegistered) {
        ReleaseSRWLockExclusive(&g_pclLock);
        return;
    }

    UINT msg = g_pclPingMessage.load(std::memory_order_acquire);
    if (msg == 0u) {
        msg = RegisterWindowMessageW(kPclStatsPingMsgName);
        g_pclPingMessage.store(msg, std::memory_order_release);
    }

    if (!g_pclQuitEvent) {
        g_pclQuitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    if (g_pclQuitEvent) {
        if (TraceLoggingRegisterEx(g_pclStatsProvider, &PclStatsProviderCallback, nullptr) == ERROR_SUCCESS) {
            g_pclProviderRegistered = true;
            TraceLoggingWrite(g_pclStatsProvider, "PCLStatsInit");
            if (!g_pclPingThread && msg != 0u) {
                g_pclPingThread = CreateThread(nullptr, 0, &PclStatsPingThreadProc, g_pclQuitEvent, 0, nullptr);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_pclLock);
}

void EmitLatencyMarker(ID3D11Device* dev, uint64_t frameId, uint32_t markerType) noexcept {
    if (frameId == 0u || g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
        return;
    }
    EmitPclStatsMarker(markerType, frameId);

    PfnNvApiD3dSetLatencyMarker markerFn = g_setLatencyMarker;
    if (!markerFn || !dev) {
        return;
    }
    ru::hooks::ScopedActiveCall<uint32_t> driverGuard(g_activeDriverCalls);
    if (g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
        return;
    }
    NvLatencyMarkerParamsV1 mp{};
    mp.version    = kNvLatencyMarkerParamsVer1;
    mp.frameID    = frameId;
    mp.markerType = markerType;
    const int32_t status = CallSetLatencyMarkerSeh(markerFn, dev, &mp);
    if (status != kNvApiOk && !g_loggedMarkerErrorOnce.exchange(true, std::memory_order_acq_rel)) {
        ru::log::Warn(
            "NvidiaReflex: NvAPI_D3D_SetLatencyMarker(marker=%u) returned status=%d.",
            markerType,
            status);
    }
}

void EmitMarkerWithActiveDevice(uint64_t frameId, uint32_t markerType) noexcept {
    if (frameId == 0u) {
        return;
    }
    if (!g_setLatencyMarker) {
        EmitPclStatsMarker(markerType, frameId);
        return;
    }
    if (ID3D11Device* dev = AcquireActiveDeviceRef()) {
        EmitLatencyMarker(dev, frameId, markerType);
        SafeReleaseDeviceSeh(dev);
    } else {
        EmitPclStatsMarker(markerType, frameId);
    }
}

ID3D11Device* DetachActiveDevice() noexcept {
    AcquireSRWLockExclusive(&g_deviceLock);
    ID3D11Device* dev = g_device;
    g_device = nullptr;
    ReleaseSRWLockExclusive(&g_deviceLock);
    return dev;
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

void __fastcall Hooked_ClientUpdateInput(void* self, float deltaTime, uint8_t isSimTick) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_markerPipelineReady.load(std::memory_order_acquire) &&
        g_available.load(std::memory_order_acquire)) {
        const uint64_t frameId = g_mainFrameId.load(std::memory_order_acquire);
        if (frameId != 0u &&
            g_inputSampledFrameId.exchange(frameId, std::memory_order_acq_rel) != frameId) {
            EmitMarkerWithActiveDevice(frameId, kMarkerInputSample);
        }
    }
    if (*g_updateInputHook) {
        g_updateInputHook->call<void>(self, deltaTime, isSimTick);
    }
}

void OnGameRendererDispatchFrame(SafetyHookContext& /*ctx*/) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_markerPipelineReady.load(std::memory_order_acquire)) {
        return;
    }
    const uint64_t frameId = g_available.load(std::memory_order_acquire)
                                 ? g_mainFrameId.load(std::memory_order_acquire)
                                 : 0u;
    PushRenderFrameId(frameId);
}

void __fastcall Hooked_Dx11FenceWait(void* self, uint32_t frameParam) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const FnDx11FenceWait orig = g_origDx11FenceWait.load(std::memory_order_acquire);
    if (orig) {
        orig(self, frameParam);
    }
    if (g_markerPipelineReady.load(std::memory_order_acquire) &&
        g_available.load(std::memory_order_acquire) &&
        GetCurrentThreadId() == g_renderThreadId.load(std::memory_order_acquire) &&
        g_renderWaitingFence.exchange(false, std::memory_order_acq_rel)) {
        const uint64_t frameId = g_renderActiveFrameId.load(std::memory_order_acquire);
        if (frameId != 0u) {
            EmitMarkerWithActiveDevice(frameId, kMarkerRenderSubmitStart);
            g_renderSubmitStarted.store(true, std::memory_order_release);
        }
    }
}

bool IsProcessWindowForegroundForDx11(uintptr_t scrAddr) noexcept {
    HWND hwnd = nullptr;
    if (!ru::seh::SafeReadPtr(scrAddr, reinterpret_cast<uintptr_t&>(hwnd)) || !hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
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

bool HasPendingDisplayTransitionSeh(void* dx11RenderDevice, IUnknown*& outPrimarySwapChain) noexcept {
    outPrimarySwapChain = nullptr;
    const auto devAddr = reinterpret_cast<uintptr_t>(dx11RenderDevice);
    if (!ru::seh::IsPlausibleUserPtr(devAddr)) {
        return false;
    }
    uint32_t screenCount = 0u;
    uintptr_t screens = 0u;
    uintptr_t settings = 0u;
    if (!ru::seh::SafeReadU32(devAddr + 0x30ULL, screenCount) ||
        screenCount == 0u || screenCount > 8u ||
        !ru::seh::SafeReadPtr(devAddr + 0x38ULL, screens) ||
        !ru::seh::IsPlausibleUserPtr(screens) ||
        !ru::seh::SafeReadPtr(devAddr + 0x78ULL, settings) ||
        !ru::seh::IsPlausibleUserPtr(settings)) {
        return false;
    }
    uint8_t nullDriver = 0u;
    uint8_t wantFullscreen = 0u;
    int32_t wantOutputIdx = -1;
    if (!ru::seh::SafeReadU8(settings + 0x60ULL, nullDriver) || nullDriver != 0u ||
        !ru::seh::SafeReadU8(settings + 0x71ULL, wantFullscreen) ||
        !ru::seh::SafeReadI32(settings + 0x34ULL, wantOutputIdx)) {
        return false;
    }
    for (uint32_t i = 0u; i < screenCount; ++i) {
        const uintptr_t scrAddr = screens + static_cast<uintptr_t>(i) * 0xF0ULL;
        uint8_t isFs = 0u;
        uint8_t needResize = 0u;
        int32_t curOutputIdx = -1;
        if (!ru::seh::SafeReadU8(scrAddr + 0x14ULL, isFs) ||
            !ru::seh::SafeReadU8(scrAddr + 0x1AULL, needResize) ||
            !ru::seh::SafeReadI32(scrAddr + 0x34ULL, curOutputIdx)) {
            continue;
        }
        const bool isFg = IsProcessWindowForegroundForDx11(scrAddr);
        const bool willEnterFs = (isFs == 0u && wantFullscreen != 0u && isFg);
        const bool willExitFs  = (isFs != 0u && (wantFullscreen == 0u || !isFg));
        const bool willSwitchMon = (isFs != 0u && wantOutputIdx != curOutputIdx);
        if (willEnterFs || willExitFs || willSwitchMon || needResize != 0u) {
            uintptr_t scPtr = 0u;
            if (ru::seh::SafeReadPtr(scrAddr + 0xB0ULL, scPtr) && ru::seh::IsPlausibleUserPtr(scPtr)) {
                outPrimarySwapChain = reinterpret_cast<IUnknown*>(scPtr);
            }
            return true;
        }
    }
    return false;
}

void __fastcall Hooked_Dx11PresentScreens(void* self, uint8_t doPresent) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const bool isRenderFrame =
        g_markerPipelineReady.load(std::memory_order_acquire) &&
        (GetCurrentThreadId() == g_renderThreadId.load(std::memory_order_acquire));
    if (isRenderFrame) {
        if (g_renderSubmitStarted.exchange(false, std::memory_order_acq_rel) &&
            g_available.load(std::memory_order_acquire)) {
            EmitMarkerWithActiveDevice(
                g_renderActiveFrameId.load(std::memory_order_acquire),
                kMarkerRenderSubmitEnd);
        }
        g_insidePresentScreens.store(true, std::memory_order_release);
    }

    IUnknown* transitionSwapChain = nullptr;
    const bool pendingTransition = HasPendingDisplayTransitionSeh(self, transitionSwapChain);
    if (pendingTransition) {
        BeginAntiLag2SwapChainTransition(transitionSwapChain);
        BeginNvidiaReflexSwapChainTransition();
    }

    if (const FnDx11PresentScreens orig = g_origDx11PresentScreens.load(std::memory_order_acquire)) {
        orig(self, doPresent);
    }

    if (pendingTransition) {
        EndNvidiaReflexSwapChainTransition();
        EndAntiLag2SwapChainTransition();
    }

    if (isRenderFrame) {
        g_insidePresentScreens.store(false, std::memory_order_release);
    }
}

void __fastcall Hooked_GameRendererRender(void* gameRenderer) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_markerPipelineReady.load(std::memory_order_acquire)) {
        if (*g_gameRendererRenderHook) {
            g_gameRendererRenderHook->call<void>(gameRenderer);
        }
        return;
    }

    const uint64_t frameId = PopRenderFrameId();
    g_renderThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    g_renderActiveFrameId.store(frameId, std::memory_order_release);
    g_renderSubmitStarted.store(false, std::memory_order_release);
    g_renderWaitingFence.store(false, std::memory_order_release);
    g_presentMarkedThisFrame.store(false, std::memory_order_release);
    g_insidePresentScreens.store(false, std::memory_order_release);

    if (frameId != 0u && g_available.load(std::memory_order_acquire)) {
        const uint8_t fenceAlreadyWaited =
            ReadByteSeh(reinterpret_cast<uintptr_t>(gameRenderer) + kOffGameRendererFenceFlag, 0u);
        if (fenceAlreadyWaited != 0u) {
            EmitMarkerWithActiveDevice(frameId, kMarkerRenderSubmitStart);
            g_renderSubmitStarted.store(true, std::memory_order_release);
        } else {
            g_renderWaitingFence.store(true, std::memory_order_release);
        }
    }

    if (*g_gameRendererRenderHook) {
        g_gameRendererRenderHook->call<void>(gameRenderer);
    }

    // Fail-safe close if GameRenderer::render returned without entering presentScreens.
    g_renderWaitingFence.store(false, std::memory_order_release);
    g_insidePresentScreens.store(false, std::memory_order_release);
    if (g_renderSubmitStarted.exchange(false, std::memory_order_acq_rel) &&
        frameId != 0u &&
        g_available.load(std::memory_order_acquire)) {
        EmitMarkerWithActiveDevice(frameId, kMarkerRenderSubmitEnd);
    }
    g_renderActiveFrameId.store(0u, std::memory_order_release);
    g_renderThreadId.store(0u, std::memory_order_release);
}

void InstallReflexMarkerHooksOnce() noexcept {
    if (g_markerPipelineReady.load(std::memory_order_acquire) ||
        !g_setLatencyMarker ||
        g_markerHooksAttempted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!ru::mem::IsMemoryReadable(kVtableDx11RenderDevice, sizeof(uintptr_t) * 6u) ||
        *reinterpret_cast<const uintptr_t*>(kVtableDx11RenderDevice) != kExpectedDx11DeviceVt0 ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotDx11FenceWait) != kAddrDx11FenceWait ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotDx11PresentScreens) != kAddrDx11PresentScreens ||
        !ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDx11FenceWait,
            kAddrDx11FenceWaitEnd,
            kSigDx11FenceWait,
            sizeof(kSigDx11FenceWait),
            "Dx11RenderDevice::vfunc_4 (ReflexFence)",
            true) ||
        !ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDx11PresentScreens,
            kAddrDx11PresentScreensEnd,
            kSigDx11PresentScreens,
            sizeof(kSigDx11PresentScreens),
            "Dx11RenderDevice::presentScreens (ReflexRenderEnd)",
            true) ||
        !ru::hooks::VerifyFunctionPdata(
            kAddrBeginFrame,
            kAddrBeginFrameEnd,
            "GameRenderer::beginFrame (ReflexFifoPush)",
            true)) {
        ru::log::Warn("NvidiaReflex: marker hook .pdata/vtable verification failed; using Sleep+Simulation markers only.");
        return;
    }

    g_origDx11FenceWait.store(reinterpret_cast<FnDx11FenceWait>(kAddrDx11FenceWait), std::memory_order_release);
    g_origDx11PresentScreens.store(
        reinterpret_cast<FnDx11PresentScreens>(kAddrDx11PresentScreens),
        std::memory_order_release);

    void* origFenceWait      = nullptr;
    void* origPresentScreens = nullptr;

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200);
    if (!tx.AddInlineVerified(
            g_updateInputHook,
            kAddrClientUpdateInput,
            kAddrClientUpdateInputEnd,
            kSigClientUpdateInput,
            sizeof(kSigClientUpdateInput),
            reinterpret_cast<void*>(&Hooked_ClientUpdateInput),
            "Client::updateInput (ReflexInputSample)",
            true) ||
        !tx.AddMidVerified(
            g_beginFrameDispatchHook,
            kAddrBeginFrameDispatch,
            kSigBeginFrameDispatch,
            sizeof(kSigBeginFrameDispatch),
            &OnGameRendererDispatchFrame,
            "GameRenderer::beginFrame dispatch (ReflexFifoPush)") ||
        !tx.AddInlineVerified(
            g_gameRendererRenderHook,
            kAddrGameRendererRender,
            kAddrGameRendererRenderEnd,
            kSigGameRendererRender,
            sizeof(kSigGameRendererRender),
            reinterpret_cast<void*>(&Hooked_GameRendererRender),
            "GameRenderer::render (ReflexRenderPop)",
            true) ||
        !tx.AddVtablePatch(
            kVtableSlotDx11FenceWait,
            reinterpret_cast<void*>(&Hooked_Dx11FenceWait),
            &origFenceWait,
            "Dx11RenderDevice::vt[4] (ReflexRenderSubmitStart)") ||
        !tx.AddVtablePatch(
            kVtableSlotDx11PresentScreens,
            reinterpret_cast<void*>(&Hooked_Dx11PresentScreens),
            &origPresentScreens,
            "Dx11RenderDevice::vt[5] (ReflexRenderSubmitEnd)")) {
        tx.Rollback();
        g_origDx11FenceWait.store(nullptr, std::memory_order_release);
        g_origDx11PresentScreens.store(nullptr, std::memory_order_release);
        ru::log::Warn("NvidiaReflex: marker hook transaction failed; using Sleep+Simulation markers only.");
        return;
    }

    tx.Commit();
    if (origFenceWait) {
        g_origDx11FenceWait.store(reinterpret_cast<FnDx11FenceWait>(origFenceWait), std::memory_order_release);
    }
    if (origPresentScreens) {
        g_origDx11PresentScreens.store(
            reinterpret_cast<FnDx11PresentScreens>(origPresentScreens),
            std::memory_order_release);
    }
    g_fenceVtableHooked.store(true, std::memory_order_release);
    g_presentScreensVtableHooked.store(true, std::memory_order_release);
    ClearRenderFrameFifo();
    g_markerPipelineReady.store(true, std::memory_order_release);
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
    if (lockedSameDevice) {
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

    NvSetSleepModeParamsV1 probeParams = BuildSleepModeParams(ReflexMode::Off, 0u);
    const int32_t probeStatus          = CallSetSleepModeSeh(g_setSleepMode, candidateDev, &probeParams);
    if (probeStatus != kNvApiOk) {
        g_available.store(false, std::memory_order_release);
        ru::state::SetNvidiaReflexAvailable(false);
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

    const bool hasMarkerApi = (g_setLatencyMarker != nullptr);
    ReleaseSRWLockExclusive(&g_initLock);

    if (hasMarkerApi) {
        InstallReflexMarkerHooksOnce();
    }
    StartPclStatsOnce();

    g_available.store(true, std::memory_order_release);
    ru::state::SetNvidiaReflexAvailable(true);
    g_initAttempted.store(true, std::memory_order_release);

    if (prevDev) {
        DisableAndReleaseDevice(prevDev, true);
    }

    ru::log::Info(
        "NvidiaReflex: NVIDIA Reflex DX11 detected and initialized via nvapi64.dll (vendor=0x%04X, device=0x%04X, '%s', fullMarkers=%d, pclStats=%d).",
        vendorId,
        deviceId,
        adapterName,
        g_markerPipelineReady.load(std::memory_order_acquire) ? 1 : 0,
        g_pclProviderRegistered ? 1 : 0);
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
    if (g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
        return false;
    }
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_available.load(std::memory_order_acquire) ||
        g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
        return false;
    }

    ID3D11Device* dev = AcquireActiveDeviceRef();
    if (!dev) {
        return false;
    }

    const Config cfg               = Config::Get();
    const ReflexMode wantMode      = cfg.nvidiaReflex;
    const uint32_t wantMinIntervalUs = ResolveReflexMinIntervalUs(cfg);

    if (!g_appliedStateValid ||
        g_appliedMode != wantMode ||
        g_appliedMinIntervalUs != wantMinIntervalUs) {
        ru::hooks::ScopedActiveCall<uint32_t> driverGuard(g_activeDriverCalls);
        if (g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
            SafeReleaseDeviceSeh(dev);
            return false;
        }
        NvSetSleepModeParamsV1 params = BuildSleepModeParams(wantMode, wantMinIntervalUs);
        const int32_t status          = CallSetSleepModeSeh(g_setSleepMode, dev, &params);
        if (status == kNvApiOk) {
            g_appliedStateValid    = true;
            g_appliedMode          = wantMode;
            g_appliedMinIntervalUs = wantMinIntervalUs;
            if (wantMode == ReflexMode::Off) {
                g_consecutiveSleepErrors.store(0u, std::memory_order_relaxed);
            }
            if (wantMode != ReflexMode::Off) {
                const unsigned int targetFps = ResolveDriverTargetFps(cfg);
                if (wantMinIntervalUs == 0u || targetFps == 0u) {
                    ru::log::Info(
                        "NvidiaReflex: mode=%s (FPS limit=Unlimited; Frostbite FPS cap bypassed, markerOpt=%u).",
                        DescribeReflexMode(wantMode),
                        static_cast<unsigned int>(params.bUseMarkersToOptimize));
                } else {
                    ru::log::Info(
                        "NvidiaReflex: mode=%s (FPS limit=%u, interval=%u us; using Reflex frame limiter, markerOpt=%u).",
                        DescribeReflexMode(wantMode),
                        targetFps,
                        wantMinIntervalUs,
                        static_cast<unsigned int>(params.bUseMarkersToOptimize));
                }
            } else {
                ru::log::Info("NvidiaReflex: mode=Off (restored Frostbite frame limiter; PCLStats latency reporting stays active).");
            }
        } else {
            ru::log::Warn(
                "NvidiaReflex: NvAPI_D3D_SetSleepMode failed (status=%d); disabling NVIDIA Reflex.",
                status);
            g_available.store(false, std::memory_order_release);
            ru::state::SetNvidiaReflexAvailable(false);
            g_mainFrameId.store(0u, std::memory_order_release);
            ClearRenderFrameFifo();
            ID3D11Device* storedDev = DetachActiveDevice();
            DisableAndReleaseDevice(dev, false);
            if (storedDev) {
                SafeReleaseDeviceSeh(storedDev);
            }
            ru::frostbite::RequestImmediateSettingsSync();
            return false;
        }
    }

    if (wantMode != ReflexMode::Off) {
        int32_t sleepStatus = kNvApiOk;
        {
            ru::hooks::ScopedActiveCall<uint32_t> driverGuard(g_activeDriverCalls);
            if (g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
                SafeReleaseDeviceSeh(dev);
                return false;
            }
            sleepStatus = CallD3dSleepSeh(g_d3dSleep, dev);
        }
        if (sleepStatus == kNvApiOk) {
            g_consecutiveSleepErrors.store(0u, std::memory_order_relaxed);
        } else {
            const ULONGLONG lastEnd = g_lastTransitionEndTick.load(std::memory_order_acquire);
            const bool inTransitionGrace =
                (g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) ||
                (lastEnd != 0ULL && (GetTickCount64() - lastEnd) < kPostTransitionSleepGraceMs);
            if (inTransitionGrace) {
                ru::log::Debug(
                    "NvidiaReflex: skipping transient NvAPI_D3D_Sleep error (status=%d) during display transition.",
                    sleepStatus);
                SafeReleaseDeviceSeh(dev);
                return false;
            }
            const uint32_t errCount =
                g_consecutiveSleepErrors.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            if (errCount < kMaxConsecutiveSleepErrors) {
                ru::log::Warn(
                    "NvidiaReflex: NvAPI_D3D_Sleep transient failure %u/%u (status=%d); skipping sleep this frame.",
                    errCount,
                    kMaxConsecutiveSleepErrors,
                    sleepStatus);
                SafeReleaseDeviceSeh(dev);
                return false;
            }
            ru::log::Warn(
                "NvidiaReflex: NvAPI_D3D_Sleep failed %u consecutive times (status=%d); disabling NVIDIA Reflex.",
                errCount,
                sleepStatus);
            g_available.store(false, std::memory_order_release);
            ru::state::SetNvidiaReflexAvailable(false);
            g_mainFrameId.store(0u, std::memory_order_release);
            ClearRenderFrameFifo();
            ID3D11Device* storedDev = DetachActiveDevice();
            DisableAndReleaseDevice(dev, true);
            if (storedDev) {
                SafeReleaseDeviceSeh(storedDev);
            }
            ru::frostbite::RequestImmediateSettingsSync();
            return false;
        }
    }

    // Always advance frameID and emit Reflex/PCLStats markers while Reflex is initialized
    // (including ReflexMode::Off) so NVIDIA App Overlay / FrameView report live PC Latency
    // across Off, On, and On + Boost for direct A/B comparison.
    const uint64_t frameId = ++g_nextFrameId;
    g_mainFrameId.store(frameId, std::memory_order_release);
    g_inputSampledFrameId.store(0u, std::memory_order_release);

    bool emittedSimStart = false;
    if (g_setLatencyMarker || g_pclStatsEnabled.load(std::memory_order_acquire)) {
        g_activeSimMarker.device  = dev; // Keeps ref until EndNvidiaReflexSimulation() on Thread 1.
        g_activeSimMarker.frameId = frameId;
        EmitLatencyMarker(dev, frameId, kMarkerSimStart);
        emittedSimStart = true;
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

bool NotifyNvidiaReflexPresentStart() noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_available.load(std::memory_order_acquire) ||
        !g_markerPipelineReady.load(std::memory_order_acquire) ||
        !g_insidePresentScreens.load(std::memory_order_acquire) ||
        GetCurrentThreadId() != g_renderThreadId.load(std::memory_order_acquire)) {
        return false;
    }

    const uint64_t frameId = g_renderActiveFrameId.load(std::memory_order_acquire);
    if (frameId == 0u ||
        g_presentMarkedThisFrame.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }

    ID3D11Device* dev = AcquireActiveDeviceRef();
    if (!dev) {
        return false;
    }

    g_activePresentMarker.device  = dev;
    g_activePresentMarker.frameId = frameId;
    EmitLatencyMarker(dev, frameId, kMarkerPresentStart);
    return true;
}

void NotifyNvidiaReflexPresentEnd() noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    ID3D11Device* dev      = g_activePresentMarker.device;
    const uint64_t frameId = g_activePresentMarker.frameId;
    g_activePresentMarker.device  = nullptr;
    g_activePresentMarker.frameId = 0u;
    if (!dev) {
        return;
    }

    if (g_available.load(std::memory_order_acquire)) {
        EmitLatencyMarker(dev, frameId, kMarkerPresentEnd);
    }
    SafeReleaseDeviceSeh(dev);
}

bool HandleNvidiaReflexWindowMessage(unsigned int msg) noexcept {
    const UINT pingMsg = g_pclPingMessage.load(std::memory_order_acquire);
    if (pingMsg == 0u || msg != pingMsg) {
        return false;
    }
    if (g_swapChainTransitionDepth.load(std::memory_order_acquire) != 0u) {
        return true;
    }
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_available.load(std::memory_order_acquire) &&
        g_swapChainTransitionDepth.load(std::memory_order_acquire) == 0u) {
        const uint64_t frameId = g_mainFrameId.load(std::memory_order_acquire);
        if (frameId != 0u) {
            EmitMarkerWithActiveDevice(frameId, kMarkerPcLatencyPing);
        }
    }
    return true;
}

void BeginNvidiaReflexSwapChainTransition() noexcept {
    g_swapChainTransitionDepth.fetch_add(1u, std::memory_order_acq_rel);
    // Drain only in-flight NVAPI driver calls (never g_activeCalls, which Hooked_Dx11PresentScreens holds).
    (void)ru::hooks::DrainActiveCalls(g_activeDriverCalls, kTransitionDrainMs);
}

void EndNvidiaReflexSwapChainTransition() noexcept {
    g_lastTransitionEndTick.store(GetTickCount64(), std::memory_order_release);
    uint32_t cur = g_swapChainTransitionDepth.load(std::memory_order_relaxed);
    while (cur > 0u && !g_swapChainTransitionDepth.compare_exchange_weak(
                           cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

} // namespace ru::display
