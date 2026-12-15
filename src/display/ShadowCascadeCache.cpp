// SPDX-License-Identifier: MIT
#include "display/ShadowCascadeCache.h"

#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "photomode/PhotoMode.h"

#include <d3d11.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, .pdata Ranges & Signatures
// ============================================================================

// WorldRenderer::buildDrawPasses (.pdata 0x1406ED890..0x1406F11C6):
// CSM loop runs r15d = 0 .. [r13 + 0x21370] - 1, where:
//   r13          = WorldRendererView*
//   [rsp + 0x78] = WorldRenderer*
//   [rsp + 0x70] = WorldDrawLists*
//   rcx          = WorldRenderSettings*
//   [rbp - 0x50] = viewLoopIdx (0 = primary camera view)
// Jumping to 0x1406F0442 skips both worldOutdoorShadow[slice] and worldOutdoorTransShadow[slice]
// CPU culling and draw-list construction, leaving drawLists[0x108 + slice*8] == nullptr.
constexpr uintptr_t kAddrBuildDrawPassesBegin       = 0x1406ED890ULL;
constexpr uintptr_t kAddrBuildDrawPassesEnd         = 0x1406F11C6ULL;
constexpr uintptr_t kAddrBuildDrawPassesCsmMid      = 0x1406F006DULL;
constexpr uintptr_t kAddrBuildDrawPassesCsmSkip     = 0x1406F0442ULL;
constexpr uint8_t kSigBuildDrawPassesCsmMid[16]     = {
    0x80, 0xB9, 0x00, 0x01, 0x00, 0x00, 0x00, // cmp byte ptr [rcx + 0x100], 0
    0x0F, 0x84, 0xC8, 0x03, 0x00, 0x00,       // je 0x1406F0442
    0x80, 0xB9, 0x79,                         // cmp byte ptr [rcx + 0x279], ...
};

// WorldRenderer::drawOutdoorShadowmaps (entry .pdata 0x1406D6D10..0x1406D6DA1,
// loop body .pdata 0x1406D6DA1..0x1406D7011):
//   void __fastcall drawOutdoorShadowmaps(WorldRenderer* wr, Dx11RenderContext* renderCtx,
//       WorldRendererView* view, void* lightParams, void* drawLists);
// Loop runs r15d = sliceCount - 1 down to 0 with:
//   rdi = WorldRenderer*, rbx = Dx11RenderContext*, rbp = WorldRendererView*,
//   r14 = &drawLists[0x108 + slice*8].
constexpr uintptr_t kAddrDrawOutdoorShadowsEntry    = 0x1406D6D10ULL;
constexpr uintptr_t kAddrDrawOutdoorShadowsEntryEnd = 0x1406D6DA1ULL;
constexpr uintptr_t kAddrDrawOutdoorShadowsLoopBeg  = 0x1406D6DA1ULL;
constexpr uintptr_t kAddrDrawOutdoorShadowsLoopEnd  = 0x1406D7011ULL;

constexpr uintptr_t kAddrDrawShadowsLoopHead        = 0x1406D6E00ULL;
constexpr uintptr_t kAddrDrawShadowsBindAccum       = 0x1406D6F13ULL;
constexpr uintptr_t kAddrDrawShadowsPostRender      = 0x1406D6EB9ULL;
constexpr uintptr_t kAddrDrawShadowsPreAccum        = 0x1406D6F55ULL;
constexpr uintptr_t kAddrDrawShadowsPostAccum       = 0x1406D6F9EULL;

constexpr uint8_t kSigDrawOutdoorShadowsEntry[16]   = {
    0x4C, 0x89, 0x4C, 0x24, 0x20,       // mov [rsp+0x20], r9
    0x53, 0x55, 0x56, 0x57, 0x41, 0x57, // push rbx..r15
    0x48, 0x81, 0xEC, 0xB0, 0x00,       // sub rsp, 0xb0
};
constexpr uint8_t kSigDrawShadowsLoopHead[16]       = {
    0x48, 0x8B, 0x87, 0xC8, 0x00, 0x00, 0x00, // mov rax, [rdi + 0xc8]
    0x48, 0x8B, 0xCB,                         // mov rcx, rbx
    0x80, 0xB8, 0xF7, 0x00, 0x00, 0x00,       // cmp byte ptr [rax + 0xf7], 0
};
constexpr uint8_t kSigDrawShadowsPostRender[16]     = {
    0x48, 0x8B, 0x87, 0xC8, 0x00, 0x00, 0x00, // mov rax, [rdi + 0xc8]
    0x80, 0xB8, 0xF7, 0x00, 0x00, 0x00, 0x00, // cmp byte ptr [rax + 0xf7], 0
    0x0F, 0x84,                               // je 0x1406d6fe4
};
constexpr uint8_t kSigDrawShadowsPreAccum[16]       = {
    0x48, 0x8B, 0x85, 0xC0, 0x02, 0x00, 0x00, // mov rax, [rbp + 0x2c0]
    0x48, 0x89, 0x44, 0x24, 0x50,             // mov [rsp + 0x50], rax
    0x48, 0x8B, 0x85, 0x90,                   // mov rax, [rbp + 0x290]
};
constexpr uint8_t kSigDrawShadowsPostAccum[16]      = {
    0x48, 0x8B, 0xB7, 0xD8, 0x00, 0x00, 0x00, // mov rsi, [rdi + 0xd8]
    0x48, 0x3B, 0xB7, 0xE0, 0x00, 0x00, 0x00, // cmp rsi, [rdi + 0xe0]
    0x74, 0x2E,                               // je 0x1406d6fdc
};

// Verified Frostbite struct offsets:
constexpr uintptr_t kOffWrSettings                  = 0x00C8ULL; // WorldRenderSettings*
constexpr uintptr_t kOffWrLightRenderer             = 0x0160ULL; // LightRenderer*

constexpr uintptr_t kOffWrsShadowRes                = 0x0050ULL; // uint32 ShadowmapResolution
constexpr uintptr_t kOffWrsShadowSliceCount         = 0x005CULL; // uint32 ShadowmapSliceCount
constexpr uintptr_t kOffWrsShadowViewDistance       = 0x0068ULL; // float  ShadowmapViewDistance
constexpr uintptr_t kOffWrsTransShadowEnable        = 0x00F1ULL; // bool   TransparencyShadowmapsEnable
constexpr uintptr_t kOffWrsSingleShadowmapEnable    = 0x00F7ULL; // bool   ShadowmapAccumEnable / SingleShadowmap
constexpr uintptr_t kOffWrsDxShadow16BitEnable      = 0x00FDULL; // bool   DxShadowmap16BitEnable
constexpr uintptr_t kOffWrsGenerateShadowmaps       = 0x0100ULL; // bool   GenerateShadowmapsEnable

constexpr uintptr_t kOffViewShadowTex               = 0x0290ULL; // Dx11Texture* shared depth shadowmap
constexpr uintptr_t kOffViewTransShadowTex          = 0x02C0ULL; // Dx11Texture* shared trans shadowmap
constexpr uintptr_t kOffViewMainCamPos              = 0x0600ULL; // float3 (view+0x570 WorldView + 0x60 RenderView + 0x30 trans)
constexpr uintptr_t kOffViewShadowSliceCount        = 0x21370ULL; // uint32
constexpr uintptr_t kOffViewSunDir                  = 0x31430ULL; // float3 sun direction

