// SPDX-License-Identifier: MIT
#pragma once

namespace ru::profiler {

enum class BufferViewMode : int {
    Off                  = 0,
    MvHsvDirMag          = 1, // HSV hue=direction, value=magnitude
    MvDynamicVsCam       = 2, // Dynamic-only vs camera MVs (enables DynamicTagTex)
    ReactiveMask         = 3, // R8_UNORM heat + threshold overlay
    MotionBlurTiles      = 4, // Per-tile motion blur tier overlay (T0/T1/T2 + 4/6/8p)
    AmbientOcclusion     = 5, // Screen-space GTAO denoised AO (R8_UNORM)
    LinearDepth          = 6, // R32F normalized/log linear depth (view+0x518)
    Gb0NormalsSmoothness = 7, // GB0 normals/smoothness (view+0x150)
    Gb1Albedo            = 8, // GB1 albedo (view+0x158)
    Gb2MatIdAo           = 9, // GB2 material ID / baked AO (view+0x160)
    Gb3GiEmissive        = 10, // GB3 GI / emissive (view+0x168)
    UpscaledOutput       = 11, // Display-res upscaled output (FSR 1 / FSR 3 / FSR 4)
    UpscalerDiff         = 12, // Upscaled output vs input difference heat map
    FsrDebugView         = 13, // Native FSR 3.x / FSR 4.x internal debug visualization
    Count                = 14,
};

void StepBufferViewMode(int delta) noexcept; // +1 on F7, -1 on Shift+F7
BufferViewMode GetBufferViewMode() noexcept;
const char* GetBufferViewModeName(BufferViewMode mode) noexcept;
void RenderBufferViewer(void* swapChain) noexcept; // Called in OnPresentSwapChain BEFORE RenderHudOverlay
void ShutdownBufferViewer() noexcept;

} // namespace ru::profiler
