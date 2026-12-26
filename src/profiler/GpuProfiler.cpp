// SPDX-License-Identifier: MIT
#include "profiler/GpuProfiler.h"
#include "profiler/ProfilerCommon.h"
#include "profiler/ProfilerCore.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <psapi.h>

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#include <tracy/TracyD3D11.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace ru::profiler {
namespace {

#define PROF_ZONE(name) ZoneNamedN(___tracy_prof_zone, name, tracy::IsProfilerStarted())

using ru::mem::SafeRelease;

constexpr size_t kQuerySlots            = 4u;
constexpr size_t kMaxLocalPasses        = 64u;
constexpr size_t kMvPassKindCount       = 4u;
constexpr size_t kTemporalPassKindCount = 3u;
constexpr size_t kEnvmapPassKindCount   = 2u;
constexpr size_t kMaxMvSpans            = 8u;
constexpr size_t kMaxLocalSpans         = 8u;

enum LocalGpuPassId : size_t {
    Pass_SkyEnvmap = GpuPass_SkyEnvmap,
    Pass_DynEnvShadow = GpuPass_DynEnvShadow,
    Pass_PlanarRefl = GpuPass_PlanarRefl,
    Pass_DynEnvmap = GpuPass_DynEnvmap,
    Pass_DynEnvGeom = GpuPass_DynEnvGeom,
    Pass_DynEnvSky = GpuPass_DynEnvSky,
    Pass_DynEnvMips = GpuPass_DynEnvMips,
    Pass_GBuffer = GpuPass_GBuffer,
    Pass_OutdoorShadow = GpuPass_OutdoorShadow,
    Pass_SpotShadow = GpuPass_SpotShadow,
    Pass_DeferredLight = GpuPass_DeferredLight,
    Pass_TiledLights = GpuPass_TiledLights,
    Pass_SpotLights = GpuPass_SpotLights,
    Pass_OutdoorLight = GpuPass_OutdoorLight,
    Pass_SSAO = GpuPass_SSAO,
    Pass_HBAO = GpuPass_HBAO,
    Pass_Sky = GpuPass_Sky,
    Pass_DoF = GpuPass_DoF,
    Pass_FinalPost = GpuPass_FinalPost,
    Pass_Bloom = GpuPass_Bloom,
    Pass_Tonemap = GpuPass_Tonemap,
    Pass_SMAA = GpuPass_SMAA,
    Pass_FXAA = GpuPass_FXAA,
    Pass_Resample = GpuPass_Resample,
    Pass_Scaleform = GpuPass_Scaleform,
    Pass_LocalTimedCount = GpuPass_Count,
    Pass_MvCamera = GpuPass_Count,
    Pass_MvDynamic,
    Pass_ReactiveMask,
    Pass_MotionBlur,
    Pass_Fsr1Easu,
    Pass_Fsr3,
    Pass_Fsr4,
    Pass_EnvCopy,
    Pass_EnvReproj,
    Pass_Count
};
static_assert(static_cast<size_t>(Pass_LocalTimedCount) == static_cast<size_t>(GpuPass_Count));
static_assert(Pass_Count <= kMaxLocalPasses);

struct MvSpanQueries {
    ID3D11Query* begin[kMaxMvSpans]{};
    ID3D11Query* end[kMaxMvSpans]{};
    uint32_t     spanCount = 0u;
    bool         inSpan    = false;
};

struct LocalSpanQueries {
    ID3D11Query* begin[kMaxLocalSpans]{};
    ID3D11Query* end[kMaxLocalSpans]{};
    uint32_t     spanCount = 0u;
    bool         inSpan    = false;
};

struct FrameQuerySlot {
    ID3D11Query*     disjoint    = nullptr;
    ID3D11Query*     begin       = nullptr;
    ID3D11Query*     end         = nullptr;
    uint64_t         passBegMask = 0;
    bool             issued      = false;
    LocalSpanQueries localSpans[GpuPass_Count]{};
    MvSpanQueries    mvSpans[kMvPassKindCount]{};
    MvSpanQueries    temporalSpans[kTemporalPassKindCount]{};
    MvSpanQueries    envmapSpans[kEnvmapPassKindCount]{};
};

TracyD3D11Ctx         g_tracyD3d = nullptr;
ID3D11Device*         g_gpuDev   = nullptr;
ID3D11DeviceContext*  g_gpuCtx   = nullptr;
std::atomic<bool>     g_gpuShuttingDown{false};
std::atomic<uint32_t> g_gpuOwnerTid{0};
std::atomic<uint32_t> g_gpuActiveCalls{0};
SRWLOCK               g_gpuLock = SRWLOCK_INIT;

FrameQuerySlot     g_slots[kQuerySlots]{};
size_t             g_writeSlot = 0;
bool               g_inFrame   = false;
SRWLOCK            g_passTimingsLock = SRWLOCK_INIT;
GpuPassTimings     g_passTimings{};
SRWLOCK            g_mvTimingsLock = SRWLOCK_INIT;
MvGpuTimings       g_mvTimings{};
SRWLOCK            g_temporalTimingsLock = SRWLOCK_INIT;
TemporalGpuTimings g_temporalTimings{};
SRWLOCK            g_envmapTimingsLock = SRWLOCK_INIT;
EnvmapGpuTimings   g_envmapTimings{};

int64_t g_lastMemPollQpc = 0;

struct GpuCallGuard {
    bool entered = false;

