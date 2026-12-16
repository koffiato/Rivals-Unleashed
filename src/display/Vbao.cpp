// SPDX-License-Identifier: MIT
#include "display/Vbao.h"
#include "display/D3d11Helpers.h"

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
#include <d3d11_1.h>
#include <windows.h>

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

// WorldRenderer::drawView right before LightRenderer::drawDeferredLighting (0x1406DAE50):
//   0x1406E02DE: 4C 8D 85 E0 00 00 00   lea r8, [rbp + 0xe0]            ; DeferredLightingParams*
//   0x1406E02E5: 49 8B D6               mov rdx, r14                    ; Dx11RenderContext*
//   0x1406E02E8: 49 8B 8F 60 01 00 00   mov rcx, qword ptr [r15 + 0x160]; LightRenderer*
//   0x1406E02EF: E8 5C AB FF FF         call 0x1406dae50                ; drawDeferredLighting
constexpr uintptr_t kAddrDrawViewDeferredMid = 0x1406E02DEULL;

constexpr uint8_t kSigDrawViewDeferredMid[17] = {
    0x4C, 0x8D, 0x85, 0xE0, 0x00, 0x00, 0x00, // lea r8, [rbp + 0xe0]
    0x49, 0x8B, 0xD6,                         // mov rdx, r14
    0x49, 0x8B, 0x8F, 0x60, 0x01, 0x00, 0x00, // mov rcx, qword ptr [r15 + 0x160]
};

// LightRenderer::drawOutdoorLight (.pdata 0x1406DBA00..0x1406DC59A) tail right before drawImmediate:
//   0x1406DC52C: 48 8B 06               mov rax, qword ptr [rsi]        ; rsi = Dx11RenderContext*
//   0x1406DC52F: C7 45 18 06 00 00 00   mov dword ptr [rbp + 0x18], 6   ; drawParams->vertexCount = 6
//   0x1406DC536: FF 90 E0 00 00 00      call qword ptr [rax + 0xe0]     ; renderCtx->drawImmediate(rsi, rbp)
//   0x1406DC53C: 48 8B 06               mov rax, qword ptr [rsi]        ; resume VA when fused draw ran
constexpr uintptr_t kAddrDrawOutdoorLightRoot   = 0x1406DBA00ULL;
constexpr uintptr_t kAddrDrawOutdoorLightEnd    = 0x1406DC59AULL;
constexpr uintptr_t kAddrDrawOutdoorLightMid    = 0x1406DC52CULL;
constexpr uintptr_t kAddrDrawOutdoorLightResume = 0x1406DC53CULL;

constexpr uint8_t kSigDrawOutdoorLightMid[16] = {
    0x48, 0x8B, 0x06,                         // mov rax, qword ptr [rsi]
    0xC7, 0x45, 0x18, 0x06, 0x00, 0x00, 0x00, // mov dword ptr [rbp + 0x18], 6
    0xFF, 0x90, 0xE0, 0x00, 0x00, 0x00,       // call qword ptr [rax + 0xe0]
};

// Dx11RenderContext::flushState (.pdata 0x1405EE0D0..0x1405EE0DA)
constexpr uintptr_t kAddrFlushState    = 0x1405EE0D0ULL;
constexpr uintptr_t kAddrFlushStateEnd = 0x1405EE0DAULL;

constexpr uint8_t kSigFlushState[10] = {
    0x40, 0x55,             // push rbp
    0x57,                   // push rdi
    0x48, 0x8B, 0xEC,       // mov rbp, rsp
    0x48, 0x83, 0xEC, 0x68, // sub rsp, 0x68
};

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

// Verified Frostbite WorldRendererView / DeferredLightingParams / Dx11RenderContext / Dx11Texture offsets:
constexpr uintptr_t kOffViewGB0Tex          = 0x0150ULL; // Dx11Texture* (world normal .xyz, smoothness .w)
constexpr uintptr_t kOffViewGB1Tex          = 0x0158ULL; // Dx11Texture* (sqrt diffuse albedo .xyz, spec .w)
constexpr uintptr_t kOffViewGB2Tex          = 0x0160ULL; // Dx11Texture* (skyVis .x, giFactor/thick .y, cr .z, matId/255 .w)
constexpr uintptr_t kOffViewIndex           = 0x0560ULL; // uint32_t viewIndex
constexpr uintptr_t kOffViewVisEnvContainer = 0x0568ULL; // VisualEnvironmentContainer* (+0x18 = VisualEnvironmentState*)
constexpr uintptr_t kOffViewMode            = 0x0588ULL; // uint32_t WorldViewMode (0x14 = DynamicAO debug view)
constexpr uintptr_t kOffViewTransform       = 0x05D0ULL; // float[16] currView.transform (world camera basis + pos)
constexpr uintptr_t kOffViewFovY            = 0x0634ULL; // float currView.fovY (radians)
constexpr uintptr_t kOffViewNearPlane       = 0x063CULL; // float currView.nearPlane
constexpr uintptr_t kOffViewFarPlane        = 0x0640ULL; // float currView.farPlane
constexpr uintptr_t kOffViewDirtyFlags      = 0x0660ULL; // uint32_t currView.dirtyFlags (bit 0 = matrices dirty)
constexpr uintptr_t kOffViewMatrix          = 0x08E0ULL; // float[16] currView.viewMatrixAtOrigin (row-vector world -> RH view)
constexpr uintptr_t kOffViewDynamicAOEnable = 0x327A6ULL;// uint8_t dynamicAOEnable
constexpr uintptr_t kOffViewDynamicAOMethod = 0x327B8ULL;// int32_t dynamicAOMethod (1 = HBAO)

constexpr uintptr_t kOffVisEnvContainerState  = 0x0018ULL; // VisualEnvironmentState*
constexpr uintptr_t kOffVisEnvHbaoRadius      = 0x0724ULL; // float DynamicAOState.hbaoRadius
constexpr uintptr_t kOffVisEnvHbaoContrast    = 0x0730ULL; // float DynamicAOState.hbaoContrast
constexpr uintptr_t kOffVisEnvHbaoPowerExp    = 0x0738ULL; // float DynamicAOState.hbaoPowerExponent

constexpr uintptr_t kOffDefParamsFrameOfs   = 0x00E0ULL; // rbp + 0xE0 = DeferredLightingParams* at 0x1406E02DE
constexpr uintptr_t kOffDefParamsHwDepthTex = 0x0048ULL; // Dx11Texture* hardware depth bound by drawOutdoorLight
constexpr uintptr_t kOffDefParamsGB0Tex     = 0x0058ULL; // Dx11Texture* GB0
constexpr uintptr_t kOffDefParamsGB1Tex     = 0x0060ULL; // Dx11Texture* GB1
constexpr uintptr_t kOffDefParamsGB2Tex     = 0x0068ULL; // Dx11Texture* GB2

constexpr uintptr_t kOffDx11CtxD3dContext   = 0x0018ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCachedPS     = 0x1D00ULL; // cached Dx11PixelShader*
constexpr uintptr_t kOffDx11CtxCachedCS     = 0x1D18ULL; // cached Dx11ComputeShader*
constexpr uintptr_t kOffDx11CtxVtblDrawImm  = 0x00E0ULL; // Dx11RenderContext::drawImmediate
constexpr uintptr_t kOffDx11RtRtv0          = 0x0028ULL; // ID3D11RenderTargetView* m_rtv[0]
constexpr uintptr_t kOffDx11TextureAltSrv   = 0x0018ULL; // ID3D11ShaderResourceView* alt subtype SRV (setTexture 0x1405F6410)
constexpr uintptr_t kOffDx11TextureLinSrv   = 0x00A8ULL; // ID3D11ShaderResourceView* linear/non-sRGB SRV
constexpr uintptr_t kOffDx11TextureSrv      = 0x00B0ULL; // ID3D11ShaderResourceView* primary m_srv

constexpr uint32_t  kWorldViewModeDynamicAO = 0x14U;
constexpr uint32_t  kOutdoorVariantCount    = 4U; // bit 0 = hasKey, bit 1 = hasDynEnv

using FnFlushState    = void(__fastcall*)(void* renderCtx);
using FnDrawImmediate = void(__fastcall*)(void* renderCtx, void* drawParams);

// Verified HbaoDrawParams offsets (0x180 B, populated in WorldRenderer::drawView 0x1406E0456..0x1406E0A40):
constexpr uintptr_t kOffHbaoTargetRt        = 0x0000ULL; // Dx11RenderTarget* (m_hdrSceneRt)
constexpr uintptr_t kOffHbaoFullLinDepthTex = 0x0010ULL; // Dx11Texture* (full-res R32F linear depth)
constexpr uintptr_t kOffHbaoViewMatrix      = 0x0040ULL; // float[16] (row-vector world -> RH view matrix)
constexpr uintptr_t kOffHbaoFovY            = 0x0154ULL; // float (vertical FOV in radians)
constexpr uintptr_t kOffHbaoMultiplyBlend   = 0x0158ULL; // uint8_t (0 = opaque WorldViewMode_DynamicAO)
constexpr uintptr_t kOffHbaoRadius          = 0x015CULL; // float (DynamicAOState.hbaoRadius)
constexpr uintptr_t kOffHbaoContrast        = 0x0168ULL; // float (DynamicAOState.hbaoContrast)
constexpr uintptr_t kOffHbaoPowerExponent   = 0x0170ULL; // float (DynamicAOState.hbaoPowerExponent)

constexpr uint32_t kDepthPyramidMips = 5U;

// ============================================================================
// Constant Buffers
// ============================================================================

struct alignas(16) PrefilterCB {
    uint32_t fullRes[2]{};
    float    depthLinParams[2]{}; // (0, 0) = linear depth; (x, y) = 1 / (rawD * x + y)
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
    uint32_t flags            = 0U; // bit 0: hasTranslucency (PS_OutdoorLightVbao)

    float depthLinParams[2]{}; // (0, 0) = linear depth; (x, y) = hardware D24 -> 1 / (rawD * x + y)
    float pad2[2]{};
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
    uint2  g_fullRes;
    float2 g_depthLinParams;
};

Texture2D<float>   tLinearDepth : register(t0);
RWTexture2D<float> uMip0 : register(u0);
RWTexture2D<float> uMip1 : register(u1);
RWTexture2D<float> uMip2 : register(u2);
RWTexture2D<float> uMip3 : register(u3);
RWTexture2D<float> uMip4 : register(u4);

groupshared float gs_d[8][8];

float DepthMipFilter(float d0, float d1, float d2, float d3) {
    float minD = min(min(d0, d1), min(d2, d3));
    float invRange = rcp(max(0.08 * minD, 0.25));
    float w0 = saturate(1.0 - (d0 - minD) * invRange); w0 *= w0;
    float w1 = saturate(1.0 - (d1 - minD) * invRange); w1 *= w1;
    float w2 = saturate(1.0 - (d2 - minD) * invRange); w2 *= w2;
    float w3 = saturate(1.0 - (d3 - minD) * invRange); w3 *= w3;
    return (d0 * w0 + d1 * w1 + d2 * w2 + d3 * w3) * rcp(max(w0 + w1 + w2 + w3, 1e-6));
}

float ClampDepth(float rawD) {
    float d = rawD;
    if (g_depthLinParams.y != 0.0) {
        d = (rawD >= 0.999999) ? 65000.0 : rcp(max(rawD * g_depthLinParams.x + g_depthLinParams.y, 1e-6));
    }
    return (d > 0.001 && d < 65000.0) ? d : 65000.0;
}

[numthreads(8, 8, 1)]
void CS_VbaoPrefilterDepth(uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    uint2 base = dtid.xy * 2u;
    uint2 maxC = g_fullRes - 1u;

    float d00 = ClampDepth(tLinearDepth.Load(int3(min(base + uint2(0u, 0u), maxC), 0)));
    float d10 = ClampDepth(tLinearDepth.Load(int3(min(base + uint2(1u, 0u), maxC), 0)));
    float d01 = ClampDepth(tLinearDepth.Load(int3(min(base + uint2(0u, 1u), maxC), 0)));
    float d11 = ClampDepth(tLinearDepth.Load(int3(min(base + uint2(1u, 1u), maxC), 0)));

    if (base.x < g_fullRes.x && base.y < g_fullRes.y) {
        uMip0[base] = d00;
        if (base.x + 1u < g_fullRes.x) uMip0[base + uint2(1u, 0u)] = d10;
        if (base.y + 1u < g_fullRes.y) uMip0[base + uint2(0u, 1u)] = d01;
        if (base.x + 1u < g_fullRes.x && base.y + 1u < g_fullRes.y) uMip0[base + uint2(1u, 1u)] = d11;
    }

    float dm1 = DepthMipFilter(d00, d10, d01, d11);
    uint2 dim1 = max(g_fullRes >> 1u, 1u);
    if (dtid.x < dim1.x && dtid.y < dim1.y) {
        uMip1[dtid.xy] = dm1;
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
        uint2 dim2 = max(g_fullRes >> 2u, 1u);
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
        uint2 dim3 = max(g_fullRes >> 3u, 1u);
        if (c3.x < dim3.x && c3.y < dim3.y) uMip3[c3] = dm3;
        gs_d[gtid.y][gtid.x] = dm3;
    }
    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0u && gtid.y == 0u) {
        float dm4 = DepthMipFilter(gs_d[0][0], gs_d[0][4], gs_d[4][0], gs_d[4][4]);
        uint2 c4 = dtid.xy >> 3u;
        uint2 dim4 = max(g_fullRes >> 4u, 1u);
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
    uint   g_flags;
    float2 g_depthLinParams;
    float2 g_pad2;
};

