// SPDX-License-Identifier: MIT
#include "display/ArOverlayFix.h"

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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

constexpr uintptr_t kExeScanStart = 0x140000000ULL;
constexpr uintptr_t kRdataStart   = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd     = 0x1419F0288ULL;

// Verified RacingFeatures post-tonemap AR road overlay pass (.pdata + prologue):
// - 0x1406A3980..0x1406A39F6: RacingFeatures::drawAROverlays (called from WorldRenderer::drawView @ 0x1406E2714
//   after resampling into the unscaled output RenderTarget [wrView+0x329C0] with viewport [wrView+0x329D0]).
//   Vanilla RacingFeatures::ctor (0x1406984EF..0x1406984FB) mistakenly copied the ResolutionScale-multiplied
//   G-Buffer viewport [rf+0x40] into [rf+0x50], causing drawJumpArcs (0x1406A4528), drawJunctionDirections
//   (0x1406A4A7C / 0x1406A4D18), and drawStartRegions (0x1406A5E8D -> startRegionVolume 0x1406A57F0) to bind
//   a scaled RSSetViewports (0x14060A25F) against an unscaled RenderTarget & cb2[1] screenSize (0x140609A90).
constexpr uintptr_t kAddrRacingFeaturesDrawArOverlays    = 0x1406A3980ULL;
constexpr uintptr_t kAddrRacingFeaturesDrawArOverlaysEnd = 0x1406A39F6ULL;

// Verified ClientUIScreenRenderEntity::update billboard transform chunk (.pdata 0x14039DEE0..0x14039E64C, NFS-MED-08):
// Two unguarded `1.0f / sqrt(lenSq)` normalizations for UIScreenViewMode == 2 (world-space camera-facing billboards):
// - 0x14039E12D: dir = normalize(camPos - screenPos) in xmm12 (divides by 0 when camPos == screenPos)
// - 0x14039E1C0: right = normalize(cross(dir, up)) in xmm3 (divides by 0 when camera is directly above/below screen, e.g. PhotoMode)
constexpr uintptr_t kAddrUiScreenBillboardBegin     = 0x14039DEE0ULL;
constexpr uintptr_t kAddrUiScreenBillboardEnd       = 0x14039E64CULL;
constexpr uintptr_t kAddrUiScreenBillboardDirNorm   = 0x14039E12DULL;
constexpr uintptr_t kAddrUiScreenBillboardRightNorm = 0x14039E1C0ULL;

// Verified RenderView jitter & matrix refresh routines for post-SMAA-T2x AR overlay de-jitter:
// - 0x1405AF660: RenderView::setJitterOffset (37-byte leaf: writes float2 [rcx+0x40], sets [rcx+0x90] |= 9)
// - 0x1405B22C0..0x1405B278E: RenderView::updateMatrices (rebuilds projection/viewProj matrices from [rcx+0x40])
constexpr uintptr_t kAddrRenderViewSetJitterOffset       = 0x1405AF660ULL;
constexpr uintptr_t kAddrRenderViewUpdateMatrices        = 0x1405B22C0ULL;
constexpr uintptr_t kAddrRenderViewUpdateMatricesEnd     = 0x1405B278EULL;
constexpr size_t    kOffRenderViewJitterOffset           = 0x40ULL;
constexpr size_t    kOffRenderViewDirtyFlags             = 0x90ULL;

// Verified RacingFeatures / Dx11RenderContext / Dx11RenderTarget / Dx11Texture offsets for
// on-demand de-jittered SV_Depth resampling when ResolutionScale != 100% detaches scene depth
// ([wrView+0xE8/+0x508], W_int x H_int) from SwapChain default depth ([outputRT+0x68], W_out x H_out):
constexpr uintptr_t kRacingFeaturesViewStride            = 0x37070ULL;
constexpr uintptr_t kOffRfJumpArcsBegin                  = 0x4180ULL;  // +0x00 begin, +0x08 end (0x1406A4499)
constexpr uintptr_t kOffRfJunctionSignsBegin             = 0x4520ULL;  // +0x00 begin, +0x08 end (0x1406A49E3)
constexpr uintptr_t kOffRfJunctionFloorsBegin            = 0x4AC0ULL;  // +0x00 begin, +0x08 end (0x1406A4C89)
constexpr uintptr_t kOffRfStartRegionsBegin              = 0x370A0ULL; // +0x00 begin, +0x08 end (0x1406A5DF2)
constexpr uintptr_t kOffRenderCtxD3dContext              = 0x18ULL;    // ID3D11DeviceContext* (0x1405F66D4)
constexpr uintptr_t kOffRenderCtxActiveRt                = 0x28ULL;    // Dx11RenderTarget* (0x1405F668F)
constexpr uintptr_t kOffRenderTargetDsv                  = 0x68ULL;    // ID3D11DepthStencilView* (0x14001FBF0)
constexpr uintptr_t kOffDx11TextureSrv                   = 0xB0ULL;    // ID3D11ShaderResourceView* (0x1405F649D)

// Frostbite 3 16-byte ShaderViewport ("shaderState/viewport", verified @ 0x14060A1F2..0x14060A254):
struct FrostbiteShaderViewport {
    uint16_t x;      // +0x00
    uint16_t y;      // +0x02
    uint16_t width;  // +0x04
    uint16_t height; // +0x06
    float    minZ;   // +0x08
    float    maxZ;   // +0x0C
};
static_assert(sizeof(FrostbiteShaderViewport) == 0x10, "Wrong FrostbiteShaderViewport size!");

struct SavedArOverlayJitter {
    bool  modified;
    float x;
    float y;
};

struct alignas(16) ArDepthResampleCb {
    float   invOutSize[2];    // (1.0f / W_out, 1.0f / H_out)
    float   srcSize[2];       // (float(W_int), float(H_int))
    float   uvJitterDelta[2]; // (-savedJitter.x, +savedJitter.y)
    int32_t maxSrcTexel[2];   // (int(W_int) - 1, int(H_int) - 1)
};
static_assert(sizeof(ArDepthResampleCb) == 32, "Wrong ArDepthResampleCb size!");

