// SPDX-License-Identifier: MIT
#pragma once

struct IUnknown;

namespace ru::display {

// Probes the active D3D11 device's DXGI adapter and nvapi64.dll for NVIDIA Reflex DX11 support
// (safe to call after D3D11 device/swapchain creation). Strictly rejects non-NVIDIA adapters
// and GPUs/drivers that fail the NVAPI Reflex sleep-mode capability check.
// Returns true if NVIDIA Reflex DX11 is available and initialized for the active NVIDIA device.
bool TryInitNvidiaReflex(IUnknown* pDevice = nullptr) noexcept;

// Returns true once NVIDIA Reflex DX11 has been detected and initialized on the active device.
bool IsNvidiaReflexAvailable() noexcept;

// Returns true when NVIDIA Reflex is both detected and enabled in Config (On or Boost), meaning
// Reflex owns frame-rate pacing instead of Frostbite's GameTimeSettings.MaxVariableFps.
bool IsNvidiaReflexLimiterActive() noexcept;

// Applies any changed Reflex mode / FPS interval, executes NvAPI_D3D_Sleep on the main thread
// before input polling, and emits SIMULATION_START when markers are available.
// Returns true if SIMULATION_START was emitted and EndNvidiaReflexSimulation() should run after update.
bool StepNvidiaReflexBeforeInput() noexcept;

// Emits SIMULATION_END for the active frame started by StepNvidiaReflexBeforeInput().
void EndNvidiaReflexSimulation() noexcept;

// Emits PRESENT_START / PRESENT_END around the primary swapchain Present() call when a valid
// frameID is active on the render thread. Callers must skip DXGI_PRESENT_TEST probes.
// Returns true when PRESENT_START was emitted and NotifyNvidiaReflexPresentEnd() must run.
bool NotifyNvidiaReflexPresentStart() noexcept;
void NotifyNvidiaReflexPresentEnd() noexcept;

// Handles NVIDIA PCLStats ping window messages (PC_Latency_Stats_Ping) from the game's WndProc,
// emitting PC_LATENCY_PING (marker 8) to both PCLStats ETW and NVAPI.
// Returns true if msg matched the registered PCLStats ping message.
bool HandleNvidiaReflexWindowMessage(unsigned int msg) noexcept;

// Suppresses NVAPI Reflex sleep and latency markers across swapchain mode/buffer transitions
// (SetFullscreenState, ResizeBuffers, ResizeTarget) so neither Thread 1 nor WndProc pings
// re-enter the driver mid-transition.
void BeginNvidiaReflexSwapChainTransition() noexcept;
void EndNvidiaReflexSwapChainTransition() noexcept;

// Disables Reflex sleep mode and releases NVAPI / D3D11 device references cleanly.
// Must avoid FreeLibrary / COM Release under DllMain loader lock when inDllMain is true.

} // namespace ru::display
