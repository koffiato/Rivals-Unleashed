// SPDX-License-Identifier: MIT
#include "display/Vbao.h"
#include "display/D3d11Helpers.h"
#include "display/MotionVectors.h"
#include "display/TemporalAa.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
#include <windows.h>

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
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

// WorldRenderer::drawView right before HbaoSystem::drawHbaoThunk call (0x1406E0A50):
//   0x1406E0A40: 4C 8D 85 E0 01 00 00   lea r8, [rbp + 0x1e0]            ; &HbaoDrawParams
//   0x1406E0A47: 8B 96 60 05 00 00      mov edx, dword ptr [rsi + 0x560] ; viewIndex (rsi = WorldRendererView*)
//   0x1406E0A4D: 49 8B CE               mov rcx, r14                     ; Dx11RenderContext*
//   0x1406E0A50: E8 EB 8B ED FF         call 0x1405b9640                 ; HbaoSystem::drawHbaoThunk
constexpr uintptr_t kAddrDrawViewRoot       = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrDrawViewEnd        = 0x1406E2B9CULL;
constexpr uintptr_t kAddrDrawViewHbaoMid    = 0x1406E0A47ULL;

constexpr uint8_t kSigDrawViewHbaoMid[14] = {
    0x8B, 0x96, 0x60, 0x05, 0x00, 0x00, // mov edx, dword ptr [rsi + 0x560]
    0x49, 0x8B, 0xCE,                   // mov rcx, r14
    0xE8, 0xEB, 0x8B, 0xED, 0xFF,       // call 0x1405b9640
};

// HbaoSystem::drawHbao (.pdata 0x1405C07E0..0x1405C0995)
//   void __fastcall drawHbao(void* hbaoSystem, void* dx11RenderCtx, uint32_t viewIndex, const void* hbaoDrawParams)
constexpr uintptr_t kAddrDrawHbao    = 0x1405C07E0ULL;
constexpr uintptr_t kAddrDrawHbaoEnd = 0x1405C0995ULL;

constexpr uint8_t kSigDrawHbao[16] = {
    0x48, 0x8B, 0xC4,       // mov rax, rsp
    0x48, 0x89, 0x58, 0x10, // mov qword ptr [rax + 0x10], rbx
    0x48, 0x89, 0x70, 0x18, // mov qword ptr [rax + 0x18], rsi
    0x48, 0x89, 0x78, 0x20, // mov qword ptr [rax + 0x20], rdi
    0x55,                   // push rbp
};

// HbaoSystem::init (.pdata 0x1405B9660..0x1405B9726) & HbaoSystem::destroy (.pdata 0x1405B9730..0x1405B9792):
//   g_hbaoSystem (*0x141D36088) is ONLY referenced by drawHbaoThunk (0x1405B9640), init, and destroy.
//   Deferring HbaoSystem::init while VBAO is active avoids allocating 24 B/px (47.46 MiB @ 1080p /
//   189.84 MiB @ 4K) of unused stock HBAO render targets, lazily constructing them on demand if
//   the user switches back to stock HBAO at runtime.
constexpr uintptr_t kAddrHbaoInit       = 0x1405B9660ULL;
constexpr uintptr_t kAddrHbaoInitEnd    = 0x1405B9726ULL;
constexpr uintptr_t kAddrHbaoDestroy    = 0x1405B9730ULL;
constexpr uintptr_t kAddrHbaoDestroyEnd = 0x1405B9792ULL;
constexpr uintptr_t kAddrAssetRelease   = 0x14015CD50ULL;
constexpr uintptr_t kGlobalHbaoSystem   = 0x141D36088ULL;

constexpr uint8_t kSigHbaoInit[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x41,
    0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44,
};
constexpr uint8_t kSigHbaoDestroy[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigAssetRelease[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0x83, 0xC8, 0xFF, 0xF0, 0x0F, 0xC1, 0x41,
};

struct HbaoViewSize {
    uint32_t width  = 0u;
    uint32_t height = 0u;
};
static_assert(sizeof(HbaoViewSize) == 8u);

constexpr uint32_t kMaxSavedHbaoViews = 8u;
using FnAssetRelease = void(__fastcall*)(void*);

// Verified Frostbite WorldRendererView / Dx11RenderContext / Dx11RenderTarget / Dx11Texture offsets:
constexpr uintptr_t kOffViewGB0Tex          = 0x0150ULL; // Dx11Texture* (world normal .xyz, smoothness .w)
constexpr uintptr_t kOffViewGB1Tex          = 0x0158ULL; // Dx11Texture* (sqrt diffuse albedo .xyz, spec .w)
constexpr uintptr_t kOffViewGB2Tex          = 0x0160ULL; // Dx11Texture* (matId/255 in .w)
constexpr uintptr_t kOffViewIndex           = 0x0560ULL; // uint32_t viewIndex

constexpr uintptr_t kOffDx11CtxD3dContext   = 0x0018ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11RtRtv0          = 0x0028ULL; // ID3D11RenderTargetView* m_rtv[0]
constexpr uintptr_t kOffDx11TextureSrv      = 0x00B0ULL; // ID3D11ShaderResourceView* primary m_srv

// Verified HbaoDrawParams offsets (0x180 B, populated in WorldRenderer::drawView 0x1406E0456..0x1406E0A40):
constexpr uintptr_t kOffHbaoTargetRt        = 0x0000ULL; // Dx11RenderTarget* (m_hdrSceneRt)
constexpr uintptr_t kOffHbaoFullLinDepthTex = 0x0010ULL; // Dx11Texture* (full-res R32F linear depth)
constexpr uintptr_t kOffHbaoViewMatrix      = 0x0040ULL; // float[16] (row-vector world -> RH view matrix)
constexpr uintptr_t kOffHbaoFovY            = 0x0154ULL; // float (vertical FOV in radians)
constexpr uintptr_t kOffHbaoMultiplyBlend   = 0x0158ULL; // uint8_t (0 = opaque WorldViewMode_DynamicAO)
constexpr uintptr_t kOffHbaoRadius          = 0x015CULL; // float (DynamicAOState.hbaoRadius)
constexpr uintptr_t kOffHbaoContrast        = 0x0168ULL; // float (DynamicAOState.hbaoContrast)
constexpr uintptr_t kOffHbaoPowerExponent   = 0x0170ULL; // float (DynamicAOState.hbaoPowerExponent)

constexpr uint32_t kDepthPyramidMips = 4U; // half-res mips: 1/2, 1/4, 1/8, 1/16
constexpr uint32_t kPrefilterUavCount = kDepthPyramidMips + 1U; // 4 depth mips + halfGuide
constexpr uint32_t kUpsampleSrvCount = 5U;

// ============================================================================
// Constant Buffers
// ============================================================================

struct alignas(16) PrefilterCB {
    uint32_t fullRes[2]{};
    uint32_t pad[2]{};
};
static_assert(sizeof(PrefilterCB) == 16, "PrefilterCB size mismatch");

struct alignas(16) VbaoCB {
    float focalLen[2]{};
    float invFocalLen[2]{};

    float resolution[2]{};
    float invResolution[2]{};

    float aoResolution[2]{};
    float invAoResolution[2]{};

    float viewAxisX[4]{};
    float viewAxisY[4]{};
    float viewAxisZ[4]{};

    float effectRadius        = 1.0f;
    float maxScreenRadiusPx   = 307.2f;
    float thickness           = 0.25f;
    float thicknessDistScale  = 0.015f;

    float normalBias          = 0.0022f;
    float powerExponent       = 1.0f;
    float contrast            = 1.25f;
    float multiBounceStrength = 0.85f;

    float mipBias             = 0.5f;
    float depthSharpness      = 12.0f;
    uint32_t fullResInt[2]{};

    uint32_t aoResInt[2]{};
    float maxThickness        = 0.55f;
    uint32_t discardSky       = 1u;

    uint32_t temporalActive     = 0u;
    uint32_t temporalFrameIndex = 0u;
    uint32_t temporalReset      = 0u;
    float    temporalPad        = 0.0f;
};
static_assert(sizeof(VbaoCB) == 176, "VbaoCB size mismatch");

// ============================================================================
// Embedded DX11 SM 5.0 HLSL Shaders (Cosine-Weighted Visibility Bitmask AO)
//   Pass 1 (CS): 1-dispatch XeGTAO-style 5-mip R16F depth pyramid prefilter
//   Pass 2 (CS): Pixel-aligned half-res 4x6 Cosine-Weighted VBAO (32-bit mask)
//   Pass 3 (CS): Single-dispatch LDS 5x5 chained depth+normal bilateral denoiser
//   Pass 4 (PS): Full-res depth+normal joint-bilateral upsample + Jimenez GB1 multi-bounce
// ============================================================================

constexpr char kVbaoVsHlsl[] = R"HLSL(
struct VSOut {
    float4 pos : SV_Position;
};

VSOut VS_VbaoFullscreen(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
)HLSL";

constexpr char kVbaoPrefilterCsHlsl[] = R"HLSL(
cbuffer PrefilterCB : register(b0) {
    uint2 g_fullRes;
    uint2 g_pad;
};

Texture2D<float>   tLinearDepth : register(t0);
Texture2D<float4>  tGB0         : register(t1);
RWTexture2D<float> uMip1        : register(u0);
RWTexture2D<float> uMip2        : register(u1);
RWTexture2D<float> uMip3        : register(u2);
RWTexture2D<float> uMip4        : register(u3);
RWTexture2D<uint2> uHalfGuide   : register(u4);

groupshared float gs_d[8][8];

uint PackNormal(float3 n) {
    uint3 q = uint3(saturate(n * 0.5 + 0.5) * 1023.0 + 0.5);
    return q.x | (q.y << 10u) | (q.z << 20u);
}

float DepthMipFilter(float d0, float d1, float d2, float d3) {
    float minD = min(min(d0, d1), min(d2, d3));
    float invRange = rcp(max(0.08 * minD, 0.25));
    float w0 = saturate(1.0 - (d0 - minD) * invRange); w0 *= w0;
    float w1 = saturate(1.0 - (d1 - minD) * invRange); w1 *= w1;
    float w2 = saturate(1.0 - (d2 - minD) * invRange); w2 *= w2;
    float w3 = saturate(1.0 - (d3 - minD) * invRange); w3 *= w3;
    return (d0 * w0 + d1 * w1 + d2 * w2 + d3 * w3) * rcp(max(w0 + w1 + w2 + w3, 1e-6));
}

float ClampDepth(float d) {
    return (d > 0.001 && d < 65000.0) ? d : 65000.0;
}

[numthreads(8, 8, 1)]
void CS_VbaoPrefilterDepth(uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    uint2 base = dtid.xy * 2u;
    uint2 maxC = g_fullRes - 1u;
    uint2 c00  = min(base, maxC);

    float raw00 = tLinearDepth.Load(int3(c00, 0));
    float d00 = ClampDepth(raw00);
    float d10 = ClampDepth(tLinearDepth.Load(int3(min(base + uint2(1u, 0u), maxC), 0)));
    float d01 = ClampDepth(tLinearDepth.Load(int3(min(base + uint2(0u, 1u), maxC), 0)));
    float d11 = ClampDepth(tLinearDepth.Load(int3(min(base + uint2(1u, 1u), maxC), 0)));

    float dm1 = DepthMipFilter(d00, d10, d01, d11);
    uint2 dim1 = max((g_fullRes + 1u) >> 1u, 1u);
    if (dtid.x < dim1.x && dtid.y < dim1.y) {
        uMip1[dtid.xy] = dm1;
        float3 gbN = tGB0.Load(int3(c00, 0)).xyz * 2.0 - 1.0;
        float gbLenSq = dot(gbN, gbN);
        float3 n00 = (gbLenSq > 1e-6) ? (gbN * rsqrt(gbLenSq)) : float3(0.0, 1.0, 0.0);
        uHalfGuide[dtid.xy] = uint2(asuint(raw00), PackNormal(n00));
    }
    gs_d[gtid.y][gtid.x] = dm1;
    GroupMemoryBarrierWithGroupSync();

    if (((gtid.x | gtid.y) & 1u) == 0u) {
        float dm2 = DepthMipFilter(
            gs_d[gtid.y][gtid.x],
            gs_d[gtid.y][gtid.x + 1u],
            gs_d[gtid.y + 1u][gtid.x],
            gs_d[gtid.y + 1u][gtid.x + 1u]);
        uint2 c2 = dtid.xy >> 1u;
        uint2 dim2 = max(dim1 >> 1u, 1u);
        if (c2.x < dim2.x && c2.y < dim2.y) uMip2[c2] = dm2;
        gs_d[gtid.y][gtid.x] = dm2;
    }
    GroupMemoryBarrierWithGroupSync();

    if (((gtid.x | gtid.y) & 3u) == 0u) {
        float dm3 = DepthMipFilter(
            gs_d[gtid.y][gtid.x],
            gs_d[gtid.y][gtid.x + 2u],
            gs_d[gtid.y + 2u][gtid.x],
            gs_d[gtid.y + 2u][gtid.x + 2u]);
        uint2 c3 = dtid.xy >> 2u;
        uint2 dim3 = max(dim1 >> 2u, 1u);
        if (c3.x < dim3.x && c3.y < dim3.y) uMip3[c3] = dm3;
        gs_d[gtid.y][gtid.x] = dm3;
    }
    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0u && gtid.y == 0u) {
        float dm4 = DepthMipFilter(gs_d[0][0], gs_d[0][4], gs_d[4][0], gs_d[4][4]);
        uint2 c4 = dtid.xy >> 3u;
        uint2 dim4 = max(dim1 >> 3u, 1u);
        if (c4.x < dim4.x && c4.y < dim4.y) uMip4[c4] = dm4;
    }
}
)HLSL";

