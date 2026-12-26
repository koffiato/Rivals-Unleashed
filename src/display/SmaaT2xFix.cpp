// SPDX-License-Identifier: MIT
#include "display/SmaaT2xFix.h"
#include "display/D3d11Helpers.h"
#include "display/MotionVectors.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "display/TemporalAa.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {

namespace {

// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) addresses & signatures:
constexpr uintptr_t kRdataStart   = ru::frostbite::kRdataStart;
constexpr uintptr_t kRdataEnd     = ru::frostbite::kRdataEnd;

// WorldRenderer::drawView: inside the `PostProcessAntialiasingMode == 5` (SmaaT2x) branch,
// right before setting up SmaaParams and calling PostProcessSystem::drawSmaa (0x1406E2541).
//   0x1406E245D: 83 BA 44 02 00 00 05   cmp dword ptr [rdx + 0x244], 5
//   0x1406E2464: 0F 85 C6 00 00 00      jne 0x1406e2530
//   0x1406E246A: B8 01 00 00 00         mov eax, 1
//   0x1406E246F: 89 85 30 10 00 00      mov dword ptr [rbp + 0x1030], eax
constexpr uintptr_t kAddrWorldRendererSmaaT2xCheck = 0x1406E245DULL;
constexpr uintptr_t kAddrWorldRendererSmaaT2xHook  = 0x1406E246AULL;

// PostProcessSystem::drawSmaaEdgeDetection (0x1405CB380..0x1405CB4CF)
constexpr uintptr_t kAddrDrawSmaaEdgeDetection        = 0x1405CB380ULL;
// PostProcessSystem::drawSmaaTemporalReprojection (0x1405CB610..0x1405CB78D)
constexpr uintptr_t kAddrDrawSmaaTemporalReprojection = 0x1405CB610ULL;
// PostProcessSystem::drawQuad (0x1405C90F0..0x1405C915C)
constexpr uintptr_t kAddrPostProcessDrawQuad          = 0x1405C90F0ULL;
// RenderView::updateMatrices (0x1405B22C0): refreshes cached projectionMatrix (+0x2D0) when dirty (+0x90 & 1)
constexpr uintptr_t kAddrRenderViewUpdateMatrices     = 0x1405B22C0ULL;

// Verified Frostbite global shader parameter IDs used by drawSmaaEdgeDetection & drawSmaaTemporalReprojection:
constexpr uintptr_t kGlobalParamMainTexture  = 0x141D360BCULL; // t0 (srcColor / currColor)
constexpr uintptr_t kGlobalParamMainTexture2 = 0x141D360C0ULL; // t1 (predication depth / prevColor)
constexpr uintptr_t kGlobalParamMainTexture4 = 0x141D360C8ULL; // t3 (repurposed for 1x depth texture)
constexpr uintptr_t kGlobalParamRcpFrame     = 0x141D362ACULL; // cb0[0] (rcpFrame)

// Verified WorldRenderer / WorldRendererView / RenderView / Dx11RenderContext offsets:
constexpr uintptr_t kOffWorldRendererSettings     = 0x00C8ULL;  // WorldRenderSettings*
constexpr uintptr_t kOffWorldRendererFrameCount   = 0x0200ULL;  // uint32_t frameCount
constexpr uintptr_t kOffWrsReadOnlyDepthEnable    = 0x0115ULL;  // bool ReadOnlyDepthEnable

constexpr uintptr_t kOffViewDepthTexReadOnly      = 0x00E8ULL;  // Dx11Texture* 1x depth (ReadOnlyDepthEnable != 0)
constexpr uintptr_t kOffViewDepthTexFallback      = 0x0508ULL;  // Dx11Texture* 1x depth (ReadOnlyDepthEnable == 0)
constexpr uintptr_t kOffViewIndex                 = 0x0560ULL;  // uint32_t viewIndex (0..1)
constexpr uintptr_t kOffViewCurrRenderView        = 0x05D0ULL;  // RenderView currView (jittered)
constexpr uintptr_t kOffViewPrevRenderView        = 0x0EF0ULL;  // RenderView prevView (un-jittered)
constexpr uintptr_t kOffViewIsCameraCut           = 0x1810ULL;  // uint8_t isCameraCut (WorldViewParams + 0x12A0)
constexpr uintptr_t kOffViewInternalWidth         = 0x329B0ULL; // uint32_t scaled internal width
constexpr uintptr_t kOffViewInternalHeight        = 0x329B4ULL; // uint32_t scaled internal height

constexpr uintptr_t kOffRenderViewTransform       = 0x0000ULL;  // float[4][4] right/up/forward/trans (rows)
constexpr uintptr_t kOffRenderViewJitterOffset    = 0x0040ULL;  // float2 (jx, jy) in screen fraction
constexpr uintptr_t kOffRenderViewProjType        = 0x0060ULL;  // uint32_t projectionType (0 = perspective, non-zero = ortho)
constexpr uintptr_t kOffRenderViewDirtyFlags      = 0x0090ULL;  // uint32_t dirty bitmask (bit 0 = matrices dirty)
constexpr uintptr_t kOffRenderViewProjMatrix      = 0x02D0ULL;  // float[4][4] row-vector projection matrix

constexpr uintptr_t kOffPpDrawCtxRcpFrame         = 0x0010ULL;  // float4 rcpFrame
constexpr uintptr_t kOffPpDrawCtxRenderContext    = 0x0030ULL;  // Dx11RenderContext*
constexpr uintptr_t kOffDx11CtxD3D11Context       = 0x0018ULL;  // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCachedPS           = 0x1D00ULL;  // cached Dx11PixelShader*

// Exact Frostbite 3 Dx11SamplerDesc layout matched at 0x1405CB3EF..0x1405CB426 & 0x1405CB6B4..0x1405CB6EB
struct alignas(4) FrostbiteSamplerDesc {
    uint32_t addressU = 2;       // +0x00 Clamp
    uint32_t addressV = 2;       // +0x04 Clamp
    uint32_t addressW = 2;       // +0x08 Clamp
    uint32_t minFilter = 2;      // +0x0C Linear
    uint32_t magFilter = 2;      // +0x10 Linear
    uint32_t mipFilter = 0;      // +0x14 Point
    uint32_t mipLodBias = 0;     // +0x18
    uint32_t maxAnisotropy = 16; // +0x1C
    uint32_t compareFunc = 1;    // +0x20
    uint8_t  borderColor = 0;    // +0x24
    uint8_t  pad[3]{};           // +0x25..+0x27
    uint32_t flags = 0;          // +0x28
};
static_assert(sizeof(FrostbiteSamplerDesc) == 0x2C, "Unexpected FrostbiteSamplerDesc size");

// Exact 12-byte Frostbite DepthStencilDesc for SMAA edge detection stencil-write (0x1405CB435..0x1405CB455):
// stencilEnable=1, stencilRef=1, readMask=0xFF, writeMask=0xFF, frontFunc=ALWAYS(7), passOp=REPLACE(2)
constexpr uint8_t kDepthStencilEdgeWriteDesc[12] = {
    0x01, 0x01, 0xFF, 0xFF, 0x07, 0x00, 0x00, 0x02, 0x07, 0x00, 0x00, 0x00,
};

// Exact 12-byte Frostbite DepthStencilDesc copied at 0x1405CB682..0x1405CB699 (depth/stencil off)
constexpr uint8_t kDepthStencilDisabledDesc[12] = {
    0x00, 0x00, 0xFF, 0xFF, 0x07, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00,
};

// Constant buffer bound at PS slot b1 (16-byte aligned, 96 bytes).
// Pre-bakes UV -> NDC -> prevClip -> (prevU*w, prevV*w, prevW) on the CPU so the pixel shader
// evaluates exact FP32 reprojection in 3 mad + 1 rcp instructions with zero matrix setup.
struct alignas(16) SmaaT2xConstantBuffer {
    float reprojX[4]{};           // d(prevU*w, prevV*w, prevW) / du
    float reprojY[4]{};           // d(prevU*w, prevV*w, prevW) / dv
    float reprojZ[4]{};           // d(prevU*w, prevV*w, prevW) / dDepth
    float reprojW[4]{};           // constant term
    float rcpFrame[2]{};          // (1/W, 1/H)
    float frameSize[2]{};         // (W, H)
    float maxBlendWeight = 0.50f; // 0.50 = true 2-frame RGSS FIR
    uint32_t useReactiveMask = 0; // 1 when reactiveTex (t4) is bound
    float pad[2]{};
};
static_assert(sizeof(SmaaT2xConstantBuffer) == 96, "Unexpected SmaaT2xConstantBuffer size");

// Per-frame data passed from WorldRenderer::drawView (0x1406E246A) to drawSmaaTemporalReprojection (0x1405CB610).
// Protected by SRWLOCK; zero thread_local usage (keeps PE .tls section count strictly zero).
struct PendingT2xFrame {
    bool valid = false;
    bool isCameraCut = true;
    bool isStaticCamera = false;
    bool hasReprojMatrix = false;
    bool reversedZ = false;
    uint32_t viewIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameCount = 0;
    void* depthTexture = nullptr;
    float reprojX[4]{};
    float reprojY[4]{};
    float reprojZ[4]{};
    float reprojW[4]{};
};

// Optimized HLSL ps_5_0 replacement for Dx11/SMAAEdgeDetection (Pass 1, used by both SMAA 1x and SMAA T2x).
// Matches Frostbite's shipped SMAAEdgeDetection_vs output signature (SV_Position + TEXCOORD0..3) and t0/t1/s0
// bindings. Uses luma already packed in srcColor.a by drawFinalPost/Tonemapper via GatherAlpha, and defers
// the 33 MB depthTex GatherRed read to the tiny ~1-4% pixel band where 0.12 <= delta < 0.20 (skipping depth
// bandwidth completely on ~95%+ of pixels while preserving exact depth-predicated edge detection).
constexpr const char kSmaaEdgeDetectionHlsl[] = R"HLSL(
Texture2D<float4> mainTexture  : register(t0);
Texture2D<float>  depthTexture : register(t1);
SamplerState      mainSampler  : register(s0);

struct PSInput
{
    float4 pos  : SV_Position;
    float2 uv   : TEXCOORD0;
    float4 off0 : TEXCOORD1; // (uv.x - rcp.x, uv.y, uv.x, uv.y - rcp.y)
    float4 off1 : TEXCOORD2; // (uv.x + rcp.x, uv.y, uv.x, uv.y + rcp.y)
    float4 off2 : TEXCOORD3; // (uv.x - 2*rcp.x, uv.y, uv.x, uv.y - 2*rcp.y)
};

float4 FinishEdgeLocalContrast(PSInput input, float4 lTL, float2 delta, float2 edges)
{
    if (dot(edges, float2(1.0, 1.0)) < 0.5)
    {
        discard;
    }

    float2 uvBR = 0.5 * (input.uv + float2(input.off1.x, input.off1.w));
    float4 lBR  = mainTexture.GatherAlpha(mainSampler, uvBR);
    float2 dRB  = abs(lTL.yy - lBR.zx);
    float  maxD = max(max(delta.x, delta.y), max(dRB.x, dRB.y));

    float  lLL  = mainTexture.SampleLevel(mainSampler, input.off2.xy, 0.0).a;
    float  lTT  = mainTexture.SampleLevel(mainSampler, input.off2.zw, 0.0).a;
    float2 d2   = abs(lTL.xz - float2(lLL, lTT));
    maxD = max(maxD, max(d2.x, d2.y));

    return float4(edges * step(0.5 * maxD, delta), 0.0, 0.0);
}

float4 main_pred(PSInput input) : SV_Target
{
    float2 uvTL  = 0.5 * (input.uv + float2(input.off0.x, input.off0.w));
    float4 lTL   = mainTexture.GatherAlpha(mainSampler, uvTL);
    float2 delta = abs(lTL.yy - lTL.xz);

    // Neither axis can pass even the depth-predicated 0.12 threshold: skip depth read and discard immediately.
    if (max(delta.x, delta.y) < 0.12)
    {
        discard;
    }

    float2 thr = float2(0.20, 0.20);
    [branch]
    if ((delta.x >= 0.12 && delta.x < 0.20) || (delta.y >= 0.12 && delta.y < 0.20))
    {
        float4 zTL = depthTexture.GatherRed(mainSampler, uvTL);
        float2 dz  = abs(zTL.yy - zTL.xz);
        thr = (dz >= 0.01) ? float2(0.12, 0.12) : float2(0.20, 0.20);
    }

    float2 edges = step(thr, delta);
    return FinishEdgeLocalContrast(input, lTL, delta, edges);
}

float4 main_nopred(PSInput input) : SV_Target
{
    float2 uvTL  = 0.5 * (input.uv + float2(input.off0.x, input.off0.w));
    float4 lTL   = mainTexture.GatherAlpha(mainSampler, uvTL);
    float2 delta = abs(lTL.yy - lTL.xz);

    float2 edges = step(float2(0.10, 0.10), delta);
    return FinishEdgeLocalContrast(input, lTL, delta, edges);
}
)HLSL";

