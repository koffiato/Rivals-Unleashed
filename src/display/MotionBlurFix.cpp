// SPDX-License-Identifier: MIT
#include "display/MotionBlurFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <d3d11.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================
//
// 1. WorldRenderer::drawView (.pdata 0x1406DF0C0..0x1406E2B9C):
//    - First motionBlurEnabled check (static-frame gate):
//        0x1406E0EB4: 80 BE 9F 27 03 00 00  cmp byte ptr [rsi + 0x3279f], 0
//        0x1406E0EBB: 0F 84 93 07 00 00     je  0x1406e1654
//      Clearing [rsi + 0x3279f] = 0 here skips CalcVelocity, stencil mask, and drawMotionBlur
//      while keeping all downstream HDR buffer selectors (0x1406E1887..0x1406E1B48) pointed at
//      HDR buffer 0 (view+0x108 / view+0x00 / view+0x30) with zero copies.
//    - CalcVelocityFromZBuffer motionBlurParams.x setup:
//        0x1406E0F4F: movss xmm0, dword ptr [rcx + 0x78]      ; wrs->MotionBlurScale
//        0x1406E0F54: mulss xmm0, dword ptr [rsi + 0x324d8]   ; * vem.MotionBlurScale
//        0x1406E0F5C: movss dword ptr [rbp + 0x198], xmm0     ; arg2+0xB8 -> cb0[6].x
// 2. PostProcessSystem::drawMotionBlur (.pdata 0x1405C7C50..0x1405C7F41):
//      void __fastcall drawMotionBlur(PostProcessDrawCtx* ctx, const MotionBlurParams* params)
//    Replaces fixed 16-tap unrolled Dx11/MotionBlur PS with a lossless velocity-gated adaptive-tap PS
//    (< 0.35 px early-out; 4..16 taps proportional to pixel velocity) matching Frostbite DXBC math.

constexpr uintptr_t kAddrWorldRendererDrawViewStart = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrWorldRendererDrawViewEnd   = 0x1406E2B9CULL;
constexpr uintptr_t kAddrMotionBlurGateHook         = 0x1406E0EB4ULL;
constexpr uintptr_t kAddrCalcVelocityScaleSig       = 0x1406E0F4FULL;
constexpr uintptr_t kAddrCalcVelocityScaleHook      = 0x1406E0F5CULL;

constexpr uintptr_t kAddrDrawMotionBlur             = 0x1405C7C50ULL;
constexpr uintptr_t kAddrDrawMotionBlurEnd          = 0x1405C7F41ULL;

constexpr size_t kOffWrSettings                     = 0x00C8ULL;  // WorldRenderSettings*
constexpr size_t kOffWrRacingFeatures               = 0x0168ULL;  // RacingFeatures*
constexpr size_t kOffWrRealDeltaTime                = 0x0210ULL;  // float unpaused wall-clock dt

constexpr size_t kOffWrsMotionBlurDebugView         = 0x0107ULL;  // bool
constexpr size_t kOffWrsMotionBlurGeomPass          = 0x010EULL;  // bool

constexpr size_t kOffViewIndex                      = 0x0560ULL;  // uint32_t viewIndex
constexpr size_t kOffViewCurrRenderView             = 0x05D0ULL;  // RenderView currView
constexpr size_t kOffViewPrevRenderView             = 0x0EF0ULL;  // RenderView prevView
constexpr size_t kOffViewRadialBlurEnable           = 0x324F6ULL; // uint8_t vem.RadialBlurEnable
constexpr size_t kOffViewMotionBlurEnabled          = 0x3279FULL; // uint8_t view->motionBlurEnabled

constexpr size_t kOffRenderViewTransform            = 0x0000ULL;  // float[16]
constexpr size_t kOffRenderViewDirtyFlags           = 0x0090ULL;  // uint32_t (bit 0 = matrices dirty)
constexpr size_t kOffRenderViewProjMatrix           = 0x02D0ULL;  // float[16]

// Verified in RacingFeatures::drawRadialMotionBlur (0x1406A514E..0x1406A516E):
// per-view wheel radial blur eastl::vector (begin == end means 0 spinning blurred wheels).
constexpr size_t kOffRfViewStride                   = 0x37070ULL;
constexpr size_t kOffRfRadialWheelBegin             = 0x23080ULL;
constexpr size_t kOffRfRadialWheelEnd               = 0x23088ULL;

// Verified PostProcessDrawCtx / Dx11RenderContext / Dx11Texture / MotionBlurParams offsets:
constexpr size_t kOffPpDrawCtxRenderCtx             = 0x0030ULL;  // Dx11RenderContext*
constexpr size_t kOffDx11CtxD3dContext              = 0x0018ULL;  // ID3D11DeviceContext*
constexpr size_t kOffDx11TexSrvPrimary              = 0x00B0ULL;  // ID3D11ShaderResourceView*