Texture2D<float>   tDepthFull : register(t0);
Texture2D<float>   tDepthMip  : register(t1);
Texture2D<float4>  tGB0       : register(t2);
Texture2D<float4>  tGB2       : register(t3);
SamplerState       sPoint     : register(s0);
RWTexture2D<float> uAoRaw     : register(u0);

static const float kPi = 3.14159265359;

float LoadLinearDepth(int2 c) {
    float rawD = tDepthFull.Load(int3(c, 0));
    if (g_depthLinParams.y != 0.0) {
        return (rawD >= 0.999999) ? 65000.0 : rcp(max(rawD * g_depthLinParams.x + g_depthLinParams.y, 1e-6));
    }
    return rawD;
}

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
    return frac(0.5 + float(h) * float2(0.75487766624669276005, 0.56984029099805326591));
}

[numthreads(8, 8, 1)]
void CS_VbaoMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_aoResInt.x || dtid.y >= g_aoResInt.y) return;

    // Exact pixel-center alignment shared with CS_VbaoDenoise and PS_VbaoUpsample:
    // half-res texel (hx, hy) maps to full-res pixel (2*hx, 2*hy).
    uint2 fullPix = min(dtid.xy * 2u, g_fullResInt - 1u);
    float2 sampleUv = (float2(fullPix) + 0.5) * g_invResolution;

    float zC = LoadLinearDepth(int2(fullPix));
    if (zC <= 0.01 || zC > 10000.0) {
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
    float zL = LoadLinearDepth(int2(max(fpI.x - 1, 0), fpI.y));
    float zR = LoadLinearDepth(int2(min(fpI.x + 1, maxF.x), fpI.y));
    float zU = LoadLinearDepth(int2(fpI.x, max(fpI.y - 1, 0)));
    float zD = LoadLinearDepth(int2(fpI.x, min(fpI.y + 1, maxF.y)));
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

    // 4 hemisphere slices x 2 sides x 6 steps = 48 depth-pyramid taps per half-res texel
    [unroll]
    for (int slice = 0; slice < 4; ++slice) {
        float phi = ((float(slice) + sliceJitter) * 0.25) * kPi;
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

            // March outside-in (step 5 -> 0) so each occluder's upper body span is known by the time
            // we evaluate its lower contact edge, using only 3 scalar registers (zero extra fetches).
            float prevZ  = -1e6;
            float runFn0 = 0.0;
            float runFt0 = 0.0;

            [unroll]
            for (int step = 5; step >= 0; --step) {
                float t0 = (float(step) + sJit) * (1.0 / 6.0);
                float distPx = max(1.25 + float(step) * 0.75, (t0 * t0) * effectiveRadiusPx);
                if (distPx > effectiveRadiusPx) continue;

                float2 tapUv = sampleUv + distPx * sideUvDir;
                float mip = clamp(log2(max(distPx * 0.25, 1.0)) - g_mipBias, 0.0, 4.0);
                float sz = tDepthMip.SampleLevel(sPoint, tapUv, mip);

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
    uint   g_flags;
    float2 g_depthLinParams;
    float2 g_pad2;
};

Texture2D<float>   tAoRaw     : register(t0);
Texture2D<float>   tDepthFull : register(t1);
Texture2D<float4>  tGB0       : register(t2);
RWTexture2D<float> uAoDen     : register(u0);

float LoadLinearDepth(int2 c) {
    float rawD = tDepthFull.Load(int3(c, 0));
    if (g_depthLinParams.y != 0.0) {
        return (rawD >= 0.999999) ? 65000.0 : rcp(max(rawD * g_depthLinParams.x + g_depthLinParams.y, 1e-6));
    }
    return rawD;
}

uint PackNormal(float3 n) {
    uint3 q = uint3(saturate(n * 0.5 + 0.5) * 1023.0 + 0.5);
    return q.x | (q.y << 10u) | (q.z << 20u);
}

float3 UnpackNormal(uint p) {
    float3 q = float3(p & 1023u, (p >> 10u) & 1023u, (p >> 20u) & 1023u) * (1.0 / 1023.0);
    return q * 2.0 - 1.0;
}

static const int kTileW = 16;
static const int kHalo  = 2;
static const int kBufW  = kTileW + 2 * kHalo; // 20

groupshared float gs_ao[kBufW][kBufW];
groupshared float gs_z[kBufW][kBufW];
groupshared uint  gs_n[kBufW][kBufW];
groupshared float gs_aoH[kBufW][kTileW];

[numthreads(16, 16, 1)]
void CS_VbaoDenoise(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    int2 tileOrigin   = int2(gid.xy) * kTileW - int2(kHalo, kHalo);
    int2 maxAoCoord   = int2(g_aoResInt) - 1;
    int2 maxFullCoord = int2(g_fullResInt) - 1;

    uint flatId = gtid.y * 16u + gtid.x;
    [unroll]
    for (uint idx = flatId; idx < uint(kBufW * kBufW); idx += 256u) {
        int ly = int(idx / uint(kBufW));
        int lx = int(idx - uint(ly * kBufW));
        int2 ac = clamp(tileOrigin + int2(lx, ly), int2(0, 0), maxAoCoord);
        int2 fc = clamp(ac * 2, int2(0, 0), maxFullCoord);
        gs_ao[ly][lx] = tAoRaw.Load(int3(ac, 0));
        gs_z[ly][lx]  = LoadLinearDepth(fc);
        float3 gbN = tGB0.Load(int3(fc, 0)).xyz * 2.0 - 1.0;
        float gbLenSq = dot(gbN, gbN);
        gs_n[ly][lx]  = PackNormal((gbLenSq > 1e-6) ? (gbN * rsqrt(gbLenSq)) : float3(0.0, 1.0, 0.0));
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
        if (zC <= 0.01 || zC > 10000.0) {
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
    if (zC <= 0.01 || zC > 10000.0) {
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
    uint   g_flags;
    float2 g_depthLinParams;
    float2 g_pad2;
};

Texture2D<float>  tAoDen     : register(t0);
Texture2D<float>  tDepthFull : register(t1);
Texture2D<float4> tGB0       : register(t2);
Texture2D<float4> tGB1       : register(t3);

float LoadLinearDepth(int2 c) {
    float rawD = tDepthFull.Load(int3(c, 0));
    if (g_depthLinParams.y != 0.0) {
        return (rawD >= 0.999999) ? 65000.0 : rcp(max(rawD * g_depthLinParams.x + g_depthLinParams.y, 1e-6));
    }
    return rawD;
}

float3 MultiBounceAO(float vis, float3 albedo) {
    float3 a =  2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c =  2.7552 * albedo + 0.6903;
    return saturate(max(vis, ((vis * a + b) * vis + c) * vis));
}

float4 PS_VbaoUpsample(float4 pos : SV_Position) : SV_Target0 {
    int2 fp = int2(pos.xy);
    float zC = LoadLinearDepth(fp);
    float dzdx = ddx(zC);
    float dzdy = ddy(zC);
    if (zC <= 0.01 || zC > 10000.0) {
        return float4(1.0, 1.0, 1.0, 1.0);
    }
    if (abs(dzdx) > 0.04 * zC) dzdx = 0.0;
    if (abs(dzdy) > 0.04 * zC) dzdy = 0.0;

    float3 nCRaw = tGB0.Load(int3(fp, 0)).xyz * 2.0 - 1.0;
    float3 nC = (dot(nCRaw, nCRaw) > 1e-6) ? normalize(nCRaw) : float3(0.0, 1.0, 0.0);
    float sharp = g_depthSharpness * rcp(max(zC, 0.5));

    int2 base = fp >> 1;
    int2 odd  = fp & 1;
    int2 maxH = int2(g_aoResInt) - 1;
    int2 maxF = int2(g_fullResInt) - 1;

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
        int2 fc = clamp(hc * 2, int2(0, 0), maxF);
        float sAo = tAoDen.Load(int3(hc, 0));
        float sZ  = LoadLinearDepth(fc);
        float3 sNRaw = tGB0.Load(int3(fc, 0)).xyz * 2.0 - 1.0;
        float3 sN = (dot(sNRaw, sNRaw) > 1e-6) ? normalize(sNRaw) : nC;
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

// Fused DeferredOutdoorLightTile + VBAO Joint-Bilateral Upsample + Physical Indirect-Only AO (HBAO-05 fix)
// Compiled into 4 macro variants (OUTDOOR_HAS_KEY = 0/1, OUTDOOR_HAS_DYN_ENV = 0/1) matching Frostbite's
// exact cb0 and SRV/sampler slot layouts for non-MSAA skyVis=1 gbufLayout!=2 splitLightRt=0 draws.
constexpr char kVbaoOutdoorFusedPsHlsl[] = R"HLSL(
#if OUTDOOR_HAS_KEY
cbuffer FrostbiteOutdoorGlobals : register(b0) {
    float3 g_cameraPos;
    float  _fbPad0;
    float2 g_invScreenSize;
    float2 _fbPad1;
    float4 g_invVP0;
    float4 g_invVP1;
    float4 g_invVP2;
    float4 g_invVP3;
    float4 g_cloudOffsetAndScale;
    float4 g_cloudCoverageExponentAndFade;
    float3 g_lightDir;
    float  _fbPad2;
    float4 g_keyColor;
    float4 g_keyTranslucencyParams;
    float4 g_subParams;
    float4 g_envmapParams;
    float  g_skyEnvmap8BitTexInvScale;
    float  g_colorScale;
    float2 _fbPad3;
    float4 g_envmapsMipmapCount;
};
#else
cbuffer FrostbiteOutdoorGlobals : register(b0) {
    float3 g_cameraPos;
    float  _fbPad0;
    float2 g_invScreenSize;
    float2 _fbPad1;
    float4 g_invVP0;
    float4 g_invVP1;
    float4 g_invVP2;
    float4 g_invVP3;
    float4 _unusedLightDir;
    float4 _unusedKeyColor;
    float4 _unusedTranslucency;
    float4 _unusedSubParams;
    float4 g_envmapParams;
    float  g_skyEnvmap8BitTexInvScale;
    float  g_colorScale;
    float2 _fbPad3;
    float4 g_envmapsMipmapCount;
};
#endif

cbuffer VbaoCB : register(b4) {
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
    uint   g_flags;
    float2 g_depthLinParams;
    float2 g_pad2;
};

#if OUTDOOR_HAS_KEY && OUTDOOR_HAS_DYN_ENV
SamplerState      g_cloudShadowSampler   : register(s0);
SamplerState      g_skyEnvmapSampler     : register(s1);
SamplerState      g_customSampler        : register(s2);
SamplerState      g_dynamicEnvmapSampler : register(s3);
Texture2D<float4> g_cloudShadowTexture   : register(t0);
TextureCube       g_skyEnvmap            : register(t1);
TextureCube       g_customEnvmap         : register(t2);
TextureCube       g_dynamicEnvmap        : register(t3);
Texture2D<float4> g_depthTexture         : register(t4);
Texture2D<float4> g_gbufferTexture0      : register(t5);
Texture2D<float4> g_gbufferTexture1      : register(t6);
Texture2D<float4> g_gbufferTexture2      : register(t7);
Texture2D<float4> g_gbufferTexture3      : register(t8);
Texture2D<float4> g_shadowAccumTexture   : register(t9);
#elif !OUTDOOR_HAS_KEY && OUTDOOR_HAS_DYN_ENV
SamplerState      g_skyEnvmapSampler     : register(s0);
SamplerState      g_customSampler        : register(s1);
SamplerState      g_dynamicEnvmapSampler : register(s2);
TextureCube       g_skyEnvmap            : register(t0);
TextureCube       g_customEnvmap         : register(t1);
TextureCube       g_dynamicEnvmap        : register(t2);
Texture2D<float4> g_depthTexture         : register(t3);
Texture2D<float4> g_gbufferTexture0      : register(t4);
Texture2D<float4> g_gbufferTexture1      : register(t5);
Texture2D<float4> g_gbufferTexture2      : register(t6);
Texture2D<float4> g_gbufferTexture3      : register(t7);
#elif OUTDOOR_HAS_KEY && !OUTDOOR_HAS_DYN_ENV
SamplerState      g_cloudShadowSampler   : register(s0);
SamplerState      g_skyEnvmapSampler     : register(s1);
SamplerState      g_customSampler        : register(s2);
Texture2D<float4> g_cloudShadowTexture   : register(t0);
TextureCube       g_skyEnvmap            : register(t1);
TextureCube       g_customEnvmap         : register(t2);
Texture2D<float4> g_depthTexture         : register(t3);
Texture2D<float4> g_gbufferTexture0      : register(t4);
Texture2D<float4> g_gbufferTexture1      : register(t5);
Texture2D<float4> g_gbufferTexture2      : register(t6);
Texture2D<float4> g_gbufferTexture3      : register(t7);
Texture2D<float4> g_shadowAccumTexture   : register(t8);
#else
SamplerState      g_skyEnvmapSampler     : register(s0);
SamplerState      g_customSampler        : register(s1);
TextureCube       g_skyEnvmap            : register(t0);
TextureCube       g_customEnvmap         : register(t1);
Texture2D<float4> g_depthTexture         : register(t2);
Texture2D<float4> g_gbufferTexture0      : register(t3);
Texture2D<float4> g_gbufferTexture1      : register(t4);
Texture2D<float4> g_gbufferTexture2      : register(t5);
Texture2D<float4> g_gbufferTexture3      : register(t6);
#endif

Texture2D<float> tAoDen : register(t10);

float LinearizeHwDepth(float rawD) {
    return (rawD >= 0.999999) ? 65000.0 : rcp(max(rawD * g_depthLinParams.x + g_depthLinParams.y, 1e-6));
}

float3 MultiBounceAO(float vis, float3 albedo) {
    float3 a =  2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c =  2.7552 * albedo + 0.6903;
    return saturate(max(vis, ((vis * a + b) * vis + c) * vis));
}

float ComputeUpsampledVbao(int2 fp, float zC, float3 nC) {
    float dzdx = ddx(zC);
    float dzdy = ddy(zC);
    if (zC <= 0.01 || zC > 10000.0) {
        return 1.0;
    }
    if (abs(dzdx) > 0.04 * zC) dzdx = 0.0;
    if (abs(dzdy) > 0.04 * zC) dzdy = 0.0;

    float sharp = g_depthSharpness * rcp(max(zC, 0.5));
    int2 base = fp >> 1;
    int2 odd  = fp & 1;
    int2 maxH = int2(g_aoResInt) - 1;
    int2 maxF = int2(g_fullResInt) - 1;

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
        int2 fc = clamp(hc * 2, int2(0, 0), maxF);
        float sAo = tAoDen.Load(int3(hc, 0));
        float sZ  = LinearizeHwDepth(g_depthTexture.Load(int3(fc, 0)).x);
        float3 sNRaw = g_gbufferTexture0.Load(int3(fc, 0)).xyz * 2.0 - 1.0;
        float3 sN = (dot(sNRaw, sNRaw) > 1e-6) ? normalize(sNRaw) : nC;
        float zExp = zC + float(fc.x - fp.x) * dzdx + float(fc.y - fp.y) * dzdy;
        float dz = abs(sZ - zExp) * sharp;
        float wN = saturate((dot(nC, sN) - 0.35) * (1.0 / 0.45));
        float w = bw[i] * exp2(-dz * dz * 16.0) * wN + 1e-5;
        aoSum += sAo * w;
        wSum  += w;
    }
    return saturate(aoSum * rcp(wSum));
}

struct OutdoorVbaoOut {
    float4 color   : SV_Target0;
    float4 localAo : SV_Target1;
};

OutdoorVbaoOut PS_OutdoorLightVbao(float4 pos : SV_Position) {
    int2 fp = int2(pos.xy);
    float2 screenUv = pos.xy * g_invScreenSize;

    float4 gb0 = g_gbufferTexture0.Load(int3(fp, 0));
    float4 gb1 = g_gbufferTexture1.Load(int3(fp, 0));
    float4 gb2 = g_gbufferTexture2.Load(int3(fp, 0));
    float3 gb3 = g_gbufferTexture3.Load(int3(fp, 0)).xyz;
    float rawDepth = g_depthTexture.Load(int3(fp, 0)).x;

    int matId = (int)round(gb2.w * 255.0);
    float4 gb1Sq = gb1 * gb1;

    float3 specColor = gb1Sq.www;
#if OUTDOOR_HAS_DYN_ENV
    if (matId == 3) {
        float y16 = (gb1.w * 65280.0 + gb2.y * 255.0) * (1.0 / 65535.0);
        float cb = gb2.x;
        float cr = gb2.z;
        float3 ycbcrRgb = saturate(float3(
            y16 + 1.574806 * cr - 0.787403,
            y16 - 0.187323 * cb - 0.468126 * cr + 0.327724,
            y16 + 1.855599 * cb - 0.927799));
        specColor = ycbcrRgb * ycbcrRgb;
    }
#endif

    float smooth = (specColor.x > 0.0) ? gb0.w : 0.0;

    float3 nRaw = gb0.xyz * 2.0 - 1.0;
    float nRawLenSq = dot(nRaw, nRaw);
    float3 N = (nRawLenSq > 1e-6) ? (nRaw * rsqrt(max(nRawLenSq, 1e-6))) : float3(0.0, 1.0, 0.0);

    float2 ndcXY = (screenUv * 2.0 - 1.0) * float2(1.0, -1.0);
    float4 clipPos = float4(ndcXY, rawDepth, 1.0);
    float4 worldH = float4(
        dot(clipPos, g_invVP0),
        dot(clipPos, g_invVP1),
        dot(clipPos, g_invVP2),
        dot(clipPos, g_invVP3));
    float3 worldRel = worldH.xyz * rcp(worldH.w);
    float vLenSq = dot(worldRel, worldRel);
    float3 V = (vLenSq > 1e-8) ? (-worldRel * rsqrt(max(vLenSq, 1e-8))) : float3(0.0, 0.0, 1.0);
    float3 R = reflect(-V, N);

    // Inline 4-tap joint-bilateral VBAO upsample + physical indirect-only modulation
    float zC = LinearizeHwDepth(rawDepth);
    float rawVis = ComputeUpsampledVbao(fp, zC, N);
    float aoPow = pow(max(rawVis, 1e-5), g_powerExponent);
    float3 aoDiff = aoPow.xxx;
    if (g_multiBounceStrength > 0.0) {
        float3 mb = MultiBounceAO(rawVis, gb1Sq.rgb);
        aoDiff = pow(max(lerp(rawVis.xxx, mb, g_multiBounceStrength), 1e-5), g_powerExponent);
    }

    // Lagarde & de Rousiers (SIGGRAPH 2014 Frostbite PBR) Specular Occlusion
    float NdotV = saturate(dot(N, V));
    float roughness = saturate(1.0 - smooth);
    float specAO = saturate(pow(max(NdotV + aoPow, 1e-4), exp2(-16.0 * roughness - 1.0)) - 1.0 + aoPow);

#if OUTDOOR_HAS_KEY
    float sunShadow = g_shadowAccumTexture.Load(int3(fp, 0)).x;
    float worldY = worldRel.y + g_cameraPos.y;
    float2 cloudUv = (worldY * g_lightDir.xz * g_cloudOffsetAndScale.w + worldRel.xz)
                     * g_cloudOffsetAndScale.z + g_cloudOffsetAndScale.xy;
    float cloudBase = saturate(g_cloudShadowTexture.SampleLevel(g_cloudShadowSampler, cloudUv, 0.0).x
                               + g_cloudCoverageExponentAndFade.x);
    float cloud = (cloudBase > 0.0) ? exp2(log2(cloudBase) * g_cloudCoverageExponentAndFade.y) : 0.0;
    float cloudFade = saturate(length(worldRel) * g_cloudCoverageExponentAndFade.z + g_cloudCoverageExponentAndFade.w);
    cloudFade *= cloudFade;
    sunShadow *= lerp(cloud, 1.0, cloudFade);

    float NdotL = dot(N, g_lightDir);
    // Chan (SIGGRAPH 2018) micro-shadowing: restores crisp contact shadows in tight sunlit
    // crevices (curb seams, wheel arches, vents) beyond CSM resolution/bias while leaving
    // open sunlit surfaces (NdotL + 2*aoPow >= 1) completely untouched.
    float microShadow = saturate(saturate(NdotL) + 2.0 * aoPow - 1.0);
    float3 directDiff = saturate(NdotL) * g_keyColor.rgb * sunShadow * microShadow;

    float specPower = exp2(smooth * 11.0) * 1.443 + 1.443;
    float3 hRaw = V + g_lightDir;
    float hLenSq = dot(hRaw, hRaw);
    float3 H = (hLenSq > 1e-8) ? (hRaw * rsqrt(max(hLenSq, 1e-8))) : float3(0.0, 0.0, 0.0);
    float NdotH = saturate(dot(H, N));
    float specLobe = exp2(NdotH * specPower - specPower) * (specPower * 0.086625 + 0.875);
    float3 directSpec = specLobe * directDiff * g_keyColor.w;
#endif

    float3 envTerm = float3(0.0, 0.0, 0.0);
    float outAlpha = 1.0;

#if OUTDOOR_HAS_DYN_ENV
    if (matId == 3) {
        float maxMip = float(int(g_envmapsMipmapCount.z) - 1);
        float lod = min(maxMip, max(trunc(g_envmapsMipmapCount.z) - smooth * 15.0 + 5.0, 0.0));
        float3 dynEnv = g_dynamicEnvmap.SampleLevel(g_dynamicEnvmapSampler, R, lod).rgb;
        envTerm = dynEnv * specAO;
        outAlpha = 0.0;
    } else
#endif
    {
        float absSky = abs(gb2.x);
        float skyVis = (absSky > 1e-6) ? exp2(log2(absSky) * g_envmapParams.z)
                                       : ((g_envmapParams.z == 0.0) ? 1.0 : 0.0);
        float skyAtten = skyVis;
#if OUTDOOR_HAS_KEY
        skyAtten *= lerp(g_envmapParams.w, 1.0, sunShadow);
#endif
        float2 maxMips = float2(int2(g_envmapsMipmapCount.xy) - 1);
        float2 lods = min(maxMips, max(trunc(g_envmapsMipmapCount.xy) - smooth * 15.0 + 5.0, 0.0));
        float customEnv = g_customEnvmap.SampleLevel(g_customSampler, R, lods.y).x;
        float3 skyEnv = g_skyEnvmap.SampleLevel(g_skyEnvmapSampler, R, lods.x).rgb;
        float3 skyContrib = skyEnv * skyAtten * g_skyEnvmap8BitTexInvScale;
        float3 customContrib = customEnv * (gb3 + g_envmapParams.y) * (1.0 - skyVis);
        envTerm = (skyContrib + customContrib) * specAO;
        outAlpha = 1.0;
    }

#if OUTDOOR_HAS_KEY
    if (matId == 2) {
        float wrap = saturate(((NdotL * 1.149890 - 2.145640) * NdotL + 0.841609) * NdotL + 0.154141);
        directDiff += wrap * g_subParams.rgb * sunShadow;
    }
    if (matId >= 5 && (g_flags & 1u) != 0u) {
        float2 thick = 1.0 - float2(saturate(gb2.y), saturate(gb2.w - 0.019608));
        float3 bentL = N * g_keyTranslucencyParams.w + g_lightDir;
        float backDot = saturate(dot(V, -bentL));
        float2 atten = exp2(thick * g_keyTranslucencyParams.y * -1.442695);
        float transTerm = (backDot * g_keyTranslucencyParams.z + g_keyTranslucencyParams.x) * (atten.x + atten.y);
        directDiff += transTerm * g_keyColor.rgb;
    }
#endif

    // Direct sunlight uses Chan micro-shadowing in tight cavities only; indirect envmaps use
    // Lagarde specAO; indirect GI (GB3) and pre-drawn deferred local lights (via dual-source
    // blend Dest * SV_Target1) use Jimenez multi-bounce giAo while protecting bright emissives.
    float3 specTotal = envTerm;
#if OUTDOOR_HAS_KEY
    specTotal += directSpec;
#endif
    float3 outRgb = specTotal * specColor;
#if OUTDOOR_HAS_KEY
    outRgb += gb1Sq.rgb * directDiff;
#endif

    float giFactor = (matId != 0) ? 1.0 : gb2.y;
    float3 giAlbedo = lerp(gb1Sq.rgb, float3(1.0, 1.0, 1.0), giFactor);
    float gb3Luma = dot(gb3, float3(0.2126, 0.7152, 0.0722));
    float emissiveProtect = (matId == 0 && gb2.y > 0.5) ? smoothstep(1.2, 4.0, gb3Luma) : 0.0;
    float3 giAo = lerp(aoDiff, float3(1.0, 1.0, 1.0), emissiveProtect);
    outRgb += gb3 * giAlbedo * giAo;

    OutdoorVbaoOut o;
    o.color   = float4(outRgb, outAlpha);
    o.localAo = float4(giAo, 1.0);
    return o;
}
)HLSL";

// ============================================================================
// State & Hook Storage (Zero thread_local, Trivially Destructible Statics)
// ============================================================================

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::NoDestruct<SafetyHookMid>    g_drawViewDeferredMidHook{};
ru::NoDestruct<SafetyHookMid>    g_drawOutdoorLightMidHook{};
ru::NoDestruct<SafetyHookMid>    g_drawViewHbaoMidHook{};
ru::NoDestruct<SafetyHookInline> g_drawHbaoHook{};

std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_shuttingDown{false};
std::atomic<bool>     g_vbaoEnabled{false};
std::atomic<bool>     g_flushStateVerified{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<int>      g_lastLoggedState{-1}; // -1=unlogged, 0=stock, 1=pass16 vbao, 2=fused pass13 vbao
std::atomic<bool>     g_loggedFuseReject{false};
std::atomic<bool>     g_loggedSkyVisSkip{false};

ru::seh::FaultSite g_vbaoSehFault{"Vbao::MemoryAccess"};

struct CapturedViewGBuffer {
    bool valid = false;
    uint32_t viewIndex = 0;
    const void* gb0Tex = nullptr;
    const void* gb1Tex = nullptr;
    const void* gb2Tex = nullptr;
};

struct CapturedDeferredView {
    bool        valid           = false;
    bool        dynamicAOEnable = false;
    int32_t     dynamicAOMethod = 0;
    uint32_t    viewIndex       = 0;
    uint32_t    viewMode        = 0;
    uint32_t    dirtyFlags      = 0;
    const void* hwDepthTex      = nullptr;
    const void* gb0Tex          = nullptr;
    const void* gb1Tex          = nullptr;
    const void* gb2Tex          = nullptr;
    float       viewMat[16]{};
    float       fovY            = 1.0f;
    float       depthLinParams[2]{};
    float       hbaoRadius      = 1.0f;
    float       hbaoContrast    = 1.4f;
    float       hbaoPowerExp    = 1.0f;
};

struct FusedViewState {
    bool     valid     = false;
    uint32_t viewIndex = 0;
};

SRWLOCK g_captureLock = SRWLOCK_INIT;
CapturedViewGBuffer  g_capturedView{};
CapturedDeferredView g_capturedDeferred{};
FusedViewState       g_fusedView{};

struct VbaoD3DResources {
    ID3D11Device*             device       = nullptr;
    ID3D11VertexShader*       vs           = nullptr;
    ID3D11ComputeShader*      csPrefilter  = nullptr;
    ID3D11ComputeShader*      csMain       = nullptr;
    ID3D11ComputeShader*      csDenoise    = nullptr;
    ID3D11PixelShader*        psUpsample   = nullptr;
    ID3D11PixelShader*        psOutdoorFused[kOutdoorVariantCount]{};
    ID3D11Buffer*             cbPrefilter  = nullptr;
    ID3D11Buffer*             cbVbao       = nullptr;
    ID3D11SamplerState*       pointClamp   = nullptr;
    ID3D11RasterizerState*    rs           = nullptr;
    ID3D11DepthStencilState*  ds           = nullptr;
    ID3D11BlendState*         bsMultiply     = nullptr;
    ID3D11BlendState*         bsOpaque       = nullptr;
    ID3D11BlendState*         bsFusedDualSrc = nullptr;
    ID3D11Texture2D*          blackTex     = nullptr;
    ID3D11ShaderResourceView* blackSrv     = nullptr;

    uint32_t                  width        = 0;
    uint32_t                  height       = 0;
    uint32_t                  aoWidth      = 0;
    uint32_t                  aoHeight     = 0;
    ID3D11Texture2D*          depthPyrTex  = nullptr;
    ID3D11ShaderResourceView* depthPyrSrv  = nullptr;
    ID3D11UnorderedAccessView* depthPyrUav[kDepthPyramidMips]{};
    ID3D11Texture2D*          aoRawTex     = nullptr;
    ID3D11ShaderResourceView* aoRawSrv     = nullptr;
    ID3D11UnorderedAccessView* aoRawUav    = nullptr;
    ID3D11Texture2D*          aoDenTex     = nullptr;
    ID3D11ShaderResourceView* aoDenSrv     = nullptr;
    ID3D11UnorderedAccessView* aoDenUav    = nullptr;
};

SRWLOCK g_d3dLock = SRWLOCK_INIT;
VbaoD3DResources g_d3d{};
bool g_compileFailed = false;
const ID3D11Device* g_failedDevice = nullptr;

void ReleaseResolutionTargetsLocked() noexcept {
    for (uint32_t i = 0; i < kDepthPyramidMips; ++i) {
        SafeRelease(g_d3d.depthPyrUav[i]);
    }
    SafeRelease(g_d3d.depthPyrSrv);
    SafeRelease(g_d3d.depthPyrTex);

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
    SafeRelease(g_d3d.bsFusedDualSrc);
    SafeRelease(g_d3d.bsOpaque);
    SafeRelease(g_d3d.bsMultiply);
    SafeRelease(g_d3d.ds);
    SafeRelease(g_d3d.rs);
    SafeRelease(g_d3d.pointClamp);
    SafeRelease(g_d3d.cbVbao);
    SafeRelease(g_d3d.cbPrefilter);
    for (uint32_t v = 0; v < kOutdoorVariantCount; ++v) {
        SafeRelease(g_d3d.psOutdoorFused[v]);
    }
    SafeRelease(g_d3d.psUpsample);
    SafeRelease(g_d3d.csDenoise);
    SafeRelease(g_d3d.csMain);
    SafeRelease(g_d3d.csPrefilter);
    SafeRelease(g_d3d.vs);
    SafeRelease(g_d3d.device);
}

bool EnsureStaticResourcesLocked(ID3D11Device* dev) noexcept {
    if (g_d3d.device == dev && g_d3d.psUpsample != nullptr &&
        g_d3d.psOutdoorFused[3] != nullptr && g_d3d.bsFusedDualSrc != nullptr) {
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

    ID3DBlob* vsBlob   = nullptr;
    ID3DBlob* prefBlob = nullptr;
    ID3DBlob* mainBlob = nullptr;
    ID3DBlob* denBlob  = nullptr;
    ID3DBlob* upsBlob  = nullptr;
    ID3DBlob* outBlobs[kOutdoorVariantCount]{};

    bool compiled =
        CompileHlslShader("Vbao", kVbaoVsHlsl, sizeof(kVbaoVsHlsl) - 1,
                          "VS_VbaoFullscreen", "VS_VbaoFullscreen", "vs_5_0", vsBlob) &&
        CompileHlslShader("Vbao", kVbaoPrefilterCsHlsl, sizeof(kVbaoPrefilterCsHlsl) - 1,
                          "CS_VbaoPrefilterDepth", "CS_VbaoPrefilterDepth", "cs_5_0", prefBlob) &&
        CompileHlslShader("Vbao", kVbaoMainCsHlsl, sizeof(kVbaoMainCsHlsl) - 1,
                          "CS_VbaoMain", "CS_VbaoMain", "cs_5_0", mainBlob) &&
        CompileHlslShader("Vbao", kVbaoDenoiseCsHlsl, sizeof(kVbaoDenoiseCsHlsl) - 1,
                          "CS_VbaoDenoise", "CS_VbaoDenoise", "cs_5_0", denBlob) &&
        CompileHlslShader("Vbao", kVbaoUpsamplePsHlsl, sizeof(kVbaoUpsamplePsHlsl) - 1,
                          "PS_VbaoUpsample", "PS_VbaoUpsample", "ps_5_0", upsBlob);

    for (uint32_t v = 0; compiled && v < kOutdoorVariantCount; ++v) {
        const D3D_SHADER_MACRO macros[3] = {
            {"OUTDOOR_HAS_KEY",     ((v & 1U) != 0U) ? "1" : "0"},
            {"OUTDOOR_HAS_DYN_ENV", ((v & 2U) != 0U) ? "1" : "0"},
            {nullptr, nullptr},
        };
        compiled = CompileHlslShader(
            "Vbao",
            kVbaoOutdoorFusedPsHlsl,
            sizeof(kVbaoOutdoorFusedPsHlsl) - 1,
            "PS_OutdoorLightVbao",
            "PS_OutdoorLightVbao",
            "ps_5_0",
            outBlobs[v],
            macros);
    }

    if (!compiled) {
        SafeRelease(vsBlob);
        SafeRelease(prefBlob);
        SafeRelease(mainBlob);
        SafeRelease(denBlob);
        SafeRelease(upsBlob);
        for (auto*& b : outBlobs) {
            SafeRelease(b);
        }
        g_compileFailed = true;
        g_failedDevice  = dev;
        return false;
    }

    bool ok = true;
    ok = ok && SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_d3d.vs));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(prefBlob->GetBufferPointer(), prefBlob->GetBufferSize(), nullptr, &g_d3d.csPrefilter));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(mainBlob->GetBufferPointer(), mainBlob->GetBufferSize(), nullptr, &g_d3d.csMain));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(denBlob->GetBufferPointer(), denBlob->GetBufferSize(), nullptr, &g_d3d.csDenoise));
    ok = ok && SUCCEEDED(dev->CreatePixelShader(upsBlob->GetBufferPointer(), upsBlob->GetBufferSize(), nullptr, &g_d3d.psUpsample));
    for (uint32_t v = 0; ok && v < kOutdoorVariantCount; ++v) {
        ok = ok && SUCCEEDED(dev->CreatePixelShader(
            outBlobs[v]->GetBufferPointer(), outBlobs[v]->GetBufferSize(), nullptr, &g_d3d.psOutdoorFused[v]));
    }

    SafeRelease(vsBlob);
    SafeRelease(prefBlob);
    SafeRelease(mainBlob);
    SafeRelease(denBlob);
    SafeRelease(upsBlob);
    for (auto*& b : outBlobs) {
        SafeRelease(b);
    }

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

        // Dual-source blend for fused Pass 13 DeferredOutdoorLightTile:
        //   RGB:   o0.rgb * 1 + Dest.rgb * o1.rgb  (modulates pre-drawn local lights by giAo in 1 pass)
        //   Alpha: o0.a   * 1 + Dest.a   * 0       (preserves exact Frostbite matId==3 ? 0 : 1 alpha)
        D3D11_BLEND_DESC bdDual{};
        bdDual.RenderTarget[0].BlendEnable           = TRUE;
        bdDual.RenderTarget[0].SrcBlend              = D3D11_BLEND_ONE;
        bdDual.RenderTarget[0].DestBlend             = D3D11_BLEND_SRC1_COLOR;
        bdDual.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
        bdDual.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
        bdDual.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ZERO;
        bdDual.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
        bdDual.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok = ok && SUCCEEDED(dev->CreateBlendState(&bdDual, &g_d3d.bsFusedDualSrc));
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
        td.Width            = w;
        td.Height           = h;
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

struct ScopedD3D11State {
    ID3D11DeviceContext* ctx = nullptr;

    ID3D11VertexShader*      vs = nullptr;
    ID3D11PixelShader*       ps = nullptr;
    ID3D11GeometryShader*    gs = nullptr;
    ID3D11HullShader*        hs = nullptr;
    ID3D11DomainShader*      ds = nullptr;
    ID3D11ComputeShader*     cs = nullptr;
    ID3D11InputLayout*       il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

    ID3D11BlendState*        blend = nullptr;
    float                    blendFactor[4]{};
    UINT                     sampleMask = 0xFFFFFFFFU;
    ID3D11DepthStencilState* depthStencil = nullptr;
    UINT                     stencilRef = 0;
    ID3D11RasterizerState*   rasterizer = nullptr;

    UINT                     numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT           viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT                     numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT               scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};

    ID3D11RenderTargetView*    rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView*    dsv = nullptr;
    ID3D11UnorderedAccessView* omUavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
    bool                       hasOmUav = false;

    ID3D11ShaderResourceView*  psSrvs[4]{};
    ID3D11SamplerState*        psSamplers[1]{};
    SavedConstantBuffers<1>    psCbs{};

    ID3D11ShaderResourceView*  csSrvs[4]{};
    ID3D11UnorderedAccessView* csUavs[kDepthPyramidMips]{};
    ID3D11SamplerState*        csSamplers[1]{};
    SavedConstantBuffers<1>    csCbs{};

    explicit ScopedD3D11State(ID3D11DeviceContext* c) noexcept : ctx(c) {
        if (!ctx) return;
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->IAGetInputLayout(&il);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->OMGetBlendState(&blend, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&depthStencil, &stencilRef);
        ctx->RSGetState(&rasterizer);
        ctx->RSGetViewports(&numViewports, viewports);
        ctx->RSGetScissorRects(&numScissors, scissors);
        ctx->OMGetRenderTargetsAndUnorderedAccessViews(
            D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv,
            0, D3D11_PS_CS_UAV_REGISTER_COUNT, omUavs);
        for (auto* u : omUavs) {
            if (u) {
                hasOmUav = true;
                break;
            }
        }
        ctx->PSGetShaderResources(0, 4, psSrvs);
        ctx->PSGetSamplers(0, 1, psSamplers);
        psCbs.SavePS(ctx, 0u);
        ctx->CSGetShaderResources(0, 4, csSrvs);
        ctx->CSGetUnorderedAccessViews(0, kDepthPyramidMips, csUavs);
        ctx->CSGetSamplers(0, 1, csSamplers);
        csCbs.SaveCS(ctx, 0u);
    }

    ~ScopedD3D11State() noexcept {
        if (!ctx) return;
        // Clear SRVs & UAVs first so no resource-binding hazard can occur while restoring OM/CS targets.
        ID3D11ShaderResourceView*  nullSrvs[4]{};
        ID3D11UnorderedAccessView* nullUavs[kDepthPyramidMips]{};
        ctx->PSSetShaderResources(0, 4, nullSrvs);
        ctx->CSSetShaderResources(0, 4, nullSrvs);
        ctx->CSSetUnorderedAccessViews(0, kDepthPyramidMips, nullUavs, nullptr);

        if (hasOmUav) {
            UINT firstUav = D3D11_PS_CS_UAV_REGISTER_COUNT;
            for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i) {
                if (omUavs[i]) {
                    firstUav = i;
                    break;
                }
            }
            const UINT numRtvs = (std::min)(firstUav, static_cast<UINT>(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT));
            const UINT numUavs = D3D11_PS_CS_UAV_REGISTER_COUNT - firstUav;
            UINT keepCounts[D3D11_PS_CS_UAV_REGISTER_COUNT];
            for (UINT& kc : keepCounts) kc = static_cast<UINT>(-1);
            ctx->OMSetRenderTargetsAndUnorderedAccessViews(
                numRtvs, numRtvs > 0 ? rtvs : nullptr, dsv,
                firstUav, numUavs, omUavs + firstUav, keepCounts);
        } else {
            ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        }

        UINT keepCsCounts[kDepthPyramidMips];
        for (UINT& kc : keepCsCounts) kc = static_cast<UINT>(-1);
        ctx->CSSetUnorderedAccessViews(0, kDepthPyramidMips, csUavs, keepCsCounts);
        ctx->CSSetShaderResources(0, 4, csSrvs);
        ctx->CSSetSamplers(0, 1, csSamplers);
        csCbs.RestoreCS(ctx, 0u);

        ctx->PSSetShaderResources(0, 4, psSrvs);
        ctx->PSSetSamplers(0, 1, psSamplers);
        psCbs.RestorePS(ctx, 0u);

        ctx->RSSetViewports(numViewports, viewports);
        ctx->RSSetScissorRects(numScissors, scissors);
        ctx->RSSetState(rasterizer);
        ctx->OMSetDepthStencilState(depthStencil, stencilRef);
        ctx->OMSetBlendState(blend, blendFactor, sampleMask);
        ctx->IASetPrimitiveTopology(topo);
        ctx->IASetInputLayout(il);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        ctx->HSSetShader(hs, nullptr, 0);
        ctx->DSSetShader(ds, nullptr, 0);
        ctx->CSSetShader(cs, nullptr, 0);

        for (auto*& p : rtvs)       SafeRelease(p);
        SafeRelease(dsv);
        for (auto*& p : omUavs)     SafeRelease(p);
        for (auto*& p : psSrvs)     SafeRelease(p);
        for (auto*& p : psSamplers) SafeRelease(p);
        psCbs.Release();
        for (auto*& p : csSrvs)     SafeRelease(p);
        for (auto*& p : csUavs)     SafeRelease(p);
        for (auto*& p : csSamplers) SafeRelease(p);
        csCbs.Release();
        SafeRelease(rasterizer);
        SafeRelease(depthStencil);
        SafeRelease(blend);
        SafeRelease(il);
        SafeRelease(cs);
        SafeRelease(ds);
        SafeRelease(hs);
        SafeRelease(gs);
        SafeRelease(ps);
        SafeRelease(vs);
    }

    ScopedD3D11State(const ScopedD3D11State&) = delete;
    ScopedD3D11State& operator=(const ScopedD3D11State&) = delete;
};

