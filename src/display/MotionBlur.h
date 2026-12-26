// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11Buffer;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;

namespace ru::display {

struct MotionBlurTileSnapshot {
    ID3D11ShaderResourceView* tileListSrv[9]{}; // AddRef'd; caller must Release() each non-null entry.
    ID3D11Buffer*             tileArgsBuf = nullptr; // AddRef'd; caller must Release().
    uint32_t                  width       = 0u;
    uint32_t                  height      = 0u;
    uint32_t                  tileW       = 0u;
    uint32_t                  tileH       = 0u;
    bool                      valid       = false;
};

struct PhotoModeMotionBlurParams {
    bool  active       = false;
    float blurScale    = 1.0f; // 0.0f = Off (bypass); 1.0f = 1/125s default.
    float maxBlurScale = 1.0f; // Scales maxBlurUv for slower shutter stops.
};

// Starts asynchronous HLSL precompilation and registers clean-exit resource cleanup.
void InstallMotionBlur();

// Publishes live Photo Mode shutter-speed scaling parameters.
void SetPhotoModeMotionBlurParams(const PhotoModeMotionBlurParams& params) noexcept;

// Clears any captured Stage 20 deferred motion blur state for the given view.
void ResetDeferredMotionBlur(uint32_t viewIndex = 0u) noexcept;

// Captures Stage 20 per-object and camera motion blur parameters for deferred post-AA execution.
void CaptureMotionBlurForView(
    void* worldRenderer,
    void* view,
    void* renderCtx) noexcept;

// Returns true if viewIndex has an active non-zero motion blur pass queued for this frame.
bool HasPendingDeferredMotionBlur(uint32_t viewIndex = 0u) noexcept;

// Executes deferred post-AA motion blur from srcColorSrv -> dstColorRtv (must not alias).
// Consumes the captured pending state for viewIndex.
bool ExecuteDeferredMotionBlur(
    ID3D11DeviceContext*      d3dCtx,
    uint32_t                  viewIndex,
    ID3D11ShaderResourceView* srcColorSrv,
    ID3D11RenderTargetView*   dstColorRtv,
    uint32_t                  colorWidth,
    uint32_t                  colorHeight,
    bool                      decodeSrgbInput,
    bool                      encodeSrgbOutput) noexcept;

// Returns AddRef'd handles to the current view's 9-bucket indirect tile lists and args buffer.
MotionBlurTileSnapshot GetMotionBlurTileSnapshot(uint32_t viewIndex = 0u) noexcept;

} // namespace ru::display
