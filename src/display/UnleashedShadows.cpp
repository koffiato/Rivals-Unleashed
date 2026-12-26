// SPDX-License-Identifier: MIT
#include "display/UnleashedShadows.h"
#include "display/D3d11Helpers.h"
#include "display/TemporalAa.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Callbacks.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
#include <d3d11_1.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

constexpr uintptr_t kRdataStart = ru::frostbite::kRdataStart;
constexpr uintptr_t kRdataEnd   = ru::frostbite::kRdataEnd;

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

// Dx11RenderContext::flushState (primary prologue .pdata chunk 0x1405EE0D0..0x1405EE0DA).
// Idempotent: flushes pending CB0..CB3 (including ring-buffer PSSetConstantBuffers1) and
// RS/DS/BS state into ID3D11DeviceContext, then clears all dirty flags. Calling this before
// Cascade 0's compute pipeline guarantees live FrostbiteGlobals cb0 is bound to PS b0.
constexpr uintptr_t kAddrFlushState    = 0x1405EE0D0ULL;
constexpr uintptr_t kAddrFlushStateEnd = 0x1405EE0DAULL;

constexpr uint8_t kSigFlushState[10] = {
    0x40, 0x55,             // push rbp
    0x57,                   // push rdi
    0x48, 0x8B, 0xEC,       // mov rbp, rsp
    0x48, 0x83, 0xEC, 0x68, // sub rsp, 0x68
};

// Verified Frostbite LightRenderer / WorldRenderSettings / Dx11RenderContext offsets:
constexpr uintptr_t kOffLightRendererSettings     = 0x0218ULL; // WorldRenderSettings*
constexpr uintptr_t kOffWrsShadowmapQuality       = 0x0054ULL; // uint32_t (1 = Pcf4x4, 352-byte cb0)
constexpr uintptr_t kOffWrsMultisampleCount       = 0x00A0ULL; // uint32_t (1 on Win32)
constexpr uintptr_t kOffWrsTransShadowmapsEnable  = 0x00F1ULL; // uint8_t

// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
constexpr uintptr_t kSafetyHookMidRspShift        = sizeof(uintptr_t);
constexpr uintptr_t kOffStackUseTransitionBlend   = 0x0030ULL; // [rsp + 0x30] uint8_t
constexpr uintptr_t kOffFrameTransTex             = 0x0050ULL; // [rbp + 0x50] Dx11Texture*
constexpr uintptr_t kOffFrameSliceIndex           = 0x1518ULL; // [rbp + 0x1518] uint32_t param_8
constexpr uintptr_t kOffFrameSliceCount           = 0x1520ULL; // [rbp + 0x1520] uint32_t param_9

constexpr uintptr_t kOffDx11CtxD3dContext         = 0x0018ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCachedPS           = 0x1D00ULL; // cached Dx11PixelShader*
constexpr uintptr_t kOffDx11CtxCachedCS           = 0x1D18ULL; // cached Dx11ComputeShader*
constexpr uintptr_t kOffDx11CtxVtblClearSrvs      = 0x0048ULL; // Dx11RenderContext::clearShaderResources
constexpr uintptr_t kOffDx11CtxVtblDrawImmediate  = 0x00E0ULL; // Dx11RenderContext::drawImmediate

constexpr uint32_t kFlagSampleTrans = 1U << 0;
constexpr uint32_t kFlagTemporalTaa = 1U << 1;

// Real astronomical solar angular diameter = 0.533 deg -> tan(0.2665 deg) = 0.0046513
// (matches nighttime lunar disc ~0.52 deg as well).
// kMaxFilterPx is defined at 4096 and auto-scaled in HLSL by shadowRes / 4096 (18 px at 3072).
constexpr float kTanHalfSunAngle = 0.0046513f;
constexpr float kMaxBlockerDistM = 30.0f;
constexpr float kMaxFilterPx     = 24.0f;
constexpr float kMinFilterPx     = 0.85f;

constexpr uint32_t kMinTargetDim = 64u;
constexpr uint32_t kMaxTargetDim = 16384u;

using FnDrawImmediate        = void(__fastcall*)(void* renderCtx, void* drawParams);
using FnClearShaderResources = void(__fastcall*)(void* renderCtx);
using FnFlushState           = uint64_t(__fastcall*)(void* renderCtx);

// ============================================================================
// Constant Buffer (Slot b4 -- outside Frostbite flushState's b0..b3 range)
// ============================================================================

struct alignas(16) PcssParamsCB {
    uint32_t sliceIndex      = 0U;
    uint32_t sliceCount      = 4U;
    uint32_t flags           = 0U;
    float    tanHalfSunAngle = kTanHalfSunAngle;

    float    maxBlockerDistM = kMaxBlockerDistM;
    float    maxFilterPx     = kMaxFilterPx;
    float    minFilterPx     = kMinFilterPx;
    uint32_t temporalPhase   = 0U;
};
static_assert(sizeof(PcssParamsCB) == 32, "PcssParamsCB size mismatch");

// ============================================================================
// Embedded DX11 SM 5.0 HLSL Shaders (Tiered Sun-Disc PCSS + Stock Fast Path)
//   - Split into < 12 KB chunks to stay well under MSVC C2026 literal limits.
//   - Two SRV layouts controlled by RU_HAS_TRANS_SLOT (0 or 1):
//       1: t0=shadow, t1=trans, t2=depth, s0=cmp, s1=transSampler
//       0: t0=shadow, t1=depth,           s0=cmp
//     Intermediate targets live at t3..t5 and point sampler at s2 (zero conflict).
//   - Cascade 3 (far, ~950m):  PS_FastC3_1Tap (1x hardware bilinear SampleCmpLevelZero)
//   - Cascade 2 (~262m):       PS_FastC2_4Tap (unrotated 4-tap RGSS SampleCmpLevelZero)
//   - Cascade 1 (~114m):       PS_FastC1_GatePcss (5-tap coherent gate -> unrotated 3x3 blocker + 4x4 tent PCF)
//   - Cascade 0 (near, ~16m):  Quarter-res 16x16 Core/Penumbra Tile Classifier + 3x3 Dilation
//                              -> Half-res TGSM 16x24 PCSS + R16F linear camera distance
//                              -> Half-res TGSM 5-tap cross tight-depth bilateral denoise
//                              -> Full-res PS_C0_Reconstruct (0-load Core Lit/Umbra bypass,
//                                 0.000-px aligned Gather bilateral upsample, full-res 5-tap contact PCF)
// ============================================================================

constexpr char kPcssCommonHlsl[] = R"HLSL(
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
    uint  g_flags;             // bit0 = sample transparency shadowmap, bit1 = multi-frame TAA active
    float g_tanHalfSunAngle;   // tan(0.533 deg / 2) = 0.0046513
    float g_maxBlockerDistM;
    float g_maxFilterPx;       // calibrated at 4096 (24.0 -> 18.0 at 3072)
    float g_minFilterPx;
    uint  g_temporalPhase;
};

Texture2D<float> g_shadowmapTexture : register(t0);
#if RU_HAS_TRANS_SLOT
Texture2D<float4> g_transShadowmapTexture : register(t1);
Texture2D<float>  g_depthTexture          : register(t2);
SamplerState      g_transShadowmapSampler : register(s1);
#else
Texture2D<float>  g_depthTexture          : register(t1);
#endif

Texture2D<float2> g_halfShadowTex  : register(t3); // half-res R8G8_UNORM (vis, normFilterPx)
Texture2D<float>  g_halfLinDistTex : register(t4); // half-res R16_FLOAT (camera distance in meters)
Texture2D<uint>   g_tileTex        : register(t5); // 16x16 tile state R8_UINT

SamplerComparisonState g_shadowmapSampler  : register(s0);
SamplerState           g_pointClampSampler : register(s2);

struct PSIn {
    float4 svPos : SV_Position;
};

float GetEffectiveMaxFilterPx(float shadowRes) {
    return clamp(g_maxFilterPx * (shadowRes * (1.0 / 4096.0)), 10.0, 24.0);
}

float ComputeCascadeAlpha(float3 shadowPos) {
    float3 dist = abs(shadowPos * g_shadowBoxSize + g_shadowBoxHalfSize);
    float3 fade = saturate(dist * g_shadowFadeSlope + g_shadowFadeOffset);
    return min(fade.z, min(fade.x, fade.y));
}

float InterleavedGradientNoise(float2 px) {
    return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
}

float TemporalIgnPhase(float2 px) {
#if RU_TEMPORAL_TAA
    return frac(InterleavedGradientNoise(px) + float(g_temporalPhase & 15u) * 0.61803399);
#else
    return InterleavedGradientNoise(px);
#endif
}

float2 Rot2(float2 v, float s, float c) {
    return float2(v.x * c - v.y * s, v.x * s + v.y * c);
}

static const float2 kBlocker10[10] = {
    float2( 0.0000000,  0.0000000), float2(-0.2855817,  0.2616163),
    float2( 0.0437129, -0.4980855), float2( 0.3599573,  0.4695005),
    float2(-0.6605659, -0.1168448), float2( 0.6257457, -0.3980482),
    float2(-0.2092997,  0.7785844), float2(-0.3991572, -0.7685529),
    float2( 0.8660114,  0.3162660), float2(-0.9009406,  0.3718952)
};

static const float2 kVogel14[14] = {
    float2( 0.1889822,  0.0000000), float2(-0.2413606,  0.2211061),
    float2( 0.0369441, -0.4209591), float2( 0.3042194,  0.3968004),
    float2(-0.5582801, -0.0987519), float2( 0.5288516, -0.3364121),
    float2(-0.1768905,  0.6580239), float2(-0.3373494, -0.6495457),
    float2( 0.7319133,  0.2672935), float2(-0.7614338,  0.3143088),
    float2( 0.3670614, -0.7843889), float2( 0.2712490,  0.8647847),
    float2(-0.8175477, -0.4737856), float2( 0.9590766, -0.2108503)
};

static const float2 kVogel9[9] = {
    float2( 0.2357023,  0.0000000), float2(-0.3010296,  0.2757678),
    float2( 0.0460774, -0.5250282), float2( 0.3794283,  0.4948970),
    float2(-0.6962976, -0.1231652), float2( 0.6595939, -0.4195796),
    float2(-0.2206212,  0.8207000), float2(-0.4207486, -0.8101259),
    float2( 0.9128562,  0.3333736)
};

static const float2 kBlocker16[16] = {
    float2( 0.0000000,  0.0000000), float2(-0.0643462,  0.0589464),
    float2( 0.0168268, -0.1917271), float2( 0.1691601,  0.2206411),
    float2(-0.3488233, -0.0617025), float2( 0.3581767, -0.2278419),
    float2(-0.1273377,  0.4736723), float2(-0.2549643, -0.4909159),
    float2( 0.5760072,  0.2103568), float2(-0.6202700,  0.2560413),
    float2( 0.3081353, -0.6584579), float2( 0.2338343,  0.7455079),
    float2(-0.7524921, -0.3712880), float2( 0.8588937, -0.1636449),
    float2(-0.4981192,  0.7798377), float2(-0.1257021, -0.9460878)
};

static const float2 kVogel24[24] = {
    float2( 0.0615830,  0.1305407), float2(-0.2313819, -0.0946702),
    float2( 0.3028190, -0.1116572), float2(-0.1749573,  0.3394455),
    float2(-0.1137115, -0.4178154), float2( 0.4047140,  0.2556820),
    float2(-0.5121769,  0.0922400), float2( 0.3387470, -0.4446917),
    float2( 0.0538715,  0.5926758), float2(-0.4652367, -0.4235423),
    float2( 0.6614348, -0.0020563), float2(-0.5089644,  0.4691715),
    float2( 0.1158901, -0.7111010), float2( 0.3699026,  0.6606506),
    float2(-0.7481782, -0.2110603), float2( 0.7012735, -0.4037633),
    float2(-0.2547916,  0.7931157), float2(-0.3318508, -0.7830082),
    float2( 0.8364011,  0.2899004), float2(-0.8772971,  0.2647080),
    float2( 0.4369964, -0.8286122), float2( 0.2556358,  0.9102188),
    float2(-0.8229771, -0.5262695), float2( 0.9711161, -0.1328337)
};

static const float2 kRgss4[4] = {
    float2( 0.75,  0.25), float2(-0.75, -0.25),
    float2(-0.25,  0.75), float2( 0.25, -0.75)
};

