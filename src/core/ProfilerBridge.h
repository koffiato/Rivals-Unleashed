// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru {

inline constexpr uint32_t kProfilerBridgeAbiVersion = 2u;

struct RuProfilerWndProcResult {
    bool     handled = false;
    intptr_t lresult = 0;
};

struct RuProfilerStageBTagTargets {
    void* tagRtv   = nullptr;
    void* psOpaque = nullptr;
    void* psShell  = nullptr;
    bool  active   = false;
};

struct RuProfilerJitterViewState {
    float    jitterPxX  = 0.0f;
    float    jitterPxY  = 0.0f;
    uint32_t width      = 0u;
    uint32_t height     = 0u;
    uint32_t phaseIndex = 0u;
    uint32_t period     = 1u;
    uint8_t  mode       = 0u;
};

struct RuProfilerMvResources {
    void*    mvSrv               = nullptr;
    void*    motionBlurMvSrv     = nullptr;
    void*    linearDepthSrv      = nullptr;
    void*    reactiveSrv         = nullptr;
    uint32_t width               = 0u;
    uint32_t height              = 0u;
    bool     historyReset        = false;
    bool     isStaticCamera      = false;
    bool     pausedMbActive      = false;
    bool     pausedMbCameraMoved = false;
    bool     valid               = false;
};

struct RuProfilerDebugBuffers {
    void*    linearDepthSrv = nullptr;
    void*    rawDepthSrv    = nullptr;
    void*    gbufferSrvs[4]{};
    uint32_t width          = 0u;
    uint32_t height         = 0u;
    bool     valid          = false;
};

struct RuProfilerGtaoDebug {
    void*    aoSrv  = nullptr;
    uint32_t width  = 0u;
    uint32_t height = 0u;
    bool     valid  = false;
};

struct RuProfilerMbTileSnapshot {
    void*    tileListSrv[9]{};
    void*    tileArgsBuf = nullptr;
    uint32_t width       = 0u;
    uint32_t height      = 0u;
    uint32_t tileW       = 0u;
    uint32_t tileH       = 0u;
    bool     valid       = false;
};

struct RuProfilerUpscalerDebugSrvs {
    void*    currHdrSrv     = nullptr;
    void*    upscaledHdrSrv = nullptr;
    void*    fsr1InputSrv   = nullptr;
    void*    fsr1OutputSrv  = nullptr;
    uint32_t renderWidth    = 0u;
    uint32_t renderHeight   = 0u;
};

struct RuProfilerUpscalerTelemetry {
    bool     valid                   = false;
    uint8_t  requestedAa             = 0u;
    uint8_t  effectiveAa             = 0u;
    uint8_t  preset                  = 1u;
    uint8_t  temporalKind            = 0u;
    bool     fsr3Supported           = false;
    bool     fsr4Supported           = false;
    bool     fsr1ConditionalActive   = false;
    uint32_t renderWidth             = 0u;
    uint32_t renderHeight            = 0u;
    uint32_t displayWidth            = 0u;
    uint32_t displayHeight           = 0u;
    float    effectiveScaleFactor    = 1.0f;
    float    mipBiasApplied          = 0.0f;
    bool     builtInSharpeningActive = false;
    float    userSharpness           = 0.0f;
    char     fsr3DisplayName[24]{};
    char     fsr4DisplayName[24]{};
};

using RuProfilerVoidCallback             = void (*)();
using RuProfilerPresentSwapChainCallback = void (*)(void* swapChain, bool beforePresent);
using RuProfilerWndProcObserver          = RuProfilerWndProcResult (*)(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam);
using RuProfilerMidHookWrapCallback      = void* (*)(uintptr_t target, void* origDetour, const char* label);
using RuProfilerHookRecordCallback       = void (*)(uint8_t kind, uintptr_t target, const char* label);
using RuProfilerScopedRegionWrapCallback = void (*)(void (*fn)(void*), void* ctx);
using RuProfilerGpuPassHook              = void (*)(void* d3dCtx, uint32_t passKind, bool begin);
using RuProfilerStageBTagHook            = RuProfilerStageBTagTargets (*)(void* d3dDevice, uint32_t width, uint32_t height) noexcept;