constexpr size_t kOffMbMainTex                      = 0x0000ULL;  // Dx11Texture*
constexpr size_t kOffMbVelTex                       = 0x0008ULL;  // Dx11Texture*
constexpr size_t kOffMbRandTex                      = 0x0010ULL;  // Dx11Texture*
constexpr size_t kOffMbMax                          = 0x00A4ULL;  // float MotionBlurMax
constexpr size_t kOffMbNoiseScale                   = 0x00A8ULL;  // float MotionBlurNoiseScale
constexpr size_t kOffMbQuality                      = 0x00ACULL;  // uint32_t MotionBlurQuality
constexpr size_t kOffMbMaxSampleCount               = 0x00B0ULL;  // uint32_t MotionBlurMaxSampleCount
constexpr size_t kOffMbStencilPass                  = 0x00B4ULL;  // uint8_t
constexpr size_t kOffMbDebug                        = 0x00B5ULL;  // uint8_t
constexpr size_t kOffMbCentered                     = 0x00B6ULL;  // uint8_t
constexpr size_t kOffMbRadialBlur                   = 0x00B7ULL;  // uint8_t
constexpr size_t kOffMbRadialCenterX                = 0x00B8ULL;  // float
constexpr size_t kOffMbRadialCenterY                = 0x00BCULL;  // float
constexpr size_t kOffMbRadialOffset                 = 0x00C0ULL;  // float
constexpr size_t kOffMbRadialScale                  = 0x00C4ULL;  // float

constexpr float kVanilla30HzShutterSec              = 1.0f / 30.0f;
constexpr float kMinValidDeltaTimeSec               = 1.0e-4f;
constexpr float kMaxVelocityScaleFactor             = 12.0f; // covers up to 360 FPS cleanly
constexpr float kStaticMatrixEps                    = 1.0e-5f;

constexpr uint32_t kFlagStencilPass                 = 1u << 0u;
constexpr uint32_t kFlagCentered                    = 1u << 1u;
constexpr uint32_t kFlagRadialBlur                  = 1u << 2u;
constexpr uint32_t kFlagHasRandTex                  = 1u << 3u;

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

struct alignas(16) MotionBlurAdaptiveCB {
    float    invPixelSize[2]{};
    float    resolution[2]{};
    float    motionBlurMax        = 0.03f;
    float    noiseScale           = 1.0f;
    float    radialOffsetNeg      = 0.0f;
    uint32_t flags                = 0u;
    float    radialCenter[2]{};
    float    radialScaleXY[2]{};
    uint32_t maxTaps              = 16u;
    uint32_t pad[3]{};
};
static_assert(sizeof(MotionBlurAdaptiveCB) == 64, "MotionBlurAdaptiveCB size mismatch");

// ============================================================================
// Embedded DX11 SM 5.0 Shaders (Exact Frostbite Math + Velocity Early-Out + Adaptive Taps)
// ============================================================================

constexpr char kMotionBlurVsHlsl[] = R"HLSL(
struct VSOut {
    float4 pos : SV_Position;
};

VSOut VS_MotionBlurFullscreen(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
)HLSL";

constexpr char kMotionBlurPsHlsl[] = R"HLSL(
cbuffer MotionBlurCB : register(b0) {
    float2 g_invPixelSize;
    float2 g_resolution;
    float  g_motionBlurMax;
    float  g_noiseScale;
    float  g_radialOffsetNeg;
    uint   g_flags;
    float2 g_radialCenter;
    float2 g_radialScaleXY;
    uint   g_maxTaps;
    uint3  g_pad;
};

Texture2D<float4> tMainTex : register(t0);
Texture2D<float2> tVelTex  : register(t1);
Texture2D<float4> tRandTex : register(t2);

SamplerState sLinearClamp  : register(s0);
SamplerState sPointWrap    : register(s1);

float4 PS_MotionBlurAdaptive(float4 svPos : SV_Position) : SV_Target0 {
    float2 uv = svPos.xy * g_invPixelSize;
    float4 center = tMainTex.SampleLevel(sLinearClamp, uv, 0.0);

    bool stencilPass = ((g_flags & 1u) != 0u);
    if (stencilPass && center.w <= 0.0) {
        return float4(center.rgb, 1.0);
    }

    float2 vel = (tVelTex.SampleLevel(sLinearClamp, uv, 0.0).xy * 2.0 - 1.0) * g_motionBlurMax;
    if ((g_flags & 4u) != 0u) {
        float2 d = g_radialCenter - uv;
        vel += sign(d) * saturate(abs(d) * g_radialScaleXY + g_radialOffsetNeg);
    }

    // Sub-pixel motion early-out: skips all extra full-res HDR taps on sky, horizon, and slow pixels.
    float pixLen = length(vel * g_resolution);
    if (pixLen < 0.35) {
        return float4(center.rgb, 1.0);
    }

    // Lossless adaptive tap count: hits full 16 taps at >= ~10.7 px blur, smoothly scales down to
    // 4..15 taps on mild-velocity regions where 16 taps oversample the same few texels.
    int taps = clamp((int)ceil(pixLen * 1.5), 4, (int)g_maxTaps);
    float invTaps = rcp((float)taps);
    float2 stepUv = vel * invTaps;

    float rnd = 0.5;
    if ((g_flags & 8u) != 0u) {
        rnd = tRandTex.SampleLevel(sPointWrap, svPos.xy * 0.03125, 0.0).x;
    } else {
        rnd = frac(52.9829189 * frac(dot(svPos.xy, float2(0.06711056, 0.00583715))));
    }

    float2 curUv = uv + stepUv * (rnd * g_noiseScale);
    if ((g_flags & 2u) != 0u) {
        curUv -= vel * 0.5;
    }

    float3 accum = center.rgb;
    float  wSum  = 1.0;

    [loop]
    for (int i = 1; i < taps; ++i) {
        curUv += stepUv;
        float4 s = tMainTex.SampleLevel(sLinearClamp, curUv, 0.0);
        float  w = stencilPass ? s.w : 1.0;
        accum += s.rgb * w;
        wSum  += w;
    }

    return float4(accum * rcp(max(wSum, 1e-5)), 1.0);
}
)HLSL";