constexpr uintptr_t kOffLightRendererViewBase       = 0x02D0ULL; // LightViewInfo* at +0x2D0 + viewIdx * 0xD0
constexpr uintptr_t kOffLightRendererViewStride     = 0x00D0ULL;
constexpr uintptr_t kOffLightViewSliceBase          = 0x1450ULL; // stride 0x60: +0x00 WorldShadowSlice*, +0x10 float[16] worldToShadow
constexpr uintptr_t kOffLightViewSliceStride        = 0x0060ULL;
constexpr uintptr_t kOffLightViewSliceMatrix        = 0x0010ULL;

constexpr uintptr_t kOffShadowSliceRenderView       = 0x04F0ULL; // RenderView copy used by LightRenderer::drawShadowAccumSlice
constexpr size_t    kSizeShadowSliceRenderView      = 0x0490ULL; // 0x4F0..0x980 (transform, frustum planes, +0x55C..+0x56C box dims)
constexpr uintptr_t kOffShadowSliceBoxWidth         = 0x0568ULL; // float ortho frustum width (meters)

constexpr uintptr_t kOffDrawListsOutdoorShadow      = 0x0108ULL; // void* drawLists[0x108 + slice*8]

constexpr uintptr_t kOffDx11CtxD3dContext           = 0x01C0ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxPsTexCache           = 0x08E0ULL; // Dx11Texture* psTexCache[16]
constexpr uint32_t  kDx11CtxPsTexCacheSlots         = 16u;

constexpr uintptr_t kOffDx11TexD3dResource          = 0x0098ULL; // ID3D11Texture2D*
constexpr uintptr_t kOffDx11TexSrvLinear            = 0x00A8ULL; // ID3D11ShaderResourceView*
constexpr uintptr_t kOffDx11TexSrvPrimary           = 0x00B0ULL; // ID3D11ShaderResourceView* (read by Dx11RenderContext::setTexture)

constexpr uint32_t kMaxSlices                       = 4u;
constexpr uint32_t kMinCachedSlice                  = 2u; // Only cache far cascades C2 & C3 (C0/C1 always render every frame)
constexpr uint32_t kMinShadowDim                    = 128u;
constexpr uint32_t kMaxShadowDim                    = 8192u;
constexpr uint32_t kBuildRingSize                   = 16u;

// ============================================================================
// Persistent Cache & Active-Call State
// ============================================================================

struct CachedSliceSlot {
    bool                       valid            = false;
    uint32_t                   width            = 0u;
    uint32_t                   height           = 0u;
    DXGI_FORMAT                texFormat        = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT                srvFormat        = DXGI_FORMAT_UNKNOWN;
    uint32_t                   sliceCount       = 0u;
    bool                       transEnable      = false;
    bool                       is16Bit          = false;
    float                      viewDistance     = 0.0f;
    float                      boxWidthM        = 150.0f;
    float                      lastSunDir[3]    = {0.0f, 0.0f, 0.0f};
    float                      lastCamPos[3]    = {0.0f, 0.0f, 0.0f};
    uint64_t                   lastRefreshFrame = 0u;

    ID3D11Texture2D*           depthTex         = nullptr;
    ID3D11ShaderResourceView*  depthSrv         = nullptr;

    bool                       hasTransSnapshot = false;
    uint32_t                   transWidth       = 0u;
    uint32_t                   transHeight      = 0u;
    DXGI_FORMAT                transTexFormat   = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT                transSrvFormat   = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D*           transTex         = nullptr;
    ID3D11ShaderResourceView*  transSrv         = nullptr;

    std::array<float, 16>      worldToShadow{};
    std::array<uint8_t, kSizeShadowSliceRenderView> renderViewBytes{};
};

struct BuildScheduleEntry {
    uintptr_t drawListsAddr = 0u;
    uint32_t  skipMask      = 0u;
    uint32_t  sliceCount    = 0u;
};

struct ActiveShadowCallState {
    bool                       active            = false;
    uintptr_t                  worldRenderer     = 0u;
    uintptr_t                  renderCtx         = 0u;
    uintptr_t                  view              = 0u;
    uintptr_t                  lightView         = 0u;
    uint32_t                   sliceCount        = 0u;
    uint32_t                   skipMask          = 0u;
    uint32_t                   refreshMask       = 0u;
    bool                       transEnable       = false;
    bool                       is16Bit           = false;
    float                      viewDistance      = 0.0f;
    float                      sunDir[3]         = {0.0f, 0.0f, 0.0f};
    float                      camPos[3]         = {0.0f, 0.0f, 0.0f};

    // Saved live cascade matrices & RenderViews restored on drawOutdoorShadowmaps exit:
    uint32_t                   swappedGeoMask    = 0u;
    uintptr_t                  sliceObjAddr[kMaxSlices]{};
    std::array<float, 16>      savedMatrix[kMaxSlices]{};
    std::array<uint8_t, kSizeShadowSliceRenderView> savedRenderView[kMaxSlices]{};

    // AddRef'd cached SRVs pinned alive for the duration of this drawOutdoorShadowmaps call:
    ID3D11ShaderResourceView*  pinnedDepthSrv[kMaxSlices]{};
    ID3D11ShaderResourceView*  pinnedTransSrv[kMaxSlices]{};

    // Per-slice SRV swap state across LightRenderer::drawShadowAccumSlice:
    bool                       srvSwapped        = false;
    uintptr_t                  swappedDepthTexObj = 0u;
    void*                      origDepthSrvA8    = nullptr;
    void*                      origDepthSrvB0    = nullptr;
    uintptr_t                  swappedTransTexObj = 0u;
    void*                      origTransSrvA8    = nullptr;
    void*                      origTransSrvB0    = nullptr;
};