void PlaneFromDerivs(
    float3 relWorldC,
    float3 dPdx,
    float3 dPdy,
    out float3 geoNormal,
    out float2 dz_duv,
    out float  sinTheta)
{
    float3 crossN = cross(dPdy, dPdx);
    float  lenSq  = dot(crossN, crossN);

    // Derive shadow projection direction from g_shadowmapTransform[2] (NOT g_lightDir,
    // which diverges whenever SunShadowHeightScale != 1.0, especially at night).
    float3 row0           = g_shadowmapTransform[0].xyz;
    float3 row1           = g_shadowmapTransform[1].xyz;
    float3 row2           = g_shadowmapTransform[2].xyz;
    float3 shadowLightDir = normalize(-row2);

    geoNormal = shadowLightDir;
    dz_duv    = float2(0.0, 0.0);
    sinTheta  = 0.0;

    if (lenSq > 1e-12) {
        float3 N = crossN * rsqrt(lenSq);
        if (dot(N, relWorldC) > 0.0) {
            N = -N;
        }
        geoNormal   = N;
        float NdotL = dot(N, shadowLightDir);
        sinTheta    = sqrt(saturate(1.0 - NdotL * NdotL));

        float nx    = dot(N, row0 * g_shadowBoxSize.x);
        float ny    = dot(N, row1 * g_shadowBoxSize.y);
        float nz    = dot(N, row2 * g_shadowBoxSize.z);
        float absNz = abs(nz);
        float fade  = smoothstep(0.10, 0.35, absNz);
        if (fade > 0.0) {
            float invNz    = rcp(max(absNz, 0.15)) * (nz < 0.0 ? -1.0 : 1.0);
            float zScaleX  = g_shadowBoxSize.x * rcp(max(g_shadowBoxSize.z, 1.0));
            float zScaleY  = g_shadowBoxSize.y * rcp(max(g_shadowBoxSize.z, 1.0));
            dz_duv.x       = -(nx * invNz) * zScaleX;
            dz_duv.y       = -(ny * invNz) * zScaleY;
            float maxSlope = 2.0 * zScaleX;
            dz_duv         = clamp(dz_duv, -maxSlope, maxSlope) * fade;
        }
    }
}

void ComputePlane1Sided(
    int2   px,
    float  zC,
    float4 relW4C,
    float3 relWorldC,
    out float3 geoNormal,
    out float2 dz_duv,
    out float  sinTheta)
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
    float4 w4X  = relW4C + col0 * (sX * 2.0 * g_invScreenSize.x) + col2 * ((useR ? zR : zL) - zC);
    float3 dPdx = (w4X.xyz * rcp(w4X.w) - relWorldC) * sX;

    float  sY   = useD ? 1.0 : -1.0;
    float4 w4Y  = relW4C + col1 * (-sY * 2.0 * g_invScreenSize.y) + col2 * ((useD ? zD : zU) - zC);
    float3 dPdy = (w4Y.xyz * rcp(w4Y.w) - relWorldC) * sY;

    PlaneFromDerivs(relWorldC, dPdx, dPdy, geoNormal, dz_duv, sinTheta);
}

float ApplyTransShadow(float vis, float2 spUv) {
#if RU_HAS_TRANS_SLOT
    if ((g_flags & 1u) != 0u) {
        float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, spUv, 0.0).a;
        vis *= (1.0 - transA);
    }
#endif
    return vis;
}
)HLSL";

constexpr char kPcssPixelShadersHlsl[] = R"HLSL(
float4 PS_FastC3_1Tap(PSIn inp) : SV_Target0 {
    int2   px  = int2(inp.svPos.xy);
    float  z   = g_depthTexture.Load(int3(px, 0)).r;
    float2 uv  = inp.svPos.xy * g_invScreenSize;
    float4 rw4 = mul(g_invViewProjMatrix, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0));
    float3 rw  = rw4.xyz * rcp(rw4.w);
    float3 sp  = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;
    float alpha = ComputeCascadeAlpha(sp);
    if (alpha <= 0.0 || any(sp <= 0.0) || any(sp >= 1.0)) {
        discard;
    }
    float invRes = rcp(max((float)g_shadowmapDimensions.x, 1.0));
    float biasZ  = (0.45 * g_shadowBoxSize.x * invRes) * rcp(max(g_shadowBoxSize.z, 1.0));
    float vis    = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy, sp.z - biasZ);
    vis = ApplyTransShadow(vis, sp.xy);
    return float4(vis, vis, vis, alpha);
}

float4 PS_FastC2_4Tap(PSIn inp) : SV_Target0 {
    int2   px  = int2(inp.svPos.xy);
    float  z   = g_depthTexture.Load(int3(px, 0)).r;
    float2 uv  = inp.svPos.xy * g_invScreenSize;
    float4 rw4 = mul(g_invViewProjMatrix, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0));
    float3 rw  = rw4.xyz * rcp(rw4.w);
    float3 sp  = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;
    float alpha = ComputeCascadeAlpha(sp);
    if (alpha <= 0.0 || any(sp <= 0.0) || any(sp >= 1.0)) {
        discard;
    }
    float invRes = rcp(max((float)g_shadowmapDimensions.x, 1.0));
    float biasZ  = (0.45 * g_shadowBoxSize.x * invRes) * rcp(max(g_shadowBoxSize.z, 1.0));
    float rad = 1.15 * invRes;
    float acc = 0.0;
#if RU_TEMPORAL_TAA
    float  phi = TemporalIgnPhase(inp.svPos.xy) * 6.28318530718;
    float  sPhi, cPhi;
    sincos(phi, sPhi, cPhi);
    float2 rX = float2(cPhi, sPhi) * rad;
    float2 rY = float2(-sPhi, cPhi) * rad;
    [unroll] for (int i = 0; i < 4; ++i) {
        float2 off = kRgss4[i].x * rX + kRgss4[i].y * rY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z - biasZ);
    }
#else
    // Unrotated 4-tap RGSS hardware-bilinear PCF: zero screen-space flicker under motion/SMAA T2x.
    [unroll] for (int i = 0; i < 4; ++i) {
        float2 off = kRgss4[i] * rad;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z - biasZ);
    }
#endif
    float vis = ApplyTransShadow(acc * 0.25, sp.xy);
    return float4(vis, vis, vis, alpha);
}

float4 PS_FastC1_GatePcss(PSIn inp) : SV_Target0 {
    int2   px       = int2(inp.svPos.xy);
    float  zNdc     = g_depthTexture.Load(int3(px, 0)).r;
    float2 screenUv = inp.svPos.xy * g_invScreenSize;
    float4 relW4    = mul(g_invViewProjMatrix, float4(screenUv * float2(2.0, -2.0) + float2(-1.0, 1.0), zNdc, 1.0));
    float3 relWorld = relW4.xyz * rcp(relW4.w);
    float3 sp       = mul(g_shadowmapTransform, float4(relWorld, 1.0)).xyz;
    float  alpha    = ComputeCascadeAlpha(sp);
    if (alpha <= 0.0 || any(sp <= 0.0) || any(sp >= 1.0)) {
        discard;
    }

    // Frostbite's shadow rasterizer already bakes DepthBias=+1000 & SlopeScaledDepthBias=2.4f
    // into D24S8. Skipping extra normal-offset/slope-bias on C1 (max filter <= 5.5 px) eliminates
    // peter-panning sawteeth on overhanging roofs while keeping 0% shadow acne across all scenes.
    float  shadowRes       = max((float)g_shadowmapDimensions.x, 1.0);
    float  invRes          = rcp(shadowRes);
    float  texelWorld      = g_shadowBoxSize.x * invRes;
    float  invBoxZ         = rcp(max(g_shadowBoxSize.z, 1.0));
    float  maxFPx          = min(GetEffectiveMaxFilterPx(shadowRes), 5.5);
    float  searchPx        = (g_maxBlockerDistM * g_tanHalfSunAngle) * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0)));
    float  clampedSearchPx = min(searchPx, maxFPx);
    float2 searchUv        = clampedSearchPx * invRes;

    float2 r  = searchUv * 0.80;
    float  c0 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy,                  sp.z);
    float  c1 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( r.x, 0), sp.z);
    float  c2 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(-r.x, 0), sp.z);
    float  c3 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(0,  r.y), sp.z);
    float  c4 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(0, -r.y), sp.z);
    float  s5 = c0 + c1 + c2 + c3 + c4;
    if (s5 >= 4.999) {
        float vis = ApplyTransShadow(1.0, sp.xy);
        return float4(vis, vis, vis, alpha);
    }
    if (s5 <= 0.001) {
        return float4(0.0, 0.0, 0.0, alpha);
    }

    // Do NOT early-return 1.0 when blockerCnt == 0: s5 < 4.999 already proved an edge is present,
    // and close contact shadows (< blockerEps) must fall through to minC1Px PCF rather than clipping white.
    float  blockerEps = (1.15 * texelWorld) * invBoxZ;
    float  blockerSum = 0.0;
    int    blockerCnt = 0;
    float2 bStep      = searchUv * 0.62;
#if RU_TEMPORAL_TAA
    float  phi = TemporalIgnPhase(inp.svPos.xy) * 6.28318530718;
    float  sPhi, cPhi;
    sincos(phi, sPhi, cPhi);
    float2 bRotX = float2(cPhi, sPhi) * bStep;
    float2 bRotY = float2(-sPhi, cPhi) * bStep;
    float  spZB  = sp.z - blockerEps;
    [unroll] for (int by = -1; by <= 1; ++by) {
        [unroll] for (int bx = -1; bx <= 1; ++bx) {
            float2 off = (float)bx * bRotX + (float)by * bRotY;
            float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
            bool   hit = (zS < spZB);
            blockerSum += hit ? zS : 0.0;
            blockerCnt += hit ? 1 : 0;
        }
    }
#else
    float spZB = sp.z - blockerEps;
    [unroll] for (int by = -1; by <= 1; ++by) {
        [unroll] for (int bx = -1; bx <= 1; ++bx) {
            float2 off = float2((float)bx, (float)by) * bStep;
            float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
            bool   hit = (zS < spZB);
            blockerSum += hit ? zS : 0.0;
            blockerCnt += hit ? 1 : 0;
        }
    }
#endif

    float minC1Px  = (g_sliceIndex == 0u) ? g_minFilterPx : max(g_minFilterPx, 2.25);
    float filterPx = minC1Px;
    if (blockerCnt > 0) {
        float avgB = blockerSum * rcp((float)blockerCnt);
        filterPx   = clamp(max(0.0, (sp.z - avgB) * g_shadowBoxSize.z) * g_tanHalfSunAngle * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0))), minC1Px, maxFPx);
    }

#if RU_TEMPORAL_TAA
    float2 filterUv = filterPx * invRes;
    float2 fRotX    = float2(cPhi, sPhi) * filterUv;
    float2 fRotY    = float2(-sPhi, cPhi) * filterUv;
    float  acc      = 0.0;
    [unroll] for (int p = 0; p < 9; ++p) {
        float2 off = kVogel9[p].x * fRotX + kVogel9[p].y * fRotY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z);
    }
    float vis = ApplyTransShadow(acc * (1.0 / 9.0), sp.xy);
#else
    // Unrotated 4x4 smooth tent-weighted hardware-bilinear PCF: 0% IGN shimmer, coherent L1 cache,
    // softens C1 shadowmap rasterization staircases better than Stock 5x5 tent while keeping real PCSS.
    float2 stepUv = (filterPx * 0.58) * invRes;
    static const float kOff4[4] = { -1.5, -0.5, 0.5, 1.5 };
    static const float kWt4[4]  = {  1.0,  2.0, 2.0, 1.0 };
    float acc = 0.0;
    [unroll] for (int py = 0; py < 4; ++py) {
        [unroll] for (int px2 = 0; px2 < 4; ++px2) {
            float2 off = float2(kOff4[px2], kOff4[py]) * stepUv;
            acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z) * (kWt4[px2] * kWt4[py]);
        }
    }
    float vis = ApplyTransShadow(acc * (1.0 / 36.0), sp.xy);
#endif
    return float4(vis, vis, vis, alpha);
}

