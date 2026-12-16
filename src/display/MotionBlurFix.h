// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs the scene motion blur fixes across WorldRenderer::draw (0x1406D60A0) and
// WorldRenderer::drawView (0x1406E0F5C):
// - Pre-buildDrawPasses static-frame gate (0x1406D60A0): clears view+0x3279F (motionBlurEnabled)
//   before WorldRenderer::buildDrawPasses (0x1406ED890) when camera transform and un-jittered
//   projection match prevRenderView with no radial or wheel blur, keeping buildDrawPasses's baked
//   worldMainTransparent (+0x50) and worldFgTransparent (+0xF0) render targets aligned on HDR 0.
// - High-FPS 30 Hz shutter compensation (0x1406E0F5C): Frostbite computes shutter-time compensation
//   (MotionBlurFixedShutterTime / realDeltaTime) only in the gather pass (0x1406E16B7 -> cb0[6].x),
//   where 0/16 non-debug Dx11/MotionBlur pixel shaders read cb0[6].x. CalcVelocityFromZBufferFastStable_ps
//   does scale 1-frame NDC displacement by cb0[6].x before R8G8_UNORM normalization, so mid-hooking
//   0x1406E0F5C scales cb0[6].x by (targetShutter / realDeltaTime) to restore 1:1 30 FPS blur length.
void InstallMotionBlurFix();

// Unhooks cleanly on DLL unload (never invoked during process exit).
void ShutdownMotionBlurFix();

} // namespace ru::display