    GpuCallGuard() noexcept {
        if (g_gpuShuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        AcquireSRWLockShared(&g_gpuLock);
        if (g_gpuShuttingDown.load(std::memory_order_acquire)) {
            ReleaseSRWLockShared(&g_gpuLock);
            return;
        }
        g_gpuActiveCalls.fetch_add(1u, std::memory_order_acq_rel);
        entered = true;
    }

    ~GpuCallGuard() noexcept {
        if (entered) {
            g_gpuActiveCalls.fetch_sub(1u, std::memory_order_acq_rel);
            ReleaseSRWLockShared(&g_gpuLock);
        }
    }

    GpuCallGuard(const GpuCallGuard&) = delete;
    GpuCallGuard& operator=(const GpuCallGuard&) = delete;
};

struct TracyMidZoneSlot {
    alignas(tracy::D3D11ZoneScope) uint8_t storage[sizeof(tracy::D3D11ZoneScope)]{};
    bool active = false;
};

TracyMidZoneSlot g_midZones[Pass_Count]{};

void ResetMidZones() noexcept {
    for (size_t i = 0; i < Pass_Count; ++i) {
        if (g_midZones[i].active) {
            reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[i].storage)->~D3D11ZoneScope();
            g_midZones[i].active = false;
        }
    }
}

void BeginLocalPass(size_t id, const tracy::SourceLocationData* srcLoc) noexcept {
    if (id >= Pass_Count) {
        return;
    }
    GpuCallGuard guard;
    if (!guard.entered || !g_inFrame || g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    const uint64_t bit = (1ULL << static_cast<uint32_t>(id));
    FrameQuerySlot& s = g_slots[g_writeSlot];
    s.passBegMask |= bit;
    if (id < GpuPass_Count && g_gpuCtx != nullptr) {
        LocalSpanQueries& lq = s.localSpans[id];
        if (!lq.inSpan && lq.spanCount < kMaxLocalSpans && lq.begin[lq.spanCount] != nullptr) {
            g_gpuCtx->End(lq.begin[lq.spanCount]);
            lq.inSpan = true;
        }
    }
    if (g_tracyD3d != nullptr && srcLoc != nullptr && !g_midZones[id].active && tracy::IsProfilerStarted()) {
        new (g_midZones[id].storage) tracy::D3D11ZoneScope(g_tracyD3d, srcLoc, true);
        g_midZones[id].active = true;
    }
}

void EndLocalPass(size_t id) noexcept {
    if (id >= Pass_Count) {
        return;
    }
    GpuCallGuard guard;
    if (!guard.entered || !g_inFrame || g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    const uint64_t bit = (1ULL << static_cast<uint32_t>(id));
    FrameQuerySlot& s = g_slots[g_writeSlot];
    if ((s.passBegMask & bit) == 0u) {
        return;
    }
    s.passBegMask &= ~bit;
    if (g_midZones[id].active) {
        reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[id].storage)->~D3D11ZoneScope();
        g_midZones[id].active = false;
    }
    if (id < GpuPass_Count && g_gpuCtx != nullptr) {
        LocalSpanQueries& lq = s.localSpans[id];
        if (lq.inSpan) {
            if (lq.spanCount < kMaxLocalSpans && lq.end[lq.spanCount] != nullptr) {
                g_gpuCtx->End(lq.end[lq.spanCount]);
                ++lq.spanCount;
            }
            lq.inSpan = false;
        }
    }
}

bool EnsureGpuContext(void* swapChainPtr) noexcept {
    if (swapChainPtr == nullptr || g_gpuShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    const uint32_t tid = GetCurrentThreadId();
    if (g_gpuDev != nullptr) {
        return g_gpuOwnerTid.load(std::memory_order_acquire) == tid;
    }
    auto* sc = static_cast<IDXGISwapChain*>(swapChainPtr);
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
        return false;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (ctx == nullptr) {
        SafeRelease(dev);
        return false;
    }

    g_gpuDev = dev;
    g_gpuCtx = ctx;

    D3D11_QUERY_DESC dd{};
    dd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    D3D11_QUERY_DESC td{};
    td.Query = D3D11_QUERY_TIMESTAMP;

    for (size_t i = 0; i < kQuerySlots; ++i) {
        dev->CreateQuery(&dd, &g_slots[i].disjoint);
        dev->CreateQuery(&td, &g_slots[i].begin);
        dev->CreateQuery(&td, &g_slots[i].end);
        for (size_t k = 0; k < GpuPass_Count; ++k) {
            for (size_t j = 0; j < kMaxLocalSpans; ++j) {
                dev->CreateQuery(&td, &g_slots[i].localSpans[k].begin[j]);
                dev->CreateQuery(&td, &g_slots[i].localSpans[k].end[j]);
            }
        }
        for (size_t k = 0; k < kMvPassKindCount; ++k) {
            for (size_t j = 0; j < kMaxMvSpans; ++j) {
                dev->CreateQuery(&td, &g_slots[i].mvSpans[k].begin[j]);
                dev->CreateQuery(&td, &g_slots[i].mvSpans[k].end[j]);
            }
        }
        for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
            for (size_t j = 0; j < kMaxMvSpans; ++j) {
                dev->CreateQuery(&td, &g_slots[i].temporalSpans[k].begin[j]);
                dev->CreateQuery(&td, &g_slots[i].temporalSpans[k].end[j]);
            }
        }
        for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
            for (size_t j = 0; j < kMaxMvSpans; ++j) {
                dev->CreateQuery(&td, &g_slots[i].envmapSpans[k].begin[j]);
                dev->CreateQuery(&td, &g_slots[i].envmapSpans[k].end[j]);
            }
        }
    }

    if (tracy::IsProfilerStarted()) {
        g_tracyD3d = TracyD3D11Context(dev, ctx);
        if (g_tracyD3d != nullptr) {
            const char* name = "NFS14 DX11";
            TracyD3D11ContextName(g_tracyD3d, name, static_cast<uint16_t>(std::strlen(name)));
        }
    }
    g_gpuOwnerTid.store(tid, std::memory_order_release);
    ru::log::Info("Profiler: initialized D3D11 GPU profiler on thread %u.", tid);
    return true;
}

void PollMemoryStats(void* swapChainPtr) noexcept {
    const int64_t now = QueryQpcNow();
    if (g_lastMemPollQpc > 0 && static_cast<double>(now - g_lastMemPollQpc) * QueryQpcFrequencyInvMs() < 250.0) {
        return;
    }
    g_lastMemPollQpc = now;

    double vramUsedMb = 0.0;
    double vramBudgetMb = 0.0;
    double ramMb = 0.0;

    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        ramMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }

    if (swapChainPtr != nullptr) {
        auto* sc = static_cast<IDXGISwapChain*>(swapChainPtr);
        IDXGIDevice* dxgiDev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev != nullptr) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter != nullptr) {
                IDXGIAdapter3* adapter3 = nullptr;
                if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3 != nullptr) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                        vramUsedMb   = static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
                        vramBudgetMb = static_cast<double>(info.Budget) / (1024.0 * 1024.0);
                    }
                    adapter3->Release();
                }
                adapter->Release();
            }
            dxgiDev->Release();
        }
    }

    SetMemoryStats(vramUsedMb, vramBudgetMb, ramMb);
}

void ResolveOldestSlot() noexcept {
    const size_t readSlot = (g_writeSlot + 1u) % kQuerySlots;
    FrameQuerySlot& s = g_slots[readSlot];
    if (!s.issued || s.disjoint == nullptr || s.begin == nullptr || s.end == nullptr) {
        return;
    }
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (g_gpuCtx->GetData(s.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        return;
    }
    if (dj.Disjoint || dj.Frequency == 0) {
        s.issued      = false;
        s.passBegMask = 0;
        for (size_t k = 0; k < GpuPass_Count; ++k) {
            s.localSpans[k].spanCount = 0u;
            s.localSpans[k].inSpan    = false;
        }
        for (size_t k = 0; k < kMvPassKindCount; ++k) {
            s.mvSpans[k].spanCount = 0u;
            s.mvSpans[k].inSpan    = false;
        }
        for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
            s.temporalSpans[k].spanCount = 0u;
            s.temporalSpans[k].inSpan    = false;
        }
        for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
            s.envmapSpans[k].spanCount = 0u;
            s.envmapSpans[k].inSpan    = false;
        }
        return;
    }
    UINT64 t0 = 0, t1 = 0;
    if (g_gpuCtx->GetData(s.begin, &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        g_gpuCtx->GetData(s.end, &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        return;
    }

    const double invFreqMs = 1000.0 / static_cast<double>(dj.Frequency);
    const double frameGpuMs = (t1 >= t0) ? (static_cast<double>(t1 - t0) * invFreqMs) : 0.0;

    double passMs[GpuPass_Count]{};
    bool anyLocalSpan = false;
    for (size_t k = 0; k < GpuPass_Count; ++k) {
        const LocalSpanQueries& lq = s.localSpans[k];
        if (lq.spanCount > 0u) {
            anyLocalSpan = true;
            for (uint32_t j = 0; j < lq.spanCount; ++j) {
                if (lq.begin[j] == nullptr || lq.end[j] == nullptr) {
                    continue;
                }
                UINT64 b = 0, e = 0;
                if (g_gpuCtx->GetData(lq.begin[j], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    g_gpuCtx->GetData(lq.end[j], &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    e >= b) {
                    passMs[k] += static_cast<double>(e - b) * invFreqMs;
                }
            }
        }
    }

    AcquireSRWLockExclusive(&g_passTimingsLock);
    std::memcpy(g_passTimings.passMs, passMs, sizeof(passMs));
    g_passTimings.valid = anyLocalSpan;
    ReleaseSRWLockExclusive(&g_passTimingsLock);

    double mvMs[kMvPassKindCount]{};
    bool anyMvSpan = false;
    for (size_t k = 0; k < kMvPassKindCount; ++k) {
        const MvSpanQueries& mq = s.mvSpans[k];
        if (mq.spanCount > 0u) {
            anyMvSpan = true;
            for (uint32_t j = 0; j < mq.spanCount; ++j) {
                if (mq.begin[j] == nullptr || mq.end[j] == nullptr) {
                    continue;
                }
                UINT64 b = 0, e = 0;
                if (g_gpuCtx->GetData(mq.begin[j], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    g_gpuCtx->GetData(mq.end[j], &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    e >= b) {
                    mvMs[k] += static_cast<double>(e - b) * invFreqMs;
                }
            }
        }
    }

    AcquireSRWLockExclusive(&g_mvTimingsLock);
    g_mvTimings.mvCameraMs     = mvMs[0];
    g_mvTimings.mvDynamicMs    = mvMs[1];
    g_mvTimings.reactiveMaskMs = mvMs[2];
    g_mvTimings.motionBlurMs   = mvMs[3];
    g_mvTimings.valid          = anyMvSpan;
    ReleaseSRWLockExclusive(&g_mvTimingsLock);

    double tempMs[kTemporalPassKindCount]{};
    bool anyTempSpan = false;
    for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
        const MvSpanQueries& tq = s.temporalSpans[k];
        if (tq.spanCount > 0u) {
            anyTempSpan = true;
            for (uint32_t j = 0; j < tq.spanCount; ++j) {
                if (tq.begin[j] == nullptr || tq.end[j] == nullptr) {
                    continue;
                }
                UINT64 b = 0, e = 0;
                if (g_gpuCtx->GetData(tq.begin[j], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    g_gpuCtx->GetData(tq.end[j], &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    e >= b) {
                    tempMs[k] += static_cast<double>(e - b) * invFreqMs;
                }
            }
        }
    }

    AcquireSRWLockExclusive(&g_temporalTimingsLock);
    g_temporalTimings.fsr1EasuMs = tempMs[0];
    g_temporalTimings.fsr3Ms     = tempMs[1];
    g_temporalTimings.fsr4Ms     = tempMs[2];
    g_temporalTimings.valid      = anyTempSpan;
    ReleaseSRWLockExclusive(&g_temporalTimingsLock);

    double envMs[kEnvmapPassKindCount]{};
    bool anyEnvSpan = false;
    for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
        const MvSpanQueries& eq = s.envmapSpans[k];
        if (eq.spanCount > 0u) {
            anyEnvSpan = true;
            for (uint32_t j = 0; j < eq.spanCount; ++j) {
                if (eq.begin[j] == nullptr || eq.end[j] == nullptr) {
                    continue;
                }
                UINT64 b = 0, e = 0;
                if (g_gpuCtx->GetData(eq.begin[j], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    g_gpuCtx->GetData(eq.end[j], &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    e >= b) {
                    envMs[k] += static_cast<double>(e - b) * invFreqMs;
                }
            }
        }
    }

    AcquireSRWLockExclusive(&g_envmapTimingsLock);
    g_envmapTimings.envCopyMs   = envMs[0];
    g_envmapTimings.envReprojMs = envMs[1];
    g_envmapTimings.valid       = anyEnvSpan;
    ReleaseSRWLockExclusive(&g_envmapTimingsLock);

    if (anyMvSpan && tracy::IsProfilerStarted()) {
        TracyPlot("GPU MV_Camera ms", mvMs[0]);
        TracyPlot("GPU MV_Dynamic ms", mvMs[1]);
        TracyPlot("GPU ReactiveMask ms", mvMs[2]);
        TracyPlot("GPU MotionBlur ms", mvMs[3]);
    }
    if (anyTempSpan && tracy::IsProfilerStarted()) {
        TracyPlot("GPU FSR1 EASU ms", tempMs[0]);
        TracyPlot("GPU FSR3 ms", tempMs[1]);
        TracyPlot("GPU FSR4 ms", tempMs[2]);
    }
    if (anyEnvSpan && tracy::IsProfilerStarted()) {
        TracyPlot("GPU EnvCopy ms", envMs[0]);
        TracyPlot("GPU EnvReproj ms", envMs[1]);
    }

    SetLastGpuFrame(
        frameGpuMs, true,
        mvMs[0], mvMs[1], mvMs[2], mvMs[3],
        tempMs[0], tempMs[1], tempMs[2],
        envMs[0], envMs[1],
        passMs);
    s.issued      = false;
    s.passBegMask = 0;
    for (size_t k = 0; k < GpuPass_Count; ++k) {
        s.localSpans[k].spanCount = 0u;
        s.localSpans[k].inSpan    = false;
    }
    for (size_t k = 0; k < kMvPassKindCount; ++k) {
        s.mvSpans[k].spanCount = 0u;
        s.mvSpans[k].inSpan    = false;
    }
    for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
        s.temporalSpans[k].spanCount = 0u;
        s.temporalSpans[k].inSpan    = false;
    }
    for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
        s.envmapSpans[k].spanCount = 0u;
        s.envmapSpans[k].inSpan    = false;
    }
}

// Inline hook slots for top-level render functions.
ru::NoDestruct<SafetyHookInline> g_hWorldDraw{};
ru::NoDestruct<SafetyHookInline> g_hBuildDrawPasses{};
ru::NoDestruct<SafetyHookInline> g_hDrawRootView{};
ru::NoDestruct<SafetyHookInline> g_hSkyEnvmap{};
ru::NoDestruct<SafetyHookInline> g_hTiledLights{};
ru::NoDestruct<SafetyHookInline> g_hHbao{};
ru::NoDestruct<SafetyHookInline> g_hTonemap{};
ru::NoDestruct<SafetyHookInline> g_hResample{};
ru::NoDestruct<SafetyHookInline> g_hUiRender{};

// Paired mid-hook slots for engine render passes.
struct PassMidPair {
    ru::NoDestruct<SafetyHookMid> begin{};
    ru::NoDestruct<SafetyHookMid> end{};
};
PassMidPair g_midPairs[19]{};

void Hooked_WorldDraw(void* self, void* ctx) {
    PROF_ZONE("WorldRenderer::draw");
    g_hWorldDraw->call<void>(self, ctx);
}

void Hooked_BuildDrawPasses(void* self) {
    PROF_ZONE("WorldRenderer::buildDrawPasses");
    g_hBuildDrawPasses->call<void>(self);
}

void Hooked_DrawRootView(void* self, void* view, void* drawParams) {
    PROF_ZONE("WorldRenderer::drawRootView");
    g_hDrawRootView->call<void>(self, view, drawParams);
}

void Hooked_SkyEnvmap(void* self, void* renderCtx, uint64_t a3) {
    static constexpr tracy::SourceLocationData s_loc{ "SkyEnvmap", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("SkyEnvmap::draw");
    BeginLocalPass(Pass_SkyEnvmap, &s_loc);
    g_hSkyEnvmap->call<void>(self, renderCtx, a3);
    EndLocalPass(Pass_SkyEnvmap);
}

void Hooked_TiledLights(void* self, void* ctx, uint64_t a3) {
    static constexpr tracy::SourceLocationData s_loc{ "TiledLights", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("LightRenderer::drawTiledLightsCs");
    BeginLocalPass(Pass_TiledLights, &s_loc);
    g_hTiledLights->call<void>(self, ctx, a3);
    EndLocalPass(Pass_TiledLights);
}

void Hooked_Hbao(void* self, void* ctx, uint32_t a3, uint64_t a4) {
    static constexpr tracy::SourceLocationData s_loc{ "HBAO", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("HbaoSystem::drawHbao");
    BeginLocalPass(Pass_HBAO, &s_loc);
    g_hHbao->call<void>(self, ctx, a3, a4);
    EndLocalPass(Pass_HBAO);
}

void Hooked_Tonemap(void* self, uint64_t a2) {
    static constexpr tracy::SourceLocationData s_loc{ "Tonemap", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("PostProcessSystem::drawTonemap");
    BeginLocalPass(Pass_Tonemap, &s_loc);
    g_hTonemap->call<void>(self, a2);
    EndLocalPass(Pass_Tonemap);
}

void Hooked_Resample(void* self, uint64_t a2, void* tex) {
    static constexpr tracy::SourceLocationData s_loc{ "Resample", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("drawRenderScaleResampleLanczos");
    BeginLocalPass(Pass_Resample, &s_loc);
    g_hResample->call<void>(self, a2, tex);
    EndLocalPass(Pass_Resample);
}

void Hooked_UiRender(void* self, uint64_t a2) {
    static constexpr tracy::SourceLocationData s_loc{ "Scaleform", __FUNCTION__, __FILE__, __LINE__, 0 };
    const int64_t t0 = QueryQpcNow();
    BeginLocalPass(Pass_Scaleform, &s_loc);
    {
        PROF_ZONE("UISystemRender::renderScreens");
        g_hUiRender->call<void>(self, a2);
    }
    EndLocalPass(Pass_Scaleform);
    AddSubsystemTicks(SubsystemId::Ui, QueryQpcNow() - t0);
}

#define DEFINE_PASS_MID(Id, Name)                                                                           \
    void OnBegin_##Id(SafetyHookContext&) {                                                                 \
        static constexpr tracy::SourceLocationData s_loc{ Name, __FUNCTION__, __FILE__, __LINE__, 0 };      \
        BeginLocalPass(Id, &s_loc);                                                                         \
    }                                                                                                       \
    void OnEnd_##Id(SafetyHookContext&) {                                                                   \
        EndLocalPass(Id);                                                                                   \
    }

DEFINE_PASS_MID(Pass_DynEnvShadow,  "DynEnvShadow")
DEFINE_PASS_MID(Pass_PlanarRefl,    "PlanarRefl")
DEFINE_PASS_MID(Pass_DynEnvmap,     "DynEnvmap")
DEFINE_PASS_MID(Pass_DynEnvGeom,    "DynEnvGeom")
DEFINE_PASS_MID(Pass_DynEnvSky,     "DynEnvSky")
DEFINE_PASS_MID(Pass_DynEnvMips,    "DynEnvMips")
DEFINE_PASS_MID(Pass_GBuffer,       "GBuffer")
DEFINE_PASS_MID(Pass_OutdoorShadow, "OutdoorShadow")
DEFINE_PASS_MID(Pass_SpotShadow,    "SpotShadow")
DEFINE_PASS_MID(Pass_DeferredLight, "DeferredLight")
DEFINE_PASS_MID(Pass_SpotLights,    "SpotLights")
DEFINE_PASS_MID(Pass_OutdoorLight,  "OutdoorLight")
DEFINE_PASS_MID(Pass_SSAO,          "SSAO")
DEFINE_PASS_MID(Pass_Sky,           "Sky")
DEFINE_PASS_MID(Pass_DoF,           "DoF")
DEFINE_PASS_MID(Pass_FinalPost,     "FinalPost")
DEFINE_PASS_MID(Pass_Bloom,         "Bloom")
DEFINE_PASS_MID(Pass_SMAA,          "SMAA")
DEFINE_PASS_MID(Pass_FXAA,          "FXAA")

#undef DEFINE_PASS_MID

} // namespace

void InstallGpuPassProbes() noexcept {
    int ok = 0;
    auto addInl = [&](ru::NoDestruct<SafetyHookInline>& slot, uintptr_t s, uintptr_t e, void* fn, const char* lbl) {
        if (InstallChainedInlineHook(slot, s, e, fn, lbl, true)) {
            ++ok;
        }
    };
    addInl(g_hWorldDraw,       0x1406D60A0ULL, 0x1406D60D9ULL, reinterpret_cast<void*>(&Hooked_WorldDraw),       "WorldRenderer::draw");
    addInl(g_hBuildDrawPasses, 0x1406ED890ULL, 0x1406F11C6ULL, reinterpret_cast<void*>(&Hooked_BuildDrawPasses), "WorldRenderer::buildDrawPasses");
    addInl(g_hDrawRootView,    0x1406DF0C0ULL, 0x1406E2B9CULL, reinterpret_cast<void*>(&Hooked_DrawRootView),    "WorldRenderer::drawRootView");
    addInl(g_hSkyEnvmap,       0x1406E3F00ULL, 0x1406E3F88ULL, reinterpret_cast<void*>(&Hooked_SkyEnvmap),       "SkyEnvmap::draw");
    addInl(g_hTiledLights,     0x1406DD740ULL, 0x1406DD7B4ULL, reinterpret_cast<void*>(&Hooked_TiledLights),     "LightRenderer::drawTiledLightsCs");
    addInl(g_hHbao,            0x1405C07E0ULL, 0x1405C0995ULL, reinterpret_cast<void*>(&Hooked_Hbao),            "HbaoSystem::drawHbao");
    addInl(g_hTonemap,         0x1405CE8B0ULL, 0x1405CF21AULL, reinterpret_cast<void*>(&Hooked_Tonemap),         "PostProcessSystem::drawTonemap");
    addInl(g_hResample,        0x1405C9690ULL, 0x1405C972FULL, reinterpret_cast<void*>(&Hooked_Resample),        "drawRenderScaleResampleLanczos");
    addInl(g_hUiRender,        0x1406691A0ULL, 0x14066937FULL, reinterpret_cast<void*>(&Hooked_UiRender),        "UISystemRender::renderScreens");

    constexpr uintptr_t kRootBegin  = 0x1406DF0C0ULL;
    constexpr uintptr_t kRootEnd    = 0x1406E2B9CULL;
    constexpr uintptr_t kLightBegin = 0x1406DAE50ULL;
    constexpr uintptr_t kLightEnd   = 0x1406DB1A6ULL;
    constexpr uintptr_t kPostBegin  = 0x1405C38C0ULL;
    constexpr uintptr_t kPostEnd    = 0x1405C5513ULL;
    constexpr uintptr_t kEnvLoopBegin = 0x1406D94D6ULL;
    constexpr uintptr_t kEnvLoopEnd   = 0x1406D9622ULL;
    constexpr uintptr_t kEnvMipsBegin = 0x1406D963AULL;
    constexpr uintptr_t kEnvMipsEnd   = 0x1406D96B8ULL;
    struct MidSpec {
        size_t                idx;
        uintptr_t             beg;
        uintptr_t             end;
        uintptr_t             funcBegin;
        uintptr_t             funcEnd;
        safetyhook::MidHookFn fnBeg;
        safetyhook::MidHookFn fnEnd;
        const char*           name;
    };
    const MidSpec specs[] = {
        {  0, 0x1406DF1E9ULL, 0x1406DF1EEULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_DynEnvShadow,  &OnEnd_Pass_DynEnvShadow,  "GPU:DynEnvShadow" },
        {  1, 0x1406DF1FFULL, 0x1406DF204ULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_PlanarRefl,    &OnEnd_Pass_PlanarRefl,    "GPU:PlanarRefl" },
        {  2, 0x1406DF215ULL, 0x1406DF21AULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_DynEnvmap,     &OnEnd_Pass_DynEnvmap,     "GPU:DynEnvmap" },
        {  3, 0x1406DFE35ULL, 0x1406DFE3AULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_OutdoorShadow, &OnEnd_Pass_OutdoorShadow, "GPU:OutdoorShadow" },
        {  4, 0x1406DFE46ULL, 0x1406DFE4BULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_SpotShadow,    &OnEnd_Pass_SpotShadow,    "GPU:SpotShadow" },
        {  5, 0x1406E02EFULL, 0x1406E02F4ULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_DeferredLight, &OnEnd_Pass_DeferredLight, "GPU:DeferredLight" },
        {  6, 0x1406E0180ULL, 0x1406E0185ULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_SSAO,          &OnEnd_Pass_SSAO,          "GPU:SSAO" },
        {  7, 0x1406E1B08ULL, 0x1406E1B0DULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_DoF,           &OnEnd_Pass_DoF,           "GPU:DoF" },
        {  8, 0x1406E1F79ULL, 0x1406E1F7EULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_FinalPost,     &OnEnd_Pass_FinalPost,     "GPU:FinalPost" },
        {  9, 0x1406E2541ULL, 0x1406E2546ULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_SMAA,          &OnEnd_Pass_SMAA,          "GPU:SMAA" },
        { 10, 0x1406E22AAULL, 0x1406E22AFULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_FXAA,          &OnEnd_Pass_FXAA,          "GPU:FXAA" },
        { 11, 0x1406DF39FULL, 0x1406DF460ULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_GBuffer,       &OnEnd_Pass_GBuffer,       "GPU:GBuffer" },
        { 12, 0x1406DB0C0ULL, 0x1406DB0C5ULL, kLightBegin, kLightEnd, &OnBegin_Pass_SpotLights,    &OnEnd_Pass_SpotLights,    "GPU:SpotLights" },
        { 13, 0x1406DB17FULL, 0x1406DB184ULL, kLightBegin, kLightEnd, &OnBegin_Pass_OutdoorLight,  &OnEnd_Pass_OutdoorLight,  "GPU:OutdoorLight" },
        { 14, 0x1406E0E33ULL, 0x1406E0E38ULL, kRootBegin,  kRootEnd,  &OnBegin_Pass_Sky,           &OnEnd_Pass_Sky,           "GPU:Sky" },
        { 15, 0x1405C4041ULL, 0x1405C4776ULL, kPostBegin,    kPostEnd,    &OnBegin_Pass_Bloom,      &OnEnd_Pass_Bloom,      "GPU:Bloom" },
        { 16, 0x1406D9503ULL, 0x1406D953CULL, kEnvLoopBegin, kEnvLoopEnd, &OnBegin_Pass_DynEnvGeom, &OnEnd_Pass_DynEnvGeom, "GPU:DynEnvGeom" },
        { 17, 0x1406D95F7ULL, 0x1406D95FCULL, kEnvLoopBegin, kEnvLoopEnd, &OnBegin_Pass_DynEnvSky,  &OnEnd_Pass_DynEnvSky,  "GPU:DynEnvSky" },
        { 18, 0x1406D96A3ULL, 0x1406D96A8ULL, kEnvMipsBegin, kEnvMipsEnd, &OnBegin_Pass_DynEnvMips, &OnEnd_Pass_DynEnvMips, "GPU:DynEnvMips" },
    };
    for (const MidSpec& sp : specs) {
        if (InstallChainedMidHook(g_midPairs[sp.idx].begin, sp.beg, sp.funcBegin, sp.funcEnd, sp.fnBeg, sp.name, true) &&
            InstallChainedMidHook(g_midPairs[sp.idx].end,   sp.end, sp.funcBegin, sp.funcEnd, sp.fnEnd, sp.name, true)) {
            ++ok;
        }
    }

    ru::log::Info("Profiler: installed %d GPU pass probe(s).", ok);
}

void OnGpuFrameBegin(void* swapChainPtr) noexcept {
    GpuCallGuard guard;
    if (!guard.entered || !EnsureGpuContext(swapChainPtr)) {
        return;
    }
    ResolveOldestSlot();
    PollMemoryStats(swapChainPtr);

    FrameQuerySlot& s = g_slots[g_writeSlot];
    s.passBegMask = 0;
    s.issued      = false;
    for (size_t k = 0; k < GpuPass_Count; ++k) {
        s.localSpans[k].spanCount = 0u;
        s.localSpans[k].inSpan    = false;
    }
    for (size_t k = 0; k < kMvPassKindCount; ++k) {
        s.mvSpans[k].spanCount = 0u;
        s.mvSpans[k].inSpan    = false;
    }
    for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
        s.temporalSpans[k].spanCount = 0u;
        s.temporalSpans[k].inSpan    = false;
    }
    for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
        s.envmapSpans[k].spanCount = 0u;
        s.envmapSpans[k].inSpan    = false;
    }
    if (s.disjoint != nullptr && s.begin != nullptr) {
        g_gpuCtx->Begin(s.disjoint);
        g_gpuCtx->End(s.begin);
        g_inFrame = true;
    }
}

void OnGpuFrameEnd(void* swapChainPtr) noexcept {
    GpuCallGuard guard;
    if (!guard.entered || !g_inFrame || !EnsureGpuContext(swapChainPtr)) {
        return;
    }
    ResetMidZones();
    FrameQuerySlot& s = g_slots[g_writeSlot];
    for (size_t k = 0; k < GpuPass_Count; ++k) {
        s.localSpans[k].inSpan = false;
    }
    for (size_t k = 0; k < kMvPassKindCount; ++k) {
        s.mvSpans[k].inSpan = false;
    }
    for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
        s.temporalSpans[k].inSpan = false;
    }
    for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
        s.envmapSpans[k].inSpan = false;
    }
    if (s.disjoint != nullptr && s.end != nullptr) {
        g_gpuCtx->End(s.end);
        g_gpuCtx->End(s.disjoint);
        s.issued = true;
    }
    g_inFrame   = false;
    g_writeSlot = (g_writeSlot + 1u) % kQuerySlots;

    if (g_tracyD3d != nullptr && tracy::IsProfilerStarted()) {
        TracyD3D11Collect(g_tracyD3d);
    }
}

void OnMvGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    if (passKind >= kMvPassKindCount) {
        return;
    }
    static constexpr tracy::SourceLocationData kMvLocs[kMvPassKindCount] = {
        { "MV_Camera",    __FUNCTION__, __FILE__, __LINE__, 0 },
        { "MV_Dynamic",   __FUNCTION__, __FILE__, __LINE__, 0 },
        { "ReactiveMask", __FUNCTION__, __FILE__, __LINE__, 0 },
        { "MotionBlur",   __FUNCTION__, __FILE__, __LINE__, 0 },
    };
    static constexpr LocalGpuPassId kMvIds[kMvPassKindCount] = {
        Pass_MvCamera,
        Pass_MvDynamic,
        Pass_ReactiveMask,
        Pass_MotionBlur,
    };

    GpuCallGuard guard;
    if (!guard.entered || !g_inFrame || g_gpuCtx == nullptr ||
        g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    if (d3dCtx != nullptr && d3dCtx != g_gpuCtx) {
        return;
    }

    const size_t localId = static_cast<size_t>(kMvIds[passKind]);
    FrameQuerySlot& s = g_slots[g_writeSlot];
    MvSpanQueries& mq = s.mvSpans[passKind];

    if (begin) {
        if (!mq.inSpan && mq.spanCount < kMaxMvSpans) {
            ID3D11Query* q = mq.begin[mq.spanCount];
            if (q != nullptr) {
                g_gpuCtx->End(q);
                mq.inSpan = true;
            }
        }
        if (g_tracyD3d != nullptr && !g_midZones[localId].active && tracy::IsProfilerStarted()) {
            new (g_midZones[localId].storage) tracy::D3D11ZoneScope(g_tracyD3d, &kMvLocs[passKind], true);
            g_midZones[localId].active = true;
        }
    } else {
        if (g_midZones[localId].active) {
            reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[localId].storage)->~D3D11ZoneScope();
            g_midZones[localId].active = false;
        }
        if (mq.inSpan && mq.spanCount < kMaxMvSpans) {
            ID3D11Query* q = mq.end[mq.spanCount];
            if (q != nullptr) {
                g_gpuCtx->End(q);
                ++mq.spanCount;
            }
            mq.inSpan = false;
        }
    }
}

MvGpuTimings GetMvGpuTimings() noexcept {
    AcquireSRWLockShared(&g_mvTimingsLock);
    const MvGpuTimings out = g_mvTimings;
    ReleaseSRWLockShared(&g_mvTimingsLock);
    return out;
}

void OnTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    if (passKind >= kTemporalPassKindCount) {
        return;
    }
    static constexpr tracy::SourceLocationData kTemporalLocs[kTemporalPassKindCount] = {
        { "FSR1_EASU", __FUNCTION__, __FILE__, __LINE__, 0 },
        { "FSR3",      __FUNCTION__, __FILE__, __LINE__, 0 },
        { "FSR4",      __FUNCTION__, __FILE__, __LINE__, 0 },
    };
    static constexpr LocalGpuPassId kTemporalIds[kTemporalPassKindCount] = {
        Pass_Fsr1Easu,
        Pass_Fsr3,
        Pass_Fsr4,
    };

    GpuCallGuard guard;
    if (!guard.entered || !g_inFrame || g_gpuCtx == nullptr ||
        g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    if (d3dCtx != nullptr && d3dCtx != g_gpuCtx) {
        return;
    }

    const size_t localId = static_cast<size_t>(kTemporalIds[passKind]);
    FrameQuerySlot& s = g_slots[g_writeSlot];
    MvSpanQueries& tq = s.temporalSpans[passKind];

    if (begin) {
        if (!tq.inSpan && tq.spanCount < kMaxMvSpans) {
            ID3D11Query* q = tq.begin[tq.spanCount];
            if (q != nullptr) {
                g_gpuCtx->End(q);
                tq.inSpan = true;
            }
        }
        if (g_tracyD3d != nullptr && !g_midZones[localId].active && tracy::IsProfilerStarted()) {
            new (g_midZones[localId].storage) tracy::D3D11ZoneScope(g_tracyD3d, &kTemporalLocs[passKind], true);
            g_midZones[localId].active = true;
        }
    } else {
        if (g_midZones[localId].active) {
            reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[localId].storage)->~D3D11ZoneScope();
            g_midZones[localId].active = false;
        }
        if (tq.inSpan && tq.spanCount < kMaxMvSpans) {
            ID3D11Query* q = tq.end[tq.spanCount];
            if (q != nullptr) {
                g_gpuCtx->End(q);
                ++tq.spanCount;
            }
            tq.inSpan = false;
        }
    }
}

TemporalGpuTimings GetTemporalGpuTimings() noexcept {
    AcquireSRWLockShared(&g_temporalTimingsLock);
    const TemporalGpuTimings out = g_temporalTimings;
    ReleaseSRWLockShared(&g_temporalTimingsLock);
    return out;
}

void OnEnvmapGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    if (passKind == 2u) {
        static constexpr tracy::SourceLocationData s_spdMipsLoc{ "DynEnvMips", __FUNCTION__, __FILE__, __LINE__, 0 };
        if (d3dCtx != nullptr) {
            GpuCallGuard guard;
            if (!guard.entered || g_gpuCtx == nullptr || d3dCtx != g_gpuCtx) {
                return;
            }
        }
        if (begin) {
            BeginLocalPass(Pass_DynEnvMips, &s_spdMipsLoc);
        } else {
            EndLocalPass(Pass_DynEnvMips);
        }
        return;
    }
    if (passKind >= kEnvmapPassKindCount) {
        return;
    }
    static constexpr tracy::SourceLocationData kEnvmapLocs[kEnvmapPassKindCount] = {
        { "EnvCopy",   __FUNCTION__, __FILE__, __LINE__, 0 },
        { "EnvReproj", __FUNCTION__, __FILE__, __LINE__, 0 },
    };
    static constexpr LocalGpuPassId kEnvmapIds[kEnvmapPassKindCount] = {
        Pass_EnvCopy,
        Pass_EnvReproj,
    };

    GpuCallGuard guard;
    if (!guard.entered || !g_inFrame || g_gpuCtx == nullptr ||
        g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    if (d3dCtx != nullptr && d3dCtx != g_gpuCtx) {
        return;
    }

    const size_t localId = static_cast<size_t>(kEnvmapIds[passKind]);
    FrameQuerySlot& s = g_slots[g_writeSlot];
    MvSpanQueries& eq = s.envmapSpans[passKind];

    if (begin) {
        if (!eq.inSpan && eq.spanCount < kMaxMvSpans) {
            ID3D11Query* q = eq.begin[eq.spanCount];
            if (q != nullptr) {
                g_gpuCtx->End(q);
                eq.inSpan = true;
            }
        }
        if (g_tracyD3d != nullptr && !g_midZones[localId].active && tracy::IsProfilerStarted()) {
            new (g_midZones[localId].storage) tracy::D3D11ZoneScope(g_tracyD3d, &kEnvmapLocs[passKind], true);
            g_midZones[localId].active = true;
        }
    } else {
        if (g_midZones[localId].active) {
            reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[localId].storage)->~D3D11ZoneScope();
            g_midZones[localId].active = false;
        }
        if (eq.inSpan && eq.spanCount < kMaxMvSpans) {
            ID3D11Query* q = eq.end[eq.spanCount];
            if (q != nullptr) {
                g_gpuCtx->End(q);
                ++eq.spanCount;
            }
            eq.inSpan = false;
        }
    }
}

