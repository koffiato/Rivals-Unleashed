// SPDX-License-Identifier: MIT
#include "display/UnleashedShadows.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

// LightRenderer::drawShadowAccumSlice (function entry 0x1406E2BA0; chained .pdata chunk
// containing the tail draw submission is 0x1406E3B8D..0x1406E3D84).
// Straight-line tail draw submission (zero incoming branch targets in 0x1406E3D12..0x1406E3D83):
//   0x1406E3D59: 48 8B 07              mov rax, qword ptr [rdi]
//   0x1406E3D5C: FF 90 E0 00 00 00     call qword ptr [rax + 0xe0] ; Dx11RenderContext::drawImmediate
//   0x1406E3D62: 48 8B 07              mov rax, qword ptr [rdi]
//   0x1406E3D65: 48 8B CF              mov rcx, rdi
//   0x1406E3D68: FF 50 48              call qword ptr [rax + 0x48] ; Dx11RenderContext::clearShaderResources
//   0x1406E3D6B: 44 0F 28 94 24 40 15 00 00  movaps xmm10, [rsp+0x1540] (epilogue)
constexpr uintptr_t kAddrDrawShadowAccumChunkBegin = 0x1406E3B8DULL;
constexpr uintptr_t kAddrDrawShadowAccumChunkEnd   = 0x1406E3D84ULL;
constexpr uintptr_t kAddrDrawShadowAccumMid        = 0x1406E3D59ULL;
constexpr uintptr_t kAddrDrawShadowAccumResume     = 0x1406E3D6BULL;

constexpr uint8_t kSigDrawShadowAccumMid[18] = {
    0x48, 0x8B, 0x07,                   // mov rax, qword ptr [rdi]
    0xFF, 0x90, 0xE0, 0x00, 0x00, 0x00, // call qword ptr [rax + 0xe0]
    0x48, 0x8B, 0x07,                   // mov rax, qword ptr [rdi]
    0x48, 0x8B, 0xCF,                   // mov rcx, rdi
    0xFF, 0x50, 0x48,                   // call qword ptr [rax + 0x48]
};

// Verified Frostbite LightRenderer / WorldRenderSettings / Dx11RenderContext offsets:
constexpr uintptr_t kOffLightRendererSettings     = 0x0218ULL; // WorldRenderSettings*
constexpr uintptr_t kOffWrsShadowmapQuality       = 0x0054ULL; // uint32_t (1 = Pcf4x4, 352-byte cb0)
constexpr uintptr_t kOffWrsMultisampleCount       = 0x00A0ULL; // uint32_t (1 on Win32)
constexpr uintptr_t kOffWrsTransShadowmapsEnable  = 0x00F1ULL; // uint8_t

constexpr uintptr_t kOffStackUseTransitionBlend   = 0x0030ULL; // [rsp + 0x30] uint8_t
constexpr uintptr_t kOffFrameTransTex             = 0x0050ULL; // [rbp + 0x50] Dx11Texture*
constexpr uintptr_t kOffFrameSliceIndex           = 0x1518ULL; // [rbp + 0x1518] uint32_t param_8
constexpr uintptr_t kOffFrameSliceCount           = 0x1520ULL; // [rbp + 0x1520] uint32_t param_9

constexpr uintptr_t kOffDx11CtxD3dContext         = 0x0018ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCachedPS           = 0x1D00ULL; // cached Dx11PixelShader*
constexpr uintptr_t kOffDx11CtxVtblClearSrvs      = 0x0048ULL; // Dx11RenderContext::clearShaderResources
constexpr uintptr_t kOffDx11CtxVtblDrawImmediate  = 0x00E0ULL; // Dx11RenderContext::drawImmediate

constexpr uint32_t kFlagSampleTrans = 1U << 0;

// Real astronomical solar angular diameter = 0.533 deg -> tan(0.2665 deg) = 0.0046513
// (matches nighttime lunar disc ~0.52 deg as well).
constexpr float kTanHalfSunAngle = 0.0046513f;
constexpr float kMaxBlockerDistM = 30.0f;
constexpr float kMaxFilterPx     = 24.0f;
constexpr float kMinFilterPx     = 0.85f;

using FnDrawImmediate        = void(__fastcall*)(void* renderCtx, void* drawParams);
using FnClearShaderResources = void(__fastcall*)(void* renderCtx);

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

// ============================================================================
// Constant Buffer (Slot b4 — outside Frostbite flushState's b0..b3 range)
// ============================================================================

struct alignas(16) PcssParamsCB {
    uint32_t sliceIndex      = 0U;
    uint32_t sliceCount      = 4U;
    uint32_t flags           = 0U;
    float    tanHalfSunAngle = kTanHalfSunAngle;

    float maxBlockerDistM = kMaxBlockerDistM;
    float maxFilterPx     = kMaxFilterPx;
    float minFilterPx     = kMinFilterPx;
    float pad0            = 0.0f;
};
static_assert(sizeof(PcssParamsCB) == 32, "PcssParamsCB size mismatch");

