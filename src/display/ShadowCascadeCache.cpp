// SPDX-License-Identifier: MIT
#include "display/ShadowCascadeCache.h"
#include "display/D3d11Helpers.h"
#include "display/JitterController.h"
#include "display/MotionVectors.h"
#include "display/TemporalAa.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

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

// WorldRenderer::setupSunShadowSlices (.pdata 0x1406C3550..0x1406C4047):
//   0x1406C363B: call 0x1405996A0 ; RenderView::RenderView(&RStack_598, *param_14 [cullRenderView])
//   0x1406C3640: movss xmm1, dword ptr [rbp + 0xBA0]
// At 0x1406C3640, [rbp + 0xB30] is the local RenderView copy used for cascade frustum/ortho snap.
// Clearing viewportOffset via RenderView::setViewportOffset (0x1405AF660) keeps cascade bounds unjittered.
constexpr uintptr_t kAddrSetupSunShadowSlicesBeg    = 0x1406C3550ULL;
constexpr uintptr_t kAddrSetupSunShadowSlicesEnd    = 0x1406C4047ULL;
constexpr uintptr_t kAddrSetupSunShadowSlicesMid    = 0x1406C3640ULL;
constexpr uintptr_t kAddrRenderViewSetViewportOff   = 0x1405AF660ULL;
constexpr uintptr_t kOffStackShadowSrcRenderView    = 0x0B30ULL;

constexpr uint8_t kSigSetupSunShadowSlicesMid[15] = {
    0xF3, 0x0F, 0x10, 0x8D, 0xA0, 0x0B, 0x00, 0x00, // movss xmm1, dword ptr [rbp + 0xBA0]
    0x0F, 0x2F, 0xF1,                               // comiss xmm6, xmm1
    0x73, 0x03,                                     // jae +3
    0x0F, 0x28,                                     // movaps xmm1, xmm6
};
constexpr uint8_t kSigSetViewportOffset[37] = {
    0xF3, 0x0F, 0x10, 0x02,                   // movss   xmm0, dword ptr [rdx]
    0x0F, 0x2E, 0x41, 0x40,                   // ucomiss xmm0, dword ptr [rcx + 0x40]
    0x75, 0x0B,                               // jne     +0x0B
    0xF3, 0x0F, 0x10, 0x42, 0x04,             // movss   xmm0, dword ptr [rdx + 0x4]
    0x0F, 0x2E, 0x41, 0x44,                   // ucomiss xmm0, dword ptr [rcx + 0x44]
    0x74, 0x0E,                               // je      +0x0E
    0x48, 0x8B, 0x02,                         // mov     rax, qword ptr [rdx]
    0x83, 0x89, 0x90, 0x00, 0x00, 0x00, 0x09, // or      dword ptr [rcx + 0x90], 9
    0x48, 0x89, 0x41, 0x40,                   // mov     qword ptr [rcx + 0x40], rax
    0xF3, 0xC3,                               // repz ret
};

// Verified Frostbite struct offsets:
constexpr uintptr_t kOffWrSettings                  = 0x00C8ULL; // WorldRenderSettings*
constexpr uintptr_t kOffWrLightRenderer             = 0x0160ULL; // LightRenderer*

constexpr uintptr_t kOffWrsShadowRes                = 0x0050ULL; // uint32 ShadowmapResolution
constexpr uintptr_t kOffWrsShadowViewDistance       = 0x0068ULL; // float  ShadowmapViewDistance
constexpr uintptr_t kOffWrsTransShadowEnable        = 0x00F1ULL; // bool   TransparencyShadowmapsEnable
constexpr uintptr_t kOffWrsSingleShadowmapEnable    = 0x00F7ULL; // bool   ShadowmapAccumEnable / SingleShadowmap
constexpr uintptr_t kOffWrsDxShadow16BitEnable      = 0x00FDULL; // bool   DxShadowmap16BitEnable
constexpr uintptr_t kOffWrsGenerateShadowmaps       = 0x0100ULL; // bool   GenerateShadowmapsEnable
constexpr uintptr_t kOffWrsKeepShadowSlices         = 0x0129ULL; // bool   optional post-render debug copy (default 0)

constexpr uintptr_t kOffViewShadowTex               = 0x0290ULL; // Dx11Texture* shared depth shadowmap
constexpr uintptr_t kOffViewTransShadowTex          = 0x02C0ULL; // Dx11Texture* shared trans shadowmap
constexpr uintptr_t kOffViewShadowRts               = 0x0350ULL; // Dx11RenderTarget* shared depth shadow RTS
constexpr uintptr_t kOffViewTransShadowRts          = 0x0380ULL; // Dx11RenderTarget* shared trans shadow RTS
constexpr uintptr_t kOffViewIndex                   = 0x0560ULL; // uint32 viewIndex (0 = primary view)
constexpr uintptr_t kOffViewMainCamPos              = 0x0600ULL; // float3 (view+0x570 WorldView + 0x60 RenderView + 0x30 trans)
constexpr uintptr_t kOffViewIsCameraCut             = 0x1810ULL; // uint8  isCameraCut
constexpr uintptr_t kOffViewShadowSliceCount        = 0x21370ULL; // uint32
constexpr uintptr_t kOffViewSunDir                  = 0x313F0ULL; // float3 unit sun direction (0x31430 is sun color)
constexpr uintptr_t kOffViewInternalWidth           = 0x329B0ULL; // uint32 internalWidth
constexpr uintptr_t kOffViewInternalHeight          = 0x329B4ULL; // uint32 internalHeight

constexpr uintptr_t kOffLightRendererViewBase       = 0x02D0ULL; // LightViewInfo* at +0x2D0 + viewIdx * 0xD0
constexpr uintptr_t kOffLightRendererViewStride     = 0x00D0ULL;
constexpr uintptr_t kOffLightViewSliceBase          = 0x1450ULL; // stride 0x60: +0x00 WorldShadowSlice*, +0x10 float[16] worldToShadow
constexpr uintptr_t kOffLightViewSliceStride        = 0x0060ULL;
constexpr uintptr_t kOffLightViewSliceMatrix        = 0x0010ULL;

constexpr uintptr_t kOffShadowSliceRenderView       = 0x04F0ULL; // RenderView copy used by LightRenderer::drawShadowAccumSlice
constexpr size_t    kSizeShadowSliceRenderView      = 0x0490ULL; // 0x4F0..0x980 (transform, frustum planes, +0x55C..+0x56C box dims)
constexpr uintptr_t kOffShadowSliceBoxWidth         = 0x0568ULL; // float ortho frustum width (meters)

constexpr uintptr_t kOffDrawListsOutdoorShadow      = 0x0108ULL; // void* drawLists[0x108 + slice*8]

constexpr uintptr_t kOffDx11CtxD3dContext           = 0x0018ULL; // ID3D11DeviceContext* (verified at 0x1405F64B9)
constexpr uintptr_t kOffDx11CtxPsTexCache           = 0x08E0ULL; // Dx11Texture* psTexCache[128] (0x400 B at 0x1405ED21B)
constexpr uint32_t  kDx11CtxPsTexCacheSlots         = 32u;

