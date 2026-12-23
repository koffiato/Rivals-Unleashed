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

constexpr size_t kQuerySlots = 4u;
constexpr size_t kMaxLocalPasses = 16u;

enum LocalGpuPassId : size_t {
    Pass_DynEnvShadow = 0,
    Pass_PlanarRefl,
    Pass_DynEnvmap,
    Pass_OutdoorShadow,
    Pass_SpotShadow,
    Pass_DeferredLight,
    Pass_TiledLights,
    Pass_SSAO,
    Pass_HBAO,
    Pass_MotionBlur,
    Pass_DoF,
    Pass_FinalPost,
    Pass_Tonemap,
    Pass_SMAA,
    Pass_FXAA,
    Pass_Scaleform,
    Pass_Count
};
static_assert(Pass_Count <= kMaxLocalPasses);

struct FrameQuerySlot {
    ID3D11Query* disjoint    = nullptr;
    ID3D11Query* begin       = nullptr;
    ID3D11Query* end         = nullptr;
    ID3D11Query* passBeg[Pass_Count]{};
    ID3D11Query* passEnd[Pass_Count]{};
    uint32_t     passBegMask = 0;
    uint32_t     passMask    = 0;
    bool         issued      = false;
};

TracyD3D11Ctx         g_tracyD3d = nullptr;
ID3D11Device*         g_gpuDev   = nullptr;
ID3D11DeviceContext*  g_gpuCtx   = nullptr;
std::atomic<bool>     g_gpuShuttingDown{false};
std::atomic<uint32_t> g_gpuOwnerTid{0};
std::atomic<uint32_t> g_gpuActiveCalls{0};
SRWLOCK               g_gpuLock = SRWLOCK_INIT;