template <typename T>
void SafeRelease(T*& ptr) noexcept {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

void ReleaseSlotTexturesLocked(CachedSliceSlot& slot) noexcept {
    SafeRelease(slot.depthSrv);
    SafeRelease(slot.depthTex);
    SafeRelease(slot.transSrv);
    SafeRelease(slot.transTex);
    slot.valid            = false;
    slot.hasTransSnapshot = false;
    slot.width            = 0u;
    slot.height           = 0u;
    slot.texFormat        = DXGI_FORMAT_UNKNOWN;
    slot.srvFormat        = DXGI_FORMAT_UNKNOWN;
    slot.transWidth       = 0u;
    slot.transHeight      = 0u;
    slot.transTexFormat   = DXGI_FORMAT_UNKNOWN;
    slot.transSrvFormat   = DXGI_FORMAT_UNKNOWN;
}

SRWLOCK                                          g_cacheLock = SRWLOCK_INIT;
ID3D11Device*                                    g_d3dDevice = nullptr;
std::array<CachedSliceSlot, kMaxSlices>          g_slots{};
std::array<BuildScheduleEntry, kBuildRingSize>   g_buildRing{};
uint32_t                                         g_buildRingCursor = 0u;
uint64_t                                         g_buildFrameSeq   = 0u;
uint32_t                                         g_currentBuildSkipMask = 0u;
uintptr_t                                        g_currentBuildDrawLists = 0u;
ActiveShadowCallState                            g_activeDraw{};

std::atomic<bool>                                g_installed{false};
std::atomic<bool>                                g_shuttingDown{false};
std::atomic<bool>                                g_forceInvalidate{false};
std::atomic<bool>                                g_loggedActive{false};
std::atomic<uint32_t>                            g_activeCalls{0u};

ru::NoDestruct<SafetyHookMid>                    g_buildDrawPassesCsmHook{};
ru::NoDestruct<SafetyHookInline>                 g_drawOutdoorShadowsHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsLoopHeadHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsPostRenderHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsPreAccumHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsPostAccumHook{};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::seh::FaultSite g_faultBuild{"ShadowCascadeCache::BuildDrawPasses"};
ru::seh::FaultSite g_faultDraw{"ShadowCascadeCache::DrawOutdoorShadowmaps"};
ru::seh::FaultSite g_faultCopy{"ShadowCascadeCache::SnapshotSlice"};
ru::seh::FaultSite g_faultSwap{"ShadowCascadeCache::SwapSrv"};

void InvalidateAllSlotsLocked() noexcept {
    for (uint32_t s = 0u; s < kMaxSlices; ++s) {
        g_slots[s].valid            = false;
        g_slots[s].hasTransSnapshot = false;
    }
}

void ReleaseAllD3dResourcesLocked() noexcept {
    for (uint32_t s = 0u; s < kMaxSlices; ++s) {
        ReleaseSlotTexturesLocked(g_slots[s]);
    }
    SafeRelease(g_d3dDevice);
}

// ============================================================================
// Phase 1: WorldRenderer::buildDrawPasses CSM Schedule & Skip
// ============================================================================

struct BuildCsmContext {
    uint32_t  slice          = 0u;
    uint32_t  sliceCount     = 0u;
    uint32_t  viewIdx        = 0u;
    uint32_t  shadowRes      = 0u;
    bool      singleShadow   = false;
    bool      genShadows     = false;
    bool      transEnable    = false;
    bool      is16Bit        = false;
    float     viewDistance   = 0.0f;
    float     sunDir[3]      = {0.0f, 0.0f, 0.0f};
    float     camPos[3]      = {0.0f, 0.0f, 0.0f};
    uintptr_t drawListsAddr  = 0u;
};

bool ExtractBuildCsmContextSeh(const SafetyHookContext& ctx, BuildCsmContext& out) noexcept {
    __try {
        const uintptr_t wrsAddr  = static_cast<uintptr_t>(ctx.rcx);
        const uintptr_t viewAddr = static_cast<uintptr_t>(ctx.r13);
        const uintptr_t rspAddr  = static_cast<uintptr_t>(ctx.rsp);
        const uintptr_t rbpAddr  = static_cast<uintptr_t>(ctx.rbp);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr) ||
            !ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(rspAddr) ||
            !ru::seh::IsPlausibleUserPtr(rbpAddr)) {
            return false;
        }

        const uintptr_t drawListsAddr = *reinterpret_cast<const uintptr_t*>(rspAddr + 0x70ULL);
        if (!ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }

        out.slice         = static_cast<uint32_t>(ctx.r15 & 0xFFFFFFFFULL);
        out.sliceCount    = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewShadowSliceCount);
        out.viewIdx       = *reinterpret_cast<const uint32_t*>(rbpAddr - 0x50ULL);
        out.shadowRes     = *reinterpret_cast<const uint32_t*>(wrsAddr + kOffWrsShadowRes);
        out.singleShadow  = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsSingleShadowmapEnable) != 0u);
        out.genShadows    = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsGenerateShadowmaps) != 0u);
        out.transEnable   = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsTransShadowEnable) != 0u);
        out.is16Bit       = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsDxShadow16BitEnable) != 0u);
        out.viewDistance  = *reinterpret_cast<const float*>(wrsAddr + kOffWrsShadowViewDistance);
        out.drawListsAddr = drawListsAddr;

        const auto* sunPtr = reinterpret_cast<const float*>(viewAddr + kOffViewSunDir);
        const auto* camPtr = reinterpret_cast<const float*>(viewAddr + kOffViewMainCamPos);
        out.sunDir[0] = sunPtr[0];
        out.sunDir[1] = sunPtr[1];
        out.sunDir[2] = sunPtr[2];
        out.camPos[0] = camPtr[0];
        out.camPos[1] = camPtr[1];
        out.camPos[2] = camPtr[2];
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultBuild, GetExceptionCode())) {
        return false;
    }
}

bool ShouldRefreshSliceLocked(
    uint32_t slice,
    const BuildCsmContext& bc,
    uint64_t frameSeq,
    uint32_t interval,
    bool photoMode) noexcept {
    if (slice < kMinCachedSlice || slice >= kMaxSlices) {
        return true;
    }
    if (photoMode || !bc.singleShadow || !bc.genShadows) {
        return true;
    }
    const CachedSliceSlot& slot = g_slots[slice];
    if (!slot.valid || slot.depthSrv == nullptr) {
        return true;
    }
    if (slot.width != bc.shadowRes ||
        slot.sliceCount != bc.sliceCount ||
        slot.transEnable != bc.transEnable ||
        slot.is16Bit != bc.is16Bit ||
        std::fabs(slot.viewDistance - bc.viewDistance) > 0.5f) {
        return true;
    }
    if (bc.transEnable && !slot.hasTransSnapshot) {
        return true;
    }

    // Refresh immediately if sun direction rotated > ~0.5 deg (cos 0.57 deg = 0.99995).
    const float sunLenA = std::sqrt(
        bc.sunDir[0] * bc.sunDir[0] + bc.sunDir[1] * bc.sunDir[1] + bc.sunDir[2] * bc.sunDir[2]);
    const float sunLenB = std::sqrt(
        slot.lastSunDir[0] * slot.lastSunDir[0] +
        slot.lastSunDir[1] * slot.lastSunDir[1] +
        slot.lastSunDir[2] * slot.lastSunDir[2]);
    if (sunLenA > 1e-4f && sunLenB > 1e-4f) {
        const float cosAng = (bc.sunDir[0] * slot.lastSunDir[0] +
                              bc.sunDir[1] * slot.lastSunDir[1] +
                              bc.sunDir[2] * slot.lastSunDir[2]) / (sunLenA * sunLenB);
        if (cosAng < 0.99995f) {
            return true;
        }
    } else {
        return true;
    }

    // Refresh immediately if camera moved > 8% of the cached ortho box width (or teleport/cut).
    const float dx = bc.camPos[0] - slot.lastCamPos[0];
    const float dy = bc.camPos[1] - slot.lastCamPos[1];
    const float dz = bc.camPos[2] - slot.lastCamPos[2];
    const float distSq = dx * dx + dy * dy + dz * dz;
    const float maxDisp = std::clamp(slot.boxWidthM * 0.08f, 4.0f, 32.0f);
    if (!std::isfinite(distSq) || distSq > (maxDisp * maxDisp)) {
        return true;
    }

    const uint64_t age = (frameSeq >= slot.lastRefreshFrame) ? (frameSeq - slot.lastRefreshFrame) : interval;
    return age >= static_cast<uint64_t>(interval);
}

void OnBuildDrawPassesCsmMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    BuildCsmContext bc{};
    if (!ExtractBuildCsmContextSeh(ctx, bc)) {
        return;
    }
    if (bc.viewIdx != 0u || bc.sliceCount < 3u || bc.sliceCount > kMaxSlices ||
        !bc.singleShadow || !bc.genShadows) {
        return;
    }

    // Decide skipMask once per buildDrawPasses invocation (when slice == 0 or drawLists changed).
    uint32_t skipMask = 0u;
    AcquireSRWLockExclusive(&g_cacheLock);
    if (g_forceInvalidate.exchange(false, std::memory_order_acq_rel)) {
        InvalidateAllSlotsLocked();
    }

    if (bc.slice == 0u || g_currentBuildDrawLists != bc.drawListsAddr) {
        ++g_buildFrameSeq;
        const uint64_t frameSeq = g_buildFrameSeq;
        const bool photoMode = ru::photomode::IsPhotoModeActive();

        const float dt = ru::engine::GetSmoothedFrameDelta();
        const float fps = (dt > 0.0005f) ? (1.0f / dt) : 60.0f;

        // FPS-aware amortization cadence (staggered so C2 and C3 never spike on the same frame):
        // - C3 (distant 150-350m mountains/skyline): every 4f >= 90 FPS, 3f >= 55 FPS, 2f < 55 FPS
        // - C2 (mid-distant 45-150m): every 2f >= 50 FPS, every frame < 50 FPS
        const uint32_t c2Interval = (fps >= 50.0f) ? 2u : 1u;
        const uint32_t c3Interval = (fps >= 90.0f) ? 4u : ((fps >= 55.0f) ? 3u : 2u);

        bool refreshC2 = ShouldRefreshSliceLocked(2u, bc, frameSeq, c2Interval, photoMode);
        bool refreshC3 = (bc.sliceCount >= 4u)
            ? ShouldRefreshSliceLocked(3u, bc, frameSeq, c3Interval, photoMode)
            : true;

        // Stagger C3 by 1 frame if both C2 and C3 would expire purely due to cadence on the same frame
        // (never delay C3 if it's invalid/cut/sun-moved!).
        if (bc.sliceCount >= 4u && refreshC2 && refreshC3 && !photoMode && g_slots[3].valid) {
            const bool c3Forced = ShouldRefreshSliceLocked(3u, bc, frameSeq, c3Interval + 2u, photoMode);
            if (!c3Forced) {
                refreshC3 = false;
            }
        }

        uint32_t computedSkip = 0u;
        if (!refreshC2 && bc.sliceCount >= 3u) {
            computedSkip |= (1u << 2u);
        }
        if (!refreshC3 && bc.sliceCount >= 4u) {
            computedSkip |= (1u << 3u);
        }

        g_currentBuildDrawLists = bc.drawListsAddr;
        g_currentBuildSkipMask  = computedSkip;
        g_buildRing[g_buildRingCursor % kBuildRingSize] = BuildScheduleEntry{
            bc.drawListsAddr,
            computedSkip,
            bc.sliceCount,
        };
        ++g_buildRingCursor;
    }

    skipMask = (g_currentBuildDrawLists == bc.drawListsAddr) ? g_currentBuildSkipMask : 0u;
    ReleaseSRWLockExclusive(&g_cacheLock);

    if (bc.slice < kMaxSlices && ((skipMask & (1u << bc.slice)) != 0u)) {
        ctx.rip = kAddrBuildDrawPassesCsmSkip;
    }
}

// ============================================================================
// Phase 2: WorldRenderer::drawOutdoorShadowmaps Snapshot & Zero-Copy SRV Swap
// ============================================================================

void ClearRenderCtxPsTexCacheEntrySeh(uintptr_t renderCtxAddr, uintptr_t fbTexObj) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(renderCtxAddr) || fbTexObj == 0u) {
        return;
    }
    __try {
        auto* slots = reinterpret_cast<uintptr_t*>(renderCtxAddr + kOffDx11CtxPsTexCache);
        for (uint32_t i = 0u; i < kDx11CtxPsTexCacheSlots; ++i) {
            if (slots[i] == fbTexObj) {
                slots[i] = 0u;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_faultSwap, GetExceptionCode())) {
    }
}

void RestoreSwappedSrvsSeh(ActiveShadowCallState& st) noexcept {
    if (!st.srvSwapped) {
        return;
    }
    __try {
        if (st.swappedDepthTexObj != 0u) {
            *reinterpret_cast<void**>(st.swappedDepthTexObj + kOffDx11TexSrvLinear)  = st.origDepthSrvA8;
            *reinterpret_cast<void**>(st.swappedDepthTexObj + kOffDx11TexSrvPrimary) = st.origDepthSrvB0;
            ClearRenderCtxPsTexCacheEntrySeh(st.renderCtx, st.swappedDepthTexObj);
        }
        if (st.swappedTransTexObj != 0u) {
            *reinterpret_cast<void**>(st.swappedTransTexObj + kOffDx11TexSrvLinear)  = st.origTransSrvA8;
            *reinterpret_cast<void**>(st.swappedTransTexObj + kOffDx11TexSrvPrimary) = st.origTransSrvB0;
            ClearRenderCtxPsTexCacheEntrySeh(st.renderCtx, st.swappedTransTexObj);
        }
    } __except (ru::seh::RecordFaultFilter(g_faultSwap, GetExceptionCode())) {
    }
    st.srvSwapped         = false;
    st.swappedDepthTexObj = 0u;
    st.origDepthSrvA8     = nullptr;
    st.origDepthSrvB0     = nullptr;
    st.swappedTransTexObj = 0u;
    st.origTransSrvA8     = nullptr;
    st.origTransSrvB0     = nullptr;
}

bool EnsureCachedTextureLocked(
    ID3D11Device* dev,
    const D3D11_TEXTURE2D_DESC& srcTexDesc,
    const D3D11_SHADER_RESOURCE_VIEW_DESC& srcSrvDesc,
    ID3D11Texture2D*& dstTex,
    ID3D11ShaderResourceView*& dstSrv,
    uint32_t& cachedW,
    uint32_t& cachedH,
    DXGI_FORMAT& cachedTexFmt,
    DXGI_FORMAT& cachedSrvFmt) noexcept {
    if (dev != g_d3dDevice) {
        ReleaseAllD3dResourcesLocked();
        dev->AddRef();
        g_d3dDevice = dev;
    }

    if (dstTex != nullptr && dstSrv != nullptr &&
        cachedW == srcTexDesc.Width &&
        cachedH == srcTexDesc.Height &&
        cachedTexFmt == srcTexDesc.Format &&
        cachedSrvFmt == srcSrvDesc.Format) {
        return true;
    }

    SafeRelease(dstSrv);
    SafeRelease(dstTex);
    cachedW      = 0u;
    cachedH      = 0u;
    cachedTexFmt = DXGI_FORMAT_UNKNOWN;
    cachedSrvFmt = DXGI_FORMAT_UNKNOWN;

    if (srcTexDesc.Width < kMinShadowDim || srcTexDesc.Width > kMaxShadowDim ||
        srcTexDesc.Height < kMinShadowDim || srcTexDesc.Height > kMaxShadowDim) {
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width              = srcTexDesc.Width;
    td.Height             = srcTexDesc.Height;
    td.MipLevels          = 1u;
    td.ArraySize          = 1u;
    td.Format             = srcTexDesc.Format;
    td.SampleDesc.Count   = 1u;
    td.SampleDesc.Quality = 0u;
    td.Usage              = D3D11_USAGE_DEFAULT;
    td.BindFlags          = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags     = 0u;
    td.MiscFlags          = 0u;

    ID3D11Texture2D* newTex = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &newTex)) || !newTex) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd = srcSrvDesc;
    sd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0u;
    sd.Texture2D.MipLevels       = 1u;

    ID3D11ShaderResourceView* newSrv = nullptr;
    if (FAILED(dev->CreateShaderResourceView(newTex, &sd, &newSrv)) || !newSrv) {
        newTex->Release();
        return false;
    }

    dstTex       = newTex;
    dstSrv       = newSrv;
    cachedW      = srcTexDesc.Width;
    cachedH      = srcTexDesc.Height;
    cachedTexFmt = srcTexDesc.Format;
    cachedSrvFmt = srcSrvDesc.Format;
    return true;
}