// Verified Dx11RenderTarget layout in Dx11RenderContext::setRenderTarget (0x1405F6640) and clear (0x1405E71F0):
// r10 = rts or rts + 0x10 (depending on subtype check), with NumRtvs at r10+0x20, RTV[0] at r10+0x28, DSV at r10+0x68.
constexpr uintptr_t kOffDx11RtNumRtvs               = 0x0020ULL;
constexpr uintptr_t kOffDx11RtRtv0                  = 0x0028ULL;
constexpr uintptr_t kOffDx11RtDsv                   = 0x0068ULL;
constexpr uintptr_t kDx11RtSubtypeShift             = 0x0010ULL;

constexpr uintptr_t kOffDx11TexD3dResource          = 0x0098ULL; // ID3D11Texture2D*
constexpr uintptr_t kOffDx11TexSrvLinear            = 0x00A8ULL; // ID3D11ShaderResourceView*
constexpr uintptr_t kOffDx11TexSrvPrimary           = 0x00B0ULL; // ID3D11ShaderResourceView* (read by Dx11RenderContext::setTexture)

constexpr uint32_t kMaxSlices                       = 4u;
constexpr uint32_t kMinCachedSlice                  = 2u; // Only cache far cascades C2 & C3 (C0/C1 always render every frame)
constexpr uint32_t kMinShadowDim                    = 128u;
constexpr uint32_t kMaxShadowDim                    = 8192u;
constexpr uint32_t kBuildRingSize                   = 16u;
// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
constexpr uintptr_t kSafetyHookMidRspShift          = sizeof(uintptr_t);

// ============================================================================
// Persistent Cache & Active-Call State
// ============================================================================

struct CachedSliceSlot {
    bool                       valid              = false;
    uint32_t                   width              = 0u;
    uint32_t                   height             = 0u;
    DXGI_FORMAT                texFormat          = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT                srvFormat          = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT                dsvFormat          = DXGI_FORMAT_UNKNOWN;
    UINT                       dsvFlags           = 0u;
    DXGI_FORMAT                transDsvFormat     = DXGI_FORMAT_UNKNOWN;
    UINT                       transDsvFlags      = 0u;
    bool                       canDirectRender    = false;
    uint32_t                   sliceCount         = 0u;
    bool                       transEnable        = false;
    bool                       is16Bit            = false;
    float                      viewDistance       = 0.0f;
    float                      boxWidthM          = 150.0f;
    float                      lastSunDir[3]      = {0.0f, 0.0f, 0.0f};
    float                      lastCamPos[3]      = {0.0f, 0.0f, 0.0f};
    uint64_t                   lastRefreshFrame   = 0u;

    ID3D11Texture2D*           depthTex           = nullptr;
    ID3D11ShaderResourceView*  depthSrv           = nullptr;
    ID3D11DepthStencilView*    depthDsv           = nullptr;
    ID3D11DepthStencilView*    depthTransDsv      = nullptr; // Separate view only when trans RTS DSV flags differ

    bool                       hasTransTex        = false;
    bool                       hasTransSnapshot   = false;
    bool                       transDirectRender  = false;
    uint32_t                   transWidth         = 0u;
    uint32_t                   transHeight        = 0u;
    DXGI_FORMAT                transTexFormat     = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT                transSrvFormat     = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT                transRtvFormat     = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D*           transTex           = nullptr;
    ID3D11ShaderResourceView*  transSrv           = nullptr;
    ID3D11RenderTargetView*    transRtv           = nullptr;

    std::array<float, 16>      worldToShadow{};
    std::array<uint8_t, kSizeShadowSliceRenderView> renderViewBytes{};
};

struct BuildScheduleEntry {
    uintptr_t drawListsAddr = 0u;
    uint32_t  skipMask      = 0u;
    uint32_t  sliceCount    = 0u;
};

struct ActiveShadowCallState {
    bool                       active               = false;
    uintptr_t                  worldRenderer        = 0u;
    uintptr_t                  renderCtx            = 0u;
    uintptr_t                  view                 = 0u;
    uintptr_t                  lightView            = 0u;
    uint32_t                   sliceCount           = 0u;
    uint32_t                   skipMask             = 0u;
    uint32_t                   refreshMask          = 0u;
    uint32_t                   zeroCopyMask         = 0u;
    uint32_t                   zeroCopyRenderedMask = 0u;
    bool                       transEnable          = false;
    bool                       hasLiveTransTex      = false;
    bool                       is16Bit              = false;
    float                      viewDistance         = 0.0f;
    float                      sunDir[3]            = {0.0f, 0.0f, 0.0f};
    float                      camPos[3]            = {0.0f, 0.0f, 0.0f};

    // Saved live cascade matrices & RenderViews restored on drawOutdoorShadowmaps exit:
    uint32_t                   swappedGeoMask       = 0u;
    uintptr_t                  sliceObjAddr[kMaxSlices]{};
    std::array<float, 16>      savedMatrix[kMaxSlices]{};
    std::array<uint8_t, kSizeShadowSliceRenderView> savedRenderView[kMaxSlices]{};

    // Verified Dx11RenderTarget DSV/RTV pointer slots for zero-copy direct rendering into cached slices:
    bool                       rtsSwapped           = false;
    uintptr_t                  shadowDsvSlotAddr    = 0u;
    void*                      origShadowDsv        = nullptr;
    uintptr_t                  transRtvSlotAddr     = 0u;
    void*                      origTransRtv         = nullptr;
    uintptr_t                  transDsvSlotAddr     = 0u;
    void*                      origTransDsv         = nullptr;

    // AddRef'd cached views pinned alive for the duration of this drawOutdoorShadowmaps call:
    ID3D11ShaderResourceView*  pinnedDepthSrv[kMaxSlices]{};
    ID3D11ShaderResourceView*  pinnedTransSrv[kMaxSlices]{};
    ID3D11DepthStencilView*    pinnedDepthDsv[kMaxSlices]{};
    ID3D11DepthStencilView*    pinnedTransDepthDsv[kMaxSlices]{};
    ID3D11RenderTargetView*    pinnedTransRtv[kMaxSlices]{};

    // Per-slice SRV swap state across LightRenderer::drawShadowAccumSlice:
    bool                       srvSwapped           = false;
    uintptr_t                  swappedDepthTexObj   = 0u;
    void*                      origDepthSrvA8       = nullptr;
    void*                      origDepthSrvB0       = nullptr;
    uintptr_t                  swappedTransTexObj   = 0u;
    void*                      origTransSrvA8       = nullptr;
    void*                      origTransSrvB0       = nullptr;
};

void ReleaseSlotTexturesLocked(CachedSliceSlot& slot) noexcept {
    SafeRelease(slot.depthTransDsv);
    SafeRelease(slot.depthDsv);
    SafeRelease(slot.depthSrv);
    SafeRelease(slot.depthTex);
    SafeRelease(slot.transRtv);
    SafeRelease(slot.transSrv);
    SafeRelease(slot.transTex);
    slot.valid             = false;
    slot.canDirectRender   = false;
    slot.hasTransTex       = false;
    slot.hasTransSnapshot  = false;
    slot.transDirectRender = false;
    slot.width             = 0u;
    slot.height            = 0u;
    slot.texFormat         = DXGI_FORMAT_UNKNOWN;
    slot.srvFormat         = DXGI_FORMAT_UNKNOWN;
    slot.dsvFormat         = DXGI_FORMAT_UNKNOWN;
    slot.dsvFlags          = 0u;
    slot.transDsvFormat    = DXGI_FORMAT_UNKNOWN;
    slot.transDsvFlags     = 0u;
    slot.transWidth        = 0u;
    slot.transHeight       = 0u;
    slot.transTexFormat    = DXGI_FORMAT_UNKNOWN;
    slot.transSrvFormat    = DXGI_FORMAT_UNKNOWN;
    slot.transRtvFormat    = DXGI_FORMAT_UNKNOWN;
}