// Optimized HLSL ps_5_0 replacement for Dx11/SMAATemporalReprojection (Pass 4).
// Matches Frostbite's shipped VS (0x4E1A70) output signature (SV_Position + TEXCOORD0 float2)
// and Frostbite's t0/t1/t3/s0 bindings, adding cb1 (b1) for pre-baked FP32 reprojection and
// t2/t4 for MotionVectors R16G16_FLOAT + R8_UNORM reactive mask integration.
// Provides specialized zero-branch entry points selected per-frame on the CPU:
//   - main_mv_stdz / main_mv_revz: 3x3 closest-depth velocity dilation on depthTex (t3) -> mvTex (t2),
//     2-frame FIR (0.50), 5-cross hull clamp, fractional-offset Laplacian unsharp, dual-gate taper,
//     and reactiveTex (t4) blend-weight damping.
//   - main_moving_stdz / main_moving_revz: inline camera-reprojection fallback when MVs are unavailable.
//   - main_static: zero depth read, zero reprojection fallback for static cameras without MVs.
//   - main_cut: single-tap passthrough on camera cuts / historyReset / first frame / resize.
constexpr const char kSmaaT2xReprojectionHlsl[] = R"HLSL(
Texture2D<float4> currColorTex : register(t0);
Texture2D<float4> prevColorTex : register(t1);
Texture2D<float2> mvTex        : register(t2);
Texture2D<float>  depthTex     : register(t3);
Texture2D<float>  reactiveTex  : register(t4);
SamplerState      linearClamp  : register(s0);

cbuffer SmaaT2xParams : register(b1)
{
    float4 reprojX;
    float4 reprojY;
    float4 reprojZ;
    float4 reprojW;
    float2 rcpFrame;
    float2 frameSize;
    float  maxBlendWeight;
    uint   useReactiveMask;
    float2 pad;
};

struct PSInput
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float4 ResolveMv(PSInput input, const bool isRevZ)
{
    int2 maxPx = max(int2(frameSize) - int2(1, 1), int2(1, 1));
    int2 px    = clamp(int2(input.pos.xy), int2(0, 0), maxPx);
    int2 cpx   = clamp(px, int2(1, 1), max(maxPx - int2(1, 1), int2(1, 1)));

    float4 curr = currColorTex.Load(int3(px, 0));
    float3 cL   = currColorTex.Load(int3(cpx, 0), int2(-1,  0)).rgb;
    float3 cR   = currColorTex.Load(int3(cpx, 0), int2( 1,  0)).rgb;
    float3 cT   = currColorTex.Load(int3(cpx, 0), int2( 0, -1)).rgb;
    float3 cB   = currColorTex.Load(int3(cpx, 0), int2( 0,  1)).rgb;

    // 3x3 closest-depth velocity dilation (2x GatherRed + 2x corner Load)
    // matching Frostbite reverse/forward depth convention.
    float2 uv0 = input.uv - 0.5 * rcpFrame;
    float4 g0  = depthTex.GatherRed(linearClamp, uv0);
    float4 g1  = depthTex.GatherRed(linearClamp, uv0, int2(1, 1));
    float  dTR = depthTex.Load(int3(min(px.x + 1, maxPx.x), max(px.y - 1, 0), 0));
    float  dBL = depthTex.Load(int3(max(px.x - 1, 0), min(px.y + 1, maxPx.y), 0));

    float bestD = isRevZ
        ? max(max(max(g0.y, g0.w), max(g0.z, dTR)), max(max(g0.x, g1.z), max(dBL, max(g1.x, g1.y))))
        : min(min(min(g0.y, g0.w), min(g0.z, dTR)), min(min(g0.x, g1.z), min(dBL, min(g1.x, g1.y))));
    int2 bestOff = int2(0, 0);
    [branch]
    if (bestD != g0.y)
    {
        if (g0.w == bestD)      { bestOff = int2(-1, -1); }
        else if (g0.z == bestD) { bestOff = int2( 0, -1); }
        else if (dTR  == bestD) { bestOff = int2( 1, -1); }
        else if (g0.x == bestD) { bestOff = int2(-1,  0); }
        else if (g1.z == bestD) { bestOff = int2( 1,  0); }
        else if (dBL  == bestD) { bestOff = int2(-1,  1); }
        else if (g1.x == bestD) { bestOff = int2( 0,  1); }
        else if (g1.y == bestD) { bestOff = int2( 1,  1); }
    }

    int2   bestPx    = clamp(px + bestOff, int2(0, 0), maxPx);
    float2 dilatedMV = mvTex.Load(int3(bestPx, 0)).xy;
    float2 rUV       = input.uv + dilatedMV;
    float3 prevRgb   = prevColorTex.SampleLevel(linearClamp, rUV, 0.0).rgb;

    // 5-tap cross color hull + zero-extra-fetch fractional-offset Laplacian unsharp compensation.
    float3 mn  = min(curr.rgb, min(min(cL, cR), min(cT, cB)));
    float3 mx  = max(curr.rgb, max(max(cL, cR), max(cT, cB)));
    float3 lap = curr.rgb - 0.25 * (cL + cR + cT + cB);

    float2 f    = frac(rUV * frameSize - 0.5);
    float  blur = f.x * (1.0 - f.x) + f.y * (1.0 - f.y);
    prevRgb     = saturate(prevRgb + lap * (0.35 * blur));

    float3 clamped = clamp(prevRgb, mn, mx);

    // Dual-gated rejection taper damped by transparent-only reactive mask.
    float3 ex          = abs(prevRgb - clamped);
    float  ae          = max(ex.x, max(ex.y, ex.z));
    float  span        = max(mx.x - mn.x, max(mx.y - mn.y, mx.z - mn.z));
    float  relR        = saturate(ae / (0.75 * span + 1e-4));
    float  absR        = saturate((ae - 0.015) * (1.0 / 0.065));
    float  valid       = all(rUV >= 0.0 && rUV <= 1.0) ? maxBlendWeight : 0.0;
#if USE_REACTIVE
    float  reactive    = reactiveTex.SampleLevel(linearClamp, input.uv, 0.0).x;
    float  blendWeight = valid * (1.0 - relR * absR) * saturate(1.0 - reactive);
#else
    float  blendWeight = valid * (1.0 - relR * absR);
#endif
    return float4(lerp(curr.rgb, clamped, blendWeight), curr.a);
}

float4 main_mv_stdz(PSInput input) : SV_Target
{
    return ResolveMv(input, false);
}

float4 main_mv_revz(PSInput input) : SV_Target
{
    return ResolveMv(input, true);
}

