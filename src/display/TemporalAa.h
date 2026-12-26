// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace ru::display {

enum class TemporalAaKind : uint8_t {
    Off     = 0,
    SmaaT2x = 1,
    Fsr     = 2, // DX12 FidelityFX FSR 3.x / FSR 4.x active.
};

// Active temporal state queries for downstream denoising passes, profiler, and Photo Mode.
TemporalAaKind GetActiveTemporalAaKind() noexcept;
bool IsTemporalAccumulationActive() noexcept; // True for SmaaT2x and Fsr (2-frame safe).
bool IsMultiFrameTaaActive() noexcept;        // True only for Fsr (multi-frame IIR safe).
uint32_t GetTemporalFrameIndex() noexcept;    // Monotonic render counter for view 0.
uint32_t GetTemporalPeriod() noexcept;        // Active Halton / temporal cycle length.
bool IsTemporalAaConverged(uint32_t minSettledFrames) noexcept;
bool IsPausedTemporalFrozen() noexcept;
void SetPausedTemporalFrozen(bool frozen) noexcept;

// Returns the frame-paired jitter consumed on the render thread.
void GetLastRenderedJitterPx(float& outJx, float& outJy) noexcept;

// Profiler debug SRV capture controls (debug visualization remains strictly inside src/profiler/).
void SetTemporalDebugSrvsCaptureActive(bool active) noexcept;
bool IsTemporalDebugSrvsCaptureActive() noexcept;

// Profiler GPU pass instrumentation hook.
constexpr uint32_t kPassKindFsr1Easu = 0u;
constexpr uint32_t kPassKindFsr3     = 1u;
constexpr uint32_t kPassKindFsr4     = 2u;

using TemporalGpuPassHookFn = void(*)(void* d3dCtx, uint32_t passKind, bool begin);
void SetTemporalGpuPassHook(TemporalGpuPassHookFn fn) noexcept;
void NotifyTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;

// Subsystem lifecycle and display texture copy helper (used by ResampleFix).
void InitTemporalAa() noexcept;
void ShutdownTemporalAa() noexcept;

bool BlitDisplayTexture(
    ID3D11DeviceContext* d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView* dstRtv,
    uint32_t width,
    uint32_t height) noexcept;

// Executes any captured deferred DoF and Motion Blur on a post-AA LDR target.
// When targetSrvOrNull is null, targetTex is copied into an SRV-capable scratch texture.
// When targetRtvOrNull is null, output is rendered into a scratch texture and copied back to targetTex,
// unless allowDirectResampleHandoff is true (defers the result as a 1-shot SRV for Stage 29 resample).
void ExecuteDeferredPostAaOnLdr(
    ID3D11DeviceContext*      d3dCtx,
    ID3D11Texture2D*          targetTex,
    ID3D11ShaderResourceView* targetSrvOrNull,
    ID3D11RenderTargetView*   targetRtvOrNull,
    bool                      allowDirectResampleHandoff = false) noexcept;

// Consumes a 1-shot post-AA LDR SRV produced by ExecuteDeferredPostAaOnLdr for Stage 29 resample.
// Returns an AddRef'd SRV matching expectedW x expectedH, or nullptr if unavailable.
ID3D11ShaderResourceView* ConsumePostAaResampleSrcSrv(
    uint32_t expectedW,
    uint32_t expectedH) noexcept;

// Display-resolution FinalPost status and LDR target queries (consumed by ResampleFix & PhotoModeCapture).
bool HasViewProducedDisplayResInFinalPost(uint32_t viewIndex = 0u) noexcept;
bool GetUpscaledDisplayLdrInfo(
    uint32_t viewIndex,
    ID3D11ShaderResourceView** outSrv,
    ID3D11Texture2D** outTex,
    uint32_t& outWidth,
    uint32_t& outHeight) noexcept;

// Single-owner hook delegation seam between TemporalAa (0x1406DF0C0 / 0x1405C38C0) and Upscaler.
struct UpscalerFinalPostInput {
    ID3D11Device*             d3dDev                 = nullptr;
    ID3D11DeviceContext*      d3dCtx                 = nullptr;
    uint32_t                  viewIndex              = 0u;
    uint32_t                  internalWidth          = 0u;
    uint32_t                  internalHeight         = 0u;
    uint32_t                  displayWidth           = 0u;
    uint32_t                  displayHeight          = 0u;
    ID3D11ShaderResourceView* srcHdrSrv              = nullptr;
    ID3D11ShaderResourceView* mvSrv                  = nullptr;
    ID3D11ShaderResourceView* linearDepthSrv         = nullptr;
    ID3D11ShaderResourceView* rawDepthSrv            = nullptr;
    ID3D11ShaderResourceView* reactiveSrv            = nullptr;
    float                     jitterPxX              = 0.0f;
    float                     jitterPxY              = 0.0f;
    float                     nearPlane              = 0.1f;
    float                     farPlane               = 1000.0f;
    bool                      historyReset           = false;
    bool                      captureDebug           = false;
    float                     cameraFovAngleVertical = 1.04719755f;
};

struct UpscalerFinalPostOutput {
    ID3D11ShaderResourceView* upscaledHdrSrv           = nullptr; // W_dsp x H_dsp R16G16B16A16_FLOAT (AddRef'd on success).
    bool                      builtInSharpeningApplied = false;
};

struct UpscalerDelegate {
    void (*onBeginRootView)(
        uint32_t viewIndex,
        uint32_t internalWidth,
        uint32_t internalHeight,
        uint32_t displayWidth,
        uint32_t displayHeight) noexcept = nullptr;

    bool (*tryRunTemporalUpscale)(
        const UpscalerFinalPostInput& input,
        UpscalerFinalPostOutput& output) noexcept = nullptr;

    void (*onShutdown)() noexcept = nullptr;
};

void RegisterUpscalerDelegate(const UpscalerDelegate* delegate) noexcept;

} // namespace ru::display