struct ArDepthResampleTargets {
    ID3D11DeviceContext*      d3dCtx;
    ID3D11DepthStencilView*   outDsv;
    ID3D11ShaderResourceView* srcSrv;
};

struct ArDepthResampleResources {
    ID3D11VertexShader*      vs;
    ID3D11PixelShader*       ps;
    ID3D11Buffer*            cb;
    ID3D11DepthStencilState* dsState;
    ID3D11RasterizerState*   rsState;
};

using FnRenderContextGetViewport     = const FrostbiteShaderViewport*(__fastcall*)(void* renderCtx);
using FnRenderViewSetJitterOffset    = void(__fastcall*)(void* renderView, const float* jitterXY);
using FnRenderViewUpdateMatrices     = void(__fastcall*)(void* renderView);

// Dynamically resolved D3DCompile signature (zero static d3dcompiler link dependency):
using FnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const void* pDefines,
    void* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

constexpr const char kArDepthResampleVsHlsl[] = R"HLSL(
float4 main(uint vid : SV_VertexID) : SV_Position {
    float2 uv = float2((vid << 1) & 2, vid & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)HLSL";

constexpr const char kArDepthResamplePsHlsl[] = R"HLSL(
cbuffer ArDepthResampleCb : register(b0) {
    float2 invOutSize;
    float2 srcSize;
    float2 uvJitterDelta;
    int2   maxSrcTexel;
};
Texture2D<float> srcDepthTex : register(t0);
float main(float4 pos : SV_Position) : SV_Depth {
    float2 uv = pos.xy * invOutSize + uvJitterDelta;
    int2 tc = clamp(int2(uv * srcSize), int2(0, 0), maxSrcTexel);
    return srcDepthTex.Load(int3(tc, 0));
}
)HLSL";

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookInline> g_drawArOverlaysHook{};
ru::NoDestruct<SafetyHookMid>    g_uiBillboardDirNormHook{};
ru::NoDestruct<SafetyHookMid>    g_uiBillboardRightNormHook{};
std::atomic<bool>              g_canCallRenderViewUpdateMatrices{false};
std::atomic<bool>              g_canCallRenderViewSetJitterOffset{false};

SRWLOCK                        g_arDepthD3dLock     = SRWLOCK_INIT;
ID3D11Device*                  g_arDepthDevice      = nullptr;
ID3D11VertexShader*            g_arDepthVs          = nullptr;
ID3D11PixelShader*             g_arDepthPs          = nullptr;
ID3D11Buffer*                  g_arDepthCb          = nullptr;
ID3D11DepthStencilState*       g_arDepthDsState     = nullptr;
ID3D11RasterizerState*         g_arDepthRsState     = nullptr;
bool                           g_arDepthInitFailed  = false;
HMODULE                        g_arDepthCompilerMod = nullptr;
std::atomic<uint32_t>          g_activeArOverlayHookCalls{0};
std::atomic<bool>              g_installed{false};
std::atomic<bool>              g_shuttingDownArOverlay{false};
std::atomic<bool>              g_loggedFirstArDepthResample{false};

ru::seh::FaultSite g_syncViewportFault{"ArOverlayFix::SyncViewport"};
ru::seh::FaultSite g_hasOverlaysFault{"ArOverlayFix::HasVisibleOverlays"};
ru::seh::FaultSite g_extractTargetsFault{"ArOverlayFix::ExtractDepthTargets"};
ru::seh::FaultSite g_readJitterFault{"ArOverlayFix::ReadJitter"};
ru::seh::FaultSite g_clearJitterFault{"ArOverlayFix::ClearJitter"};
ru::seh::FaultSite g_restoreJitterFault{"ArOverlayFix::RestoreJitter"};

void SyncRacingFeaturesOverlayViewportSeh(void* racingFeatures, void* renderCtx) noexcept {
    const auto rfAddr  = reinterpret_cast<uintptr_t>(racingFeatures);
    const auto ctxAddr = reinterpret_cast<uintptr_t>(renderCtx);
    if (!ru::seh::IsPlausibleUserPtr(rfAddr) || !ru::seh::IsPlausibleUserPtr(ctxAddr)) {
        return;
    }

    __try {
        // Verify IRenderContext vtable in .rdata (Dx11RenderContext @ 0x1414E51B0, vt[+0x38] = 0x140666DF0 getViewport,
        // same virtual call WorldRenderer::drawDecalVolumes uses @ 0x1406D91A0).
        const uintptr_t ctxVft = *reinterpret_cast<const uintptr_t*>(ctxAddr);
        if (!mem::IsRangeWithin(ctxVft, 0x40ULL, kRdataStart, kRdataEnd)) {
            return;
        }
        const uintptr_t fnGetVpAddr = *reinterpret_cast<const uintptr_t*>(ctxVft + 0x38ULL);
        if (!mem::IsRangeWithin(fnGetVpAddr, 1ULL, kExeScanStart, kRdataStart)) {
            return;
        }

        const FrostbiteShaderViewport* activeVp =
            reinterpret_cast<FnRenderContextGetViewport>(fnGetVpAddr)(renderCtx);
        const auto vpAddr = reinterpret_cast<uintptr_t>(activeVp);
        if (!ru::seh::IsPlausibleUserPtr(vpAddr) ||
            activeVp->width == 0 || activeVp->height == 0) {
            return;
        }

        // Keep [RacingFeatures+0x40] untouched for G-Buffer decalRibbon (0x1406A3B4E), and synchronize
        // [RacingFeatures+0x50] to the unscaled output viewport bound on renderCtx ([wrView+0x329D0]) so
        // RSSetViewports (0x14060A25F) matches the bound output RenderTarget & cb2[1] screenSize (0x140609A90)
        // across all ResolutionScale steps (50%..150%).
        auto* overlayVp = reinterpret_cast<FrostbiteShaderViewport*>(rfAddr + 0x50ULL);
        if (std::memcmp(overlayVp, activeVp, sizeof(FrostbiteShaderViewport)) != 0) {
            std::memcpy(overlayVp, activeVp, sizeof(FrostbiteShaderViewport));
        }
    } __except (ru::seh::RecordFaultFilter(g_syncViewportFault, GetExceptionCode())) {
    }
}