// ============================================================================
// SEH Input Extraction from WorldRendererView & HbaoDrawParams
// ============================================================================

bool IsPlausibleUserPtr(uintptr_t p) noexcept {
    return (p >= 0x10000ULL && p < 0x00007FFFFFFFFFFFULL);
}

ID3D11ShaderResourceView* ReadTextureSrvAtOffsetSeh(const void* dx11Tex, uintptr_t offset) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(dx11Tex);
    if (!IsPlausibleUserPtr(addr)) {
        return nullptr;
    }
    __try {
        auto* srv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(addr + offset);
        return IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srv)) ? srv : nullptr;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        return nullptr;
    }
}

ID3D11ShaderResourceView* ReadTextureSrvSeh(const void* dx11Tex) noexcept {
    return ReadTextureSrvAtOffsetSeh(dx11Tex, kOffDx11TextureSrv);
}

bool MatchesDx11TextureSrvSeh(ID3D11ShaderResourceView* boundSrv, const void* dx11Tex) noexcept {
    if (!boundSrv || !dx11Tex) {
        return false;
    }
    if (boundSrv == ReadTextureSrvAtOffsetSeh(dx11Tex, kOffDx11TextureSrv)) {
        return true;
    }
    if (boundSrv == ReadTextureSrvAtOffsetSeh(dx11Tex, kOffDx11TextureLinSrv)) {
        return true;
    }
    return boundSrv == ReadTextureSrvAtOffsetSeh(dx11Tex, kOffDx11TextureAltSrv);
}