constexpr char kVbaoMainCsHlsl[] = R"HLSL(
cbuffer VbaoCB : register(b0) {
    float2 g_focalLen;
    float2 g_invFocalLen;
    float2 g_resolution;
    float2 g_invResolution;
    float2 g_aoResolution;
    float2 g_invAoResolution;
    float4 g_viewAxisX;
    float4 g_viewAxisY;
    float4 g_viewAxisZ;
    float  g_effectRadius;
    float  g_maxScreenRadiusPx;
    float  g_thickness;
    float  g_thicknessDistScale;
    float  g_normalBias;
    float  g_powerExponent;
    float  g_contrast;
    float  g_multiBounceStrength;
    float  g_mipBias;
    float  g_depthSharpness;
    uint2  g_fullResInt;
    uint2  g_aoResInt;
    float  g_maxThickness;
    uint   g_discardSky;
    uint   g_temporalActive;
    uint   g_temporalFrameIndex;
    uint   g_temporalReset;
    float  g_temporalPad;
};

#if RU_VBAO_TEMPORAL
#define VBAO_SLICE_COUNT  3
#define VBAO_STEP_COUNT   4
#define VBAO_INV_SLICES   (1.0 / 3.0)
#define VBAO_INV_STEPS    0.25
#define VBAO_MIN_STEP_INC 1.25
#else
#define VBAO_SLICE_COUNT  4
#define VBAO_STEP_COUNT   6
#define VBAO_INV_SLICES   0.25
#define VBAO_INV_STEPS    (1.0 / 6.0)
#define VBAO_MIN_STEP_INC 0.75
#endif

Texture2D<float>   tDepthFull : register(t0);
Texture2D<float>   tDepthMip  : register(t1);
Texture2D<float4>  tGB0       : register(t2);
Texture2D<float4>  tGB2       : register(t3);
SamplerState       sPoint     : register(s0);
RWTexture2D<float> uAoRaw     : register(u0);

static const float kPi = 3.14159265359;

uint HilbertIndex64(uint x, uint y) {
    uint idx = 0u;
    [unroll]
    for (uint curLevel = 32u; curLevel > 0u; curLevel >>= 1u) {
        uint rx = (x & curLevel) ? 1u : 0u;
        uint ry = (y & curLevel) ? 1u : 0u;
        idx += curLevel * curLevel * ((3u * rx) ^ ry);
        if (ry == 0u) {
            if (rx == 1u) {
                x = 63u - x;
                y = 63u - y;
            }
            uint t = x; x = y; y = t;
        }
    }
    return idx;
}

float2 SpatioNoise(uint2 pix) {
    uint h = HilbertIndex64(pix.x & 63u, pix.y & 63u);
    float2 n = frac(0.5 + float(h) * float2(0.75487766624669276005, 0.56984029099805326591));
    if (g_temporalActive != 0u) {
        n = frac(n + float(g_temporalFrameIndex & 15u) * float2(0.75487766624669276005, 0.56984029099805326591));
    }
    return n;
}

[numthreads(8, 8, 1)]
void CS_VbaoMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_aoResInt.x || dtid.y >= g_aoResInt.y) return;

    // Exact pixel-center alignment shared with CS_VbaoDenoise and PS_VbaoUpsample:
    // half-res texel (hx, hy) maps to full-res pixel (2*hx, 2*hy).
    uint2 fullPix = min(dtid.xy * 2u, g_fullResInt - 1u);
    float2 sampleUv = (float2(fullPix) + 0.5) * g_invResolution;

    float zC = tDepthFull.Load(int3(fullPix, 0));
    if (!isfinite(zC) || zC <= 0.01 || zC > 10000.0) {
        uAoRaw[dtid.xy] = 1.0;
        return;
    }

    float radiusPxFull = 0.5 * g_focalLen.x * g_effectRadius * rcp(zC) * g_resolution.x;
    if (radiusPxFull < 1.25) {
        uAoRaw[dtid.xy] = 1.0;
        return;
    }

    float effectiveRadiusPx = min(radiusPxFull, g_maxScreenRadiusPx);
    float invR2 = rcp(g_effectRadius * g_effectRadius);

    float2 ndcScale = float2(2.0, -2.0) * g_invFocalLen;
    float2 ndcBias  = float2(-1.0, 1.0) * g_invFocalLen;
    float3 P = float3(sampleUv * ndcScale + ndcBias, -1.0) * zC;
    float3 V = normalize(-P);

    float3 nw = tGB0.Load(int3(fullPix, 0)).xyz * 2.0 - 1.0;
    float nwLenSq = dot(nw, nw);
    float3 N = float3(0.0, 0.0, 1.0);
    if (nwLenSq > 1e-5) {
        nw *= rsqrt(nwLenSq);
        N = normalize(float3(
            dot(nw, g_viewAxisX.xyz),
            dot(nw, g_viewAxisY.xyz),
            dot(nw, g_viewAxisZ.xyz)));
    }

    // Reconstruct geometric face normal from closer +/-1 depth neighbors to guard against
    // Frostbite unlit/emissive panels (e.g. garage windows) and double-sided backfaces whose
    // GB0 normal is perpendicular to or flipped relative to the true surface plane.
    int2 fpI = int2(fullPix);
    int2 maxF = int2(g_fullResInt) - 1;
    float zL = tDepthFull.Load(int3(max(fpI.x - 1, 0), fpI.y, 0));
    float zR = tDepthFull.Load(int3(min(fpI.x + 1, maxF.x), fpI.y, 0));
    float zU = tDepthFull.Load(int3(fpI.x, max(fpI.y - 1, 0), 0));
    float zD = tDepthFull.Load(int3(fpI.x, min(fpI.y + 1, maxF.y), 0));
    float dzL = abs(zC - zL);
    float dzR = abs(zR - zC);
    float dzU = abs(zC - zU);
    float dzD = abs(zD - zC);
    float minDzX = min(dzL, dzR);
    float minDzY = min(dzU, dzD);
    float3 nGeomSaved = N;
    bool hasGeom = false;
    if (max(minDzX, minDzY) < 0.04 * zC) {
        float sx = (dzR < dzL) ? 1.0 : -1.0;
        float sy = (dzD < dzU) ? 1.0 : -1.0;
        float zX = (dzR < dzL) ? zR : zL;
        float zY = (dzD < dzU) ? zD : zU;
        float2 uvX = sampleUv + float2(sx * g_invResolution.x, 0.0);
        float2 uvY = sampleUv + float2(0.0, sy * g_invResolution.y);
        float invScale = g_resolution.y * rcp(max(zC, 0.05));
        float3 dPdx = (float3(uvX * ndcScale + ndcBias, -1.0) * zX - P) * (sx * invScale);
        float3 dPdy = (float3(uvY * ndcScale + ndcBias, -1.0) * zY - P) * (sy * invScale);
        float3 nGeomRaw = cross(dPdy, dPdx);
        float ngLenSq = dot(nGeomRaw, nGeomRaw);
        if (ngLenSq > 1e-8) {
            float3 nGeom = nGeomRaw * rsqrt(ngLenSq);
            if (dot(nGeom, V) < 0.0) nGeom = -nGeom;
            nGeomSaved = nGeom;
            hasGeom = true;
            // Spherical cone-clamp GB0 normal to within ~16 deg of nGeom up close (widening to 30 deg
            // past 24 m): smooth Phong vertex normals on curved fenders stay 100% intact with zero
            // polygon faceting, while steep wet raindrop spikes (25-45 deg) and backfaces clamp cleanly.
            float nDotG = dot(N, nGeom);
            float backTrust = saturate((nDotG - 0.25) * (1.0 / 0.35));
            float3 tVec = N - nGeom * nDotG;
            float tLenSq = dot(tVec, tVec);
            float maxSin = lerp(0.28, 0.50, saturate((zC - 12.0) * (1.0 / 12.0)));
            float maxSinSq = maxSin * maxSin;
            if (tLenSq > maxSinSq) {
                tVec *= maxSin * rsqrt(tLenSq);
                tLenSq = maxSinSq;
            }
            float3 clampedN = nGeom * sqrt(max(1.0 - tLenSq, 0.01)) + tVec;
            N = normalize(lerp(nGeom, clampedN, backTrust));
        }
    }

    float NdotV = dot(N, V);
    if (NdotV < 0.05) {
        N = normalize(N + V * (0.05 - NdotV));
        NdotV = 0.05;
    }

    // Frostbite GB2.w encodes matId / 255.0; matId >= 5 is backlit foliage/vegetation.
    bool isFoliage = (tGB2.Load(int3(fullPix, 0)).w > 0.0176);
    // Bias along the geometric surface normal when available so high-frequency raindrop/bump
    // normal perturbations never shift the ray origin sideways into a flat panel.
    float3 P_biased = P + (hasGeom ? nGeomSaved : N) * (zC * g_normalBias);

    float2 noise = SpatioNoise(dtid.xy);
    float sliceJitter = noise.x;
    float stepJitter  = noise.y;
    float bitDither   = frac(noise.x * 13.37 + noise.y * 7.13);

    // Drive grazing thickness from cone-clamped NdotV (smooth across curved fender triangles while
    // capped against wild raindrop normal tilts so thickness never wobbles or facets).
    float grazing     = 1.0 - smoothstep(0.08, 0.50, NdotV);

    float baseThin   = min(g_thickness * (1.0 + g_thicknessDistScale * zC), g_maxThickness);
    float thinThick  = lerp(min(0.38 * g_effectRadius * (1.0 + g_thicknessDistScale * zC), 0.68), baseThin, grazing);
    float solidThick = lerp(min(0.45 * g_effectRadius, 0.72), min(1.00 * g_effectRadius, 1.20), grazing);
    if (isFoliage) {
        thinThick *= 0.45;
        solidThick = thinThick;
    }

    float contDepthThresh = 0.28 * g_effectRadius;

    float visSum = 0.0;
    float weightSum = 0.0;

    // Hemisphere slices x 2 sides x steps (4x6 = 48 taps static, 3x4 = 24 taps under multi-frame TAA).
    [unroll]
    for (int slice = 0; slice < VBAO_SLICE_COUNT; ++slice) {
        float phi = ((float(slice) + sliceJitter) * VBAO_INV_SLICES) * kPi;
        float cosPhi, sinPhi;
        sincos(phi, sinPhi, cosPhi);

        float3 dirVec = float3(cosPhi, sinPhi, 0.0);
        float2 uvDir  = float2(cosPhi, -sinPhi) * g_invResolution;

        float3 orthoDir = dirVec - dot(dirVec, V) * V;
        float3 T_slice  = orthoDir * rsqrt(max(dot(orthoDir, orthoDir), 1e-8));
        float3 axis     = normalize(cross(T_slice, V));

        float3 projN    = N - axis * dot(N, axis);
        float  projNLen = max(length(projN), 1e-5);
        float3 projNHat = projN * rcp(projNLen);
        float3 T_n      = cross(projNHat, axis);

        float vnUnit = dot(V, projNHat);
        float vtUnit = dot(V, T_n);

        uint bitmask = 0u;
        float sJit = frac(stepJitter + float(slice) * 0.61803398875);

        [unroll]
        for (int sideIdx = 0; sideIdx < 2; ++sideIdx) {
            float side = (sideIdx == 0) ? 1.0 : -1.0;
            float horizonU = (sideIdx == 0) ? 1.0 : 0.0;
            float2 sideUvDir = uvDir * side;

            // Hoist all depth fetches ahead of the dependent bitmask loop so hardware batches
            // texture loads instead of serializing them behind per-step continue guards.
            float  sDistPx[VBAO_STEP_COUNT];
            float2 sTapUv[VBAO_STEP_COUNT];
            float  sDepth[VBAO_STEP_COUNT];
            [unroll]
            for (int s = 0; s < VBAO_STEP_COUNT; ++s) {
                float t0 = (float(s) + sJit) * VBAO_INV_STEPS;
                float dp = max(1.25 + float(s) * VBAO_MIN_STEP_INC, (t0 * t0) * effectiveRadiusPx);
                sDistPx[s] = dp;
                float2 uv = sampleUv + dp * sideUvDir;
                sTapUv[s] = uv;
                if (dp <= effectiveRadiusPx) {
                    float rawMip = log2(max(dp * 0.25, 1.0)) - g_mipBias;
                    if (rawMip < 0.5) {
                        float dFull = tDepthFull.SampleLevel(sPoint, uv, 0);
                        sDepth[s] = (dFull > 0.001 && dFull < 65000.0) ? dFull : 65000.0;
                    } else {
                        sDepth[s] = tDepthMip.SampleLevel(sPoint, uv, clamp(rawMip - 1.0, 0.0, 3.0));
                    }
                } else {
                    sDepth[s] = 65000.0;
                }
            }

            // March outside-in so each occluder's upper body span is known by the time
            // we evaluate its lower contact edge, using only 3 scalar registers (zero extra fetches).
            float prevZ  = -1e6;
            float runFn0 = 0.0;
            float runFt0 = 0.0;

            [unroll]
            for (int step = VBAO_STEP_COUNT - 1; step >= 0; --step) {
                float distPx = sDistPx[step];
                float2 tapUv = sTapUv[step];
                float sz = sDepth[step];
                if (distPx > effectiveRadiusPx) continue;

                float3 S_front = float3(tapUv * ndcScale + ndcBias, -1.0) * sz;
                float3 D_front = S_front - P_biased;
                float  distSq  = dot(D_front, D_front);

                float normD2 = distSq * invR2;
                if (normD2 >= 1.0) { prevZ = -1e6; continue; }

                float fnRaw = dot(D_front, projNHat);
                // Reject samples at or behind the geometric tangent plane so wet raindrop normal
                // maps tilting N sideways never self-occlude against flat/convex car panels.
                if (fnRaw <= 0.0 || dot(D_front, T_slice) * side <= 0.0 ||
                    (hasGeom && dot(D_front, nGeomSaved) <= 0.0)) {
                    prevZ = -1e6;
                    continue;
                }

                // Exact cosine-weighted sector mapping: u = 0.5 + 0.5 * sin(gamma)
                float ftRaw = dot(D_front, T_n);

                float spanSq = 0.0;
                if (abs(sz - prevZ) < contDepthThresh) {
                    float dFn = fnRaw - runFn0;
                    float dFt = ftRaw - runFt0;
                    spanSq = dFn * dFn + dFt * dFt;
                } else {
                    runFn0 = fnRaw;
                    runFt0 = ftRaw;
                }
                prevZ = sz;

                // Contiguous world-space occluder extent: 0.16m^2 (0.0256) -> 0.354m^2 (0.1256).
                float solidness = saturate((spanSq - 0.0256) * 10.0);
                float thick     = lerp(thinThick, solidThick, solidness);

                float ft    = ftRaw * rsqrt(fnRaw * fnRaw + ftRaw * ftRaw);
                float uf    = 0.5 + 0.5 * ft;

                float bnRaw = fnRaw - vnUnit * thick;
                float ub    = horizonU;
                if (bnRaw > 0.0) {
                    float btRaw = ftRaw - vtUnit * thick;
                    ub = 0.5 + 0.5 * (btRaw * rsqrt(bnRaw * bnRaw + btRaw * btRaw));
                }

                // Hybrid distance falloff: linear (1 - normD2) on grounded solid grazing floors,
                // tighter ~(1 - normD2)^1.5 curve on steep surfaces and thin floating objects.
                float falloff = (1.0 - normD2) * (1.0 - 0.5 * normD2 * (1.0 - solidness * grazing));
                uf = lerp(ub, uf, falloff);

                float u0 = min(uf, ub);
                float u1 = max(uf, ub);
                if (u1 - u0 > 0.003) {
                    uint a = (uint)clamp(u0 * 32.0 + bitDither, 0.0, 32.0);
                    uint c = (uint)clamp(u1 * 32.0 + bitDither, 0.0, 32.0);
                    uint mHi = (c >= 32u) ? 0xFFFFFFFFu : ((1u << c) - 1u);
                    uint mLo = (a >= 32u) ? 0xFFFFFFFFu : ((1u << a) - 1u);
                    bitmask |= (mHi & ~mLo);
                }
            }
        }

        float sliceVis = 1.0 - float(countbits(bitmask)) * (1.0 / 32.0);
        visSum += sliceVis * projNLen;
        weightSum += projNLen;
    }

    float ao = saturate(visSum * rcp(max(weightSum, 1e-5)));
    if (isFoliage) {
        float farFade = saturate((zC - 12.0) * (1.0 / 45.0));
        ao = lerp(ao, 1.0, 0.55 * farFade);
    }
    uAoRaw[dtid.xy] = ao;
}
)HLSL";

