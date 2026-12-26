// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace ru::display {

// Explicit coordinator for cross-pass WorldRenderer handoffs:
//   Stage 21 (before radial blur) -> CaptureMotionBlurForView
//   Stage 21 (after radial blur)  -> OnPreMainTransparent
//   Stage 23 (DoF passthrough)    -> NotifyDofPassthrough
//   Stage 29 (post-AA / resample) -> ExecuteDeferredPostAaOnLdr / ConsumePostAaResampleSrcSrv
void InstallRenderPipeline() noexcept;

void NotifyPipelineDofPassthrough(uint32_t viewIndex, bool passthrough) noexcept;

void ExecuteDeferredPostAa(
    ID3D11DeviceContext*      d3dCtx,
    ID3D11Texture2D*          targetTex,
    ID3D11ShaderResourceView* targetSrvOrNull,
    ID3D11RenderTargetView*   targetRtvOrNull,
    bool                      allowDirectResampleHandoff = false) noexcept;

ID3D11ShaderResourceView* ConsumeDeferredPostAaResampleSrv(
    uint32_t expectedW,
    uint32_t expectedH) noexcept;

} // namespace ru::display