bool CaptureDeferredViewSeh(
    uintptr_t viewAddr,
    uintptr_t deferredParamsAddr,
    CapturedDeferredView& out,
    const char*& outFailStage) noexcept {
    out = {};
    outFailStage = nullptr;
    if (!IsPlausibleUserPtr(viewAddr) || !IsPlausibleUserPtr(deferredParamsAddr)) {
        return false;
    }
    __try {
        const bool    dynamicAOEnable = (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewDynamicAOEnable) != 0U);
        const int32_t dynamicAOMethod = *reinterpret_cast<const int32_t*>(viewAddr + kOffViewDynamicAOMethod);
        const uint32_t viewMode       = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewMode);
        if (!dynamicAOEnable || dynamicAOMethod != 1 || viewMode == kWorldViewModeDynamicAO) {
            return false;
        }

        const uint32_t dirtyFlags = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewDirtyFlags);

        const float nearPlane = *reinterpret_cast<const float*>(viewAddr + kOffViewNearPlane);
        const float farPlane  = *reinterpret_cast<const float*>(viewAddr + kOffViewFarPlane);
        if (!std::isfinite(nearPlane) || !std::isfinite(farPlane) || nearPlane <= 0.001f || farPlane <= nearPlane) {
            outFailStage = "nearFar";
            return false;
        }

        const auto hwDepthTex = *reinterpret_cast<const void* const*>(deferredParamsAddr + kOffDefParamsHwDepthTex);
        const auto gb0Tex     = *reinterpret_cast<const void* const*>(deferredParamsAddr + kOffDefParamsGB0Tex);
        const auto gb1Tex     = *reinterpret_cast<const void* const*>(deferredParamsAddr + kOffDefParamsGB1Tex);
        const auto gb2Tex     = *reinterpret_cast<const void* const*>(deferredParamsAddr + kOffDefParamsGB2Tex);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(hwDepthTex)) ||
            !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gb0Tex)) ||
            !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gb1Tex)) ||
            !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(gb2Tex))) {
            outFailStage = "defParamsTexPtrs";
            return false;
        }

        // When DynamicAOMethod == 1 (HBAO/VBAO), WorldRenderer::drawView skips drawSsao and defers
        // RenderView::updateMatrices (0x1405B22C0) until Pass 16. If dirtyFlags bit 0 is still set
        // here, derive the exact transposed 3x3 inverse view axes directly from currView.transform.
        if ((dirtyFlags & 1U) == 0U) {
            std::memcpy(out.viewMat, reinterpret_cast<const void*>(viewAddr + kOffViewMatrix), sizeof(out.viewMat));
        } else {
            const auto* xf = reinterpret_cast<const float*>(viewAddr + kOffViewTransform);
            const float r0[3] = {xf[0], xf[1], xf[2]};
            const float r1[3] = {xf[4], xf[5], xf[6]};
            const float r2[3] = {xf[8], xf[9], xf[10]};
            const float d0 = r0[0] * r0[0] + r0[1] * r0[1] + r0[2] * r0[2];
            const float d1 = r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2];
            const float d2 = r2[0] * r2[0] + r2[1] * r2[1] + r2[2] * r2[2];
            if (!std::isfinite(d0) || !std::isfinite(d1) || !std::isfinite(d2) ||
                d0 < 1e-8f || d1 < 1e-8f || d2 < 1e-8f) {
                outFailStage = "dirtyTransform";
                return false;
            }
            const float inv0 = 1.0f / d0;
            const float inv1 = 1.0f / d1;
            const float inv2 = 1.0f / d2;
            std::memset(out.viewMat, 0, sizeof(out.viewMat));
            out.viewMat[0]  = r0[0] * inv0; out.viewMat[1]  = r1[0] * inv1; out.viewMat[2]  = r2[0] * inv2;
            out.viewMat[4]  = r0[1] * inv0; out.viewMat[5]  = r1[1] * inv1; out.viewMat[6]  = r2[1] * inv2;
            out.viewMat[8]  = r0[2] * inv0; out.viewMat[9]  = r1[2] * inv1; out.viewMat[10] = r2[2] * inv2;
            out.viewMat[15] = 1.0f;
        }

        out.viewIndex       = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.viewMode        = viewMode;
        out.dirtyFlags      = dirtyFlags;
        out.dynamicAOEnable = dynamicAOEnable;
        out.dynamicAOMethod = dynamicAOMethod;
        out.hwDepthTex      = hwDepthTex;
        out.gb0Tex          = gb0Tex;
        out.gb1Tex          = gb1Tex;
        out.gb2Tex          = gb2Tex;
        out.fovY            = *reinterpret_cast<const float*>(viewAddr + kOffViewFovY);
        out.depthLinParams[0] = (1.0f / farPlane) - (1.0f / nearPlane);
        out.depthLinParams[1] = (1.0f / nearPlane);

        out.hbaoRadius   = 1.0f;
        out.hbaoContrast = 1.4f;
        out.hbaoPowerExp = 1.0f;
        const auto visContainer = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewVisEnvContainer);
        if (IsPlausibleUserPtr(visContainer)) {
            const auto visState = *reinterpret_cast<const uintptr_t*>(visContainer + kOffVisEnvContainerState);
            if (IsPlausibleUserPtr(visState)) {
                out.hbaoRadius   = *reinterpret_cast<const float*>(visState + kOffVisEnvHbaoRadius);
                out.hbaoContrast = *reinterpret_cast<const float*>(visState + kOffVisEnvHbaoContrast);
                out.hbaoPowerExp = *reinterpret_cast<const float*>(visState + kOffVisEnvHbaoPowerExp);
            }
        }

        out.valid = true;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        out = {};
        outFailStage = "captureSeh";
        return false;
    }
}

