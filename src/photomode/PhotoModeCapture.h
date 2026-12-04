// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::photomode {

struct CaptureRequest {
    // Desired temporary internal resolution scale for shutter capture (e.g. 1.5f or 2.0f).
    // Values <= 0.0f capture at the current internal render resolution without reallocating targets.
    float targetScale = 0.0f;

    // Optional exact center-crop aspect ratio (width / height, e.g. 2.39f for 2.39:1 or 0.8f for 4:5).
    // Values <= 0.0f disable cropping and preserve the full internal render resolution.
    float cropAspect = 0.0f;

    // Optional completion callback invoked on the background PNG encoder thread once encoding finishes
    // (or immediately on failure). May be nullptr.
    void (*onComplete)(bool ok, const wchar_t* path, uint32_t w, uint32_t h) = nullptr;
};

// Installs the WorldRenderer::drawView pre-resample mid-hook (0x1406E2565) and starts the
// background Windows WIC lossless PNG worker thread.
void InstallPhotoModeCapture() noexcept;

// Tears down the drawView mid-hook, drains active hook calls, restores any temporary resolution
// scale override, flushes and joins the PNG worker thread cleanly (never calls FreeLibrary).
void ShutdownPhotoModeCapture() noexcept;

// Arms a single internal-resolution lossless PNG capture.
// Returns false if capture is not installed, already busy settling a capture, or the encode queue is full.
bool RequestCapture(const CaptureRequest& req) noexcept;

// Cancels any in-flight render-thread capture phase and restores temporary resolution scale override.
void CancelCapture() noexcept;

// Returns true while the render-thread capture state machine is settling/bumping/reading back a frame
// so Photo Mode can freeze camera input until the frame has been acquired.
bool IsCaptureBusy() noexcept;

} // namespace ru::photomode