float4 ResolveMoving(PSInput input, const bool isRevZ)
{
    int2 maxPx = max(int2(frameSize) - int2(1, 1), int2(1, 1));
    int2 px    = clamp(int2(input.pos.xy), int2(0, 0), maxPx);
    int2 cpx   = clamp(px, int2(1, 1), max(maxPx - int2(1, 1), int2(1, 1)));

    // Issue all 5 current-frame cross loads + 2x GatherRed (7-pixel symmetric depth dilation)
    // without divergent branches for full memory latency hiding.
    float4 curr = currColorTex.Load(int3(px, 0));
    float3 cL   = currColorTex.Load(int3(cpx, 0), int2(-1,  0)).rgb;
    float3 cR   = currColorTex.Load(int3(cpx, 0), int2( 1,  0)).rgb;
    float3 cT   = currColorTex.Load(int3(cpx, 0), int2( 0, -1)).rgb;
    float3 cB   = currColorTex.Load(int3(cpx, 0), int2( 0,  1)).rgb;

    float2 uv0 = input.uv - 0.5 * rcpFrame;
    float  bestD;
    if (isRevZ)
    {
        float4 g0 = depthTex.GatherRed(linearClamp, uv0);
        bestD     = max(max(g0.x, g0.y), max(g0.z, g0.w));
        float4 g1 = depthTex.GatherRed(linearClamp, uv0, int2(1, 1));
        bestD     = max(bestD, max(max(g1.x, g1.y), g1.z));
    }
    else
    {
        float4 g0 = depthTex.GatherRed(linearClamp, uv0);
        bestD     = min(min(g0.x, g0.y), min(g0.z, g0.w));
        float4 g1 = depthTex.GatherRed(linearClamp, uv0, int2(1, 1));
        bestD     = min(bestD, min(min(g1.x, g1.y), g1.z));
    }

    // Pre-baked uv -> prevUvW projection (3 mad + 1 rcp).
    float3 p       = mad(bestD, reprojZ.xyz, mad(input.uv.x, reprojX.xyz, mad(input.uv.y, reprojY.xyz, reprojW.xyz)));
    float2 rUV     = p.xy / max(p.z, 1e-6);
    float3 prevRgb = prevColorTex.SampleLevel(linearClamp, rUV, 0.0).rgb;

    // 5-tap cross color hull + zero-extra-fetch fractional-offset Laplacian unsharp compensation
    // (0.0 at exact texel centers, peaks at half-texel bilinear offsets to counteract softening).
    float3 mn  = min(curr.rgb, min(min(cL, cR), min(cT, cB)));
    float3 mx  = max(curr.rgb, max(max(cL, cR), max(cT, cB)));
    float3 lap = curr.rgb - 0.25 * (cL + cR + cT + cB);

    float2 f    = frac(rUV * frameSize - 0.5);
    float  blur = f.x * (1.0 - f.x) + f.y * (1.0 - f.y);
    prevRgb     = saturate(prevRgb + lap * (0.35 * blur));

    float3 clamped = clamp(prevRgb, mn, mx);

    // Branchless dual-gated rejection taper: holds exact 0.50 RGSS FIR weight whenever history
    // lies inside the hull or within 8-bit quantization noise (~4/255), tapering smoothly to crisp
    // SMAA 1x on moving objects and disocclusions so rejected pixels never smear hull extrema.
    float3 ex    = abs(prevRgb - clamped);
    float  ae    = max(ex.x, max(ex.y, ex.z));
    float  span  = max(mx.x - mn.x, max(mx.y - mn.y, mx.z - mn.z));
    float  relR  = saturate(ae / (0.75 * span + 1e-4));
    float  absR  = saturate((ae - 0.015) * (1.0 / 0.065));
    float  valid = (p.z > 1e-6 && all(rUV >= 0.0 && rUV <= 1.0)) ? maxBlendWeight : 0.0;
    return float4(lerp(curr.rgb, clamped, valid * (1.0 - relR * absR)), curr.a);
}

float4 main_moving_stdz(PSInput input) : SV_Target
{
    return ResolveMoving(input, false);
}

float4 main_moving_revz(PSInput input) : SV_Target
{
    return ResolveMoving(input, true);
}

float4 main_static(PSInput input) : SV_Target
{
    int2 maxPx = max(int2(frameSize) - int2(1, 1), int2(1, 1));
    int2 px    = clamp(int2(input.pos.xy), int2(0, 0), maxPx);
    int2 cpx   = clamp(px, int2(1, 1), max(maxPx - int2(1, 1), int2(1, 1)));

    float4 curr    = currColorTex.Load(int3(px, 0));
    float3 prevRgb = prevColorTex.Load(int3(px, 0)).rgb;
    float3 cL      = currColorTex.Load(int3(cpx, 0), int2(-1,  0)).rgb;
    float3 cR      = currColorTex.Load(int3(cpx, 0), int2( 1,  0)).rgb;
    float3 cT      = currColorTex.Load(int3(cpx, 0), int2( 0, -1)).rgb;
    float3 cB      = currColorTex.Load(int3(cpx, 0), int2( 0,  1)).rgb;

    float3 mn      = min(curr.rgb, min(min(cL, cR), min(cT, cB)));
    float3 mx      = max(curr.rgb, max(max(cL, cR), max(cT, cB)));
    float3 clamped = clamp(prevRgb, mn, mx);

    float3 ex   = abs(prevRgb - clamped);
    float  ae   = max(ex.x, max(ex.y, ex.z));
    float  span = max(mx.x - mn.x, max(mx.y - mn.y, mx.z - mn.z));
    float  relR = saturate(ae / (0.75 * span + 1e-4));
    float  absR = saturate((ae - 0.015) * (1.0 / 0.065));
    return float4(lerp(curr.rgb, clamped, maxBlendWeight * (1.0 - relR * absR)), curr.a);
}

float4 main_cut(PSInput input) : SV_Target
{
    return currColorTex.SampleLevel(linearClamp, input.uv, 0.0);
}
)HLSL";

using FnPostProcessDrawQuad      = void(__fastcall*)(void* ppDrawCtx);
using FnRenderViewUpdateMatrices = void(__fastcall*)(void* renderView);

// Dx11RenderContext vtable function signatures (verified from 0x1405CB380..0x1405CB769)
using FnCtxSetShaderProgram = void(__fastcall*)(void* renderCtx, uint32_t programId, const void* permFlags);
using FnCtxSetBlendState    = void(__fastcall*)(void* renderCtx, uint32_t blendMode);
using FnCtxSetDepthStencil  = void(__fastcall*)(void* renderCtx, const void* dsDesc);
using FnCtxSetTexture       = void(__fastcall*)(void* renderCtx, uint32_t paramId, void* texture, const void* samplerDesc);
using FnCtxSetVecParam      = void(__fastcall*)(void* renderCtx, uint32_t paramId, const float* vec4);

constexpr uint32_t kMaxViewContinuitySlots = 2U;

struct ViewContinuityState {
    uint32_t lastWidth = 0;
    uint32_t lastHeight = 0;
    uint32_t lastFrameCount = 0;
    bool lastWasCameraCut = true;
    bool hasPrevFrame = false;
};

SRWLOCK g_frameLock = SRWLOCK_INIT;
PendingT2xFrame g_pendingFrame{};
ViewContinuityState g_viewContinuity[kMaxViewContinuitySlots]{};