constexpr char kVbaoDenoiseCsHlsl[] = R"HLSL(
cbuffer VbaoCB : register(b0) {
    float2 g_focalLen;
    float2 g_invFocalLen;
    float2 g_resolution;
    float2 g_invResolution;
    float2 g_aoResolution;
    float2 g_invAoResolution;
    float4 g_viewAxisX;
    float4 g_viewAxisY;
    float4 g_viewAxisZ;
    float  g_effectRadius;
    float  g_maxScreenRadiusPx;
    float  g_thickness;
    float  g_thicknessDistScale;
    float  g_normalBias;
    float  g_powerExponent;
    float  g_contrast;
    float  g_multiBounceStrength;
    float  g_mipBias;
    float  g_depthSharpness;
    uint2  g_fullResInt;
    uint2  g_aoResInt;
    float  g_maxThickness;
    uint   g_discardSky;
    uint   g_temporalActive;
    uint   g_temporalFrameIndex;
    uint   g_temporalReset;
    float  g_temporalPad;
};

Texture2D<float>   tAoRaw     : register(t0);
Texture2D<uint2>   tHalfGuide : register(t1);
RWTexture2D<float> uAoDen     : register(u0);

float3 UnpackNormal(uint p) {
    float3 q = float3(p & 1023u, (p >> 10u) & 1023u, (p >> 20u) & 1023u) * (1.0 / 1023.0);
    return q * 2.0 - 1.0;
}

static const int kTileW = 16;
#if RU_VBAO_TEMPORAL
static const int kHalo  = 1;
#else
static const int kHalo  = 2;
#endif
static const int kBufW  = kTileW + 2 * kHalo; // 18 when temporal (3x3), 20 when static (5x5)

groupshared float gs_ao[kBufW][kBufW];
groupshared float gs_z[kBufW][kBufW];
groupshared uint  gs_n[kBufW][kBufW];
groupshared float gs_aoH[kBufW][kTileW];

[numthreads(16, 16, 1)]
void CS_VbaoDenoise(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    int2 tileOrigin   = int2(gid.xy) * kTileW - int2(kHalo, kHalo);
    int2 maxAoCoord   = int2(g_aoResInt) - 1;

    uint flatId = gtid.y * 16u + gtid.x;
    [unroll]
    for (uint idx = flatId; idx < uint(kBufW * kBufW); idx += 256u) {
        int ly = int(idx / uint(kBufW));
        int lx = int(idx - uint(ly * kBufW));
        int2 ac = clamp(tileOrigin + int2(lx, ly), int2(0, 0), maxAoCoord);
        gs_ao[ly][lx] = tAoRaw.Load(int3(ac, 0));
        uint2 guide   = tHalfGuide.Load(int3(ac, 0));
        gs_z[ly][lx]  = asfloat(guide.x);
        gs_n[ly][lx]  = guide.y;
    }
    GroupMemoryBarrierWithGroupSync();

    static const float kG[3] = { 1.0, 0.90, 0.50 };

    // Stage 1: Horizontal 5-tap plane-compensated depth-chained + raindrop-safe normal bilateral blur
    [unroll]
    for (uint idx2 = flatId; idx2 < uint(kBufW * kTileW); idx2 += 256u) {
        int ly = int(idx2 / uint(kTileW));
        int ox = int(idx2 - uint(ly * kTileW));
        int lx = ox + kHalo;
        float zC  = gs_z[ly][lx];
        float aoC = gs_ao[ly][lx];
        if (!isfinite(zC) || zC <= 0.01 || zC > 10000.0) {
            gs_aoH[ly][ox] = 1.0;
        } else {
            float3 nC = UnpackNormal(gs_n[ly][lx]);
            float sharp = g_depthSharpness * rcp(max(zC, 0.5));
            float dzL = zC - gs_z[ly][lx - 1];
            float dzR = gs_z[ly][lx + 1] - zC;
            float slopeX = (abs(dzL) < abs(dzR)) ? dzL : dzR;
            if (abs(slopeX) > 0.08 * zC) slopeX = 0.0;
            float aoSum = aoC;
            float wSum  = 1.0;
            [unroll]
            for (int side = -1; side <= 1; side += 2) {
                float chainZ = 1.0;
                [unroll]
                for (int r = 1; r <= kHalo; ++r) {
                    int sx = lx + side * r;
                    float zExp = zC + slopeX * float(side * r);
                    float dz = abs(gs_z[ly][sx] - zExp) * sharp;
                    float wZ = exp2(-dz * dz * 16.0);
                    float wN = saturate((dot(nC, UnpackNormal(gs_n[ly][sx])) - 0.35) * (1.0 / 0.45));
                    chainZ = min(chainZ, wZ);
                    float w = kG[r] * chainZ * wN;
                    aoSum += gs_ao[ly][sx] * w;
                    wSum  += w;
                }
            }
            gs_aoH[ly][ox] = aoSum * rcp(wSum);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (dtid.x >= g_aoResInt.x || dtid.y >= g_aoResInt.y) return;

    // Stage 2: Vertical 5-tap plane-compensated depth-chained + raindrop-safe normal bilateral blur
    int ox = int(gtid.x);
    int ly = int(gtid.y) + kHalo;
    int lx = ox + kHalo;
    float zC = gs_z[ly][lx];
    if (!isfinite(zC) || zC <= 0.01 || zC > 10000.0) {
        uAoDen[dtid.xy] = 1.0;
        return;
    }

    float3 nC = UnpackNormal(gs_n[ly][lx]);
    float sharp = g_depthSharpness * rcp(max(zC, 0.5));
    float dzU = zC - gs_z[ly - 1][lx];
    float dzD = gs_z[ly + 1][lx] - zC;
    float slopeY = (abs(dzU) < abs(dzD)) ? dzU : dzD;
    if (abs(slopeY) > 0.08 * zC) slopeY = 0.0;
    float aoSum = gs_aoH[ly][ox];
    float wSum  = 1.0;
    [unroll]
    for (int side = -1; side <= 1; side += 2) {
        float chainZ = 1.0;
        [unroll]
        for (int r = 1; r <= kHalo; ++r) {
            int sy = ly + side * r;
            float zExp = zC + slopeY * float(side * r);
            float dz = abs(gs_z[sy][lx] - zExp) * sharp;
            float wZ = exp2(-dz * dz * 16.0);
            float wN = saturate((dot(nC, UnpackNormal(gs_n[sy][lx])) - 0.35) * (1.0 / 0.45));
            chainZ = min(chainZ, wZ);
            float w = kG[r] * chainZ * wN;
            aoSum += gs_aoH[sy][ox] * w;
            wSum  += w;
        }
    }
    uAoDen[dtid.xy] = saturate(aoSum * rcp(wSum));
}
)HLSL";

constexpr char kVbaoTemporalCsHlsl[] = R"HLSL(
cbuffer VbaoCB : register(b0) {
    float2 g_focalLen;
    float2 g_invFocalLen;
    float2 g_resolution;
    float2 g_invResolution;
    float2 g_aoResolution;
    float2 g_invAoResolution;
    float4 g_viewAxisX;
    float4 g_viewAxisY;
    float4 g_viewAxisZ;
    float  g_effectRadius;
    float  g_maxScreenRadiusPx;
    float  g_thickness;
    float  g_thicknessDistScale;
    float  g_normalBias;
    float  g_powerExponent;
    float  g_contrast;
    float  g_multiBounceStrength;
    float  g_mipBias;
    float  g_depthSharpness;
    uint2  g_fullResInt;
    uint2  g_aoResInt;
    float  g_maxThickness;
    uint   g_discardSky;
    uint   g_temporalActive;
    uint   g_temporalFrameIndex;
    uint   g_temporalReset;
    float  g_temporalPad;
};

Texture2D<float>   tCurrAo     : register(t0);
Texture2D<uint2>   tHalfGuide  : register(t1);
Texture2D<float2>  tMv         : register(t2);
Texture2D<float>   tPrevAo     : register(t3);
Texture2D<uint2>   tPrevGuide  : register(t4);
SamplerState       sLinearClamp : register(s0);

RWTexture2D<float> uOutAo      : register(u0);
RWTexture2D<uint2> uOutGuide   : register(u1);

float3 UnpackNormal(uint p) {
    float3 q = float3(p & 1023u, (p >> 10u) & 1023u, (p >> 20u) & 1023u) * (1.0 / 1023.0);
    return q * 2.0 - 1.0;
}

[numthreads(8, 8, 1)]
void CS_VbaoTemporal(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_aoResInt.x || dtid.y >= g_aoResInt.y) {
        return;
    }

    int2 px = int2(dtid.xy);
    int2 maxAo = int2(g_aoResInt) - 1;
    uint2 curGuide = tHalfGuide.Load(int3(px, 0));
    uOutGuide[dtid.xy] = curGuide;

    float zC = asfloat(curGuide.x);
    if (!isfinite(zC) || zC <= 0.01 || zC > 10000.0) {
        uOutAo[dtid.xy] = 1.0;
        return;
    }

    float currAo = tCurrAo.Load(int3(px, 0));
    float minAo = currAo;
    float maxAoVal = currAo;
    float m1 = 0.0;
    float m2 = 0.0;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 sp = clamp(px + int2(dx, dy), int2(0, 0), maxAo);
            float v = tCurrAo.Load(int3(sp, 0));
            minAo = min(minAo, v);
            maxAoVal = max(maxAoVal, v);
            m1 += v;
            m2 += v * v;
        }
    }
    m1 *= (1.0 / 9.0);
    m2 *= (1.0 / 9.0);
    float sigma = sqrt(max(m2 - m1 * m1, 0.0));
    float clampMin = max(minAo, m1 - 1.35 * sigma);
    float clampMax = min(maxAoVal, m1 + 1.35 * sigma);

    if (g_temporalReset != 0u) {
        uOutAo[dtid.xy] = currAo;
        return;
    }

    uint2 fullPx = min(dtid.xy * 2u, g_fullResInt - 1u);
    float2 mv = tMv.Load(int3(fullPx, 0));
    if (!all(isfinite(mv))) {
        uOutAo[dtid.xy] = currAo;
        return;
    }

    float2 uv = (float2(dtid.xy) + 0.5) * g_invAoResolution;
    float2 prevUv = uv + mv;
    if (any(prevUv < 0.0) || any(prevUv > 1.0)) {
        uOutAo[dtid.xy] = currAo;
        return;
    }

    float3 nC = UnpackNormal(curGuide.y);
    float2 pPos = prevUv * g_aoResolution - 0.5;
    int2 pBase = int2(floor(pPos));

    float minRelDz = 10.0;
    float maxNdot = -1.0;
    [unroll]
    for (int py = 0; py <= 1; ++py) {
        [unroll]
        for (int pxOff = 0; pxOff <= 1; ++pxOff) {
            int2 pCoord = clamp(pBase + int2(pxOff, py), int2(0, 0), maxAo);
            uint2 pg = tPrevGuide.Load(int3(pCoord, 0));
            float pz = asfloat(pg.x);
            if (pz > 0.01 && pz <= 10000.0) {
                float relDz = abs(pz - zC) * rcp(max(zC, 0.25));
                minRelDz = min(minRelDz, relDz);
                maxNdot = max(maxNdot, dot(nC, UnpackNormal(pg.y)));
            }
        }
    }

    float depthReject = saturate((minRelDz - 0.04) * 8.0);
    float normalReject = saturate((0.80 - maxNdot) * 4.0);
    float reject = saturate(max(depthReject, normalReject));

    float prevAo = tPrevAo.SampleLevel(sLinearClamp, prevUv, 0.0);
    float clampedPrev = clamp(prevAo, clampMin, clampMax);

    float mvPxLen = length(mv * g_aoResolution);
    float motionReject = saturate(mvPxLen * 0.05);
    float baseAlpha = lerp(0.16, 0.45, motionReject);
    float alpha = lerp(baseAlpha, 1.0, reject);

    uOutAo[dtid.xy] = saturate(lerp(clampedPrev, currAo, alpha));
}
)HLSL";