bool HasAnyVisibleArOverlaysSeh(void* racingFeatures, uint32_t viewIndex) noexcept {
    if (viewIndex >= 2U) {
        return true; // Safe fallback for unexpected view index
    }
    const auto rfAddr = reinterpret_cast<uintptr_t>(racingFeatures);
    if (!ru::seh::IsPlausibleUserPtr(rfAddr)) {
        return true;
    }

    __try {
        const uintptr_t viewBase = rfAddr + static_cast<uintptr_t>(viewIndex) * kRacingFeaturesViewStride;
        static constexpr uintptr_t kVectorOffsets[4] = {
            kOffRfJumpArcsBegin,
            kOffRfJunctionSignsBegin,
            kOffRfJunctionFloorsBegin,
            kOffRfStartRegionsBegin,
        };
        for (const uintptr_t off : kVectorOffsets) {
            const uintptr_t vecBegin = *reinterpret_cast<const uintptr_t*>(viewBase + off);
            const uintptr_t vecEnd   = *reinterpret_cast<const uintptr_t*>(viewBase + off + sizeof(uintptr_t));
            if (vecBegin != vecEnd) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_hasOverlaysFault, GetExceptionCode())) {
        return true; // Safe fallback on SEH fault
    }
}

bool ExtractArDepthResampleTargetsSeh(
    void* renderCtx,
    void* depthTexture,
    ArDepthResampleTargets* outTargets) noexcept {
    outTargets->d3dCtx = nullptr;
    outTargets->outDsv = nullptr;
    outTargets->srcSrv = nullptr;

    const auto ctxAddr = reinterpret_cast<uintptr_t>(renderCtx);
    const auto texAddr = reinterpret_cast<uintptr_t>(depthTexture);
    if (!ru::seh::IsPlausibleUserPtr(ctxAddr) || !ru::seh::IsPlausibleUserPtr(texAddr)) {
        return false;
    }

    __try {
        const uintptr_t ctxVft = *reinterpret_cast<const uintptr_t*>(ctxAddr);
        if (!mem::IsRangeWithin(ctxVft, 0x40ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffRenderCtxD3dContext);
        const uintptr_t outRtAddr = *reinterpret_cast<const uintptr_t*>(ctxAddr + kOffRenderCtxActiveRt);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) ||
            !ru::seh::IsPlausibleUserPtr(outRtAddr)) {
            return false;
        }

        const uintptr_t outRtVft = *reinterpret_cast<const uintptr_t*>(outRtAddr);
        if (!mem::IsRangeWithin(outRtVft, 0x30ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* outDsv = *reinterpret_cast<ID3D11DepthStencilView* const*>(outRtAddr + kOffRenderTargetDsv);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outDsv))) {
            return false;
        }

        const uintptr_t texVft = *reinterpret_cast<const uintptr_t*>(texAddr);
        if (!mem::IsRangeWithin(texVft, 0x30ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* srcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(texAddr + kOffDx11TextureSrv);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcSrv))) {
            return false;
        }

        outTargets->d3dCtx = d3dCtx;
        outTargets->outDsv = outDsv;
        outTargets->srcSrv = srcSrv;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_extractTargetsFault, GetExceptionCode())) {
        outTargets->d3dCtx = nullptr;
        outTargets->outDsv = nullptr;
        outTargets->srcSrv = nullptr;
        return false;
    }
}

void ReleaseArDepthResourcesLocked() noexcept {
    if (g_arDepthRsState) {
        g_arDepthRsState->Release();
        g_arDepthRsState = nullptr;
    }
    if (g_arDepthDsState) {
        g_arDepthDsState->Release();
        g_arDepthDsState = nullptr;
    }
    if (g_arDepthCb) {
        g_arDepthCb->Release();
        g_arDepthCb = nullptr;
    }
    if (g_arDepthPs) {
        g_arDepthPs->Release();
        g_arDepthPs = nullptr;
    }
    if (g_arDepthVs) {
        g_arDepthVs->Release();
        g_arDepthVs = nullptr;
    }
    g_arDepthDevice = nullptr;
}

ID3DBlob* CompileArDepthShader(
    FnD3DCompile fnCompile,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* target) noexcept {
    ID3DBlob* bytecode = nullptr;
    ID3DBlob* errors   = nullptr;
    // D3DCOMPILE_OPTIMIZATION_LEVEL3 = (1 << 15)
    const HRESULT hr = fnCompile(
        source,
        sourceLen,
        sourceName,
        nullptr,
        nullptr,
        "main",
        target,
        (1U << 15),
        0,
        &bytecode,
        &errors);
    if (FAILED(hr) || !bytecode) {
        const char* errText = (errors && errors->GetBufferPointer())
                                  ? static_cast<const char*>(errors->GetBufferPointer())
                                  : "(no compiler message)";
        log::Error(
            "ResolutionScaleFix: HLSL compile failed for %s (%s, hr=0x%08lX): %s",
            sourceName,
            target,
            static_cast<unsigned long>(hr),
            errText);
        if (errors) {
            errors->Release();
        }
        if (bytecode) {
            bytecode->Release();
        }
        return nullptr;
    }
    if (errors) {
        errors->Release();
    }
    return bytecode;
}