bool ReadHbaoMultiplyBlendSeh(const void* hbaoDrawParams, bool& outMultiplyBlend) noexcept {
    outMultiplyBlend = true;
    const auto paramsAddr = reinterpret_cast<uintptr_t>(hbaoDrawParams);
    if (!IsPlausibleUserPtr(paramsAddr)) {
        return false;
    }
    __try {
        outMultiplyBlend = (*reinterpret_cast<const uint8_t*>(paramsAddr + kOffHbaoMultiplyBlend) != 0U);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        outMultiplyBlend = true;
        return false;
    }
}

struct OutdoorDrawContext {
    void*                renderCtx       = nullptr;
    void*                drawParams      = nullptr;
    ID3D11DeviceContext* d3dCtx          = nullptr;
    FnDrawImmediate      fnDrawImmediate = nullptr;
    uint32_t             perm            = 0U;
};

bool ReadOutdoorDrawContextSeh(
    uintptr_t renderCtxAddr,
    uintptr_t drawParamsAddr,
    OutdoorDrawContext& out) noexcept {
    out = {};
    if (!IsPlausibleUserPtr(renderCtxAddr) || !IsPlausibleUserPtr(drawParamsAddr)) {
        return false;
    }
    __try {
        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        const auto vtbl = *reinterpret_cast<const uintptr_t*>(renderCtxAddr);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) || !IsPlausibleUserPtr(vtbl)) {
            return false;
        }
        const auto fnDraw = *reinterpret_cast<const FnDrawImmediate*>(vtbl + kOffDx11CtxVtblDrawImm);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(fnDraw))) {
            return false;
        }
        out.renderCtx       = reinterpret_cast<void*>(renderCtxAddr);
        out.drawParams      = reinterpret_cast<void*>(drawParamsAddr);
        out.d3dCtx          = d3dCtx;
        out.fnDrawImmediate = fnDraw;
        out.perm            = *reinterpret_cast<const uint32_t*>(drawParamsAddr - 0x80ULL);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        out = {};
        return false;
    }
}

bool CaptureViewGBuffersSeh(uintptr_t viewAddr, CapturedViewGBuffer& out) noexcept {
    out = {};
    if (!IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        out.viewIndex = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.gb0Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB0Tex);
        out.gb1Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB1Tex);
        out.gb2Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB2Tex);
        out.valid     = IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.gb0Tex));
        return out.valid;
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        out = {};
        return false;
    }
}

struct VbaoDrawInputs {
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
    if (!IsPlausibleUserPtr(ctxAddr) || !IsPlausibleUserPtr(paramsAddr) || !captured.valid) {
        return false;
    }
    __try {
        const auto d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffDx11CtxD3dContext);
        const auto targetRt = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffHbaoTargetRt);
        const auto depthTex = *reinterpret_cast<const void* const*>(paramsAddr + kOffHbaoFullLinDepthTex);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) ||
            !IsPlausibleUserPtr(targetRt) ||
            !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(depthTex))) {
            return false;
        }

        const auto dstRtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(targetRt + kOffDx11RtRtv0);
        if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dstRtv))) {
            return false;
        }

        auto* depthSrv = ReadTextureSrvSeh(depthTex);
        auto* gb0Srv   = ReadTextureSrvSeh(captured.gb0Tex);
        if (!depthSrv || !gb0Srv) {
            return false;
        }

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