SRWLOCK g_d3dLock = SRWLOCK_INIT;
ID3D11Device* g_cachedDevice = nullptr;
ID3D11PixelShader* g_edgePredPS = nullptr;
ID3D11PixelShader* g_edgeNoPredPS = nullptr;
ID3D11PixelShader* g_mvStdZPS = nullptr;
ID3D11PixelShader* g_mvRevZPS = nullptr;
ID3D11PixelShader* g_mvStdZReactPS = nullptr;
ID3D11PixelShader* g_mvRevZReactPS = nullptr;
ID3D11PixelShader* g_movingStdZPS = nullptr;
ID3D11PixelShader* g_movingRevZPS = nullptr;
ID3D11PixelShader* g_staticPS = nullptr;
ID3D11PixelShader* g_cutPS = nullptr;
ID3D11Buffer* g_cb1 = nullptr;
bool g_shaderCompileFailed = false;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid>    g_captureSmaaT2xMidHook{};
ru::NoDestruct<SafetyHookInline> g_drawSmaaEdgeHook{};
ru::NoDestruct<SafetyHookInline> g_drawSmaaHook{};
bool g_canCallUpdateMatrices = false;
std::atomic<bool> g_installed{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<bool> g_loggedFirstEdgeDraw{false};
std::atomic<bool> g_loggedFirstCustomDraw{false};

bool ComputeReprojectionMatrixFromViewsSeh(
    uintptr_t wrViewAddr,
    uintptr_t wrAddr,
    PendingT2xFrame& outFrame) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(wrViewAddr) || !ru::seh::IsPlausibleUserPtr(wrAddr)) {
        return false;
    }

    float currXf[16]{};
    float prevXf[16]{};
    float currProjF[16]{};
    float prevProjF[16]{};
    float currJitter[2]{};
    float prevJitter[2]{};
    uint32_t currProjType = 0;
    uint32_t prevProjType = 0;
    uint8_t nativeCut = 1;
    uint32_t viewIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameCount = 0;
    void* depthTex = nullptr;

    __try {
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }
        const uint8_t readOnlyDepth = *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsReadOnlyDepthEnable);
        depthTex = *reinterpret_cast<void* const*>(
            wrViewAddr + (readOnlyDepth ? kOffViewDepthTexReadOnly : kOffViewDepthTexFallback));
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(depthTex))) {
            return false;
        }

        const uint32_t rawViewIndex = *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewIndex);
        viewIndex  = (rawViewIndex < kMaxViewContinuitySlots) ? rawViewIndex : 0U;
        width      = *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewInternalWidth);
        height     = *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewInternalHeight);
        frameCount = *reinterpret_cast<const uint32_t*>(wrAddr + kOffWorldRendererFrameCount);
        nativeCut  = *reinterpret_cast<const uint8_t*>(wrViewAddr + kOffViewIsCameraCut);

        if (width < 4 || height < 4 || width > 16384 || height > 16384) {
            return false;
        }

        const uintptr_t currViewAddr = wrViewAddr + kOffViewCurrRenderView;
        const uintptr_t prevViewAddr = wrViewAddr + kOffViewPrevRenderView;

        // When Motion Blur is Off, WorldRenderer skips CalcVelocityFromZBuffer (0x1406E1018..0x1406E106D),
        // so prevView's cached projectionMatrix (+0x2D0) may still be marked dirty (+0x90 & 1).
        // Flush via Frostbite's RenderView::updateMatrices (0x1405B22C0) before reading +0x2D0.
        if (g_canCallUpdateMatrices) {
            const auto fnUpdate = reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices);
            if ((*reinterpret_cast<const uint8_t*>(currViewAddr + kOffRenderViewDirtyFlags) & 1u) != 0) {
                fnUpdate(reinterpret_cast<void*>(currViewAddr));
            }
            if ((*reinterpret_cast<const uint8_t*>(prevViewAddr + kOffRenderViewDirtyFlags) & 1u) != 0) {
                fnUpdate(reinterpret_cast<void*>(prevViewAddr));
            }
        }

        currProjType = *reinterpret_cast<const uint32_t*>(currViewAddr + kOffRenderViewProjType);
        prevProjType = *reinterpret_cast<const uint32_t*>(prevViewAddr + kOffRenderViewProjType);

        std::memcpy(currXf,     reinterpret_cast<const void*>(currViewAddr + kOffRenderViewTransform),    sizeof(currXf));
        std::memcpy(prevXf,     reinterpret_cast<const void*>(prevViewAddr + kOffRenderViewTransform),    sizeof(prevXf));
        std::memcpy(currJitter, reinterpret_cast<const void*>(currViewAddr + kOffRenderViewJitterOffset), sizeof(currJitter));
        std::memcpy(prevJitter, reinterpret_cast<const void*>(prevViewAddr + kOffRenderViewJitterOffset), sizeof(prevJitter));
        std::memcpy(currProjF,  reinterpret_cast<const void*>(currViewAddr + kOffRenderViewProjMatrix),   sizeof(currProjF));
        std::memcpy(prevProjF,  reinterpret_cast<const void*>(prevViewAddr + kOffRenderViewProjMatrix),   sizeof(prevProjF));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    const bool isOrtho = (currProjType != 0U) || (prevProjType != 0U);

    // Build un-jittered projection matrices in double precision.
    // Verified from buildProjectionMatrix (0x1405A0530):
    //   perspective (projType == 0): m20_jittered = m20_unjittered + 2.0 * jitter.x,
    //                                m21_jittered = m21_unjittered + 2.0 * jitter.y.
    //   orthographic (projType != 0): bypass temporal reprojection cleanly (isCut = true).
    double currProj[4][4]{};
    double prevProj[4][4]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            currProj[r][c] = static_cast<double>(currProjF[r * 4 + c]);
            prevProj[r][c] = static_cast<double>(prevProjF[r * 4 + c]);
        }
    }
    if (!isOrtho) {
        currProj[2][0] -= 2.0 * static_cast<double>(currJitter[0]);
        currProj[2][1] -= 2.0 * static_cast<double>(currJitter[1]);
        prevProj[2][0] -= 2.0 * static_cast<double>(prevJitter[0]);
        prevProj[2][1] -= 2.0 * static_cast<double>(prevJitter[1]);
    }

    outFrame.valid        = true;
    outFrame.viewIndex    = viewIndex;
    outFrame.width        = width;
    outFrame.height       = height;
    outFrame.frameCount   = frameCount;
    outFrame.depthTexture = depthTex;
    // For RH DX11 standard Z [0,1]: proj[3][2] = near*far/(near-far) < 0.
    // For RH DX11 reversed Z [1,0]: proj[3][2] = near*far/(far-near) > 0.
    outFrame.reversedZ    = (currProj[3][2] > 0.0);

    const MotionVectorViewResources mvRes = GetMotionVectorViewResources(viewIndex);
    const bool mvReady = mvRes.valid && mvRes.mvSrv != nullptr &&
                         mvRes.width == width && mvRes.height == height;

    bool isCut = (nativeCut != 0) || isOrtho;
    if (mvReady && !isCut) {
        // MotionVectors provides exact reprojection; skip double 4x4 matrix inversion on CPU.
        bool staticCam = true;
        for (int i = 0; i < 16 && staticCam; ++i) {
            if (i == 3 || i == 7 || i == 11 || i == 15) {
                continue;
            }
            const double tol = (i >= 12) ? 1e-5 : 1e-6;
            if (!std::isfinite(currXf[i]) || !std::isfinite(prevXf[i]) ||
                std::fabs(static_cast<double>(currXf[i]) - static_cast<double>(prevXf[i])) > tol) {
                staticCam = false;
            }
        }
        for (int r = 0; r < 4 && staticCam; ++r) {
            for (int c = 0; c < 4 && staticCam; ++c) {
                if (!std::isfinite(currProj[r][c]) || !std::isfinite(prevProj[r][c]) ||
                    std::fabs(currProj[r][c] - prevProj[r][c]) > 1e-6) {
                    staticCam = false;
                }
            }
        }
        outFrame.isStaticCamera  = staticCam;
        outFrame.hasReprojMatrix = false;
        outFrame.reprojX[0] = 1.0f;
        outFrame.reprojY[1] = 1.0f;
        outFrame.reprojW[2] = 1.0f;
    } else {
        // Camera-relative world transforms (matches WorldRenderer 0x1406E1190..0x1406E14BA):
        //   currWorldRel = [curr.right, curr.up, curr.forward, (0, 0, 0, 1)]
        //   prevCamRel   = [prev.right, prev.up, prev.forward, (prev.trans - curr.trans, 1)]
        double currWorldRel[4][4] = {
            {currXf[0],  currXf[1],  currXf[2],  0.0},
            {currXf[4],  currXf[5],  currXf[6],  0.0},
            {currXf[8],  currXf[9],  currXf[10], 0.0},
            {0.0,        0.0,        0.0,        1.0},
        };
        double prevCamRel[4][4] = {
            {prevXf[0],  prevXf[1],  prevXf[2],  0.0},
            {prevXf[4],  prevXf[5],  prevXf[6],  0.0},
            {prevXf[8],  prevXf[9],  prevXf[10], 0.0},
            {static_cast<double>(prevXf[12]) - static_cast<double>(currXf[12]),
             static_cast<double>(prevXf[13]) - static_cast<double>(currXf[13]),
             static_cast<double>(prevXf[14]) - static_cast<double>(currXf[14]),
             1.0},
        };

        double invCurrProj[4][4]{};
        double prevViewRel[4][4]{};
        bool mathOk = !isOrtho && InvertMat4d(currProj, invCurrProj) && InvertMat4d(prevCamRel, prevViewRel);

        double tmp1[4][4]{};
        double tmp2[4][4]{};
        double currToPrev[4][4]{};
        double maxIdentityDev = 1.0;
        if (mathOk) {
            MulMat4d(invCurrProj, currWorldRel, tmp1);
            MulMat4d(tmp1, prevViewRel, tmp2);
            MulMat4d(tmp2, prevProj, currToPrev);
            maxIdentityDev = 0.0;
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) {
                    if (!std::isfinite(currToPrev[r][c])) {
                        mathOk = false;
                    } else {
                        const double dev = std::fabs(currToPrev[r][c] - ((r == c) ? 1.0 : 0.0));
                        if (dev > maxIdentityDev) {
                            maxIdentityDev = dev;
                        }
                    }
                }
            }
        }

        isCut = (nativeCut != 0) || !mathOk;
        outFrame.isStaticCamera  = (!isCut && maxIdentityDev < 1e-6);
        outFrame.hasReprojMatrix = mathOk;

        if (!mathOk) {
            outFrame.reprojX[0] = 1.0f;
            outFrame.reprojY[1] = 1.0f;
            outFrame.reprojW[2] = 1.0f;
        } else {
            // Pre-bake M_uv = UvToNdc * currToPrev * ClipToUvW in double precision so the pixel shader
            // computes [prevU*w, prevV*w, prevW] = u*reprojX + v*reprojY + depth*reprojZ + reprojW.
            static constexpr double kUvToNdc[4][4] = {
                { 2.0,  0.0, 0.0, 0.0},
                { 0.0, -2.0, 0.0, 0.0},
                { 0.0,  0.0, 1.0, 0.0},
                {-1.0,  1.0, 0.0, 1.0},
            };
            static constexpr double kClipToUvW[4][4] = {
                {0.5,  0.0, 0.0, 0.0},
                {0.0, -0.5, 0.0, 0.0},
                {0.0,  0.0, 0.0, 0.0},
                {0.5,  0.5, 1.0, 0.0},
            };
            double uvTmp[4][4]{};
            double uvToPrev[4][4]{};
            MulMat4d(kUvToNdc, currToPrev, uvTmp);
            MulMat4d(uvTmp, kClipToUvW, uvToPrev);
            for (int c = 0; c < 3; ++c) {
                outFrame.reprojX[c] = static_cast<float>(uvToPrev[0][c]);
                outFrame.reprojY[c] = static_cast<float>(uvToPrev[1][c]);
                outFrame.reprojZ[c] = static_cast<float>(uvToPrev[2][c]);
                outFrame.reprojW[c] = static_cast<float>(uvToPrev[3][c]);
            }
            outFrame.reprojX[3] = 0.0f;
            outFrame.reprojY[3] = 0.0f;
            outFrame.reprojZ[3] = 0.0f;
            outFrame.reprojW[3] = 0.0f;
        }
    }

    AcquireSRWLockExclusive(&g_frameLock);
    const ViewContinuityState& prev = g_viewContinuity[viewIndex];
    const bool discontinuous =
        !prev.hasPrevFrame ||
        prev.lastWidth != width ||
        prev.lastHeight != height ||
        frameCount != (prev.lastFrameCount + 1U);

    outFrame.isCameraCut = isCut || discontinuous;
    if (outFrame.isCameraCut) {
        outFrame.isStaticCamera = false;
    }
    g_pendingFrame = outFrame;
    ReleaseSRWLockExclusive(&g_frameLock);
    return true;
}

