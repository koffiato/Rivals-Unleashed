// SPDX-License-Identifier: MIT
#pragma once

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/HookTransaction.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ru::profiler {

enum class SubsystemId : uint8_t {
    Main = 0,
    ServerJob,
    GameTime,
    Client,
    RenderJob,
    Gpu,
    Havok,
    HavokPrimary,
    HavokEffect,
    HavokToi,
    Streaming,
    TerrainChunk,
    VisualTerrain,
    TexUpload,
    MeshRead,
    AsyncIo,
    DeferredCreate,
    DeferredDestroy,
    Enlighten,
    Audio,
    Ui,
    LockWait,
    Count
};

enum FrameFlags : uint32_t {
    kFrameFlagHitch       = 1u << 0,
    kFrameFlagGpuValid    = 1u << 1,
    kFrameFlagInGarage    = 1u << 2,
    kFrameFlagPhotoMode   = 1u << 3,
    kFrameFlagSimPaused   = 1u << 4,
    kFrameFlagBgThrottled = 1u << 5,
};

enum GpuPassId : size_t {
    GpuPass_SkyEnvmap = 0,
    GpuPass_DynEnvShadow,
    GpuPass_PlanarRefl,
    GpuPass_DynEnvmap,
    GpuPass_DynEnvGeom,
    GpuPass_DynEnvSky,
    GpuPass_DynEnvMips,
    GpuPass_GBuffer,
    GpuPass_OutdoorShadow,
    GpuPass_SpotShadow,
    GpuPass_DeferredLight,
    GpuPass_TiledLights,
    GpuPass_SpotLights,
    GpuPass_OutdoorLight,
    GpuPass_SSAO,
    GpuPass_HBAO,
    GpuPass_Sky,
    GpuPass_DoF,
    GpuPass_FinalPost,
    GpuPass_Bloom,
    GpuPass_Tonemap,
    GpuPass_SMAA,
    GpuPass_FXAA,
    GpuPass_Resample,
    GpuPass_Scaleform,
    GpuPass_Count
};

inline constexpr const char* kGpuPassCsvNames[GpuPass_Count] = {
    "gpu_sky_envmap_ms",
    "gpu_dyn_env_shadow_ms",
    "gpu_planar_refl_ms",
    "gpu_dyn_envmap_ms",
    "gpu_dyn_env_geom_ms",
    "gpu_dyn_env_sky_ms",
    "gpu_dyn_env_mips_ms",
    "gpu_gbuffer_ms",
    "gpu_outdoor_shadow_ms",
    "gpu_spot_shadow_ms",
    "gpu_deferred_light_ms",
    "gpu_tiled_lights_ms",
    "gpu_spot_lights_ms",
    "gpu_outdoor_light_ms",
    "gpu_ssao_ms",
    "gpu_hbao_ms",
    "gpu_sky_ms",
    "gpu_dof_ms",
    "gpu_final_post_ms",
    "gpu_bloom_ms",
    "gpu_tonemap_ms",
    "gpu_smaa_ms",
    "gpu_fxaa_ms",
    "gpu_resample_ms",
    "gpu_scaleform_ms",
};

inline constexpr const char* kGpuPassShortNames[GpuPass_Count] = {
    "SkyEnv",
    "DynEnvSh",
    "Planar",
    "DynEnv",
    "EnvGeom",
    "EnvSky",
    "EnvMips",
    "GBuf",
    "SunSh",
    "SpotSh",
    "DefLight",
    "TiledL",
    "SpotL",
    "OutdoorL",
    "SSAO",
    "HBAO",
    "Sky",
    "DoF",
    "FinalPost",
    "Bloom",
    "Tonemap",
    "SMAA",
    "FXAA",
    "Resample",
    "Scaleform",
};

struct FrameSample {
    uint64_t frameIndex           = 0;
    double   frameMs              = 0.0;
    double   mainMs               = 0.0;
    double   serverJobMs          = 0.0;
    double   gameTimeMs           = 0.0;
    double   clientMs             = 0.0;
    double   renderJobMs          = 0.0;
    double   gpuMs                = 0.0;
    double   presentMs            = 0.0;
    double   lockWaitMs           = 0.0;
    double   havokMs              = 0.0;
    double   havokPrimaryMs       = 0.0;
    double   havokEffectMs        = 0.0;
    double   havokToiMs           = 0.0;
    double   streamingMs          = 0.0;
    double   enlightenMs          = 0.0;
    double   audioMs              = 0.0;
    double   uiMs                 = 0.0;
    double   ruMidHookMs          = 0.0;
    uint32_t ruMidHookCalls       = 0;
    uint32_t wakeupQueueCount     = 0;
    uint32_t primaryActiveIslands = 0;
    uint32_t effectActiveIslands  = 0;
    uint32_t toiQueueCount        = 0;
    uint32_t allocCount           = 0;
    uint64_t allocBytes           = 0;
    uint32_t lockWaitCount        = 0;
    uint32_t flags                = 0;
    double   mvCameraMs           = 0.0;
    double   mvDynamicMs          = 0.0;
    double   mvReactiveMs         = 0.0;
    double   mvMotionBlurMs       = 0.0;
    double   fsr1EasuMs           = 0.0;
    double   fsr3Ms               = 0.0;
    double   fsr4Ms               = 0.0;
    double   envCopyMs            = 0.0;
    double   envReprojMs          = 0.0;
    double   gpuPassMs[GpuPass_Count]{};
};

// Plain POD snapshot passed from ProfilerEntry.cpp into ru_profiler without linking ru_common.
struct UpscalerHudTelemetry {
    bool     valid                   = false;
    uint8_t  requestedAa             = 0u;
    uint8_t  effectiveAa             = 0u;
    uint8_t  preset                  = 1u;
    uint8_t  temporalKind            = 0u;
    bool     fsr3Supported           = false;
    bool     fsr4Supported           = false;
    bool     fsr1ConditionalActive   = false;
    uint32_t renderWidth             = 0u;
    uint32_t renderHeight            = 0u;
    uint32_t displayWidth            = 0u;
    uint32_t displayHeight           = 0u;
    float    effectiveScaleFactor    = 1.0f;
    float    mipBiasApplied          = 0.0f;
    bool     builtInSharpeningActive = false;
    float    userSharpness           = 0.0f;
    char     fsr3DisplayName[24]     = "FSR 3.1";
    char     fsr4DisplayName[24]     = "FSR 4";
};

struct MidHookStatSnapshot {
    const char* label      = "";
    uintptr_t   target     = 0;
    uint64_t    totalCalls = 0;
    uint64_t    frameCalls = 0;
    double      frameMs    = 0.0;
    double      peakMs     = 0.0;
};

struct InstalledHookRecord {
    uint8_t     kind   = 0; // 0 = Inline, 1 = Mid, 2 = Vtable
    uintptr_t   target = 0;
    const char* label  = "";
};

namespace detail {
inline constinit std::atomic<int64_t> g_qpcFreq{0};
} // namespace detail

inline double QueryQpcFrequencyInvMs() noexcept {
    int64_t freq = detail::g_qpcFreq.load(std::memory_order_relaxed);
    if (freq <= 0) {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        if (li.QuadPart > 0) {
            detail::g_qpcFreq.store(li.QuadPart, std::memory_order_relaxed);
            freq = li.QuadPart;
        }
    }
    return (freq > 0) ? (1000.0 / static_cast<double>(freq)) : 0.0;
}

inline int64_t QueryQpcNow() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

inline bool IsJmpStub(uintptr_t addr) noexcept {
    if (!ru::mem::IsMemoryReadable(addr, 6)) {
        return false;
    }
    const auto* b = reinterpret_cast<const uint8_t*>(addr);
    if (b[0] == 0xE9) {
        return true;
    }
    if (b[0] == 0xFF && b[1] == 0x25) {
        return true;
    }
    if (ru::mem::IsMemoryReadable(addr, 12) &&
        b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0) {
        return true;
    }
    return false;
}

bool IsRuHookedTarget(uintptr_t target) noexcept;

// Installs a SafetyHookInline directly without notifying HookProfiler's RU hook registry.
// Accepts either a vanilla prologue or an already-installed jump stub when RU hooked the target.
inline bool InstallChainedInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    uintptr_t expectedEnd,
    void* detour,
    const char* label,
    bool exactEnd = false) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    if (!ru::hooks::VerifyFunctionPdata(target, expectedEnd, label, exactEnd)) {
        return false;
    }
    if (!ru::mem::IsMemoryReadable(target, 5)) {
        ru::log::Warn("Profiler: target unreadable for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    if (IsJmpStub(target) && !IsRuHookedTarget(target)) {
        ru::log::Warn("Profiler: unexpected pre-existing jump stub for %s @ 0x%llX; proceeding with chain.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
    }
    auto res = safetyhook::InlineHook::create(
        reinterpret_cast<void*>(target), detour, safetyhook::InlineHook::StartDisabled);
    if (!res) {
        ru::log::Warn("Profiler: InlineHook create failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    slot = std::move(*res);
    if (const auto enableRes = slot->enable(); !enableRes) {
        slot->reset();
        ru::log::Warn("Profiler: InlineHook enable failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    return true;
}

// Installs a SafetyHookMid directly without notifying HookProfiler's RU hook registry.
inline bool InstallChainedMidHook(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    safetyhook::MidHookFn detour,
    const char* label,
    bool exactEnd = false) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    if (!ru::hooks::VerifyFunctionPdataContaining(target, expectedBegin, expectedEnd, label, exactEnd)) {
        return false;
    }
    auto res = safetyhook::MidHook::create(reinterpret_cast<void*>(target), detour);
    if (!res) {
        ru::log::Warn("Profiler: MidHook create failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    slot = std::move(*res);
    return true;
}

} // namespace ru::profiler
