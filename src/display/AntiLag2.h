// SPDX-License-Identifier: MIT
#pragma once

struct IUnknown;

namespace ru {
struct Config;
}

namespace ru::display {

// Installs the Client::update pre-input hook used to pace frames via AMD Anti-Lag 2 or NVIDIA Reflex DX11.
void InstallAntiLag2Hooks();

// Returns true once the Client::update pre-input latency hook has been armed.
bool IsLowLatencyHookArmed() noexcept;

// Queries PCI vendor/device IDs and sanitized adapter description from a D3D11/DXGI device under SEH.
bool QueryDxgiAdapterInfoSeh(
    IUnknown* pDevice,
    unsigned int& outVendorId,
    unsigned int& outDeviceId,
    char (&outDesc)[128]) noexcept;

// Resolves a driver-side target FPS limit from Config::maxFps (0 = unlimited, negative = active display Hz).
unsigned int ResolveDriverTargetFps(const Config& cfg) noexcept;

// Probes the active D3D11 device's DXGI adapter and amdxx64.dll for AMD Radeon Anti-Lag 2 DX11
// support (safe to call after D3D11 device/swapchain creation).
// Strictly rejects non-AMD DX11 adapters (e.g., hybrid AMD iGPU + NVIDIA RTX systems where amdxx64.dll
// may still be loaded in-process during DXGI enumeration).
// Returns true if Anti-Lag 2 DX11 is available and initialized for the active AMD adapter.
bool TryInitAntiLag2(IUnknown* pDevice = nullptr) noexcept;

// Returns true once AMD Radeon Anti-Lag 2 DX11 has been detected and initialized.
bool IsAntiLag2Available() noexcept;

// Returns true when Anti-Lag 2 is both detected and enabled in Config, meaning Anti-Lag 2
// owns frame-rate pacing instead of Frostbite's GameTimeSettings.MaxVariableFps.
bool IsAntiLag2LimiterActive() noexcept;

// Tracks DXGI presentation occlusion, window activation, and swapchain mode/buffer transitions,
// and serializes AMD Anti-Lag 2 eMode/maxFPS updates onto Dx11Render outside Present() so
// Client::update never mutates amdxx64.dll's lockless Delag globals concurrently with
// DelagDevice::BeginDelag / DelagPresent or ResizeBuffers / SetFullscreenState.
void SetAntiLag2PresentOccluded(bool occluded) noexcept;
void NotifyAntiLag2WindowActive(bool active) noexcept;
void SyncAntiLag2StateBeforePresent(IUnknown* pSwapChain) noexcept;
void SyncAntiLag2StateAfterPresent(IUnknown* pSwapChain) noexcept;
void BeginAntiLag2SwapChainTransition() noexcept;
void EndAntiLag2SwapChainTransition() noexcept;

// Disables the Client::update hook, drains active calls, and releases the Anti-Lag 2 driver interface.
void ShutdownAntiLag2(bool inDllMain = false) noexcept;

} // namespace ru::display