float4 PS_C0_Reconstruct(PSIn inp) : SV_Target0 {
    int2 px = int2(inp.svPos.xy);
    uint st = g_tileTex.Load(int3(px >> 4, 0));
    if (st == 3u) {
        discard;
    }
    if (st == 4u) {
        return float4(1.0, 1.0, 1.0, 1.0);
    }
    if (st == 5u) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }

    float  zNdc     = g_depthTexture.Load(int3(px, 0)).r;
    float2 screenUv = inp.svPos.xy * g_invScreenSize;
    float4 relW4    = mul(g_invViewProjMatrix, float4(screenUv * float2(2.0, -2.0) + float2(-1.0, 1.0), zNdc, 1.0));
    float3 relWorld = relW4.xyz * rcp(relW4.w);
    float3 spRaw    = mul(g_shadowmapTransform, float4(relWorld, 1.0)).xyz;
    float  alpha    = ComputeCascadeAlpha(spRaw);
    if (alpha <= 0.0 || any(spRaw <= 0.0) || any(spRaw >= 1.0)) {
        discard;
    }

    if (st <= 1u) {
        float vis = ApplyTransShadow((float)st, spRaw.xy);
        return float4(vis, vis, vis, alpha);
    }

    uint hw, hh;
    g_halfShadowTex.GetDimensions(hw, hh);
    float2 hCoord   = (inp.svPos.xy - 0.5) * 0.5;
    float2 hFloor   = floor(hCoord);
    float2 fr       = hCoord - hFloor;
    float2 gatherUv = (hFloor + 1.0) * rcp(float2(hw, hh));

    float4 ds = g_halfLinDistTex.GatherRed(g_pointClampSampler, gatherUv);
    float4 vs = g_halfShadowTex.GatherRed(g_pointClampSampler, gatherUv);
    float4 fs = g_halfShadowTex.GatherGreen(g_pointClampSampler, gatherUv);

    float shadowRes = max((float)g_shadowmapDimensions.x, 1.0);
    float maxFPx    = GetEffectiveMaxFilterPx(shadowRes);

    float dC      = length(relWorld);
    float dThresh = max(dC * 0.015, 0.025);
    float maxDd   = max(max(abs(ds.x - dC), abs(ds.y - dC)), max(abs(ds.z - dC), abs(ds.w - dC)));

    float minV = min(min(vs.x, vs.y), min(vs.z, vs.w));
    float maxV = max(max(vs.x, vs.y), max(vs.z, vs.w));
    float maxF = max(max(fs.x, fs.y), max(fs.z, fs.w)) * maxFPx;

    // Gather order: w=(0,0), z=(1,0), x=(0,1), y=(1,1)
    float upVis;
    if (maxDd < dThresh) {
        float top = lerp(vs.w, vs.z, fr.x);
        float bot = lerp(vs.x, vs.y, fr.x);
        upVis     = lerp(top, bot, fr.y);
    } else {
        float invD = rcp(dThresh);
        float d00  = abs(ds.w - dC) * invD;
        float d10  = abs(ds.z - dC) * invD;
        float d01  = abs(ds.x - dC) * invD;
        float d11  = abs(ds.y - dC) * invD;
        float w00  = (1.0 - fr.x) * (1.0 - fr.y) * rcp(1.0 + d00 * d00);
        float w10  = fr.x         * (1.0 - fr.y) * rcp(1.0 + d10 * d10);
        float w01  = (1.0 - fr.x) * fr.y         * rcp(1.0 + d01 * d01);
        float w11  = fr.x         * fr.y         * rcp(1.0 + d11 * d11);
        upVis      = (vs.w * w00 + vs.z * w10 + vs.x * w01 + vs.y * w11) * rcp(max(w00 + w10 + w01 + w11, 1e-6));
    }

    float vis;
    if ((maxV - minV <= 0.02) || (maxF > 2.4)) {
        vis = upVis;
    } else {
        float invRes     = rcp(shadowRes);
        float texelWorld = g_shadowBoxSize.x * invRes;
        float invBoxZ    = rcp(max(g_shadowBoxSize.z, 1.0));
        float3 geoN;
        float2 dz_duv;
        float  sinTheta;
        ComputePlane1Sided(px, zNdc, relW4, relWorld, geoN, dz_duv, sinTheta);
        float3 sp         = mul(g_shadowmapTransform, float4(relWorld + geoN * ((0.55 * texelWorld) * sinTheta), 1.0)).xyz;
        float  slopeBiasZ = (0.30 * texelWorld * sinTheta + 0.15 * texelWorld) * invBoxZ;
        float2 qOff = (max(maxF, g_minFilterPx) * 0.58) * invRes;
#if RU_TEMPORAL_TAA
        float  phiQ = TemporalIgnPhase(inp.svPos.xy) * 6.28318530718;
        float  sQ, cQ;
        sincos(phiQ, sQ, cQ);
        float2 qX  = float2(cQ, sQ) * qOff;
        float2 qY  = float2(-sQ, cQ) * qOff;
        float2 o00 = -qX - qY;
        float2 o10 =  qX - qY;
        float2 o01 = -qX + qY;
        float2 o11 =  qX + qY;
#else
        // Unrotated 5-tap quincunx hardware-bilinear contact PCF: zero IGN flicker under SMAA T2x.
        float2 o00 = float2(-qOff.x, -qOff.y);
        float2 o10 = float2( qOff.x, -qOff.y);
        float2 o01 = float2(-qOff.x,  qOff.y);
        float2 o11 = float2( qOff.x,  qOff.y);
#endif
        float  cC   = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy,       sp.z - slopeBiasZ);
        float  c00  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o00, sp.z + min(dot(o00, dz_duv), 0.0) - slopeBiasZ);
        float  c10  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o10, sp.z + min(dot(o10, dz_duv), 0.0) - slopeBiasZ);
        float  c01  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o01, sp.z + min(dot(o01, dz_duv), 0.0) - slopeBiasZ);
        float  c11  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o11, sp.z + min(dot(o11, dz_duv), 0.0) - slopeBiasZ);
        vis = cC * 0.24 + (c00 + c10 + c01 + c11) * 0.19;
    }

    vis = ApplyTransShadow(vis, spRaw.xy);
    return float4(vis, vis, vis, alpha);
}
)HLSL";

constexpr char kPcssTileCsHlsl[] = R"HLSL(
RWTexture2D<uint>        u_tileOut       : register(u0);
RWStructuredBuffer<uint> u_penumbraTiles : register(u1);
RWStructuredBuffer<uint> u_solidTiles    : register(u2);
RWBuffer<uint>           u_indirectArgs  : register(u3);

groupshared uint gs_bits[4];
groupshared uint gs_penCount;
groupshared uint gs_solCount;
groupshared uint gs_penBase;
groupshared uint gs_solBase;

[numthreads(8, 8, 1)]
void CS_ClassifyQtr5_Core(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    if (gtid.y == 0u && gtid.x < 4u) {
        gs_bits[gtid.x] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    uint tw, th;
    u_tileOut.GetDimensions(tw, th);
    uint  subX      = gtid.x >> 2u;
    uint  subY      = gtid.y >> 2u;
    uint  subIdx    = subY * 2u + subX;
    uint2 tileCoord = gid.xy * 2u + uint2(subX, subY);
    uint2 subGtid   = gtid.xy & 3u;
    bool  validTile = (tileCoord.x < tw && tileCoord.y < th);

    uint bits = 0u;
    if (validTile) {
        uint dw, dh;
        g_depthTexture.GetDimensions(dw, dh);
        uint2 fullPx = min(tileCoord * 16u + subGtid * 4u + 2u, uint2(dw - 1u, dh - 1u));
        float z      = g_depthTexture.Load(int3(fullPx, 0)).r;
        if (z >= 0.999999) {
            bits |= 4u;
        } else {
            float2 uv    = (float2(fullPx) + 0.5) * g_invScreenSize;
            float4 rw4   = mul(g_invViewProjMatrix, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0));
            float3 rw    = rw4.xyz * rcp(rw4.w);
            float3 sp    = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;
            float  alpha = (all(sp > 0.0) && all(sp < 1.0)) ? ComputeCascadeAlpha(sp) : 0.0;
            if (alpha <= 0.0) {
                bits |= 4u;
            } else {
                bits |= 8u;
                if (alpha < 0.999) {
                    bits |= 4u;
                }
                float shadowRes  = max((float)g_shadowmapDimensions.x, 1.0);
                float invRes     = rcp(shadowRes);
                float texelWorld = g_shadowBoxSize.x * invRes;
                float invBoxZ    = rcp(max(g_shadowBoxSize.z, 1.0));
                float maxFPx     = GetEffectiveMaxFilterPx(shadowRes);
                float bias       = (1.5 * texelWorld) * invBoxZ;
                float c0         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy, sp.z - bias);
                float searchPx   = (g_maxBlockerDistM * g_tanHalfSunAngle) * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0)));
                float r          = min(searchPx, maxFPx) * invRes;
                float sBias      = (2.5 * texelWorld) * invBoxZ;
                float c1         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( r,  0), sp.z - sBias);
                float c2         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(-r,  0), sp.z - sBias);
                float c3         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( 0,  r), sp.z - sBias);
                float c4         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( 0, -r), sp.z - sBias);
                float mn         = min(c0, min(min(c1, c2), min(c3, c4)));
                float mx         = max(c0, max(max(c1, c2), max(c3, c4)));
                if (mx > 0.001) {
                    bits |= 1u;
                }
                if (mn < 0.999) {
                    bits |= 2u;
                }
#if RU_HAS_TRANS_SLOT
                if ((g_flags & 1u) != 0u) {
                    float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, sp.xy, 0.0).a;
                    if (transA > 0.001) {
                        bits |= 3u;
                    }
                }
#endif
            }
        }
        if (bits != 0u) {
            InterlockedOr(gs_bits[subIdx], bits);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (validTile && subGtid.x == 0u && subGtid.y == 0u) {
        uint b = gs_bits[subIdx];
        if ((b & 8u) == 0u) {
            u_tileOut[tileCoord] = 3u;
        } else {
            uint visBits = b & 3u;
            bool isCore  = ((b & 4u) == 0u);
            if (visBits == 1u) {
                u_tileOut[tileCoord] = isCore ? 4u : 1u;
            } else if (visBits == 2u) {
                u_tileOut[tileCoord] = isCore ? 5u : 0u;
            } else {
                u_tileOut[tileCoord] = 2u;
            }
        }
    }
}