void OnCaptureSmaaT2xViewMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    PendingT2xFrame frame{};
    if (!ComputeReprojectionMatrixFromViewsSeh(ctx.rsi, ctx.r15, frame)) {
        AcquireSRWLockExclusive(&g_frameLock);
        g_pendingFrame.valid = false;
        ReleaseSRWLockExclusive(&g_frameLock);
    }
}

struct PausedFreezeState {
    ID3D11Device*    dev           = nullptr;
    ID3D11Texture2D* frozenOutTex  = nullptr;
    uint32_t         width         = 0u;
    uint32_t         height        = 0u;
    DXGI_FORMAT      format        = DXGI_FORMAT_UNKNOWN;
    uint32_t         staticFrames  = 0u;
    uint64_t         lastRev       = 0ULL;
    bool             snapshotValid = false;
};

PausedFreezeState g_pausedFreeze{};

void ReleasePausedFreezeLocked(PausedFreezeState& pf) noexcept {
    SafeRelease(pf.frozenOutTex);
    SafeRelease(pf.dev);
    pf.width         = 0u;
    pf.height        = 0u;
    pf.format        = DXGI_FORMAT_UNKNOWN;
    pf.staticFrames  = 0u;
    pf.lastRev       = 0ULL;
    pf.snapshotValid = false;
}

bool TryGetBoundOmRt0TexSeh(
    void*                 ppDrawCtx,
    ID3D11DeviceContext*& outCtx,
    ID3D11Device*&        outDev,
    ID3D11Texture2D*&     outTex,
    D3D11_TEXTURE2D_DESC& outDesc) noexcept {
    outCtx  = nullptr;
    outDev  = nullptr;
    outTex  = nullptr;
    outDesc = D3D11_TEXTURE2D_DESC{};
    if (!ppDrawCtx) {
        return false;
    }
    __try {
        const auto ppAddr = reinterpret_cast<uintptr_t>(ppDrawCtx);
        const uintptr_t renderCtxAddr = *reinterpret_cast<const uintptr_t*>(ppAddr + kOffPpDrawCtxRenderContext);
        if (!ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            return false;
        }
        outCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3D11Context);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outCtx))) {
            outCtx = nullptr;
            return false;
        }
        ID3D11RenderTargetView* rtv0 = nullptr;
        outCtx->OMGetRenderTargets(1u, &rtv0, nullptr);
        if (!rtv0) {
            outCtx = nullptr;
            return false;
        }
        ID3D11Resource* res = nullptr;
        rtv0->GetResource(&res);
        rtv0->Release();
        if (!res) {
            outCtx = nullptr;
            return false;
        }
        const HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&outTex));
        res->Release();
        if (FAILED(hr) || !outTex) {
            outTex = nullptr;
            outCtx = nullptr;
            return false;
        }
        outTex->GetDesc(&outDesc);
        outCtx->GetDevice(&outDev);
        if (!outDev) {
            outTex->Release();
            outTex = nullptr;
            outCtx = nullptr;
            return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SafeRelease(outTex);
        SafeRelease(outDev);
        outCtx = nullptr;
        return false;
    }
}

void CopyOmRt0WithUnbind(
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D*     dst,
    ID3D11Texture2D*     src) noexcept {
    ID3D11RenderTargetView* rtv0 = nullptr;
    ID3D11DepthStencilView* dsv  = nullptr;
    ctx->OMGetRenderTargets(1u, &rtv0, &dsv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1u, &nullRtv, nullptr);
    ctx->CopyResource(dst, src);
    ctx->OMSetRenderTargets(1u, &rtv0, dsv);
    SafeRelease(rtv0);
    SafeRelease(dsv);
}

void ReleaseD3DResourcesLocked() noexcept {
    SafeRelease(g_cb1);
    SafeRelease(g_cutPS);
    SafeRelease(g_staticPS);
    SafeRelease(g_movingRevZPS);
    SafeRelease(g_movingStdZPS);
    SafeRelease(g_mvRevZReactPS);
    SafeRelease(g_mvStdZReactPS);
    SafeRelease(g_mvRevZPS);
    SafeRelease(g_mvStdZPS);
    SafeRelease(g_edgeNoPredPS);
    SafeRelease(g_edgePredPS);
    ReleasePausedFreezeLocked(g_pausedFreeze);
    g_cachedDevice = nullptr;
}