constexpr char kVbaoUpsamplePsHlsl[] = R"HLSL(
cbuffer VbaoCB : register(b0) {
    float2 g_focalLen;
    float2 g_invFocalLen;
    float2 g_resolution;
    float2 g_invResolution;
    float2 g_aoResolution;
    float2 g_invAoResolution;
    float4 g_viewAxisX;
    float4 g_viewAxisY;
    float4 g_viewAxisZ;
    float  g_effectRadius;
    float  g_maxScreenRadiusPx;
    float  g_thickness;
    float  g_thicknessDistScale;
    float  g_normalBias;
    float  g_powerExponent;
    float  g_contrast;
    float  g_multiBounceStrength;
    float  g_mipBias;
    float  g_depthSharpness;
    uint2  g_fullResInt;
    uint2  g_aoResInt;
    float  g_maxThickness;
    uint   g_discardSky;
    uint   g_temporalActive;
    uint   g_temporalFrameIndex;
    uint   g_temporalReset;
    float  g_temporalPad;
};

Texture2D<float>  tAoDen     : register(t0);
Texture2D<float>  tDepthFull : register(t1);
Texture2D<float4> tGB0       : register(t2);
Texture2D<float4> tGB1       : register(t3);
Texture2D<uint2>  tHalfGuide : register(t4);

float3 UnpackNormal(uint p) {
    float3 q = float3(p & 1023u, (p >> 10u) & 1023u, (p >> 20u) & 1023u) * (1.0 / 1023.0);
    return q * 2.0 - 1.0;
}

float3 MultiBounceAO(float vis, float3 albedo) {
    float3 a =  2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c =  2.7552 * albedo + 0.6903;
    return saturate(max(vis, ((vis * a + b) * vis + c) * vis));
}

float4 PS_VbaoUpsample(float4 pos : SV_Position) : SV_Target0 {
    int2 fp = int2(pos.xy);
    float zC = tDepthFull.Load(int3(fp, 0));
    bool isSky = (!isfinite(zC) || zC <= 0.01 || zC > 10000.0);
    if (isSky && g_discardSky != 0u) {
        discard;
    }
    if (isSky) {
        return float4(1.0, 1.0, 1.0, 1.0);
    }
    int2 maxF = int2(g_fullResInt) - 1;
    int sx = ((fp.x & 1) != 0) ? -1 : 1;
    int sy = ((fp.y & 1) != 0) ? -1 : 1;
    float zX = tDepthFull.Load(int3(clamp(fp + int2(sx, 0), int2(0, 0), maxF), 0));
    float zY = tDepthFull.Load(int3(clamp(fp + int2(0, sy), int2(0, 0), maxF), 0));
    float dzdx = (zX > 0.01 && zX <= 10000.0) ? ((zX - zC) * float(sx)) : 0.0;
    float dzdy = (zY > 0.01 && zY <= 10000.0) ? ((zY - zC) * float(sy)) : 0.0;
    if (!isfinite(dzdx) || abs(dzdx) > 0.04 * zC) dzdx = 0.0;
    if (!isfinite(dzdy) || abs(dzdy) > 0.04 * zC) dzdy = 0.0;

    float3 nCRaw = tGB0.Load(int3(fp, 0)).xyz * 2.0 - 1.0;
    float3 nC = (dot(nCRaw, nCRaw) > 1e-6) ? normalize(nCRaw) : float3(0.0, 1.0, 0.0);
    float sharp = g_depthSharpness * rcp(max(zC, 0.5));

    int2 base = fp >> 1;
    int2 odd  = fp & 1;
    int2 maxH = int2(g_aoResInt) - 1;

    static const int2 kOff[4] = { int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1) };
    float wx0 = (odd.x == 0) ? 0.85 : 0.50;
    float wx1 = 1.0 - wx0;
    float wy0 = (odd.y == 0) ? 0.85 : 0.50;
    float wy1 = 1.0 - wy0;
    float bw[4] = { wx0 * wy0, wx1 * wy0, wx0 * wy1, wx1 * wy1 };

    float aoSum = 0.0;
    float wSum  = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        int2 hc = clamp(base + kOff[i], int2(0, 0), maxH);
        int2 fc = hc * 2;
        float sAo = tAoDen.Load(int3(hc, 0));
        uint2 guide = tHalfGuide.Load(int3(hc, 0));
        float sZ = asfloat(guide.x);
        float3 sN = UnpackNormal(guide.y);
        float zExp = zC + float(fc.x - fp.x) * dzdx + float(fc.y - fp.y) * dzdy;
        float dz = abs(sZ - zExp) * sharp;
        float wN = saturate((dot(nC, sN) - 0.35) * (1.0 / 0.45));
        float w = bw[i] * exp2(-dz * dz * 16.0) * wN + 1e-5;
        aoSum += sAo * w;
        wSum  += w;
    }

    float rawVis = saturate(aoSum * rcp(wSum));
    float3 aoRgb = rawVis.xxx;
    if (g_multiBounceStrength > 0.0) {
        float3 gb1 = tGB1.Load(int3(fp, 0)).rgb;
        float3 mb = MultiBounceAO(rawVis, gb1 * gb1);
        aoRgb = lerp(aoRgb, mb, g_multiBounceStrength);
    }
    aoRgb = pow(max(aoRgb, 1e-5), g_powerExponent);
    return float4(aoRgb, 1.0);
}
)HLSL";

// ============================================================================
// State & Hook Storage (Zero thread_local, Trivially Destructible Statics)
// ============================================================================

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::NoDestruct<SafetyHookMid>    g_drawViewHbaoMidHook{};
ru::NoDestruct<SafetyHookInline> g_drawHbaoHook{};
ru::NoDestruct<SafetyHookInline> g_hbaoInitHook{};
ru::NoDestruct<SafetyHookInline> g_hbaoDestroyHook{};