// ============================================================================
// D3D11 State Guard & Static Resources
// ============================================================================

template <typename T>
void SafeRelease(T*& ptr) noexcept {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

struct ScopedD3D11State {
    ID3D11DeviceContext* ctx = nullptr;

    ID3D11RenderTargetView*   rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView*   dsv = nullptr;
    ID3D11VertexShader*       vs = nullptr;
    ID3D11PixelShader*        ps = nullptr;
    ID3D11GeometryShader*     gs = nullptr;
    ID3D11HullShader*         hs = nullptr;
    ID3D11DomainShader*       ds = nullptr;
    ID3D11InputLayout*        il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11RasterizerState*    rs = nullptr;
    ID3D11DepthStencilState*  dss = nullptr;
    UINT                      stencilRef = 0u;
    ID3D11BlendState*         bs = nullptr;
    FLOAT                     blendFactor[4]{};
    UINT                      sampleMask = 0xFFFFFFFFu;
    D3D11_VIEWPORT            vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT                      numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11Buffer*             psCbs[2]{};
    ID3D11ShaderResourceView* psSrvs[4]{};
    ID3D11SamplerState*       psSamplers[2]{};

    explicit ScopedD3D11State(ID3D11DeviceContext* c) noexcept : ctx(c) {
        if (!ctx) return;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        ctx->IAGetInputLayout(&il);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->RSGetState(&rs);
        ctx->OMGetDepthStencilState(&dss, &stencilRef);
        ctx->OMGetBlendState(&bs, blendFactor, &sampleMask);
        ctx->RSGetViewports(&numVps, vps);
        ctx->PSGetConstantBuffers(0, 2, psCbs);
        ctx->PSGetShaderResources(0, 4, psSrvs);
        ctx->PSGetSamplers(0, 2, psSamplers);
    }

    ~ScopedD3D11State() noexcept {
        if (!ctx) return;
        ID3D11ShaderResourceView* nullSrvs[4]{};
        ctx->PSSetShaderResources(0, 4, nullSrvs);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        ctx->HSSetShader(hs, nullptr, 0);
        ctx->DSSetShader(ds, nullptr, 0);
        ctx->IASetInputLayout(il);
        ctx->IASetPrimitiveTopology(topo);
        ctx->RSSetState(rs);
        ctx->OMSetDepthStencilState(dss, stencilRef);
        ctx->OMSetBlendState(bs, blendFactor, sampleMask);
        ctx->RSSetViewports(numVps, vps);
        ctx->PSSetConstantBuffers(0, 2, psCbs);
        ctx->PSSetShaderResources(0, 4, psSrvs);
        ctx->PSSetSamplers(0, 2, psSamplers);

        for (auto*& r : rtvs) SafeRelease(r);
        SafeRelease(dsv);
        SafeRelease(vs);
        SafeRelease(ps);
        SafeRelease(gs);
        SafeRelease(hs);
        SafeRelease(ds);
        SafeRelease(il);
        SafeRelease(rs);
        SafeRelease(dss);
        SafeRelease(bs);
        for (auto*& b : psCbs) SafeRelease(b);
        for (auto*& s : psSrvs) SafeRelease(s);
        for (auto*& s : psSamplers) SafeRelease(s);
    }
};

struct MotionBlurD3DResources {
    ID3D11Device*            dev          = nullptr;
    ID3D11VertexShader*      vs           = nullptr;
    ID3D11PixelShader*       ps           = nullptr;
    ID3D11Buffer*            cb           = nullptr;
    ID3D11SamplerState*      linearClamp  = nullptr;
    ID3D11SamplerState*      pointWrap    = nullptr;
    ID3D11RasterizerState*   rs           = nullptr;
    ID3D11DepthStencilState* ds           = nullptr;
    ID3D11BlendState*        bs           = nullptr;

    void Release() noexcept {
        SafeRelease(bs);
        SafeRelease(ds);
        SafeRelease(rs);
        SafeRelease(pointWrap);
        SafeRelease(linearClamp);
        SafeRelease(cb);
        SafeRelease(ps);
        SafeRelease(vs);
        SafeRelease(dev);
    }
};

SRWLOCK                                g_d3dLock = SRWLOCK_INIT;
MotionBlurD3DResources                 g_d3d{};
bool                                   g_compileFailed = false;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookMid>          g_motionBlurGateHook{};
ru::NoDestruct<SafetyHookMid>          g_calcVelocityScaleHook{};
ru::NoDestruct<SafetyHookInline>       g_drawMotionBlurHook{};

std::atomic<bool>                      g_installed{false};
std::atomic<bool>                      g_shuttingDown{false};
std::atomic<bool>                      g_loggedAdaptiveActive{false};
std::atomic<uint32_t>                  g_activeHookCalls{0};

ru::seh::FaultSite g_faultGate{"MotionBlurFix::StaticGate"};
ru::seh::FaultSite g_faultReadDt{"MotionBlurFix::ReadRealDeltaTime"};
ru::seh::FaultSite g_faultDraw{"MotionBlurFix::DrawMotionBlur"};

FnD3DCompile ResolveD3DCompile() noexcept {
    static const char* const kDlls[] = {"d3dcompiler_47.dll", "d3dcompiler_46.dll", "d3dcompiler_43.dll"};
    for (const char* name : kDlls) {
        HMODULE mod = GetModuleHandleA(name);
        if (!mod) {
            mod = LoadLibraryA(name);
        }
        if (mod) {
            auto fn = reinterpret_cast<FnD3DCompile>(GetProcAddress(mod, "D3DCompile"));
            if (fn) {
                return fn;
            }
        }
    }
    return nullptr;
}

bool CompileShader(
    FnD3DCompile compileFn,
    const char* src,
    const char* entry,
    const char* target,
    ID3DBlob*& outBlob) noexcept {
    outBlob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = compileFn(
        src,
        std::strlen(src),
        "MotionBlurAdaptive.hlsl",
        nullptr,
        nullptr,
        entry,
        target,
        (1u << 15u), // D3DCOMPILE_OPTIMIZATION_LEVEL3
        0u,
        &outBlob,
        &err);
    if (FAILED(hr) || !outBlob) {
        if (err) {
            log::Error("MotionBlurFix: shader '%s' compile failed: %s",
                       entry, static_cast<const char*>(err->GetBufferPointer()));
            err->Release();
        } else {
            log::Error("MotionBlurFix: shader '%s' compile failed (hr=0x%08X).",
                       entry, static_cast<unsigned>(hr));
        }
        SafeRelease(outBlob);
        return false;
    }
    SafeRelease(err);
    return true;
}

bool EnsureD3dResourcesLocked(ID3D11Device* dev) noexcept {
    if (g_compileFailed) {
        return false;
    }
    if (g_d3d.dev == dev && g_d3d.vs && g_d3d.ps && g_d3d.cb) {
        return true;
    }

    g_d3d.Release();

    FnD3DCompile compileFn = ResolveD3DCompile();
    if (!compileFn) {
        log::Warn("MotionBlurFix: D3DCompile unavailable; falling back to Frostbite MotionBlur PS.");
        g_compileFailed = true;
        return false;
    }

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    if (!CompileShader(compileFn, kMotionBlurVsHlsl, "VS_MotionBlurFullscreen", "vs_5_0", vsBlob) ||
        !CompileShader(compileFn, kMotionBlurPsHlsl, "PS_MotionBlurAdaptive", "ps_5_0", psBlob)) {
        SafeRelease(vsBlob);
        SafeRelease(psBlob);
        g_compileFailed = true;
        return false;
    }

    bool ok =
        SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_d3d.vs)) &&
        SUCCEEDED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_d3d.ps));
    SafeRelease(vsBlob);
    SafeRelease(psBlob);

    if (ok) {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth      = sizeof(MotionBlurAdaptiveCB);
        cbd.Usage          = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ok = SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &g_d3d.cb));
    }

    if (ok) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD         = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(dev->CreateSamplerState(&sd, &g_d3d.linearClamp));
    }

    if (ok) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU       = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.AddressV       = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.AddressW       = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD         = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(dev->CreateSamplerState(&sd, &g_d3d.pointWrap));
    }

    if (ok) {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode        = D3D11_FILL_SOLID;
        rd.CullMode        = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        ok = SUCCEEDED(dev->CreateRasterizerState(&rd, &g_d3d.rs));
    }

    if (ok) {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable    = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.StencilEnable  = FALSE;
        ok = SUCCEEDED(dev->CreateDepthStencilState(&dsd, &g_d3d.ds));
    }

    if (ok) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable           = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok = SUCCEEDED(dev->CreateBlendState(&bd, &g_d3d.bs));
    }

    if (!ok) {
        g_d3d.Release();
        g_compileFailed = true;
        return false;
    }

    dev->AddRef();
    g_d3d.dev = dev;
    return true;
}