bool ReadPpDrawCtxSeh(
    void*                 ppDrawCtx,
    uintptr_t&            outRenderCtxAddr,
    uintptr_t&            outRenderCtxVft,
    ID3D11DeviceContext*& outD3dCtx,
    float                 (&outRcpFrameVec)[4]) noexcept {
    outRenderCtxAddr = 0;
    outRenderCtxVft  = 0;
    outD3dCtx        = nullptr;
    __try {
        const auto ppAddr = reinterpret_cast<uintptr_t>(ppDrawCtx);
        std::memcpy(outRcpFrameVec, reinterpret_cast<const void*>(ppAddr + kOffPpDrawCtxRcpFrame), sizeof(outRcpFrameVec));
        outRenderCtxAddr = *reinterpret_cast<const uintptr_t*>(ppAddr + kOffPpDrawCtxRenderContext);
        if (!ru::seh::IsPlausibleUserPtr(outRenderCtxAddr)) {
            return false;
        }
        outRenderCtxVft = *reinterpret_cast<const uintptr_t*>(outRenderCtxAddr);
        if (!mem::IsRangeWithin(outRenderCtxVft, 0x1D0ULL, kRdataStart, kRdataEnd)) {
            return false;
        }
        outD3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(outRenderCtxAddr + kOffDx11CtxD3D11Context);
        return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outD3dCtx));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool EnsureD3DResourcesLocked(ID3D11Device* device, bool& outDeviceChanged) noexcept {
    outDeviceChanged = false;
    if (!device) {
        return false;
    }
    if (g_cachedDevice == device &&
        g_edgePredPS && g_edgeNoPredPS &&
        g_mvStdZPS && g_mvRevZPS && g_mvStdZReactPS && g_mvRevZReactPS &&
        g_movingStdZPS && g_movingRevZPS && g_staticPS && g_cutPS &&
        g_cb1) {
        return true;
    }
    if (g_shaderCompileFailed && g_cachedDevice == device) {
        return false;
    }

    outDeviceChanged = (g_cachedDevice != device);
    ReleaseD3DResourcesLocked();
    g_cachedDevice = device;
    g_shaderCompileFailed = false;

    static const D3D_SHADER_MACRO kReact0[] = {{"USE_REACTIVE", "0"}, {nullptr, nullptr}};
    static const D3D_SHADER_MACRO kReact1[] = {{"USE_REACTIVE", "1"}, {nullptr, nullptr}};

    const struct {
        const char*             src;
        size_t                  len;
        const char*             name;
        const char*             entry;
        const D3D_SHADER_MACRO* defs;
        ID3D11PixelShader**     dst;
    } kShaders[] = {
        {kSmaaEdgeDetectionHlsl,  sizeof(kSmaaEdgeDetectionHlsl) - 1,  "SmaaEdgeDetection.hlsl",   "main_pred",        nullptr, &g_edgePredPS},
        {kSmaaEdgeDetectionHlsl,  sizeof(kSmaaEdgeDetectionHlsl) - 1,  "SmaaEdgeDetection.hlsl",   "main_nopred",      nullptr, &g_edgeNoPredPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_mv_stdz",     kReact0, &g_mvStdZPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_mv_revz",     kReact0, &g_mvRevZPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_mv_stdz",     kReact1, &g_mvStdZReactPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_mv_revz",     kReact1, &g_mvRevZReactPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_moving_stdz", nullptr, &g_movingStdZPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_moving_revz", nullptr, &g_movingRevZPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_static",      nullptr, &g_staticPS},
        {kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1, "SmaaT2xReprojection.hlsl", "main_cut",         nullptr, &g_cutPS},
    };
    for (const auto& s : kShaders) {
        if (!CompileAndCreatePixelShader(device, "SmaaT2xFix", s.src, s.len, s.name, s.entry, *s.dst, s.defs)) {
            ReleaseD3DResourcesLocked();
            g_cachedDevice = device;
            g_shaderCompileFailed = true;
            return false;
        }
    }

    if (!CreateDynamicConstantBuffer(device, sizeof(SmaaT2xConstantBuffer), g_cb1)) {
        log::Error("SmaaT2xFix: CreateBuffer(cb1) failed.");
        ReleaseD3DResourcesLocked();
        g_cachedDevice = device;
        g_shaderCompileFailed = true;
        return false;
    }

    log::Info("SmaaT2xFix: compiled optimized GatherAlpha lazy-pred SMAA edge + branchless T2x resolve shaders.");
    return true;
}

void ResetContinuityOnDeviceChange() noexcept {
    AcquireSRWLockExclusive(&g_frameLock);
    for (auto& slot : g_viewContinuity) {
        slot = ViewContinuityState{};
    }
    ReleaseSRWLockExclusive(&g_frameLock);
    SetPausedTemporalFrozen(false);
}

bool ExecuteCustomEdgeDetectionSeh(
    void* ppDrawCtx,
    void* srcTex,
    void* depthTex,
    uint8_t useStencil) noexcept {
    if (!ppDrawCtx || !srcTex) {
        return false;
    }

    uintptr_t renderCtxAddr = 0;
    uintptr_t renderCtxVft  = 0;
    ID3D11DeviceContext* d3dCtx = nullptr;
    float rcpFrameVec[4]{};
    if (!ReadPpDrawCtxSeh(ppDrawCtx, renderCtxAddr, renderCtxVft, d3dCtx, rcpFrameVec)) {
        return false;
    }

    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        return false;
    }

    ID3D11PixelShader* psLocal = nullptr;
    bool deviceChanged         = false;
    AcquireSRWLockExclusive(&g_d3dLock);
    const bool ready = EnsureD3DResourcesLocked(d3dDev, deviceChanged);
    if (ready) {
        psLocal = (depthTex != nullptr) ? g_edgePredPS : g_edgeNoPredPS;
        if (psLocal) {
            psLocal->AddRef();
        }
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    d3dDev->Release();

    if (deviceChanged) {
        ResetContinuityOnDeviceChange();
    }

    if (!ready || !psLocal) {
        if (psLocal) {
            psLocal->Release();
        }
        return false;
    }

    bool ok = false;
    bool swappedPs = false;
    FrostbiteSamplerDesc linearClamp{};

    __try {
        auto* renderCtx = reinterpret_cast<void*>(renderCtxAddr);
        const auto fnSetProg  = *reinterpret_cast<const FnCtxSetShaderProgram*>(renderCtxVft + 0x0F8ULL);
        const auto fnSetBlend = *reinterpret_cast<const FnCtxSetBlendState*>(renderCtxVft + 0x128ULL);
        const auto fnSetDs    = *reinterpret_cast<const FnCtxSetDepthStencil*>(renderCtxVft + 0x130ULL);
        const auto fnSetVsVec = *reinterpret_cast<const FnCtxSetVecParam*>(renderCtxVft + 0x180ULL);
        const auto fnSetTex   = *reinterpret_cast<const FnCtxSetTexture*>(renderCtxVft + 0x1A0ULL);

        const uint32_t paramMainTex  = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture);
        const uint32_t paramMainTex2 = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture2);
        const uint32_t paramRcpFrame = *reinterpret_cast<const uint32_t*>(kGlobalParamRcpFrame);

        uint32_t permFlags[4] = {(depthTex != nullptr) ? 1u : 0u, 0u, 0u, 0u};
        fnSetProg(renderCtx, 0x67u, permFlags);
        fnSetBlend(renderCtx, 0u);
        if (useStencil != 0) {
            fnSetDs(renderCtx, kDepthStencilEdgeWriteDesc);
        }

        fnSetVsVec(renderCtx, paramRcpFrame, rcpFrameVec);
        fnSetTex(renderCtx, paramMainTex, srcTex, &linearClamp);
        if (depthTex != nullptr) {
            fnSetTex(renderCtx, paramMainTex2, depthTex, &linearClamp);
        }

        d3dCtx->PSSetShader(psLocal, nullptr, 0);
        swappedPs = true;

        reinterpret_cast<FnPostProcessDrawQuad>(kAddrPostProcessDrawQuad)(ppDrawCtx);

        d3dCtx->PSSetShader(nullptr, nullptr, 0);
        *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        swappedPs = false;

        ok = true;
        if (!g_loggedFirstEdgeDraw.exchange(true, std::memory_order_relaxed)) {
            log::Info("SmaaT2xFix: optimized GatherAlpha lazy-pred SMAA edge detection active (pred=%d).",
                      depthTex != nullptr ? 1 : 0);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }

    if (swappedPs) {
        __try {
            d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    psLocal->Release();
    return ok;
}

void __fastcall Hooked_DrawSmaaEdgeDetection(
    void* ppDrawCtx,
    void* srcTex,
    void* depthTex,
    uint8_t useStencil) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (ExecuteCustomEdgeDetectionSeh(ppDrawCtx, srcTex, depthTex, useStencil)) {
        return;
    }

    if (*g_drawSmaaEdgeHook) {
        g_drawSmaaEdgeHook->call<void>(ppDrawCtx, srcTex, depthTex, useStencil);
    }
}

bool ExecuteCustomTemporalReprojectionSeh(
    void* ppDrawCtx,
    void* currTex,
    void* prevTex,
    const PendingT2xFrame& frame,
    bool& outEffectiveCameraCut) noexcept {
    outEffectiveCameraCut = true;
    if (!ppDrawCtx || !currTex || !prevTex || !frame.depthTexture) {
        return false;
    }

    uintptr_t renderCtxAddr = 0;
    uintptr_t renderCtxVft  = 0;
    ID3D11DeviceContext* d3dCtx = nullptr;
    float rcpFrameVec[4]{};
    if (!ReadPpDrawCtxSeh(ppDrawCtx, renderCtxAddr, renderCtxVft, d3dCtx, rcpFrameVec)) {
        return false;
    }

    const MotionVectorViewResources mvRes = GetMotionVectorViewResources(frame.viewIndex);
    const bool mvAvailable =
        mvRes.valid &&
        mvRes.mvSrv != nullptr &&
        mvRes.width == frame.width &&
        mvRes.height == frame.height;

    ID3D11ShaderResourceView* mvSrvLocal       = nullptr;
    ID3D11ShaderResourceView* reactiveSrvLocal = nullptr;
    if (mvAvailable) {
        __try {
            mvSrvLocal = mvRes.mvSrv;
            if (mvSrvLocal) {
                mvSrvLocal->AddRef();
            }
            if (mvRes.reactiveSrv) {
                reactiveSrvLocal = mvRes.reactiveSrv;
                reactiveSrvLocal->AddRef();
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            SafeRelease(mvSrvLocal);
            SafeRelease(reactiveSrvLocal);
        }
    }
    const bool useMvPath = (mvSrvLocal != nullptr);

    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        SafeRelease(mvSrvLocal);
        SafeRelease(reactiveSrvLocal);
        return false;
    }

    ID3D11PixelShader* psLocal = nullptr;
    ID3D11Buffer* cbLocal      = nullptr;
    bool deviceChanged         = false;
    bool effectiveCut          = true;
    bool useStaticFastPath     = false;

    AcquireSRWLockExclusive(&g_d3dLock);
    const bool ready = EnsureD3DResourcesLocked(d3dDev, deviceChanged);
    if (ready) {
        effectiveCut = (frame.isCameraCut || deviceChanged ||
                        (useMvPath ? mvRes.historyReset : !frame.hasReprojMatrix));
        if (useMvPath) {
            if (effectiveCut) {
                psLocal = g_cutPS;
            } else if (reactiveSrvLocal != nullptr) {
                psLocal = frame.reversedZ ? g_mvRevZReactPS : g_mvStdZReactPS;
            } else {
                psLocal = frame.reversedZ ? g_mvRevZPS : g_mvStdZPS;
            }
        } else {
            useStaticFastPath = (!effectiveCut && frame.isStaticCamera);
            if (effectiveCut) {
                psLocal = g_cutPS;
            } else if (useStaticFastPath) {
                psLocal = g_staticPS;
            } else {
                psLocal = frame.reversedZ ? g_movingRevZPS : g_movingStdZPS;
            }
        }
        cbLocal = g_cb1;
        if (psLocal) {
            psLocal->AddRef();
        }
        if (cbLocal) {
            cbLocal->AddRef();
        }
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    d3dDev->Release();

    if (deviceChanged) {
        ResetContinuityOnDeviceChange();
    }

    if (!ready || !psLocal || !cbLocal) {
        SafeRelease(mvSrvLocal);
        SafeRelease(reactiveSrvLocal);
        if (psLocal) psLocal->Release();
        if (cbLocal) cbLocal->Release();
        return false;
    }

    outEffectiveCameraCut = effectiveCut;

    bool ok = false;
    bool boundDepthTex = false;
    bool swappedPs = false;
    bool swappedCb1 = false;
    bool swappedMvSrvs = false;
    SavedConstantBuffers<1> prevPsCb1{};
    ID3D11ShaderResourceView* savedSrvT2 = nullptr;
    ID3D11ShaderResourceView* savedSrvT4 = nullptr;
    FnCtxSetTexture fnSetTexCleanup = nullptr;
    uint32_t paramMainTex4Cleanup = 0;
    FrostbiteSamplerDesc linearClamp{};

    __try {
        auto* renderCtx = reinterpret_cast<void*>(renderCtxAddr);
        const auto fnSetProg    = *reinterpret_cast<const FnCtxSetShaderProgram*>(renderCtxVft + 0x0F8ULL);
        const auto fnSetBlend   = *reinterpret_cast<const FnCtxSetBlendState*>(renderCtxVft + 0x128ULL);
        const auto fnSetDs      = *reinterpret_cast<const FnCtxSetDepthStencil*>(renderCtxVft + 0x130ULL);
        const auto fnSetVsVec   = *reinterpret_cast<const FnCtxSetVecParam*>(renderCtxVft + 0x180ULL);
        const auto fnSetTex     = *reinterpret_cast<const FnCtxSetTexture*>(renderCtxVft + 0x1A0ULL);

        const uint32_t paramMainTex  = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture);
        const uint32_t paramMainTex2 = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture2);
        const uint32_t paramMainTex4 = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture4);
        const uint32_t paramRcpFrame = *reinterpret_cast<const uint32_t*>(kGlobalParamRcpFrame);

        fnSetTexCleanup = fnSetTex;
        paramMainTex4Cleanup = paramMainTex4;

        const bool needDepth = (!effectiveCut && (useMvPath || !useStaticFastPath));

        // 1. Bind Frostbite's ShaderProgram 0x6A (SMAATemporalReprojection) so Frostbite sets up VS,
        //    input layout, RS/BS/DS, and reflection for t0, t1, t3, s0, cb0.
        uint32_t permFlags[4] = {needDepth ? 1u : 0u, 0u, 0u, 0u};
        fnSetProg(renderCtx, 0x6Au, permFlags);
        fnSetBlend(renderCtx, 0u);
        fnSetDs(renderCtx, kDepthStencilDisabledDesc);

        fnSetTex(renderCtx, paramMainTex, currTex, &linearClamp); // t0 + s0
        if (!effectiveCut) {
            fnSetTex(renderCtx, paramMainTex2, prevTex, &linearClamp); // t1
        }
        if (needDepth) {
            fnSetTex(renderCtx, paramMainTex4, frame.depthTexture, &linearClamp); // t3 (1x depth texture)
            boundDepthTex = true;
        }
        fnSetVsVec(renderCtx, paramRcpFrame, rcpFrameVec);

        // 2. Upload per-frame constants into cb1 (skipped on camera-cut 1-tap passthrough).
        bool cbReady = true;
        if (!effectiveCut) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(d3dCtx->Map(cbLocal, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
                SmaaT2xConstantBuffer cb{};
                std::memcpy(cb.reprojX, frame.reprojX, sizeof(cb.reprojX));
                std::memcpy(cb.reprojY, frame.reprojY, sizeof(cb.reprojY));
                std::memcpy(cb.reprojZ, frame.reprojZ, sizeof(cb.reprojZ));
                std::memcpy(cb.reprojW, frame.reprojW, sizeof(cb.reprojW));
                cb.rcpFrame[0]     = 1.0f / static_cast<float>(frame.width);
                cb.rcpFrame[1]     = 1.0f / static_cast<float>(frame.height);
                cb.frameSize[0]    = static_cast<float>(frame.width);
                cb.frameSize[1]    = static_cast<float>(frame.height);
                cb.maxBlendWeight  = 0.50f;
                cb.useReactiveMask = (useMvPath && reactiveSrvLocal != nullptr) ? 1u : 0u;
                std::memcpy(mapped.pData, &cb, sizeof(cb));
                d3dCtx->Unmap(cbLocal, 0);

                prevPsCb1.SavePS(d3dCtx, 1u);
                d3dCtx->PSSetConstantBuffers(1, 1, &cbLocal);
                swappedCb1 = true;
            } else {
                cbReady = false;
            }
        }

        if (cbReady) {
            if (!effectiveCut && useMvPath) {
                d3dCtx->PSGetShaderResources(2, 1, &savedSrvT2);
                d3dCtx->PSGetShaderResources(4, 1, &savedSrvT4);
                swappedMvSrvs = true;
                d3dCtx->PSSetShaderResources(2, 1, &mvSrvLocal);
                d3dCtx->PSSetShaderResources(4, 1, &reactiveSrvLocal);
            }

            // 3. Swap PS to our specialized ps_5_0 (Frostbite's flushState at 0x1405EE0D0
            //    only touches cb0 and never overwrites PSSetShader, cb1, t2, or t4).
            d3dCtx->PSSetShader(psLocal, nullptr, 0);
            swappedPs = true;

            // 4. Submit fullscreen quad via Frostbite's native PostProcessSystem::drawQuad.
            reinterpret_cast<FnPostProcessDrawQuad>(kAddrPostProcessDrawQuad)(ppDrawCtx);

            // 5. Cleanly unbind depth SRV (t3) FIRST while [renderCtx + kOffDx11CtxCachedPS]
            //    still points to ShaderProgram 0x6A's Dx11PixelShader (setTexture dereferences
            //    [rcx + 0x1D00] without a null check), then restore t2/t4, cb1, clear D3D11 PS,
            //    and invalidate Frostbite's cached PS pointer so the next pass re-binds cleanly.
            if (boundDepthTex) {
                fnSetTex(renderCtx, paramMainTex4, nullptr, &linearClamp);
                ID3D11ShaderResourceView* nullSrv = nullptr;
                d3dCtx->PSSetShaderResources(3, 1, &nullSrv);
                boundDepthTex = false;
            }

            if (swappedMvSrvs) {
                d3dCtx->PSSetShaderResources(2, 1, &savedSrvT2);
                d3dCtx->PSSetShaderResources(4, 1, &savedSrvT4);
                SafeRelease(savedSrvT2);
                SafeRelease(savedSrvT4);
                swappedMvSrvs = false;
            }

            if (swappedCb1) {
                prevPsCb1.RestorePS(d3dCtx, 1u);
                swappedCb1 = false;
            }
            d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
            swappedPs = false;

            ok = true;
            if (!g_loggedFirstCustomDraw.exchange(true, std::memory_order_relaxed)) {
                log::Info("SmaaT2xFix: active on %ux%u (mv=%d, reactive=%d, reversedZ=%d, static=%d, cut=%d).",
                          frame.width, frame.height,
                          useMvPath ? 1 : 0,
                          (useMvPath && reactiveSrvLocal != nullptr) ? 1 : 0,
                          frame.reversedZ ? 1 : 0,
                          useStaticFastPath ? 1 : 0,
                          effectiveCut ? 1 : 0);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }

    // Ensure t2/t4, depth SRV (t3), cb1, D3D11 PS, and Frostbite's cached PS slot are restored
    // even if Map() failed or drawQuad() faulted inside the SEH block. Always unbind t3 BEFORE
    // zeroing kOffDx11CtxCachedPS so Dx11RenderContext::setTexture never dereferences a null PS.
    if (swappedMvSrvs) {
        __try {
            d3dCtx->PSSetShaderResources(2, 1, &savedSrvT2);
            d3dCtx->PSSetShaderResources(4, 1, &savedSrvT4);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    SafeRelease(savedSrvT2);
    SafeRelease(savedSrvT4);

    if (boundDepthTex) {
        __try {
            if (fnSetTexCleanup &&
                *reinterpret_cast<void* const*>(renderCtxAddr + kOffDx11CtxCachedPS) != nullptr) {
                fnSetTexCleanup(reinterpret_cast<void*>(renderCtxAddr),
                                paramMainTex4Cleanup,
                                nullptr,
                                &linearClamp);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        __try {
            ID3D11ShaderResourceView* nullSrv = nullptr;
            d3dCtx->PSSetShaderResources(3, 1, &nullSrv);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedCb1) {
        __try {
            prevPsCb1.RestorePS(d3dCtx, 1u);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPs) {
        __try {
            d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    prevPsCb1.Release();

    SafeRelease(mvSrvLocal);
    SafeRelease(reactiveSrvLocal);
    psLocal->Release();
    cbLocal->Release();
    return ok;
}

void __fastcall Hooked_DrawSmaaTemporalReprojection(
    void* ppDrawCtx,
    void* currTex,
    void* prevTex,
    void* velTex) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    PendingT2xFrame frame{};
    AcquireSRWLockExclusive(&g_frameLock);
    frame = g_pendingFrame;
    g_pendingFrame.valid = false; // consume one-shot per drawView
    ReleaseSRWLockExclusive(&g_frameLock);

    const uint32_t slot = (frame.viewIndex < kMaxViewContinuitySlots) ? frame.viewIndex : 0U;
    const bool pausedStaticBase =
        (slot == 0U) &&
        ru::state::IsSimulationPaused() &&
        !ru::state::IsPhotoModeCaptureBusy() &&
        frame.valid &&
        frame.isStaticCamera &&
        !frame.isCameraCut;
    const uint64_t curRev = ru::state::GetPausedSceneRevision();

    if (pausedStaticBase) {
        ID3D11DeviceContext* rtCtx = nullptr;
        ID3D11Device*        rtDev = nullptr;
        ID3D11Texture2D*     rtTex = nullptr;
        D3D11_TEXTURE2D_DESC rtDesc{};
        const bool gotRt = TryGetBoundOmRt0TexSeh(ppDrawCtx, rtCtx, rtDev, rtTex, rtDesc);

        bool reusedFrozen = false;
        AcquireSRWLockExclusive(&g_d3dLock);
        PausedFreezeState& pf = g_pausedFreeze;
        if (!gotRt ||
            pf.lastRev != curRev ||
            pf.dev != rtDev ||
            pf.width != rtDesc.Width ||
            pf.height != rtDesc.Height ||
            pf.format != rtDesc.Format) {
            pf.staticFrames  = 0u;
            pf.snapshotValid = false;
            pf.lastRev       = curRev;
            SetPausedTemporalFrozen(false);
        } else if (pf.staticFrames >= 4u && pf.snapshotValid && pf.frozenOutTex != nullptr &&
                   rtDesc.SampleDesc.Count == 1u) {
            SetPausedTemporalFrozen(true);
            CopyOmRt0WithUnbind(rtCtx, rtTex, pf.frozenOutTex);
            reusedFrozen = true;
        }
        ReleaseSRWLockExclusive(&g_d3dLock);

        SafeRelease(rtTex);
        SafeRelease(rtDev);

        if (reusedFrozen) {
            AcquireSRWLockExclusive(&g_frameLock);
            g_viewContinuity[slot].lastWidth        = frame.width;
            g_viewContinuity[slot].lastHeight       = frame.height;
            g_viewContinuity[slot].lastFrameCount   = frame.frameCount;
            g_viewContinuity[slot].lastWasCameraCut = false;
            g_viewContinuity[slot].hasPrevFrame     = true;
            ReleaseSRWLockExclusive(&g_frameLock);
            return;
        }
    } else if (slot == 0U) {
        AcquireSRWLockExclusive(&g_d3dLock);
        PausedFreezeState& pf = g_pausedFreeze;
        const bool wasActive = (pf.staticFrames > 0u || pf.snapshotValid);
        pf.staticFrames  = 0u;
        pf.snapshotValid = false;
        ReleaseSRWLockExclusive(&g_d3dLock);
        if (wasActive && GetActiveTemporalAaKind() == TemporalAaKind::SmaaT2x) {
            SetPausedTemporalFrozen(false);
        }
    }

    bool effectiveCameraCut = true;
    if (frame.valid && ExecuteCustomTemporalReprojectionSeh(
                           ppDrawCtx,
                           currTex,
                           prevTex,
                           frame,
                           effectiveCameraCut)) {
        AcquireSRWLockExclusive(&g_frameLock);
        g_viewContinuity[slot].lastWidth        = frame.width;
        g_viewContinuity[slot].lastHeight       = frame.height;
        g_viewContinuity[slot].lastFrameCount   = frame.frameCount;
        g_viewContinuity[slot].lastWasCameraCut = effectiveCameraCut;
        g_viewContinuity[slot].hasPrevFrame     = true;
        ReleaseSRWLockExclusive(&g_frameLock);

        if (pausedStaticBase && !effectiveCameraCut) {
            ID3D11DeviceContext* rtCtx = nullptr;
            ID3D11Device*        rtDev = nullptr;
            ID3D11Texture2D*     rtTex = nullptr;
            D3D11_TEXTURE2D_DESC rtDesc{};
            if (TryGetBoundOmRt0TexSeh(ppDrawCtx, rtCtx, rtDev, rtTex, rtDesc) &&
                rtDesc.SampleDesc.Count == 1u) {
                AcquireSRWLockExclusive(&g_d3dLock);
                PausedFreezeState& pf = g_pausedFreeze;
                if (pf.lastRev != curRev || pf.dev != rtDev ||
                    pf.width != rtDesc.Width || pf.height != rtDesc.Height ||
                    pf.format != rtDesc.Format) {
                    ReleasePausedFreezeLocked(pf);
                    rtDev->AddRef();
                    pf.dev     = rtDev;
                    pf.width   = rtDesc.Width;
                    pf.height  = rtDesc.Height;
                    pf.format  = rtDesc.Format;
                    pf.lastRev = curRev;
                }
                pf.staticFrames = (std::min)(pf.staticFrames + 1u, 1000u);
                if (pf.staticFrames == 4u) {
                    if (pf.frozenOutTex == nullptr) {
                        D3D11_TEXTURE2D_DESC sd = rtDesc;
                        sd.Usage          = D3D11_USAGE_DEFAULT;
                        sd.BindFlags      = 0u;
                        sd.CPUAccessFlags = 0u;
                        sd.MiscFlags      = 0u;
                        sd.MipLevels      = 1u;
                        sd.ArraySize      = 1u;
                        if (FAILED(rtDev->CreateTexture2D(&sd, nullptr, &pf.frozenOutTex))) {
                            SafeRelease(pf.frozenOutTex);
                        }
                    }
                    if (pf.frozenOutTex != nullptr) {
                        CopyOmRt0WithUnbind(rtCtx, pf.frozenOutTex, rtTex);
                        pf.snapshotValid = true;
                    }
                }
                ReleaseSRWLockExclusive(&g_d3dLock);
                SafeRelease(rtTex);
                SafeRelease(rtDev);
            }
        }
        return;
    }

    if (*g_drawSmaaHook) {
        g_drawSmaaHook->call<void>(ppDrawCtx, currTex, prevTex, velTex);
    }
}

} // namespace

void InstallSmaaT2xFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verify WorldRenderer::drawView SMAA T2x branch bytes at 0x1406E245D..0x1406E2475 (24 bytes):
    static constexpr uint8_t kSigWorldRendererSmaaT2x[24] = {
        0x83, 0xBA, 0x44, 0x02, 0x00, 0x00, 0x05, // cmp dword ptr [rdx+0x244], 5
        0x0F, 0x85, 0xC6, 0x00, 0x00, 0x00,       // jne 0x1406e2530
        0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax, 1
        0x89, 0x85, 0x30, 0x10, 0x00, 0x00,       // mov [rbp+0x1030], eax
    };
    if (!ru::hooks::VerifyPrologueBytes(
            kAddrWorldRendererSmaaT2xCheck,
            kSigWorldRendererSmaaT2x,
            sizeof(kSigWorldRendererSmaaT2x),
            "SmaaT2xFix::WorldRendererDrawView")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verify PostProcessSystem::drawSmaaEdgeDetection .pdata bounds + 24-byte prologue (0x1405CB380):
    static constexpr uint8_t kSigDrawSmaaEdge[24] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, // mov [rsp+0x08], rbx
        0x48, 0x89, 0x74, 0x24, 0x10, // mov [rsp+0x10], rsi
        0x48, 0x89, 0x7C, 0x24, 0x18, // mov [rsp+0x18], rdi
        0x55,                         // push rbp
        0x41, 0x56,                   // push r14
        0x41, 0x57,                   // push r15
        0x48, 0x8B, 0xEC,             // mov rbp, rsp
        0x48,                         // sub rsp, 0x80 (prefix)
    };
    const bool edgeHookValid = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrDrawSmaaEdgeDetection,
        kAddrDrawSmaaEdgeDetection + 0x140ULL,
        kSigDrawSmaaEdge,
        sizeof(kSigDrawSmaaEdge),
        "PostProcessSystem::drawSmaaEdgeDetection",
        false);

    // Verify PostProcessSystem::drawSmaaTemporalReprojection .pdata bounds + 24-byte prologue (0x1405CB610):
    static constexpr uint8_t kSigDrawSmaaTemporal[24] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, // mov [rsp+0x08], rbx
        0x48, 0x89, 0x74, 0x24, 0x10, // mov [rsp+0x10], rsi
        0x48, 0x89, 0x7C, 0x24, 0x18, // mov [rsp+0x18], rdi
        0x55,                         // push rbp
        0x41, 0x56,                   // push r14
        0x41, 0x57,                   // push r15
        0x48, 0x8B, 0xEC,             // mov rbp, rsp
        0x48,                         // sub rsp, 0x80 (prefix)
    };
    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawSmaaTemporalReprojection,
            kAddrDrawSmaaTemporalReprojection + 0x170ULL,
            kSigDrawSmaaTemporal,
            sizeof(kSigDrawSmaaTemporal),
            "PostProcessSystem::drawSmaaTemporalReprojection",
            false)) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verify RenderView::updateMatrices (0x1405B22C0) prologue before allowing dirty-bit flush calls:
    static constexpr uint8_t kSigRenderViewUpdateMatrices[16] = {
        0x48, 0x8B, 0xC4,                         // mov rax, rsp
        0x53,                                     // push rbx
        0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, // sub rsp, 0x130
        0x0F, 0x29, 0x70, 0xE8,                   // movaps [rax-0x18], xmm6
        0x0F,                                     // movaps [rax-0x28], xmm7 (prefix)
    };
    g_canCallUpdateMatrices = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrRenderViewUpdateMatrices,
        kAddrRenderViewUpdateMatrices + 0x200ULL,
        kSigRenderViewUpdateMatrices,
        sizeof(kSigRenderViewUpdateMatrices),
        "RenderView::updateMatrices",
        false);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 100);
    if (!tx.AddMid(
            g_captureSmaaT2xMidHook,
            kAddrWorldRendererSmaaT2xHook,
            &OnCaptureSmaaT2xViewMid,
            "SmaaT2xFix::CaptureView") ||
        !tx.AddInline(
            g_drawSmaaHook,
            kAddrDrawSmaaTemporalReprojection,
            reinterpret_cast<void*>(&Hooked_DrawSmaaTemporalReprojection),
            "SmaaT2xFix::DrawTemporalReprojection")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    if (edgeHookValid) {
        if (!tx.AddInline(
                g_drawSmaaEdgeHook,
                kAddrDrawSmaaEdgeDetection,
                reinterpret_cast<void*>(&Hooked_DrawSmaaEdgeDetection),
                "SmaaT2xFix::DrawEdgeDetection")) {
            log::Warn("SmaaT2xFix: drawSmaaEdgeDetection hook failed; continuing with Pass 4 optimization only.");
        }
    } else {
        log::Warn("SmaaT2xFix: drawSmaaEdgeDetection .pdata/prologue mismatch at 0x%llX; skipping Pass 1 hook.",
                  static_cast<unsigned long long>(kAddrDrawSmaaEdgeDetection));
    }
    tx.Commit();

    const bool smaaHighPrio = (Config::Get().antiAliasing == AntiAliasingMode::SmaaT2x);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaEdgeDetectionHlsl, sizeof(kSmaaEdgeDetectionHlsl) - 1,
                              "SmaaEdgeDetection.hlsl", "main_pred", "ps_5_0", nullptr, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaEdgeDetectionHlsl, sizeof(kSmaaEdgeDetectionHlsl) - 1,
                              "SmaaEdgeDetection.hlsl", "main_nopred", "ps_5_0", nullptr, kD3dCompileOptLevel3, smaaHighPrio);
    static const D3D_SHADER_MACRO kReact0[] = {{"USE_REACTIVE", "0"}, {nullptr, nullptr}};
    static const D3D_SHADER_MACRO kReact1[] = {{"USE_REACTIVE", "1"}, {nullptr, nullptr}};
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_mv_stdz", "ps_5_0", kReact0, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_mv_revz", "ps_5_0", kReact0, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_mv_stdz", "ps_5_0", kReact1, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_mv_revz", "ps_5_0", kReact1, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_moving_stdz", "ps_5_0", nullptr, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_moving_revz", "ps_5_0", nullptr, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_static", "ps_5_0", nullptr, kD3dCompileOptLevel3, smaaHighPrio);
    PrecompileHlslShaderAsync("SmaaT2xFix", kSmaaT2xReprojectionHlsl, sizeof(kSmaaT2xReprojectionHlsl) - 1,
                              "SmaaT2xReprojection.hlsl", "main_cut", "ps_5_0", nullptr, kD3dCompileOptLevel3, smaaHighPrio);

    log::Info("SmaaT2xFix: armed view-capture @ 0x%llX, edge @ 0x%llX (active=%d), and temporal reprojection @ 0x%llX.",
              static_cast<unsigned long long>(kAddrWorldRendererSmaaT2xHook),
              static_cast<unsigned long long>(kAddrDrawSmaaEdgeDetection),
              (*g_drawSmaaEdgeHook) ? 1 : 0,
              static_cast<unsigned long long>(kAddrDrawSmaaTemporalReprojection));
}

SmaaT2xViewStatus GetSmaaT2xLastViewStatus(uint32_t viewIndex) noexcept {
    SmaaT2xViewStatus out{};
    if (viewIndex >= kMaxViewContinuitySlots) {
        return out;
    }

    AcquireSRWLockShared(&g_frameLock);
    const ViewContinuityState& slot = g_viewContinuity[viewIndex];
    out.width              = slot.lastWidth;
    out.height             = slot.lastHeight;
    out.frameCount         = slot.lastFrameCount;
    out.wasCameraCut       = slot.hasPrevFrame ? slot.lastWasCameraCut : true;
    out.active             = slot.hasPrevFrame;
    ReleaseSRWLockShared(&g_frameLock);
    return out;
}

} // namespace ru::display