FrameQuerySlot g_slots[kQuerySlots]{};
size_t         g_writeSlot = 0;
bool           g_inFrame   = false;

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
    const uint32_t bit = (1u << static_cast<uint32_t>(id));
    FrameQuerySlot& s = g_slots[g_writeSlot];
    if (s.passBeg[id] != nullptr && g_gpuCtx != nullptr) {
        g_gpuCtx->End(s.passBeg[id]);
    }
    s.passBegMask |= bit;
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
    const uint32_t bit = (1u << static_cast<uint32_t>(id));
    FrameQuerySlot& s = g_slots[g_writeSlot];
    if ((s.passBegMask & bit) == 0u) {
        return;
    }
    s.passBegMask &= ~bit;
    if (s.passBeg[id] != nullptr && s.passEnd[id] != nullptr && g_gpuCtx != nullptr) {
        g_gpuCtx->End(s.passEnd[id]);
        s.passMask |= bit;
    }
    if (g_midZones[id].active) {
        reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[id].storage)->~D3D11ZoneScope();
        g_midZones[id].active = false;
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
        for (size_t p = 0; p < Pass_Count; ++p) {
            dev->CreateQuery(&td, &g_slots[i].passBeg[p]);
            dev->CreateQuery(&td, &g_slots[i].passEnd[p]);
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
        s.passMask    = 0;
        return;
    }
    UINT64 t0 = 0, t1 = 0;
    if (g_gpuCtx->GetData(s.begin, &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        g_gpuCtx->GetData(s.end, &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        return;
    }

    const double invFreqMs = 1000.0 / static_cast<double>(dj.Frequency);
    const double frameGpuMs = (t1 >= t0) ? (static_cast<double>(t1 - t0) * invFreqMs) : 0.0;

    SetLastGpuFrame(frameGpuMs, true);
    s.issued      = false;
    s.passBegMask = 0;
    s.passMask    = 0;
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

// Paired mid-hook slots inside WorldRenderer::drawRootView.
struct PassMidPair {
    ru::NoDestruct<SafetyHookMid> begin{};
    ru::NoDestruct<SafetyHookMid> end{};
};
PassMidPair g_midPairs[12]{};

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
    PROF_ZONE("SkyEnvmap::draw");
    g_hSkyEnvmap->call<void>(self, renderCtx, a3);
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
    PROF_ZONE("drawRenderScaleResampleLanczos");
    g_hResample->call<void>(self, a2, tex);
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
DEFINE_PASS_MID(Pass_OutdoorShadow, "OutdoorShadow")
DEFINE_PASS_MID(Pass_SpotShadow,    "SpotShadow")
DEFINE_PASS_MID(Pass_DeferredLight, "DeferredLight")
DEFINE_PASS_MID(Pass_SSAO,          "SSAO")
DEFINE_PASS_MID(Pass_MotionBlur,    "MotionBlur")
DEFINE_PASS_MID(Pass_DoF,           "DoF")
DEFINE_PASS_MID(Pass_FinalPost,     "FinalPost")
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

    constexpr uintptr_t kRootBegin = 0x1406DF0C0ULL;
    constexpr uintptr_t kRootEnd   = 0x1406E2B9CULL;
    struct MidSpec {
        size_t                idx;
        uintptr_t             beg;
        uintptr_t             end;
        safetyhook::MidHookFn fnBeg;
        safetyhook::MidHookFn fnEnd;
        const char*           name;
    };
    const MidSpec specs[] = {
        {  0, 0x1406DF1E9ULL, 0x1406DF1EEULL, &OnBegin_Pass_DynEnvShadow,  &OnEnd_Pass_DynEnvShadow,  "GPU:DynEnvShadow" },
        {  1, 0x1406DF1FFULL, 0x1406DF204ULL, &OnBegin_Pass_PlanarRefl,    &OnEnd_Pass_PlanarRefl,    "GPU:PlanarRefl" },
        {  2, 0x1406DF215ULL, 0x1406DF21AULL, &OnBegin_Pass_DynEnvmap,     &OnEnd_Pass_DynEnvmap,     "GPU:DynEnvmap" },
        {  3, 0x1406DFE35ULL, 0x1406DFE3AULL, &OnBegin_Pass_OutdoorShadow, &OnEnd_Pass_OutdoorShadow, "GPU:OutdoorShadow" },
        {  4, 0x1406DFE46ULL, 0x1406DFE4BULL, &OnBegin_Pass_SpotShadow,    &OnEnd_Pass_SpotShadow,    "GPU:SpotShadow" },
        {  5, 0x1406E02EFULL, 0x1406E02F4ULL, &OnBegin_Pass_DeferredLight, &OnEnd_Pass_DeferredLight, "GPU:DeferredLight" },
        {  6, 0x1406E0180ULL, 0x1406E0185ULL, &OnBegin_Pass_SSAO,          &OnEnd_Pass_SSAO,          "GPU:SSAO" },
        {  7, 0x1406E1869ULL, 0x1406E186EULL, &OnBegin_Pass_MotionBlur,    &OnEnd_Pass_MotionBlur,    "GPU:MotionBlur" },
        {  8, 0x1406E1B08ULL, 0x1406E1B0DULL, &OnBegin_Pass_DoF,           &OnEnd_Pass_DoF,           "GPU:DoF" },
        {  9, 0x1406E1F79ULL, 0x1406E1F7EULL, &OnBegin_Pass_FinalPost,     &OnEnd_Pass_FinalPost,     "GPU:FinalPost" },
        { 10, 0x1406E2541ULL, 0x1406E2546ULL, &OnBegin_Pass_SMAA,          &OnEnd_Pass_SMAA,          "GPU:SMAA" },
        { 11, 0x1406E22AAULL, 0x1406E22AFULL, &OnBegin_Pass_FXAA,          &OnEnd_Pass_FXAA,          "GPU:FXAA" },
    };
    for (const MidSpec& sp : specs) {
        if (InstallChainedMidHook(g_midPairs[sp.idx].begin, sp.beg, kRootBegin, kRootEnd, sp.fnBeg, sp.name, true) &&
            InstallChainedMidHook(g_midPairs[sp.idx].end,   sp.end, kRootBegin, kRootEnd, sp.fnEnd, sp.name, true)) {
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
    s.passMask    = 0;
    s.issued      = false;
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

void ShutdownGpuProfiler() noexcept {
    g_gpuShuttingDown.store(true, std::memory_order_seq_cst);
    g_gpuOwnerTid.store(0, std::memory_order_seq_cst);

    AcquireSRWLockExclusive(&g_gpuLock);
    while (g_gpuActiveCalls.load(std::memory_order_acquire) != 0u) {
        ReleaseSRWLockExclusive(&g_gpuLock);
        SwitchToThread();
        AcquireSRWLockExclusive(&g_gpuLock);
    }

    ResetMidZones();
    if (g_tracyD3d != nullptr) {
        TracyD3D11Destroy(g_tracyD3d);
        g_tracyD3d = nullptr;
    }
    for (size_t i = 0; i < kQuerySlots; ++i) {
        SafeRelease(g_slots[i].disjoint);
        SafeRelease(g_slots[i].begin);
        SafeRelease(g_slots[i].end);
        for (size_t p = 0; p < Pass_Count; ++p) {
            SafeRelease(g_slots[i].passBeg[p]);
            SafeRelease(g_slots[i].passEnd[p]);
        }
        g_slots[i].issued      = false;
        g_slots[i].passBegMask = 0;
        g_slots[i].passMask    = 0;
    }
    SafeRelease(g_gpuCtx);
    SafeRelease(g_gpuDev);
    g_inFrame = false;

    ReleaseSRWLockExclusive(&g_gpuLock);
}

} // namespace ru::profiler