SRWLOCK                                          g_cacheLock = SRWLOCK_INIT;
ID3D11Device*                                    g_d3dDevice = nullptr;
std::array<CachedSliceSlot, kMaxSlices>          g_slots{};
std::array<BuildScheduleEntry, kBuildRingSize>   g_buildRing{};
uint32_t                                         g_buildRingCursor = 0u;
uint64_t                                         g_buildFrameSeq   = 0u;
uint32_t                                         g_currentBuildSkipMask = 0u;
uintptr_t                                        g_currentBuildDrawLists = 0u;
uint32_t                                         g_lastInternalW = 0u;
uint32_t                                         g_lastInternalH = 0u;
int                                              g_lastResScale = -1;
TemporalAaKind                                   g_lastTemporalAaKind = TemporalAaKind::Off;
ActiveShadowCallState                            g_activeDraw{};

std::atomic<bool>                                g_installed{false};
std::atomic<bool>                                g_shuttingDown{false};
std::atomic<bool>                                g_forceInvalidate{false};
std::atomic<bool>                                g_canCallSetViewportOffset{false};
std::atomic<bool>                                g_loggedActive{false};
std::atomic<bool>                                g_loggedSnapFail{false};
std::atomic<uint32_t>                            g_activeCalls{0u};

ru::NoDestruct<SafetyHookMid>                    g_setupSunShadowSlicesHook{};
ru::NoDestruct<SafetyHookMid>                    g_buildDrawPassesCsmHook{};
ru::NoDestruct<SafetyHookInline>                 g_drawOutdoorShadowsHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsLoopHeadHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsPostRenderHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsPreAccumHook{};
ru::NoDestruct<SafetyHookMid>                    g_drawShadowsPostAccumHook{};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::seh::FaultSite g_faultBuild{"ShadowCascadeCache::BuildDrawPasses"};
ru::seh::FaultSite g_faultUnjitter{"ShadowCascadeCache::UnjitterSunSlices"};
ru::seh::FaultSite g_faultDraw{"ShadowCascadeCache::DrawOutdoorShadowmaps"};
ru::seh::FaultSite g_faultCopy{"ShadowCascadeCache::SnapshotSlice"};
ru::seh::FaultSite g_faultSwap{"ShadowCascadeCache::SwapSrv"};

using FnSetViewportOffset = void(__fastcall*)(void* renderView, const float* offset2);

void ClearSunSliceSourceViewportOffsetSeh(uintptr_t rbpAddr) noexcept {
    __try {
        const uintptr_t localRenderView = rbpAddr + kOffStackShadowSrcRenderView;
        if (!ru::seh::IsPlausibleUserPtr(localRenderView)) {
            return;
        }
        static constexpr float kZeroOffset[2] = {0.0f, 0.0f};
        reinterpret_cast<FnSetViewportOffset>(kAddrRenderViewSetViewportOff)(
            reinterpret_cast<void*>(localRenderView), kZeroOffset);
    } __except (ru::seh::RecordFaultFilter(g_faultUnjitter, GetExceptionCode())) {
    }
}

void OnSetupSunShadowSlicesMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        !g_canCallSetViewportOffset.load(std::memory_order_acquire)) {
        return;
    }
    if (ru::display::IsTemporalAccumulationActive() ||
        ru::display::GetJitterViewState(0u).mode != JitterMode::Off) {
        ClearSunSliceSourceViewportOffsetSeh(static_cast<uintptr_t>(ctx.rbp));
    }
}