std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_shuttingDown{false};
std::atomic<bool>     g_vbaoEnabled{false};
std::atomic<bool>     g_lazyHbaoArmed{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<int>      g_lastLoggedState{-1}; // -1=unlogged, 0=stock, 1=vbao

struct DeferredHbaoInitState {
    bool                                    valid     = false;
    void*                                   arena     = nullptr;
    void*                                   assetPtr  = nullptr;
    uint32_t                                viewCount = 0u;
    std::array<HbaoViewSize, kMaxSavedHbaoViews> sizes{};
};

SRWLOCK               g_deferredHbaoLock = SRWLOCK_INIT;
SRWLOCK               g_hbaoSystemLock   = SRWLOCK_INIT;
DeferredHbaoInitState g_deferredHbao{};

ru::seh::FaultSite g_vbaoSehFault{"Vbao::MemoryAccess"};

struct CapturedViewGBuffer {
    bool valid = false;
    uint32_t viewIndex = 0;
    const void* gb0Tex = nullptr;
    const void* gb1Tex = nullptr;
    const void* gb2Tex = nullptr;
};

SRWLOCK g_captureLock = SRWLOCK_INIT;
CapturedViewGBuffer g_capturedView{};

struct VbaoD3DResources {
    ID3D11Device*             device            = nullptr;
    ID3D11VertexShader*       vs                = nullptr;
    ID3D11ComputeShader*      csPrefilter       = nullptr;
    ID3D11ComputeShader*      csMain            = nullptr;
    ID3D11ComputeShader*      csMainTemporal    = nullptr;
    ID3D11ComputeShader*      csDenoise         = nullptr;
    ID3D11ComputeShader*      csDenoiseTemporal = nullptr;
    ID3D11ComputeShader*      csTemporal        = nullptr;
    ID3D11PixelShader*        psUpsample        = nullptr;
    ID3D11Buffer*             cbPrefilter       = nullptr;
    ID3D11Buffer*             cbVbao            = nullptr;
    ID3D11SamplerState*       pointClamp        = nullptr;
    ID3D11SamplerState*       linearClamp       = nullptr;
    ID3D11RasterizerState*    rs                = nullptr;
    ID3D11DepthStencilState*  ds                = nullptr;
    ID3D11BlendState*         bsMultiply        = nullptr;
    ID3D11BlendState*         bsOpaque          = nullptr;
    ID3D11Texture2D*          blackTex          = nullptr;
    ID3D11ShaderResourceView* blackSrv          = nullptr;

    uint32_t                  width                = 0;
    uint32_t                  height               = 0;
    uint32_t                  aoWidth              = 0;
    uint32_t                  aoHeight             = 0;
    ID3D11Texture2D*          depthPyrTex          = nullptr;
    ID3D11ShaderResourceView* depthPyrSrv          = nullptr;
    ID3D11UnorderedAccessView* depthPyrUav[kDepthPyramidMips]{};
    ID3D11Texture2D*          halfGuideTex         = nullptr;
    ID3D11ShaderResourceView* halfGuideSrv         = nullptr;
    ID3D11UnorderedAccessView* halfGuideUav        = nullptr;
    ID3D11Texture2D*          aoRawTex             = nullptr;
    ID3D11ShaderResourceView* aoRawSrv             = nullptr;
    ID3D11UnorderedAccessView* aoRawUav            = nullptr;
    ID3D11Texture2D*          aoDenTex             = nullptr;
    ID3D11ShaderResourceView* aoDenSrv             = nullptr;
    ID3D11UnorderedAccessView* aoDenUav            = nullptr;

    ID3D11Texture2D*           prevAoTex[2]{};
    ID3D11ShaderResourceView*  prevAoSrv[2]{};
    ID3D11UnorderedAccessView* prevAoUav[2]{};
    ID3D11Texture2D*           prevHalfDepthTex[2]{};
    ID3D11ShaderResourceView*  prevHalfDepthSrv[2]{};
    ID3D11UnorderedAccessView* prevHalfDepthUav[2]{};
    uint32_t                   temporalCurrIdx     = 0u;
    bool                       temporalHistoryValid = false;
    int32_t                    lastDebugAoIdx      = -1;
};

SRWLOCK g_d3dLock = SRWLOCK_INIT;
VbaoD3DResources g_d3d{};
bool g_compileFailed = false;
const ID3D11Device* g_failedDevice = nullptr;

void ReleaseResolutionTargetsLocked() noexcept {
    for (uint32_t i = 0; i < 2u; ++i) {
        SafeRelease(g_d3d.prevHalfDepthUav[i]);
        SafeRelease(g_d3d.prevHalfDepthSrv[i]);
        SafeRelease(g_d3d.prevHalfDepthTex[i]);
        SafeRelease(g_d3d.prevAoUav[i]);
        SafeRelease(g_d3d.prevAoSrv[i]);
        SafeRelease(g_d3d.prevAoTex[i]);
    }
    g_d3d.temporalCurrIdx      = 0u;
    g_d3d.temporalHistoryValid = false;
    g_d3d.lastDebugAoIdx       = -1;

    for (uint32_t i = 0; i < kDepthPyramidMips; ++i) {
        SafeRelease(g_d3d.depthPyrUav[i]);
    }
    SafeRelease(g_d3d.depthPyrSrv);
    SafeRelease(g_d3d.depthPyrTex);

    SafeRelease(g_d3d.halfGuideUav);
    SafeRelease(g_d3d.halfGuideSrv);
    SafeRelease(g_d3d.halfGuideTex);

    SafeRelease(g_d3d.aoRawUav);
    SafeRelease(g_d3d.aoRawSrv);
    SafeRelease(g_d3d.aoRawTex);

    SafeRelease(g_d3d.aoDenUav);
    SafeRelease(g_d3d.aoDenSrv);
    SafeRelease(g_d3d.aoDenTex);

    g_d3d.width    = 0;
    g_d3d.height   = 0;
    g_d3d.aoWidth  = 0;
    g_d3d.aoHeight = 0;
}

void ReleaseAllD3DResourcesLocked() noexcept {
    ReleaseResolutionTargetsLocked();
    SafeRelease(g_d3d.blackSrv);
    SafeRelease(g_d3d.blackTex);
    SafeRelease(g_d3d.bsOpaque);
    SafeRelease(g_d3d.bsMultiply);
    SafeRelease(g_d3d.ds);
    SafeRelease(g_d3d.rs);
    SafeRelease(g_d3d.linearClamp);
    SafeRelease(g_d3d.pointClamp);
    SafeRelease(g_d3d.cbVbao);
    SafeRelease(g_d3d.cbPrefilter);
    SafeRelease(g_d3d.psUpsample);
    SafeRelease(g_d3d.csTemporal);
    SafeRelease(g_d3d.csDenoiseTemporal);
    SafeRelease(g_d3d.csDenoise);
    SafeRelease(g_d3d.csMainTemporal);
    SafeRelease(g_d3d.csMain);
    SafeRelease(g_d3d.csPrefilter);
    SafeRelease(g_d3d.vs);
    SafeRelease(g_d3d.device);
}

constexpr D3D_SHADER_MACRO kMacrosVbaoStatic[] = {
    { "RU_VBAO_TEMPORAL", "0" },
    { nullptr, nullptr },
};
constexpr D3D_SHADER_MACRO kMacrosVbaoTemporal[] = {
    { "RU_VBAO_TEMPORAL", "1" },
    { nullptr, nullptr },
};

bool EnsureStaticResourcesLocked(ID3D11Device* dev) noexcept {
    if (g_d3d.device == dev && g_d3d.psUpsample != nullptr) {
        return true;
    }
    if ((g_d3d.device != nullptr && g_d3d.device != dev) ||
        (g_failedDevice != nullptr && g_failedDevice != dev)) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = false;
        g_failedDevice  = nullptr;
    }
    if (g_compileFailed) {
        return false;
    }

    ID3DBlob* vsBlob       = nullptr;
    ID3DBlob* prefBlob     = nullptr;
    ID3DBlob* mainBlob     = nullptr;
    ID3DBlob* mainTempBlob = nullptr;
    ID3DBlob* denBlob      = nullptr;
    ID3DBlob* denTempBlob  = nullptr;
    ID3DBlob* tempBlob     = nullptr;
    ID3DBlob* upsBlob      = nullptr;

    const bool compiled =
        CompileHlslShader("Vbao", kVbaoVsHlsl, sizeof(kVbaoVsHlsl) - 1,
                          "VS_VbaoFullscreen", "VS_VbaoFullscreen", "vs_5_0", vsBlob) &&
        CompileHlslShader("Vbao", kVbaoPrefilterCsHlsl, sizeof(kVbaoPrefilterCsHlsl) - 1,
                          "CS_VbaoPrefilterDepth", "CS_VbaoPrefilterDepth", "cs_5_0", prefBlob) &&
        CompileHlslShader("Vbao", kVbaoMainCsHlsl, sizeof(kVbaoMainCsHlsl) - 1,
                          "CS_VbaoMain_Static", "CS_VbaoMain", "cs_5_0", mainBlob, kMacrosVbaoStatic) &&
        CompileHlslShader("Vbao", kVbaoMainCsHlsl, sizeof(kVbaoMainCsHlsl) - 1,
                          "CS_VbaoMain_Temporal", "CS_VbaoMain", "cs_5_0", mainTempBlob, kMacrosVbaoTemporal) &&
        CompileHlslShader("Vbao", kVbaoDenoiseCsHlsl, sizeof(kVbaoDenoiseCsHlsl) - 1,
                          "CS_VbaoDenoise_Static", "CS_VbaoDenoise", "cs_5_0", denBlob, kMacrosVbaoStatic) &&
        CompileHlslShader("Vbao", kVbaoDenoiseCsHlsl, sizeof(kVbaoDenoiseCsHlsl) - 1,
                          "CS_VbaoDenoise_Temporal", "CS_VbaoDenoise", "cs_5_0", denTempBlob, kMacrosVbaoTemporal) &&
        CompileHlslShader("Vbao", kVbaoTemporalCsHlsl, sizeof(kVbaoTemporalCsHlsl) - 1,
                          "CS_VbaoTemporal", "CS_VbaoTemporal", "cs_5_0", tempBlob) &&
        CompileHlslShader("Vbao", kVbaoUpsamplePsHlsl, sizeof(kVbaoUpsamplePsHlsl) - 1,
                          "PS_VbaoUpsample", "PS_VbaoUpsample", "ps_5_0", upsBlob);

    if (!compiled) {
        SafeRelease(vsBlob);
        SafeRelease(prefBlob);
        SafeRelease(mainBlob);
        SafeRelease(mainTempBlob);
        SafeRelease(denBlob);
        SafeRelease(denTempBlob);
        SafeRelease(tempBlob);
        SafeRelease(upsBlob);
        g_compileFailed = true;
        g_failedDevice  = dev;
        return false;
    }

    bool ok = true;
    ok = ok && SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_d3d.vs));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(prefBlob->GetBufferPointer(), prefBlob->GetBufferSize(), nullptr, &g_d3d.csPrefilter));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(mainBlob->GetBufferPointer(), mainBlob->GetBufferSize(), nullptr, &g_d3d.csMain));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(mainTempBlob->GetBufferPointer(), mainTempBlob->GetBufferSize(), nullptr, &g_d3d.csMainTemporal));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(denBlob->GetBufferPointer(), denBlob->GetBufferSize(), nullptr, &g_d3d.csDenoise));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(denTempBlob->GetBufferPointer(), denTempBlob->GetBufferSize(), nullptr, &g_d3d.csDenoiseTemporal));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(tempBlob->GetBufferPointer(), tempBlob->GetBufferSize(), nullptr, &g_d3d.csTemporal));
    ok = ok && SUCCEEDED(dev->CreatePixelShader(upsBlob->GetBufferPointer(), upsBlob->GetBufferSize(), nullptr, &g_d3d.psUpsample));

    SafeRelease(vsBlob);
    SafeRelease(prefBlob);
    SafeRelease(mainBlob);
    SafeRelease(mainTempBlob);
    SafeRelease(denBlob);
    SafeRelease(denTempBlob);
    SafeRelease(tempBlob);
    SafeRelease(upsBlob);

    if (ok) {
        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        cbDesc.ByteWidth = sizeof(PrefilterCB);
        ok = ok && SUCCEEDED(dev->CreateBuffer(&cbDesc, nullptr, &g_d3d.cbPrefilter));

        cbDesc.ByteWidth = sizeof(VbaoCB);
        ok = ok && SUCCEEDED(dev->CreateBuffer(&cbDesc, nullptr, &g_d3d.cbVbao));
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

        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        ok = ok && SUCCEEDED(dev->CreateSamplerState(&sd, &g_d3d.linearClamp));
    }

    if (ok) {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode        = D3D11_FILL_SOLID;
        rd.CullMode        = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &g_d3d.rs));

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable    = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.StencilEnable  = FALSE;
        ok = ok && SUCCEEDED(dev->CreateDepthStencilState(&dsd, &g_d3d.ds));

        // Hardware multiplicative composite onto m_hdrSceneRt (DestColor * SrcColor, preserving DestAlpha)
        D3D11_BLEND_DESC bdMul{};
        bdMul.RenderTarget[0].BlendEnable           = TRUE;
        bdMul.RenderTarget[0].SrcBlend              = D3D11_BLEND_DEST_COLOR;
        bdMul.RenderTarget[0].DestBlend             = D3D11_BLEND_ZERO;
        bdMul.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
        bdMul.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ZERO;
        bdMul.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ONE;
        bdMul.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
        bdMul.RenderTarget[0].RenderTargetWriteMask =
            D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        ok = ok && SUCCEEDED(dev->CreateBlendState(&bdMul, &g_d3d.bsMultiply));

        // Opaque blend for WorldViewMode_DynamicAO (0x14) debug view
        D3D11_BLEND_DESC bdOpq{};
        bdOpq.RenderTarget[0].BlendEnable           = FALSE;
        bdOpq.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok = ok && SUCCEEDED(dev->CreateBlendState(&bdOpq, &g_d3d.bsOpaque));
    }

    if (ok) {
        const uint32_t zeroPx = 0U;
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = 1;
        td.Height           = 1;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_IMMUTABLE;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initData{&zeroPx, 4, 0};
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, &initData, &g_d3d.blackTex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.blackTex, nullptr, &g_d3d.blackSrv));
    }

    if (!ok) {
        log::Error("Vbao: failed to create static D3D11 shaders/states.");
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        g_failedDevice  = dev;
        return false;
    }

    dev->AddRef();
    g_d3d.device   = dev;
    g_failedDevice = nullptr;
    return true;
}

bool EnsureResolutionTargetsLocked(ID3D11Device* dev, uint32_t w, uint32_t h) noexcept {
    if (w < 16U || h < 16U || w > 16384U || h > 16384U) {
        return false;
    }
    if (g_d3d.width == w && g_d3d.height == h && g_d3d.depthPyrTex != nullptr && g_d3d.aoDenTex != nullptr) {
        return true;
    }
    ReleaseResolutionTargetsLocked();

    const uint32_t aoW = (w + 1U) / 2U;
    const uint32_t aoH = (h + 1U) / 2U;

    bool ok = true;
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = aoW;
        td.Height           = aoH;
        td.MipLevels        = kDepthPyramidMips;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_R16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_d3d.depthPyrTex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.depthPyrTex, nullptr, &g_d3d.depthPyrSrv));
        for (uint32_t m = 0; ok && m < kDepthPyramidMips; ++m) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format             = DXGI_FORMAT_R16_FLOAT;
            ud.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = m;
            ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(g_d3d.depthPyrTex, &ud, &g_d3d.depthPyrUav[m]));
        }
    }

    if (ok) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = aoW;
        td.Height           = aoH;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_R32G32_UINT;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_d3d.halfGuideTex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.halfGuideTex, nullptr, &g_d3d.halfGuideSrv));
        ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(g_d3d.halfGuideTex, nullptr, &g_d3d.halfGuideUav));
    }

    auto createHalfR8 = [&](ID3D11Texture2D*& tex, ID3D11ShaderResourceView*& srv, ID3D11UnorderedAccessView*& uav) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = aoW;
        td.Height           = aoH;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(tex, nullptr, &srv));
        ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(tex, nullptr, &uav));
    };

    if (ok) createHalfR8(g_d3d.aoRawTex, g_d3d.aoRawSrv, g_d3d.aoRawUav);
    if (ok) createHalfR8(g_d3d.aoDenTex, g_d3d.aoDenSrv, g_d3d.aoDenUav);

    for (uint32_t i = 0; i < 2u && ok; ++i) {
        createHalfR8(g_d3d.prevAoTex[i], g_d3d.prevAoSrv[i], g_d3d.prevAoUav[i]);
        if (ok) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width            = aoW;
            td.Height           = aoH;
            td.MipLevels        = 1;
            td.ArraySize        = 1;
            td.Format           = DXGI_FORMAT_R32G32_UINT;
            td.SampleDesc.Count = 1;
            td.Usage            = D3D11_USAGE_DEFAULT;
            td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_d3d.prevHalfDepthTex[i]));
            ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.prevHalfDepthTex[i], nullptr, &g_d3d.prevHalfDepthSrv[i]));
            ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(g_d3d.prevHalfDepthTex[i], nullptr, &g_d3d.prevHalfDepthUav[i]));
        }
    }

    if (!ok) {
        log::Error("Vbao: failed to allocate %ux%u (half %ux%u) scratch targets.", w, h, aoW, aoH);
        ReleaseResolutionTargetsLocked();
        return false;
    }

    g_d3d.width    = w;
    g_d3d.height   = h;
    g_d3d.aoWidth  = aoW;
    g_d3d.aoHeight = aoH;
    return true;
}

// ============================================================================
// Complete D3D11 Immediate-Context State Guard (Graphics + Compute)
// ============================================================================

using ScopedD3D11State = ScopedD3dState<SavedCombinedD3dState<
    D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, kUpsampleSrvCount, 1u, 1u, 5u, kPrefilterUavCount, 1u, 1u, 0u, 0u, true, true>>;

// ============================================================================
// SEH Input Extraction from WorldRendererView & HbaoDrawParams
// ============================================================================

ID3D11ShaderResourceView* ReadTextureSrvSeh(const void* dx11Tex) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(dx11Tex);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return nullptr;
    }
    __try {
        auto* srv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(addr + kOffDx11TextureSrv);
        return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srv)) ? srv : nullptr;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        return nullptr;
    }
}

