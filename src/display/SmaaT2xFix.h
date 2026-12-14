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

// Installs the SMAA & SMAA T2x performance and temporal reprojection fixes:
// - Hooks PostProcessSystem::drawSmaaEdgeDetection (0x1405CB380) to use luma packed in srcColor.a
//   via GatherAlpha with lazy depth predication (skipping the depth read on ~95%+ of pixels while
//   preserving exact depth-predicated SMAA edge detection for both SMAA 1x and SMAA T2x).
// - Captures un-jittered current/previous RenderView matrices, camera-cut flag, and 1x depth texture
//   in WorldRenderer::drawView right before PostProcessSystem::drawSmaa (0x1406E246A).
// - Hooks PostProcessSystem::drawSmaaTemporalReprojection (0x1405CB610) to replace Frostbite's
//   broken shipped ps_5_0 reprojection shader with specialized branchless moving, static-camera
//   zero-depth, and camera-cut ps_5_0 resolve shaders (pre-baked UV reprojection, 7-pixel GatherRed
//   depth dilation, 5-cross neighborhood clamping, fractional-offset unsharp, and dual-gate taper).
void InstallSmaaT2xFix();

// Returns the last completed custom SMAA T2x temporal reprojection status for the requested view.
SmaaT2xViewStatus GetSmaaT2xLastViewStatus(uint32_t viewIndex = 0) noexcept;

// Releases cached D3D11 shader/buffer resources (called only on clean DLL unload, never on process exit).
void ShutdownSmaaT2xFix();

} // namespace ru::display