bool EnsureArDepthResourcesLocked(ID3D11Device* device) noexcept {
    if (!device || g_shuttingDownArOverlay.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_arDepthDevice == device &&
        g_arDepthVs && g_arDepthPs && g_arDepthCb && g_arDepthDsState && g_arDepthRsState) {
        return true;
    }
    if (g_arDepthInitFailed && g_arDepthDevice == device) {
        return false;
    }

    ReleaseArDepthResourcesLocked();
    g_arDepthDevice     = device;
    g_arDepthInitFailed = false;

    if (!g_arDepthCompilerMod) {
        g_arDepthCompilerMod = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!g_arDepthCompilerMod) {
            g_arDepthCompilerMod = LoadLibraryW(L"d3dcompiler_47.dll");
        }
        if (!g_arDepthCompilerMod) {
            log::Error("ResolutionScaleFix: failed to load d3dcompiler_47.dll (err=%lu).", GetLastError());
            g_arDepthInitFailed = true;
            return false;
        }
    }

    const auto fnCompile = reinterpret_cast<FnD3DCompile>(
        GetProcAddress(g_arDepthCompilerMod, "D3DCompile"));
    if (!fnCompile) {
        log::Error("ResolutionScaleFix: D3DCompile export not found in d3dcompiler_47.dll.");
        g_arDepthInitFailed = true;
        return false;
    }

    ID3DBlob* vsBlob = CompileArDepthShader(
        fnCompile,
        kArDepthResampleVsHlsl,
        sizeof(kArDepthResampleVsHlsl) - 1,
        "ArDepthResampleVS.hlsl",
        "vs_5_0");
    if (!vsBlob) {
        g_arDepthInitFailed = true;
        return false;
    }

    const HRESULT hrVs = device->CreateVertexShader(
        vsBlob->GetBufferPointer(),
        vsBlob->GetBufferSize(),
        nullptr,
        &g_arDepthVs);
    vsBlob->Release();
    if (FAILED(hrVs) || !g_arDepthVs) {
        log::Error("ResolutionScaleFix: CreateVertexShader failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrVs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    ID3DBlob* psBlob = CompileArDepthShader(
        fnCompile,
        kArDepthResamplePsHlsl,
        sizeof(kArDepthResamplePsHlsl) - 1,
        "ArDepthResamplePS.hlsl",
        "ps_5_0");
    if (!psBlob) {
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    const HRESULT hrPs = device->CreatePixelShader(
        psBlob->GetBufferPointer(),
        psBlob->GetBufferSize(),
        nullptr,
        &g_arDepthPs);
    psBlob->Release();
    if (FAILED(hrPs) || !g_arDepthPs) {
        log::Error("ResolutionScaleFix: CreatePixelShader failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrPs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth      = sizeof(ArDepthResampleCb);
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    const HRESULT hrCb = device->CreateBuffer(&cbDesc, nullptr, &g_arDepthCb);
    if (FAILED(hrCb) || !g_arDepthCb) {
        log::Error("ResolutionScaleFix: CreateBuffer(cb0) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrCb));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable      = TRUE;
    dsDesc.DepthWriteMask   = D3D11_DEPTH_WRITE_MASK_ALL;
    dsDesc.DepthFunc        = D3D11_COMPARISON_ALWAYS;
    dsDesc.StencilEnable    = FALSE;
    dsDesc.StencilReadMask  = D3D11_DEFAULT_STENCIL_READ_MASK;
    dsDesc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;

    const HRESULT hrDs = device->CreateDepthStencilState(&dsDesc, &g_arDepthDsState);
    if (FAILED(hrDs) || !g_arDepthDsState) {
        log::Error("ResolutionScaleFix: CreateDepthStencilState failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrDs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode              = D3D11_FILL_SOLID;
    rsDesc.CullMode              = D3D11_CULL_NONE;
    rsDesc.FrontCounterClockwise = FALSE;
    rsDesc.DepthBias             = 0;
    rsDesc.DepthBiasClamp        = 0.0f;
    rsDesc.SlopeScaledDepthBias  = 0.0f;
    rsDesc.DepthClipEnable       = TRUE;
    rsDesc.ScissorEnable         = FALSE;
    rsDesc.MultisampleEnable     = FALSE;
    rsDesc.AntialiasedLineEnable = FALSE;

    const HRESULT hrRs = device->CreateRasterizerState(&rsDesc, &g_arDepthRsState);
    if (FAILED(hrRs) || !g_arDepthRsState) {
        log::Error("ResolutionScaleFix: CreateRasterizerState failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrRs));
        ReleaseArDepthResourcesLocked();
        g_arDepthDevice     = device;
        g_arDepthInitFailed = true;
        return false;
    }

    log::Info("ResolutionScaleFix: compiled on-demand de-jittered AR SV_Depth resample shaders (vs_5_0 + ps_5_0).");
    return true;
}

bool AcquireArDepthResampleResources(ID3D11Device* device, ArDepthResampleResources* outRes) noexcept {
    *outRes = ArDepthResampleResources{};
    AcquireSRWLockExclusive(&g_arDepthD3dLock);
    const bool ok = EnsureArDepthResourcesLocked(device);
    if (ok) {
        outRes->vs      = g_arDepthVs;
        outRes->ps      = g_arDepthPs;
        outRes->cb      = g_arDepthCb;
        outRes->dsState = g_arDepthDsState;
        outRes->rsState = g_arDepthRsState;
        outRes->vs->AddRef();
        outRes->ps->AddRef();
        outRes->cb->AddRef();
        outRes->dsState->AddRef();
        outRes->rsState->AddRef();
    }
    ReleaseSRWLockExclusive(&g_arDepthD3dLock);
    return ok;
}

void ReleaseArDepthResampleResources(ArDepthResampleResources* res) noexcept {
    if (res->rsState) {
        res->rsState->Release();
        res->rsState = nullptr;
    }
    if (res->dsState) {
        res->dsState->Release();
        res->dsState = nullptr;
    }
    if (res->cb) {
        res->cb->Release();
        res->cb = nullptr;
    }
    if (res->ps) {
        res->ps->Release();
        res->ps = nullptr;
    }
    if (res->vs) {
        res->vs->Release();
        res->vs = nullptr;
    }
}

void ResampleArDepthBuffer(
    void* renderCtx,
    void* depthTexture,
    const SavedArOverlayJitter& savedJitter,
    bool allowSameSizeJitterResample) noexcept {
    if (g_shuttingDownArOverlay.load(std::memory_order_acquire)) {
        return;
    }

    ArDepthResampleTargets targets{};
    if (!ExtractArDepthResampleTargetsSeh(renderCtx, depthTexture, &targets)) {
        return;
    }

    ID3D11Resource* dstRes = nullptr;
    ID3D11Resource* srcRes = nullptr;
    targets.outDsv->GetResource(&dstRes);
    targets.srcSrv->GetResource(&srcRes);

    // Early-out if either resource is missing or aliased (zero simultaneous SRV+DSV hazard;
    // also handles ResolutionScale == 100% with ReadOnlyDepthEnable != 0).
    if (!dstRes || !srcRes || dstRes == srcRes) {
        if (dstRes) dstRes->Release();
        if (srcRes) srcRes->Release();
        return;
    }

    ID3D11Texture2D* dstTex = nullptr;
    ID3D11Texture2D* srcTex = nullptr;
    const HRESULT hrDstQi = dstRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&dstTex));
    const HRESULT hrSrcQi = srcRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&srcTex));
    dstRes->Release();
    srcRes->Release();

    if (FAILED(hrDstQi) || FAILED(hrSrcQi) || !dstTex || !srcTex) {
        if (dstTex) dstTex->Release();
        if (srcTex) srcTex->Release();
        return;
    }

    D3D11_TEXTURE2D_DESC dstDesc{};
    D3D11_TEXTURE2D_DESC srcDesc{};
    dstTex->GetDesc(&dstDesc);
    srcTex->GetDesc(&srcDesc);
    dstTex->Release();
    srcTex->Release();

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    targets.outDsv->GetDesc(&dsvDesc);

    const uint32_t dstW = dstDesc.Width;
    const uint32_t dstH = dstDesc.Height;
    const uint32_t srcW = srcDesc.Width;
    const uint32_t srcH = srcDesc.Height;

    if (dstW == 0U || dstH == 0U || srcW == 0U || srcH == 0U ||
        srcDesc.SampleDesc.Count != 1U || dstDesc.SampleDesc.Count != 1U ||
        (dsvDesc.Flags & D3D11_DSV_READ_ONLY_DEPTH) != 0U ||
        (srcW == dstW && srcH == dstH && (!allowSameSizeJitterResample || !savedJitter.modified))) {
        return;
    }

    ID3D11DeviceContext* d3dCtx = targets.d3dCtx;
    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        return;
    }

    ArDepthResampleResources res{};
    const bool ready = AcquireArDepthResampleResources(d3dDev, &res);
    d3dDev->Release();
    if (!ready) {
        return;
    }

    // Upload cb0 before touching any D3D11 pipeline state so a failed Map leaves context untouched.
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3dCtx->Map(res.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        ReleaseArDepthResampleResources(&res);
        return;
    }
    ArDepthResampleCb cbData{};
    cbData.invOutSize[0]    = 1.0f / static_cast<float>(dstW);
    cbData.invOutSize[1]    = 1.0f / static_cast<float>(dstH);
    cbData.srcSize[0]       = static_cast<float>(srcW);
    cbData.srcSize[1]       = static_cast<float>(srcH);
    cbData.uvJitterDelta[0] = savedJitter.modified ? -savedJitter.x : 0.0f;
    cbData.uvJitterDelta[1] = savedJitter.modified ? +savedJitter.y : 0.0f;
    cbData.maxSrcTexel[0]   = static_cast<int32_t>(srcW) - 1;
    cbData.maxSrcTexel[1]   = static_cast<int32_t>(srcH) - 1;
    std::memcpy(mapped.pData, &cbData, sizeof(cbData));
    d3dCtx->Unmap(res.cb, 0);

    // Save all D3D11 pipeline state touched by the fullscreen SV_Depth pass.
    ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDsv = nullptr;
    d3dCtx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);

    ID3D11DepthStencilState* prevDs = nullptr;
    UINT prevStencilRef = 0U;
    d3dCtx->OMGetDepthStencilState(&prevDs, &prevStencilRef);

    ID3D11RasterizerState* prevRs = nullptr;
    d3dCtx->RSGetState(&prevRs);

    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT prevVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    d3dCtx->RSGetViewports(&numVps, prevVps);

    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    d3dCtx->IAGetPrimitiveTopology(&prevTopo);

    ID3D11InputLayout* prevIl = nullptr;
    d3dCtx->IAGetInputLayout(&prevIl);

    ID3D11VertexShader*   prevVs       = nullptr;
    ID3D11PixelShader*    prevPs       = nullptr;
    ID3D11GeometryShader* prevGs       = nullptr;
    ID3D11HullShader*     prevHs       = nullptr;
    ID3D11DomainShader*   prevDsShader = nullptr;

    d3dCtx->VSGetShader(&prevVs, nullptr, nullptr);
    d3dCtx->PSGetShader(&prevPs, nullptr, nullptr);
    d3dCtx->GSGetShader(&prevGs, nullptr, nullptr);
    d3dCtx->HSGetShader(&prevHs, nullptr, nullptr);
    d3dCtx->DSGetShader(&prevDsShader, nullptr, nullptr);

    ID3D11ShaderResourceView* prevPsSrvs[16]{};
    d3dCtx->PSGetShaderResources(0, 16, prevPsSrvs);

    ID3D11Buffer* prevPsCb0 = nullptr;
    d3dCtx->PSGetConstantBuffers(0, 1, &prevPsCb0);

    // Clear all 16 PS SRV slots BEFORE binding outDsv to eliminate any DSV/SRV simultaneous-bind hazard
    // across slots t0..t15, then bind srcSrv to t0 for the depth resample draw.
    ID3D11ShaderResourceView* const nullSrvs[16]{};
    d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
    d3dCtx->OMSetRenderTargets(0, nullptr, targets.outDsv);
    d3dCtx->OMSetDepthStencilState(res.dsState, 0U);
    d3dCtx->RSSetState(res.rsState);

    const D3D11_VIEWPORT dstFullVp = {
        0.0f,
        0.0f,
        static_cast<float>(dstW),
        static_cast<float>(dstH),
        0.0f,
        1.0f,
    };
    d3dCtx->RSSetViewports(1, &dstFullVp);
    d3dCtx->IASetInputLayout(nullptr);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx->VSSetShader(res.vs, nullptr, 0);
    d3dCtx->PSSetShader(res.ps, nullptr, 0);
    d3dCtx->GSSetShader(nullptr, nullptr, 0);
    d3dCtx->HSSetShader(nullptr, nullptr, 0);
    d3dCtx->DSSetShader(nullptr, nullptr, 0);
    d3dCtx->PSSetConstantBuffers(0, 1, &res.cb);
    d3dCtx->PSSetShaderResources(0, 1, &targets.srcSrv);

    d3dCtx->Draw(3, 0);

    // Unbind srcSrv from t0 FIRST before restoring OM render targets / DSV, then restore all state bit-for-bit.
    d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
    d3dCtx->PSSetConstantBuffers(0, 1, &prevPsCb0);
    d3dCtx->VSSetShader(prevVs, nullptr, 0);
    d3dCtx->PSSetShader(prevPs, nullptr, 0);
    d3dCtx->GSSetShader(prevGs, nullptr, 0);
    d3dCtx->HSSetShader(prevHs, nullptr, 0);
    d3dCtx->DSSetShader(prevDsShader, nullptr, 0);
    d3dCtx->IASetInputLayout(prevIl);
    d3dCtx->IASetPrimitiveTopology(prevTopo);
    d3dCtx->RSSetState(prevRs);
    d3dCtx->RSSetViewports(numVps, numVps > 0U ? prevVps : nullptr);
    d3dCtx->OMSetDepthStencilState(prevDs, prevStencilRef);
    d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
    d3dCtx->PSSetShaderResources(0, 16, prevPsSrvs);

    for (UINT i = 0U; i < 16U; ++i) {
        if (prevPsSrvs[i]) {
            prevPsSrvs[i]->Release();
            prevPsSrvs[i] = nullptr;
        }
    }
    if (prevPsCb0) prevPsCb0->Release();
    if (prevVs) prevVs->Release();
    if (prevPs) prevPs->Release();
    if (prevGs) prevGs->Release();
    if (prevHs) prevHs->Release();
    if (prevDsShader) prevDsShader->Release();
    if (prevIl) prevIl->Release();
    if (prevRs) prevRs->Release();
    if (prevDs) prevDs->Release();
    if (prevDsv) prevDsv->Release();
    for (UINT i = 0U; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (prevRtvs[i]) {
            prevRtvs[i]->Release();
            prevRtvs[i] = nullptr;
        }
    }

    ReleaseArDepthResampleResources(&res);

    if (!g_loggedFirstArDepthResample.exchange(true, std::memory_order_relaxed)) {
        log::Info(
            "ResolutionScaleFix: AR SV_Depth resample pass active (%ux%u -> %ux%u, jitter=%d).",
            srcW,
            srcH,
            dstW,
            dstH,
            savedJitter.modified ? 1 : 0);
    }
}

void ReadArOverlayJitterSeh(void* renderView, SavedArOverlayJitter* outSaved) noexcept {
    outSaved->modified = false;
    outSaved->x        = 0.0f;
    outSaved->y        = 0.0f;

    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (!ru::seh::IsPlausibleUserPtr(rvAddr)) {
        return;
    }

    __try {
        const float jx = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset);
        const float jy = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float));
        if ((jx == jx && jy == jy) && (jx != 0.0f || jy != 0.0f)) {
            outSaved->x        = jx;
            outSaved->y        = jy;
            outSaved->modified = true;
        }
    } __except (ru::seh::RecordFaultFilter(g_readJitterFault, GetExceptionCode())) {
    }
}