// ============================================================================
// Embedded DX11 SM 5.0 HLSL Pixel Shaders (Real Sun-Disc Variable-Penumbra PCSS)
//   - Matches Frostbite's 352-byte ShadowAccum cb0 ($Globals) layout exactly.
//   - Two specialized entry points match Frostbite's exact SRV slot binding:
//       PS_PcssTrans:   t0=shadow, t1=trans, t2=depth (TransparencyShadowmapsEnable != 0)
//       PS_PcssNoTrans: t0=shadow, t1=depth           (TransparencyShadowmapsEnable == 0)
//   - Reconstructs clean macro geometric plane purely from 1-sided min-delta scene depth
//     neighbors via differential invViewProj columns (immune to GB0 raindrop/bump speckles
//     and 2x2 quad silhouette blowups).
// ============================================================================

constexpr char kPcssSharedHlsl[] = R"HLSL(
cbuffer FrostbiteGlobals : register(b0) {
    float3 g_cameraPos;                        // +0
    float  _pad0;
    float2 g_invScreenSize;                    // +16
    float2 _pad1;
    row_major float4x4 g_invViewProjMatrix;    // +32
    row_major float4x4 g_viewToShadowMatrix;   // +96
    float4 g_shadowmapHalfSizeAndInvHalfSize;  // +160
    float4 g_shadowmapPoissonScale;            // +176
    float4 g_shadowmapNoiseTilingFactor;       // +192
    float3 g_shadowBoxSize;                    // +208
    float  _pad2;
    float3 g_shadowBoxHalfSize;                // +224
    float  _pad3;
    float3 g_shadowFadeOffset;                 // +240
    float  g_shadowFadeSlope;                  // +252
    float3 g_lightDir;                         // +256
    float  _pad4;
    row_major float4x4 g_shadowmapTransform;   // +272
    uint4  g_shadowmapDimensions;              // +336
};

cbuffer PcssParams : register(b4) {
    uint  g_sliceIndex;
    uint  g_sliceCount;
    uint  g_flags;             // bit0 = sample transparency shadowmap
    float g_tanHalfSunAngle;   // tan(0.533 deg / 2) = 0.0046513
    float g_maxBlockerDistM;
    float g_maxFilterPx;
    float g_minFilterPx;
    float g_pad0;
};

Texture2D<float> g_shadowmapTexture : register(t0);
#if RU_HAS_TRANS_SLOT
Texture2D<float4> g_transShadowmapTexture : register(t1);
Texture2D<float>  g_depthTexture          : register(t2);
SamplerState      g_transShadowmapSampler : register(s1);
#else
Texture2D<float>  g_depthTexture          : register(t1);
#endif

SamplerComparisonState g_shadowmapSampler   : register(s0);
SamplerState           g_shadowPointSampler : register(s2);

struct PSIn {
    float4 svPos : SV_Position;
};

float ComputeCascadeAlpha(float3 shadowPos) {
    float3 dist = abs(shadowPos * g_shadowBoxSize + g_shadowBoxHalfSize);
    float3 fade = saturate(dist * g_shadowFadeSlope + g_shadowFadeOffset);
    return min(fade.z, min(fade.x, fade.y));
}

float InterleavedGradientNoise(float2 px) {
    return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
}

float2 VogelDiskSample(int i, int count, float phi) {
    float r     = sqrt((i + 0.5) * rcp((float)count));
    float theta = i * 2.399963229728653 + phi;
    float s, c;
    sincos(theta, s, c);
    return float2(c, s) * r;
}

float2 BlockerDiskSample(int i, int count, float phi) {
    if (i == 0) {
        return float2(0.0, 0.0);
    }
    float t     = (i - 0.5) * rcp((float)(count - 1));
    float r     = pow(t, 0.72);
    float theta = i * 2.399963229728653 + phi;
    float s, c;
    sincos(theta, s, c);
    return float2(c, s) * r;
}

void ComputeGeometricPlaneFast(
    int2 px,
    float zC,
    float4 relW4C,
    float3 relWorldC,
    out float3 geoNormal,
    out float2 dz_duv,
    out float sinTheta)
{
    float zL = g_depthTexture.Load(int3(px + int2(-1,  0), 0)).r;
    float zR = g_depthTexture.Load(int3(px + int2( 1,  0), 0)).r;
    float zU = g_depthTexture.Load(int3(px + int2( 0, -1), 0)).r;
    float zD = g_depthTexture.Load(int3(px + int2( 0,  1), 0)).r;

    bool useR = abs(zR - zC) < abs(zC - zL);
    bool useD = abs(zD - zC) < abs(zC - zU);

    float4 col0 = float4(g_invViewProjMatrix._m00, g_invViewProjMatrix._m10, g_invViewProjMatrix._m20, g_invViewProjMatrix._m30);
    float4 col1 = float4(g_invViewProjMatrix._m01, g_invViewProjMatrix._m11, g_invViewProjMatrix._m21, g_invViewProjMatrix._m31);
    float4 col2 = float4(g_invViewProjMatrix._m02, g_invViewProjMatrix._m12, g_invViewProjMatrix._m22, g_invViewProjMatrix._m32);

    float  sX   = useR ? 1.0 : -1.0;
    float  dzX  = (useR ? zR : zL) - zC;
    float4 w4X  = relW4C + col0 * (sX * 2.0 * g_invScreenSize.x) + col2 * dzX;
    float3 dPdx = (w4X.xyz * rcp(w4X.w) - relWorldC) * sX;

    float  sY   = useD ? 1.0 : -1.0;
    float  dzY  = (useD ? zD : zU) - zC;
    float4 w4Y  = relW4C + col1 * (-sY * 2.0 * g_invScreenSize.y) + col2 * dzY;
    float3 dPdy = (w4Y.xyz * rcp(w4Y.w) - relWorldC) * sY;

    float3 crossN = cross(dPdy, dPdx);
    float  lenSq  = dot(crossN, crossN);

    // Derive shadow projection direction from g_shadowmapTransform[2] (NOT g_lightDir,
    // which diverges whenever SunShadowHeightScale != 1.0, especially at night).
    float3 row0 = g_shadowmapTransform[0].xyz;
    float3 row1 = g_shadowmapTransform[1].xyz;
    float3 row2 = g_shadowmapTransform[2].xyz;
    float3 shadowLightDir = normalize(-row2);

    geoNormal = shadowLightDir;
    dz_duv    = float2(0.0, 0.0);
    sinTheta  = 0.0;

    if (lenSq > 1e-12) {
        float3 N = crossN * rsqrt(lenSq);
        if (dot(N, relWorldC) > 0.0) {
            N = -N;
        }
        geoNormal = N;
        float NdotL = dot(N, shadowLightDir);
        sinTheta = sqrt(saturate(1.0 - NdotL * NdotL));

        float nx = dot(N, row0 * g_shadowBoxSize.x);
        float ny = dot(N, row1 * g_shadowBoxSize.y);
        float nz = dot(N, row2 * g_shadowBoxSize.z);
        if (abs(nz) > 0.15) {
            float invNz   = rcp(nz);
            float zScaleX = g_shadowBoxSize.x * rcp(max(g_shadowBoxSize.z, 1.0));
            float zScaleY = g_shadowBoxSize.y * rcp(max(g_shadowBoxSize.z, 1.0));
            dz_duv.x = -(nx * invNz) * zScaleX;
            dz_duv.y = -(ny * invNz) * zScaleY;
            float maxSlope = 2.0 * zScaleX;
            dz_duv = clamp(dz_duv, -maxSlope, maxSlope);
        }
    }
}