void InvalidateAllSlotsLocked() noexcept {
    for (uint32_t s = 0u; s < kMaxSlices; ++s) {
        g_slots[s].valid            = false;
        g_slots[s].hasTransTex      = false;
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
    uint32_t  internalW      = 0u;
    uint32_t  internalH      = 0u;
    bool      singleShadow   = false;
    bool      genShadows     = false;
    bool      transEnable    = false;
    bool      is16Bit        = false;
    bool      isCameraCut    = false;
    float     viewDistance   = 0.0f;
    float     sunDir[3]      = {0.0f, 0.0f, 0.0f};
    float     camPos[3]      = {0.0f, 0.0f, 0.0f};
    uintptr_t drawListsAddr  = 0u;
};

bool ExtractBuildCsmContextSeh(const SafetyHookContext& ctx, BuildCsmContext& out) noexcept {
    __try {
        const uintptr_t wrsAddr  = static_cast<uintptr_t>(ctx.rcx);
        const uintptr_t viewAddr = static_cast<uintptr_t>(ctx.r13);
        const uintptr_t origRsp  = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr) ||
            !ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(origRsp)) {
            return false;
        }

        const uintptr_t drawListsAddr = *reinterpret_cast<const uintptr_t*>(origRsp + 0x70ULL);
        if (!ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }

        out.slice         = static_cast<uint32_t>(ctx.r15 & 0xFFFFFFFFULL);
        out.sliceCount    = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewShadowSliceCount);
        out.viewIdx       = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.shadowRes     = *reinterpret_cast<const uint32_t*>(wrsAddr + kOffWrsShadowRes);
        out.internalW     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalWidth);
        out.internalH     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalHeight);
        out.singleShadow  = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsSingleShadowmapEnable) != 0u);
        out.genShadows    = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsGenerateShadowmaps) != 0u);
        out.transEnable   = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsTransShadowEnable) != 0u);
        out.is16Bit       = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsDxShadow16BitEnable) != 0u);
        out.isCameraCut   = (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut) != 0u);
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
    if (bc.transEnable && slot.hasTransTex && !slot.hasTransSnapshot) {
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
    const TemporalAaKind taaKind = ru::display::GetActiveTemporalAaKind();
    const bool temporalAccum = ru::display::IsTemporalAccumulationActive();
    const int resScaleCfg = Config::Get().resolutionScale;
    const MotionVectorViewResources mvRes = ru::display::GetMotionVectorViewResources(0u);

    AcquireSRWLockExclusive(&g_cacheLock);
    if (g_forceInvalidate.exchange(false, std::memory_order_acq_rel) ||
        bc.isCameraCut ||
        (mvRes.valid && mvRes.historyReset) ||
        (g_lastResScale >= 0 && g_lastResScale != resScaleCfg) ||
        (g_lastInternalW != 0u && (g_lastInternalW != bc.internalW || g_lastInternalH != bc.internalH)) ||
        (g_lastTemporalAaKind != taaKind)) {
        InvalidateAllSlotsLocked();
    }
    g_lastResScale       = resScaleCfg;
    g_lastInternalW      = bc.internalW;
    g_lastInternalH      = bc.internalH;
    g_lastTemporalAaKind = taaKind;

    if (bc.slice == 0u || g_currentBuildDrawLists != bc.drawListsAddr) {
        ++g_buildFrameSeq;
        const uint64_t frameSeq = g_buildFrameSeq;
        const bool photoMode = ru::state::IsPhotoModeActive();

        const float dt = ru::state::GetSmoothedFrameDelta();
        const float fps = (dt > 0.0005f) ? (1.0f / dt) : 60.0f;

        // FPS-aware amortization cadence (staggered so C2 and C3 never spike on the same frame):
        // - C3 (distant 150-350m mountains/skyline): every 6f >= 85 FPS (~15 Hz), 4f >= 55 FPS, 2f < 55 FPS
        // - C2 (mid-distant 45-150m): every 3f >= 85 FPS (~30 Hz, matches game sim tick), 2f >= 50 FPS, 1f < 50 FPS
        // Under FSR, cap C2/C3 cadence at <= 2 frames so stale shadow edges never pulse temporal clipping.
        uint32_t c2Interval = (fps >= 85.0f) ? 3u : ((fps >= 50.0f) ? 2u : 1u);
        uint32_t c3Interval = (fps >= 85.0f) ? 6u : ((fps >= 55.0f) ? 4u : 2u);
        if (temporalAccum && taaKind == TemporalAaKind::Fsr) {
            c2Interval = (std::min)(c2Interval, 2u);
            c3Interval = (std::min)(c3Interval, 2u);
        }

        bool refreshC2 = ShouldRefreshSliceLocked(2u, bc, frameSeq, c2Interval, photoMode);
        bool refreshC3 = (bc.sliceCount >= 4u)
            ? ShouldRefreshSliceLocked(3u, bc, frameSeq, c3Interval, photoMode)
            : true;

        // Stagger C3 by 1 frame if both C2 and C3 would expire purely due to cadence on the same frame
        // (never delay C3 if it's invalid/cut/sun-moved).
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

void RestoreSwappedRtsSeh(ActiveShadowCallState& st) noexcept {
    if (!st.rtsSwapped) {
        return;
    }
    __try {
        if (st.shadowDsvSlotAddr != 0u) {
            *reinterpret_cast<void**>(st.shadowDsvSlotAddr) = st.origShadowDsv;
        }
        if (st.transRtvSlotAddr != 0u) {
            *reinterpret_cast<void**>(st.transRtvSlotAddr) = st.origTransRtv;
        }
        if (st.transDsvSlotAddr != 0u) {
            *reinterpret_cast<void**>(st.transDsvSlotAddr) = st.origTransDsv;
        }
    } __except (ru::seh::RecordFaultFilter(g_faultSwap, GetExceptionCode())) {
    }
    st.rtsSwapped = false;
}

bool SwapRtsForSliceSeh(ActiveShadowCallState& st, uint32_t slice) noexcept {
    if (slice >= kMaxSlices || st.shadowDsvSlotAddr == 0u || st.pinnedDepthDsv[slice] == nullptr) {
        return false;
    }
    __try {
        *reinterpret_cast<void**>(st.shadowDsvSlotAddr) = st.pinnedDepthDsv[slice];
        if (st.transRtvSlotAddr != 0u && st.pinnedTransRtv[slice] != nullptr) {
            *reinterpret_cast<void**>(st.transRtvSlotAddr) = st.pinnedTransRtv[slice];
        }
        if (st.transDsvSlotAddr != 0u) {
            ID3D11DepthStencilView* const tdsv =
                (st.pinnedTransDepthDsv[slice] != nullptr)
                    ? st.pinnedTransDepthDsv[slice]
                    : st.pinnedDepthDsv[slice];
            *reinterpret_cast<void**>(st.transDsvSlotAddr) = tdsv;
        }
        st.rtsSwapped = true;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultSwap, GetExceptionCode())) {
        st.rtsSwapped = true;
        RestoreSwappedRtsSeh(st);
        return false;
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

bool EnsureCachedDepthTargetLocked(
    ID3D11Device* dev,
    CachedSliceSlot& slot,
    const D3D11_TEXTURE2D_DESC& srcTexDesc,
    const D3D11_SHADER_RESOURCE_VIEW_DESC& srcSrvDesc,
    bool wantDirectRender,
    const D3D11_DEPTH_STENCIL_VIEW_DESC* shadowDsvDesc,
    bool needSeparateTransDsv,
    const D3D11_DEPTH_STENCIL_VIEW_DESC* transDsvDesc) noexcept {
    if (dev != g_d3dDevice) {
        ReleaseAllD3dResourcesLocked();
        dev->AddRef();
        g_d3dDevice = dev;
    }

    const bool baseMatch =
        slot.depthTex != nullptr && slot.depthSrv != nullptr &&
        slot.width == srcTexDesc.Width &&
        slot.height == srcTexDesc.Height &&
        slot.texFormat == srcTexDesc.Format &&
        slot.srvFormat == srcSrvDesc.Format;

    if (baseMatch && !wantDirectRender) {
        return true;
    }

    if (baseMatch && wantDirectRender && slot.canDirectRender &&
        slot.depthDsv != nullptr && shadowDsvDesc != nullptr &&
        slot.dsvFormat == shadowDsvDesc->Format &&
        slot.dsvFlags == shadowDsvDesc->Flags) {
        if (!needSeparateTransDsv) {
            return true;
        }
        if (slot.depthTransDsv != nullptr && transDsvDesc != nullptr &&
            slot.transDsvFormat == transDsvDesc->Format &&
            slot.transDsvFlags == transDsvDesc->Flags) {
            return true;
        }
    }

    SafeRelease(slot.depthTransDsv);
    SafeRelease(slot.depthDsv);
    SafeRelease(slot.depthSrv);
    SafeRelease(slot.depthTex);
    slot.valid           = false;
    slot.canDirectRender = false;
    slot.width           = 0u;
    slot.height          = 0u;
    slot.texFormat       = DXGI_FORMAT_UNKNOWN;
    slot.srvFormat       = DXGI_FORMAT_UNKNOWN;
    slot.dsvFormat       = DXGI_FORMAT_UNKNOWN;
    slot.dsvFlags        = 0u;
    slot.transDsvFormat  = DXGI_FORMAT_UNKNOWN;
    slot.transDsvFlags   = 0u;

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
    td.BindFlags          = wantDirectRender
        ? (D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE)
        : D3D11_BIND_SHADER_RESOURCE;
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

    ID3D11DepthStencilView* newDsv = nullptr;
    ID3D11DepthStencilView* newTransDsv = nullptr;
    if (wantDirectRender) {
        if (shadowDsvDesc == nullptr) {
            newSrv->Release();
            newTex->Release();
            return false;
        }
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = *shadowDsvDesc;
        dd.ViewDimension      = D3D11_DSV_DIMENSION_TEXTURE2D;
        dd.Texture2D.MipSlice = 0u;
        if (FAILED(dev->CreateDepthStencilView(newTex, &dd, &newDsv)) || !newDsv) {
            newSrv->Release();
            newTex->Release();
            return false;
        }
        if (needSeparateTransDsv) {
            if (transDsvDesc == nullptr) {
                newDsv->Release();
                newSrv->Release();
                newTex->Release();
                return false;
            }
            D3D11_DEPTH_STENCIL_VIEW_DESC tdd = *transDsvDesc;
            tdd.ViewDimension      = D3D11_DSV_DIMENSION_TEXTURE2D;
            tdd.Texture2D.MipSlice = 0u;
            if (FAILED(dev->CreateDepthStencilView(newTex, &tdd, &newTransDsv)) || !newTransDsv) {
                newDsv->Release();
                newSrv->Release();
                newTex->Release();
                return false;
            }
            slot.transDsvFormat = tdd.Format;
            slot.transDsvFlags  = tdd.Flags;
        }
        slot.dsvFormat       = dd.Format;
        slot.dsvFlags        = dd.Flags;
        slot.canDirectRender = true;
    }

    slot.depthTex      = newTex;
    slot.depthSrv      = newSrv;
    slot.depthDsv      = newDsv;
    slot.depthTransDsv = newTransDsv;
    slot.width         = srcTexDesc.Width;
    slot.height        = srcTexDesc.Height;
    slot.texFormat     = srcTexDesc.Format;
    slot.srvFormat     = srcSrvDesc.Format;
    return true;
}

bool EnsureCachedTransTargetLocked(
    ID3D11Device* dev,
    CachedSliceSlot& slot,
    const D3D11_TEXTURE2D_DESC& srcTexDesc,
    const D3D11_SHADER_RESOURCE_VIEW_DESC& srcSrvDesc,
    bool wantDirectRender,
    const D3D11_RENDER_TARGET_VIEW_DESC* transRtvDesc) noexcept {
    if (dev != g_d3dDevice) {
        ReleaseAllD3dResourcesLocked();
        dev->AddRef();
        g_d3dDevice = dev;
    }

    const bool baseMatch =
        slot.transTex != nullptr && slot.transSrv != nullptr &&
        slot.transWidth == srcTexDesc.Width &&
        slot.transHeight == srcTexDesc.Height &&
        slot.transTexFormat == srcTexDesc.Format &&
        slot.transSrvFormat == srcSrvDesc.Format;

    if (baseMatch && !wantDirectRender) {
        return true;
    }

    if (baseMatch && wantDirectRender && slot.transDirectRender &&
        slot.transRtv != nullptr && transRtvDesc != nullptr &&
        slot.transRtvFormat == transRtvDesc->Format) {
        return true;
    }

    SafeRelease(slot.transRtv);
    SafeRelease(slot.transSrv);
    SafeRelease(slot.transTex);
    slot.hasTransSnapshot  = false;
    slot.transDirectRender = false;
    slot.transWidth        = 0u;
    slot.transHeight       = 0u;
    slot.transTexFormat    = DXGI_FORMAT_UNKNOWN;
    slot.transSrvFormat    = DXGI_FORMAT_UNKNOWN;
    slot.transRtvFormat    = DXGI_FORMAT_UNKNOWN;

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
    td.BindFlags          = wantDirectRender
        ? (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)
        : D3D11_BIND_SHADER_RESOURCE;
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

    ID3D11RenderTargetView* newRtv = nullptr;
    if (wantDirectRender) {
        if (transRtvDesc == nullptr) {
            newSrv->Release();
            newTex->Release();
            return false;
        }
        D3D11_RENDER_TARGET_VIEW_DESC rd = *transRtvDesc;
        rd.ViewDimension      = D3D11_RTV_DIMENSION_TEXTURE2D;
        rd.Texture2D.MipSlice = 0u;
        if (FAILED(dev->CreateRenderTargetView(newTex, &rd, &newRtv)) || !newRtv) {
            newSrv->Release();
            newTex->Release();
            return false;
        }
        slot.transRtvFormat    = rd.Format;
        slot.transDirectRender = true;
    }

    slot.transTex       = newTex;
    slot.transSrv       = newSrv;
    slot.transRtv       = newRtv;
    slot.transWidth     = srcTexDesc.Width;
    slot.transHeight    = srcTexDesc.Height;
    slot.transTexFormat = srcTexDesc.Format;
    slot.transSrvFormat = srcSrvDesc.Format;
    return true;
}

bool RecordZeroCopyMetadataSeh(uint32_t slice) noexcept {
    if (slice < kMinCachedSlice || slice >= kMaxSlices || !g_activeDraw.active) {
        return false;
    }

    std::array<float, 16>                           snapMat{};
    std::array<uint8_t, kSizeShadowSliceRenderView> snapRv{};
    float                                           snapBoxW = 150.0f;

    __try {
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
    } __except (ru::seh::RecordFaultFilter(g_faultCopy, GetExceptionCode())) {
        return false;
    }

    uint32_t logW = 0u;
    uint32_t logH = 0u;
    DXGI_FORMAT logFmt = DXGI_FORMAT_UNKNOWN;
    bool ok = false;

    AcquireSRWLockExclusive(&g_cacheLock);
    CachedSliceSlot& slot = g_slots[slice];
    if (slot.depthTex != nullptr && slot.depthSrv != nullptr && slot.canDirectRender) {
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
        slot.hasTransTex      = g_activeDraw.hasLiveTransTex;
        slot.hasTransSnapshot = g_activeDraw.hasLiveTransTex &&
            (slot.transTex != nullptr && slot.transSrv != nullptr && slot.transDirectRender);
        slot.valid            = true;
        logW                  = slot.width;
        logH                  = slot.height;
        logFmt                = slot.texFormat;
        ok                    = true;
    }
    ReleaseSRWLockExclusive(&g_cacheLock);

    if (ok && !g_loggedActive.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "ShadowCascadeCache: active zero-copy direct-render caching (C2/C3, res=%ux%u, fmt=%u, slices=%u, trans=%d).",
            logW,
            logH,
            static_cast<unsigned>(logFmt),
            g_activeDraw.sliceCount,
            g_activeDraw.transEnable ? 1 : 0);
    }
    return ok;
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
    const char* failTag = nullptr;

    std::array<float, 16>                           snapMat{};
    std::array<uint8_t, kSizeShadowSliceRenderView> snapRv{};
    float                                           snapBoxW = 150.0f;

    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            failTag = "bad_view_or_rc";
            return false;
        }
        d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!d3dCtx || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            failTag = "null_d3dctx";
            return false;
        }

        const uintptr_t fbDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewShadowTex);
        if (!ru::seh::IsPlausibleUserPtr(fbDepthObj)) {
            failTag = "null_fbDepthObj";
            return false;
        }
        liveDepthTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbDepthObj + kOffDx11TexD3dResource);
        liveDepthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbDepthObj + kOffDx11TexSrvPrimary);
        if (!liveDepthTex || !liveDepthSrv ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthTex)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthSrv))) {
            failTag = "null_depth_tex_or_srv";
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
            failTag = "bad_lightView";
            return false;
        }
        const uintptr_t sliceSlotAddr = lightViewAddr + kOffLightViewSliceBase +
                                        static_cast<uintptr_t>(slice) * kOffLightViewSliceStride;
        const uintptr_t sliceObjAddr = *reinterpret_cast<const uintptr_t*>(sliceSlotAddr);
        if (!ru::seh::IsPlausibleUserPtr(sliceObjAddr)) {
            failTag = "bad_sliceObj";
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
        if (!g_loggedSnapFail.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("ShadowCascadeCache: SnapshotRefreshedSliceSeh SEH exception on slice %u.", slice);
        }
        return false;
    }

    if (!haveDepth || !dev) {
        SafeRelease(dev);
        if (!g_loggedSnapFail.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("ShadowCascadeCache: SnapshotRefreshedSliceSeh failed (%s, slice=%u).",
                      failTag ? failTag : "no_dev", slice);
        }
        return false;
    }

    ID3D11Texture2D* dstDepthTex = nullptr;
    ID3D11Texture2D* dstTransTex = nullptr;
    bool ok = false;

    AcquireSRWLockExclusive(&g_cacheLock);
    CachedSliceSlot& slot = g_slots[slice];
    const bool depthReady = EnsureCachedDepthTargetLocked(
        dev, slot, depthTd, depthSd, false, nullptr, false, nullptr);

    bool transReady = false;
    if (depthReady && haveTrans) {
        transReady = EnsureCachedTransTargetLocked(
            dev, slot, transTd, transSd, false, nullptr);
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
        slot.hasTransTex      = haveTrans;
        slot.hasTransSnapshot = transReady;
        slot.valid            = true;
        ok                    = true;
    }
    ReleaseSRWLockExclusive(&g_cacheLock);

    if (!ok && !g_loggedSnapFail.exchange(true, std::memory_order_acq_rel)) {
        log::Warn("ShadowCascadeCache: EnsureCachedDepthTargetLocked failed (slice=%u, %ux%u texFmt=%u srvFmt=%u).",
                  slice, depthTd.Width, depthTd.Height,
                  static_cast<unsigned>(depthTd.Format), static_cast<unsigned>(depthSd.Format));
    }

    if (ok) {
        __try {
            d3dCtx->CopySubresourceRegion(dstDepthTex, 0u, 0u, 0u, 0u, liveDepthTex, 0u, nullptr);
            if (dstTransTex != nullptr && liveTransTex != nullptr) {
                d3dCtx->CopySubresourceRegion(dstTransTex, 0u, 0u, 0u, 0u, liveTransTex, 0u, nullptr);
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
            "ShadowCascadeCache: active far-cascade caching (copy fallback, C2/C3, res=%ux%u, fmt=%u, slices=%u, trans=%d).",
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
    if (g_activeDraw.rtsSwapped) {
        RestoreSwappedRtsSeh(g_activeDraw);
    }
    const uint32_t slice = static_cast<uint32_t>(ctx.r15 & 0xFFFFFFFFULL);
    if (slice >= kMaxSlices) {
        return;
    }
    if ((g_activeDraw.skipMask & (1u << slice)) != 0u) {
        // Skip shadow RTS bind, ClearDepthStencilView, opaque geometry draw, and trans shadow draw;
        // jump straight to binding shadowAccum RTS (view+0x1B0) for drawShadowAccumSlice.
        ctx.rip = kAddrDrawShadowsBindAccum;
        return;
    }
    if ((g_activeDraw.zeroCopyMask & (1u << slice)) != 0u) {
        // Redirect Frostbite's shared shadow RTS directly to our cached slice DSV (+ optional trans RTV/DSV)
        // so this refresh renders straight into the cache with zero CopySubresourceRegion overhead.
        (void)SwapRtsForSliceSeh(g_activeDraw, slice);
    }
}

void OnDrawShadowsPostRenderMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_activeDraw.active) {
        return;
    }
    const uint32_t slice = static_cast<uint32_t>(ctx.r15 & 0xFFFFFFFFULL);
    if (g_activeDraw.rtsSwapped) {
        RestoreSwappedRtsSeh(g_activeDraw);
        if (slice < kMaxSlices) {
            // Even if metadata snap fails, GPU already rendered this slice into our cached texture,
            // so PreAccum must bind the cached SRV rather than Frostbite's unrendered shared texture.
            g_activeDraw.zeroCopyRenderedMask |= (1u << slice);
            (void)RecordZeroCopyMetadataSeh(slice);
        }
        return;
    }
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

        void* const origDepthA8 = *reinterpret_cast<void* const*>(fbDepthObj + kOffDx11TexSrvLinear);
        void* const origDepthB0 = *reinterpret_cast<void* const*>(fbDepthObj + kOffDx11TexSrvPrimary);
        g_activeDraw.origDepthSrvA8     = origDepthA8;
        g_activeDraw.origDepthSrvB0     = origDepthB0;
        g_activeDraw.swappedDepthTexObj = fbDepthObj;
        g_activeDraw.srvSwapped         = true;
        *reinterpret_cast<void**>(fbDepthObj + kOffDx11TexSrvLinear)  = cachedDepth;
        *reinterpret_cast<void**>(fbDepthObj + kOffDx11TexSrvPrimary) = cachedDepth;
        ClearRenderCtxPsTexCacheEntrySeh(renderCtxAddr, fbDepthObj);

        if (g_activeDraw.transEnable && cachedTrans != nullptr) {
            const uintptr_t fbTransObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewTransShadowTex);
            if (ru::seh::IsPlausibleUserPtr(fbTransObj)) {
                void* const origTransA8 = *reinterpret_cast<void* const*>(fbTransObj + kOffDx11TexSrvLinear);
                void* const origTransB0 = *reinterpret_cast<void* const*>(fbTransObj + kOffDx11TexSrvPrimary);
                g_activeDraw.origTransSrvA8     = origTransA8;
                g_activeDraw.origTransSrvB0     = origTransB0;
                g_activeDraw.swappedTransTexObj = fbTransObj;
                *reinterpret_cast<void**>(fbTransObj + kOffDx11TexSrvLinear)  = cachedTrans;
                *reinterpret_cast<void**>(fbTransObj + kOffDx11TexSrvPrimary) = cachedTrans;
                ClearRenderCtxPsTexCacheEntrySeh(renderCtxAddr, fbTransObj);
            }
        }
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
    const uint32_t cachedSrvMask = g_activeDraw.skipMask | g_activeDraw.zeroCopyRenderedMask;
    if (slice >= kMaxSlices || ((cachedSrvMask & (1u << slice)) == 0u)) {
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

bool DoesViewMatchResource(ID3D11View* view, ID3D11Resource* expected) noexcept {
    if (!view || !expected) {
        return false;
    }
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    const bool match = (res != nullptr && res == expected);
    if (res != nullptr) {
        res->Release();
    }
    return match;
}

struct DrawHeaderInfo {
    uintptr_t                       worldRenderer       = 0u;
    uintptr_t                       renderCtx           = 0u;
    uintptr_t                       view                = 0u;
    uintptr_t                       lightView           = 0u;
    uint32_t                        sliceCount          = 0u;
    bool                            transEnable         = false;
    bool                            hasLiveTransTex     = false;
    bool                            is16Bit             = false;
    bool                            keepShadowSlices    = false;
    float                           viewDistance        = 0.0f;
    float                           sunDir[3]           = {0.0f, 0.0f, 0.0f};
    float                           camPos[3]           = {0.0f, 0.0f, 0.0f};
    D3D11_TEXTURE2D_DESC            liveDepthTd{};
    D3D11_SHADER_RESOURCE_VIEW_DESC liveDepthSd{};
    D3D11_TEXTURE2D_DESC            liveTransTd{};
    D3D11_SHADER_RESOURCE_VIEW_DESC liveTransSd{};
    uint32_t                        nonNullDlMask       = 0u;
    uint32_t                        validSkipMask       = 0u;

    // Self-verified zero-copy direct-render RTS probe results:
    bool                            zeroCopyReady       = false;
    uintptr_t                       shadowDsvSlotAddr   = 0u;
    void*                           origShadowDsv       = nullptr;
    D3D11_DEPTH_STENCIL_VIEW_DESC   shadowDsvDesc{};
    uintptr_t                       transRtvSlotAddr    = 0u;
    void*                           origTransRtv        = nullptr;
    D3D11_RENDER_TARGET_VIEW_DESC   transRtvDesc{};
    uintptr_t                       transDsvSlotAddr    = 0u;
    void*                           origTransDsv        = nullptr;
    D3D11_DEPTH_STENCIL_VIEW_DESC   transDsvDesc{};
    bool                            needSeparateTransDsv = false;
    ID3D11Device*                   dev                 = nullptr;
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
        auto* liveDepthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbDepthObj + kOffDx11TexSrvPrimary);
        if (!liveDepthTex || !liveDepthSrv ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthTex)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthSrv))) {
            return false;
        }
        liveDepthTex->GetDesc(&out.liveDepthTd);
        liveDepthSrv->GetDesc(&out.liveDepthSd);

        out.worldRenderer    = wrAddr;
        out.renderCtx        = renderCtxAddr;
        out.view             = viewAddr;
        out.lightView        = lightViewAddr;
        out.sliceCount       = sliceCount;
        out.transEnable      = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsTransShadowEnable) != 0u);
        out.is16Bit          = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsDxShadow16BitEnable) != 0u);
        out.keepShadowSlices = (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsKeepShadowSlices) != 0u);
        out.viewDistance     = *reinterpret_cast<const float*>(wrsAddr + kOffWrsShadowViewDistance);

        ID3D11Texture2D* liveTransTex = nullptr;
        if (out.transEnable) {
            const uintptr_t fbTransObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewTransShadowTex);
            if (ru::seh::IsPlausibleUserPtr(fbTransObj)) {
                auto* tTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbTransObj + kOffDx11TexD3dResource);
                auto* tSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbTransObj + kOffDx11TexSrvPrimary);
                if (tTex && tSrv &&
                    ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(tTex)) &&
                    ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(tSrv))) {
                    tTex->GetDesc(&out.liveTransTd);
                    tSrv->GetDesc(&out.liveTransSd);
                    liveTransTex        = tTex;
                    out.hasLiveTransTex = true;
                }
            }
        }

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

        // Probe Frostbite's shared shadow RTS (+0x350) and optional trans shadow RTS (+0x380)
        // when any cached cascade needs refresh (and keepShadowSlices debug copy is off).
        if (out.nonNullDlMask != 0u && !out.keepShadowSlices) {
            bool shadowOk = false;
            const uintptr_t shadowRts = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewShadowRts);
            if (ru::seh::IsPlausibleUserPtr(shadowRts)) {
                const uintptr_t shifts[2] = {0ULL, kDx11RtSubtypeShift};
                for (uintptr_t shift : shifts) {
                    const uint32_t numRtvs = *reinterpret_cast<const uint32_t*>(shadowRts + shift + kOffDx11RtNumRtvs);
                    const uintptr_t slotAddr = shadowRts + shift + kOffDx11RtDsv;
                    auto* dsv = *reinterpret_cast<ID3D11DepthStencilView* const*>(slotAddr);
                    if (numRtvs == 0u && dsv &&
                        ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dsv)) &&
                        DoesViewMatchResource(dsv, liveDepthTex)) {
                        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
                        dsv->GetDesc(&dd);
                        if (dd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D && dd.Texture2D.MipSlice == 0u) {
                            out.shadowDsvSlotAddr = slotAddr;
                            out.origShadowDsv     = dsv;
                            out.shadowDsvDesc     = dd;
                            shadowOk              = true;
                            break;
                        }
                    }
                }
            }

            bool transOk = !out.hasLiveTransTex;
            if (shadowOk && out.hasLiveTransTex && liveTransTex != nullptr) {
                const uintptr_t transRts = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewTransShadowRts);
                if (ru::seh::IsPlausibleUserPtr(transRts)) {
                    const uintptr_t shifts[2] = {0ULL, kDx11RtSubtypeShift};
                    for (uintptr_t shift : shifts) {
                        const uint32_t numRtvs = *reinterpret_cast<const uint32_t*>(transRts + shift + kOffDx11RtNumRtvs);
                        const uintptr_t rtvSlotAddr = transRts + shift + kOffDx11RtRtv0;
                        auto* rtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(rtvSlotAddr);
                        if (numRtvs >= 1u && numRtvs <= 8u && rtv &&
                            ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rtv)) &&
                            DoesViewMatchResource(rtv, liveTransTex)) {
                            D3D11_RENDER_TARGET_VIEW_DESC rd{};
                            rtv->GetDesc(&rd);
                            if (rd.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || rd.Texture2D.MipSlice != 0u) {
                                break;
                            }
                            const uintptr_t dsvSlotAddr = transRts + shift + kOffDx11RtDsv;
                            auto* tdsv = *reinterpret_cast<ID3D11DepthStencilView* const*>(dsvSlotAddr);
                            bool tdsvOk = true;
                            if (tdsv != nullptr) {
                                if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(tdsv)) ||
                                    !DoesViewMatchResource(tdsv, liveDepthTex)) {
                                    tdsvOk = false;
                                } else {
                                    D3D11_DEPTH_STENCIL_VIEW_DESC tdd{};
                                    tdsv->GetDesc(&tdd);
                                    if (tdd.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D ||
                                        tdd.Texture2D.MipSlice != 0u) {
                                        tdsvOk = false;
                                    } else {
                                        out.transDsvSlotAddr = dsvSlotAddr;
                                        out.origTransDsv     = tdsv;
                                        out.transDsvDesc     = tdd;
                                        out.needSeparateTransDsv =
                                            (tdd.Format != out.shadowDsvDesc.Format) ||
                                            (tdd.Flags != out.shadowDsvDesc.Flags);
                                    }
                                }
                            }
                            if (tdsvOk) {
                                out.transRtvSlotAddr = rtvSlotAddr;
                                out.origTransRtv     = rtv;
                                out.transRtvDesc     = rd;
                                transOk              = true;
                            }
                            break;
                        }
                    }
                }
            }

            if (shadowOk && transOk) {
                auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
                if (d3dCtx && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
                    d3dCtx->GetDevice(&out.dev);
                    out.zeroCopyReady = (out.dev != nullptr);
                }
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        SafeRelease(out.dev);
        out.zeroCopyReady = false;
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
        SafeRelease(hdr.dev);
        return false;
    }

    g_activeDraw.worldRenderer     = hdr.worldRenderer;
    g_activeDraw.renderCtx         = hdr.renderCtx;
    g_activeDraw.view              = hdr.view;
    g_activeDraw.lightView         = hdr.lightView;
    g_activeDraw.sliceCount        = hdr.sliceCount;
    g_activeDraw.transEnable       = hdr.transEnable;
    g_activeDraw.hasLiveTransTex   = hdr.hasLiveTransTex;
    g_activeDraw.is16Bit           = hdr.is16Bit;
    g_activeDraw.viewDistance      = hdr.viewDistance;
    g_activeDraw.sunDir[0]         = hdr.sunDir[0];
    g_activeDraw.sunDir[1]         = hdr.sunDir[1];
    g_activeDraw.sunDir[2]         = hdr.sunDir[2];
    g_activeDraw.camPos[0]         = hdr.camPos[0];
    g_activeDraw.camPos[1]         = hdr.camPos[1];
    g_activeDraw.camPos[2]         = hdr.camPos[2];
    g_activeDraw.shadowDsvSlotAddr = hdr.shadowDsvSlotAddr;
    g_activeDraw.origShadowDsv     = hdr.origShadowDsv;
    g_activeDraw.transRtvSlotAddr  = hdr.transRtvSlotAddr;
    g_activeDraw.origTransRtv      = hdr.origTransRtv;
    g_activeDraw.transDsvSlotAddr  = hdr.transDsvSlotAddr;
    g_activeDraw.origTransDsv      = hdr.origTransDsv;
    g_activeDraw.rtsSwapped        = false;
    g_activeDraw.zeroCopyMask      = 0u;
    g_activeDraw.zeroCopyRenderedMask = 0u;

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
        if (hdr.hasLiveTransTex && (!slot.hasTransSnapshot || slot.transSrv == nullptr)) {
            continue;
        }

        frozenMats[s] = slot.worldToShadow;
        frozenRvs[s]  = slot.renderViewBytes;
        g_activeDraw.pinnedDepthSrv[s] = slot.depthSrv;
        g_activeDraw.pinnedDepthSrv[s]->AddRef();
        if (hdr.hasLiveTransTex && slot.transSrv != nullptr) {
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

    // Prepare zero-copy direct-render targets for refreshed C2/C3 slices before the loop starts
    // so Frostbite renders directly into our cached DSV (+ optional trans RTV) with 0 MB copied.
    uint32_t zeroCopyMask = 0u;
    if (refreshMask != 0u && hdr.zeroCopyReady && hdr.dev != nullptr) {
        AcquireSRWLockExclusive(&g_cacheLock);
        for (uint32_t s = kMinCachedSlice; s < hdr.sliceCount; ++s) {
            if ((refreshMask & (1u << s)) == 0u) {
                continue;
            }
            CachedSliceSlot& slot = g_slots[s];
            const bool depthOk = EnsureCachedDepthTargetLocked(
                hdr.dev,
                slot,
                hdr.liveDepthTd,
                hdr.liveDepthSd,
                true,
                &hdr.shadowDsvDesc,
                hdr.needSeparateTransDsv,
                hdr.needSeparateTransDsv ? &hdr.transDsvDesc : nullptr);
            if (!depthOk || slot.depthDsv == nullptr || slot.depthSrv == nullptr) {
                continue;
            }
            bool transOk = true;
            if (hdr.hasLiveTransTex) {
                transOk = EnsureCachedTransTargetLocked(
                    hdr.dev,
                    slot,
                    hdr.liveTransTd,
                    hdr.liveTransSd,
                    true,
                    &hdr.transRtvDesc) && (slot.transRtv != nullptr) && (slot.transSrv != nullptr);
            }
            if (!transOk) {
                continue;
            }

            g_activeDraw.pinnedDepthDsv[s] = slot.depthDsv;
            g_activeDraw.pinnedDepthDsv[s]->AddRef();
            if (hdr.needSeparateTransDsv && slot.depthTransDsv != nullptr) {
                g_activeDraw.pinnedTransDepthDsv[s] = slot.depthTransDsv;
                g_activeDraw.pinnedTransDepthDsv[s]->AddRef();
            }
            g_activeDraw.pinnedDepthSrv[s] = slot.depthSrv;
            g_activeDraw.pinnedDepthSrv[s]->AddRef();
            if (hdr.hasLiveTransTex) {
                g_activeDraw.pinnedTransRtv[s] = slot.transRtv;
                g_activeDraw.pinnedTransRtv[s]->AddRef();
                g_activeDraw.pinnedTransSrv[s] = slot.transSrv;
                g_activeDraw.pinnedTransSrv[s]->AddRef();
            }
            zeroCopyMask |= (1u << s);
        }
        ReleaseSRWLockExclusive(&g_cacheLock);
    }

    SafeRelease(hdr.dev);
    g_activeDraw.zeroCopyMask = zeroCopyMask;
    g_activeDraw.active       = true;
    return true;
}

