// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::display {

// Installs low-level DX11 RHI optimizations (GPU fence spin-loop DONOTFLUSH, etc.).
void InstallDx11RhiOpt() noexcept;

// Returns the live count of queued and in-flight DxAsyncResourceManager create requests.
uint32_t GetDxAsyncInFlightCount() noexcept;

} // namespace ru::display