float4 PS_UnleashedPcss(PSIn inp) : SV_Target0 {
    int2   px       = int2(inp.svPos.xy);
    float  zNdc     = g_depthTexture.Load(int3(px, 0)).r;
    float2 screenUv = inp.svPos.xy * g_invScreenSize;
    float4 clipPos  = float4(screenUv * float2(2.0, -2.0) + float2(-1.0, 1.0), zNdc, 1.0);
    float4 relW4    = mul(g_invViewProjMatrix, clipPos);
    float3 relWorld = relW4.xyz * rcp(relW4.w);
    float3 spRaw    = mul(g_shadowmapTransform, float4(relWorld, 1.0)).xyz;

    float alpha = ComputeCascadeAlpha(spRaw);
    if (alpha <= 0.0 || any(spRaw <= 0.0) || any(spRaw >= 1.0)) {
        discard;
    }

    float shadowRes  = max((float)g_shadowmapDimensions.x, 1.0);
    float invRes     = rcp(shadowRes);
    float texelWorld = g_shadowBoxSize.x * invRes;
    float invBoxZ    = rcp(max(g_shadowBoxSize.z, 1.0));

    float3 geoN;
    float2 dz_duv;
    float  sinTheta;
    ComputeGeometricPlaneFast(px, zNdc, relW4, relWorld, geoN, dz_duv, sinTheta);

    float  normalOffWorld = (0.55 * texelWorld) * sinTheta;
    float3 sp             = mul(g_shadowmapTransform, float4(relWorld + geoN * normalOffWorld, 1.0)).xyz;
    float  slopeBiasZ     = (0.30 * texelWorld * sinTheta + 0.15 * texelWorld) * invBoxZ;

    float phi = InterleavedGradientNoise(inp.svPos.xy) * 6.28318530718;

    float maxWorldRadius = g_maxBlockerDistM * g_tanHalfSunAngle;
    float searchPx       = maxWorldRadius * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0)));

    float vis = 1.0;

    if (searchPx < 1.35) {
        // Distant cascade where real 0.533 deg penumbra is sub-texel: 9-tap rotated hardware PCF
        float2 radUv = max(g_minFilterPx, 1.05) * invRes;
        float  acc   = 0.0;
        [unroll] for (int i = 0; i < 9; ++i) {
            float2 off  = VogelDiskSample(i, 9, phi) * radUv;
            float  zRef = sp.z + min(dot(off, dz_duv), 0.0) - slopeBiasZ;
            acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, zRef);
        }
        vis = acc * (1.0 / 9.0);
    } else {
        // Stage 1: 16-tap center-weighted blocker search
        float  clampedSearchPx = min(searchPx, g_maxFilterPx);
        float2 searchUv        = clampedSearchPx * invRes;
        float  blockerEps      = (0.85 * texelWorld + 0.65 * texelWorld * sinTheta) * invBoxZ;

        float blockerSum = 0.0;
        int   blockerCnt = 0;

        [unroll] for (int b = 0; b < 16; ++b) {
            float2 off     = BlockerDiskSample(b, 16, phi) * searchUv;
            float  zSample = g_shadowmapTexture.SampleLevel(g_shadowPointSampler, sp.xy + off, 0.0);
            float  zPlane  = sp.z + min(dot(off, dz_duv), 0.0) - blockerEps;
            if (zSample < zPlane) {
                blockerSum += zSample;
                blockerCnt += 1;
            }
        }

        if (blockerCnt == 0) {
            vis = 1.0;
        } else {
            // Stage 2: Exact physical solar-disc penumbra width + 25-tap Vogel hardware PCF
            float avgBlockerZ = blockerSum * rcp((float)blockerCnt);
            float dWorld      = max(0.0, (sp.z - avgBlockerZ) * g_shadowBoxSize.z);
            float rWorld      = dWorld * g_tanHalfSunAngle;
            float filterPx    = clamp(rWorld * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0))), g_minFilterPx, g_maxFilterPx);

            if (blockerCnt == 16 && filterPx <= clampedSearchPx * 0.85) {
                vis = 0.0;
            } else {
                float2 filterUv  = filterPx * invRes;
                float  shadowAcc = 0.0;
                [unroll] for (int p = 0; p < 25; ++p) {
                    float2 off  = VogelDiskSample(p, 25, phi + 1.13) * filterUv;
                    float  zRef = sp.z + min(dot(off, dz_duv), 0.0) - slopeBiasZ;
                    shadowAcc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, zRef);
                }
                vis = shadowAcc * (1.0 / 25.0);
            }
        }
    }