EnvmapGpuTimings GetEnvmapGpuTimings() noexcept {
    AcquireSRWLockShared(&g_envmapTimingsLock);
    const EnvmapGpuTimings out = g_envmapTimings;
    ReleaseSRWLockShared(&g_envmapTimingsLock);
    return out;
}

GpuPassTimings GetGpuPassTimings() noexcept {
    AcquireSRWLockShared(&g_passTimingsLock);
    const GpuPassTimings out = g_passTimings;
    ReleaseSRWLockShared(&g_passTimingsLock);
    return out;
}

void ShutdownGpuProfiler() noexcept {
    g_gpuShuttingDown.store(true, std::memory_order_seq_cst);
    const uint32_t prevOwnerTid = g_gpuOwnerTid.exchange(0, std::memory_order_seq_cst);
    const bool onOwnerThread = (prevOwnerTid != 0u && GetCurrentThreadId() == prevOwnerTid);

    AcquireSRWLockExclusive(&g_gpuLock);
    while (g_gpuActiveCalls.load(std::memory_order_acquire) != 0u) {
        ReleaseSRWLockExclusive(&g_gpuLock);
        SwitchToThread();
        AcquireSRWLockExclusive(&g_gpuLock);
    }

    if (onOwnerThread) {
        ResetMidZones();
    } else {
        // Avoid calling ID3D11DeviceContext::End from a non-owner thread during teardown.
        for (size_t i = 0; i < Pass_Count; ++i) {
            g_midZones[i].active = false;
        }
    }
    if (g_tracyD3d != nullptr) {
        if (!onOwnerThread) {
            g_tracyD3d->AbandonContext();
        }
        TracyD3D11Destroy(g_tracyD3d);
        g_tracyD3d = nullptr;
    }
    for (size_t i = 0; i < kQuerySlots; ++i) {
        SafeRelease(g_slots[i].disjoint);
        SafeRelease(g_slots[i].begin);
        SafeRelease(g_slots[i].end);
        g_slots[i].issued      = false;
        g_slots[i].passBegMask = 0;
        for (size_t k = 0; k < GpuPass_Count; ++k) {
            for (size_t j = 0; j < kMaxLocalSpans; ++j) {
                SafeRelease(g_slots[i].localSpans[k].begin[j]);
                SafeRelease(g_slots[i].localSpans[k].end[j]);
            }
            g_slots[i].localSpans[k].spanCount = 0u;
            g_slots[i].localSpans[k].inSpan    = false;
        }
        for (size_t k = 0; k < kMvPassKindCount; ++k) {
            for (size_t j = 0; j < kMaxMvSpans; ++j) {
                SafeRelease(g_slots[i].mvSpans[k].begin[j]);
                SafeRelease(g_slots[i].mvSpans[k].end[j]);
            }
            g_slots[i].mvSpans[k].spanCount = 0u;
            g_slots[i].mvSpans[k].inSpan    = false;
        }
        for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
            for (size_t j = 0; j < kMaxMvSpans; ++j) {
                SafeRelease(g_slots[i].temporalSpans[k].begin[j]);
                SafeRelease(g_slots[i].temporalSpans[k].end[j]);
            }
            g_slots[i].temporalSpans[k].spanCount = 0u;
            g_slots[i].temporalSpans[k].inSpan    = false;
        }
        for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
            for (size_t j = 0; j < kMaxMvSpans; ++j) {
                SafeRelease(g_slots[i].envmapSpans[k].begin[j]);
                SafeRelease(g_slots[i].envmapSpans[k].end[j]);
            }
            g_slots[i].envmapSpans[k].spanCount = 0u;
            g_slots[i].envmapSpans[k].inSpan    = false;
        }
    }
    AcquireSRWLockExclusive(&g_passTimingsLock);
    g_passTimings = GpuPassTimings{};
    ReleaseSRWLockExclusive(&g_passTimingsLock);
    AcquireSRWLockExclusive(&g_mvTimingsLock);
    g_mvTimings = MvGpuTimings{};
    ReleaseSRWLockExclusive(&g_mvTimingsLock);
    AcquireSRWLockExclusive(&g_temporalTimingsLock);
    g_temporalTimings = TemporalGpuTimings{};
    ReleaseSRWLockExclusive(&g_temporalTimingsLock);
    AcquireSRWLockExclusive(&g_envmapTimingsLock);
    g_envmapTimings = EnvmapGpuTimings{};
    ReleaseSRWLockExclusive(&g_envmapTimingsLock);
    SafeRelease(g_gpuCtx);
    SafeRelease(g_gpuDev);
    g_inFrame = false;

    ReleaseSRWLockExclusive(&g_gpuLock);
}

} // namespace ru::profiler