[numthreads(8, 8, 1)]
void CS_DilateTile3x3_Core(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID) {
    if (gtid.x == 0u && gtid.y == 0u) {
        gs_penCount = 0u;
        gs_solCount = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    uint w, h;
    g_tileTex.GetDimensions(w, h);
    bool inBounds = (dtid.x < w && dtid.y < h);
    bool isPen    = false;
    bool isSol    = false;
    uint localOff = 0u;

    if (inBounds) {
        uint c     = g_tileTex.Load(int3(dtid.xy, 0));
        uint outSt = 2u;
        if (c != 2u) {
            uint baseKind    = (c == 4u) ? 1u : (c == 5u) ? 0u : c;
            bool anyDiffVis  = false;
            bool allCoreSame = (c == 4u || c == 5u);
            bool anyInside   = (c != 3u);
            int2 tMax        = int2((int)w - 1, (int)h - 1);
            [unroll] for (int dy = -1; dy <= 1; ++dy) {
                [unroll] for (int dx = -1; dx <= 1; ++dx) {
                    int2 p     = clamp(int2(dtid.xy) + int2(dx, dy), int2(0, 0), tMax);
                    uint s     = g_tileTex.Load(int3(p, 0));
                    if (s != 3u) {
                        anyInside = true;
                    }
                    if (s != c) {
                        allCoreSame = false;
                    }
                    uint sKind = (s == 4u) ? 1u : (s == 5u) ? 0u : s;
                    if (sKind != 3u && baseKind != 3u && sKind != baseKind) {
                        anyDiffVis = true;
                    }
                    if (s == 2u) {
                        anyDiffVis = true;
                    }
                }
            }
            if (!anyInside) {
                outSt = 3u;
            } else if (baseKind == 3u || anyDiffVis) {
                outSt = 2u;
            } else if (allCoreSame) {
                outSt = c;
            } else {
                outSt = baseKind;
            }
        }
        u_tileOut[dtid.xy] = outSt;

        isPen = (outSt == 2u);
        isSol = (outSt != 2u && outSt != 3u);
        if (isPen) {
            InterlockedAdd(gs_penCount, 1u, localOff);
        } else if (isSol) {
            InterlockedAdd(gs_solCount, 1u, localOff);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0u && gtid.y == 0u) {
        if (gs_penCount > 0u) {
            InterlockedAdd(u_indirectArgs[0], gs_penCount, gs_penBase);
        }
        if (gs_solCount > 0u) {
            InterlockedAdd(u_indirectArgs[3], gs_solCount, gs_solBase);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (inBounds) {
        uint packed = (dtid.x & 0xFFFFu) | ((dtid.y & 0xFFFFu) << 16u);
        if (isPen) {
            u_penumbraTiles[gs_penBase + localOff] = packed;
        } else if (isSol) {
            u_solidTiles[gs_solBase + localOff] = packed;
        }
    }
}
)HLSL";

constexpr char kPcssSolidBorderCsHlsl[] = R"HLSL(
StructuredBuffer<uint>    g_tileList : register(t6);
RWTexture2D<unorm float2> u_halfOutA : register(u0);
RWTexture2D<unorm float2> u_halfOutB : register(u1);
RWTexture2D<float>        u_halfDOut : register(u2);

[numthreads(32, 1, 1)]
void CS_C0_SolidBorder(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint tid = gtid.x;
    if (tid >= 28u) {
        return;
    }

    uint  packed    = g_tileList[gid.x];
    uint2 tileCoord = uint2(packed & 0xFFFFu, packed >> 16u);
    uint  lx, ly;
    if (tid < 8u) {
        lx = tid;
        ly = 0u;
    } else if (tid < 16u) {
        lx = tid - 8u;
        ly = 7u;
    } else if (tid < 22u) {
        lx = 0u;
        ly = tid - 15u;
    } else {
        lx = 7u;
        ly = tid - 21u;
    }

    uint2 halfPx = tileCoord * 8u + uint2(lx, ly);
    uint  hw, hh;
    u_halfOutA.GetDimensions(hw, hh);
    if (halfPx.x >= hw || halfPx.y >= hh) {
        return;
    }

    uint  st   = g_tileTex.Load(int3(tileCoord, 0));
    float v    = (st == 1u || st == 4u) ? 1.0 : 0.0;
    u_halfOutA[halfPx] = float2(v, 0.0);
    u_halfOutB[halfPx] = float2(v, 0.0);

    uint   dw, dh;
    g_depthTexture.GetDimensions(dw, dh);
    uint2  fullPx = min(halfPx * 2u, uint2(dw - 1u, dh - 1u));
    float  zB     = g_depthTexture.Load(int3(fullPx, 0)).r;
    float2 uvB    = (float2(fullPx) + 0.5) * g_invScreenSize;
    float4 rw4B   = mul(g_invViewProjMatrix, float4(uvB * float2(2.0, -2.0) + float2(-1.0, 1.0), zB, 1.0));
    u_halfDOut[halfPx] = (zB >= 0.999999) ? 65000.0 : min(length(rw4B.xyz * rcp(rw4B.w)), 65000.0);
}
)HLSL";

constexpr char kPcssHalfCsHlsl[] = R"HLSL(
StructuredBuffer<uint>    g_tileList : register(t6);
RWTexture2D<unorm float2> u_halfOut  : register(u0);
RWTexture2D<float>        u_halfDOut : register(u1);

groupshared float  gs_z[10][10];
groupshared float2 gs_hv[10][10];
groupshared float  gs_hd[10][10];

[numthreads(8, 8, 1)]
void CS_C0_HalfPcss(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint  packed    = g_tileList[gid.x];
    uint2 tileCoord = uint2(packed & 0xFFFFu, packed >> 16u);
    uint2 halfPx    = tileCoord * 8u + gtid.xy;
    uint  hw, hh;
    u_halfOut.GetDimensions(hw, hh);
    uint  dw, dh;
    g_depthTexture.GetDimensions(dw, dh);
    uint2 fullPx = min(halfPx * 2u, uint2(dw - 1u, dh - 1u));

    int2 fullBase = int2(tileCoord * 16u);
    int2 dMax     = int2((int)dw - 1, (int)dh - 1);
    uint lid      = gtid.y * 8u + gtid.x;
    for (uint k = lid; k < 100u; k += 64u) {
        uint ly = k / 10u;
        uint lx = k - ly * 10u;
        int2 fp = clamp(fullBase + (int2((int)lx, (int)ly) - int2(1, 1)) * 2, int2(0, 0), dMax);
        gs_z[ly][lx] = g_depthTexture.Load(int3(fp, 0)).r;
    }
    GroupMemoryBarrierWithGroupSync();
    if (halfPx.x >= hw || halfPx.y >= hh) {
        return;
    }

    uint  lx   = gtid.x + 1u;
    uint  ly   = gtid.y + 1u;
    float zNdc = gs_z[ly][lx];
    if (zNdc >= 0.999999) {
        u_halfOut[halfPx]  = float2(1.0, 0.0);
        u_halfDOut[halfPx] = 65000.0;
        return;
    }

    float2 screenUv = (float2(fullPx) + 0.5) * g_invScreenSize;
    float4 relW4    = mul(g_invViewProjMatrix, float4(screenUv * float2(2.0, -2.0) + float2(-1.0, 1.0), zNdc, 1.0));
    float3 relWorld = relW4.xyz * rcp(relW4.w);
    u_halfDOut[halfPx] = min(length(relWorld), 65000.0);

    float3 spRaw = mul(g_shadowmapTransform, float4(relWorld, 1.0)).xyz;
    if (any(spRaw <= 0.0) || any(spRaw >= 1.0)) {
        u_halfOut[halfPx] = float2(1.0, 0.0);
        return;
    }

    float zL = gs_z[ly][lx - 1u];
    float zR = gs_z[ly][lx + 1u];
    float zU = gs_z[ly - 1u][lx];
    float zD = gs_z[ly + 1u][lx];
    bool useR = abs(zR - zNdc) < abs(zNdc - zL);
    bool useD = abs(zD - zNdc) < abs(zNdc - zU);
    float4 col0 = float4(g_invViewProjMatrix._m00, g_invViewProjMatrix._m10, g_invViewProjMatrix._m20, g_invViewProjMatrix._m30);
    float4 col1 = float4(g_invViewProjMatrix._m01, g_invViewProjMatrix._m11, g_invViewProjMatrix._m21, g_invViewProjMatrix._m31);
    float4 col2 = float4(g_invViewProjMatrix._m02, g_invViewProjMatrix._m12, g_invViewProjMatrix._m22, g_invViewProjMatrix._m32);
    float  sX   = useR ? 1.0 : -1.0;
    float4 w4X  = relW4 + col0 * (sX * 4.0 * g_invScreenSize.x) + col2 * ((useR ? zR : zL) - zNdc);
    float3 dPdx = (w4X.xyz * rcp(w4X.w) - relWorld) * sX;
    float  sY   = useD ? 1.0 : -1.0;
    float4 w4Y  = relW4 + col1 * (-sY * 4.0 * g_invScreenSize.y) + col2 * ((useD ? zD : zU) - zNdc);
    float3 dPdy = (w4Y.xyz * rcp(w4Y.w) - relWorld) * sY;
    float3 geoN;
    float2 dz_duv;
    float  sinTheta;
    PlaneFromDerivs(relWorld, dPdx, dPdy, geoN, dz_duv, sinTheta);

    float  shadowRes       = max((float)g_shadowmapDimensions.x, 1.0);
    float  invRes          = rcp(shadowRes);
    float  texelWorld      = g_shadowBoxSize.x * invRes;
    float  invBoxZ         = rcp(max(g_shadowBoxSize.z, 1.0));
    float  maxFPx          = GetEffectiveMaxFilterPx(shadowRes);
    float3 sp              = mul(g_shadowmapTransform, float4(relWorld + geoN * ((0.55 * texelWorld) * sinTheta), 1.0)).xyz;
    float  slopeBiasZ      = (0.30 * texelWorld * sinTheta + 0.15 * texelWorld) * invBoxZ;
    float  phi             = TemporalIgnPhase(float2(halfPx)) * 6.28318530718;
    float  sPhi, cPhi;
    sincos(phi, sPhi, cPhi);

    float  searchPx        = (g_maxBlockerDistM * g_tanHalfSunAngle) * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0)));
    float  clampedSearchPx = min(searchPx, maxFPx);
    float2 searchUv        = clampedSearchPx * invRes;
    float  blockerEps      = (0.85 * texelWorld + 0.65 * texelWorld * sinTheta) * invBoxZ;

    float2 bRotX      = float2(cPhi, sPhi) * searchUv;
    float2 bRotY      = float2(-sPhi, cPhi) * searchUv;
    float2 bDz        = float2(dot(bRotX, dz_duv), dot(bRotY, dz_duv));
    float  spZBlocker = sp.z - blockerEps;

    float blockerSum = 0.0;
    int   blockerCnt = 0;
#if RU_TEMPORAL_TAA
    [unroll] for (int b = 0; b < 10; ++b) {
        float2 k   = kBlocker10[b];
        float2 off = k.x * bRotX + k.y * bRotY;
        float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
        bool   hit = (zS < spZBlocker + min(dot(k, bDz), 0.0));
        blockerSum += hit ? zS : 0.0;
        blockerCnt += hit ? 1 : 0;
    }
    if (blockerCnt == 0) {
        u_halfOut[halfPx] = float2(1.0, 0.0);
        return;
    }

    float avgB     = blockerSum * rcp((float)blockerCnt);
    float filterPx = clamp(max(0.0, (sp.z - avgB) * g_shadowBoxSize.z) * g_tanHalfSunAngle * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0))), g_minFilterPx, maxFPx);
    float normF    = saturate(filterPx * rcp(maxFPx));
    if (blockerCnt == 10 && filterPx <= clampedSearchPx * 0.72) {
        u_halfOut[halfPx] = float2(0.0, normF);
        return;
    }

    float2 filterUv = filterPx * invRes;
    float2 fRotX    = float2(cPhi, sPhi) * filterUv;
    float2 fRotY    = float2(-sPhi, cPhi) * filterUv;
    float2 fDz      = float2(dot(fRotX, dz_duv), dot(fRotY, dz_duv));
    float  spZPcf   = sp.z - slopeBiasZ;
    float  acc      = 0.0;
    [unroll] for (int p = 0; p < 14; ++p) {
        float2 k   = kVogel14[p];
        float2 off = k.x * fRotX + k.y * fRotY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, spZPcf + min(dot(k, fDz), 0.0));
    }
    u_halfOut[halfPx] = float2(acc * (1.0 / 14.0), normF);
#else
    [unroll] for (int b = 0; b < 16; ++b) {
        float2 k   = kBlocker16[b];
        float2 off = k.x * bRotX + k.y * bRotY;
        float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
        bool   hit = (zS < spZBlocker + min(dot(k, bDz), 0.0));
        blockerSum += hit ? zS : 0.0;
        blockerCnt += hit ? 1 : 0;
    }
    if (blockerCnt == 0) {
        u_halfOut[halfPx] = float2(1.0, 0.0);
        return;
    }

    float avgB     = blockerSum * rcp((float)blockerCnt);
    float filterPx = clamp(max(0.0, (sp.z - avgB) * g_shadowBoxSize.z) * g_tanHalfSunAngle * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0))), g_minFilterPx, maxFPx);
    float normF    = saturate(filterPx * rcp(maxFPx));
    if (blockerCnt == 16 && filterPx <= clampedSearchPx * 0.72) {
        u_halfOut[halfPx] = float2(0.0, normF);
        return;
    }

    float2 filterUv = filterPx * invRes;
    float2 fRotX    = float2(cPhi, sPhi) * filterUv;
    float2 fRotY    = float2(-sPhi, cPhi) * filterUv;
    float2 fDz      = float2(dot(fRotX, dz_duv), dot(fRotY, dz_duv));
    float  spZPcf   = sp.z - slopeBiasZ;
    float  acc      = 0.0;
    [unroll] for (int p = 0; p < 24; ++p) {
        float2 k   = kVogel24[p];
        float2 off = k.x * fRotX + k.y * fRotY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, spZPcf + min(dot(k, fDz), 0.0));
    }
    u_halfOut[halfPx] = float2(acc * (1.0 / 24.0), normF);
#endif
}

