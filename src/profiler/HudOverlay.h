// SPDX-License-Identifier: MIT
#pragma once

namespace ru::profiler {

void SetHudBufferBanner(const char* text) noexcept;
void ShowHudToast(const char* text, double durationSec = 2.5) noexcept;
void RenderHudOverlay(void* swapChain) noexcept;
void ShutdownHudOverlay() noexcept;

} // namespace ru::profiler
