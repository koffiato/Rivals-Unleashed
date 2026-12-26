// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <type_traits>

namespace ru::photomode {

// Trivially-copyable camera EXIF metadata carried by value to the background PNG encoder thread
// for W3C PNG eXIf / EXIF 2.32 / TIFF 6.0 embedding (strictly zero pointers / allocations).
struct CaptureExifMetadata {
    bool  fromPhotoMode       = false;
    float focalLengthMm       = 35.0f; // Photo Mode: active 35mm prime; Quick Snapshot: live FoV eq or 0 = omit focal tags
    float    fStop               = 5.6f;  // Photo Mode: active aperture 1.4..22.0; Quick Snapshot: 0.0f = omit FNumber
    uint32_t shutterDenominator  = 0u;    // Photo Mode: denominator for 1/N sec (0 = omit ExposureTime)
    int      exposureEvThirds    = 0;     // exact integer thirds of a stop (-9..+9) -> SRATIONAL k/3
    float focusDistanceMeters = 0.0f;  // active AF or MF distance in meters (<= 0 = omit SubjectDistance)
};
static_assert(std::is_trivially_copyable_v<CaptureExifMetadata>,
              "CaptureExifMetadata must be trivially copyable for cross-thread queue handoff");
static_assert(std::is_trivially_destructible_v<CaptureExifMetadata>,
              "CaptureExifMetadata must be trivially destructible");

struct CaptureRequest {
    // Desired temporary internal resolution scale for shutter capture (e.g. 1.5f or 2.0f).
    // Values <= 0.0f capture at the current internal render resolution without reallocating targets.
    float targetScale = 0.0f;

    // Optional exact center-crop aspect ratio (width / height, e.g. 2.39f for 2.39:1 or 0.8f for 4:5).
    // Values <= 0.0f disable cropping and preserve the full internal render resolution.
    float cropAspect = 0.0f;

    // EXIF 2.32 / PNG eXIf metadata snapshot captured at shutter trigger time.
    CaptureExifMetadata exif{};

    // Optional completion callback invoked on the background PNG encoder thread once encoding finishes
    // (or immediately on failure). May be nullptr.
    void (*onComplete)(bool ok, const wchar_t* path, uint32_t w, uint32_t h) = nullptr;
};

// Installs the WorldRenderer::drawView pre-resample mid-hook (0x1406E2565) and starts the
// background Windows WIC lossless PNG worker thread.
void InstallPhotoModeCapture() noexcept;

// Tears down the drawView mid-hook, drains active hook calls, restores any temporary resolution
// scale override, flushes and joins the PNG worker thread cleanly (never calls FreeLibrary).

// Arms a single internal-resolution lossless PNG capture.
// Returns false if capture is not installed, already busy settling a capture, or the encode queue is full.
bool RequestCapture(const CaptureRequest& req) noexcept;

// Cancels any in-flight render-thread capture phase and restores temporary resolution scale override.
void CancelCapture() noexcept;

// Returns true while the render-thread capture state machine is settling/bumping/reading back a frame
// so Photo Mode can freeze camera input until the frame has been acquired.
bool IsCaptureBusy() noexcept;

} // namespace ru::photomode