bool SnapshotRefreshedSliceSeh(uint32_t slice, uintptr_t viewAddr, uintptr_t renderCtxAddr) noexcept {
    if (slice < kMinCachedSlice || slice >= kMaxSlices || !g_activeDraw.active) {
        return false;
    }

    ID3D11DeviceContext*      d3dCtx       = nullptr;
    ID3D11Device*             dev          = nullptr;
    ID3D11Texture2D*          liveDepthTex = nullptr;
    ID3D11ShaderResourceView* liveDepthSrv = nullptr;
    ID3D11Texture2D*          liveTransTex = nullptr;
    ID3D11ShaderResourceView* liveTransSrv = nullptr;
    D3D11_TEXTURE2D_DESC            depthTd{};
    D3D11_SHADER_RESOURCE_VIEW_DESC depthSd{};
    D3D11_TEXTURE2D_DESC            transTd{};
    D3D11_SHADER_RESOURCE_VIEW_DESC transSd{};
    bool haveDepth = false;
    bool haveTrans = false;

    std::array<float, 16>                           snapMat{};
    std::array<uint8_t, kSizeShadowSliceRenderView> snapRv{};
    float                                           snapBoxW = 150.0f;

    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            return false;
        }
        d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!d3dCtx || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return false;
        }

        const uintptr_t fbDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewShadowTex);
        if (!ru::seh::IsPlausibleUserPtr(fbDepthObj)) {
            return false;
        }
        liveDepthTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbDepthObj + kOffDx11TexD3dResource);
        liveDepthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbDepthObj + kOffDx11TexSrvPrimary);
        if (!liveDepthTex || !liveDepthSrv ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthTex)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthSrv))) {
            return false;
        }
        liveDepthTex->GetDesc(&depthTd);
        liveDepthSrv->GetDesc(&depthSd);
        haveDepth = true;

        if (g_activeDraw.transEnable) {
            const uintptr_t fbTransObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewTransShadowTex);
            if (ru::seh::IsPlausibleUserPtr(fbTransObj)) {
                liveTransTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbTransObj + kOffDx11TexD3dResource);
                liveTransSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbTransObj + kOffDx11TexSrvPrimary);
                if (liveTransTex && liveTransSrv &&
                    ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveTransTex)) &&
                    ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveTransSrv))) {
                    liveTransTex->GetDesc(&transTd);
                    liveTransSrv->GetDesc(&transSd);
                    haveTrans = true;
                }
            }
        }

        // Snapshot live cascade worldToShadow matrix + WorldShadowSlice::RenderView from LightViewInfo.
        const uintptr_t lightViewAddr = g_activeDraw.lightView;
        if (!ru::seh::IsPlausibleUserPtr(lightViewAddr)) {
            return false;
        }
        const uintptr_t sliceSlotAddr = lightViewAddr + kOffLightViewSliceBase +
                                        static_cast<uintptr_t>(slice) * kOffLightViewSliceStride;
        const uintptr_t sliceObjAddr = *reinterpret_cast<const uintptr_t*>(sliceSlotAddr);
        if (!ru::seh::IsPlausibleUserPtr(sliceObjAddr)) {
            return false;
        }
        std::memcpy(snapMat.data(),
                    reinterpret_cast<const void*>(sliceSlotAddr + kOffLightViewSliceMatrix),
                    sizeof(snapMat));
        std::memcpy(snapRv.data(),
                    reinterpret_cast<const void*>(sliceObjAddr + kOffShadowSliceRenderView),
                    sizeof(snapRv));
        snapBoxW = *reinterpret_cast<const float*>(sliceObjAddr + kOffShadowSliceBoxWidth);
        if (!std::isfinite(snapBoxW) || snapBoxW < 10.0f || snapBoxW > 10000.0f) {
            snapBoxW = (slice >= 3u) ? 400.0f : 140.0f;
        }

        d3dCtx->GetDevice(&dev);
    } __except (ru::seh::RecordFaultFilter(g_faultCopy, GetExceptionCode())) {
        SafeRelease(dev);
        return false;
    }

    if (!haveDepth || !dev) {
        SafeRelease(dev);
        return false;
    }

    ID3D11Texture2D* dstDepthTex = nullptr;
    ID3D11Texture2D* dstTransTex = nullptr;
    bool ok = false;

    AcquireSRWLockExclusive(&g_cacheLock);
    CachedSliceSlot& slot = g_slots[slice];
    const bool depthReady = EnsureCachedTextureLocked(
        dev, depthTd, depthSd,
        slot.depthTex, slot.depthSrv,
        slot.width, slot.height, slot.texFormat, slot.srvFormat);

    bool transReady = false;
    if (depthReady && haveTrans) {
        transReady = EnsureCachedTextureLocked(
            dev, transTd, transSd,
            slot.transTex, slot.transSrv,
            slot.transWidth, slot.transHeight, slot.transTexFormat, slot.transSrvFormat);
    }

    if (depthReady) {
        dstDepthTex = slot.depthTex;
        dstDepthTex->AddRef();
        if (transReady) {
            dstTransTex = slot.transTex;
            dstTransTex->AddRef();
        }
        slot.sliceCount       = g_activeDraw.sliceCount;
        slot.transEnable      = g_activeDraw.transEnable;
        slot.is16Bit          = g_activeDraw.is16Bit;
        slot.viewDistance     = g_activeDraw.viewDistance;
        slot.boxWidthM        = snapBoxW;
        slot.lastSunDir[0]    = g_activeDraw.sunDir[0];
        slot.lastSunDir[1]    = g_activeDraw.sunDir[1];
        slot.lastSunDir[2]    = g_activeDraw.sunDir[2];
        slot.lastCamPos[0]    = g_activeDraw.camPos[0];
        slot.lastCamPos[1]    = g_activeDraw.camPos[1];
        slot.lastCamPos[2]    = g_activeDraw.camPos[2];
        slot.lastRefreshFrame = g_buildFrameSeq;
        slot.worldToShadow    = snapMat;
        slot.renderViewBytes  = snapRv;
        slot.hasTransSnapshot = transReady;
        slot.valid            = true;
        ok                    = true;
    }
    ReleaseSRWLockExclusive(&g_cacheLock);

    if (ok) {
        __try {
            d3dCtx->CopyResource(dstDepthTex, liveDepthTex);
            if (dstTransTex != nullptr && liveTransTex != nullptr) {
                d3dCtx->CopyResource(dstTransTex, liveTransTex);
            }
        } __except (ru::seh::RecordFaultFilter(g_faultCopy, GetExceptionCode())) {
            ok = false;
        }
    }

    SafeRelease(dstTransTex);
    SafeRelease(dstDepthTex);
    SafeRelease(dev);

    if (ok && !g_loggedActive.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "ShadowCascadeCache: active far-cascade caching (C2/C3, res=%ux%u, fmt=%u, slices=%u, trans=%d).",
            depthTd.Width,
            depthTd.Height,
            static_cast<unsigned>(depthTd.Format),
            g_activeDraw.sliceCount,
            g_activeDraw.transEnable ? 1 : 0);
    }
    return ok;
}

void OnDrawShadowsLoopHeadMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_activeDraw.active) {
        return;
    }
    const uint32_t slice = static_cast<uint32_t>(ctx.r15 & 0xFFFFFFFFULL);
    if (slice < kMaxSlices && ((g_activeDraw.skipMask & (1u << slice)) != 0u)) {
        // Skip shadow RTS bind, ClearDepthStencilView, opaque geometry draw, and trans shadow draw;
        // jump straight to binding shadowAccum RTS (view+0x1B0) for drawShadowAccumSlice.
        ctx.rip = kAddrDrawShadowsBindAccum;
    }
}

void OnDrawShadowsPostRenderMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_activeDraw.active) {
        return;
    }
    const uint32_t slice = static_cast<uint32_t>(ctx.r15 & 0xFFFFFFFFULL);
    if (slice < kMaxSlices && ((g_activeDraw.refreshMask & (1u << slice)) != 0u)) {
        (void)SnapshotRefreshedSliceSeh(
            slice,
            static_cast<uintptr_t>(ctx.rbp),
            static_cast<uintptr_t>(ctx.rbx));
    }
}

void SwapCachedSrvsForSliceSeh(
    uintptr_t viewAddr,
    uintptr_t renderCtxAddr,
    ID3D11ShaderResourceView* cachedDepth,
    ID3D11ShaderResourceView* cachedTrans) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr)) {
            return;
        }
        const uintptr_t fbDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewShadowTex);
        if (!ru::seh::IsPlausibleUserPtr(fbDepthObj)) {
            return;
        }

        g_activeDraw.swappedDepthTexObj = fbDepthObj;
        g_activeDraw.origDepthSrvA8     = *reinterpret_cast<void* const*>(fbDepthObj + kOffDx11TexSrvLinear);
        g_activeDraw.origDepthSrvB0     = *reinterpret_cast<void* const*>(fbDepthObj + kOffDx11TexSrvPrimary);
        *reinterpret_cast<void**>(fbDepthObj + kOffDx11TexSrvLinear)  = cachedDepth;
        *reinterpret_cast<void**>(fbDepthObj + kOffDx11TexSrvPrimary) = cachedDepth;
        ClearRenderCtxPsTexCacheEntrySeh(renderCtxAddr, fbDepthObj);

        if (g_activeDraw.transEnable && cachedTrans != nullptr) {
            const uintptr_t fbTransObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewTransShadowTex);
            if (ru::seh::IsPlausibleUserPtr(fbTransObj)) {
                g_activeDraw.swappedTransTexObj = fbTransObj;
                g_activeDraw.origTransSrvA8     = *reinterpret_cast<void* const*>(fbTransObj + kOffDx11TexSrvLinear);
                g_activeDraw.origTransSrvB0     = *reinterpret_cast<void* const*>(fbTransObj + kOffDx11TexSrvPrimary);
                *reinterpret_cast<void**>(fbTransObj + kOffDx11TexSrvLinear)  = cachedTrans;
                *reinterpret_cast<void**>(fbTransObj + kOffDx11TexSrvPrimary) = cachedTrans;
                ClearRenderCtxPsTexCacheEntrySeh(renderCtxAddr, fbTransObj);
            }
        }
        g_activeDraw.srvSwapped = true;
    } __except (ru::seh::RecordFaultFilter(g_faultSwap, GetExceptionCode())) {
        RestoreSwappedSrvsSeh(g_activeDraw);
    }
}

void OnDrawShadowsPreAccumMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_activeDraw.active) {
        return;
    }
    const uint32_t slice = static_cast<uint32_t>(ctx.r15 & 0xFFFFFFFFULL);
    if (slice >= kMaxSlices || ((g_activeDraw.skipMask & (1u << slice)) == 0u)) {
        return;
    }
    ID3D11ShaderResourceView* const cachedDepth = g_activeDraw.pinnedDepthSrv[slice];
    if (!cachedDepth) {
        return;
    }
    SwapCachedSrvsForSliceSeh(
        static_cast<uintptr_t>(ctx.rbp),
        static_cast<uintptr_t>(ctx.rbx),
        cachedDepth,
        g_activeDraw.pinnedTransSrv[slice]);
}

void OnDrawShadowsPostAccumMid(SafetyHookContext& /*ctx*/) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_activeDraw.active && g_activeDraw.srvSwapped) {
        RestoreSwappedSrvsSeh(g_activeDraw);
    }
}

struct DrawHeaderInfo {
    uintptr_t            worldRenderer = 0u;
    uintptr_t            renderCtx     = 0u;
    uintptr_t            view          = 0u;
    uintptr_t            lightView     = 0u;
    uint32_t             sliceCount    = 0u;
    bool                 transEnable   = false;
    bool                 is16Bit       = false;
    float                viewDistance  = 0.0f;
    float                sunDir[3]     = {0.0f, 0.0f, 0.0f};
    float                camPos[3]     = {0.0f, 0.0f, 0.0f};
    D3D11_TEXTURE2D_DESC liveDepthTd{};
    uint32_t             nonNullDlMask = 0u;
    uint32_t             validSkipMask = 0u;
};