float SanitizeFinite(float v, float fallback) noexcept {
    return std::isfinite(v) ? v : fallback;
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

bool AcquireVbaoSnapshot(ID3D11Device* dev, uint32_t w, uint32_t h, VbaoD3DResources& snap) noexcept {
    snap = {};
    bool ready = false;
    AcquireSRWLockExclusive(&g_d3dLock);
    if (EnsureStaticResourcesLocked(dev) && EnsureResolutionTargetsLocked(dev, w, h)) {
        snap = g_d3d;
        snap.vs->AddRef();
        snap.csPrefilter->AddRef();
        snap.csMain->AddRef();
        snap.csDenoise->AddRef();
        snap.psUpsample->AddRef();
        for (uint32_t v = 0; v < kOutdoorVariantCount; ++v) {
            snap.psOutdoorFused[v]->AddRef();
        }
        snap.cbPrefilter->AddRef();
        snap.cbVbao->AddRef();
        snap.pointClamp->AddRef();
        snap.rs->AddRef();
        snap.ds->AddRef();
        snap.bsMultiply->AddRef();
        snap.bsOpaque->AddRef();
        snap.bsFusedDualSrc->AddRef();
        snap.blackSrv->AddRef();
        snap.depthPyrSrv->AddRef();
        for (uint32_t m = 0; m < kDepthPyramidMips; ++m) {
            snap.depthPyrUav[m]->AddRef();
        }
        snap.aoRawSrv->AddRef();
        snap.aoRawUav->AddRef();
        snap.aoDenSrv->AddRef();
        snap.aoDenUav->AddRef();
        ready = true;
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    return ready;
}

struct VbaoSnapshotGuard {
    VbaoD3DResources& s;
    ~VbaoSnapshotGuard() noexcept {
        SafeRelease(s.aoDenUav);
        SafeRelease(s.aoDenSrv);
        SafeRelease(s.aoRawUav);
        SafeRelease(s.aoRawSrv);
        for (uint32_t m = 0; m < kDepthPyramidMips; ++m) {
            SafeRelease(s.depthPyrUav[m]);
        }
        SafeRelease(s.depthPyrSrv);
        SafeRelease(s.blackSrv);
        SafeRelease(s.bsFusedDualSrc);
        SafeRelease(s.bsOpaque);
        SafeRelease(s.bsMultiply);
        SafeRelease(s.ds);
        SafeRelease(s.rs);
        SafeRelease(s.pointClamp);
        SafeRelease(s.cbVbao);
        SafeRelease(s.cbPrefilter);
        for (uint32_t v = 0; v < kOutdoorVariantCount; ++v) {
            SafeRelease(s.psOutdoorFused[v]);
        }
        SafeRelease(s.psUpsample);
        SafeRelease(s.csDenoise);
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
    const float viewMat[16],
    float rawFovY,
    float rawRadiusIn,
    float rawContrastIn,
    float rawPowerIn,
    bool hasGb1,
    const float depthLinParams[2],
    uint32_t flags,
    PrefilterCB& prefCb,
    VbaoCB& vbaoCb) noexcept {
    const float fovY = std::clamp(SanitizeFinite(rawFovY, 1.0f), 0.05f, 3.0f);
    const float focalLenY = 1.0f / std::tan(fovY * 0.5f);
    const float focalLenX = focalLenY * (static_cast<float>(h) / static_cast<float>(w));
    if (!std::isfinite(focalLenX) || !std::isfinite(focalLenY) || focalLenX <= 1e-4f || focalLenY <= 1e-4f) {
        return false;
    }

    const float rawRadius   = SanitizeFinite(rawRadiusIn, 1.0f);
    const float rawContrast = SanitizeFinite(rawContrastIn, 1.4f);
    const float rawPower    = SanitizeFinite(rawPowerIn, 1.0f);

    prefCb = {};
    prefCb.fullRes[0]        = w;
    prefCb.fullRes[1]        = h;
    prefCb.depthLinParams[0] = depthLinParams[0];
    prefCb.depthLinParams[1] = depthLinParams[1];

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

    // Frostbite's RenderView::viewMatrix / HbaoDrawParams::viewMatrix transforms world vectors via col-dot (row-vector mul(N, M)).
    vbaoCb.viewAxisX[0] = viewMat[0]; vbaoCb.viewAxisX[1] = viewMat[4]; vbaoCb.viewAxisX[2] = viewMat[8];  vbaoCb.viewAxisX[3] = 0.0f;
    vbaoCb.viewAxisY[0] = viewMat[1]; vbaoCb.viewAxisY[1] = viewMat[5]; vbaoCb.viewAxisY[2] = viewMat[9];  vbaoCb.viewAxisY[3] = 0.0f;
    vbaoCb.viewAxisZ[0] = viewMat[2]; vbaoCb.viewAxisZ[1] = viewMat[6]; vbaoCb.viewAxisZ[2] = viewMat[10]; vbaoCb.viewAxisZ[3] = 0.0f;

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
    vbaoCb.multiBounceStrength = hasGb1 ? 0.85f : 0.0f;
    vbaoCb.mipBias             = 0.5f;
    vbaoCb.depthSharpness      = 12.0f;
    vbaoCb.fullResInt[0]       = w;
    vbaoCb.fullResInt[1]       = h;
    vbaoCb.aoResInt[0]         = aoW;
    vbaoCb.aoResInt[1]         = aoH;
    vbaoCb.flags               = flags;
    vbaoCb.depthLinParams[0]   = depthLinParams[0];
    vbaoCb.depthLinParams[1]   = depthLinParams[1];
    return true;
}

void DispatchVbaoComputePasses(
    ID3D11DeviceContext* d3dCtx,
    const VbaoD3DResources& snap,
    uint32_t w,
    uint32_t h,
    ID3D11ShaderResourceView* depthSrv,
    ID3D11ShaderResourceView* gb0Srv,
    ID3D11ShaderResourceView* gb2Srv) noexcept {
    ID3D11ShaderResourceView*  const nullSrvs[4]{};
    ID3D11UnorderedAccessView* const nullUavs[kDepthPyramidMips]{};
    ID3D11Buffer*              const nullCb[1]   = {nullptr};
    ID3D11SamplerState*        const nullSamp[1] = {nullptr};

    // Pass 1 (CS): 1-Dispatch 5-Mip Depth Pyramid Prefilter
    d3dCtx->CSSetShader(snap.csPrefilter, nullptr, 0);
    d3dCtx->CSSetConstantBuffers(0, 1, &snap.cbPrefilter);
    d3dCtx->CSSetShaderResources(0, 1, &depthSrv);
    d3dCtx->CSSetUnorderedAccessViews(0, kDepthPyramidMips, snap.depthPyrUav, nullptr);
    d3dCtx->Dispatch((w + 15U) / 16U, (h + 15U) / 16U, 1U);

    // Pass 2 (CS): Pixel-Aligned Half-Res 4x6 Cosine-Weighted VBAO
    d3dCtx->CSSetUnorderedAccessViews(0, kDepthPyramidMips, nullUavs, nullptr);
    d3dCtx->CSSetShader(snap.csMain, nullptr, 0);
    d3dCtx->CSSetConstantBuffers(0, 1, &snap.cbVbao);
    d3dCtx->CSSetSamplers(0, 1, &snap.pointClamp);
    ID3D11ShaderResourceView* mainSrvs[4] = {
        depthSrv,
        snap.depthPyrSrv,
        gb0Srv,
        gb2Srv ? gb2Srv : snap.blackSrv,
    };
    d3dCtx->CSSetShaderResources(0, 4, mainSrvs);
    d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap.aoRawUav, nullptr);
    d3dCtx->Dispatch((snap.aoWidth + 7U) / 8U, (snap.aoHeight + 7U) / 8U, 1U);

    // Pass 3 (CS): Single-Dispatch LDS 5x5 Chained Depth+Normal Bilateral Denoise
    d3dCtx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
    d3dCtx->CSSetShader(snap.csDenoise, nullptr, 0);
    ID3D11ShaderResourceView* denSrvs[4] = {
        snap.aoRawSrv,
        depthSrv,
        gb0Srv,
        nullptr,
    };
    d3dCtx->CSSetShaderResources(0, 4, denSrvs);
    d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap.aoDenUav, nullptr);
    d3dCtx->Dispatch((snap.aoWidth + 15U) / 16U, (snap.aoHeight + 15U) / 16U, 1U);

    // Cleanly unbind all CS state before single CS -> PS transition
    d3dCtx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
    d3dCtx->CSSetShaderResources(0, 4, nullSrvs);
    d3dCtx->CSSetConstantBuffers(0, 1, nullCb);
    d3dCtx->CSSetSamplers(0, 1, nullSamp);
    d3dCtx->CSSetShader(nullptr, nullptr, 0);
}

struct FusedRejectInfo {
    const char* stage       = nullptr;
    uint32_t    cb0First    = 0U;
    uint32_t    cb0Num      = 0U;
    uint32_t    slotMask    = 0U;
    bool        hasCb0      = false;
};

bool ExecuteFusedOutdoorDrawSeh(
    const OutdoorDrawContext& oc,
    const CapturedDeferredView& captured,
    const VbaoD3DResources& snap,
    uint32_t w,
    uint32_t h,
    uint32_t variant,
    uint32_t depthSlot,
    uint32_t minCb0Consts,
    const PrefilterCB& prefCb,
    const VbaoCB& vbaoCb,
    bool& outDrawSubmitted,
    FusedRejectInfo& outReject) noexcept {
    outDrawSubmitted = false;
    outReject = {};

    ID3D11DeviceContext1*      d3dCtx1     = nullptr;
    ID3D11Buffer*              psCb0       = nullptr;
    ID3D11ShaderResourceView*  psSrvs[10]{};
    ID3D11ShaderResourceView*  prevPsSrv10 = nullptr;
    SavedConstantBuffers<1>    prevPsCb4{};
    ID3D11ComputeShader*       prevCs      = nullptr;
    SavedConstantBuffers<1>    prevCsCb0{};
    ID3D11SamplerState*        prevCsSamp0 = nullptr;
    ID3D11ShaderResourceView*  prevCsSrvs[4]{};
    ID3D11UnorderedAccessView* prevCsUavs[kDepthPyramidMips]{};
    ID3D11RenderTargetView*    omCheckRtvs[2]{};
    ID3D11BlendState*          prevBlend      = nullptr;
    float                      prevBlendFactor[4]{1.0f, 1.0f, 1.0f, 1.0f};
    UINT                       prevSampleMask = 0xFFFFFFFFU;
    bool                       swappedCs      = false;
    bool                       swappedSrv10   = false;
    bool                       swappedCb4     = false;
    bool                       swappedBlend   = false;
    bool                       swappedPs      = false;
    bool                       ok             = false;

    const auto renderCtxAddr  = reinterpret_cast<uintptr_t>(oc.renderCtx);
    const auto drawParamsAddr = reinterpret_cast<uintptr_t>(oc.drawParams);

    __try {
        if (SUCCEEDED(oc.d3dCtx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                                reinterpret_cast<void**>(&d3dCtx1))) &&
            d3dCtx1 != nullptr) {
            // Flush Frostbite's pending DeferredOutdoorLightTile CB0/SRVs/samplers/VS/OM/RS/DS/BS now.
            // flushState clears dirty bits so drawImmediate below preserves our swapped PS + t10 + b4.
            auto fnFlush = reinterpret_cast<FnFlushState>(kAddrFlushState);
            fnFlush(oc.renderCtx);

            UINT cb0FirstConst = 0U;
            UINT cb0NumConsts  = 0U;
            d3dCtx1->PSGetConstantBuffers1(0U, 1U, &psCb0, &cb0FirstConst, &cb0NumConsts);
            oc.d3dCtx->PSGetShaderResources(0U, 10U, psSrvs);

            // Self-verify cb0 range and exact depth+GBuffer SRV slots. Note: when flushState
            // (0x1405EE0D0) binds CB0 via PSSetConstantBuffers (*puVar3 == 0), D3D11.1 returns
            // cb0NumConsts == 4096; ring-buffer slices bound via PSSetConstantBuffers1 return >= 16.
            const bool cb0Ok = (psCb0 != nullptr) &&
                               (cb0NumConsts == 0U || cb0NumConsts >= minCb0Consts);
            uint32_t slotMask = 0U;
            if (depthSlot + 3U < 10U) {
                if (MatchesDx11TextureSrvSeh(psSrvs[depthSlot],      captured.hwDepthTex)) slotMask |= 1U;
                if (MatchesDx11TextureSrvSeh(psSrvs[depthSlot + 1U], captured.gb0Tex))     slotMask |= 2U;
                if (MatchesDx11TextureSrvSeh(psSrvs[depthSlot + 2U], captured.gb1Tex))     slotMask |= 4U;
                if (MatchesDx11TextureSrvSeh(psSrvs[depthSlot + 3U], captured.gb2Tex))     slotMask |= 8U;
            }
            const bool slotsOk = (slotMask == 0xFU);

            if (!cb0Ok || !slotsOk) {
                outReject.stage    = !cb0Ok ? "cb0Range" : "srvSlots";
                outReject.cb0First = cb0FirstConst;
                outReject.cb0Num   = cb0NumConsts;
                outReject.slotMask = slotMask;
                outReject.hasCb0   = (psCb0 != nullptr);
            } else {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(oc.d3dCtx->Map(snap.cbPrefilter, 0U, D3D11_MAP_WRITE_DISCARD, 0U, &mapped)) &&
                    mapped.pData != nullptr) {
                    std::memcpy(mapped.pData, &prefCb, sizeof(prefCb));
                    oc.d3dCtx->Unmap(snap.cbPrefilter, 0U);

                    if (SUCCEEDED(oc.d3dCtx->Map(snap.cbVbao, 0U, D3D11_MAP_WRITE_DISCARD, 0U, &mapped)) &&
                        mapped.pData != nullptr) {
                        std::memcpy(mapped.pData, &vbaoCb, sizeof(vbaoCb));
                        oc.d3dCtx->Unmap(snap.cbVbao, 0U);

                        // Save & restore raw D3D11 CS stage bindings around DispatchVbaoComputePasses
                        // so Dx11RenderContext's CS shadow caches (SRVs/samplers/CB0/UAVs) never drift.
                        oc.d3dCtx->CSGetShader(&prevCs, nullptr, nullptr);
                        prevCsCb0.SaveCS(oc.d3dCtx, 0U, d3dCtx1);
                        oc.d3dCtx->CSGetSamplers(0U, 1U, &prevCsSamp0);
                        oc.d3dCtx->CSGetShaderResources(0U, 4U, prevCsSrvs);
                        oc.d3dCtx->CSGetUnorderedAccessViews(0U, kDepthPyramidMips, prevCsUavs);
                        swappedCs = true;
                        DispatchVbaoComputePasses(
                            oc.d3dCtx,
                            snap,
                            w,
                            h,
                            psSrvs[depthSlot],
                            psSrvs[depthSlot + 1U],
                            psSrvs[depthSlot + 3U]);
                        const UINT kKeepUavCount[kDepthPyramidMips] = {
                            ~0U, ~0U, ~0U, ~0U, ~0U,
                        };
                        oc.d3dCtx->CSSetShaderResources(0U, 4U, prevCsSrvs);
                        oc.d3dCtx->CSSetUnorderedAccessViews(0U, kDepthPyramidMips, prevCsUavs, kKeepUavCount);
                        prevCsCb0.RestoreCS(oc.d3dCtx, 0U, d3dCtx1);
                        oc.d3dCtx->CSSetSamplers(0U, 1U, &prevCsSamp0);
                        oc.d3dCtx->CSSetShader(prevCs, nullptr, 0U);
                        *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedCS) = nullptr;
                        swappedCs = false;

                        oc.d3dCtx->PSGetShaderResources(10U, 1U, &prevPsSrv10);
                        oc.d3dCtx->PSSetShaderResources(10U, 1U, &snap.aoDenSrv);
                        swappedSrv10 = true;

                        prevPsCb4.SavePS(oc.d3dCtx, 4U, d3dCtx1);
                        oc.d3dCtx->PSSetConstantBuffers(4U, 1U, &snap.cbVbao);
                        swappedCb4 = true;

                        // Upgrade Frostbite's additive (ONE, ONE) blend to dual-source (ONE, SRC1_COLOR)
                        // when single-MRT so pre-drawn deferred local lights (garage spotlights, street
                        // lights, headlights, tunnel lights) receive giAo in the same single draw call.
                        oc.d3dCtx->OMGetRenderTargets(2U, omCheckRtvs, nullptr);
                        const bool singleRtv = (omCheckRtvs[0] != nullptr && omCheckRtvs[1] == nullptr);
                        if (singleRtv && snap.bsFusedDualSrc != nullptr) {
                            oc.d3dCtx->OMGetBlendState(&prevBlend, prevBlendFactor, &prevSampleMask);
                            if (prevBlend != nullptr) {
                                D3D11_BLEND_DESC prevBd{};
                                prevBlend->GetDesc(&prevBd);
                                const auto& rt0 = prevBd.RenderTarget[0];
                                if (rt0.BlendEnable &&
                                    rt0.SrcBlend == D3D11_BLEND_ONE &&
                                    rt0.DestBlend == D3D11_BLEND_ONE &&
                                    rt0.BlendOp == D3D11_BLEND_OP_ADD) {
                                    oc.d3dCtx->OMSetBlendState(snap.bsFusedDualSrc, prevBlendFactor, prevSampleMask);
                                    swappedBlend = true;
                                }
                            }
                        }

                        oc.d3dCtx->PSSetShader(snap.psOutdoorFused[variant], nullptr, 0U);
                        swappedPs = true;

                        // Execute the replaced mov dword ptr [rbp + 0x18], 6 + call drawImmediate(rsi, rbp)
                        *reinterpret_cast<uint32_t*>(drawParamsAddr + 0x18ULL) = 6U;
                        outDrawSubmitted = true;
                        oc.fnDrawImmediate(oc.renderCtx, oc.drawParams);

                        if (swappedBlend) {
                            oc.d3dCtx->OMSetBlendState(prevBlend, prevBlendFactor, prevSampleMask);
                            swappedBlend = false;
                        }
                        oc.d3dCtx->PSSetShaderResources(10U, 1U, &prevPsSrv10);
                        swappedSrv10 = false;
                        prevPsCb4.RestorePS(oc.d3dCtx, 4U, d3dCtx1);
                        swappedCb4 = false;
                        oc.d3dCtx->PSSetShader(nullptr, nullptr, 0U);
                        *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
                        swappedPs = false;

                        ok = true;
                    } else {
                        outReject.stage = "mapCbVbao";
                    }
                } else {
                    outReject.stage = "mapCbPrefilter";
                }
            }
        } else {
            outReject.stage = "qiCtx1";
        }
    } __except (ru::seh::RecordFaultFilter(g_vbaoSehFault, GetExceptionCode())) {
        outReject.stage = "sehException";
        ok = false;
    }

    if (swappedCs) {
        __try {
            ID3D11UnorderedAccessView* const nullUavs[kDepthPyramidMips]{};
            const UINT kKeepUavCount[kDepthPyramidMips] = {~0U, ~0U, ~0U, ~0U, ~0U};
            oc.d3dCtx->CSSetUnorderedAccessViews(0U, kDepthPyramidMips, nullUavs, nullptr);
            oc.d3dCtx->CSSetShaderResources(0U, 4U, prevCsSrvs);
            oc.d3dCtx->CSSetUnorderedAccessViews(0U, kDepthPyramidMips, prevCsUavs, kKeepUavCount);
            prevCsCb0.RestoreCS(oc.d3dCtx, 0U, d3dCtx1);
            oc.d3dCtx->CSSetSamplers(0U, 1U, &prevCsSamp0);
            oc.d3dCtx->CSSetShader(prevCs, nullptr, 0U);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedCS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedSrv10) {
        __try {
            oc.d3dCtx->PSSetShaderResources(10U, 1U, &prevPsSrv10);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedCb4) {
        __try {
            prevPsCb4.RestorePS(oc.d3dCtx, 4U, d3dCtx1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedBlend) {
        __try {
            oc.d3dCtx->OMSetBlendState(prevBlend, prevBlendFactor, prevSampleMask);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPs) {
        __try {
            oc.d3dCtx->PSSetShader(nullptr, nullptr, 0U);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    SafeRelease(prevBlend);
    for (auto*& rtv : omCheckRtvs) {
        SafeRelease(rtv);
    }
    for (auto*& uav : prevCsUavs) {
        SafeRelease(uav);
    }
    for (auto*& srv : prevCsSrvs) {
        SafeRelease(srv);
    }
    SafeRelease(prevCsSamp0);
    prevCsCb0.Release();
    SafeRelease(prevCs);
    prevPsCb4.Release();
    SafeRelease(prevPsSrv10);
    for (auto*& srv : psSrvs) {
        SafeRelease(srv);
    }
    SafeRelease(psCb0);
    SafeRelease(d3dCtx1);
    return ok;
}

bool RenderFusedOutdoorVbao(
    const OutdoorDrawContext& oc,
    const CapturedDeferredView& captured,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;

    // Decode verified DeferredOutdoorLightTile (ShaderProgram 0x92) perm bitmask from [rbp - 0x80]:
    //   bit 0:      hasKeyLight
    //   bit 1:      hasTranslucency (g_keyTranslucencyParams valid)
    //   bit 9:      splitLightRt (view + 0x327AA -> 2-MRT o0+o1; must be 0)
    //   bit 11:     skyVisScale (WorldRenderSettings + 0x2AB -> CB0[15]/CB0[13]; must be 1)
    //   bit 12:     hasDynEnv (DynamicEnvmapLightingEnable && DynamicEnvmapEnable)
    //   bits 13-16: msaaCount (WorldRenderSettings + 0xA0; must be 1)
    //   bits 17-18: gbufferLayout (WorldRenderSettings + 0x188; must be != 2)
    const bool     hasKey          = (oc.perm & 1U) != 0U;
    const bool     hasTranslucency = ((oc.perm >> 1U) & 1U) != 0U;
    const bool     splitLightRt    = ((oc.perm >> 9U) & 1U) != 0U;
    const bool     skyVisScale     = ((oc.perm >> 11U) & 1U) != 0U;
    const bool     hasDynEnv       = ((oc.perm >> 12U) & 1U) != 0U;
    const uint32_t msaaCount       = (oc.perm >> 13U) & 0xFU;
    const uint32_t gbufLayout      = (oc.perm >> 17U) & 0x3U;

    if (splitLightRt || !skyVisScale || msaaCount != 1U || gbufLayout == 2U) {
        // skyVisScale == 0 occurs normally during FrontEnd/boot before EnlightenDatabase loads
        // (LightRenderer::drawOutdoorLight gates bit 11 on sub_14068FA20); log at Debug and keep
        // g_loggedFuseReject armed for genuine unsupported permutations.
        if (!skyVisScale && !splitLightRt && msaaCount == 1U && gbufLayout != 2U) {
            if (!g_loggedSkyVisSkip.exchange(true, std::memory_order_acq_rel)) {
                log::Debug("Vbao: Pass 13 fusion deferred to Pass 16 while skyVis=0 (pre-Enlighten/FrontEnd, perm=0x%08X).",
                           oc.perm);
            }
        } else if (!g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("Vbao: Pass 13 fusion skipped (unsupported perm=0x%08X: split=%d skyVis=%d msaa=%u gbuf=%u).",
                      oc.perm, splitLightRt ? 1 : 0, skyVisScale ? 1 : 0, msaaCount, gbufLayout);
        }
        return false;
    }

    // Query full-res view dimensions from GB0 (always a standard Dx11Texture with primary SRV at +0xB0),
    // falling back to hwDepthTex if needed.
    auto* dimSrv = ReadTextureSrvSeh(captured.gb0Tex);
    if (!dimSrv) {
        dimSrv = ReadTextureSrvSeh(captured.hwDepthTex);
    }
    if (!dimSrv) {
        if (!g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("Vbao: Pass 13 fusion skipped (null GB0/hwDepth primary SRV, perm=0x%08X).", oc.perm);
        }
        return false;
    }

    uint32_t w = 0U;
    uint32_t h = 0U;
    if (!QuerySrvDimensions(dimSrv, w, h)) {
        if (!g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("Vbao: Pass 13 fusion skipped (QuerySrvDimensions failed, perm=0x%08X).", oc.perm);
        }
        return false;
    }

    ID3D11Device* dev = nullptr;
    oc.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return false;
    }

    VbaoD3DResources snap{};
    const bool ready = AcquireVbaoSnapshot(dev, w, h, snap);
    dev->Release();
    if (!ready) {
        if (!g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("Vbao: Pass 13 fusion skipped (AcquireVbaoSnapshot failed for %ux%u).", w, h);
        }
        return false;
    }
    VbaoSnapshotGuard snapGuard{snap};

    PrefilterCB prefCb{};
    VbaoCB      vbaoCb{};
    if (!BuildVbaoConstantBuffers(
            w,
            h,
            snap.aoWidth,
            snap.aoHeight,
            captured.viewMat,
            captured.fovY,
            captured.hbaoRadius,
            captured.hbaoContrast,
            captured.hbaoPowerExp,
            captured.gb1Tex != nullptr,
            captured.depthLinParams,
            hasTranslucency ? 1U : 0U,
            prefCb,
            vbaoCb)) {
        if (!g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("Vbao: Pass 13 fusion skipped (BuildVbaoConstantBuffers failed, fovY=%.3f).", captured.fovY);
        }
        return false;
    }

    const uint32_t variant      = (hasKey ? 1U : 0U) | (hasDynEnv ? 2U : 0U);
    const uint32_t depthSlot    = 2U + (hasKey ? 1U : 0U) + (hasDynEnv ? 1U : 0U);
    const uint32_t minCb0Consts = hasKey ? 15U : 13U;

    FusedRejectInfo reject{};
    if (!ExecuteFusedOutdoorDrawSeh(
            oc, captured, snap, w, h, variant, depthSlot, minCb0Consts, prefCb, vbaoCb, outDrawSubmitted, reject)) {
        if (!g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("Vbao: Pass 13 fusion rejected at stage=%s (perm=0x%08X var=%u depthSlot=%u dirty=0x%X "
                      "hasCb0=%d cb0First=%u cb0Num=%u slotMask=0x%X).",
                      reject.stage ? reject.stage : "unknown",
                      oc.perm, variant, depthSlot, captured.dirtyFlags,
                      reject.hasCb0 ? 1 : 0, reject.cb0First, reject.cb0Num, reject.slotMask);
        }
        return false;
    }

    const int prevLogged = g_lastLoggedState.exchange(2, std::memory_order_acq_rel);
    if (prevLogged != 2) {
        log::Info("Vbao: fused into DeferredOutdoorLightTile (%ux%u, half %ux%u, var=%u [key=%d dyn=%d trans=%d], "
                  "dual-src local-light + GI + Chan micro-shadow + Lagarde specAO, Pass 16 eliminated, R=%.2f, pow=%.2f).",
                  w, h, snap.aoWidth, snap.aoHeight, variant,
                  hasKey ? 1 : 0, hasDynEnv ? 1 : 0, hasTranslucency ? 1 : 0,
                  vbaoCb.effectRadius, vbaoCb.powerExponent);
    }
    return true;
}

bool RenderVbao(const VbaoDrawInputs& in) noexcept {
    // Query exact view dimensions from Frostbite's full-res linear depth texture.
    uint32_t w = 0U;
    uint32_t h = 0U;
    if (!QuerySrvDimensions(in.depthSrv, w, h)) {
        return false;
    }

    ID3D11Device* dev = nullptr;
    in.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return false;
    }

    VbaoD3DResources snap{};
    const bool ready = AcquireVbaoSnapshot(dev, w, h, snap);
    dev->Release();
    if (!ready) {
        return false;
    }
    VbaoSnapshotGuard snapGuard{snap};

    constexpr float kLinearDepthParams[2] = {0.0f, 0.0f};
    PrefilterCB prefCb{};
    VbaoCB      vbaoCb{};
    if (!BuildVbaoConstantBuffers(
            w,
            h,
            snap.aoWidth,
            snap.aoHeight,
            in.viewMat,
            in.fovY,
            in.hbaoRadius,
            in.hbaoContrast,
            in.hbaoPowerExp,
            in.gb1Srv != nullptr,
            kLinearDepthParams,
            0U,
            prefCb,
            vbaoCb)) {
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
    ID3D11ShaderResourceView* nullSrvs[4]{};
    in.d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);
    in.d3dCtx->PSSetShaderResources(0, 4, nullSrvs);

    DispatchVbaoComputePasses(in.d3dCtx, snap, w, h, in.depthSrv, in.gb0Srv, in.gb2Srv);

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
    ID3D11ShaderResourceView* upsSrvs[4] = {
        snap.aoDenSrv,
        in.depthSrv,
        in.gb0Srv,
        in.gb1Srv ? in.gb1Srv : snap.blackSrv,
    };
    in.d3dCtx->PSSetShaderResources(0, 4, upsSrvs);
    in.d3dCtx->Draw(3, 0);

    const int prevLogged = g_lastLoggedState.exchange(1, std::memory_order_acq_rel);
    if (prevLogged != 1) {
        log::Info("Vbao: active via Pass 16 fallback (%ux%u, half %ux%u 4x6 + LDS5x5 + 4K upsample, multiBounce=%d, R=%.2f, pow=%.2f).",
                  w, h, snap.aoWidth, snap.aoHeight, (in.gb1Srv != nullptr) ? 1 : 0,
                  vbaoCb.effectRadius, vbaoCb.powerExponent);
    }
    return true;
}

// ============================================================================
// Hooks
// ============================================================================

void OnDrawViewBeforeDeferredLighting(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    if (!g_vbaoEnabled.load(std::memory_order_acquire)) {
        AcquireSRWLockExclusive(&g_captureLock);
        g_capturedDeferred = {};
        g_fusedView        = {};
        ReleaseSRWLockExclusive(&g_captureLock);
        return;
    }

    CapturedDeferredView cap{};
    const char* failStage = nullptr;
    const auto viewAddr = static_cast<uintptr_t>(ctx.rsi);
    const auto defParamsAddr = static_cast<uintptr_t>(ctx.rbp) + kOffDefParamsFrameOfs;
    const bool ok = CaptureDeferredViewSeh(viewAddr, defParamsAddr, cap, failStage);
    if (!ok && failStage != nullptr && !g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
        log::Warn("Vbao: Pass 13 pre-deferred capture failed at stage=%s.", failStage);
    }

    AcquireSRWLockExclusive(&g_captureLock);
    g_capturedDeferred = ok ? cap : CapturedDeferredView{};
    g_fusedView        = {};
    ReleaseSRWLockExclusive(&g_captureLock);
}

void OnDrawOutdoorLightTailMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        !g_vbaoEnabled.load(std::memory_order_acquire) ||
        !g_flushStateVerified.load(std::memory_order_acquire)) {
        return;
    }

    CapturedDeferredView captured{};
    AcquireSRWLockExclusive(&g_captureLock);
    captured = g_capturedDeferred;
    g_capturedDeferred = {};
    ReleaseSRWLockExclusive(&g_captureLock);

    if (!captured.valid ||
        !captured.dynamicAOEnable ||
        captured.dynamicAOMethod != 1 ||
        captured.viewMode == kWorldViewModeDynamicAO) {
        return;
    }

    OutdoorDrawContext oc{};
    if (!ReadOutdoorDrawContextSeh(static_cast<uintptr_t>(ctx.rsi), static_cast<uintptr_t>(ctx.rbp), oc)) {
        if (!g_loggedFuseReject.exchange(true, std::memory_order_acq_rel)) {
            log::Warn("Vbao: Pass 13 fusion skipped (ReadOutdoorDrawContextSeh failed).");
        }
        return;
    }

    bool drawSubmitted = false;
    const bool fusedOk = RenderFusedOutdoorVbao(oc, captured, drawSubmitted);
    if (drawSubmitted) {
        if (fusedOk) {
            AcquireSRWLockExclusive(&g_captureLock);
            g_fusedView.valid     = true;
            g_fusedView.viewIndex = captured.viewIndex;
            ReleaseSRWLockExclusive(&g_captureLock);
        }
        // Skip stock mov dword ptr [rbp+0x18], 6 + call drawImmediate (already submitted above).
        ctx.rip = kAddrDrawOutdoorLightResume;
    }
}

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

void __fastcall Hooked_DrawHbao(void* hbaoSystem, void* dx11RenderCtx, uint32_t viewIndex, const void* hbaoDrawParams) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        if (g_vbaoEnabled.load(std::memory_order_acquire)) {
            CapturedViewGBuffer captured{};
            bool fusedHandled = false;
            AcquireSRWLockExclusive(&g_captureLock);
            if (g_fusedView.valid && g_fusedView.viewIndex == viewIndex) {
                fusedHandled = true;
            }
            g_fusedView = {};
            if (g_capturedView.valid && g_capturedView.viewIndex == viewIndex) {
                captured = g_capturedView;
            }
            g_capturedView = {};
            ReleaseSRWLockExclusive(&g_captureLock);

            if (fusedHandled) {
                bool multiplyBlend = true;
                if (ReadHbaoMultiplyBlendSeh(hbaoDrawParams, multiplyBlend) && multiplyBlend) {
                    // VBAO was already fused into DeferredOutdoorLightTile (Pass 13): skip Pass 16 completely.
                    return;
                }
            }

            VbaoDrawInputs inputs{};
            if (ExtractVbaoInputsSeh(dx11RenderCtx, hbaoDrawParams, captured, inputs) && RenderVbao(inputs)) {
                return;
            }
        } else {
            const int prevLogged = g_lastLoggedState.exchange(0, std::memory_order_acq_rel);
            if (prevLogged == 1 || prevLogged == 2) {
                log::Info("Vbao: switched back to Frostbite HBAO; releasing VBAO scratch targets.");
                AcquireSRWLockExclusive(&g_captureLock);
                g_capturedView     = {};
                g_capturedDeferred = {};
                g_fusedView        = {};
                ReleaseSRWLockExclusive(&g_captureLock);
                AcquireSRWLockExclusive(&g_d3dLock);
                ReleaseResolutionTargetsLocked();
                ReleaseSRWLockExclusive(&g_d3dLock);
            }
        }
    }

    if (*g_drawHbaoHook) {
        g_drawHbaoHook->call<void>(hbaoSystem, dx11RenderCtx, viewIndex, hbaoDrawParams);
    }
}

} // namespace

