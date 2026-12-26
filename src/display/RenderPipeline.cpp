// SPDX-License-Identifier: MIT
#include "display/RenderPipeline.h"

#include "core/Callbacks.h"
#include "core/Logger.h"
#include "display/MotionBlur.h"
#include "display/MotionVectors.h"
#include "display/TemporalAa.h"

#include <atomic>

namespace ru::display {
namespace {

std::atomic<bool> g_installed{false};

void OnPreTransparentBeforeRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* /*drawViewOutput*/) noexcept {
    CaptureMotionBlurForView(worldRenderer, view, renderCtx);
}

void OnPreTransparentAfterRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept {
    OnPreMainTransparent(worldRenderer, view, renderCtx, drawViewOutput);
}

} // namespace

void InstallRenderPipeline() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnPreTransparentBeforeRadial(&OnPreTransparentBeforeRadial);
    ru::events::RegisterOnPreTransparentAfterRadial(&OnPreTransparentAfterRadial);
    log::Info("RenderPipeline: registered Stage 21 pre-transparent pass coordinators.");
}

void NotifyPipelineDofPassthrough(uint32_t viewIndex, bool passthrough) noexcept {
    NotifyDofPassthrough(viewIndex, passthrough);
}

void ExecuteDeferredPostAa(
    ID3D11DeviceContext*      d3dCtx,
    ID3D11Texture2D*          targetTex,
    ID3D11ShaderResourceView* targetSrvOrNull,
    ID3D11RenderTargetView*   targetRtvOrNull,
    bool                      allowDirectResampleHandoff) noexcept {
    ExecuteDeferredPostAaOnLdr(
        d3dCtx,
        targetTex,
        targetSrvOrNull,
        targetRtvOrNull,
        allowDirectResampleHandoff);
}

ID3D11ShaderResourceView* ConsumeDeferredPostAaResampleSrv(
    uint32_t expectedW,
    uint32_t expectedH) noexcept {
    return ConsumePostAaResampleSrcSrv(expectedW, expectedH);
}

} // namespace ru::display