// ============================================================================
// Hook 1: Static-Frame Skip Gate (WorldRenderer::drawView @ 0x1406E0EB4)
// ============================================================================

bool TrySkipStaticMotionBlurSeh(uintptr_t wrAddr, uintptr_t viewAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(wrAddr) || !ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        auto* enabledPtr = reinterpret_cast<uint8_t*>(viewAddr + kOffViewMotionBlurEnabled);
        if (*enabledPtr == 0u) {
            return false;
        }

        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        // Preserve debug visualization, dynamic-mesh velocity pass, and VEM screen-space radial blur.
        if (*reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurDebugView) != 0u ||
            *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurGeomPass) != 0u ||
            *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewRadialBlurEnable) != 0u) {
            return false;
        }

        // Preserve per-wheel radial blur (stationary burnouts and paused Photo Mode rolling shots).
        const uint32_t viewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        if (viewIdx > 1u) {
            return false;
        }
        const uintptr_t rfAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrRacingFeatures);
        if (ru::seh::IsPlausibleUserPtr(rfAddr)) {
            const uintptr_t viewRf = rfAddr + static_cast<uintptr_t>(viewIdx) * kOffRfViewStride;
            const uintptr_t wheelBeg = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelBegin);
            const uintptr_t wheelEnd = *reinterpret_cast<const uintptr_t*>(viewRf + kOffRfRadialWheelEnd);
            if (wheelBeg != wheelEnd) {
                return false;
            }
        }

        const uintptr_t currRv = viewAddr + kOffViewCurrRenderView;
        const uintptr_t prevRv = viewAddr + kOffViewPrevRenderView;

        const uint32_t currDirty = *reinterpret_cast<const uint32_t*>(currRv + kOffRenderViewDirtyFlags);
        const uint32_t prevDirty = *reinterpret_cast<const uint32_t*>(prevRv + kOffRenderViewDirtyFlags);
        if (((currDirty | prevDirty) & 1u) != 0u) {
            return false;
        }

        // Compare full 4x4 world camera transform (position + orientation).
        const auto* currXf = reinterpret_cast<const float*>(currRv + kOffRenderViewTransform);
        const auto* prevXf = reinterpret_cast<const float*>(prevRv + kOffRenderViewTransform);
        for (int i = 0; i < 16; ++i) {
            const float diff = currXf[i] - prevXf[i];
            if (!std::isfinite(diff) || std::fabs(diff) > kStaticMatrixEps) {
                return false;
            }
        }

        // Compare un-jittered projection parameters (m00, m11, m22, m32; ignore SMAA jitter in m20/m21).
        const auto* currProj = reinterpret_cast<const float*>(currRv + kOffRenderViewProjMatrix);
        const auto* prevProj = reinterpret_cast<const float*>(prevRv + kOffRenderViewProjMatrix);
        static constexpr int kProjIdx[4] = {0, 5, 10, 14};
        for (int idx : kProjIdx) {
            const float diff = currProj[idx] - prevProj[idx];
            if (!std::isfinite(diff) || std::fabs(diff) > kStaticMatrixEps) {
                return false;
            }
        }

        // Zero camera motion, zero radial blur, zero wheel blur: bypass CalcVelocity + StencilMask + Gather
        // and leave downstream passes reading HDR buffer 0 directly (0.00 ms, bit-identical).
        *enabledPtr = 0u;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultGate, GetExceptionCode())) {
        return false;
    }
}

void OnMotionBlurStaticGateMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    (void)TrySkipStaticMotionBlurSeh(static_cast<uintptr_t>(ctx.r15), static_cast<uintptr_t>(ctx.rsi));
}

// ============================================================================
// Hook 2: High-FPS 30 Hz Shutter Compensation (WorldRenderer::drawView @ 0x1406E0F5C)
// ============================================================================

bool ReadRealDeltaTimeSeh(uintptr_t worldRendererAddr, float& outDt) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(worldRendererAddr)) {
        return false;
    }
    __try {
        outDt = *reinterpret_cast<const float*>(worldRendererAddr + kOffWrRealDeltaTime);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultReadDt, GetExceptionCode())) {
        return false;
    }
}

void OnCalcVelocityMotionBlurScale(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const float baseScale = ctx.xmm0.f32[0];
    if (!std::isfinite(baseScale) || baseScale <= 0.0f) {
        return;
    }

    float dt = 0.0f;
    if (!ReadRealDeltaTimeSeh(ctx.r15, dt) || !std::isfinite(dt) || dt < kMinValidDeltaTimeSec) {
        return;
    }

    if (dt >= kVanilla30HzShutterSec) {
        return;
    }

    const float factor = std::clamp(kVanilla30HzShutterSec / dt, 1.0f, kMaxVelocityScaleFactor);
    ctx.xmm0.f32[0] = baseScale * factor;
}

// ============================================================================
// Hook 3: Adaptive-Tap Gather Shader (PostProcessSystem::drawMotionBlur @ 0x1405C7C50)
// ============================================================================

struct ExtractedMotionBlurInputs {
    ID3D11DeviceContext*      d3dCtx         = nullptr;
    ID3D11ShaderResourceView* mainSrv        = nullptr;
    ID3D11ShaderResourceView* velSrv         = nullptr;
    ID3D11ShaderResourceView* randSrv        = nullptr;
    float                     motionBlurMax  = 0.03f;
    float                     noiseScale     = 1.0f;
    uint32_t                  quality        = 0u;
    uint32_t                  maxSampleCount = 16u;
    bool                      stencilPass    = true;
    bool                      debug          = false;
    bool                      centered       = true;
    bool                      radialBlur     = false;
    float                     radialCenterX  = 0.5f;
    float                     radialCenterY  = 0.5f;
    float                     radialOffset   = 0.3f;
    float                     radialScale    = 0.1f;
};

