// SPDX-License-Identifier: MIT
#pragma once

#include "core/Config.h"
#include "display/UpscalerTypes.h"

#include <cstdint>

struct ID3D11Device;

namespace ru::display {

struct FsrVersionSlot {
    bool     supported        = false;
    uint64_t versionId        = 0ULL;
    char     displayName[24]  = {};
};

struct FsrDx12CapabilityReport {
    bool           hasDx12Device  = false;
    bool           hasUpscalerDll = false;
    FsrVersionSlot fsr3{};
    FsrVersionSlot fsr4{};
    char           reason[128]    = {};
};

// Probes D3D12 interop and enumerates supported FidelityFX upscaler providers from
// amd_fidelityfx_upscaler_dx12.dll (and AMD DriverStore amdxcffx64.dll when on AMD GPUs).
// Works on AMD, NVIDIA, and Intel DX12 adapters.
// Idempotent per ID3D11Device pointer; safe to call during FinalPost initialization.
const FsrDx12CapabilityReport& ProbeFsrDx12Support(ID3D11Device* dx11Device) noexcept;

// Starts ProbeFsrDx12Support asynchronously on a worker thread so swapchain creation
// does not block on D3D12CreateDevice or provider enumeration.
void StartAsyncProbeFsrDx12Support(ID3D11Device* dx11Device) noexcept;

// Returns true once after an async probe finishes so EngineSettings can refresh.
bool ConsumeFsrProbeCompletionDirty() noexcept;

// Returns the most recently cached DX12 FidelityFX capability report.
const FsrDx12CapabilityReport& GetCachedFsrDx12Capability() noexcept;

// Returns true if the requested FSR family (Fsr3 or Fsr4) is supported on the current
// adapter and has not latched a runtime failure.
bool IsFsrFamilySupported(AntiAliasingMode mode) noexcept;

// Returns the live display label for the requested FSR family (e.g. "FSR 3.1.6", "FSR 4.1.2").
const char* GetFsrDisplayName(AntiAliasingMode mode) noexcept;

// Queries the active or enumerated FidelityFX provider for its expected jitter phase count
// via ffxQuery(FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT).
// Returns true and writes outPhaseCount (> 0) on success; returns false if unavailable.
bool QueryFsrJitterPhaseCount(
    AntiAliasingMode mode,
    uint32_t renderWidth,
    uint32_t displayWidth,
    uint32_t& outPhaseCount) noexcept;

// Initializes and executes the requested FidelityFX upscaler family (Fsr3 or Fsr4) through
// the unified D3D11/D3D12 shared-handle bridge using amd_fidelityfx_upscaler_dx12.dll.
// Built-in FidelityFX sharpening runs when enableSharpening is true and sharpness > 0.0f.
// Returns true and populates output.upscaledHdrSrv (AddRef'd) on success.
// On unavailability or runtime error, latches failure for that family (or full bridge on
// device removal), releases DX12 resources cleanly, and returns false.
bool TryDispatchFsrDx12(
    AntiAliasingMode mode,
    const UpscalerFinalPostInput& input,
    UpscalerFinalPostOutput& output,
    bool enableSharpening = false,
    float sharpness = 0.0f,
    float cameraFovAngleVertical = 1.04719755f) noexcept;

void SetFsrDebugViewActive(bool active) noexcept;
bool IsFsrDebugViewActive() noexcept;

void ShutdownFsrDx12Bridge() noexcept;

} // namespace ru::display
