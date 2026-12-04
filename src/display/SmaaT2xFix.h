// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::display {

struct SmaaT2xViewStatus {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameCount = 0;
    bool wasCameraCut = true;
    bool active = false;
};

// Installs the SMAA T2x temporal reprojection fix:
// - Captures un-jittered current/previous RenderView matrices, camera-cut flag, and 1x depth texture
//   in WorldRenderer::drawView right before PostProcessSystem::drawSmaa (0x1406E246A).
// - Hooks PostProcessSystem::drawSmaaTemporalReprojection (0x1405CB610) to replace Frostbite's
//   broken shipped ps_5_0 reprojection shader (which fails to unpack RG8 FastStable [0,1] velocity
//   and lacks Motion-Blur-Off support, neighborhood clamping, and camera-cut rejection) with a
//   self-contained depth-based FP32 reprojection + YCoCg 3x3 neighborhood-clamped ps_5_0 shader.
void InstallSmaaT2xFix();

// Returns the last completed custom SMAA T2x temporal reprojection status for the requested view.
SmaaT2xViewStatus GetSmaaT2xLastViewStatus(uint32_t viewIndex = 0) noexcept;

// Releases cached D3D11 shader/buffer resources (called only on clean DLL unload, never on process exit).
void ShutdownSmaaT2xFix();

} // namespace ru::display