bool ExtractDrawHeaderSeh(
    void* wrPtr,
    void* renderCtxPtr,
    void* viewPtr,
    void* lightParamsPtr,
    void* drawListsPtr,
    uint32_t scheduledSkipMask,
    DrawHeaderInfo& out) noexcept {
    __try {
        const uintptr_t wrAddr        = reinterpret_cast<uintptr_t>(wrPtr);
        const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(renderCtxPtr);
        const uintptr_t viewAddr      = reinterpret_cast<uintptr_t>(viewPtr);
        const uintptr_t lpAddr        = reinterpret_cast<uintptr_t>(lightParamsPtr);
        const uintptr_t dlAddr        = reinterpret_cast<uintptr_t>(drawListsPtr);
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) ||
            !ru::seh::IsPlausibleUserPtr(renderCtxAddr) ||
            !ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(lpAddr) ||
            !ru::seh::IsPlausibleUserPtr(dlAddr)) {
            return false;
        }

        const uint32_t viewIdx = *reinterpret_cast<const uint32_t*>(lpAddr);
        if (viewIdx != 0u) {
            return false;
        }

        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        const uintptr_t lrAddr  = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrLightRenderer);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr) || !ru::seh::IsPlausibleUserPtr(lrAddr)) {
            return false;
        }

        const bool singleShadow = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsSingleShadowmapEnable) != 0u);
        const bool genShadows   = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsGenerateShadowmaps) != 0u);
        if (!singleShadow || !genShadows) {
            return false;
        }

        const uint32_t sliceCount = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewShadowSliceCount);
        if (sliceCount < 3u || sliceCount > kMaxSlices) {
            return false;
        }

        const uintptr_t lightViewAddr = *reinterpret_cast<const uintptr_t*>(
            lrAddr + kOffLightRendererViewBase + static_cast<uintptr_t>(viewIdx) * kOffLightRendererViewStride);
        if (!ru::seh::IsPlausibleUserPtr(lightViewAddr)) {
            return false;
        }

        const uintptr_t fbDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewShadowTex);
        if (!ru::seh::IsPlausibleUserPtr(fbDepthObj)) {
            return false;
        }
        auto* liveDepthTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbDepthObj + kOffDx11TexD3dResource);
        if (!liveDepthTex || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthTex))) {
            return false;
        }
        liveDepthTex->GetDesc(&out.liveDepthTd);

        out.worldRenderer = wrAddr;
        out.renderCtx     = renderCtxAddr;
        out.view          = viewAddr;
        out.lightView     = lightViewAddr;
        out.sliceCount    = sliceCount;
        out.transEnable   = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsTransShadowEnable) != 0u);
        out.is16Bit       = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsDxShadow16BitEnable) != 0u);
        out.viewDistance  = *reinterpret_cast<const float*>(wrsAddr + kOffWrsShadowViewDistance);

        const auto* sunPtr = reinterpret_cast<const float*>(viewAddr + kOffViewSunDir);
        const auto* camPtr = reinterpret_cast<const float*>(viewAddr + kOffViewMainCamPos);
        out.sunDir[0] = sunPtr[0];
        out.sunDir[1] = sunPtr[1];
        out.sunDir[2] = sunPtr[2];
        out.camPos[0] = camPtr[0];
        out.camPos[1] = camPtr[1];
        out.camPos[2] = camPtr[2];

        for (uint32_t s = kMinCachedSlice; s < sliceCount; ++s) {
            const uintptr_t dlEntry = *reinterpret_cast<const uintptr_t*>(
                dlAddr + kOffDrawListsOutdoorShadow + static_cast<uintptr_t>(s) * 8ULL);
            if (dlEntry != 0u) {
                out.nonNullDlMask |= (1u << s);
            } else if ((scheduledSkipMask & (1u << s)) != 0u) {
                out.validSkipMask |= (1u << s);
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

bool ApplyFrozenSliceGeometrySeh(
    uintptr_t lightViewAddr,
    uint32_t slice,
    const std::array<float, 16>& frozenMat,
    const std::array<uint8_t, kSizeShadowSliceRenderView>& frozenRv) noexcept {
    __try {
        const uintptr_t sliceSlotAddr = lightViewAddr + kOffLightViewSliceBase +
                                        static_cast<uintptr_t>(slice) * kOffLightViewSliceStride;
        const uintptr_t sliceObjAddr = *reinterpret_cast<const uintptr_t*>(sliceSlotAddr);
        if (!ru::seh::IsPlausibleUserPtr(sliceObjAddr)) {
            return false;
        }

        g_activeDraw.sliceObjAddr[slice] = sliceObjAddr;
        std::memcpy(g_activeDraw.savedMatrix[slice].data(),
                    reinterpret_cast<const void*>(sliceSlotAddr + kOffLightViewSliceMatrix),
                    sizeof(g_activeDraw.savedMatrix[slice]));
        std::memcpy(g_activeDraw.savedRenderView[slice].data(),
                    reinterpret_cast<const void*>(sliceObjAddr + kOffShadowSliceRenderView),
                    sizeof(g_activeDraw.savedRenderView[slice]));

        // Apply frozen worldToShadow matrix & WorldShadowSlice::RenderView BEFORE the loop
        // runs (3 -> 2 -> 1 -> 0) so C3's inner-cascade transition against C2 matches the exact
        // frozen C2 frustum that C2 will stamp next.
        std::memcpy(reinterpret_cast<void*>(sliceSlotAddr + kOffLightViewSliceMatrix),
                    frozenMat.data(),
                    sizeof(frozenMat));
        std::memcpy(reinterpret_cast<void*>(sliceObjAddr + kOffShadowSliceRenderView),
                    frozenRv.data(),
                    sizeof(frozenRv));
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

bool PrepareActiveDrawState(
    void* wrPtr,
    void* renderCtxPtr,
    void* viewPtr,
    void* lightParamsPtr,
    void* drawListsPtr,
    uint32_t scheduledSkipMask,
    uint32_t& outValidatedSkipMask) noexcept {
    outValidatedSkipMask = 0u;
    DrawHeaderInfo hdr{};
    if (!ExtractDrawHeaderSeh(wrPtr, renderCtxPtr, viewPtr, lightParamsPtr, drawListsPtr, scheduledSkipMask, hdr)) {
        return false;
    }

    g_activeDraw.worldRenderer = hdr.worldRenderer;
    g_activeDraw.renderCtx     = hdr.renderCtx;
    g_activeDraw.view          = hdr.view;
    g_activeDraw.lightView     = hdr.lightView;
    g_activeDraw.sliceCount    = hdr.sliceCount;
    g_activeDraw.transEnable   = hdr.transEnable;
    g_activeDraw.is16Bit       = hdr.is16Bit;
    g_activeDraw.viewDistance  = hdr.viewDistance;
    g_activeDraw.sunDir[0]     = hdr.sunDir[0];
    g_activeDraw.sunDir[1]     = hdr.sunDir[1];
    g_activeDraw.sunDir[2]     = hdr.sunDir[2];
    g_activeDraw.camPos[0]     = hdr.camPos[0];
    g_activeDraw.camPos[1]     = hdr.camPos[1];
    g_activeDraw.camPos[2]     = hdr.camPos[2];

    // Copy frozen cascade descriptors & pin cached SRVs under lock (zero raw Frostbite dereferences while locked).
    uint32_t candidateSkip = 0u;
    std::array<std::array<float, 16>, kMaxSlices>                           frozenMats{};
    std::array<std::array<uint8_t, kSizeShadowSliceRenderView>, kMaxSlices> frozenRvs{};

    AcquireSRWLockShared(&g_cacheLock);
    for (uint32_t s = kMinCachedSlice; s < hdr.sliceCount; ++s) {
        if ((hdr.validSkipMask & (1u << s)) == 0u) {
            continue;
        }
        const CachedSliceSlot& slot = g_slots[s];
        if (!slot.valid || slot.depthSrv == nullptr ||
            slot.width != hdr.liveDepthTd.Width ||
            slot.height != hdr.liveDepthTd.Height ||
            slot.texFormat != hdr.liveDepthTd.Format) {
            continue;
        }
        if (hdr.transEnable && (!slot.hasTransSnapshot || slot.transSrv == nullptr)) {
            continue;
        }

        frozenMats[s] = slot.worldToShadow;
        frozenRvs[s]  = slot.renderViewBytes;
        g_activeDraw.pinnedDepthSrv[s] = slot.depthSrv;
        g_activeDraw.pinnedDepthSrv[s]->AddRef();
        if (hdr.transEnable && slot.transSrv != nullptr) {
            g_activeDraw.pinnedTransSrv[s] = slot.transSrv;
            g_activeDraw.pinnedTransSrv[s]->AddRef();
        }
        candidateSkip |= (1u << s);
    }
    ReleaseSRWLockShared(&g_cacheLock);

    uint32_t confirmedSkip = 0u;
    for (uint32_t s = kMinCachedSlice; s < hdr.sliceCount; ++s) {
        if ((candidateSkip & (1u << s)) == 0u) {
            continue;
        }
        if (ApplyFrozenSliceGeometrySeh(hdr.lightView, s, frozenMats[s], frozenRvs[s])) {
            g_activeDraw.swappedGeoMask |= (1u << s);
            confirmedSkip               |= (1u << s);
        } else {
            SafeRelease(g_activeDraw.pinnedDepthSrv[s]);
            SafeRelease(g_activeDraw.pinnedTransSrv[s]);
        }
    }

    outValidatedSkipMask  = confirmedSkip;
    g_activeDraw.skipMask = confirmedSkip;

    uint32_t refreshMask = 0u;
    for (uint32_t s = kMinCachedSlice; s < hdr.sliceCount; ++s) {
        if ((confirmedSkip & (1u << s)) == 0u && ((hdr.nonNullDlMask & (1u << s)) != 0u)) {
            refreshMask |= (1u << s);
        }
    }
    g_activeDraw.refreshMask = refreshMask;
    g_activeDraw.active      = true;
    return true;
}

void CleanupActiveDrawStateSeh() noexcept {
    RestoreSwappedSrvsSeh(g_activeDraw);

    if (g_activeDraw.swappedGeoMask != 0u) {
        __try {
            for (uint32_t s = kMinCachedSlice; s < kMaxSlices; ++s) {
                if ((g_activeDraw.swappedGeoMask & (1u << s)) == 0u) {
                    continue;
                }
                const uintptr_t sliceSlotAddr = g_activeDraw.lightView + kOffLightViewSliceBase +
                                                static_cast<uintptr_t>(s) * kOffLightViewSliceStride;
                std::memcpy(reinterpret_cast<void*>(sliceSlotAddr + kOffLightViewSliceMatrix),
                            g_activeDraw.savedMatrix[s].data(),
                            sizeof(g_activeDraw.savedMatrix[s]));
                if (g_activeDraw.sliceObjAddr[s] != 0u) {
                    std::memcpy(reinterpret_cast<void*>(g_activeDraw.sliceObjAddr[s] + kOffShadowSliceRenderView),
                                g_activeDraw.savedRenderView[s].data(),
                                sizeof(g_activeDraw.savedRenderView[s]));
                }
            }
        } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        }
    }

    for (uint32_t s = 0u; s < kMaxSlices; ++s) {
        SafeRelease(g_activeDraw.pinnedDepthSrv[s]);
        SafeRelease(g_activeDraw.pinnedTransSrv[s]);
        g_activeDraw.sliceObjAddr[s] = 0u;
    }

    g_activeDraw.swappedGeoMask = 0u;
    g_activeDraw.skipMask       = 0u;
    g_activeDraw.refreshMask    = 0u;
    g_activeDraw.active         = false;
}

void __fastcall Hooked_DrawOutdoorShadowmaps(
    void* wr,
    void* renderCtx,
    void* view,
    void* lightParams,
    void* drawLists) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        g_drawOutdoorShadowsHook->call<void>(wr, renderCtx, view, lightParams, drawLists);
        return;
    }

    uint32_t scheduledSkipMask = 0u;
    const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawLists);
    AcquireSRWLockShared(&g_cacheLock);
    for (uint32_t i = 0u; i < kBuildRingSize; ++i) {
        const uint32_t idx = (g_buildRingCursor - 1u - i) % kBuildRingSize;
        if (g_buildRing[idx].drawListsAddr == dlAddr) {
            scheduledSkipMask = g_buildRing[idx].skipMask;
            break;
        }
    }
    ReleaseSRWLockShared(&g_cacheLock);

    uint32_t validatedSkip = 0u;
    const bool prepared = PrepareActiveDrawState(
        wr, renderCtx, view, lightParams, drawLists, scheduledSkipMask, validatedSkip);

    g_drawOutdoorShadowsHook->call<void>(wr, renderCtx, view, lightParams, drawLists);

    if (prepared || g_activeDraw.active || g_activeDraw.swappedGeoMask != 0u) {
        CleanupActiveDrawStateSeh();
    }
}

} // namespace

