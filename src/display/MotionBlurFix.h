// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs the high-FPS scene motion blur fix in WorldRenderer::drawView (0x1406E0F5C):
// - Frostbite computes shutter-time compensation (MotionBlurFixedShutterTime / realDeltaTime)
//   only in the gather pass (0x1406E16B7 -> PostProcessSystem::drawMotionBlur -> cb0[6].x),
//   where 0/16 non-debug Dx11/MotionBlur pixel shaders read cb0[6].x.
// - CalcVelocityFromZBufferFastStable_ps (87c3fec48a56d22d) does scale 1-frame NDC displacement
//   by cb0[6].x before R8G8_UNORM normalization, but WorldRenderer::drawView (0x1406E0F4F) passes
//   raw MotionBlurScale * vem.MotionBlurScale without any delta-time compensation, shrinking
//   scene motion blur as 30 / FPS and losing 8-bit velocity precision.
// - Mid-hooking 0x1406E0F5C scales cb0[6].x by (targetShutter / realDeltaTime) before velocity
//   buffer quantization, restoring exact 1:1 vanilla 30 FPS blur length at any framerate.
void InstallMotionBlurFix();

// Optional shutter exposure override in seconds (e.g. 1/60s, 1/120s, 1/250s for Photo Mode).
// Values <= 0.0f clear the override and revert to the default 1/30s vanilla shutter equivalence.
void SetMotionBlurShutterOverride(float shutterSeconds) noexcept;
void ClearMotionBlurShutterOverride() noexcept;

// Unhooks cleanly on DLL unload (never invoked during process exit).
void ShutdownMotionBlurFix();

} // namespace ru::display
