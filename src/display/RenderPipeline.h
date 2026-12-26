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
//
// WorldRenderer::drawRootView (0x1406DF0C0..0x1406E2B9C) hook map in execution order:
//   0x1406DF0C0  display/TemporalAa.cpp         inline entry (FinalPost/AA root view hook)
//   0x1406E03EB  display/MotionVectors.cpp      mid (Stage 15.5 camera MV + depth/gbuffer capture)
//   0x1406E0A47  display/Gtao.cpp               mid (HBAO / GTAO intercept)
//   0x1406E18FC  frostbite/EnginePatches.cpp    mid (Stage 21 pre-transparent -> RenderPipeline)
//   0x1406E1A2A  display/MotionVectors.cpp      mid (Stage 22->23 transition)
//   0x1406E1B32  display/MotionVectors.cpp      mid (Stage 24 pre)
//   0x1406E1B76  display/MotionVectors.cpp      mid (Stage 24 post)
//   0x1406E1F68  display/AutoExposureFix.cpp    mid (pre-FinalPost auto-exposure)
//   0x1406E20EE  display/TemporalAa.cpp         mid (world overlay)
//   0x1406E246A  display/SmaaT2xFix.cpp         mid (SMAA T2x check/intercept)
//   0x1406E24BD  frostbite/EnginePatches.cpp    mid (SMAA velocity null guard)
//   0x1406E254F  display/ResampleFix.cpp        mid (Stage 28.5 SMAA)
//   0x1406E255F  display/ResampleFix.cpp        mid (Stage 28.5 non-SMAA)
//   0x1406E2565  photomode/PhotoModeCapture.cpp mid (pre-resample shutter capture)
//   0x1406E258E  display/ResampleFix.cpp        mid (Stage 29 resample entry)
//   (also inspected read-only by profiler/GpuProfiler.cpp)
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