bool CaptureViewGBuffersSeh(uintptr_t viewAddr, CapturedViewGBuffer& out) noexcept {
    out = {};
    if (!ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        out.viewIndex = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.gb0Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB0Tex);
        out.gb1Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB1Tex);
        out.gb2Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB2Tex);
        out.valid     = ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.gb0Tex));
        return out.valid;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        out = {};
        return false;
    }
}

struct VbaoDrawInputs {
    uint32_t                  viewIndex     = 0u;
    ID3D11DeviceContext*      d3dCtx       = nullptr;
    ID3D11RenderTargetView*   dstRtv       = nullptr;
    ID3D11ShaderResourceView* depthSrv     = nullptr;
    ID3D11ShaderResourceView* gb0Srv       = nullptr;
    ID3D11ShaderResourceView* gb1Srv       = nullptr;
    ID3D11ShaderResourceView* gb2Srv       = nullptr;
    float                     viewMat[16]{};
    float                     fovY          = 1.0f;
    bool                      multiplyBlend = true;
    float                     hbaoRadius    = 1.0f;
    float                     hbaoContrast  = 1.4f;
    float                     hbaoPowerExp  = 1.0f;
};

bool ExtractVbaoInputsSeh(
    void* dx11RenderCtx,
    const void* hbaoDrawParams,
    const CapturedViewGBuffer& captured,
    VbaoDrawInputs& out) noexcept {
    out = {};
    const auto ctxAddr    = reinterpret_cast<uintptr_t>(dx11RenderCtx);
    const auto paramsAddr = reinterpret_cast<uintptr_t>(hbaoDrawParams);
    if (!ru::seh::IsPlausibleUserPtr(ctxAddr) || !ru::seh::IsPlausibleUserPtr(paramsAddr) || !captured.valid) {
        return false;
    }
    __try {
        const auto d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffDx11CtxD3dContext);
        const auto targetRt = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffHbaoTargetRt);
        const auto depthTex = *reinterpret_cast<const void* const*>(paramsAddr + kOffHbaoFullLinDepthTex);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) ||
            !ru::seh::IsPlausibleUserPtr(targetRt) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(depthTex))) {
            return false;
        }

        const auto dstRtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(targetRt + kOffDx11RtRtv0);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dstRtv))) {
            return false;
        }

        auto* depthSrv = ReadTextureSrvSeh(depthTex);
        auto* gb0Srv   = ReadTextureSrvSeh(captured.gb0Tex);
        if (!depthSrv || !gb0Srv) {
            return false;
        }

        out.viewIndex     = captured.viewIndex;
        out.d3dCtx        = d3dCtx;
        out.dstRtv        = dstRtv;
        out.depthSrv      = depthSrv;
        out.gb0Srv        = gb0Srv;
        out.gb1Srv        = ReadTextureSrvSeh(captured.gb1Tex);
        out.gb2Srv        = ReadTextureSrvSeh(captured.gb2Tex);
        std::memcpy(out.viewMat, reinterpret_cast<const void*>(paramsAddr + kOffHbaoViewMatrix), sizeof(out.viewMat));
        out.fovY          = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoFovY);
        out.multiplyBlend = (*reinterpret_cast<const uint8_t*>(paramsAddr + kOffHbaoMultiplyBlend) != 0U);
        out.hbaoRadius    = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoRadius);
        out.hbaoContrast  = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoContrast);
        out.hbaoPowerExp  = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoPowerExponent);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        out = {};
        return false;
    }
}

bool QuerySrvDimensions(ID3D11ShaderResourceView* srv, uint32_t& outW, uint32_t& outH) noexcept {
    outW = 0U;
    outH = 0U;
    if (!srv) {
        return false;
    }
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (!res) {
        return false;
    }
    ID3D11Texture2D* tex2d = nullptr;
    const HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d));
    res->Release();
    if (FAILED(hr) || !tex2d) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex2d->GetDesc(&desc);
    tex2d->Release();
    if (desc.Width < 16U || desc.Height < 16U) {
        return false;
    }
    outW = desc.Width;
    outH = desc.Height;
    return true;
}

bool AcquireVbaoSnapshot(
    ID3D11Device* dev,
    uint32_t w,
    uint32_t h,
    bool runTemporalPass,
    bool historyReset,
    VbaoD3DResources& snap,
    uint32_t& outReadIdx,
    uint32_t& outWriteIdx,
    bool& outPrevHistoryValid) noexcept {
    snap = {};
    outReadIdx = 0u;
    outWriteIdx = 0u;
    outPrevHistoryValid = false;
    bool ready = false;
    AcquireSRWLockExclusive(&g_d3dLock);
    if (EnsureStaticResourcesLocked(dev) && EnsureResolutionTargetsLocked(dev, w, h)) {
        if (runTemporalPass) {
            outReadIdx = g_d3d.temporalCurrIdx & 1u;
            outWriteIdx = outReadIdx ^ 1u;
            outPrevHistoryValid = g_d3d.temporalHistoryValid && !historyReset;
            g_d3d.temporalCurrIdx = outWriteIdx;
            g_d3d.temporalHistoryValid = true;
            g_d3d.lastDebugAoIdx = static_cast<int32_t>(outWriteIdx);
        } else {
            g_d3d.temporalHistoryValid = false;
            g_d3d.lastDebugAoIdx = -1;
        }

        snap = g_d3d;
        snap.vs->AddRef();
        snap.csPrefilter->AddRef();
        snap.csMain->AddRef();
        snap.csMainTemporal->AddRef();
        snap.csDenoise->AddRef();
        snap.csDenoiseTemporal->AddRef();
        snap.csTemporal->AddRef();
        snap.psUpsample->AddRef();
        snap.cbPrefilter->AddRef();
        snap.cbVbao->AddRef();
        snap.pointClamp->AddRef();
        snap.linearClamp->AddRef();
        snap.rs->AddRef();
        snap.ds->AddRef();
        snap.bsMultiply->AddRef();
        snap.bsOpaque->AddRef();
        snap.blackSrv->AddRef();
        snap.depthPyrSrv->AddRef();
        for (uint32_t m = 0; m < kDepthPyramidMips; ++m) {
            snap.depthPyrUav[m]->AddRef();
        }
        snap.halfGuideSrv->AddRef();
        snap.halfGuideUav->AddRef();
        snap.aoRawSrv->AddRef();
        snap.aoRawUav->AddRef();
        snap.aoDenSrv->AddRef();
        snap.aoDenUav->AddRef();
        for (uint32_t i = 0; i < 2u; ++i) {
            snap.prevAoSrv[i]->AddRef();
            snap.prevAoUav[i]->AddRef();
            snap.prevHalfDepthSrv[i]->AddRef();
            snap.prevHalfDepthUav[i]->AddRef();
        }
        ready = true;
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    return ready;
}

struct VbaoSnapshotGuard {
    VbaoD3DResources& s;
    ~VbaoSnapshotGuard() noexcept {
        for (uint32_t i = 0; i < 2u; ++i) {
            SafeRelease(s.prevHalfDepthUav[i]);
            SafeRelease(s.prevHalfDepthSrv[i]);
            SafeRelease(s.prevAoUav[i]);
            SafeRelease(s.prevAoSrv[i]);
        }
        SafeRelease(s.aoDenUav);
        SafeRelease(s.aoDenSrv);
        SafeRelease(s.aoRawUav);
        SafeRelease(s.aoRawSrv);
        SafeRelease(s.halfGuideUav);
        SafeRelease(s.halfGuideSrv);
        for (uint32_t m = 0; m < kDepthPyramidMips; ++m) {
            SafeRelease(s.depthPyrUav[m]);
        }
        SafeRelease(s.depthPyrSrv);
        SafeRelease(s.blackSrv);
        SafeRelease(s.bsOpaque);
        SafeRelease(s.bsMultiply);
        SafeRelease(s.ds);
        SafeRelease(s.rs);
        SafeRelease(s.linearClamp);
        SafeRelease(s.pointClamp);
        SafeRelease(s.cbVbao);
        SafeRelease(s.cbPrefilter);
        SafeRelease(s.psUpsample);
        SafeRelease(s.csTemporal);
        SafeRelease(s.csDenoiseTemporal);
        SafeRelease(s.csDenoise);
        SafeRelease(s.csMainTemporal);
        SafeRelease(s.csMain);
        SafeRelease(s.csPrefilter);
        SafeRelease(s.vs);
    }
};

bool BuildVbaoConstantBuffers(
    uint32_t w,
    uint32_t h,
    uint32_t aoW,
    uint32_t aoH,
    const VbaoDrawInputs& in,
    bool multiFrameTaa,
    uint32_t temporalFrameIdx,
    bool temporalReset,
    PrefilterCB& prefCb,
    VbaoCB& vbaoCb) noexcept {
    const float fovY = std::clamp(fb::SanitizeFinite(in.fovY, 1.0f), 0.05f, 3.0f);
    const float focalLenY = 1.0f / std::tan(fovY * 0.5f);
    const float focalLenX = focalLenY * (static_cast<float>(h) / static_cast<float>(w));
    if (!std::isfinite(focalLenX) || !std::isfinite(focalLenY) || focalLenX <= 1e-4f || focalLenY <= 1e-4f) {
        return false;
    }

    const float rawRadius   = fb::SanitizeFinite(in.hbaoRadius, 1.0f);
    const float rawContrast = fb::SanitizeFinite(in.hbaoContrast, 1.4f);
    const float rawPower    = fb::SanitizeFinite(in.hbaoPowerExp, 1.0f);

    prefCb = {};
    prefCb.fullRes[0] = w;
    prefCb.fullRes[1] = h;

    vbaoCb = {};
    vbaoCb.focalLen[0]        = focalLenX;
    vbaoCb.focalLen[1]        = focalLenY;
    vbaoCb.invFocalLen[0]     = 1.0f / focalLenX;
    vbaoCb.invFocalLen[1]     = 1.0f / focalLenY;
    vbaoCb.resolution[0]      = static_cast<float>(w);
    vbaoCb.resolution[1]      = static_cast<float>(h);
    vbaoCb.invResolution[0]   = 1.0f / static_cast<float>(w);
    vbaoCb.invResolution[1]   = 1.0f / static_cast<float>(h);
    vbaoCb.aoResolution[0]    = static_cast<float>(aoW);
    vbaoCb.aoResolution[1]    = static_cast<float>(aoH);
    vbaoCb.invAoResolution[0] = 1.0f / static_cast<float>(aoW);
    vbaoCb.invAoResolution[1] = 1.0f / static_cast<float>(aoH);

    // Frostbite's HbaoDrawParams::viewMatrix transforms world vectors via col-dot (row-vector mul(N, M)).
    vbaoCb.viewAxisX[0] = in.viewMat[0]; vbaoCb.viewAxisX[1] = in.viewMat[4]; vbaoCb.viewAxisX[2] = in.viewMat[8];  vbaoCb.viewAxisX[3] = 0.0f;
    vbaoCb.viewAxisY[0] = in.viewMat[1]; vbaoCb.viewAxisY[1] = in.viewMat[5]; vbaoCb.viewAxisY[2] = in.viewMat[9];  vbaoCb.viewAxisY[3] = 0.0f;
    vbaoCb.viewAxisZ[0] = in.viewMat[2]; vbaoCb.viewAxisZ[1] = in.viewMat[6]; vbaoCb.viewAxisZ[2] = in.viewMat[10]; vbaoCb.viewAxisZ[3] = 0.0f;

    vbaoCb.effectRadius        = std::clamp(rawRadius, 0.75f, 2.5f);
    vbaoCb.maxScreenRadiusPx   = static_cast<float>(w) * 0.08f;
    vbaoCb.thickness           = 0.25f * vbaoCb.effectRadius;
    vbaoCb.thicknessDistScale  = 0.015f;
    vbaoCb.maxThickness        = 0.55f * vbaoCb.effectRadius;
    vbaoCb.normalBias          = 0.0022f;
    // Fold Frostbite's HbaoContrast + HbaoPowerExponent into a monotonic power curve (never linear
    // subtraction 1 - (1 - vis) * contrast, which clips valid cosine-weighted crevices to 0.0).
    const float normContrast   = std::clamp(rawContrast * 0.82f, 0.9f, 1.6f);
    const float clampedPower   = std::clamp(rawPower, 0.85f, 1.6f);
    vbaoCb.powerExponent       = std::clamp(clampedPower * (0.45f + 0.55f * normContrast), 0.85f, 1.65f);
    vbaoCb.contrast            = normContrast;
    vbaoCb.multiBounceStrength = (in.gb1Srv != nullptr) ? 0.85f : 0.0f;
    vbaoCb.mipBias             = 0.5f;
    vbaoCb.depthSharpness      = 12.0f;
    vbaoCb.fullResInt[0]        = w;
    vbaoCb.fullResInt[1]        = h;
    vbaoCb.aoResInt[0]          = aoW;
    vbaoCb.aoResInt[1]          = aoH;
    vbaoCb.discardSky           = in.multiplyBlend ? 1u : 0u;
    vbaoCb.temporalActive       = multiFrameTaa ? 1u : 0u;
    vbaoCb.temporalFrameIndex   = multiFrameTaa ? (temporalFrameIdx & 15u) : 0u;
    vbaoCb.temporalReset        = temporalReset ? 1u : 0u;
    vbaoCb.temporalPad          = 0.0f;
    return true;
}

ID3D11ShaderResourceView* DispatchVbaoComputePasses(
    ID3D11DeviceContext* d3dCtx,
    const VbaoD3DResources& snap,
    uint32_t w,
    uint32_t h,
    ID3D11ShaderResourceView* depthSrv,
    ID3D11ShaderResourceView* gb0Srv,
    ID3D11ShaderResourceView* gb2Srv,
    bool multiFrameTaa,
    bool runTemporalPass,
    ID3D11ShaderResourceView* mvSrv,
    uint32_t readIdx,
    uint32_t writeIdx) noexcept {
    ID3D11ShaderResourceView*  const nullSrvs[5]{};
    ID3D11UnorderedAccessView* const nullUavs[kPrefilterUavCount]{};
    ID3D11Buffer*              const nullCb[1]   = {nullptr};
    ID3D11SamplerState*        const nullSamp[1] = {nullptr};
    UINT keepCounts[kPrefilterUavCount];
    for (UINT& kc : keepCounts) kc = ~0u;

    // Pass 1 (CS): 1-Dispatch 4-Mip Half-Res Depth Pyramid + Packed Half-Res Depth/Normal Guide
    ID3D11ShaderResourceView* prefSrvs[2] = { depthSrv, gb0Srv };
    ID3D11UnorderedAccessView* prefUavs[kPrefilterUavCount] = {
        snap.depthPyrUav[0],
        snap.depthPyrUav[1],
        snap.depthPyrUav[2],
        snap.depthPyrUav[3],
        snap.halfGuideUav,
    };
    d3dCtx->CSSetShader(snap.csPrefilter, nullptr, 0);
    d3dCtx->CSSetConstantBuffers(0, 1, &snap.cbPrefilter);
    d3dCtx->CSSetShaderResources(0, 2, prefSrvs);
    d3dCtx->CSSetUnorderedAccessViews(0, kPrefilterUavCount, prefUavs, keepCounts);
    d3dCtx->Dispatch((w + 15U) / 16U, (h + 15U) / 16U, 1U);

    // Pass 2 (CS): Pixel-Aligned Half-Res Cosine-Weighted VBAO (3x4 under multi-frame TAA, 4x6 otherwise)
    d3dCtx->CSSetUnorderedAccessViews(0, kPrefilterUavCount, nullUavs, keepCounts);
    d3dCtx->CSSetShader(multiFrameTaa ? snap.csMainTemporal : snap.csMain, nullptr, 0);
    d3dCtx->CSSetConstantBuffers(0, 1, &snap.cbVbao);
    d3dCtx->CSSetSamplers(0, 1, &snap.pointClamp);
    ID3D11ShaderResourceView* mainSrvs[4] = {
        depthSrv,
        snap.depthPyrSrv,
        gb0Srv,
        gb2Srv ? gb2Srv : snap.blackSrv,
    };
    d3dCtx->CSSetShaderResources(0, 4, mainSrvs);
    d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap.aoRawUav, keepCounts);
    d3dCtx->Dispatch((snap.aoWidth + 7U) / 8U, (snap.aoHeight + 7U) / 8U, 1U);

    // Pass 3 (CS): Single-Dispatch LDS Chained Depth+Normal Bilateral Denoise (3x3 under multi-frame TAA, 5x5 otherwise)
    d3dCtx->CSSetUnorderedAccessViews(0, 1, nullUavs, keepCounts);
    d3dCtx->CSSetShader(multiFrameTaa ? snap.csDenoiseTemporal : snap.csDenoise, nullptr, 0);
    ID3D11ShaderResourceView* denSrvs[4] = {
        snap.aoRawSrv,
        snap.halfGuideSrv,
        nullptr,
        nullptr,
    };
    d3dCtx->CSSetShaderResources(0, 4, denSrvs);
    d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap.aoDenUav, keepCounts);
    d3dCtx->Dispatch((snap.aoWidth + 15U) / 16U, (snap.aoHeight + 15U) / 16U, 1U);

    ID3D11ShaderResourceView* finalAoSrv = snap.aoDenSrv;

    // Pass 3.5 (CS): Half-Res Temporal AO Reprojection & 3x3 Neighborhood Clamp (multi-frame TAA only)
    if (runTemporalPass && mvSrv != nullptr) {
        d3dCtx->CSSetUnorderedAccessViews(0, 1, nullUavs, keepCounts);
        d3dCtx->CSSetShaderResources(0, 5, nullSrvs);
        d3dCtx->CSSetShader(snap.csTemporal, nullptr, 0);
        d3dCtx->CSSetSamplers(0, 1, &snap.linearClamp);
        ID3D11ShaderResourceView* tempSrvs[5] = {
            snap.aoDenSrv,
            snap.halfGuideSrv,
            mvSrv,
            snap.prevAoSrv[readIdx],
            snap.prevHalfDepthSrv[readIdx],
        };
        ID3D11UnorderedAccessView* tempUavs[2] = {
            snap.prevAoUav[writeIdx],
            snap.prevHalfDepthUav[writeIdx],
        };
        d3dCtx->CSSetShaderResources(0, 5, tempSrvs);
        d3dCtx->CSSetUnorderedAccessViews(0, 2, tempUavs, keepCounts);
        d3dCtx->Dispatch((snap.aoWidth + 7U) / 8U, (snap.aoHeight + 7U) / 8U, 1U);
        finalAoSrv = snap.prevAoSrv[writeIdx];
    }

    // Cleanly unbind all CS state before single CS -> PS transition
    d3dCtx->CSSetUnorderedAccessViews(0, 2, nullUavs, keepCounts);
    d3dCtx->CSSetShaderResources(0, 5, nullSrvs);
    d3dCtx->CSSetConstantBuffers(0, 1, nullCb);
    d3dCtx->CSSetSamplers(0, 1, nullSamp);
    d3dCtx->CSSetShader(nullptr, nullptr, 0);
    return finalAoSrv;
}