void InvalidateShadowCascadeCache() noexcept {
    g_forceInvalidate.store(true, std::memory_order_release);
}

bool IsShadowCascadeCacheInstalled() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

void InstallShadowCascadeCache() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool pdataOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrBuildDrawPassesCsmMid,
            kAddrBuildDrawPassesBegin,
            kAddrBuildDrawPassesEnd,
            "WorldRenderer::buildDrawPasses (CSM cache)",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawOutdoorShadowsEntry,
            kAddrDrawOutdoorShadowsEntryEnd,
            kSigDrawOutdoorShadowsEntry,
            sizeof(kSigDrawOutdoorShadowsEntry),
            "WorldRenderer::drawOutdoorShadowmaps",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawShadowsLoopHead,
            kAddrDrawOutdoorShadowsLoopBeg,
            kAddrDrawOutdoorShadowsLoopEnd,
            "WorldRenderer::drawOutdoorShadowmaps (loop)",
            true);

    if (!pdataOk) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);
    g_forceInvalidate.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200u);
    const bool hooksOk =
        tx.AddMidVerified(
            g_buildDrawPassesCsmHook,
            kAddrBuildDrawPassesCsmMid,
            kSigBuildDrawPassesCsmMid,
            sizeof(kSigBuildDrawPassesCsmMid),
            &OnBuildDrawPassesCsmMid,
            "WorldRenderer::buildDrawPasses CSM skip") &&
        tx.AddInline(
            g_drawOutdoorShadowsHook,
            kAddrDrawOutdoorShadowsEntry,
            reinterpret_cast<void*>(&Hooked_DrawOutdoorShadowmaps),
            "WorldRenderer::drawOutdoorShadowmaps") &&
        tx.AddMidVerified(
            g_drawShadowsLoopHeadHook,
            kAddrDrawShadowsLoopHead,
            kSigDrawShadowsLoopHead,
            sizeof(kSigDrawShadowsLoopHead),
            &OnDrawShadowsLoopHeadMid,
            "WorldRenderer::drawOutdoorShadowmaps loop skip") &&
        tx.AddMidVerified(
            g_drawShadowsPostRenderHook,
            kAddrDrawShadowsPostRender,
            kSigDrawShadowsPostRender,
            sizeof(kSigDrawShadowsPostRender),
            &OnDrawShadowsPostRenderMid,
            "WorldRenderer::drawOutdoorShadowmaps snapshot") &&
        tx.AddMidVerified(
            g_drawShadowsPreAccumHook,
            kAddrDrawShadowsPreAccum,
            kSigDrawShadowsPreAccum,
            sizeof(kSigDrawShadowsPreAccum),
            &OnDrawShadowsPreAccumMid,
            "WorldRenderer::drawOutdoorShadowmaps SRV swap") &&
        tx.AddMidVerified(
            g_drawShadowsPostAccumHook,
            kAddrDrawShadowsPostAccum,
            kSigDrawShadowsPostAccum,
            sizeof(kSigDrawShadowsPostAccum),
            &OnDrawShadowsPostAccumMid,
            "WorldRenderer::drawOutdoorShadowmaps SRV restore");

    if (!hooksOk) {
        log::Error("ShadowCascadeCache: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("ShadowCascadeCache: armed Sun CSM far-cascade (C2/C3) caching hooks (Default + Unleashed).");
}

void ShutdownShadowCascadeCache() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);

    if (*g_buildDrawPassesCsmHook)    (void)g_buildDrawPassesCsmHook->disable();
    if (*g_drawOutdoorShadowsHook)    (void)g_drawOutdoorShadowsHook->disable();
    if (*g_drawShadowsLoopHeadHook)   (void)g_drawShadowsLoopHeadHook->disable();
    if (*g_drawShadowsPostRenderHook) (void)g_drawShadowsPostRenderHook->disable();
    if (*g_drawShadowsPreAccumHook)   (void)g_drawShadowsPreAccumHook->disable();
    if (*g_drawShadowsPostAccumHook)  (void)g_drawShadowsPostAccumHook->disable();

    if (ru::hooks::DrainActiveCalls(g_activeCalls, 1000u)) {
        if (*g_buildDrawPassesCsmHook)    g_buildDrawPassesCsmHook->reset();
        if (*g_drawOutdoorShadowsHook)    g_drawOutdoorShadowsHook->reset();
        if (*g_drawShadowsLoopHeadHook)   g_drawShadowsLoopHeadHook->reset();
        if (*g_drawShadowsPostRenderHook) g_drawShadowsPostRenderHook->reset();
        if (*g_drawShadowsPreAccumHook)   g_drawShadowsPreAccumHook->reset();
        if (*g_drawShadowsPostAccumHook)  g_drawShadowsPostAccumHook->reset();
    } else {
        log::Warn("ShadowCascadeCache: shutdown drain timed out; retaining disabled trampolines.");
    }

    AcquireSRWLockExclusive(&g_cacheLock);
    ReleaseAllD3dResourcesLocked();
    g_currentBuildDrawLists = 0u;
    g_currentBuildSkipMask  = 0u;
    g_buildRing.fill({});
    ReleaseSRWLockExclusive(&g_cacheLock);

    g_loggedActive.store(false, std::memory_order_release);
}

} // namespace ru::display