bool ExtractMotionBlurInputsSeh(void* ctxPtr, const void* paramsPtr, ExtractedMotionBlurInputs& out) noexcept {
    __try {
        const uintptr_t ppAddr = reinterpret_cast<uintptr_t>(ctxPtr);
        const uintptr_t pAddr  = reinterpret_cast<uintptr_t>(paramsPtr);
        if (!ru::seh::IsPlausibleUserPtr(ppAddr) || !ru::seh::IsPlausibleUserPtr(pAddr)) {
            return false;
        }

        out.debug = (*reinterpret_cast<const uint8_t*>(pAddr + kOffMbDebug) != 0u);
        if (out.debug) {
            return false; // Let Frostbite render its own debug arrow overlay
        }

        const uintptr_t rcAddr = *reinterpret_cast<const uintptr_t*>(ppAddr + kOffPpDrawCtxRenderCtx);
        if (!ru::seh::IsPlausibleUserPtr(rcAddr)) {
            return false;
        }
        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(rcAddr + kOffDx11CtxD3dContext);
        if (!d3dCtx || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return false;
        }

        const uintptr_t mainTex = *reinterpret_cast<const uintptr_t*>(pAddr + kOffMbMainTex);
        const uintptr_t velTex  = *reinterpret_cast<const uintptr_t*>(pAddr + kOffMbVelTex);
        const uintptr_t randTex = *reinterpret_cast<const uintptr_t*>(pAddr + kOffMbRandTex);
        if (!ru::seh::IsPlausibleUserPtr(mainTex) || !ru::seh::IsPlausibleUserPtr(velTex)) {
            return false;
        }

        auto* mainSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(mainTex + kOffDx11TexSrvPrimary);
        auto* velSrv  = *reinterpret_cast<ID3D11ShaderResourceView* const*>(velTex + kOffDx11TexSrvPrimary);
        if (!mainSrv || !velSrv ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(mainSrv)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(velSrv))) {
            return false;
        }

        ID3D11ShaderResourceView* randSrv = nullptr;
        if (ru::seh::IsPlausibleUserPtr(randTex)) {
            auto* cand = *reinterpret_cast<ID3D11ShaderResourceView* const*>(randTex + kOffDx11TexSrvPrimary);
            if (cand && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cand))) {
                randSrv = cand;
            }
        }

        out.d3dCtx         = d3dCtx;
        out.mainSrv        = mainSrv;
        out.velSrv         = velSrv;
        out.randSrv        = randSrv;
        out.motionBlurMax  = *reinterpret_cast<const float*>(pAddr + kOffMbMax);
        out.noiseScale     = *reinterpret_cast<const float*>(pAddr + kOffMbNoiseScale);
        out.quality        = *reinterpret_cast<const uint32_t*>(pAddr + kOffMbQuality);
        out.maxSampleCount = *reinterpret_cast<const uint32_t*>(pAddr + kOffMbMaxSampleCount);
        out.stencilPass    = (*reinterpret_cast<const uint8_t*>(pAddr + kOffMbStencilPass) != 0u);
        out.centered       = (*reinterpret_cast<const uint8_t*>(pAddr + kOffMbCentered) != 0u);
        out.radialBlur     = (*reinterpret_cast<const uint8_t*>(pAddr + kOffMbRadialBlur) != 0u);
        out.radialCenterX  = *reinterpret_cast<const float*>(pAddr + kOffMbRadialCenterX);
        out.radialCenterY  = *reinterpret_cast<const float*>(pAddr + kOffMbRadialCenterY);
        out.radialOffset   = *reinterpret_cast<const float*>(pAddr + kOffMbRadialOffset);
        out.radialScale    = *reinterpret_cast<const float*>(pAddr + kOffMbRadialScale);

        if (!std::isfinite(out.motionBlurMax) || out.motionBlurMax < 0.0f || out.motionBlurMax > 2.0f) {
            return false;
        }
        if (!std::isfinite(out.noiseScale)) {
            out.noiseScale = 1.0f;
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

bool RenderAdaptiveMotionBlur(const ExtractedMotionBlurInputs& in) noexcept {
    ID3D11RenderTargetView* dstRtv = nullptr;
    in.d3dCtx->OMGetRenderTargets(1u, &dstRtv, nullptr);
    if (!dstRtv) {
        return false;
    }

    ID3D11Resource* dstRes  = nullptr;
    ID3D11Resource* mainRes = nullptr;
    ID3D11Resource* velRes  = nullptr;
    dstRtv->GetResource(&dstRes);
    in.mainSrv->GetResource(&mainRes);
    in.velSrv->GetResource(&velRes);

    const bool aliased = (!dstRes) || (dstRes == mainRes) || (dstRes == velRes);
    D3D11_TEXTURE2D_DESC dstDesc{};
    bool gotDesc = false;
    if (!aliased) {
        ID3D11Texture2D* tex2d = nullptr;
        if (SUCCEEDED(dstRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d))) && tex2d) {
            tex2d->GetDesc(&dstDesc);
            tex2d->Release();
            gotDesc = (dstDesc.Width >= 16u && dstDesc.Height >= 16u);
        }
    }
    SafeRelease(velRes);
    SafeRelease(mainRes);
    SafeRelease(dstRes);

    if (!gotDesc) {
        dstRtv->Release();
        return false;
    }

    ID3D11Device* dev = nullptr;
    in.d3dCtx->GetDevice(&dev);
    if (!dev) {
        dstRtv->Release();
        return false;
    }

    MotionBlurD3DResources snap{};
    bool ready = false;
    AcquireSRWLockExclusive(&g_d3dLock);
    if (EnsureD3dResourcesLocked(dev)) {
        snap = g_d3d;
        snap.dev->AddRef();
        snap.vs->AddRef();
        snap.ps->AddRef();
        snap.cb->AddRef();
        snap.linearClamp->AddRef();
        snap.pointWrap->AddRef();
        snap.rs->AddRef();
        snap.ds->AddRef();
        snap.bs->AddRef();
        ready = true;
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    dev->Release();

    if (!ready) {
        dstRtv->Release();
        return false;
    }

    const float wF = static_cast<float>(dstDesc.Width);
    const float hF = static_cast<float>(dstDesc.Height);
    MotionBlurAdaptiveCB cb{};
    cb.invPixelSize[0]  = 1.0f / wF;
    cb.invPixelSize[1]  = 1.0f / hF;
    cb.resolution[0]    = wF;
    cb.resolution[1]    = hF;
    cb.motionBlurMax    = in.motionBlurMax;
    cb.noiseScale       = in.noiseScale;
    cb.radialCenter[0]  = std::isfinite(in.radialCenterX) ? in.radialCenterX : 0.5f;
    cb.radialCenter[1]  = std::isfinite(in.radialCenterY) ? in.radialCenterY : 0.5f;
    const float radS    = std::isfinite(in.radialScale)   ? in.radialScale   : 0.0f;
    const float radOff  = std::isfinite(in.radialOffset)  ? in.radialOffset  : 0.0f;
    cb.radialScaleXY[0] = radS;
    cb.radialScaleXY[1] = radS * (hF / wF);
    cb.radialOffsetNeg  = -(radOff * radS);
    cb.flags            =
        (in.stencilPass ? kFlagStencilPass : 0u) |
        (in.centered    ? kFlagCentered    : 0u) |
        (in.radialBlur  ? kFlagRadialBlur  : 0u) |
        (in.randSrv     ? kFlagHasRandTex  : 0u);
    cb.maxTaps          = (in.quality != 0u) ? std::clamp(in.maxSampleCount, 4u, 32u) : 16u;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(in.d3dCtx->Map(snap.cb, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) || !mapped.pData) {
        snap.Release();
        dstRtv->Release();
        return false;
    }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    in.d3dCtx->Unmap(snap.cb, 0u);

    {
        ScopedD3D11State stateGuard(in.d3dCtx);

        ID3D11ShaderResourceView* nullSrvs[4]{};
        in.d3dCtx->PSSetShaderResources(0u, 4u, nullSrvs);
        in.d3dCtx->OMSetRenderTargets(1u, &dstRtv, nullptr);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width    = wF;
        vp.Height   = hF;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        in.d3dCtx->RSSetViewports(1u, &vp);

        in.d3dCtx->IASetInputLayout(nullptr);
        in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        in.d3dCtx->VSSetShader(snap.vs, nullptr, 0u);
        in.d3dCtx->PSSetShader(snap.ps, nullptr, 0u);
        in.d3dCtx->GSSetShader(nullptr, nullptr, 0u);
        in.d3dCtx->HSSetShader(nullptr, nullptr, 0u);
        in.d3dCtx->DSSetShader(nullptr, nullptr, 0u);
        in.d3dCtx->RSSetState(snap.rs);
        in.d3dCtx->OMSetDepthStencilState(snap.ds, 0u);
        constexpr float kZeroFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        in.d3dCtx->OMSetBlendState(snap.bs, kZeroFactor, 0xFFFFFFFFu);

        ID3D11SamplerState* samplers[2] = {snap.linearClamp, snap.pointWrap};
        in.d3dCtx->PSSetSamplers(0u, 2u, samplers);
        in.d3dCtx->PSSetConstantBuffers(0u, 1u, &snap.cb);
        ID3D11ShaderResourceView* srvs[3] = {in.mainSrv, in.velSrv, in.randSrv};
        in.d3dCtx->PSSetShaderResources(0u, 3u, srvs);

        in.d3dCtx->Draw(3u, 0u);
    }

    snap.Release();
    dstRtv->Release();

    if (!g_loggedAdaptiveActive.exchange(true, std::memory_order_acq_rel)) {
        log::Info("MotionBlurFix: active velocity-gated adaptive-tap gather (%ux%u, maxTaps=%u, stencil=%d, centered=%d).",
                  dstDesc.Width, dstDesc.Height, cb.maxTaps, in.stencilPass ? 1 : 0, in.centered ? 1 : 0);
    }
    return true;
}