#if RU_HAS_TRANS_SLOT
    if ((g_flags & 1u) != 0u) {
        float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, spRaw.xy, 0.0).a;
        vis *= (1.0 - transA);
    }
#endif

    return float4(vis, vis, vis, alpha);
}
)HLSL";

// Bit-exact replacement for Frostbite's retail Quality=1 (5x5 tent) ShadowAccum PS,
// eliminating the retail 25-iteration dynamic icb[25] runtime loop that sums constant 61.0
// on every pixel and discarding outside the cascade volume before the 9x gather4_c taps.
constexpr char kStockTentFastHlsl[] = R"HLSL(
cbuffer FrostbiteGlobals : register(b0) {
    float3 g_cameraPos;
    float  _pad0;
    float2 g_invScreenSize;
    float2 _pad1;
    row_major float4x4 g_invViewProjMatrix;
    row_major float4x4 g_viewToShadowMatrix;
    float4 g_shadowmapHalfSizeAndInvHalfSize;
    float4 g_shadowmapPoissonScale;
    float4 g_shadowmapNoiseTilingFactor;
    float3 g_shadowBoxSize;
    float  _pad2;
    float3 g_shadowBoxHalfSize;
    float  _pad3;
    float3 g_shadowFadeOffset;
    float  g_shadowFadeSlope;
    float3 g_lightDir;
    float  _pad4;
    row_major float4x4 g_shadowmapTransform;
    uint4  g_shadowmapDimensions;
};

Texture2D<float> g_shadowmapTexture : register(t0);
#if RU_HAS_TRANS_SLOT
Texture2D<float4> g_transShadowmapTexture : register(t1);
Texture2D<float>  g_depthTexture          : register(t2);
SamplerState      g_transShadowmapSampler : register(s1);
#else
Texture2D<float>  g_depthTexture          : register(t1);
#endif
SamplerComparisonState g_shadowmapSampler : register(s0);

float4 PS_StockTentFast(float4 svPos : SV_Position) : SV_Target0 {
    int2   px   = int2(svPos.xy);
    float  z    = g_depthTexture.Load(int3(px, 0)).r;
    float2 uv   = svPos.xy * g_invScreenSize;
    float4 clip = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0);
    float4 rw4  = mul(g_invViewProjMatrix, clip);
    float3 rw   = rw4.xyz * rcp(rw4.w);
    float3 sp   = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;

    float3 dist  = abs(sp * g_shadowBoxSize + g_shadowBoxHalfSize);
    float3 fade  = saturate(dist * g_shadowFadeSlope + g_shadowFadeOffset);
    float  alpha = min(fade.z, min(fade.x, fade.y));
    if (alpha <= 0.0) {
        discard;
    }

    float  res    = max((float)g_shadowmapDimensions.x, 1.0);
    float  invRes = rcp(res);
    float2 tc     = sp.xy * res + 0.5;
    float2 base   = floor(tc);
    float2 f      = tc - base;
    float2 uv0    = base * invRes;

    float4 g00 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2, -2));
    float4 g10 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0, -2));
    float4 g20 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2, -2));
    float4 g01 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2,  0));
    float4 g11 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0,  0));
    float4 g21 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2,  0));
    float4 g02 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2,  2));
    float4 g12 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0,  2));
    float4 g22 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2,  2));

    float s[6][6];
    s[0][0]=g00.w; s[1][0]=g00.z; s[2][0]=g10.w; s[3][0]=g10.z; s[4][0]=g20.w; s[5][0]=g20.z;
    s[0][1]=g00.x; s[1][1]=g00.y; s[2][1]=g10.x; s[3][1]=g10.y; s[4][1]=g20.x; s[5][1]=g20.y;
    s[0][2]=g01.w; s[1][2]=g01.z; s[2][2]=g11.w; s[3][2]=g11.z; s[4][2]=g21.w; s[5][2]=g21.z;
    s[0][3]=g01.x; s[1][3]=g01.y; s[2][3]=g11.x; s[3][3]=g11.y; s[4][3]=g21.x; s[5][3]=g21.y;
    s[0][4]=g02.w; s[1][4]=g02.z; s[2][4]=g12.w; s[3][4]=g12.z; s[4][4]=g22.w; s[5][4]=g22.z;
    s[0][5]=g02.x; s[1][5]=g02.y; s[2][5]=g12.x; s[3][5]=g12.y; s[4][5]=g22.x; s[5][5]=g22.y;

    static const float W5[5][5] = {
        {1, 2, 2, 2, 1},
        {2, 3, 4, 3, 2},
        {2, 4, 5, 4, 2},
        {2, 3, 4, 3, 2},
        {1, 2, 2, 2, 1}
    };

    float sum = 0.0;
    [unroll] for (int r = 0; r < 5; ++r) {
        [unroll] for (int c = 0; c < 5; ++c) {
            float b0 = lerp(s[c][r],   s[c+1][r],   f.x);
            float b1 = lerp(s[c][r+1], s[c+1][r+1], f.x);
            sum += lerp(b0, b1, f.y) * W5[r][c];
        }
    }

    float vis = sum * (1.0 / 61.0);
