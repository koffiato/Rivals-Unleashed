// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace ru::photomode {

// Total number of native LUT filter slots exposed in Photo Mode:
//   0      = "None (Scene Default)"
//   1..20  = All 20 shipped Redview County 32x32x32 RGBA8 3D LUTs
inline constexpr int kShippedLutCount = 20;
inline constexpr int kTotalLutSlotCount = kShippedLutCount + 1;

// Native Frostbite 3 3D LUT cube dimensions (ColorGradingUpdater::colorCubeBlend 0x1406EBBE0).
inline constexpr uint32_t kLutDimension  = 32u;
inline constexpr uint32_t kLutRowPitch   = kLutDimension * 4u;                  // 128 bytes
inline constexpr uint32_t kLutSlicePitch = kLutDimension * kLutRowPitch;        // 4096 bytes
inline constexpr uint32_t kLutByteSize   = kLutDimension * kLutSlicePitch;      // 131072 bytes (128 KB)

// Lazily loads all 20 shipped Redview County 3D LUTs (read-only) from the game's
// Data\Win32\Levels\HP2\HP2.toc + HP2.sb + Data\cas.cat (with Update\Patch override).
// Safe to call multiple times from any thread; subsequent calls return immediately.
// Returns the number of shipped LUTs loaded (expected: 20).
int EnsureShippedLutsLoaded() noexcept;

// Returns whether the lazy one-time load has already been attempted.
bool AreShippedLutsLoaded() noexcept;

// Returns the number of shipped LUTs currently resident in memory (0..20).
int GetLoadedShippedLutCount() noexcept;

// Returns the human-readable display name for slot 0..20.
// Slot 0 returns "None (Scene Default)". Out-of-range indices clamp to slot 0.
const char* GetLutDisplayName(int lutIndex) noexcept;

// Returns the original Frostbite asset path for slot 1..20 (e.g.
// "levels/hp2/lighting/ves_costal/lut_costal_midday"), or "" for slot 0 / out of range.
const char* GetLutAssetPath(int lutIndex) noexcept;

// Returns a stable, non-null sentinel ITexture* key for a loaded shipped LUT slot (1..20),
// or nullptr if lutIndex is 0 / out of range / failed to load.
void* GetShippedLutSentinelTexture(int lutIndex) noexcept;

// Fast O(1) lock-free check used inside Dx11RenderDevice::lockTexture / unlockTexture hooks.
// If textureKey is one of our 20 sentinel ITexture* keys and its cube is loaded, returns
// the immutable 131,072-byte 32x32x32 RGBA8 pixel buffer; otherwise returns nullptr.
const uint8_t* LookupShippedLutPixels(const void* textureKey) noexcept;

// Returns true if textureKey is one of our 20 sentinel ITexture* keys (even if unloaded).
bool IsShippedLutSentinelTexture(const void* textureKey) noexcept;

// Releases cached LUT pixel buffers on clean shutdown (optional; safe to skip on process exit).
void ShutdownShippedLuts() noexcept;

} // namespace ru::photomode