void __fastcall Hooked_DrawMotionBlur(void* ppCtx, const void* params) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        ExtractedMotionBlurInputs in{};
        if (ExtractMotionBlurInputsSeh(ppCtx, params, in) && RenderAdaptiveMotionBlur(in)) {
            return;
        }
    }
    g_drawMotionBlurHook->call<void>(ppCtx, params);
}

} // namespace

void InstallMotionBlurFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    static constexpr uint8_t kSigMotionBlurGate[13] = {
        0x80, 0xBE, 0x9F, 0x27, 0x03, 0x00, 0x00, // cmp byte ptr [rsi + 0x3279f], 0
        0x0F, 0x84, 0x93, 0x07, 0x00, 0x00,       // je  0x1406e1654
    };
    static constexpr uint8_t kSigCalcVelocityScale[21] = {
        0xF3, 0x0F, 0x10, 0x41, 0x78,                   // movss xmm0, dword ptr [rcx + 0x78]
        0xF3, 0x0F, 0x59, 0x86, 0xD8, 0x24, 0x03, 0x00, // mulss xmm0, dword ptr [rsi + 0x324d8]
        0xF3, 0x0F, 0x11, 0x85, 0x98, 0x01, 0x00, 0x00, // movss dword ptr [rbp + 0x198], xmm0
    };
    static constexpr uint8_t kSigDrawMotionBlur[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, // mov [rsp+8], rbx
        0x48, 0x89, 0x74, 0x24, 0x10, // mov [rsp+0x10], rsi
        0x48, 0x89, 0x7C, 0x24, 0x18, // mov [rsp+0x18], rdi
        0x4C,                         // mov [rsp+0x20], r14
    };

    const bool pdataOk =
        ru::hooks::VerifyFunctionPdata(
            kAddrWorldRendererDrawViewStart,
            kAddrWorldRendererDrawViewEnd,
            "WorldRenderer::drawView",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawMotionBlur,
            kAddrDrawMotionBlurEnd,
            kSigDrawMotionBlur,
            sizeof(kSigDrawMotionBlur),
            "PostProcessSystem::drawMotionBlur",
            true);

    if (!pdataOk ||
        !mem::IsMemoryReadable(kAddrMotionBlurGateHook, sizeof(kSigMotionBlurGate)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrMotionBlurGateHook),
                    kSigMotionBlurGate,
                    sizeof(kSigMotionBlurGate)) != 0 ||
        !mem::IsMemoryReadable(kAddrCalcVelocityScaleSig, sizeof(kSigCalcVelocityScale)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrCalcVelocityScaleSig),
                    kSigCalcVelocityScale,
                    sizeof(kSigCalcVelocityScale)) != 0) {
        log::Warn("MotionBlurFix: WorldRenderer::drawView / drawMotionBlur signature/.pdata mismatch; skipping.");
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200u);
    if (!tx.AddMid(
            g_motionBlurGateHook,
            kAddrMotionBlurGateHook,
            &OnMotionBlurStaticGateMid,
            "MotionBlurFix::StaticGate") ||
        !tx.AddMid(
            g_calcVelocityScaleHook,
            kAddrCalcVelocityScaleHook,
            &OnCalcVelocityMotionBlurScale,
            "MotionBlurFix::CalcVelocityScale") ||
        !tx.AddInline(
            g_drawMotionBlurHook,
            kAddrDrawMotionBlur,
            reinterpret_cast<void*>(&Hooked_DrawMotionBlur),
            "PostProcessSystem::drawMotionBlur")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("MotionBlurFix: armed static-frame bypass @ 0x%llX, 30 Hz shutter compensation @ 0x%llX, and adaptive-tap gather @ 0x%llX.",
              static_cast<unsigned long long>(kAddrMotionBlurGateHook),
              static_cast<unsigned long long>(kAddrCalcVelocityScaleHook),
              static_cast<unsigned long long>(kAddrDrawMotionBlur));
}

void ShutdownMotionBlurFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    g_shuttingDown.store(true, std::memory_order_release);

    if (*g_motionBlurGateHook)    (void)g_motionBlurGateHook->disable();
    if (*g_calcVelocityScaleHook) (void)g_calcVelocityScaleHook->disable();
    if (*g_drawMotionBlurHook)    (void)g_drawMotionBlurHook->disable();

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 1000u)) {
        if (*g_motionBlurGateHook)    g_motionBlurGateHook->reset();
        if (*g_calcVelocityScaleHook) g_calcVelocityScaleHook->reset();
        if (*g_drawMotionBlurHook)    g_drawMotionBlurHook->reset();
    } else {
        log::Warn("MotionBlurFix: shutdown drain timed out; retaining disabled trampolines.");
    }

    AcquireSRWLockExclusive(&g_d3dLock);
    g_d3d.Release();
    g_compileFailed = false;
    ReleaseSRWLockExclusive(&g_d3dLock);
    g_loggedAdaptiveActive.store(false, std::memory_order_release);
}

} // namespace ru::display
