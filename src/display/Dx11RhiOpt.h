// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs low-level DX11 RHI optimizations (GPU fence spin-loop DONOTFLUSH, etc.).
void InstallDx11RhiOpt() noexcept;

// Cleanly disables hooks, restores patched bytes, and drains active calls.
void ShutdownDx11RhiOpt() noexcept;

} // namespace ru::display
