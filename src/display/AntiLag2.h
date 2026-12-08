// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs the Client::update pre-input hook used to pace frames via AMD Anti-Lag 2 DX11.
void InstallAntiLag2Hooks();

// Probes amdxx64.dll for AMD Radeon Anti-Lag 2 DX11 support (safe to call after D3D11 device/swapchain creation).
// Returns true if Anti-Lag 2 DX11 is available and initialized on this system.
bool TryInitAntiLag2() noexcept;

// Returns true once AMD Radeon Anti-Lag 2 DX11 has been detected and initialized.
bool IsAntiLag2Available() noexcept;

// Returns true when Anti-Lag 2 is both detected and enabled in Config, meaning Anti-Lag 2
// owns frame-rate pacing instead of Frostbite's GameTimeSettings.MaxVariableFps.
bool IsAntiLag2LimiterActive() noexcept;

// Disables the Client::update hook, drains active calls, and releases the Anti-Lag 2 driver interface.
void ShutdownAntiLag2(bool inDllMain = false) noexcept;

} // namespace ru::display