[numthreads(8, 8, 1)]
void CS_C0_HalfBilateral(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint  packed    = g_tileList[gid.x];
    uint2 tileCoord = uint2(packed & 0xFFFFu, packed >> 16u);
    uint2 hp        = tileCoord * 8u + gtid.xy;
    uint  hw, hh;
    g_halfShadowTex.GetDimensions(hw, hh);

    int2 base = int2(tileCoord * 8u);
    uint lid  = gtid.y * 8u + gtid.x;
    if (lid < 25u) {
        uint   qy       = lid / 5u;
        uint   qx       = lid - qy * 5u;
        int2   p00      = base + int2((int)qx * 2 - 1, (int)qy * 2 - 1);
        float2 gatherUv = (float2(p00) + 1.0) * rcp(float2(hw, hh));
        float4 vr       = g_halfShadowTex.GatherRed(g_pointClampSampler, gatherUv);
        float4 vg       = g_halfShadowTex.GatherGreen(g_pointClampSampler, gatherUv);
        float4 dd       = g_halfLinDistTex.GatherRed(g_pointClampSampler, gatherUv);
        uint   lx0      = qx * 2u;
        uint   ly0      = qy * 2u;
        gs_hv[ly0][lx0]           = float2(vr.w, vg.w);
        gs_hv[ly0][lx0 + 1u]      = float2(vr.z, vg.z);
        gs_hv[ly0 + 1u][lx0]      = float2(vr.x, vg.x);
        gs_hv[ly0 + 1u][lx0 + 1u] = float2(vr.y, vg.y);
        gs_hd[ly0][lx0]           = dd.w;
        gs_hd[ly0][lx0 + 1u]      = dd.z;
        gs_hd[ly0 + 1u][lx0]      = dd.x;
        gs_hd[ly0 + 1u][lx0 + 1u] = dd.y;
    }
    GroupMemoryBarrierWithGroupSync();
    if (hp.x >= hw || hp.y >= hh) {
        return;
    }

    uint   lx        = gtid.x + 1u;
    uint   ly        = gtid.y + 1u;
    float2 cVal      = gs_hv[ly][lx];
    float  maxFPx    = GetEffectiveMaxFilterPx(max((float)g_shadowmapDimensions.x, 1.0));
    float  filterPx  = cVal.y * maxFPx;
    float  dC        = gs_hd[ly][lx];
#if RU_TEMPORAL_TAA
    float  invDRange = rcp(max(dC * 0.012, 0.020));
    float  minSoftPx = 1.75;
    float  crossWeight = 0.18;
#else
    float  invDRange = rcp(max(dC * 0.015, 0.025));
    float  minSoftPx = 1.35;
    float  crossWeight = 0.30;
#endif

    // Prevent isolated blockerCnt==0 misses (vis=1, filterPx=0) inside soft foliage from skipping denoise
    // and leaving bright white 2x2 stipple dots on curved fenders/roofs.
    float effFilterPx = filterPx;
    if (filterPx <= minSoftPx && cVal.x > 0.99) {
        float nF = 0.0;
        if (abs(gs_hd[ly][lx - 1u] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly][lx - 1u].y);
        if (abs(gs_hd[ly][lx + 1u] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly][lx + 1u].y);
        if (abs(gs_hd[ly - 1u][lx] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly - 1u][lx].y);
        if (abs(gs_hd[ly + 1u][lx] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly + 1u][lx].y);
        effFilterPx = max(effFilterPx, nF * maxFPx);
    }

    if (effFilterPx <= minSoftPx) {
        u_halfOut[hp] = cVal;
        return;
    }

    // Crisp 5-tap axial cross bilateral with tight squared depth rejection:
    // eliminates 6x6 diagonal box blotchiness while preserving taillight, exhaust, and fine leaf detail.
    float softBlend = saturate((effFilterPx - minSoftPx) * 0.5);
    float wSum      = 1.0;
    float vSum      = cVal.x;
    float fSum      = cVal.y;

    static const int2 kCross4[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll] for (int i = 0; i < 4; ++i) {
        float  dn = gs_hd[ly + kCross4[i].y][lx + kCross4[i].x];
        float2 nv = gs_hv[ly + kCross4[i].y][lx + kCross4[i].x];
        float  dW = saturate(1.0 - abs(dn - dC) * invDRange);
        float  w  = crossWeight * (dW * dW) * softBlend;
        vSum += nv.x * w;
        fSum += nv.y * w;
        wSum += w;
    }
    u_halfOut[hp] = float2(vSum * rcp(wSum), fSum * rcp(wSum));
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
std::atomic<bool>             g_flushStateVerified{false};
std::atomic<uint32_t>         g_activeHookCalls{0};
std::atomic<int>              g_lastLoggedState{-1}; // -1=init, 0=stock, 1=pcss_tiered, 2=pcss_fallback

SRWLOCK             g_d3dLock           = SRWLOCK_INIT;
bool                g_compileFailed     = false;
bool                g_pcssCompileFailed = false;
const ID3D11Device* g_failedDevice      = nullptr;

struct ShadowD3dState {
    ID3D11Device* device = nullptr;

    // Indexed by [transEnable ? 1 : 0] (and [temporalTaa ? 1 : 0] where temporal-coupled)
    ID3D11PixelShader*   psFastC3[2]{};
    ID3D11PixelShader*   psFastC2[2][2]{};
    ID3D11PixelShader*   psFastC1[2][2]{};
    ID3D11PixelShader*   psReconstruct[2][2]{};
    ID3D11PixelShader*   psStockFast[2]{};
    ID3D11ComputeShader* csClassify[2]{};
    ID3D11ComputeShader* csHalfPcss[2][2]{};

    // Trans-independent compute shaders
    ID3D11ComputeShader* csDilate       = nullptr;
    ID3D11ComputeShader* csSolidBorder  = nullptr;
    ID3D11ComputeShader* csHalfBilat[2]{};

    ID3D11Buffer*       cbParams   = nullptr;
    ID3D11SamplerState* pointClamp = nullptr;

    // Resolution-matched Cascade 0 intermediate buffers (resized lazily on render-scale/resolution change)
    uint32_t targetW = 0u;
    uint32_t targetH = 0u;
    uint32_t tileW   = 0u;
    uint32_t tileH   = 0u;

    ID3D11Texture2D*           tileTexA = nullptr;
    ID3D11ShaderResourceView*  tileSrvA = nullptr;
    ID3D11UnorderedAccessView* tileUavA = nullptr;
    ID3D11Texture2D*           tileTexB = nullptr;
    ID3D11ShaderResourceView*  tileSrvB = nullptr;
    ID3D11UnorderedAccessView* tileUavB = nullptr;

    ID3D11Texture2D*           halfTexA = nullptr;
    ID3D11ShaderResourceView*  halfSrvA = nullptr;
    ID3D11UnorderedAccessView* halfUavA = nullptr;
    ID3D11Texture2D*           halfTexB = nullptr;
    ID3D11ShaderResourceView*  halfSrvB = nullptr;
    ID3D11UnorderedAccessView* halfUavB = nullptr;

    ID3D11Texture2D*           halfDTex = nullptr;
    ID3D11ShaderResourceView*  halfDSrv = nullptr;
    ID3D11UnorderedAccessView* halfDUav = nullptr;

    ID3D11Buffer*              penumbraTileBuf     = nullptr;
    ID3D11ShaderResourceView*  penumbraTileSrv     = nullptr;
    ID3D11UnorderedAccessView* penumbraTileUav     = nullptr;
    ID3D11Buffer*              solidTileBuf        = nullptr;
    ID3D11ShaderResourceView*  solidTileSrv        = nullptr;
    ID3D11UnorderedAccessView* solidTileUav        = nullptr;
    ID3D11Buffer*              indirectArgsBuf     = nullptr;
    ID3D11UnorderedAccessView* indirectArgsUav     = nullptr;
    ID3D11Buffer*              indirectArgsInitBuf = nullptr;
};

ShadowD3dState g_d3d{};

struct ShadowD3dSnapshot {
    ID3D11PixelShader*         ps                  = nullptr;
    ID3D11PixelShader*         psFallbackC1        = nullptr;
    ID3D11ComputeShader*       csClassify          = nullptr;
    ID3D11ComputeShader*       csDilate            = nullptr;
    ID3D11ComputeShader*       csSolidBorder       = nullptr;
    ID3D11ComputeShader*       csHalfPcss          = nullptr;
    ID3D11ComputeShader*       csHalfBilat         = nullptr;
    ID3D11Buffer*              cbParams            = nullptr;
    ID3D11SamplerState*        pointClamp          = nullptr;
    ID3D11ShaderResourceView*  tileSrvA            = nullptr;
    ID3D11UnorderedAccessView* tileUavA            = nullptr;
    ID3D11ShaderResourceView*  tileSrvB            = nullptr;
    ID3D11UnorderedAccessView* tileUavB            = nullptr;
    ID3D11ShaderResourceView*  halfSrvA            = nullptr;
    ID3D11UnorderedAccessView* halfUavA            = nullptr;
    ID3D11ShaderResourceView*  halfSrvB            = nullptr;
    ID3D11UnorderedAccessView* halfUavB            = nullptr;
    ID3D11ShaderResourceView*  halfDSrv            = nullptr;
    ID3D11UnorderedAccessView* halfDUav            = nullptr;
    ID3D11ShaderResourceView*  penumbraTileSrv     = nullptr;
    ID3D11UnorderedAccessView* penumbraTileUav     = nullptr;
    ID3D11ShaderResourceView*  solidTileSrv        = nullptr;
    ID3D11UnorderedAccessView* solidTileUav        = nullptr;
    ID3D11Buffer*              indirectArgsBuf     = nullptr;
    ID3D11UnorderedAccessView* indirectArgsUav     = nullptr;
    ID3D11Buffer*              indirectArgsInitBuf = nullptr;
    uint32_t                   tileW               = 0u;
    uint32_t                   tileH               = 0u;
    bool                       hasC0Targets        = false;

    void Release() noexcept {
        SafeRelease(indirectArgsInitBuf);
        SafeRelease(indirectArgsUav);
        SafeRelease(indirectArgsBuf);
        SafeRelease(solidTileUav);
        SafeRelease(solidTileSrv);
        SafeRelease(penumbraTileUav);
        SafeRelease(penumbraTileSrv);
        SafeRelease(halfDUav);
        SafeRelease(halfDSrv);
        SafeRelease(halfUavB);
        SafeRelease(halfSrvB);
        SafeRelease(halfUavA);
        SafeRelease(halfSrvA);
        SafeRelease(tileUavB);
        SafeRelease(tileSrvB);
        SafeRelease(tileUavA);
        SafeRelease(tileSrvA);
        SafeRelease(pointClamp);
        SafeRelease(cbParams);
        SafeRelease(csHalfBilat);
        SafeRelease(csHalfPcss);
        SafeRelease(csSolidBorder);
        SafeRelease(csDilate);
        SafeRelease(csClassify);
        SafeRelease(psFallbackC1);
        SafeRelease(ps);
        tileW        = 0u;
        tileH        = 0u;
        hasC0Targets = false;
    }
};

void ReleaseIntermediateTargetsLocked() noexcept {
    SafeRelease(g_d3d.indirectArgsInitBuf);
    SafeRelease(g_d3d.indirectArgsUav);
    SafeRelease(g_d3d.indirectArgsBuf);
    SafeRelease(g_d3d.solidTileUav);
    SafeRelease(g_d3d.solidTileSrv);
    SafeRelease(g_d3d.solidTileBuf);
    SafeRelease(g_d3d.penumbraTileUav);
    SafeRelease(g_d3d.penumbraTileSrv);
    SafeRelease(g_d3d.penumbraTileBuf);
    SafeRelease(g_d3d.halfDUav);
    SafeRelease(g_d3d.halfDSrv);
    SafeRelease(g_d3d.halfDTex);
    SafeRelease(g_d3d.halfUavB);
    SafeRelease(g_d3d.halfSrvB);
    SafeRelease(g_d3d.halfTexB);
    SafeRelease(g_d3d.halfUavA);
    SafeRelease(g_d3d.halfSrvA);
    SafeRelease(g_d3d.halfTexA);
    SafeRelease(g_d3d.tileUavB);
    SafeRelease(g_d3d.tileSrvB);
    SafeRelease(g_d3d.tileTexB);
    SafeRelease(g_d3d.tileUavA);
    SafeRelease(g_d3d.tileSrvA);
    SafeRelease(g_d3d.tileTexA);
    g_d3d.targetW = 0u;
    g_d3d.targetH = 0u;
    g_d3d.tileW   = 0u;
    g_d3d.tileH   = 0u;
}

void ReleasePcssShadersLocked() noexcept {
    ReleaseIntermediateTargetsLocked();
    SafeRelease(g_d3d.csHalfBilat[0]);
    SafeRelease(g_d3d.csHalfBilat[1]);
    SafeRelease(g_d3d.csSolidBorder);
    SafeRelease(g_d3d.csDilate);
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            SafeRelease(g_d3d.csHalfPcss[i][j]);
            SafeRelease(g_d3d.psReconstruct[i][j]);
            SafeRelease(g_d3d.psFastC1[i][j]);
            SafeRelease(g_d3d.psFastC2[i][j]);
        }
        SafeRelease(g_d3d.csClassify[i]);
        SafeRelease(g_d3d.psFastC3[i]);
    }
}

void ReleaseAllD3dResourcesLocked() noexcept {
    ReleasePcssShadersLocked();
    SafeRelease(g_d3d.pointClamp);
    SafeRelease(g_d3d.cbParams);
    for (int i = 0; i < 2; ++i) {
        SafeRelease(g_d3d.psStockFast[i]);
    }
    SafeRelease(g_d3d.device);
}

bool CreateRwTextureLocked(
    ID3D11Device* dev,
    uint32_t w,
    uint32_t h,
    DXGI_FORMAT fmt,
    ID3D11Texture2D*& outTex,
    ID3D11ShaderResourceView*& outSrv,
    ID3D11UnorderedAccessView*& outUav) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = w;
    td.Height           = h;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) || !outTex) {
        return false;
    }
    if (FAILED(dev->CreateShaderResourceView(outTex, nullptr, &outSrv)) || !outSrv) {
        return false;
    }
    if (FAILED(dev->CreateUnorderedAccessView(outTex, nullptr, &outUav)) || !outUav) {
        return false;
    }
    return true;
}

bool CreateStructuredUintBufferLocked(
    ID3D11Device* dev,
    uint32_t elemCount,
    ID3D11Buffer*& outBuf,
    ID3D11ShaderResourceView*& outSrv,
    ID3D11UnorderedAccessView*& outUav) noexcept {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth           = elemCount * sizeof(uint32_t);
    bd.Usage               = D3D11_USAGE_DEFAULT;
    bd.BindFlags           = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(uint32_t);
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &outBuf)) || !outBuf) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format              = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension       = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0u;
    sd.Buffer.NumElements  = elemCount;
    if (FAILED(dev->CreateShaderResourceView(outBuf, &sd, &outSrv)) || !outSrv) {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format              = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.FirstElement = 0u;
    ud.Buffer.NumElements  = elemCount;
    if (FAILED(dev->CreateUnorderedAccessView(outBuf, &ud, &outUav)) || !outUav) {
        return false;
    }
    return true;
}

bool CreateIndirectArgsBuffersLocked(
    ID3D11Device* dev,
    ID3D11Buffer*& outBuf,
    ID3D11UnorderedAccessView*& outUav,
    ID3D11Buffer*& outInitBuf) noexcept {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 6u * sizeof(uint32_t);
    bd.Usage     = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &outBuf)) || !outBuf) {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format              = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.FirstElement = 0u;
    ud.Buffer.NumElements  = 6u;
    if (FAILED(dev->CreateUnorderedAccessView(outBuf, &ud, &outUav)) || !outUav) {
        return false;
    }

    static constexpr uint32_t kInitArgs[6] = { 0u, 1u, 1u, 0u, 1u, 1u };
    D3D11_BUFFER_DESC initBd{};
    initBd.ByteWidth = sizeof(kInitArgs);
    initBd.Usage     = D3D11_USAGE_DEFAULT;
    initBd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = kInitArgs;
    return SUCCEEDED(dev->CreateBuffer(&initBd, &initData, &outInitBuf)) && outInitBuf != nullptr;
}