void SetVbaoEnabled(bool enabled) noexcept {
    g_vbaoEnabled.store(enabled, std::memory_order_release);
}

void InstallVbao() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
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

    const bool flushOk = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrFlushState,
        kAddrFlushStateEnd,
        kSigFlushState,
        sizeof(kSigFlushState),
        "Dx11RenderContext::flushState",
        true);
    g_flushStateVerified.store(flushOk, std::memory_order_release);

    const bool deferredMidOk = flushOk &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrDrawViewDeferredMid, kAddrDrawViewRoot, kAddrDrawViewEnd, "WorldRenderer::drawView(Deferred)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrDrawViewDeferredMid, kSigDrawViewDeferredMid, sizeof(kSigDrawViewDeferredMid), "WorldRenderer::drawView(Deferred)") &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrDrawOutdoorLightMid, kAddrDrawOutdoorLightRoot, kAddrDrawOutdoorLightEnd, "LightRenderer::drawOutdoorLight(Tail)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrDrawOutdoorLightMid, kSigDrawOutdoorLightMid, sizeof(kSigDrawOutdoorLightMid), "LightRenderer::drawOutdoorLight(Tail)");

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    bool hooksOk =
        tx.AddMid(g_drawViewHbaoMidHook, kAddrDrawViewHbaoMid, &OnDrawViewBeforeHbao, "WorldRenderer::drawView(HBAO)") &&
        tx.AddInline(g_drawHbaoHook, kAddrDrawHbao, reinterpret_cast<void*>(&Hooked_DrawHbao), "HbaoSystem::drawHbao");

    if (hooksOk && deferredMidOk) {
        hooksOk =
            tx.AddMid(g_drawViewDeferredMidHook, kAddrDrawViewDeferredMid, &OnDrawViewBeforeDeferredLighting, "WorldRenderer::drawView(Deferred)") &&
            tx.AddMid(g_drawOutdoorLightMidHook, kAddrDrawOutdoorLightMid, &OnDrawOutdoorLightTailMid, "LightRenderer::drawOutdoorLight(Tail)");
    } else if (!deferredMidOk) {
        log::Warn("Vbao: DeferredOutdoorLightTile fusion sites failed verification; falling back to Pass 16 composite.");
    }

    if (!hooksOk) {
        log::Error("Vbao: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("Vbao: hooked drawView(HBAO) @ 0x%llX, drawHbao @ 0x%llX%s (enabled=%d).",
              static_cast<unsigned long long>(kAddrDrawViewHbaoMid),
              static_cast<unsigned long long>(kAddrDrawHbao),
              deferredMidOk ? ", drawView(Deferred) @ 0x1406E02DE, drawOutdoorLight @ 0x1406DC52C [fused]" : " [pass16-only]",
              enabled ? 1 : 0);
}