#if RU_HAS_TRANS_SLOT
    float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, sp.xy, 0.0).a;
    vis *= (1.0 - transA);
#endif
    return float4(vis, vis, vis, alpha);
}
)HLSL";

// ============================================================================
// Global Hook & D3D11 Resource State (SRWLOCK + Zero TLS)
// ============================================================================

ru::NoDestruct<SafetyHookMid> g_drawShadowAccumMidHook;
std::atomic<bool>             g_installed{false};
std::atomic<bool>             g_enabled{false};
std::atomic<bool>             g_shuttingDown{false};
std::atomic<uint32_t>         g_activeHookCalls{0};
std::atomic<int>              g_lastLoggedState{-1}; // -1=init, 0=stock, 1=pcss

SRWLOCK      g_d3dLock        = SRWLOCK_INIT;
HMODULE      g_d3dCompilerMod = nullptr;
FnD3DCompile g_fnD3DCompile   = nullptr;
bool         g_compileFailed  = false;

struct ShadowD3dState {
    ID3D11Device*       device           = nullptr;
    ID3D11PixelShader*  psTrans          = nullptr;
    ID3D11PixelShader*  psNoTrans        = nullptr;
    ID3D11PixelShader*  psStockFastTrans = nullptr;
    ID3D11PixelShader*  psStockFastNoTr  = nullptr;
    ID3D11Buffer*       cbParams         = nullptr;
    ID3D11SamplerState* pointClamp       = nullptr;
};

ShadowD3dState g_d3d{};

struct ShadowD3dSnapshot {
    ID3D11PixelShader*  ps         = nullptr;
    ID3D11Buffer*       cbParams   = nullptr;
    ID3D11SamplerState* pointClamp = nullptr;

    void Release() noexcept {
        if (pointClamp) {
            pointClamp->Release();
            pointClamp = nullptr;
        }
        if (cbParams) {
            cbParams->Release();
            cbParams = nullptr;
        }
        if (ps) {
            ps->Release();
            ps = nullptr;
        }
    }
};