bool EnsureIntermediateTargetsLocked(ID3D11Device* dev, uint32_t w, uint32_t h) noexcept {
    if (w < kMinTargetDim || h < kMinTargetDim || w > kMaxTargetDim || h > kMaxTargetDim) {
        return false;
    }
    if (g_d3d.targetW == w && g_d3d.targetH == h && g_d3d.tileSrvB != nullptr && g_d3d.halfSrvB != nullptr &&
        g_d3d.halfDSrv != nullptr && g_d3d.penumbraTileSrv != nullptr && g_d3d.solidTileSrv != nullptr &&
        g_d3d.indirectArgsUav != nullptr && g_d3d.indirectArgsInitBuf != nullptr) {
        return true;
    }

    ReleaseIntermediateTargetsLocked();

    const uint32_t tileW = (w + 15u) / 16u;
    const uint32_t tileH = (h + 15u) / 16u;
    const uint32_t halfW = (w + 1u) / 2u;
    const uint32_t halfH = (h + 1u) / 2u;
    const uint32_t maxTiles = tileW * tileH;

    const bool ok =
        CreateRwTextureLocked(dev, tileW, tileH, DXGI_FORMAT_R8_UINT, g_d3d.tileTexA, g_d3d.tileSrvA, g_d3d.tileUavA) &&
        CreateRwTextureLocked(dev, tileW, tileH, DXGI_FORMAT_R8_UINT, g_d3d.tileTexB, g_d3d.tileSrvB, g_d3d.tileUavB) &&
        CreateRwTextureLocked(dev, halfW, halfH, DXGI_FORMAT_R8G8_UNORM, g_d3d.halfTexA, g_d3d.halfSrvA, g_d3d.halfUavA) &&
        CreateRwTextureLocked(dev, halfW, halfH, DXGI_FORMAT_R8G8_UNORM, g_d3d.halfTexB, g_d3d.halfSrvB, g_d3d.halfUavB) &&
        CreateRwTextureLocked(dev, halfW, halfH, DXGI_FORMAT_R16_FLOAT, g_d3d.halfDTex, g_d3d.halfDSrv, g_d3d.halfDUav) &&
        CreateStructuredUintBufferLocked(dev, maxTiles, g_d3d.penumbraTileBuf, g_d3d.penumbraTileSrv, g_d3d.penumbraTileUav) &&
        CreateStructuredUintBufferLocked(dev, maxTiles, g_d3d.solidTileBuf, g_d3d.solidTileSrv, g_d3d.solidTileUav) &&
        CreateIndirectArgsBuffersLocked(dev, g_d3d.indirectArgsBuf, g_d3d.indirectArgsUav, g_d3d.indirectArgsInitBuf);

    if (!ok) {
        ReleaseIntermediateTargetsLocked();
        log::Warn("UnleashedShadows: failed to allocate C0 intermediate targets (%ux%u); using C1 fallback.", w, h);
        return false;
    }

    g_d3d.targetW = w;
    g_d3d.targetH = h;
    g_d3d.tileW   = tileW;
    g_d3d.tileH   = tileH;
    return true;
}

bool CompileShadowShaderLocked(
    const char* src,
    size_t srcLen,
    const char* entry,
    const char* target,
    bool hasTransSlot,
    bool temporalTaa,
    ID3DBlob*& outBlob) noexcept {
    const D3D_SHADER_MACRO defines[3] = {
        {"RU_HAS_TRANS_SLOT", hasTransSlot ? "1" : "0"},
        {"RU_TEMPORAL_TAA", temporalTaa ? "1" : "0"},
        {nullptr, nullptr},
    };
    return CompileHlslShader("UnleashedShadows", src, srcLen, entry, entry, target, outBlob, defines);
}

bool CreatePSLocked(
    ID3D11Device* dev,
    const std::string& src,
    const char* entry,
    bool hasTransSlot,
    bool temporalTaa,
    ID3D11PixelShader*& outPs) noexcept {
    ID3DBlob* blob = nullptr;
    if (!CompileShadowShaderLocked(src.data(), src.size(), entry, "ps_5_0", hasTransSlot, temporalTaa, blob)) {
        return false;
    }
    const HRESULT hr = dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outPs);
    SafeRelease(blob);
    return SUCCEEDED(hr) && outPs != nullptr;
}

bool CreateCSLocked(
    ID3D11Device* dev,
    const std::string& src,
    const char* entry,
    bool hasTransSlot,
    bool temporalTaa,
    ID3D11ComputeShader*& outCs) noexcept {
    ID3DBlob* blob = nullptr;
    if (!CompileShadowShaderLocked(src.data(), src.size(), entry, "cs_5_0", hasTransSlot, temporalTaa, blob)) {
        return false;
    }
    const HRESULT hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outCs);
    SafeRelease(blob);
    return SUCCEEDED(hr) && outCs != nullptr;
}

void PrecompileShadowShaderAsync(
    const char* src,
    size_t srcLen,
    const char* entry,
    const char* target,
    bool hasTransSlot,
    bool temporalTaa,
    bool highPriority) noexcept {
    const D3D_SHADER_MACRO defines[3] = {
        {"RU_HAS_TRANS_SLOT", hasTransSlot ? "1" : "0"},
        {"RU_TEMPORAL_TAA", temporalTaa ? "1" : "0"},
        {nullptr, nullptr},
    };
    PrecompileHlslShaderAsync("UnleashedShadows", src, srcLen, entry, entry, target, defines,
                              kD3dCompileOptLevel3, highPriority);
}

void PrecompileStockShadowShadersAsync() noexcept {
    for (int t = 0; t < 2; ++t) {
        PrecompileShadowShaderAsync(
            kStockTentFastHlsl, sizeof(kStockTentFastHlsl) - 1,
            "PS_StockTentFast", "ps_5_0", t != 0, false, /*highPriority=*/true);
    }
}

void PrecompilePcssShadowShadersAsync() noexcept {
    std::string psSrc;
    psSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssPixelShadersHlsl));
    psSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    psSrc.append(kPcssPixelShadersHlsl, sizeof(kPcssPixelShadersHlsl) - 1);

    std::string tileCsSrc;
    tileCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssTileCsHlsl));
    tileCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    tileCsSrc.append(kPcssTileCsHlsl, sizeof(kPcssTileCsHlsl) - 1);

    std::string halfCsSrc;
    halfCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssHalfCsHlsl));
    halfCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    halfCsSrc.append(kPcssHalfCsHlsl, sizeof(kPcssHalfCsHlsl) - 1);

    for (int t = 0; t < 2; ++t) {
        const bool hasTrans = (t != 0);
        PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_FastC3_1Tap", "ps_5_0", hasTrans, false, true);
        PrecompileShadowShaderAsync(tileCsSrc.data(), tileCsSrc.size(), "CS_ClassifyQtr5_Core", "cs_5_0", hasTrans, false, true);
        for (int tm = 0; tm < 2; ++tm) {
            const bool temporalTaa = (tm != 0);
            PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_FastC2_4Tap", "ps_5_0", hasTrans, temporalTaa, true);
            PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_FastC1_GatePcss", "ps_5_0", hasTrans, temporalTaa, true);
            PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_C0_Reconstruct", "ps_5_0", hasTrans, temporalTaa, true);
            PrecompileShadowShaderAsync(halfCsSrc.data(), halfCsSrc.size(), "CS_C0_HalfPcss", "cs_5_0", hasTrans, temporalTaa, true);
        }
    }
    PrecompileShadowShaderAsync(tileCsSrc.data(), tileCsSrc.size(), "CS_DilateTile3x3_Core", "cs_5_0", false, false, true);
    std::string borderCsSrc;
    borderCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssSolidBorderCsHlsl));
    borderCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    borderCsSrc.append(kPcssSolidBorderCsHlsl, sizeof(kPcssSolidBorderCsHlsl) - 1);
    PrecompileShadowShaderAsync(borderCsSrc.data(), borderCsSrc.size(), "CS_C0_SolidBorder", "cs_5_0", false, false, true);
    PrecompileShadowShaderAsync(halfCsSrc.data(), halfCsSrc.size(), "CS_C0_HalfBilateral", "cs_5_0", false, false, true);
    PrecompileShadowShaderAsync(halfCsSrc.data(), halfCsSrc.size(), "CS_C0_HalfBilateral", "cs_5_0", false, true, true);
}

bool InitializeCoreShadersLocked(ID3D11Device* dev) noexcept {
    const std::string stockSrc(kStockTentFastHlsl, sizeof(kStockTentFastHlsl) - 1);

    bool ok = true;
    for (int t = 0; t < 2 && ok; ++t) {
        ok = ok && CreatePSLocked(dev, stockSrc, "PS_StockTentFast", t != 0, false, g_d3d.psStockFast[t]);
    }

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

    return ok;
}

bool InitializePcssShadersLocked(ID3D11Device* dev) noexcept {
    std::string psSrc;
    psSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssPixelShadersHlsl));
    psSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    psSrc.append(kPcssPixelShadersHlsl, sizeof(kPcssPixelShadersHlsl) - 1);

    std::string tileCsSrc;
    tileCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssTileCsHlsl));
    tileCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    tileCsSrc.append(kPcssTileCsHlsl, sizeof(kPcssTileCsHlsl) - 1);

    std::string halfCsSrc;
    halfCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssHalfCsHlsl));
    halfCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    halfCsSrc.append(kPcssHalfCsHlsl, sizeof(kPcssHalfCsHlsl) - 1);

    std::string borderCsSrc;
    borderCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssSolidBorderCsHlsl));
    borderCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    borderCsSrc.append(kPcssSolidBorderCsHlsl, sizeof(kPcssSolidBorderCsHlsl) - 1);

    bool ok = true;
    for (int t = 0; t < 2 && ok; ++t) {
        const bool hasTrans = (t != 0);
        ok = ok && CreatePSLocked(dev, psSrc, "PS_FastC3_1Tap", hasTrans, false, g_d3d.psFastC3[t]);
        ok = ok && CreateCSLocked(dev, tileCsSrc, "CS_ClassifyQtr5_Core", hasTrans, false, g_d3d.csClassify[t]);
        for (int tm = 0; tm < 2 && ok; ++tm) {
            const bool temporalTaa = (tm != 0);
            ok = ok && CreatePSLocked(dev, psSrc, "PS_FastC2_4Tap", hasTrans, temporalTaa, g_d3d.psFastC2[t][tm]);
            ok = ok && CreatePSLocked(dev, psSrc, "PS_FastC1_GatePcss", hasTrans, temporalTaa, g_d3d.psFastC1[t][tm]);
            ok = ok && CreatePSLocked(dev, psSrc, "PS_C0_Reconstruct", hasTrans, temporalTaa, g_d3d.psReconstruct[t][tm]);
            ok = ok && CreateCSLocked(dev, halfCsSrc, "CS_C0_HalfPcss", hasTrans, temporalTaa, g_d3d.csHalfPcss[t][tm]);
        }
    }
    ok = ok && CreateCSLocked(dev, tileCsSrc, "CS_DilateTile3x3_Core", false, false, g_d3d.csDilate);
    ok = ok && CreateCSLocked(dev, borderCsSrc, "CS_C0_SolidBorder", false, false, g_d3d.csSolidBorder);
    ok = ok && CreateCSLocked(dev, halfCsSrc, "CS_C0_HalfBilateral", false, false, g_d3d.csHalfBilat[0]);
    ok = ok && CreateCSLocked(dev, halfCsSrc, "CS_C0_HalfBilateral", false, true, g_d3d.csHalfBilat[1]);
    return ok;
}