void ClearArOverlayJitterSeh(void* renderView, SavedArOverlayJitter* outSaved) noexcept {
    outSaved->modified = false;
    outSaved->x        = 0.0f;
    outSaved->y        = 0.0f;

    if (!g_canCallRenderViewUpdateMatrices.load(std::memory_order_acquire)) {
        return;
    }
    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (!ru::seh::IsPlausibleUserPtr(rvAddr)) {
        return;
    }

    __try {
        const float savedX = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset);
        const float savedY = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float));
        if (savedX == 0.0f && savedY == 0.0f) {
            return;
        }

        outSaved->x = savedX;
        outSaved->y = savedY;

        const float zeroJitter[2] = {0.0f, 0.0f};
        if (g_canCallRenderViewSetJitterOffset.load(std::memory_order_acquire)) {
            reinterpret_cast<FnRenderViewSetJitterOffset>(kAddrRenderViewSetJitterOffset)(renderView, zeroJitter);
        } else {
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset)                 = 0.0f;
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float)) = 0.0f;
            *reinterpret_cast<uint32_t*>(rvAddr + kOffRenderViewDirtyFlags) |= 9U;
        }
        reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices)(renderView);
        outSaved->modified = true;
    } __except (ru::seh::RecordFaultFilter(g_clearJitterFault, GetExceptionCode())) {
    }
}

