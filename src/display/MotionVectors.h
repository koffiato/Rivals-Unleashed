// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11ShaderResourceView;

namespace ru::display {

enum class MvConsumer : uint32_t {
    SmaaT2x        = 1u << 0,
    ProfilerViewer = 1u << 1,
    HaltonTest     = 1u << 2,
    MotionBlurV2   = 1u << 3,
    Upscaler       = 1u << 4,
};

struct MotionVectorViewResources {
    ID3D11ShaderResourceView* mvSrv          = nullptr; // R16G16_FLOAT, (prevUV - currUV)
    ID3D11ShaderResourceView* reactiveSrv    = nullptr; // R8_UNORM, [0, 1]
    ID3D11ShaderResourceView* dynamicTagSrv  = nullptr; // R8_UNORM, 0=cam, 1=Stage B (only when SetDynamicTagDebugActive(true))
    uint32_t                  width          = 0u;
    uint32_t                  height         = 0u;
    uint32_t                  reactiveWidth  = 0u;
    uint32_t                  reactiveHeight = 0u;
    bool                      historyReset   = false;
    bool                      valid          = false;
};

struct DebugBufferSrvs {
    ID3D11ShaderResourceView* linearDepthSrv = nullptr; // view+0x518 (+0xB0)
    ID3D11ShaderResourceView* rawDepthSrv    = nullptr; // view+0xE8 or +0x508 (+0xB0)
    ID3D11ShaderResourceView* gbufferSrvs[4] = {};      // view+0x150..+0x168 (+0xB0)
    uint32_t                  width          = 0u;
    uint32_t                  height         = 0u;
    bool                      valid          = false;
};

void InstallMotionVectors();

void SetMvConsumerActive(MvConsumer consumer, bool active) noexcept;
bool IsMotionVectorsActive() noexcept;

void SetDynamicTagDebugActive(bool active) noexcept;
void SetDebugSrvsCaptureActive(bool active) noexcept;

MotionVectorViewResources GetMotionVectorViewResources(uint32_t viewIndex = 0u) noexcept;
DebugBufferSrvs           GetViewDebugSrvs(uint32_t viewIndex = 0u) noexcept;

// Profiler instrumentation hook (no-op when nullptr).
// passKind: 0 = Stage A (CS_CameraMotionVectors), 1 = Stage B (Dynamic), 2 = Reactive Mask.
using MvGpuPassHook = void (*)(void* d3dCtx, uint32_t passKind, bool begin);
void SetMvGpuPassHook(MvGpuPassHook hook) noexcept;

// Handoff from EnginePatches Stage 21 mid-hook at 0x1406E18FC (runs right after drawRadialMotionBlur).
void OnPreMainTransparent(void* worldRenderer, void* view, void* renderCtx, void* drawViewOutput) noexcept;

// Notification from DiaphragmDof Stage 23 indicating whether HDR was copied unmodified (passthrough).
void NotifyDofPassthrough(uint32_t viewIndex, bool passthrough) noexcept;

} // namespace ru::display
