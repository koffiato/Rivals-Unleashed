// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace ru::display {

// Shared handoff structs between TemporalAa, Upscaler, and FsrDx12Bridge so the
// RHI layer stays decoupled from render-pass modules.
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
    ID3D11ShaderResourceView* stage24PreTmSrv        = nullptr;
    ID3D11ShaderResourceView* stage24ExpectedHdrSrv  = nullptr;
    bool                      stage24HalfRes         = false;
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

} // namespace ru::display