template <typename T>
void SafeRelease(T*& ptr) noexcept {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

void ReleaseAllD3dResourcesLocked() noexcept {
    SafeRelease(g_d3d.pointClamp);
    SafeRelease(g_d3d.cbParams);
    SafeRelease(g_d3d.psStockFastNoTr);
    SafeRelease(g_d3d.psStockFastTrans);
    SafeRelease(g_d3d.psNoTrans);
    SafeRelease(g_d3d.psTrans);
    SafeRelease(g_d3d.device);
}

bool EnsureD3dCompilerLoadedLocked() noexcept {
    if (g_fnD3DCompile != nullptr) {
        return true;
    }
    static constexpr const wchar_t* kCompilerDlls[] = {
        L"d3dcompiler_47.dll",
        L"d3dcompiler_46.dll",
        L"d3dcompiler_43.dll",
    };
    for (const wchar_t* dll : kCompilerDlls) {
        HMODULE mod = LoadLibraryW(dll);
        if (mod != nullptr) {
            auto fn = reinterpret_cast<FnD3DCompile>(GetProcAddress(mod, "D3DCompile"));
            if (fn != nullptr) {
                g_d3dCompilerMod = mod;
                g_fnD3DCompile   = fn;
                return true;
            }
            FreeLibrary(mod);
        }
    }
    log::Error("UnleashedShadows: unable to locate D3DCompile in d3dcompiler_47/46/43.dll.");
    return false;
}

bool CompileVariantLocked(
    const char* src,
    size_t srcLen,
    const char* srcName,
    const char* entry,
    bool hasTransSlot,
    ID3DBlob** outBlob) noexcept {
    if (!EnsureD3dCompilerLoadedLocked()) {
        return false;
    }

    struct ShaderMacro {
        LPCSTR Name;
        LPCSTR Definition;
    };
    const ShaderMacro defines[2] = {
        {"RU_HAS_TRANS_SLOT", hasTransSlot ? "1" : "0"},
        {nullptr, nullptr},
    };

    ID3DBlob* errBlob = nullptr;
    constexpr UINT kFlags = (1U << 15); // D3DCOMPILE_OPTIMIZATION_LEVEL3
    const HRESULT hr = g_fnD3DCompile(
        src,
        srcLen,
        srcName,
        defines,
        nullptr,
        entry,
        "ps_5_0",
        kFlags,
        0,
        outBlob,
        &errBlob);

    if (FAILED(hr) || *outBlob == nullptr) {
        const char* msg = (errBlob && errBlob->GetBufferPointer())
                              ? static_cast<const char*>(errBlob->GetBufferPointer())
                              : "(no message)";
        log::Error("UnleashedShadows: HLSL compile failed [%s, trans=%d] hr=0x%08X: %s",
                   srcName, hasTransSlot ? 1 : 0, static_cast<unsigned>(hr), msg);
        SafeRelease(errBlob);
        SafeRelease(*outBlob);
        return false;
    }
    SafeRelease(errBlob);
    return true;
}

bool AcquireD3dSnapshot(ID3D11Device* dev, bool pcssMode, bool transEnable, ShadowD3dSnapshot& out) noexcept {
    if (!dev) {
        return false;
    }

    AcquireSRWLockExclusive(&g_d3dLock);
    bool ready = (g_d3d.device == dev && g_d3d.psTrans != nullptr && g_d3d.psNoTrans != nullptr &&
                  g_d3d.psStockFastTrans != nullptr && g_d3d.psStockFastNoTr != nullptr &&
                  g_d3d.cbParams != nullptr && g_d3d.pointClamp != nullptr);

    if (!ready) {
        if (g_d3d.device != nullptr && g_d3d.device != dev) {
            ReleaseAllD3dResourcesLocked();
            g_compileFailed = false;
        }
        if (!g_compileFailed) {
            ID3DBlob* transBlob      = nullptr;
            ID3DBlob* noTransBlob    = nullptr;
            ID3DBlob* stockTransBlob = nullptr;
            ID3DBlob* stockNoTrBlob  = nullptr;
            const bool compiled =
                CompileVariantLocked(kPcssSharedHlsl, sizeof(kPcssSharedHlsl) - 1, "PS_UnleashedPcss_Trans", "PS_UnleashedPcss", true, &transBlob) &&
                CompileVariantLocked(kPcssSharedHlsl, sizeof(kPcssSharedHlsl) - 1, "PS_UnleashedPcss_NoTrans", "PS_UnleashedPcss", false, &noTransBlob) &&
                CompileVariantLocked(kStockTentFastHlsl, sizeof(kStockTentFastHlsl) - 1, "PS_StockTentFast_Trans", "PS_StockTentFast", true, &stockTransBlob) &&
                CompileVariantLocked(kStockTentFastHlsl, sizeof(kStockTentFastHlsl) - 1, "PS_StockTentFast_NoTrans", "PS_StockTentFast", false, &stockNoTrBlob);

            bool ok = compiled;
            if (ok) {
                ok = ok && SUCCEEDED(dev->CreatePixelShader(
                               transBlob->GetBufferPointer(), transBlob->GetBufferSize(), nullptr, &g_d3d.psTrans));
                ok = ok && SUCCEEDED(dev->CreatePixelShader(
                               noTransBlob->GetBufferPointer(), noTransBlob->GetBufferSize(), nullptr, &g_d3d.psNoTrans));
                ok = ok && SUCCEEDED(dev->CreatePixelShader(
                               stockTransBlob->GetBufferPointer(), stockTransBlob->GetBufferSize(), nullptr, &g_d3d.psStockFastTrans));
                ok = ok && SUCCEEDED(dev->CreatePixelShader(
                               stockNoTrBlob->GetBufferPointer(), stockNoTrBlob->GetBufferSize(), nullptr, &g_d3d.psStockFastNoTr));
            }
            SafeRelease(transBlob);
            SafeRelease(noTransBlob);
            SafeRelease(stockTransBlob);
            SafeRelease(stockNoTrBlob);

            if (ok) {
                D3D11_BUFFER_DESC cbd{};
                cbd.ByteWidth      = sizeof(PcssParamsCB);
                cbd.Usage          = D3D11_USAGE_DYNAMIC;
                cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
                cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                ok = ok && SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &g_d3d.cbParams));
            }

            if (ok) {
                D3D11_SAMPLER_DESC sd{};
                sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
                sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
                sd.MinLOD         = 0.0f;
                sd.MaxLOD         = D3D11_FLOAT32_MAX;
                ok = ok && SUCCEEDED(dev->CreateSamplerState(&sd, &g_d3d.pointClamp));
            }

            if (ok) {
                dev->AddRef();
                g_d3d.device = dev;
                ready = true;
            } else {
                ReleaseAllD3dResourcesLocked();
                g_compileFailed = true;
                log::Error("UnleashedShadows: failed to initialize D3D11 shadow resources.");
            }
        }
    }

    if (ready) {
        out.ps = pcssMode
            ? (transEnable ? g_d3d.psTrans : g_d3d.psNoTrans)
            : (transEnable ? g_d3d.psStockFastTrans : g_d3d.psStockFastNoTr);
        out.cbParams   = g_d3d.cbParams;
        out.pointClamp = g_d3d.pointClamp;
        out.ps->AddRef();
        out.cbParams->AddRef();
        out.pointClamp->AddRef();
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    return ready;
}

// ============================================================================
// SEH State Extraction & Custom PCSS Draw Submission
// ============================================================================

struct ShadowSliceContext {
    void*                  renderCtx        = nullptr;
    void*                  drawParams       = nullptr;
    ID3D11DeviceContext*   d3dCtx           = nullptr;
    FnDrawImmediate        fnDrawImmediate  = nullptr;
    FnClearShaderResources fnClearSrvs      = nullptr;
    uint32_t               sliceIndex       = 0U;
    uint32_t               sliceCount       = 4U;
    bool                   transEnable      = false;
    bool                   hasTransTex      = false;
};