void CleanupActiveDrawStateSeh() noexcept {
    RestoreSwappedRtsSeh(g_activeDraw);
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
        SafeRelease(g_activeDraw.pinnedDepthDsv[s]);
        SafeRelease(g_activeDraw.pinnedTransDepthDsv[s]);
        SafeRelease(g_activeDraw.pinnedTransRtv[s]);
        g_activeDraw.sliceObjAddr[s] = 0u;
    }

    g_activeDraw.swappedGeoMask       = 0u;
    g_activeDraw.skipMask             = 0u;
    g_activeDraw.refreshMask          = 0u;
    g_activeDraw.zeroCopyMask         = 0u;
    g_activeDraw.zeroCopyRenderedMask = 0u;
    g_activeDraw.shadowDsvSlotAddr    = 0u;
    g_activeDraw.origShadowDsv        = nullptr;
    g_activeDraw.transRtvSlotAddr     = 0u;
    g_activeDraw.origTransRtv         = nullptr;
    g_activeDraw.transDsvSlotAddr     = 0u;
    g_activeDraw.origTransDsv         = nullptr;
    g_activeDraw.active               = false;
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
    (void)validatedSkip;

    g_drawOutdoorShadowsHook->call<void>(wr, renderCtx, view, lightParams, drawLists);

    if (prepared || g_activeDraw.active || g_activeDraw.swappedGeoMask != 0u) {
        CleanupActiveDrawStateSeh();
    }
}

} // namespace