bool RenderVbao(const VbaoDrawInputs& in) noexcept {
    // Query exact view dimensions from Frostbite's full-res linear depth texture.
    uint32_t w = 0U;
    uint32_t h = 0U;
    if (!QuerySrvDimensions(in.depthSrv, w, h)) {
        return false;
    }

    const bool multiFrameTaa = (in.viewIndex == 0u) && ru::display::IsMultiFrameTaaActive();
    const MotionVectorViewResources mvRes = multiFrameTaa
        ? ru::display::GetMotionVectorViewResources(0u)
        : MotionVectorViewResources{};
    const bool runTemporalPass =
        multiFrameTaa && mvRes.valid && (mvRes.mvSrv != nullptr) &&
        (mvRes.width == w) && (mvRes.height == h);
    const uint32_t temporalFrameIdx = multiFrameTaa ? (ru::display::GetTemporalFrameIndex() & 15u) : 0u;

    ID3D11Device* dev = nullptr;
    in.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return false;
    }

    VbaoD3DResources snap{};
    uint32_t readIdx = 0u;
    uint32_t writeIdx = 0u;
    bool prevHistoryValid = false;
    const bool ready = AcquireVbaoSnapshot(
        dev, w, h, runTemporalPass, mvRes.historyReset,
        snap, readIdx, writeIdx, prevHistoryValid);
    dev->Release();
    if (!ready) {
        return false;
    }
    VbaoSnapshotGuard snapGuard{snap};

    const bool temporalReset = !runTemporalPass || !prevHistoryValid || mvRes.historyReset;
    PrefilterCB prefCb{};
    VbaoCB      vbaoCb{};
    if (!BuildVbaoConstantBuffers(
            w, h, snap.aoWidth, snap.aoHeight, in,
            multiFrameTaa, temporalFrameIdx, temporalReset, prefCb, vbaoCb)) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(in.d3dCtx->Map(snap.cbPrefilter, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    std::memcpy(mapped.pData, &prefCb, sizeof(prefCb));
    in.d3dCtx->Unmap(snap.cbPrefilter, 0);

    if (FAILED(in.d3dCtx->Map(snap.cbVbao, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    std::memcpy(mapped.pData, &vbaoCb, sizeof(vbaoCb));
    in.d3dCtx->Unmap(snap.cbVbao, 0);

    ScopedD3D11State savedState(in.d3dCtx);

    // Unbind OM targets and PS SRVs so linear depth (just written by linearizeDepth) has zero RTV/SRV hazards.
    ID3D11RenderTargetView*   nullRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11ShaderResourceView* nullSrvs[kUpsampleSrvCount]{};
    in.d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);
    in.d3dCtx->PSSetShaderResources(0, kUpsampleSrvCount, nullSrvs);

    ID3D11ShaderResourceView* const finalAoSrv = DispatchVbaoComputePasses(
        in.d3dCtx, snap, w, h, in.depthSrv, in.gb0Srv, in.gb2Srv,
        multiFrameTaa, runTemporalPass, mvRes.mvSrv, readIdx, writeIdx);

    // ------------------------------------------------------------------------
    // Pass 4 (PS): Full-Res Joint-Bilateral Upsample + Jimenez Multi-Bounce Composite
    // ------------------------------------------------------------------------
    ID3D11RenderTargetView* dstRtv = in.dstRtv;
    in.d3dCtx->OMSetRenderTargets(1, &dstRtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(w);
    vp.Height   = static_cast<float>(h);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    in.d3dCtx->RSSetViewports(1, &vp);

    in.d3dCtx->GSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->HSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->DSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->IASetInputLayout(nullptr);
    in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    in.d3dCtx->RSSetState(snap.rs);
    in.d3dCtx->OMSetDepthStencilState(snap.ds, 0);
    constexpr float kBlendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    in.d3dCtx->OMSetBlendState(in.multiplyBlend ? snap.bsMultiply : snap.bsOpaque, kBlendFactor, 0xFFFFFFFFU);

    in.d3dCtx->VSSetShader(snap.vs, nullptr, 0);
    in.d3dCtx->PSSetShader(snap.psUpsample, nullptr, 0);
    in.d3dCtx->PSSetConstantBuffers(0, 1, &snap.cbVbao);
    ID3D11ShaderResourceView* upsSrvs[kUpsampleSrvCount] = {
        finalAoSrv,
        in.depthSrv,
        in.gb0Srv,
        in.gb1Srv ? in.gb1Srv : snap.blackSrv,
        snap.halfGuideSrv,
    };
    in.d3dCtx->PSSetShaderResources(0, kUpsampleSrvCount, upsSrvs);
    in.d3dCtx->Draw(3, 0);

    const int prevLogged = g_lastLoggedState.exchange(1, std::memory_order_acq_rel);
    if (prevLogged != 1) {
        log::Info("Vbao: active (%ux%u, half %ux%u %s, multiBounce=%d, R=%.2f, pow=%.2f).",
                  w, h, snap.aoWidth, snap.aoHeight,
                  multiFrameTaa ? "3x4+LDS3x3 TAA" : "4x6+LDS5x5",
                  (in.gb1Srv != nullptr) ? 1 : 0,
                  vbaoCb.effectRadius, vbaoCb.powerExponent);
    }
    return true;
}

// ============================================================================
// Hooks
// ============================================================================

void OnDrawViewBeforeHbao(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) || !g_vbaoEnabled.load(std::memory_order_acquire)) {
        return;
    }

    CapturedViewGBuffer cap{};
    if (CaptureViewGBuffersSeh(static_cast<uintptr_t>(ctx.rsi), cap)) {
        AcquireSRWLockExclusive(&g_captureLock);
        g_capturedView = cap;
        ReleaseSRWLockExclusive(&g_captureLock);
    }
}

void AddRefHbaoAsset(void* assetPtr) noexcept {
    if (assetPtr && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(assetPtr))) {
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(reinterpret_cast<uintptr_t>(assetPtr) + 0x08ULL));
    }
}

void ReleaseHbaoAsset(void* assetPtr) noexcept {
    if (assetPtr && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(assetPtr))) {
        reinterpret_cast<FnAssetRelease>(kAddrAssetRelease)(assetPtr);
    }
}

void ClearDeferredHbaoInit() noexcept {
    void* oldAsset = nullptr;
    AcquireSRWLockExclusive(&g_deferredHbaoLock);
    oldAsset = g_deferredHbao.assetPtr;
    g_deferredHbao = {};
    ReleaseSRWLockExclusive(&g_deferredHbaoLock);
    ReleaseHbaoAsset(oldAsset);
}