ru::seh::FaultSite g_faultExtract{"UnleashedShadows::ExtractSliceContext"};
ru::seh::FaultSite g_faultDraw{"UnleashedShadows::ExecutePcssDraw"};

bool ExtractSliceContextSeh(const SafetyHookContext& ctx, ShadowSliceContext& out) noexcept {
    __try {
        const uintptr_t renderCtxAddr  = static_cast<uintptr_t>(ctx.rdi);
        const uintptr_t drawParamsAddr = static_cast<uintptr_t>(ctx.rdx);
        const uintptr_t lightRendAddr  = static_cast<uintptr_t>(ctx.rsi);
        const uintptr_t rspAddr        = static_cast<uintptr_t>(ctx.rsp);
        const uintptr_t rbpAddr        = static_cast<uintptr_t>(ctx.rbp);

        if (!ru::seh::IsPlausibleUserPtr(renderCtxAddr) ||
            !ru::seh::IsPlausibleUserPtr(drawParamsAddr) ||
            !ru::seh::IsPlausibleUserPtr(lightRendAddr) ||
            !ru::seh::IsPlausibleUserPtr(rspAddr) ||
            !ru::seh::IsPlausibleUserPtr(rbpAddr) ||
            static_cast<uintptr_t>(ctx.rcx) != renderCtxAddr) {
            return false;
        }

        const uintptr_t settingsAddr = *reinterpret_cast<const uintptr_t*>(lightRendAddr + kOffLightRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(settingsAddr)) {
            return false;
        }

        const uint32_t shadowQuality      = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffWrsShadowmapQuality);
        const uint32_t msaaCount          = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffWrsMultisampleCount);
        const bool     transEnable        = (*reinterpret_cast<const uint8_t*>(settingsAddr + kOffWrsTransShadowmapsEnable) != 0U);
        const bool     useTransitionBlend = (*reinterpret_cast<const uint8_t*>(rspAddr + kOffStackUseTransitionBlend) != 0U);

        // Require standard 1x depth + 352-byte cb0 layout (transitionBlend=1, shadowQuality=1).
        if (msaaCount != 1U || !useTransitionBlend || shadowQuality != 1U) {
            return false;
        }

        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(renderCtxAddr);
        if (vtbl < kRdataStart || vtbl >= kRdataEnd) {
            return false;
        }

        auto fnDraw  = *reinterpret_cast<const FnDrawImmediate*>(vtbl + kOffDx11CtxVtblDrawImmediate);
        auto fnClear = *reinterpret_cast<const FnClearShaderResources*>(vtbl + kOffDx11CtxVtblClearSrvs);
        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!fnDraw || !fnClear || !d3dCtx || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return false;
        }

        const uintptr_t transTexAddr = *reinterpret_cast<const uintptr_t*>(rbpAddr + kOffFrameTransTex);
        out.renderCtx       = reinterpret_cast<void*>(renderCtxAddr);
        out.drawParams      = reinterpret_cast<void*>(drawParamsAddr);
        out.d3dCtx          = d3dCtx;
        out.fnDrawImmediate = fnDraw;
        out.fnClearSrvs     = fnClear;
        out.sliceIndex      = *reinterpret_cast<const uint32_t*>(rbpAddr + kOffFrameSliceIndex);
        out.sliceCount      = *reinterpret_cast<const uint32_t*>(rbpAddr + kOffFrameSliceCount);
        out.transEnable     = transEnable;
        out.hasTransTex     = transEnable && ru::seh::IsPlausibleUserPtr(transTexAddr);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultExtract, GetExceptionCode())) {
        return false;
    }
}