void ShutdownVbao() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);
    g_vbaoEnabled.store(false, std::memory_order_release);

    if (*g_drawViewDeferredMidHook) {
        (void)g_drawViewDeferredMidHook->disable();
    }
    if (*g_drawOutdoorLightMidHook) {
        (void)g_drawOutdoorLightMidHook->disable();
    }
    if (*g_drawViewHbaoMidHook) {
        (void)g_drawViewHbaoMidHook->disable();
    }
    if (*g_drawHbaoHook) {
        (void)g_drawHbaoHook->disable();
    }

    const bool drained = ru::hooks::DrainActiveCalls(g_activeHookCalls, 1000);
    if (drained) {
        if (*g_drawViewDeferredMidHook) {
            g_drawViewDeferredMidHook->reset();
        }
        if (*g_drawOutdoorLightMidHook) {
            g_drawOutdoorLightMidHook->reset();
        }
        if (*g_drawViewHbaoMidHook) {
            g_drawViewHbaoMidHook->reset();
        }
        if (*g_drawHbaoHook) {
            g_drawHbaoHook->reset();
        }
    } else {
        log::Warn("Vbao: shutdown drain timed out; retaining disabled trampolines.");
    }

    AcquireSRWLockExclusive(&g_captureLock);
    g_capturedView     = {};
    g_capturedDeferred = {};
    g_fusedView        = {};
    ReleaseSRWLockExclusive(&g_captureLock);

    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseAllD3DResourcesLocked();
    g_compileFailed = false;
    g_failedDevice  = nullptr;
    ReleaseSRWLockExclusive(&g_d3dLock);

    g_lastLoggedState.store(-1, std::memory_order_release);
    g_loggedFuseReject.store(false, std::memory_order_release);
    g_loggedSkyVisSkip.store(false, std::memory_order_release);
}

} // namespace ru::display
