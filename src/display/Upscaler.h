// SPDX-License-Identifier: MIT
#pragma once

#include "core/Config.h"

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;

namespace ru::display {

struct DisplayUpscalerTelemetry {
    AntiAliasingMode requestedAa             = AntiAliasingMode::Smaa;
    AntiAliasingMode effectiveAa             = AntiAliasingMode::Smaa;
    bool             fsr3Supported           = false;
    bool             fsr4Supported           = false;
    bool             fsr1ConditionalActive   = false;
    UpscalerPreset   preset                  = UpscalerPreset::Quality;
    uint32_t         renderWidth             = 0u;
    uint32_t         renderHeight            = 0u;
    uint32_t         displayWidth            = 0u;
    uint32_t         displayHeight           = 0u;
    float            effectiveScaleFactor    = 1.0f;
    float            mipBiasApplied          = 0.0f;
    bool             builtInSharpeningActive = false;
    float            userSharpness           = 0.0f;
};

struct UpscalerDebugSrvs {
    ID3D11ShaderResourceView* currHdrSrv     = nullptr;
    ID3D11ShaderResourceView* upscaledHdrSrv = nullptr;
    ID3D11ShaderResourceView* fsr1InputSrv   = nullptr;
    ID3D11ShaderResourceView* fsr1OutputSrv  = nullptr;
    uint32_t                  renderWidth    = 0u;
    uint32_t                  renderHeight   = 0u;
};

void InitUpscaler() noexcept;
void ShutdownUpscaler() noexcept;

// SDK-free D3D11 Spatial FSR 1 (12-tap directional EASU + optional 5-tap RCAS) for Stage 29 when SMAA T2x < 100%.
bool DispatchFsr1Spatial(
    ID3D11DeviceContext* d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView* dstRtv,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH,
    float sharpness = 0.0f) noexcept;

DisplayUpscalerTelemetry GetDisplayUpscalerTelemetry() noexcept;
bool GetUpscalerDebugSrvs(UpscalerDebugSrvs& out) noexcept;
void ReleaseUpscalerDebugSrvs(UpscalerDebugSrvs& srvs) noexcept;

} // namespace ru::display