bool ExecutePcssDrawSeh(
    const ShadowSliceContext& sc,
    const ShadowD3dSnapshot& snap,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;

    ID3D11Buffer*       prevCb4  = nullptr;
    ID3D11SamplerState* prevS2   = nullptr;
    bool                swappedCb4 = false;
    bool                swappedS2  = false;
    bool                swappedPs  = false;
    bool                ok         = false;

    const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(sc.renderCtx);

    __try {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(sc.d3dCtx->Map(snap.cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            PcssParamsCB cb{};
            cb.sliceIndex      = sc.sliceIndex;
            cb.sliceCount      = sc.sliceCount;
            cb.flags           = sc.hasTransTex ? kFlagSampleTrans : 0U;
            cb.tanHalfSunAngle = kTanHalfSunAngle;
            cb.maxBlockerDistM = kMaxBlockerDistM;
            cb.maxFilterPx     = kMaxFilterPx;
            cb.minFilterPx     = kMinFilterPx;
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            sc.d3dCtx->Unmap(snap.cbParams, 0);

            sc.d3dCtx->PSGetConstantBuffers(4, 1, &prevCb4);
            sc.d3dCtx->PSSetConstantBuffers(4, 1, &snap.cbParams);
            swappedCb4 = true;

            sc.d3dCtx->PSGetSamplers(2, 1, &prevS2);
            sc.d3dCtx->PSSetSamplers(2, 1, &snap.pointClamp);
            swappedS2 = true;

            // Frostbite's Dx11RenderContext::flushState (0x1405EE0D0) only flushes cb0..cb3
            // and never touches PSSetShader, b4, or s2.
            sc.d3dCtx->PSSetShader(snap.ps, nullptr, 0);
            swappedPs = true;

            outDrawSubmitted = true;
            sc.fnDrawImmediate(sc.renderCtx, sc.drawParams);

            sc.d3dCtx->PSSetConstantBuffers(4, 1, &prevCb4);
            swappedCb4 = false;
            sc.d3dCtx->PSSetSamplers(2, 1, &prevS2);
            swappedS2 = false;
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
            swappedPs = false;

            sc.fnClearSrvs(sc.renderCtx);
            ok = true;
        }
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        ok = false;
    }

    if (swappedCb4) {
        __try {
            sc.d3dCtx->PSSetConstantBuffers(4, 1, &prevCb4);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedS2) {
        __try {
            sc.d3dCtx->PSSetSamplers(2, 1, &prevS2);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPs) {
        __try {
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    SafeRelease(prevS2);
    SafeRelease(prevCb4);
    return ok;
}

bool ExecuteStockFastDrawSeh(
    const ShadowSliceContext& sc,
    ID3D11PixelShader* ps,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;
    bool swappedPs = false;
    bool ok        = false;
    const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(sc.renderCtx);

    __try {
        sc.d3dCtx->PSSetShader(ps, nullptr, 0);
        swappedPs = true;

        outDrawSubmitted = true;
        sc.fnDrawImmediate(sc.renderCtx, sc.drawParams);

        sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
        *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        swappedPs = false;

        sc.fnClearSrvs(sc.renderCtx);
        ok = true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        ok = false;
    }

    if (swappedPs) {
        __try {
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return ok;
}

void OnDrawShadowAccumSliceMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const bool pcssMode = g_enabled.load(std::memory_order_acquire);

    ShadowSliceContext sc{};
    if (!ExtractSliceContextSeh(ctx, sc)) {
        return;
    }
    if (!pcssMode && sc.transEnable && !sc.hasTransTex) {
        return;
    }

    ID3D11Device* dev = nullptr;
    sc.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return;
    }

    ShadowD3dSnapshot snap{};
    const bool ready = AcquireD3dSnapshot(dev, pcssMode, sc.transEnable, snap);
    dev->Release();
    if (!ready) {
        return;
    }

    bool drawSubmitted = false;
    const bool ok = pcssMode
        ? ExecutePcssDrawSeh(sc, snap, drawSubmitted)
        : ExecuteStockFastDrawSeh(sc, snap.ps, drawSubmitted);
    snap.Release();

    if (ok || drawSubmitted) {
        if (ok) {
            const int wantState = pcssMode ? 1 : 0;
            const int prevLogged = g_lastLoggedState.exchange(wantState, std::memory_order_acq_rel);
            if (prevLogged != wantState) {
                if (pcssMode) {
                    log::Info("UnleashedShadows: active (real 0.533 deg sun-disc PCSS 16x25, transSlot=%d, slices=%u).",
                              sc.transEnable ? 1 : 0, sc.sliceCount);
                } else {
                    log::Info("UnleashedShadows: active stock 5x5 tent fast path (removed retail 25-iter icb[25] loop, transSlot=%d).",
                              sc.transEnable ? 1 : 0);
                }
            }
        }
        // Skip stock drawImmediate + clearShaderResources (already executed cleanly above).
        ctx.rip = kAddrDrawShadowAccumResume;
    }
}

} // namespace

void SetUnleashedShadowsEnabled(bool enabled) noexcept {
    g_enabled.store(enabled, std::memory_order_release);
}

bool IsUnleashedShadowsInstalled() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

bool IsUnleashedShadowsEnabled() noexcept {
    return g_enabled.load(std::memory_order_acquire);
}

void InstallUnleashedShadows() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool enabled = (Config::Get().lightingQuality == LightingQualityMode::Unleashed);
    g_enabled.store(enabled, std::memory_order_release);

    const bool midOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawShadowAccumMid,
            kAddrDrawShadowAccumChunkBegin,
            kAddrDrawShadowAccumChunkEnd,
            "LightRenderer::drawShadowAccumSlice",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrDrawShadowAccumMid,
            kSigDrawShadowAccumMid,
            sizeof(kSigDrawShadowAccumMid),
            "LightRenderer::drawShadowAccumSlice");

    if (!midOk) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMid(g_drawShadowAccumMidHook, kAddrDrawShadowAccumMid, &OnDrawShadowAccumSliceMid,
                   "LightRenderer::drawShadowAccumSlice")) {
        log::Error("UnleashedShadows: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("UnleashedShadows: hooked LightRenderer::drawShadowAccumSlice @ 0x%llX (enabled=%d).",
              static_cast<unsigned long long>(kAddrDrawShadowAccumMid),
              enabled ? 1 : 0);
}

void ShutdownUnleashedShadows() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);
    g_enabled.store(false, std::memory_order_release);

    if (*g_drawShadowAccumMidHook) {
        (void)g_drawShadowAccumMidHook->disable();
    }

    const bool drained = ru::hooks::DrainActiveCalls(g_activeHookCalls, 1000);
    if (drained) {
        if (*g_drawShadowAccumMidHook) {
            g_drawShadowAccumMidHook->reset();
        }
    } else {
        log::Warn("UnleashedShadows: shutdown drain timed out; retaining disabled trampoline.");
    }

    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseAllD3dResourcesLocked();
    g_compileFailed = false;
    ReleaseSRWLockExclusive(&g_d3dLock);

    g_lastLoggedState.store(-1, std::memory_order_release);
}

} // namespace ru::display