struct RuProfilerHostApi {
    uint32_t abiVersion = kProfilerBridgeAbiVersion;
    uint32_t structSize = 0u;

    // Lifecycle & event registration
    void (*registerSubsystemPreInit)(RuProfilerVoidCallback fn) noexcept;
    void (*registerSubsystemPostInit)(RuProfilerVoidCallback fn) noexcept;
    void (*registerOnCleanExit)(RuProfilerVoidCallback fn) noexcept;
    void (*registerPresentSwapChainObserver)(RuProfilerPresentSwapChainCallback fn) noexcept;
    void (*registerWndProcObserver)(RuProfilerWndProcObserver fn) noexcept;
    void (*setMidHookWrapCallback)(RuProfilerMidHookWrapCallback fn) noexcept;
    void (*setHookRecordCallback)(RuProfilerHookRecordCallback fn) noexcept;
    void (*setAntiLagWaitWrapCallback)(RuProfilerScopedRegionWrapCallback fn) noexcept;

    // Runtime state queries
    bool (*isPhotoModeActive)() noexcept;
    bool (*isInGarageOrHideout)() noexcept;
    bool (*isSimulationPaused)() noexcept;
    bool (*isGameWindowForeground)() noexcept;

    // Logger forwarding
    void (*logMessage)(uint8_t level, const char* text) noexcept;
    void (*logFlush)() noexcept;

    // Display instrumentation & buffer viewer
    void (*setMvGpuPassHook)(RuProfilerGpuPassHook hook) noexcept;
    void (*setTemporalGpuPassHook)(RuProfilerGpuPassHook hook) noexcept;
    void (*setStageBTagDebugHook)(RuProfilerStageBTagHook hook) noexcept;
    void (*setDebugSrvsCaptureActive)(bool active) noexcept;
    void (*setTemporalDebugSrvsCaptureActive)(bool active) noexcept;
    void (*setFsrDebugViewActive)(bool active) noexcept;
    void (*setMvConsumerActive)(uint32_t consumerMask, bool active) noexcept;
    void (*setJitterModeOverride)(uint8_t mode) noexcept;
    void (*clearJitterModeOverride)() noexcept;
    void (*getJitterViewState)(uint32_t viewIndex, RuProfilerJitterViewState* out) noexcept;
    void (*getLastRenderedJitterPx)(float* outJx, float* outJy) noexcept;
    void (*getMotionVectorViewResources)(uint32_t viewIndex, RuProfilerMvResources* out) noexcept;
    void (*getViewDebugSrvs)(uint32_t viewIndex, RuProfilerDebugBuffers* out) noexcept;
    void (*getGtaoDebugSrv)(RuProfilerGtaoDebug* out) noexcept;
    void (*getMotionBlurTileSnapshot)(uint32_t viewIndex, RuProfilerMbTileSnapshot* out) noexcept;
    bool (*getUpscaledDisplayLdrInfo)(uint32_t viewIndex, void** outSrv, void** outTex, uint32_t* outWidth, uint32_t* outHeight) noexcept;
    bool (*getUpscalerDebugSrvs)(RuProfilerUpscalerDebugSrvs* out) noexcept;
    void (*releaseUpscalerDebugSrvs)(RuProfilerUpscalerDebugSrvs* srvs) noexcept;
    void (*getUpscalerTelemetry)(RuProfilerUpscalerTelemetry* out) noexcept;
    const char* (*getFsrDisplayName)(uint8_t aaMode) noexcept;
    void (*setEnvmapGpuPassHook)(RuProfilerGpuPassHook hook) noexcept;
};

using FnRuProfilerAttachHost = bool(__cdecl*)(const RuProfilerHostApi* api, const wchar_t* exeDir) noexcept;

void AttachProfilerIfLoaded(const wchar_t* exeDir) noexcept;

} // namespace ru

extern "C" __declspec(dllexport) const ru::RuProfilerHostApi* __cdecl RuGetProfilerHostApi(uint32_t expectedAbiVersion) noexcept;
