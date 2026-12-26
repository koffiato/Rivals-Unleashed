// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

struct ID3D11PixelShader;
struct ID3D11RenderTargetView;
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
    ID3D11ShaderResourceView* mvSrv               = nullptr; // R16G16_FLOAT, (prevUV - currUV)
    ID3D11ShaderResourceView* motionBlurMvSrv     = nullptr; // Equals mvSrv when live; preserved/reprojected MV SRV when paused
    ID3D11ShaderResourceView* linearDepthSrv      = nullptr; // R32_FLOAT, view-space linear Z (view+0x518)
    ID3D11ShaderResourceView* rawDepthSrv         = nullptr; // Hardware D24S8 non-inverted [0, 1] NDC depth (view+0xE8 / +0x508)
    ID3D11ShaderResourceView* reactiveSrv           = nullptr; // R8_UNORM, [0, 1]
    ID3D11ShaderResourceView* stage24PreTmSrv       = nullptr; // Non-null when Stage 24 Post diff is deferred to FSR prep
    ID3D11ShaderResourceView* stage24ExpectedHdrSrv = nullptr; // Must match FSR srcHdrSrv to apply fused Stage 24 diff
    bool                      stage24HalfRes        = false;
    uint32_t                  width               = 0u;
    uint32_t                  height              = 0u;
    bool                      historyReset        = false;
    bool                      isStaticCamera      = false;
    bool                      pausedMbActive      = false;
    bool                      pausedMbCameraMoved = false;
    bool                      valid               = false;
};

struct DebugBufferSrvs {
    ID3D11ShaderResourceView* linearDepthSrv = nullptr; // view+0x518 (+0xB0)
    ID3D11ShaderResourceView* rawDepthSrv    = nullptr; // view+0xE8 or +0x508 (+0xB0)
    ID3D11ShaderResourceView* gbufferSrvs[4] = {};      // view+0x150..+0x168 (+0xB0)
    uint32_t                  width          = 0u;
    uint32_t                  height         = 0u;
    bool                      valid          = false;
};

enum class PausedMotionTrackMode : uint8_t {
    GameplayDefault = 0, // Outside Photo Mode (Pause/Map): preserve pre-pause chase-cam blur (car sharp, road blurred).
    TrackPlayerCar  = 1, // Photo Mode Focus = Car: translate virtual camera with player car.
    TrackFocusPoint = 2, // Photo Mode Focus = Auto (unlocked) or Manual (subject at focus plane).
    TrackLockedPt   = 3, // Photo Mode Focus = Auto + AF-L: keep locked to exact AF-L subject.
};

struct PausedMotionTrackParams {
    PausedMotionTrackMode mode            = PausedMotionTrackMode::GameplayDefault;
    bool                  manualMode      = false;
    bool                  afLockIsInf     = false;
    bool                  afLockOnPlayer  = false;
    float                 focusDistMeters = 0.0f;
    float                 lockedWorldPos[3]{};
};

void InstallMotionVectors();

void SetPausedMotionTrackParams(const PausedMotionTrackParams& params) noexcept;

void SetMvConsumerActive(MvConsumer consumer, bool active) noexcept;

void SetDebugSrvsCaptureActive(bool active) noexcept;

// Optional profiler hook for Stage B dynamic-object tag debug output (nullptr when off).
struct StageBTagDebugTargets {
    ID3D11RenderTargetView* tagRtv   = nullptr; // AddRef'd; released by caller after Stage B.
    ID3D11PixelShader*      psOpaque = nullptr; // AddRef'd; released by caller after Stage B.
    ID3D11PixelShader*      psShell  = nullptr; // AddRef'd; released by caller after Stage B.
    bool                    active   = false;
};
using StageBTagDebugHook = StageBTagDebugTargets (*)(void* d3dDevice, uint32_t width, uint32_t height) noexcept;
void SetStageBTagDebugHook(StageBTagDebugHook hook) noexcept;

MotionVectorViewResources GetMotionVectorViewResources(uint32_t viewIndex = 0u) noexcept;
DebugBufferSrvs           GetViewDebugSrvs(uint32_t viewIndex = 0u) noexcept;

// Profiler instrumentation hook (no-op when nullptr).
// passKind: 0 = Stage A (Camera MV), 1 = Stage B (Dynamic MV), 2 = Reactive Mask, 3 = Motion Blur.
using MvGpuPassHook = void (*)(void* d3dCtx, uint32_t passKind, bool begin);
void SetMvGpuPassHook(MvGpuPassHook hook) noexcept;
void NotifyMvGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;

// Handoff from EnginePatches Stage 21 mid-hook at 0x1406E18FC (runs right after drawRadialMotionBlur).
void OnPreMainTransparent(void* worldRenderer, void* view, void* renderCtx, void* drawViewOutput) noexcept;

// Notification from DiaphragmDof Stage 23 indicating whether HDR was copied unmodified (passthrough).
void NotifyDofPassthrough(uint32_t viewIndex, bool passthrough) noexcept;

} // namespace ru::display