bool AcquireD3dSnapshot(
    ID3D11Device* dev,
    bool pcssMode,
    bool transEnable,
    bool temporalTaa,
    uint32_t sliceIndex,
    bool wantC0Compute,
    uint32_t depthW,
    uint32_t depthH,
    ShadowD3dSnapshot& out) noexcept {
    if (!dev) {
        return false;
    }

    AcquireSRWLockExclusive(&g_d3dLock);
    if ((g_d3d.device != nullptr && g_d3d.device != dev) ||
        (g_failedDevice != nullptr && g_failedDevice != dev)) {
        ReleaseAllD3dResourcesLocked();
        g_compileFailed     = false;
        g_pcssCompileFailed = false;
        g_failedDevice      = nullptr;
    }

    bool ready = (g_d3d.device == dev && g_d3d.cbParams != nullptr && g_d3d.pointClamp != nullptr &&
                  g_d3d.psStockFast[0] != nullptr && g_d3d.psStockFast[1] != nullptr);

    if (!ready && !g_compileFailed) {
        if (InitializeCoreShadersLocked(dev)) {
            dev->AddRef();
            g_d3d.device   = dev;
            g_failedDevice = nullptr;
            ready = true;
        } else {
            ReleaseAllD3dResourcesLocked();
            g_compileFailed = true;
            g_failedDevice  = dev;
            log::Error("UnleashedShadows: failed to initialize core D3D11 shadow resources.");
        }
    }

    if (ready && pcssMode) {
        const bool pcssReady =
            (g_d3d.psReconstruct[0][0] != nullptr && g_d3d.psReconstruct[1][1] != nullptr &&
             g_d3d.psFastC1[0][0] != nullptr && g_d3d.psFastC1[1][1] != nullptr &&
             g_d3d.psFastC2[0][0] != nullptr && g_d3d.psFastC2[1][1] != nullptr &&
             g_d3d.psFastC3[0] != nullptr && g_d3d.psFastC3[1] != nullptr &&
             g_d3d.csClassify[0] != nullptr && g_d3d.csClassify[1] != nullptr &&
             g_d3d.csHalfPcss[0][0] != nullptr && g_d3d.csHalfPcss[1][1] != nullptr &&
             g_d3d.csDilate != nullptr && g_d3d.csSolidBorder != nullptr &&
             g_d3d.csHalfBilat[0] != nullptr && g_d3d.csHalfBilat[1] != nullptr);
        if (!pcssReady) {
            if (!g_pcssCompileFailed) {
                if (!InitializePcssShadersLocked(dev)) {
                    ReleasePcssShadersLocked();
                    g_pcssCompileFailed = true;
                    g_failedDevice      = dev;
                    ready               = false;
                    log::Error("UnleashedShadows: failed to initialize PCSS D3D11 shadow shaders.");
                }
            } else {
                ready = false;
            }
        }
    }

    if (ready) {
        const int t  = transEnable ? 1 : 0;
        const int tm = temporalTaa ? 1 : 0;
        if (!pcssMode) {
            out.ps = g_d3d.psStockFast[t];
        } else if (sliceIndex >= 3u) {
            out.ps = g_d3d.psFastC3[t];
        } else if (sliceIndex == 2u) {
            out.ps = g_d3d.psFastC2[t][tm];
        } else if (sliceIndex == 1u) {
            out.ps = g_d3d.psFastC1[t][tm];
        } else {
            out.ps           = g_d3d.psReconstruct[t][tm];
            out.psFallbackC1 = g_d3d.psFastC1[t][tm];
            out.psFallbackC1->AddRef();

            if (wantC0Compute && EnsureIntermediateTargetsLocked(dev, depthW, depthH)) {
                out.csClassify          = g_d3d.csClassify[t];
                out.csDilate            = g_d3d.csDilate;
                out.csSolidBorder       = g_d3d.csSolidBorder;
                out.csHalfPcss          = g_d3d.csHalfPcss[t][tm];
                out.csHalfBilat         = g_d3d.csHalfBilat[tm];
                out.tileSrvA            = g_d3d.tileSrvA;
                out.tileUavA            = g_d3d.tileUavA;
                out.tileSrvB            = g_d3d.tileSrvB;
                out.tileUavB            = g_d3d.tileUavB;
                out.halfSrvA            = g_d3d.halfSrvA;
                out.halfUavA            = g_d3d.halfUavA;
                out.halfSrvB            = g_d3d.halfSrvB;
                out.halfUavB            = g_d3d.halfUavB;
                out.halfDSrv            = g_d3d.halfDSrv;
                out.halfDUav            = g_d3d.halfDUav;
                out.penumbraTileSrv     = g_d3d.penumbraTileSrv;
                out.penumbraTileUav     = g_d3d.penumbraTileUav;
                out.solidTileSrv        = g_d3d.solidTileSrv;
                out.solidTileUav        = g_d3d.solidTileUav;
                out.indirectArgsBuf     = g_d3d.indirectArgsBuf;
                out.indirectArgsUav     = g_d3d.indirectArgsUav;
                out.indirectArgsInitBuf = g_d3d.indirectArgsInitBuf;
                out.tileW               = g_d3d.tileW;
                out.tileH               = g_d3d.tileH;
                out.hasC0Targets        = true;

                out.csClassify->AddRef();
                out.csDilate->AddRef();
                out.csSolidBorder->AddRef();
                out.csHalfPcss->AddRef();
                out.csHalfBilat->AddRef();
                out.tileSrvA->AddRef();
                out.tileUavA->AddRef();
                out.tileSrvB->AddRef();
                out.tileUavB->AddRef();
                out.halfSrvA->AddRef();
                out.halfUavA->AddRef();
                out.halfSrvB->AddRef();
                out.halfUavB->AddRef();
                out.halfDSrv->AddRef();
                out.halfDUav->AddRef();
                out.penumbraTileSrv->AddRef();
                out.penumbraTileUav->AddRef();
                out.solidTileSrv->AddRef();
                out.solidTileUav->AddRef();
                out.indirectArgsBuf->AddRef();
                out.indirectArgsUav->AddRef();
                out.indirectArgsInitBuf->AddRef();
            }
        }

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
// SEH State Extraction & Tiered PCSS / C0 Half-Res Compute Submission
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
ru::seh::FaultSite g_faultDepthDim{"UnleashedShadows::QueryDepthDims"};
ru::seh::FaultSite g_faultDraw{"UnleashedShadows::ExecutePcssDraw"};

bool ExtractSliceContextSeh(const SafetyHookContext& ctx, ShadowSliceContext& out) noexcept {
    __try {
        const uintptr_t renderCtxAddr  = static_cast<uintptr_t>(ctx.rdi);
        const uintptr_t drawParamsAddr = static_cast<uintptr_t>(ctx.rdx);
        const uintptr_t lightRendAddr  = static_cast<uintptr_t>(ctx.rsi);
        const uintptr_t rspAddr        = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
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

bool QueryDepthDimensionsSeh(const ShadowSliceContext& sc, uint32_t& outW, uint32_t& outH) noexcept {
    outW = 0u;
    outH = 0u;
    ID3D11ShaderResourceView* depthSrv = nullptr;
    ID3D11Resource*           depthRes = nullptr;
    ID3D11Texture2D*          depthTex = nullptr;
    bool ok = false;

    __try {
        const UINT slot = sc.transEnable ? 2u : 1u;
        sc.d3dCtx->PSGetShaderResources(slot, 1u, &depthSrv);
        if (depthSrv != nullptr) {
            depthSrv->GetResource(&depthRes);
            if (depthRes != nullptr) {
                if (SUCCEEDED(depthRes->QueryInterface(__uuidof(ID3D11Texture2D),
                                                       reinterpret_cast<void**>(&depthTex))) &&
                    depthTex != nullptr) {
                    D3D11_TEXTURE2D_DESC td{};
                    depthTex->GetDesc(&td);
                    if (td.Width >= kMinTargetDim && td.Height >= kMinTargetDim &&
                        td.Width <= kMaxTargetDim && td.Height <= kMaxTargetDim) {
                        outW = td.Width;
                        outH = td.Height;
                        ok   = true;
                    }
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_faultDepthDim, GetExceptionCode())) {
        ok = false;
    }

    SafeRelease(depthTex);
    SafeRelease(depthRes);
    SafeRelease(depthSrv);
    return ok;
}

bool ExecuteSinglePassPcssDrawSeh(
    const ShadowSliceContext& sc,
    ID3D11PixelShader* ps,
    ID3D11Buffer* cbParams,
    ID3D11SamplerState* pointClamp,
    bool temporalTaa,
    uint32_t temporalPhase,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;

    SavedConstantBuffers<1> prevCb4{};
    ID3D11SamplerState*     prevS2     = nullptr;
    bool                swappedCb4 = false;
    bool                swappedS2  = false;
    bool                swappedPs  = false;
    bool                ok         = false;

    const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(sc.renderCtx);

    __try {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(sc.d3dCtx->Map(cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            PcssParamsCB cb{};
            cb.sliceIndex      = sc.sliceIndex;
            cb.sliceCount      = sc.sliceCount;
            cb.flags           = (sc.hasTransTex ? kFlagSampleTrans : 0U) | (temporalTaa ? kFlagTemporalTaa : 0U);
            cb.tanHalfSunAngle = kTanHalfSunAngle;
            cb.maxBlockerDistM = kMaxBlockerDistM;
            cb.maxFilterPx     = kMaxFilterPx;
            cb.minFilterPx     = kMinFilterPx;
            cb.temporalPhase   = temporalTaa ? (temporalPhase % 16u) : 0U;
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            sc.d3dCtx->Unmap(cbParams, 0);

            prevCb4.SavePS(sc.d3dCtx, 4u);
            sc.d3dCtx->PSSetConstantBuffers(4, 1, &cbParams);
            swappedCb4 = true;

            sc.d3dCtx->PSGetSamplers(2, 1, &prevS2);
            sc.d3dCtx->PSSetSamplers(2, 1, &pointClamp);
            swappedS2 = true;

            // Frostbite's Dx11RenderContext::flushState (0x1405EE0D0) only flushes cb0..cb3
            // and never touches PSSetShader, b4, or s2.
            sc.d3dCtx->PSSetShader(ps, nullptr, 0);
            swappedPs = true;

            outDrawSubmitted = true;
            sc.fnDrawImmediate(sc.renderCtx, sc.drawParams);

            prevCb4.RestorePS(sc.d3dCtx, 4u);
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
            prevCb4.RestorePS(sc.d3dCtx, 4u);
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
    prevCb4.Release();
    return ok;
}

bool ExecuteC0TieredDrawSeh(
    const ShadowSliceContext& sc,
    const ShadowD3dSnapshot& snap,
    bool temporalTaa,
    uint32_t temporalPhase,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;

    ID3D11DeviceContext1*      d3dCtx1         = nullptr;
    ID3D11Buffer*              psCb0           = nullptr;
    ID3D11ShaderResourceView*  psSrvs[3]{};
    ID3D11SamplerState*        psSamps[2]{};
    ID3D11ComputeShader*       prevCs          = nullptr;
    SavedConstantBuffers<1>    prevCsCb0{};
    SavedConstantBuffers<1>    prevCsCb4{};
    ID3D11SamplerState*        prevCsSamps[3]{};
    ID3D11ShaderResourceView*  prevCsSrvs[7]{};
    ID3D11UnorderedAccessView* prevCsUavs[4]{};
    ID3D11ShaderResourceView*  prevPsSrvs35[3]{};
    SavedConstantBuffers<1>    prevCb4{};
    ID3D11SamplerState*        prevS2          = nullptr;
    bool                       swappedCs       = false;
    bool                       swappedPsSrvs35 = false;
    bool                       swappedCb4      = false;
    bool                       swappedS2       = false;
    bool                       swappedPs       = false;
    bool                       ok              = false;

    const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(sc.renderCtx);

    __try {
        if (SUCCEEDED(sc.d3dCtx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                                reinterpret_cast<void**>(&d3dCtx1))) &&
            d3dCtx1 != nullptr) {
            // Flush Frostbite's pending CB0 (ring-buffer slice) and RS/DS/BS into D3D11 now.
            // flushState clears all dirty bits so drawImmediate's subsequent call is a no-op.
            auto fnFlush = reinterpret_cast<FnFlushState>(kAddrFlushState);
            fnFlush(sc.renderCtx);

            UINT cb0FirstConst = 0u;
            UINT cb0NumConsts  = 0u;
            d3dCtx1->PSGetConstantBuffers1(0u, 1u, &psCb0, &cb0FirstConst, &cb0NumConsts);
            sc.d3dCtx->PSGetShaderResources(0u, 3u, psSrvs);
            sc.d3dCtx->PSGetSamplers(0u, 2u, psSamps);

            const UINT depthSlot = sc.transEnable ? 2u : 1u;
            if (psCb0 != nullptr && psSrvs[0] != nullptr && psSrvs[depthSlot] != nullptr && psSamps[0] != nullptr) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(sc.d3dCtx->Map(snap.cbParams, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) &&
                    mapped.pData != nullptr) {
                    PcssParamsCB cb{};
                    cb.sliceIndex      = sc.sliceIndex;
                    cb.sliceCount      = sc.sliceCount;
                    cb.flags           = (sc.hasTransTex ? kFlagSampleTrans : 0U) | (temporalTaa ? kFlagTemporalTaa : 0U);
                    cb.tanHalfSunAngle = kTanHalfSunAngle;
                    cb.maxBlockerDistM = kMaxBlockerDistM;
                    cb.maxFilterPx     = kMaxFilterPx;
                    cb.minFilterPx     = kMinFilterPx;
                    cb.temporalPhase   = temporalTaa ? (temporalPhase % 16u) : 0U;
                    std::memcpy(mapped.pData, &cb, sizeof(cb));
                    sc.d3dCtx->Unmap(snap.cbParams, 0u);

                    ID3D11UnorderedAccessView* const nullUavs4[4] = {nullptr, nullptr, nullptr, nullptr};

                    // Save raw D3D11 CS stage bindings around Passes 1-4 so Dx11RenderContext's CS
                    // shadow caches (SRVs/samplers/CBs/UAVs/CS) never drift after our compute work.
                    sc.d3dCtx->CSGetShader(&prevCs, nullptr, nullptr);
                    prevCsCb0.SaveCS(sc.d3dCtx, 0u, d3dCtx1);
                    prevCsCb4.SaveCS(sc.d3dCtx, 4u, d3dCtx1);
                    sc.d3dCtx->CSGetSamplers(0u, 3u, prevCsSamps);
                    sc.d3dCtx->CSGetShaderResources(0u, 7u, prevCsSrvs);
                    sc.d3dCtx->CSGetUnorderedAccessViews(0u, 4u, prevCsUavs);
                    swappedCs = true;

                    if (cb0FirstConst == 0u && (cb0NumConsts == 0u || cb0NumConsts >= 4096u)) {
                        sc.d3dCtx->CSSetConstantBuffers(0u, 1u, &psCb0);
                    } else {
                        d3dCtx1->CSSetConstantBuffers1(0u, 1u, &psCb0, &cb0FirstConst, &cb0NumConsts);
                    }
                    sc.d3dCtx->CSSetConstantBuffers(4u, 1u, &snap.cbParams);

                    ID3D11SamplerState* csSamps[3] = {
                        psSamps[0],
                        psSamps[1] != nullptr ? psSamps[1] : snap.pointClamp,
                        snap.pointClamp,
                    };
                    sc.d3dCtx->CSSetSamplers(0u, 3u, csSamps);

                    // Pass 1: Packed 2x2 tile quarter-res 5-tap 16x16 Core/Penumbra Tile Classifier
                    ID3D11ShaderResourceView* const nullSrv = nullptr;
                    sc.d3dCtx->CSSetShaderResources(6u, 1u, &nullSrv);
                    sc.d3dCtx->CSSetShaderResources(0u, 3u, psSrvs);
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &snap.tileUavA, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csClassify, nullptr, 0u);
                    sc.d3dCtx->Dispatch((snap.tileW + 1u) / 2u, (snap.tileH + 1u) / 2u, 1u);

                    // Pass 2: Conservative 3x3 Tile Dilation + DispatchIndirect Tile List Compaction
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CopyResource(snap.indirectArgsBuf, snap.indirectArgsInitBuf);
                    sc.d3dCtx->CSSetShaderResources(5u, 1u, &snap.tileSrvA);
                    ID3D11UnorderedAccessView* dilateUavs[4] = {
                        snap.tileUavB,
                        snap.penumbraTileUav,
                        snap.solidTileUav,
                        snap.indirectArgsUav,
                    };
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, dilateUavs, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csDilate, nullptr, 0u);
                    sc.d3dCtx->Dispatch((snap.tileW + 7u) / 8u, (snap.tileH + 7u) / 8u, 1u);

                    // Pass 3a: Solid C0 Tile Halo Border Fill (skips sky/out-of-cascade tiles)
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CSSetShaderResources(5u, 1u, &snap.tileSrvB);
                    sc.d3dCtx->CSSetShaderResources(6u, 1u, &snap.solidTileSrv);
                    ID3D11UnorderedAccessView* borderUavs[3] = {
                        snap.halfUavA,
                        snap.halfUavB,
                        snap.halfDUav,
                    };
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 3u, borderUavs, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csSolidBorder, nullptr, 0u);
                    sc.d3dCtx->DispatchIndirect(snap.indirectArgsBuf, 12u);

                    // Pass 3b: Indirect Penumbra-Only Half-Res TGSM PCSS + R16F Linear Camera Distance
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CSSetShaderResources(6u, 1u, &snap.penumbraTileSrv);
                    ID3D11UnorderedAccessView* halfUavs[2] = {snap.halfUavA, snap.halfDUav};
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 2u, halfUavs, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csHalfPcss, nullptr, 0u);
                    sc.d3dCtx->DispatchIndirect(snap.indirectArgsBuf, 0u);

                    // Pass 4: Indirect Penumbra-Only Half-Res Gather-LDS 5-Tap Cross Bilateral Denoise
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    ID3D11ShaderResourceView* bilatSrvs[2] = {snap.halfSrvA, snap.halfDSrv};
                    sc.d3dCtx->CSSetShaderResources(3u, 2u, bilatSrvs);
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &snap.halfUavB, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csHalfBilat, nullptr, 0u);
                    sc.d3dCtx->DispatchIndirect(snap.indirectArgsBuf, 0u);

                    // Restore prior CS stage bindings (unbind our UAVs first to avoid SRV/UAV hazards)
                    // and invalidate Dx11RenderContext's cached CS pointer (+0x1D18).
                    const UINT kKeepUavCount[4] = {~0u, ~0u, ~0u, ~0u};
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CSSetShaderResources(0u, 7u, prevCsSrvs);
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, prevCsUavs, kKeepUavCount);
                    prevCsCb0.RestoreCS(sc.d3dCtx, 0u, d3dCtx1);
                    prevCsCb4.RestoreCS(sc.d3dCtx, 4u, d3dCtx1);
                    sc.d3dCtx->CSSetSamplers(0u, 3u, prevCsSamps);
                    sc.d3dCtx->CSSetShader(prevCs, nullptr, 0u);
                    *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedCS) = nullptr;
                    swappedCs = false;

                    // Pass 5: Full-Res Reconstruction + Contact Shadow Draw inside Frostbite's stencil pass
                    sc.d3dCtx->PSGetShaderResources(3u, 3u, prevPsSrvs35);
                    ID3D11ShaderResourceView* c0Srvs[3] = {snap.halfSrvB, snap.halfDSrv, snap.tileSrvB};
                    sc.d3dCtx->PSSetShaderResources(3u, 3u, c0Srvs);
                    swappedPsSrvs35 = true;

                    prevCb4.SavePS(sc.d3dCtx, 4u, d3dCtx1);
                    sc.d3dCtx->PSSetConstantBuffers(4u, 1u, &snap.cbParams);
                    swappedCb4 = true;

                    sc.d3dCtx->PSGetSamplers(2u, 1u, &prevS2);
                    sc.d3dCtx->PSSetSamplers(2u, 1u, &snap.pointClamp);
                    swappedS2 = true;

                    sc.d3dCtx->PSSetShader(snap.ps, nullptr, 0u);
                    swappedPs = true;

                    outDrawSubmitted = true;
                    sc.fnDrawImmediate(sc.renderCtx, sc.drawParams);

                    sc.d3dCtx->PSSetShaderResources(3u, 3u, prevPsSrvs35);
                    swappedPsSrvs35 = false;
                    prevCb4.RestorePS(sc.d3dCtx, 4u, d3dCtx1);
                    swappedCb4 = false;
                    sc.d3dCtx->PSSetSamplers(2u, 1u, &prevS2);
                    swappedS2 = false;
                    sc.d3dCtx->PSSetShader(nullptr, nullptr, 0u);
                    *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
                    swappedPs = false;

                    sc.fnClearSrvs(sc.renderCtx);
                    ok = true;
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        ok = false;
    }

    if (swappedCs) {
        __try {
            ID3D11UnorderedAccessView* const nullUavs4[4] = {nullptr, nullptr, nullptr, nullptr};
            const UINT kKeepUavCount[4] = {~0u, ~0u, ~0u, ~0u};
            sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
            sc.d3dCtx->CSSetShaderResources(0u, 7u, prevCsSrvs);
            sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, prevCsUavs, kKeepUavCount);
            prevCsCb0.RestoreCS(sc.d3dCtx, 0u, d3dCtx1);
            prevCsCb4.RestoreCS(sc.d3dCtx, 4u, d3dCtx1);
            sc.d3dCtx->CSSetSamplers(0u, 3u, prevCsSamps);
            sc.d3dCtx->CSSetShader(prevCs, nullptr, 0u);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedCS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPsSrvs35) {
        __try {
            sc.d3dCtx->PSSetShaderResources(3u, 3u, prevPsSrvs35);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedCb4) {
        __try {
            prevCb4.RestorePS(sc.d3dCtx, 4u, d3dCtx1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedS2) {
        __try {
            sc.d3dCtx->PSSetSamplers(2u, 1u, &prevS2);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPs) {
        __try {
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0u);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    for (int i = 0; i < 4; ++i) {
        SafeRelease(prevCsUavs[i]);
    }
    for (int i = 0; i < 7; ++i) {
        SafeRelease(prevCsSrvs[i]);
    }
    for (int i = 0; i < 3; ++i) {
        SafeRelease(prevCsSamps[i]);
    }
    prevCsCb4.Release();
    prevCsCb0.Release();
    SafeRelease(prevCs);
    for (int i = 0; i < 3; ++i) {
        SafeRelease(prevPsSrvs35[i]);
        SafeRelease(psSrvs[i]);
    }
    for (int i = 0; i < 2; ++i) {
        SafeRelease(psSamps[i]);
    }
    SafeRelease(prevS2);
    prevCb4.Release();
    SafeRelease(psCb0);
    SafeRelease(d3dCtx1);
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
    const bool temporalTaa = pcssMode && ru::display::IsMultiFrameTaaActive();
    const uint32_t temporalPhase = temporalTaa ? (ru::display::GetTemporalFrameIndex() % 16u) : 0u;

    ShadowSliceContext sc{};
    if (!ExtractSliceContextSeh(ctx, sc)) {
        return;
    }
    if (!pcssMode && sc.transEnable && !sc.hasTransTex) {
        return;
    }

    const bool wantC0Compute =
        pcssMode && sc.sliceIndex == 0u && g_flushStateVerified.load(std::memory_order_acquire);

    uint32_t depthW = 0u;
    uint32_t depthH = 0u;
    const bool haveDepthDims = wantC0Compute && QueryDepthDimensionsSeh(sc, depthW, depthH);

    ID3D11Device* dev = nullptr;
    sc.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return;
    }

    ShadowD3dSnapshot snap{};
    const bool ready = AcquireD3dSnapshot(
        dev, pcssMode, sc.transEnable, temporalTaa, sc.sliceIndex, haveDepthDims, depthW, depthH, snap);
    dev->Release();
    if (!ready) {
        return;
    }

    bool drawSubmitted = false;
    bool ok            = false;
    bool usedC0Tiered  = false;

    if (!pcssMode) {
        ok = ExecuteStockFastDrawSeh(sc, snap.ps, drawSubmitted);
    } else if (sc.sliceIndex == 0u) {
        if (snap.hasC0Targets) {
            ok           = ExecuteC0TieredDrawSeh(sc, snap, temporalTaa, temporalPhase, drawSubmitted);
            usedC0Tiered = ok;
        }
        if (!ok && !drawSubmitted && snap.psFallbackC1 != nullptr) {
            ok = ExecuteSinglePassPcssDrawSeh(
                sc, snap.psFallbackC1, snap.cbParams, snap.pointClamp, temporalTaa, temporalPhase, drawSubmitted);
        }
    } else {
        ok = ExecuteSinglePassPcssDrawSeh(
            sc, snap.ps, snap.cbParams, snap.pointClamp, temporalTaa, temporalPhase, drawSubmitted);
    }

    snap.Release();

    if (ok || drawSubmitted) {
        if (ok && (!pcssMode || sc.sliceIndex == 0u)) {
            const int wantState  = !pcssMode ? 0 : (usedC0Tiered ? 1 : 2);
            const int prevLogged = g_lastLoggedState.exchange(wantState, std::memory_order_acq_rel);
            if (prevLogged != wantState) {
                if (wantState == 1) {
                    log::Info(
                        "UnleashedShadows: active tiered PCSS (C0 half-res %s + 5-tap cross R16F bilateral @ %ux%u, "
                        "C1 %s, C2 4-tap %s, C3 1-tap, transSlot=%d, slices=%u).",
                        temporalTaa ? "10x14 TAA" : "16x24",
                        depthW, depthH,
                        temporalTaa ? "3x3+9-Vogel TAA" : "3x3+4x4 tent-PCSS",
                        temporalTaa ? "rotated-RGSS" : "RGSS",
                        sc.transEnable ? 1 : 0, sc.sliceCount);
                } else if (wantState == 2) {
                    log::Info(
                        "UnleashedShadows: active single-pass PCSS fallback (transSlot=%d, slices=%u).",
                        sc.transEnable ? 1 : 0, sc.sliceCount);
                } else {
                    log::Info(
                        "UnleashedShadows: active stock 5x5 tent fast path (removed retail 25-iter icb[25] loop, transSlot=%d).",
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
    if (enabled && g_installed.load(std::memory_order_acquire)) {
        PrecompilePcssShadowShadersAsync();
    }
}

void InstallUnleashedShadows() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnWorldRenderSettingsSync([](const ru::events::WorldRenderSyncEvent& evt) {
        SetUnleashedShadowsEnabled(evt.wantUnleashedShadows);
    });
    ru::events::RegisterOnConfigChanged([](const Config& cfg) {
        const bool want = (cfg.lightingQuality == LightingQualityMode::Unleashed);
        if (want != g_enabled.load(std::memory_order_acquire)) {
            SetUnleashedShadowsEnabled(want);
        }
    });
    ru::events::RegisterOnCleanExit([]() {
        g_shuttingDown.store(true, std::memory_order_release);
        AcquireSRWLockExclusive(&g_d3dLock);
        ReleaseAllD3dResourcesLocked();
        ReleaseSRWLockExclusive(&g_d3dLock);
    });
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

    const bool flushOk = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrFlushState,
        kAddrFlushStateEnd,
        kSigFlushState,
        sizeof(kSigFlushState),
        "Dx11RenderContext::flushState",
        true);
    g_flushStateVerified.store(flushOk, std::memory_order_release);
    if (!flushOk) {
        log::Warn("UnleashedShadows: Dx11RenderContext::flushState verification failed; C0 will use single-pass fallback.");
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

    PrecompileStockShadowShadersAsync();
    if (enabled) {
        PrecompilePcssShadowShadersAsync();
    }

    log::Info("UnleashedShadows: hooked LightRenderer::drawShadowAccumSlice @ 0x%llX (enabled=%d, c0Compute=%d).",
              static_cast<unsigned long long>(kAddrDrawShadowAccumMid),
              enabled ? 1 : 0,
              flushOk ? 1 : 0);
}

} // namespace ru::display
