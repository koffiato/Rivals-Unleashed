// SPDX-License-Identifier: MIT
#pragma once

namespace ru::profiler {

enum class BufferViewMode : int {
    Off                  = 0,
    MvHsvDirMag          = 1, // HSV hue=direction, value=magnitude
    MvDynamicVsCam       = 2, // Dynamic-only vs camera MVs (enables DynamicTagTex)
    ReactiveMask         = 3, // R8_UNORM heat + threshold overlay
    AmbientOcclusion     = 4, // Screen-space VBAO denoised AO (R8_UNORM)
    LinearDepth          = 5, // R32F normalized/log linear depth (view+0x518)
    Gb0NormalsSmoothness = 6, // GB0 normals/smoothness (view+0x150)
    Gb1Albedo            = 7, // GB1 albedo (view+0x158)
    Gb2MatIdAo           = 8, // GB2 material ID / baked AO (view+0x160)
    Gb3GiEmissive        = 9, // GB3 GI / emissive (view+0x168)
    Count                = 10,
};

void StepBufferViewMode(int delta) noexcept; // +1 on F7, -1 on Shift+F7
BufferViewMode GetBufferViewMode() noexcept;
const char* GetBufferViewModeName(BufferViewMode mode) noexcept;
void RenderBufferViewer(void* swapChain) noexcept; // Called in OnPresentSwapChain BEFORE RenderHudOverlay
void ShutdownBufferViewer() noexcept;

} // namespace ru::profiler