void InvalidateShadowCascadeCache() noexcept {
    g_forceInvalidate.store(true, std::memory_order_release);
}

void InstallShadowCascadeCache() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnWorldRenderSettingsSync([](const ru::events::WorldRenderSyncEvent& evt) {
        if (evt.shadowTargetsChanged) {
            InvalidateShadowCascadeCache();
        }
    });
    ru::events::RegisterOnCleanExit([]() {
        g_shuttingDown.store(true, std::memory_order_release);
        AcquireSRWLockExclusive(&g_cacheLock);
        ReleaseAllD3dResourcesLocked();
        ReleaseSRWLockExclusive(&g_cacheLock);
    });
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

    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrSetupSunShadowSlicesMid,
            kAddrSetupSunShadowSlicesBeg,
            kAddrSetupSunShadowSlicesEnd,
            "WorldRenderer::setupSunShadowSlices (unjitter)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrRenderViewSetViewportOff,
            kSigSetViewportOffset,
            sizeof(kSigSetViewportOffset),
            "ShadowCascadeCache::SetViewportOffset")) {
        g_canCallSetViewportOffset.store(true, std::memory_order_release);
        ru::hooks::HookTransaction unjitTx;
        unjitTx.SetDrainCounter(&g_activeCalls, 200u);
        if (unjitTx.AddMidVerified(
                g_setupSunShadowSlicesHook,
                kAddrSetupSunShadowSlicesMid,
                kSigSetupSunShadowSlicesMid,
                sizeof(kSigSetupSunShadowSlicesMid),
                &OnSetupSunShadowSlicesMid,
                "WorldRenderer::setupSunShadowSlices unjitter")) {
            unjitTx.Commit();
            log::Info("ShadowCascadeCache: armed unjittered sun-cascade frustum hook @ 0x%llX.",
                      static_cast<unsigned long long>(kAddrSetupSunShadowSlicesMid));
        } else {
            unjitTx.Rollback();
            g_canCallSetViewportOffset.store(false, std::memory_order_release);
            log::Warn("ShadowCascadeCache: setupSunShadowSlices mid-hook verification failed; rolled back.");
        }
    }

    log::Info("ShadowCascadeCache: armed Sun CSM far-cascade (C2/C3) caching hooks (Default + Unleashed).");
}

} // namespace ru::display