void __fastcall Hooked_HbaoSystemInit(void* arena, void* assetPtr, uint32_t viewCount, const HbaoViewSize* sizes) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    bool validDims = (arena != nullptr && assetPtr != nullptr &&
                      viewCount >= 1u && viewCount <= kMaxSavedHbaoViews && sizes != nullptr);
    if (validDims) {
        for (uint32_t i = 0u; i < viewCount; ++i) {
            if (sizes[i].width < 16u || sizes[i].width > 16384u ||
                sizes[i].height < 16u || sizes[i].height > 16384u) {
                validDims = false;
                break;
            }
        }
    }
    const bool canDefer = validDims;
    void* oldAsset = nullptr;
    if (canDefer) {
        AddRefHbaoAsset(assetPtr);
        AcquireSRWLockExclusive(&g_deferredHbaoLock);
        oldAsset                 = g_deferredHbao.assetPtr;
        g_deferredHbao.valid     = true;
        g_deferredHbao.arena     = arena;
        g_deferredHbao.assetPtr  = assetPtr;
        g_deferredHbao.viewCount = viewCount;
        for (uint32_t i = 0u; i < viewCount; ++i) {
            g_deferredHbao.sizes[i] = sizes[i];
        }
        ReleaseSRWLockExclusive(&g_deferredHbaoLock);
        ReleaseHbaoAsset(oldAsset);
    } else {
        ClearDeferredHbaoInit();
    }

    if (canDefer &&
        !g_shuttingDown.load(std::memory_order_acquire) &&
        g_vbaoEnabled.load(std::memory_order_acquire) &&
        *g_hbaoDestroyHook) {
        AcquireSRWLockExclusive(&g_hbaoSystemLock);
        g_hbaoDestroyHook->call<void>();
        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
        log::Info("Vbao: deferred stock HbaoSystem render targets (%ux%u, %u view(s)) while VBAO is active.",
                  sizes[0].width, sizes[0].height, viewCount);
        return;
    }

    if (*g_hbaoInitHook) {
        AcquireSRWLockExclusive(&g_hbaoSystemLock);
        g_hbaoInitHook->call<void>(arena, assetPtr, viewCount, sizes);
        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
    }
}

void __fastcall Hooked_HbaoSystemDestroy() {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    ClearDeferredHbaoInit();
    if (*g_hbaoDestroyHook) {
        AcquireSRWLockExclusive(&g_hbaoSystemLock);
        g_hbaoDestroyHook->call<void>();
        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
    }
}

void* EnsureStockHbaoSystemAllocated() noexcept {
    uintptr_t existing = 0;
    if (ru::seh::SafeReadPtr(kGlobalHbaoSystem, existing) && existing != 0) {
        return reinterpret_cast<void*>(existing);
    }
    if (!*g_hbaoInitHook) {
        return nullptr;
    }

    DeferredHbaoInitState copy{};
    AcquireSRWLockShared(&g_deferredHbaoLock);
    copy = g_deferredHbao;
    if (copy.valid) {
        AddRefHbaoAsset(copy.assetPtr);
    }
    ReleaseSRWLockShared(&g_deferredHbaoLock);

    if (!copy.valid || copy.arena == nullptr || copy.assetPtr == nullptr ||
        copy.viewCount == 0u || copy.viewCount > kMaxSavedHbaoViews) {
        if (copy.valid) {
            ReleaseHbaoAsset(copy.assetPtr);
        }
        return nullptr;
    }

    AcquireSRWLockExclusive(&g_hbaoSystemLock);
    g_hbaoInitHook->call<void>(copy.arena, copy.assetPtr, copy.viewCount, copy.sizes.data());
    ReleaseSRWLockExclusive(&g_hbaoSystemLock);
    ReleaseHbaoAsset(copy.assetPtr);

    uintptr_t created = 0;
    if (ru::seh::SafeReadPtr(kGlobalHbaoSystem, created) && created != 0) {
        log::Info("Vbao: lazily allocated stock HbaoSystem render targets (%ux%u, %u view(s)) for stock HBAO.",
                  copy.sizes[0].width, copy.sizes[0].height, copy.viewCount);
        return reinterpret_cast<void*>(created);
    }
    return nullptr;
}

void __fastcall Hooked_DrawHbao(void* hbaoSystem, void* dx11RenderCtx, uint32_t viewIndex, const void* hbaoDrawParams) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        if (g_vbaoEnabled.load(std::memory_order_acquire)) {
            CapturedViewGBuffer captured{};
            AcquireSRWLockExclusive(&g_captureLock);
            if (g_capturedView.valid && g_capturedView.viewIndex == viewIndex) {
                captured = g_capturedView;
            }
            g_capturedView = {};
            ReleaseSRWLockExclusive(&g_captureLock);

            VbaoDrawInputs inputs{};
            if (ExtractVbaoInputsSeh(dx11RenderCtx, hbaoDrawParams, captured, inputs) && RenderVbao(inputs)) {
                if (hbaoSystem != nullptr &&
                    g_lazyHbaoArmed.load(std::memory_order_acquire) &&
                    *g_hbaoDestroyHook) {
                    bool hasSavedInit = false;
                    AcquireSRWLockShared(&g_deferredHbaoLock);
                    hasSavedInit = g_deferredHbao.valid;
                    ReleaseSRWLockShared(&g_deferredHbaoLock);
                    if (hasSavedInit) {
                        AcquireSRWLockExclusive(&g_hbaoSystemLock);
                        g_hbaoDestroyHook->call<void>();
                        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
                        log::Info("Vbao: released stock HbaoSystem render targets after switching to VBAO.");
                    }
                }
                return;
            }
        } else {
            const int prevLogged = g_lastLoggedState.exchange(0, std::memory_order_acq_rel);
            if (prevLogged == 1) {
                log::Info("Vbao: switched back to Frostbite HBAO; releasing VBAO scratch targets.");
                AcquireSRWLockExclusive(&g_captureLock);
                g_capturedView = {};
                ReleaseSRWLockExclusive(&g_captureLock);
                AcquireSRWLockExclusive(&g_d3dLock);
                ReleaseResolutionTargetsLocked();
                ReleaseSRWLockExclusive(&g_d3dLock);
            }
        }
    }

    if (hbaoSystem == nullptr &&
        !g_vbaoEnabled.load(std::memory_order_acquire) &&
        g_lazyHbaoArmed.load(std::memory_order_acquire)) {
        hbaoSystem = EnsureStockHbaoSystemAllocated();
    }
    if (hbaoSystem != nullptr && *g_drawHbaoHook) {
        g_drawHbaoHook->call<void>(hbaoSystem, dx11RenderCtx, viewIndex, hbaoDrawParams);
    }
}

void ShutdownVbao() noexcept {
    g_shuttingDown.store(true, std::memory_order_release);
    AcquireSRWLockExclusive(&g_captureLock);
    g_capturedView = {};
    ReleaseSRWLockExclusive(&g_captureLock);
    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseAllD3DResourcesLocked();
    ReleaseSRWLockExclusive(&g_d3dLock);
    ClearDeferredHbaoInit();
}

} // namespace

void SetVbaoEnabled(bool enabled) noexcept {
    const bool prev = g_vbaoEnabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled) {
        AcquireSRWLockExclusive(&g_d3dLock);
        g_d3d.temporalHistoryValid = false;
        g_d3d.lastDebugAoIdx       = -1;
        ReleaseSRWLockExclusive(&g_d3dLock);
    }
}

VbaoDebugSrv GetVbaoDebugSrv() noexcept {
    VbaoDebugSrv out{};
    if (g_shuttingDown.load(std::memory_order_acquire) || !g_vbaoEnabled.load(std::memory_order_acquire)) {
        return out;
    }
    AcquireSRWLockShared(&g_d3dLock);
    ID3D11ShaderResourceView* srv = g_d3d.aoDenSrv;
    if (g_d3d.lastDebugAoIdx == 0 || g_d3d.lastDebugAoIdx == 1) {
        ID3D11ShaderResourceView* tempSrv = g_d3d.prevAoSrv[g_d3d.lastDebugAoIdx];
        if (tempSrv != nullptr) {
            srv = tempSrv;
        }
    }
    if (srv != nullptr && g_d3d.aoWidth > 0u && g_d3d.aoHeight > 0u) {
        srv->AddRef();
        out.aoSrv  = srv;
        out.width  = g_d3d.aoWidth;
        out.height = g_d3d.aoHeight;
        out.valid  = true;
    }
    ReleaseSRWLockShared(&g_d3dLock);
    return out;
}

void InstallVbao() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnPostProcessAoSync(&SetVbaoEnabled);
    ru::events::RegisterOnConfigChanged([](const Config& cfg) {
        const bool want = (cfg.ambientOcclusion == AmbientOcclusionMode::Vbao);
        if (want != g_vbaoEnabled.load(std::memory_order_acquire)) {
            SetVbaoEnabled(want);
        }
    });
    ru::events::RegisterOnCleanExit(&ShutdownVbao);
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool enabled = (Config::Get().ambientOcclusion == AmbientOcclusionMode::Vbao);
    g_vbaoEnabled.store(enabled, std::memory_order_release);

    const bool midOk =
        ru::hooks::VerifyFunctionPdataContaining(kAddrDrawViewHbaoMid, kAddrDrawViewRoot, kAddrDrawViewEnd, "WorldRenderer::drawView(HBAO)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrDrawViewHbaoMid, kSigDrawViewHbaoMid, sizeof(kSigDrawViewHbaoMid), "WorldRenderer::drawView(HBAO)");

    const bool drawOk =
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawHbao,
            kAddrDrawHbaoEnd,
            kSigDrawHbao,
            sizeof(kSigDrawHbao),
            "HbaoSystem::drawHbao",
            true);

    if (!midOk || !drawOk) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    const bool hooksOk =
        tx.AddMid(g_drawViewHbaoMidHook, kAddrDrawViewHbaoMid, &OnDrawViewBeforeHbao, "WorldRenderer::drawView(HBAO)") &&
        tx.AddInline(g_drawHbaoHook, kAddrDrawHbao, reinterpret_cast<void*>(&Hooked_DrawHbao), "HbaoSystem::drawHbao");

    if (!hooksOk) {
        log::Error("Vbao: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    // Optionally hook HbaoSystem::init / ::destroy to lazily defer 24 B/px stock HBAO targets
    // when VBAO is active (reclaims 47.46 MiB @ 1080p / 189.84 MiB @ 4K dead VRAM).
    if (ru::hooks::VerifyPrologueBytes(kAddrAssetRelease, kSigAssetRelease, sizeof(kSigAssetRelease), "Vbao::AssetRelease")) {
        ru::hooks::HookTransaction lazyTx;
        lazyTx.SetDrainCounter(&g_activeHookCalls, 200);
        const bool lazyOk =
            lazyTx.AddInlineVerified(
                g_hbaoInitHook,
                kAddrHbaoInit,
                kAddrHbaoInitEnd,
                kSigHbaoInit,
                sizeof(kSigHbaoInit),
                reinterpret_cast<void*>(&Hooked_HbaoSystemInit),
                "HbaoSystem::init",
                true) &&
            lazyTx.AddInlineVerified(
                g_hbaoDestroyHook,
                kAddrHbaoDestroy,
                kAddrHbaoDestroyEnd,
                kSigHbaoDestroy,
                sizeof(kSigHbaoDestroy),
                reinterpret_cast<void*>(&Hooked_HbaoSystemDestroy),
                "HbaoSystem::destroy",
                true);
        if (lazyOk) {
            lazyTx.Commit();
            g_lazyHbaoArmed.store(true, std::memory_order_release);
            log::Info("Vbao: lazy HbaoSystem RT deferral armed (init=0x%llX, destroy=0x%llX).",
                      static_cast<unsigned long long>(kAddrHbaoInit),
                      static_cast<unsigned long long>(kAddrHbaoDestroy));
        } else {
            lazyTx.Rollback();
            log::Warn("Vbao: lazy HbaoSystem deferral verification failed; stock targets will stay allocated.");
        }
    }

    PrecompileHlslShaderAsync("Vbao", kVbaoVsHlsl, sizeof(kVbaoVsHlsl) - 1,
                              "VS_VbaoFullscreen", "VS_VbaoFullscreen", "vs_5_0", nullptr, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Vbao", kVbaoPrefilterCsHlsl, sizeof(kVbaoPrefilterCsHlsl) - 1,
                              "CS_VbaoPrefilterDepth", "CS_VbaoPrefilterDepth", "cs_5_0", nullptr, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Vbao", kVbaoMainCsHlsl, sizeof(kVbaoMainCsHlsl) - 1,
                              "CS_VbaoMain_Static", "CS_VbaoMain", "cs_5_0", kMacrosVbaoStatic, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Vbao", kVbaoMainCsHlsl, sizeof(kVbaoMainCsHlsl) - 1,
                              "CS_VbaoMain_Temporal", "CS_VbaoMain", "cs_5_0", kMacrosVbaoTemporal, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Vbao", kVbaoDenoiseCsHlsl, sizeof(kVbaoDenoiseCsHlsl) - 1,
                              "CS_VbaoDenoise_Static", "CS_VbaoDenoise", "cs_5_0", kMacrosVbaoStatic, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Vbao", kVbaoDenoiseCsHlsl, sizeof(kVbaoDenoiseCsHlsl) - 1,
                              "CS_VbaoDenoise_Temporal", "CS_VbaoDenoise", "cs_5_0", kMacrosVbaoTemporal, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Vbao", kVbaoTemporalCsHlsl, sizeof(kVbaoTemporalCsHlsl) - 1,
                              "CS_VbaoTemporal", "CS_VbaoTemporal", "cs_5_0", nullptr, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Vbao", kVbaoUpsamplePsHlsl, sizeof(kVbaoUpsamplePsHlsl) - 1,
                              "PS_VbaoUpsample", "PS_VbaoUpsample", "ps_5_0", nullptr, kD3dCompileOptLevel3, enabled);

    log::Info("Vbao: hooked drawView(HBAO) @ 0x%llX, drawHbao @ 0x%llX (enabled=%d).",
              static_cast<unsigned long long>(kAddrDrawViewHbaoMid),
              static_cast<unsigned long long>(kAddrDrawHbao),
              enabled ? 1 : 0);
}

} // namespace ru::display