void RestoreArOverlayJitterSeh(void* renderView, const SavedArOverlayJitter* saved) noexcept {
    if (!saved || !saved->modified ||
        !g_canCallRenderViewUpdateMatrices.load(std::memory_order_acquire)) {
        return;
    }
    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (!ru::seh::IsPlausibleUserPtr(rvAddr)) {
        return;
    }

    __try {
        const float origJitter[2] = {saved->x, saved->y};
        if (g_canCallRenderViewSetJitterOffset.load(std::memory_order_acquire)) {
            reinterpret_cast<FnRenderViewSetJitterOffset>(kAddrRenderViewSetJitterOffset)(renderView, origJitter);
        } else {
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset)                 = saved->x;
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float)) = saved->y;
            *reinterpret_cast<uint32_t*>(rvAddr + kOffRenderViewDirtyFlags) |= 9U;
        }
        reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices)(renderView);
    } __except (ru::seh::RecordFaultFilter(g_restoreJitterFault, GetExceptionCode())) {
    }
}

void __fastcall Hooked_RacingFeaturesDrawArOverlays(
    void* self,
    void* renderCtx,
    uint32_t viewIndex,
    void* renderView,
    void* depthTexture) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeArOverlayHookCalls);

    if (ru::photomode::IsPhotoModeActive()) {
        return;
    }

    // Step 1: Keep [RacingFeatures+0x50] synchronized with the output viewport on renderCtx.
    SyncRacingFeaturesOverlayViewportSeh(self, renderCtx);

    // Step 2: Check whether any RacingFeatures road AR overlays are queued for this view.
    const bool hasVisibleAr = HasAnyVisibleArOverlaysSeh(self, viewIndex);
    if (!hasVisibleAr) {
        // Even with 0 RacingFeatures road overlays, UISystem::render (slot 3 at 0x1402A6E00)
        // depth-tests 3D native UICppScreen/RaceUIScreen AR HUD widgets (enemy health bars, heat tags,
        // CHECKPOINT markers) against main view's [outputRT+0x68] ([screen+0xC0]). Keep it live every
        // main-view frame whenever ResolutionScale != 100% without rebuilding currView matrices.
        if (viewIndex == 0U) {
            SavedArOverlayJitter readOnlyJitter{false, 0.0f, 0.0f};
            ReadArOverlayJitterSeh(renderView, &readOnlyJitter);
            ResampleArDepthBuffer(renderCtx, depthTexture, readOnlyJitter, /*allowSameSizeJitterResample=*/false);
        }
        if (*g_drawArOverlaysHook) {
            g_drawArOverlaysHook->call<void>(
                self, renderCtx, viewIndex, renderView, depthTexture);
        }
        return;
    }

    // Step 3: Temporarily clear SMAA T2x sub-pixel jitter on currView so 3D AR overlays stay rock-solid.
    SavedArOverlayJitter savedJitter{false, 0.0f, 0.0f};
    ClearArOverlayJitterSeh(renderView, &savedJitter);

    // Step 4-6: Populate [outputRT+0x68] (W_out x H_out DSV) with live de-jittered scene depth from
    // depthTexture (W_int x H_int) whenever ResolutionScale != 100% detached scene depth (or T2x jitter).
    ResampleArDepthBuffer(renderCtx, depthTexture, savedJitter, /*allowSameSizeJitterResample=*/true);

    // Step 7: Execute original AR overlay pass and restore currView jitter.
    if (*g_drawArOverlaysHook) {
        g_drawArOverlaysHook->call<void>(
            self, renderCtx, viewIndex, renderView, depthTexture);
    }
    if (savedJitter.modified) {
        RestoreArOverlayJitterSeh(renderView, &savedJitter);
    }
}

} // namespace

void OnUiBillboardDirNormMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeArOverlayHookCalls);
    const float lenSq = ctx.xmm2.f32[0];
    if (!(lenSq > 1e-12f)) {
        ctx.xmm12.f32[0] = 0.0f;
        ctx.xmm12.f32[1] = 0.0f;
        ctx.xmm12.f32[2] = 1.0f;
        ctx.xmm12.f32[3] = 0.0f;
        ctx.xmm2.f32[0]  = 1.0f;
    }
}

void OnUiBillboardRightNormMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeArOverlayHookCalls);
    const float lenSq = ctx.xmm2.f32[0];
    if (!(lenSq > 1e-12f)) {
        ctx.xmm3.f32[0] = 1.0f;
        ctx.xmm3.f32[1] = 0.0f;
        ctx.xmm3.f32[2] = 0.0f;
        ctx.xmm3.f32[3] = 0.0f;
        ctx.xmm2.f32[0] = 1.0f;
    }
}

void InstallUiBillboardNanGuard() {
    static constexpr uint8_t kSigDirNorm[18] = {
        0xF3, 0x0F, 0x51, 0xC2,                         // sqrtss xmm0, xmm2
        0xF3, 0x0F, 0x10, 0x54, 0x24, 0x30,             // movss xmm2, [rsp+0x30]
        0xC7, 0x44, 0x24, 0x30, 0x00, 0x00, 0x00, 0x00, // mov dword ptr [rsp+0x30], 0
    };
    static constexpr uint8_t kSigRightNorm[15] = {
        0xF3, 0x0F, 0x51, 0xC2,                         // sqrtss xmm0, xmm2
        0x66, 0x0F, 0x70, 0xD6, 0x51,                   // pshufd xmm2, xmm6, 0x51
        0x66, 0x44, 0x0F, 0x70, 0xD2, 0x55,             // pshufd xmm10, xmm2, 0x55
    };

    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrUiScreenBillboardDirNorm,
            kAddrUiScreenBillboardBegin,
            kAddrUiScreenBillboardEnd,
            "ClientUIScreenRenderEntity::update",
            true)) {
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeArOverlayHookCalls, 200);
    if (tx.AddMidVerified(
            g_uiBillboardDirNormHook,
            kAddrUiScreenBillboardDirNorm,
            kSigDirNorm,
            sizeof(kSigDirNorm),
            &OnUiBillboardDirNormMid,
            "ClientUIScreenRenderEntity::billboardDirNorm") &&
        tx.AddMidVerified(
            g_uiBillboardRightNormHook,
            kAddrUiScreenBillboardRightNorm,
            kSigRightNorm,
            sizeof(kSigRightNorm),
            &OnUiBillboardRightNormMid,
            "ClientUIScreenRenderEntity::billboardRightNorm")) {
        tx.Commit();
        log::Info("ArOverlayFix: ClientUIScreenRenderEntity 3D billboard 1/sqrt(0) NaN guards installed.");
    } else {
        tx.Rollback();
        log::Warn("ArOverlayFix: ClientUIScreenRenderEntity billboard NaN guard verification failed; rolled back.");
    }
}

void InstallArOverlayFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verified 16-byte prologue of RenderView::updateMatrices (0x1405B22C0..0x1405B278E, matching SmaaT2xFix.cpp):
    static constexpr uint8_t kSigRenderViewUpdateMatrices[16] = {
        0x48, 0x8B, 0xC4,                         // mov rax, rsp
        0x53,                                     // push rbx
        0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, // sub rsp, 0x130
        0x0F, 0x29, 0x70, 0xE8,                   // movaps [rax-0x18], xmm6
        0x0F,                                     // movaps [rax-0x28], xmm7 (prefix)
    };
    const bool okUpdateMatrices = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrRenderViewUpdateMatrices,
        kAddrRenderViewUpdateMatricesEnd,
        kSigRenderViewUpdateMatrices,
        sizeof(kSigRenderViewUpdateMatrices),
        "ResolutionScaleFix::RenderViewUpdateMatrices",
        true);
    g_canCallRenderViewUpdateMatrices.store(okUpdateMatrices, std::memory_order_release);

    // Verified 37-byte leaf body of RenderView::setJitterOffset (0x1405AF660..0x1405AF685):
    static constexpr uint8_t kSigRenderViewSetJitterOffset[37] = {
        0xF3, 0x0F, 0x10, 0x02,                   // movss xmm0, [rdx]
        0x0F, 0x2E, 0x41, 0x40,                   // ucomiss xmm0, [rcx+0x40]
        0x75, 0x0B,                               // jne +0x0B
        0xF3, 0x0F, 0x10, 0x42, 0x04,             // movss xmm0, [rdx+0x04]
        0x0F, 0x2E, 0x41, 0x44,                   // ucomiss xmm0, [rcx+0x44]
        0x74, 0x0E,                               // je +0x0E
        0x48, 0x8B, 0x02,                         // mov rax, [rdx]
        0x83, 0x89, 0x90, 0x00, 0x00, 0x00, 0x09, // or dword ptr [rcx+0x90], 9
        0x48, 0x89, 0x41, 0x40,                   // mov [rcx+0x40], rax
        0xF3, 0xC3,                               // repz ret
    };
    const bool okSetJitterOffset = ru::hooks::VerifyPrologueBytes(
        kAddrRenderViewSetJitterOffset,
        kSigRenderViewSetJitterOffset,
        sizeof(kSigRenderViewSetJitterOffset),
        "ResolutionScaleFix::RenderViewSetJitterOffset");
    g_canCallRenderViewSetJitterOffset.store(okSetJitterOffset, std::memory_order_release);

    // Verified 20-byte prologue at 0x1406A3980..0x1406A3994:
    //   48 89 5C 24 08  mov [rsp+0x08], rbx
    //   48 89 6C 24 10  mov [rsp+0x10], rbp
    //   48 89 74 24 18  mov [rsp+0x18], rsi
    //   48 89 7C 24 20  mov [rsp+0x20], rdi
    static constexpr uint8_t kSigRacingFeaturesDrawArOverlays[20] = {
        0x48, 0x89, 0x5C, 0x24, 0x08,
        0x48, 0x89, 0x6C, 0x24, 0x10,
        0x48, 0x89, 0x74, 0x24, 0x18,
        0x48, 0x89, 0x7C, 0x24, 0x20,
    };

    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrRacingFeaturesDrawArOverlays,
            kAddrRacingFeaturesDrawArOverlaysEnd,
            kSigRacingFeaturesDrawArOverlays,
            sizeof(kSigRacingFeaturesDrawArOverlays),
            "ResolutionScaleFix::RacingFeaturesDrawArOverlays",
            true)) {
        log::Warn("ResolutionScaleFix: .pdata or prologue mismatch on RacingFeatures::drawAROverlays (0x%llX); skipping hook.",
                  static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDownArOverlay.store(false, std::memory_order_release);
    auto res = SafetyHookInline::create(
        reinterpret_cast<void*>(kAddrRacingFeaturesDrawArOverlays),
        reinterpret_cast<void*>(&Hooked_RacingFeaturesDrawArOverlays),
        SafetyHookInline::StartDisabled);
    if (!res) {
        log::Warn("ResolutionScaleFix: failed to hook RacingFeatures::drawAROverlays at 0x%llX.",
                  static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays));
        g_installed.store(false, std::memory_order_release);
        return;
    }
    g_drawArOverlaysHook = std::move(*res);
    if (!g_drawArOverlaysHook->enable()) {
        log::Warn("ResolutionScaleFix: failed to enable RacingFeatures::drawAROverlays hook at 0x%llX.",
                  static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays));
        g_drawArOverlaysHook->reset();
        g_installed.store(false, std::memory_order_release);
        return;
    }

    log::Info(
        "ResolutionScaleFix: armed RacingFeatures::drawAROverlays viewport sync, AR de-jitter & SV_Depth resample hook @ 0x%llX..0x%llX (updateMatrices=%d, setJitterOffset=%d).",
        static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays),
        static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlaysEnd),
        okUpdateMatrices ? 1 : 0,
        okSetJitterOffset ? 1 : 0);

    InstallUiBillboardNanGuard();
}

void ShutdownArOverlayFix() {
    g_shuttingDownArOverlay.store(true, std::memory_order_release);
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_uiBillboardRightNormHook) {
        g_uiBillboardRightNormHook->disable();
    }
    if (*g_uiBillboardDirNormHook) {
        g_uiBillboardDirNormHook->disable();
    }
    if (*g_drawArOverlaysHook) {
        g_drawArOverlaysHook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeArOverlayHookCalls, 200)) {
        g_uiBillboardRightNormHook->reset();
        g_uiBillboardDirNormHook->reset();
        g_drawArOverlaysHook->reset();
    }

    AcquireSRWLockExclusive(&g_arDepthD3dLock);
    ReleaseArDepthResourcesLocked();
    g_arDepthInitFailed = false;
    // Never call FreeLibrary(g_arDepthCompilerMod) here: ShutdownArOverlayFix may run
    // from DllMain(DLL_PROCESS_DETACH) under the OS Loader Lock.
    ReleaseSRWLockExclusive(&g_arDepthD3dLock);

    g_loggedFirstArDepthResample.store(false, std::memory_order_relaxed);
}

} // namespace ru::display
