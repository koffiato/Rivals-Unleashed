// SPDX-License-Identifier: MIT
#include "display/Upscaler.h"

#include "display/D3d11Helpers.h"
#include "display/FsrDx12Bridge.h"
#include "display/JitterController.h"
#include "display/MotionVectors.h"
#include "display/TemporalAa.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "frostbite/EngineSettings.h"

#include <d3d11_1.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ru::display {
namespace {

using ru::mem::SafeRelease;

constexpr uint32_t kMinInternalWidth  = 320u;
constexpr uint32_t kMinInternalHeight = 180u;
constexpr uint32_t kMaxUpscaleDim     = 16384u;

// ============================================================================
// Constant Buffers & Embedded HLSL Shader (FSR 1 EASU)
// ============================================================================

struct alignas(16) Fsr1EasuCB {
    float    con0[4]{};    // (srcW/dstW, srcH/dstH, 0.5*srcW/dstW - 0.5, 0.5*srcH/dstH - 0.5)
    float    con1[4]{};    // (1/srcW, 1/srcH, 1/srcW, -1/srcH)
    float    con2[4]{};    // (-1/srcW, 2/srcH, 1/srcW, 2/srcH)
    float    con3[4]{};    // (0, 4/srcH, 0, 0)
    uint32_t srcDims[2]{};
    uint32_t dstDims[2]{};
};
static_assert(sizeof(Fsr1EasuCB) == 80, "Fsr1EasuCB size mismatch");

constexpr char kHlslFsr1Easu[] = R"HLSL(
Texture2D<float4> g_srcTex : register(t0);
SamplerState g_linearClamp : register(s0);

cbuffer EasuParams : register(b0)
{
    float4 g_con0;
    float4 g_con1;
    float4 g_con2;
    float4 g_con3;
    uint2  g_srcDims;
    uint2  g_dstDims;
};

float EasuLuma(float3 rgb)
{
    return dot(rgb, float3(0.299f, 0.587f, 0.114f));
}

void EasuSet(
    inout float2 dir,
    inout float len,
    float2 pp,
    bool biS, bool biT, bool biU, bool biV,
    float lA, float lB, float lC, float lD, float lE)
{
    float w = 0.0f;
    if (biS) w = (1.0f - pp.x) * (1.0f - pp.y);
    if (biT) w = pp.x * (1.0f - pp.y);
    if (biU) w = (1.0f - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = (lenX > 1e-5f) ? rcp(lenX) : 0.0f;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = (lenY > 1e-5f) ? rcp(lenY) : 0.0f;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}

void EasuTap(
    inout float3 aC,
    inout float aW,
    float2 off,
    float2 dir,
    float2 len,
    float lob,
    float clp,
    float3 c)
{
    float2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * -dir.y) + (off.y * dir.x);
    v *= len;
    float d2 = min(dot(v, v), clp);
    float wB = (2.0f / 5.0f) * d2 - 1.0f;
    float wA = lob * d2 - 1.0f;
    wB *= wB;
    wA *= wA;
    wB = (25.0f / 16.0f) * wB - (25.0f / 16.0f - 1.0f);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

float4 EvalEasu(
    float2 pp,
    float3 bC, float3 cC, float3 eC, float3 fC,
    float3 gC, float3 hC, float3 iC, float3 jC,
    float3 kC, float3 lC, float3 nC, float3 oC,
    float bL, float cL, float eL, float fL,
    float gL, float hL, float iL, float jL,
    float kL, float lL, float nL, float oL)
{
    float2 dir = float2(0.0f, 0.0f);
    float len = 0.0f;
    EasuSet(dir, len, pp, true,  false, false, false, bL, eL, fL, gL, jL);
    EasuSet(dir, len, pp, false, true,  false, false, cL, fL, gL, hL, kL);
    EasuSet(dir, len, pp, false, false, true,  false, fL, iL, jL, kL, nL);
    EasuSet(dir, len, pp, false, false, false, true,  gL, jL, kL, lL, oL);

    float dirR = dot(dir, dir);
    bool zro = dirR < (1.0f / 32768.0f);
    dirR = zro ? 1.0f : rsqrt(dirR);
    dir = zro ? float2(1.0f, 0.0f) : (dir * dirR);

    len = len * 0.5f;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) * rcp(max(abs(dir.x), abs(dir.y)));
    float2 len2 = float2(1.0f + (stretch - 1.0f) * len, 1.0f - 0.5f * len);
    float lob = 0.5f + ((1.0f / 4.0f - 0.04f) - 0.5f) * len;
    float clp = rcp(lob);

    float3 min4 = min(min(fC, gC), min(jC, kC));
    float3 max4 = max(max(fC, gC), max(jC, kC));

    float3 aC = 0.0f;
    float aW = 0.0f;
    EasuTap(aC, aW, float2( 0.0f, -1.0f) - pp, dir, len2, lob, clp, bC);
    EasuTap(aC, aW, float2( 1.0f, -1.0f) - pp, dir, len2, lob, clp, cC);
    EasuTap(aC, aW, float2(-1.0f,  1.0f) - pp, dir, len2, lob, clp, iC);
    EasuTap(aC, aW, float2( 0.0f,  1.0f) - pp, dir, len2, lob, clp, jC);
    EasuTap(aC, aW, float2( 0.0f,  0.0f) - pp, dir, len2, lob, clp, fC);
    EasuTap(aC, aW, float2(-1.0f,  0.0f) - pp, dir, len2, lob, clp, eC);
    EasuTap(aC, aW, float2( 1.0f,  1.0f) - pp, dir, len2, lob, clp, kC);
    EasuTap(aC, aW, float2( 2.0f,  1.0f) - pp, dir, len2, lob, clp, lC);
    EasuTap(aC, aW, float2( 2.0f,  0.0f) - pp, dir, len2, lob, clp, hC);
    EasuTap(aC, aW, float2( 1.0f,  0.0f) - pp, dir, len2, lob, clp, gC);
    EasuTap(aC, aW, float2( 1.0f,  2.0f) - pp, dir, len2, lob, clp, oC);
    EasuTap(aC, aW, float2( 0.0f,  2.0f) - pp, dir, len2, lob, clp, nC);

    float3 outRgb = saturate(clamp(aC * rcp(max(aW, 1e-5f)), min4, max4));
    return float4(outRgb, EasuLuma(outRgb));
}

float4 PS_Fsr1Easu(float4 pos : SV_Position) : SV_Target0
{
    float2 pp = floor(pos.xy) * g_con0.xy + g_con0.zw;
    float2 fp = floor(pp);
    pp -= fp;

    float2 p0 = fp * g_con1.xy + g_con1.zw;
    float2 p1 = p0 + g_con2.xy;
    float2 p2 = p0 + g_con2.zw;

    // 12-tap neighborhood: 6 gathers (ijfe, klhg) + 4 direct Loads (b, c, n, o).
    float4 ijfeR = g_srcTex.GatherRed(g_linearClamp, p1);
    float4 ijfeG = g_srcTex.GatherGreen(g_linearClamp, p1);
    float4 ijfeB = g_srcTex.GatherBlue(g_linearClamp, p1);
    float4 klhgR = g_srcTex.GatherRed(g_linearClamp, p2);
    float4 klhgG = g_srcTex.GatherGreen(g_linearClamp, p2);
    float4 klhgB = g_srcTex.GatherBlue(g_linearClamp, p2);

    int2 srcMax = int2((int)g_srcDims.x - 1, (int)g_srcDims.y - 1);
    int2 fpi = int2(fp);
    int2 cB = clamp(fpi + int2(0, -1), int2(0, 0), srcMax);
    int2 cC = clamp(fpi + int2(1, -1), int2(0, 0), srcMax);
    int2 cN = clamp(fpi + int2(0,  2), int2(0, 0), srcMax);
    int2 cO = clamp(fpi + int2(1,  2), int2(0, 0), srcMax);

    float3 bC = g_srcTex.Load(int3(cB, 0)).rgb;
    float3 cC = g_srcTex.Load(int3(cC, 0)).rgb;
    float3 eC = float3(ijfeR.w, ijfeG.w, ijfeB.w);
    float3 fC = float3(ijfeR.z, ijfeG.z, ijfeB.z);
    float3 gC = float3(klhgR.w, klhgG.w, klhgB.w);
    float3 hC = float3(klhgR.z, klhgG.z, klhgB.z);
    float3 iC = float3(ijfeR.x, ijfeG.x, ijfeB.x);
    float3 jC = float3(ijfeR.y, ijfeG.y, ijfeB.y);
    float3 kC = float3(klhgR.x, klhgG.x, klhgB.x);
    float3 lC = float3(klhgR.y, klhgG.y, klhgB.y);
    float3 nC = g_srcTex.Load(int3(cN, 0)).rgb;
    float3 oC = g_srcTex.Load(int3(cO, 0)).rgb;

    return EvalEasu(
        pp,
        bC, cC, eC, fC, gC, hC, iC, jC, kC, lC, nC, oC,
        EasuLuma(bC), EasuLuma(cC), EasuLuma(eC), EasuLuma(fC),
        EasuLuma(gC), EasuLuma(hC), EasuLuma(iC), EasuLuma(jC),
        EasuLuma(kC), EasuLuma(lC), EasuLuma(nC), EasuLuma(oC));
}
)HLSL";

constexpr char kHlslFsr1EasuCs[] = R"HLSL(
RWTexture2D<unorm float4> g_easuOut : register(u0);

groupshared float3 gs_rgb[400];
groupshared float  gs_luma[400];

uint LdsIdx(int2 p, int2 origin, int stride)
{
    int2 rel = p - origin;
    return (uint)(rel.y * stride + rel.x);
}

[numthreads(16, 16, 1)]
void CS_Fsr1Easu(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID)
{
    int2 minFp     = int2(floor(float2(gid.xy * 16u) * g_con0.xy + g_con0.zw));
    int2 maxFp     = int2(floor(float2(gid.xy * 16u + 15u) * g_con0.xy + g_con0.zw));
    int2 srcOrigin = minFp - int2(1, 1);
    int2 srcSpan   = min((maxFp + int2(2, 2)) - srcOrigin + int2(1, 1), int2(20, 20));
    int2 srcMax    = int2((int)g_srcDims.x - 1, (int)g_srcDims.y - 1);

    uint tid      = gtid.y * 16u + gtid.x;
    uint totalSrc = (uint)(srcSpan.x * srcSpan.y);
    for (uint idx = tid; idx < totalSrc; idx += 256u)
    {
        int ly = (int)(idx / (uint)srcSpan.x);
        int lx = (int)(idx - (uint)(ly * srcSpan.x));
        int2 sc = clamp(srcOrigin + int2(lx, ly), int2(0, 0), srcMax);
        float3 c = g_srcTex.Load(int3(sc, 0)).rgb;
        gs_rgb[idx] = c;
        gs_luma[idx] = EasuLuma(c);
    }

    GroupMemoryBarrierWithGroupSync();

    if (dtid.x >= g_dstDims.x || dtid.y >= g_dstDims.y)
    {
        return;
    }

    float2 pp = float2(dtid.xy) * g_con0.xy + g_con0.zw;
    float2 fp = floor(pp);
    pp -= fp;
    int2 fpi = int2(fp);

    uint iB = LdsIdx(fpi + int2( 0, -1), srcOrigin, srcSpan.x);
    uint iC = LdsIdx(fpi + int2( 1, -1), srcOrigin, srcSpan.x);
    uint iE = LdsIdx(fpi + int2(-1,  0), srcOrigin, srcSpan.x);
    uint iF = LdsIdx(fpi + int2( 0,  0), srcOrigin, srcSpan.x);
    uint iG = LdsIdx(fpi + int2( 1,  0), srcOrigin, srcSpan.x);
    uint iH = LdsIdx(fpi + int2( 2,  0), srcOrigin, srcSpan.x);
    uint iI = LdsIdx(fpi + int2(-1,  1), srcOrigin, srcSpan.x);
    uint iJ = LdsIdx(fpi + int2( 0,  1), srcOrigin, srcSpan.x);
    uint iK = LdsIdx(fpi + int2( 1,  1), srcOrigin, srcSpan.x);
    uint iL = LdsIdx(fpi + int2( 2,  1), srcOrigin, srcSpan.x);
    uint iN = LdsIdx(fpi + int2( 0,  2), srcOrigin, srcSpan.x);
    uint iO = LdsIdx(fpi + int2( 1,  2), srcOrigin, srcSpan.x);

    g_easuOut[dtid.xy] = EvalEasu(
        pp,
        gs_rgb[iB], gs_rgb[iC], gs_rgb[iE], gs_rgb[iF],
        gs_rgb[iG], gs_rgb[iH], gs_rgb[iI], gs_rgb[iJ],
        gs_rgb[iK], gs_rgb[iL], gs_rgb[iN], gs_rgb[iO],
        gs_luma[iB], gs_luma[iC], gs_luma[iE], gs_luma[iF],
        gs_luma[iG], gs_luma[iH], gs_luma[iI], gs_luma[iJ],
        gs_luma[iK], gs_luma[iL], gs_luma[iN], gs_luma[iO]);
}
)HLSL";

constexpr char kHlslFsr1Rcas[] = R"HLSL(
Texture2D<float4> g_srcTex : register(t0);

cbuffer RcasParams : register(b0)
{
    float g_rcasConst;
    int2  g_maxCoord;
    float g_pad;
};

float RcasLuma(float3 rgb)
{
    return dot(rgb, float3(0.299f, 0.587f, 0.114f));
}

float4 PS_Fsr1Rcas(float4 pos : SV_Position) : SV_Target0
{
    int2 p = clamp(int2(pos.xy), int2(0, 0), g_maxCoord);

    float3 b    = g_srcTex.Load(int3(p.x, max(p.y - 1, 0), 0)).rgb;
    float3 d    = g_srcTex.Load(int3(max(p.x - 1, 0), p.y, 0)).rgb;
    float3 e    = g_srcTex.Load(int3(p.x, p.y, 0)).rgb;
    float3 f    = g_srcTex.Load(int3(min(p.x + 1, g_maxCoord.x), p.y, 0)).rgb;
    float3 hCol = g_srcTex.Load(int3(p.x, min(p.y + 1, g_maxCoord.y), 0)).rgb;

    float bL = b.b * 0.5f + (b.r * 0.5f + b.g);
    float dL = d.b * 0.5f + (d.r * 0.5f + d.g);
    float eL = e.b * 0.5f + (e.r * 0.5f + e.g);
    float fL = f.b * 0.5f + (f.r * 0.5f + f.g);
    float hL = hCol.b * 0.5f + (hCol.r * 0.5f + hCol.g);

    float nz = 0.25f * (bL + dL + fL + hL) - eL;
    float range = max(max(max(bL, dL), max(eL, max(fL, hL))) - min(min(bL, dL), min(eL, min(fL, hL))), 1e-5f);
    nz = saturate(abs(nz) * rcp(range));
    nz = -0.5f * nz + 1.0f;

    float3 mn4 = min(min(b, d), min(f, hCol));
    float3 mx4 = max(max(b, d), max(f, hCol));
    float3 hitMin = min(mn4, e) * rcp(max(4.0f * mx4, 1e-5f));
    float3 hitMax = (1.0f - max(mx4, e)) * rcp(min(4.0f * mn4 - 4.0f, -1e-5f));
    float3 lobeRGB = max(-hitMin, hitMax);

    const float kRcasLimit = 0.25f - (1.0f / 16.0f);
    float lobe = max(-kRcasLimit, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0f)) * g_rcasConst;
    lobe *= nz;

    float rcpL = rcp(max(4.0f * lobe + 1.0f, 1e-5f));
    float3 outRgb = saturate((lobe * (b + d + f + hCol) + e) * rcpL);
    return float4(outRgb, RcasLuma(outRgb));
}
)HLSL";

struct alignas(16) Fsr1RcasCB {
    float   rcasConst = 0.25f;
    int32_t maxCoord[2]{};
    float   pad = 0.0f;
};
static_assert(sizeof(Fsr1RcasCB) == 16, "Fsr1RcasCB size mismatch");

// ============================================================================
// Resource Containers
// ============================================================================

struct Fsr1Assets {
    ID3D11Device*              dev           = nullptr;
    ID3D11VertexShader*        vs            = nullptr;
    ID3D11PixelShader*         psEasu        = nullptr;
    ID3D11ComputeShader*       csEasu        = nullptr;
    ID3D11PixelShader*         psRcas        = nullptr;
    ID3D11Buffer*              cb            = nullptr;
    ID3D11Buffer*              cbRcas        = nullptr;
    ID3D11SamplerState*        sampLinear    = nullptr;
    ID3D11Texture2D*           easuTempTex   = nullptr;
    ID3D11UnorderedAccessView* easuTempUav   = nullptr;
    ID3D11ShaderResourceView*  easuTempSrv   = nullptr;
    uint32_t                   easuTempW     = 0u;
    uint32_t                   easuTempH     = 0u;
    FullscreenPassStates       passStates{};
    bool                       compileFailed = false;
};

struct UpscalerDebugCache {
    ID3D11ShaderResourceView* currHdrSrv    = nullptr;
    ID3D11ShaderResourceView* upscaledHdrSrv = nullptr;
    ID3D11Texture2D*          fsr1InDbgTex  = nullptr;
    ID3D11ShaderResourceView* fsr1InDbgSrv  = nullptr;
    uint32_t                  fsr1InW       = 0u;
    uint32_t                  fsr1InH       = 0u;
    DXGI_FORMAT               fsr1InFmt     = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D*          fsr1OutDbgTex = nullptr;
    ID3D11ShaderResourceView* fsr1OutDbgSrv = nullptr;
    uint32_t                  fsr1OutW      = 0u;
    uint32_t                  fsr1OutH      = 0u;
    DXGI_FORMAT               fsr1OutFmt    = DXGI_FORMAT_UNKNOWN;
    uint32_t                  renderWidth   = 0u;
    uint32_t                  renderHeight  = 0u;
};

struct UpscalerState {
    SRWLOCK                  lock{};
    Fsr1Assets               fsr1{};
    UpscalerDebugCache       dbg{};
    DisplayUpscalerTelemetry telemetry{};
    bool                     lastMvActive             = false;
    MipBiasMode              lastBiasMode             = MipBiasMode::NonTemporal;
    bool                     hasPushedBias            = false;
    float                    lastSetRatio             = 1.0f;
    AntiAliasingMode         lastJitterAa             = AntiAliasingMode::None;
    uint32_t                 lastJitterRenderW        = 0u;
    uint32_t                 lastJitterDisplayW       = 0u;
    uint64_t                 lastJitterVersionId      = 0ULL;
    bool                     lastJitterFromDriver     = false;
    uint32_t                 lastAppliedJitterPeriod  = 0u;
    bool                     loggedFirstFsr1          = false;
};

ru::NoDestruct<UpscalerState> g_upscaler{};
std::atomic<bool>             g_installed{ false };
std::atomic<bool>             g_shuttingDown{ false };

void ReleaseDebugTemporalSrvsLocked(UpscalerDebugCache& d) noexcept {
    SafeRelease(d.currHdrSrv);
    SafeRelease(d.upscaledHdrSrv);
}

void ReleaseDebugFsr1SrvsLocked(UpscalerDebugCache& d) noexcept {
    SafeRelease(d.fsr1InDbgSrv);
    SafeRelease(d.fsr1InDbgTex);
    d.fsr1InW   = 0u;
    d.fsr1InH   = 0u;
    d.fsr1InFmt = DXGI_FORMAT_UNKNOWN;
    SafeRelease(d.fsr1OutDbgSrv);
    SafeRelease(d.fsr1OutDbgTex);
    d.fsr1OutW   = 0u;
    d.fsr1OutH   = 0u;
    d.fsr1OutFmt = DXGI_FORMAT_UNKNOWN;
}

void ReleaseAllDebugCacheLocked(UpscalerDebugCache& d) noexcept {
    ReleaseDebugTemporalSrvsLocked(d);
    ReleaseDebugFsr1SrvsLocked(d);
    d.renderWidth  = 0u;
    d.renderHeight = 0u;
}

void ReleaseAllFsr1Locked(Fsr1Assets& f) noexcept {
    f.passStates.Release();
    SafeRelease(f.easuTempSrv);
    SafeRelease(f.easuTempUav);
    SafeRelease(f.easuTempTex);
    f.easuTempW = 0u;
    f.easuTempH = 0u;
    SafeRelease(f.sampLinear);
    SafeRelease(f.cbRcas);
    SafeRelease(f.cb);
    SafeRelease(f.psRcas);
    SafeRelease(f.csEasu);
    SafeRelease(f.psEasu);
    SafeRelease(f.vs);
    SafeRelease(f.dev);
    f.compileFailed = false;
}

bool EnsureFsr1ShadersLocked(ID3D11Device* dev, Fsr1Assets& f) noexcept {
    if (dev == nullptr) {
        return false;
    }
    if (f.dev != dev) {
        ReleaseAllFsr1Locked(f);
    } else if (f.compileFailed) {
        return false;
    }

    if (f.dev == dev && f.vs != nullptr && f.psEasu != nullptr && f.csEasu != nullptr &&
        f.psRcas != nullptr && f.cb != nullptr && f.cbRcas != nullptr && f.sampLinear != nullptr &&
        f.passStates.rs != nullptr && f.passStates.dss != nullptr && f.passStates.bs != nullptr) {
        return true;
    }

    dev->AddRef();
    f.dev = dev;

    if (!CompileAndCreateVertexShader(
            dev, "Upscaler", kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1u,
            "FullscreenTriangle.hlsl", "VS_FullscreenTriangle", f.vs) ||
        !CompileAndCreatePixelShader(
            dev, "Upscaler", kHlslFsr1Easu, sizeof(kHlslFsr1Easu) - 1u,
            "Fsr1Easu.hlsl", "PS_Fsr1Easu", f.psEasu) ||
        !CompileAndCreateComputeShaderWithPrefix(
            dev, "Upscaler", kHlslFsr1Easu, sizeof(kHlslFsr1Easu) - 1u,
            kHlslFsr1EasuCs, sizeof(kHlslFsr1EasuCs) - 1u,
            "Fsr1EasuCs.hlsl", "CS_Fsr1Easu", f.csEasu) ||
        !CompileAndCreatePixelShader(
            dev, "Upscaler", kHlslFsr1Rcas, sizeof(kHlslFsr1Rcas) - 1u,
            "Fsr1Rcas.hlsl", "PS_Fsr1Rcas", f.psRcas)) {
        ReleaseAllFsr1Locked(f);
        dev->AddRef();
        f.dev           = dev;
        f.compileFailed = true;
        return false;
    }

    if (!CreateDynamicConstantBuffer(dev, sizeof(Fsr1EasuCB), f.cb) ||
        !CreateDynamicConstantBuffer(dev, sizeof(Fsr1RcasCB), f.cbRcas) ||
        !CreateClampSampler(dev, true, f.sampLinear) ||
        !f.passStates.Create(dev, false)) {
        ReleaseAllFsr1Locked(f);
        return false;
    }

    return true;
}

bool EnsureFsr1TempTargetLocked(
    ID3D11Device* dev,
    Fsr1Assets& f,
    uint32_t w,
    uint32_t h) noexcept {
    if (f.easuTempTex != nullptr && f.easuTempUav != nullptr && f.easuTempSrv != nullptr &&
        f.easuTempW == w && f.easuTempH == h) {
        return true;
    }
    SafeRelease(f.easuTempSrv);
    SafeRelease(f.easuTempUav);
    SafeRelease(f.easuTempTex);
    f.easuTempW = 0u;
    f.easuTempH = 0u;

    if (!CreateTex2dUavSrv(dev, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, f.easuTempTex, f.easuTempUav, f.easuTempSrv)) {
        SafeRelease(f.easuTempSrv);
        SafeRelease(f.easuTempUav);
        SafeRelease(f.easuTempTex);
        return false;
    }
    f.easuTempW = w;
    f.easuTempH = h;
    return true;
}

DXGI_FORMAT NormalizeRenderTargetFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    default: return fmt;
    }
}

// ============================================================================
// UpscalerDelegate Callbacks & Telemetry Helpers
// ============================================================================

bool EnsureDebugCopyTexLocked(
    ID3D11Device* dev,
    ID3D11Texture2D*& tex,
    ID3D11ShaderResourceView*& srv,
    uint32_t& curW,
    uint32_t& curH,
    DXGI_FORMAT& curFmt,
    uint32_t w,
    uint32_t h,
    DXGI_FORMAT fmt) noexcept {
    if (tex != nullptr && srv != nullptr && curW == w && curH == h && curFmt == fmt) {
        return true;
    }
    SafeRelease(srv);
    SafeRelease(tex);
    curW   = 0u;
    curH   = 0u;
    curFmt = DXGI_FORMAT_UNKNOWN;

    if (!CreateTex2dSrv(dev, w, h, fmt, tex, srv)) {
        SafeRelease(srv);
        SafeRelease(tex);
        return false;
    }
    curW   = w;
    curH   = h;
    curFmt = fmt;
    return true;
}

void OnBeginRootView(
    uint32_t viewIndex,
    uint32_t internalWidth,
    uint32_t internalHeight,
    uint32_t displayWidth,
    uint32_t displayHeight) noexcept {
    if (viewIndex != 0u || g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const Config cfg = Config::Get();
    const EffectiveAaScaleState aa = ResolveEffectiveAaScaleState();
    const float userSharpness = GetEffectiveSharpness(cfg);

    const bool dimsValid =
        internalWidth >= kMinInternalWidth && internalHeight >= kMinInternalHeight &&
        displayWidth >= internalWidth && displayHeight >= internalHeight &&
        displayWidth <= kMaxUpscaleDim && displayHeight <= kMaxUpscaleDim;

    const bool temporalActive =
        IsFidelityFxTemporalUpscaler(aa.effectiveAa) &&
        !aa.photoModeSsaa;

    const MipBiasMode biasMode = (temporalActive && !aa.photoModeSsaa)
        ? MipBiasMode::FidelityFx
        : MipBiasMode::NonTemporal;

    const bool wantTemporalUpscaler =
        temporalActive &&
        (aa.effectiveScale <= 1.001f) &&
        dimsValid;

    const bool fsr1ConditionalActive =
        IsConditionalFsr1Mode(aa.effectiveAa) &&
        !aa.photoModeSsaa &&
        (aa.effectiveScale < (1.0f - 1e-4f)) &&
        dimsValid &&
        (internalWidth < displayWidth) &&
        (internalHeight < displayHeight);

    SetMvConsumerActive(MvConsumer::Upscaler, wantTemporalUpscaler);

    const AntiAliasingMode effectiveAa = aa.effectiveAa;
    const float effectiveScale = aa.effectiveScale;
    const float targetRatio = (dimsValid && displayWidth > internalWidth)
        ? (static_cast<float>(displayWidth) / static_cast<float>(internalWidth))
        : 1.0f;

    const FsrDx12CapabilityReport& cap = GetCachedFsrDx12Capability();
    const uint64_t activeVersionId = (effectiveAa == AntiAliasingMode::Fsr4)
        ? cap.fsr4.versionId
        : ((effectiveAa == AntiAliasingMode::Fsr3) ? cap.fsr3.versionId : 0ULL);
    const bool activeVersionSupported = (effectiveAa == AntiAliasingMode::Fsr4)
        ? cap.fsr4.supported
        : ((effectiveAa == AntiAliasingMode::Fsr3) ? cap.fsr3.supported : false);
    const uint32_t configuredPeriod = GetConfiguredHaltonPeriod();

    bool ratioOrModeChanged = false;
    AntiAliasingMode prevAa = AntiAliasingMode::None;
    uint32_t prevRenderW = 0u;
    uint32_t prevDisplayW = 0u;
    uint32_t prevPeriod = 0u;
    bool prevFromDriver = false;

    AcquireSRWLockExclusive(&g_upscaler->lock);
    if (!g_upscaler->hasPushedBias ||
        std::fabs(g_upscaler->lastSetRatio - targetRatio) > 0.001f ||
        g_upscaler->lastMvActive != wantTemporalUpscaler ||
        g_upscaler->lastBiasMode != biasMode ||
        g_upscaler->lastJitterAa != effectiveAa ||
        g_upscaler->lastJitterRenderW != internalWidth ||
        g_upscaler->lastJitterDisplayW != displayWidth ||
        g_upscaler->lastJitterVersionId != activeVersionId ||
        (wantTemporalUpscaler && !g_upscaler->lastJitterFromDriver && activeVersionSupported) ||
        (wantTemporalUpscaler && dimsValid &&
         g_upscaler->lastAppliedJitterPeriod != 0u &&
         configuredPeriod != g_upscaler->lastAppliedJitterPeriod)) {
        prevAa             = g_upscaler->lastJitterAa;
        prevRenderW        = g_upscaler->lastJitterRenderW;
        prevDisplayW       = g_upscaler->lastJitterDisplayW;
        prevPeriod         = g_upscaler->lastAppliedJitterPeriod;
        prevFromDriver     = g_upscaler->lastJitterFromDriver;
        ratioOrModeChanged = true;
    }

    DisplayUpscalerTelemetry& t = g_upscaler->telemetry;
    t.requestedAa             = cfg.antiAliasing;
    t.effectiveAa             = effectiveAa;
    t.fsr3Supported           = cap.fsr3.supported;
    t.fsr4Supported           = cap.fsr4.supported;
    t.fsr1ConditionalActive   = fsr1ConditionalActive;
    t.preset                  = NormalizeFidelityFxPreset(cfg.upscalerPreset);
    t.renderWidth             = internalWidth;
    t.renderHeight            = internalHeight;
    t.displayWidth            = displayWidth;
    t.displayHeight           = displayHeight;
    t.effectiveScaleFactor    = effectiveScale;
    t.userSharpness           = userSharpness;
    if (fsr1ConditionalActive) {
        t.builtInSharpeningActive = (userSharpness > 0.001f);
    } else if (!wantTemporalUpscaler) {
        t.builtInSharpeningActive = false;
    }
    g_upscaler->dbg.renderWidth  = internalWidth;
    g_upscaler->dbg.renderHeight = internalHeight;
    ReleaseSRWLockExclusive(&g_upscaler->lock);

    if (ratioOrModeChanged) {
        uint32_t explicitPeriod = 0u;
        bool fromDriver = false;
        const char* sourceTag = "formula";
        if (wantTemporalUpscaler && dimsValid) {
            if (QueryFsrJitterPhaseCount(effectiveAa, internalWidth, displayWidth, explicitPeriod)) {
                fromDriver = true;
                sourceTag = (effectiveAa == AntiAliasingMode::Fsr4) ? "FSR4 DX12" : "FSR3 DX12";
            } else {
                const float ratio = static_cast<float>(displayWidth) / static_cast<float>(internalWidth);
                explicitPeriod = static_cast<uint32_t>(std::floor(8.0f * ratio * ratio));
                if (explicitPeriod == 0u) {
                    explicitPeriod = 1u;
                }
                sourceTag = "FSR formula fallback";
            }
        }

        SetUpscaleRatioForJitter(targetRatio, biasMode, explicitPeriod);
        const uint32_t appliedPeriod = GetConfiguredHaltonPeriod();
        const float appliedBias = GetAppliedMipmapBias();

        AcquireSRWLockExclusive(&g_upscaler->lock);
        g_upscaler->lastSetRatio            = targetRatio;
        g_upscaler->lastMvActive            = wantTemporalUpscaler;
        g_upscaler->lastBiasMode            = biasMode;
        g_upscaler->hasPushedBias           = true;
        g_upscaler->lastJitterAa            = effectiveAa;
        g_upscaler->lastJitterRenderW       = internalWidth;
        g_upscaler->lastJitterDisplayW      = displayWidth;
        g_upscaler->lastJitterVersionId     = activeVersionId;
        g_upscaler->lastJitterFromDriver    = fromDriver;
        g_upscaler->lastAppliedJitterPeriod = appliedPeriod;
        g_upscaler->telemetry.mipBiasApplied = appliedBias;
        ReleaseSRWLockExclusive(&g_upscaler->lock);

        if (temporalActive &&
            (appliedPeriod != prevPeriod ||
             effectiveAa != prevAa ||
             internalWidth != prevRenderW ||
             displayWidth != prevDisplayW ||
             fromDriver != prevFromDriver)) {
            log::Info(
                "Upscaler: jitter phase count = %u (source=%s, %ux%u -> %ux%u, mipBias=%.2f).",
                appliedPeriod,
                sourceTag,
                internalWidth,
                internalHeight,
                displayWidth,
                displayHeight,
                static_cast<double>(appliedBias));
        }
    } else {
        const float appliedBias = GetAppliedMipmapBias();
        AcquireSRWLockExclusive(&g_upscaler->lock);
        g_upscaler->telemetry.mipBiasApplied = appliedBias;
        ReleaseSRWLockExclusive(&g_upscaler->lock);
    }
}

bool TryRunTemporalUpscale(
    const UpscalerFinalPostInput& input,
    UpscalerFinalPostOutput& output) noexcept {
    output = UpscalerFinalPostOutput{};
    const bool hasDepth = (input.rawDepthSrv != nullptr || input.linearDepthSrv != nullptr);
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        input.viewIndex != 0u ||
        input.d3dDev == nullptr ||
        input.d3dCtx == nullptr ||
        input.srcHdrSrv == nullptr ||
        input.mvSrv == nullptr ||
        !hasDepth) {
        return false;
    }

    if (input.internalWidth < kMinInternalWidth ||
        input.internalHeight < kMinInternalHeight ||
        input.internalWidth > input.displayWidth ||
        input.internalHeight > input.displayHeight ||
        input.displayWidth > kMaxUpscaleDim ||
        input.displayHeight > kMaxUpscaleDim) {
        return false;
    }

    const Config cfg = Config::Get();
    const AntiAliasingMode requestedAa = cfg.antiAliasing;
    if (!IsFidelityFxTemporalUpscaler(requestedAa)) {
        return false;
    }

    const AntiAliasingMode targetAa = ResolveEffectiveAntiAliasingMode(cfg);
    if (!IsFidelityFxTemporalUpscaler(targetAa)) {
        return false;
    }

    const float sharpness = GetEffectiveSharpness(cfg);
    const bool enableSharpening = (sharpness > 0.0f);
    const uint32_t passKind = (targetAa == AntiAliasingMode::Fsr4) ? kPassKindFsr4 : kPassKindFsr3;

    NotifyTemporalGpuPass(input.d3dCtx, passKind, true);
    const bool ok = TryDispatchFsrDx12(
        targetAa,
        input,
        output,
        enableSharpening,
        sharpness,
        input.cameraFovAngleVertical);
    NotifyTemporalGpuPass(input.d3dCtx, passKind, false);

    if (!ok || output.upscaledHdrSrv == nullptr) {
        SafeRelease(output.upscaledHdrSrv);
        output = UpscalerFinalPostOutput{};
        return false;
    }

    const FsrDx12CapabilityReport& cap = GetCachedFsrDx12Capability();
    AcquireSRWLockExclusive(&g_upscaler->lock);
    DisplayUpscalerTelemetry& t = g_upscaler->telemetry;
    t.requestedAa             = requestedAa;
    t.effectiveAa             = targetAa;
    t.fsr3Supported           = cap.fsr3.supported;
    t.fsr4Supported           = cap.fsr4.supported;
    t.fsr1ConditionalActive   = false;
    t.userSharpness           = enableSharpening ? sharpness : 0.0f;
    t.builtInSharpeningActive = output.builtInSharpeningApplied && enableSharpening;

    ReleaseDebugTemporalSrvsLocked(g_upscaler->dbg);
    if (input.captureDebug) {
        if (input.srcHdrSrv != nullptr) {
            input.srcHdrSrv->AddRef();
            g_upscaler->dbg.currHdrSrv = input.srcHdrSrv;
        }
        if (output.upscaledHdrSrv != nullptr) {
            output.upscaledHdrSrv->AddRef();
            g_upscaler->dbg.upscaledHdrSrv = output.upscaledHdrSrv;
        }
        g_upscaler->dbg.renderWidth  = input.internalWidth;
        g_upscaler->dbg.renderHeight = input.internalHeight;
    }
    ReleaseSRWLockExclusive(&g_upscaler->lock);
    return true;
}

constexpr UpscalerDelegate kUpscalerDelegate = {
    &OnBeginRootView,
    &TryRunTemporalUpscale,
    &ShutdownUpscaler,
};

} // namespace

void InitUpscaler() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    g_shuttingDown.store(false, std::memory_order_release);

    RegisterUpscalerDelegate(&kUpscalerDelegate);
    ru::events::RegisterOnCleanExit(&ShutdownUpscaler);

    const EffectiveAaScaleState aa = ResolveEffectiveAaScaleState();
    const bool fsr1HighPrio = IsConditionalFsr1Mode(aa.effectiveAa) && (aa.effectiveScale < (1.0f - 1e-4f));

    PrecompileHlslShaderAsync(
        "Upscaler", kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1u,
        "FullscreenTriangle.hlsl", "VS_FullscreenTriangle", "vs_5_0", nullptr, kD3dCompileOptLevel3, fsr1HighPrio);
    PrecompileHlslShaderAsync(
        "Upscaler", kHlslFsr1Easu, sizeof(kHlslFsr1Easu) - 1u,
        "Fsr1Easu.hlsl", "PS_Fsr1Easu", "ps_5_0", nullptr, kD3dCompileOptLevel3, fsr1HighPrio);
    PrecompileHlslShaderWithPrefixAsync(
        "Upscaler", kHlslFsr1Easu, sizeof(kHlslFsr1Easu) - 1u,
        kHlslFsr1EasuCs, sizeof(kHlslFsr1EasuCs) - 1u,
        "Fsr1EasuCs.hlsl", "CS_Fsr1Easu", "cs_5_0", nullptr, kD3dCompileOptLevel3, fsr1HighPrio);
    PrecompileHlslShaderAsync(
        "Upscaler", kHlslFsr1Rcas, sizeof(kHlslFsr1Rcas) - 1u,
        "Fsr1Rcas.hlsl", "PS_Fsr1Rcas", "ps_5_0", nullptr, kD3dCompileOptLevel3, fsr1HighPrio);

    log::Info("Upscaler: registered DX12 FSR 3/4 bridge and conditional FSR 1 EASU/RCAS.");
}

void ShutdownUpscaler() noexcept {
    if (g_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    RegisterUpscalerDelegate(nullptr);
    SetMvConsumerActive(MvConsumer::Upscaler, false);
    ShutdownFsrDx12Bridge();

    if (g_installed.exchange(false, std::memory_order_acq_rel)) {
        AcquireSRWLockExclusive(&g_upscaler->lock);
        ReleaseAllDebugCacheLocked(g_upscaler->dbg);
        ReleaseAllFsr1Locked(g_upscaler->fsr1);
        g_upscaler->lastMvActive            = false;
        g_upscaler->lastBiasMode            = MipBiasMode::NonTemporal;
        g_upscaler->hasPushedBias           = false;
        g_upscaler->lastSetRatio            = 1.0f;
        g_upscaler->lastJitterAa            = AntiAliasingMode::None;
        g_upscaler->lastJitterRenderW       = 0u;
        g_upscaler->lastJitterDisplayW      = 0u;
        g_upscaler->lastJitterVersionId     = 0ULL;
        g_upscaler->lastJitterFromDriver    = false;
        g_upscaler->lastAppliedJitterPeriod = 0u;
        ReleaseSRWLockExclusive(&g_upscaler->lock);
    }
}

bool DispatchFsr1Spatial(
    ID3D11DeviceContext* d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView* dstRtv,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH,
    float sharpness) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        d3dCtx == nullptr || srcSrv == nullptr || dstRtv == nullptr ||
        srcW < kMinInternalWidth || srcH < kMinInternalHeight ||
        dstW <= srcW || dstH <= srcH ||
        dstW > kMaxUpscaleDim || dstH > kMaxUpscaleDim) {
        return false;
    }

    ID3D11Resource* srcRes = nullptr;
    ID3D11Resource* dstRes = nullptr;
    srcSrv->GetResource(&srcRes);
    dstRtv->GetResource(&dstRes);
    if (srcRes == nullptr || dstRes == nullptr) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    D3D11_TEXTURE2D_DESC dstDesc{};
    const bool gotSrc2d = QueryTexture2DDesc(srcRes, srcDesc);
    const bool gotDst2d = QueryTexture2DDesc(dstRes, dstDesc);
    if (!gotSrc2d || !gotDst2d || dstDesc.Width != dstW || dstDesc.Height != dstH) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (dev == nullptr) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    const bool captureDbg = IsTemporalDebugSrvsCaptureActive();
    const DXGI_FORMAT normSrcFmt = NormalizeRenderTargetFormat(srcDesc.Format);
    const DXGI_FORMAT normDstFmt = NormalizeRenderTargetFormat(dstDesc.Format);

    AcquireSRWLockExclusive(&g_upscaler->lock);
    Fsr1Assets& f = g_upscaler->fsr1;
    if (!EnsureFsr1ShadersLocked(dev, f)) {
        ReleaseSRWLockExclusive(&g_upscaler->lock);
        dev->Release();
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    ID3D11Texture2D* dbgInTex  = nullptr;
    ID3D11Texture2D* dbgOutTex = nullptr;
    if (captureDbg) {
        if (EnsureDebugCopyTexLocked(
                dev, g_upscaler->dbg.fsr1InDbgTex, g_upscaler->dbg.fsr1InDbgSrv,
                g_upscaler->dbg.fsr1InW, g_upscaler->dbg.fsr1InH, g_upscaler->dbg.fsr1InFmt,
                srcW, srcH, normSrcFmt)) {
            dbgInTex = g_upscaler->dbg.fsr1InDbgTex;
            dbgInTex->AddRef();
        }
        if (EnsureDebugCopyTexLocked(
                dev, g_upscaler->dbg.fsr1OutDbgTex, g_upscaler->dbg.fsr1OutDbgSrv,
                g_upscaler->dbg.fsr1OutW, g_upscaler->dbg.fsr1OutH, g_upscaler->dbg.fsr1OutFmt,
                dstW, dstH, normDstFmt)) {
            dbgOutTex = g_upscaler->dbg.fsr1OutDbgTex;
            dbgOutTex->AddRef();
        }
    } else if (g_upscaler->dbg.fsr1InDbgTex != nullptr || g_upscaler->dbg.fsr1OutDbgTex != nullptr) {
        ReleaseDebugFsr1SrvsLocked(g_upscaler->dbg);
    }

    const float clampedSharp = std::isfinite(sharpness) ? std::clamp(sharpness, 0.0f, 1.0f) : 0.0f;
    bool useRcas = (clampedSharp > 0.001f);

    ID3D11UnorderedAccessView* tempUav = nullptr;
    ID3D11ShaderResourceView*  tempSrv = nullptr;
    if (useRcas) {
        if (EnsureFsr1TempTargetLocked(dev, f, dstW, dstH)) {
            tempUav = f.easuTempUav;
            tempSrv = f.easuTempSrv;
            tempUav->AddRef();
            tempSrv->AddRef();
        } else {
            useRcas = false;
        }
    }

    ID3D11VertexShader*      vs      = f.vs;
    ID3D11PixelShader*       psEasu  = f.psEasu;
    ID3D11ComputeShader*     csEasu  = f.csEasu;
    ID3D11PixelShader*       psRcas  = f.psRcas;
    ID3D11Buffer*            cb      = f.cb;
    ID3D11Buffer*            cbRcas  = f.cbRcas;
    ID3D11SamplerState*      sampLin = f.sampLinear;
    ID3D11RasterizerState*   rs      = f.passStates.rs;
    ID3D11DepthStencilState* dss     = f.passStates.dss;
    ID3D11BlendState*        bs      = f.passStates.bs;

    vs->AddRef();
    psEasu->AddRef();
    csEasu->AddRef();
    psRcas->AddRef();
    cb->AddRef();
    cbRcas->AddRef();
    sampLin->AddRef();
    rs->AddRef();
    dss->AddRef();
    bs->AddRef();

    const bool logFirst = !g_upscaler->loggedFirstFsr1;
    if (logFirst) {
        g_upscaler->loggedFirstFsr1 = true;
    }

    g_upscaler->telemetry.fsr1ConditionalActive   = true;
    g_upscaler->telemetry.builtInSharpeningActive = useRcas;
    g_upscaler->telemetry.userSharpness           = useRcas ? clampedSharp : 0.0f;
    g_upscaler->telemetry.renderWidth             = srcW;
    g_upscaler->telemetry.renderHeight            = srcH;
    g_upscaler->telemetry.displayWidth            = dstW;
    g_upscaler->telemetry.displayHeight           = dstH;
    ReleaseSRWLockExclusive(&g_upscaler->lock);
    dev->Release();

    // Save full graphics state cleanly (restore preserves bound OM/VP).
    SavedGraphicsState<1u, 1u, 1u, 1u> saved{};
    saved.Save(d3dCtx);

    if (dbgInTex != nullptr) {
        d3dCtx->CopyResource(dbgInTex, srcRes);
    }

    NotifyTemporalGpuPass(d3dCtx, kPassKindFsr1Easu, true);

    {
        const float fSrcW = static_cast<float>(srcW);
        const float fSrcH = static_cast<float>(srcH);
        const float fDstW = static_cast<float>(dstW);
        const float fDstH = static_cast<float>(dstH);
        const float sx = fSrcW / fDstW;
        const float sy = fSrcH / fDstH;
        const float rx = 1.0f / fSrcW;
        const float ry = 1.0f / fSrcH;

        Fsr1EasuCB cbData{};
        cbData.con0[0]    = sx;
        cbData.con0[1]    = sy;
        cbData.con0[2]    = 0.5f * sx - 0.5f;
        cbData.con0[3]    = 0.5f * sy - 0.5f;
        cbData.con1[0]    = rx;
        cbData.con1[1]    = ry;
        cbData.con1[2]    = rx;
        cbData.con1[3]    = -ry;
        cbData.con2[0]    = -rx;
        cbData.con2[1]    = 2.0f * ry;
        cbData.con2[2]    = rx;
        cbData.con2[3]    = 2.0f * ry;
        cbData.con3[0]    = 0.0f;
        cbData.con3[1]    = 4.0f * ry;
        cbData.srcDims[0] = srcW;
        cbData.srcDims[1] = srcH;
        cbData.dstDims[0] = dstW;
        cbData.dstDims[1] = dstH;
        UpdateDynamicConstantBuffer(d3dCtx, cb, cbData);
    }

    const D3D11_VIEWPORT vp = MakeViewport(dstW, dstH);
    const float blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ID3D11ShaderResourceView* nullSrv = nullptr;

    if (useRcas) {
        {
            SavedCsState<1u, 1u, 0u, 1u> savedCs{};
            savedCs.Save(d3dCtx);
            d3dCtx->CSSetShader(csEasu, nullptr, 0u);
            d3dCtx->CSSetConstantBuffers(0u, 1u, &cb);
            d3dCtx->CSSetShaderResources(0u, 1u, &srcSrv);
            d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &tempUav, nullptr);
            d3dCtx->Dispatch((dstW + 15u) / 16u, (dstH + 15u) / 16u, 1u);
            savedCs.Restore(d3dCtx);
        }

        Fsr1RcasCB rcasData{};
        rcasData.rcasConst   = std::exp2(-(2.0f - 2.0f * clampedSharp));
        rcasData.maxCoord[0] = static_cast<int32_t>(dstW) - 1;
        rcasData.maxCoord[1] = static_cast<int32_t>(dstH) - 1;
        UpdateDynamicConstantBuffer(d3dCtx, cbRcas, rcasData);

        d3dCtx->OMSetRenderTargets(1u, &dstRtv, nullptr);
        d3dCtx->RSSetViewports(1u, &vp);
        d3dCtx->RSSetState(rs);
        d3dCtx->OMSetDepthStencilState(dss, 0u);
        d3dCtx->OMSetBlendState(bs, blendFactor, 0xFFFFFFFFu);
        d3dCtx->IASetInputLayout(nullptr);
        d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3dCtx->GSSetShader(nullptr, nullptr, 0u);
        d3dCtx->HSSetShader(nullptr, nullptr, 0u);
        d3dCtx->DSSetShader(nullptr, nullptr, 0u);
        d3dCtx->VSSetShader(vs, nullptr, 0u);
        d3dCtx->PSSetShader(psRcas, nullptr, 0u);
        d3dCtx->PSSetConstantBuffers(0u, 1u, &cbRcas);
        d3dCtx->PSSetShaderResources(0u, 1u, &tempSrv);
        d3dCtx->Draw(3u, 0u);
        d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);
    } else {
        d3dCtx->OMSetRenderTargets(1u, &dstRtv, nullptr);
        d3dCtx->RSSetViewports(1u, &vp);
        d3dCtx->RSSetState(rs);
        d3dCtx->OMSetDepthStencilState(dss, 0u);
        d3dCtx->OMSetBlendState(bs, blendFactor, 0xFFFFFFFFu);
        d3dCtx->IASetInputLayout(nullptr);
        d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3dCtx->GSSetShader(nullptr, nullptr, 0u);
        d3dCtx->HSSetShader(nullptr, nullptr, 0u);
        d3dCtx->DSSetShader(nullptr, nullptr, 0u);
        d3dCtx->VSSetShader(vs, nullptr, 0u);
        d3dCtx->PSSetShader(psEasu, nullptr, 0u);
        d3dCtx->PSSetConstantBuffers(0u, 1u, &cb);
        d3dCtx->PSSetSamplers(0u, 1u, &sampLin);
        d3dCtx->PSSetShaderResources(0u, 1u, &srcSrv);
        d3dCtx->Draw(3u, 0u);
        d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);
    }

    NotifyTemporalGpuPass(d3dCtx, kPassKindFsr1Easu, false);

    if (dbgOutTex != nullptr) {
        d3dCtx->CopyResource(dbgOutTex, dstRes);
    }

    saved.Restore(d3dCtx);

    SafeRelease(tempSrv);
    SafeRelease(tempUav);
    SafeRelease(dbgOutTex);
    SafeRelease(dbgInTex);
    SafeRelease(srcRes);
    SafeRelease(dstRes);
    SafeRelease(bs);
    SafeRelease(dss);
    SafeRelease(rs);
    SafeRelease(sampLin);
    SafeRelease(cbRcas);
    SafeRelease(cb);
    SafeRelease(psRcas);
    SafeRelease(csEasu);
    SafeRelease(psEasu);
    SafeRelease(vs);

    if (logFirst) {
        log::Info("Upscaler: active conditional FSR 1 EASU/RCAS (%ux%u -> %ux%u, sharp=%.2f).",
                  srcW, srcH, dstW, dstH, static_cast<double>(clampedSharp));
    }
    return true;
}

DisplayUpscalerTelemetry GetDisplayUpscalerTelemetry() noexcept {
    AcquireSRWLockShared(&g_upscaler->lock);
    DisplayUpscalerTelemetry snap = g_upscaler->telemetry;
    ReleaseSRWLockShared(&g_upscaler->lock);
    return snap;
}

bool GetUpscalerDebugSrvs(UpscalerDebugSrvs& out) noexcept {
    out = UpscalerDebugSrvs{};
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        !IsTemporalDebugSrvsCaptureActive()) {
        return false;
    }

    bool any = false;
    AcquireSRWLockShared(&g_upscaler->lock);
    const UpscalerDebugCache& d = g_upscaler->dbg;
    auto copyRef = [&](ID3D11ShaderResourceView* src, ID3D11ShaderResourceView*& dst) noexcept {
        if (src != nullptr) {
            src->AddRef();
            dst = src;
            any = true;
        }
    };
    copyRef(d.currHdrSrv,     out.currHdrSrv);
    copyRef(d.upscaledHdrSrv, out.upscaledHdrSrv);
    copyRef(d.fsr1InDbgSrv,   out.fsr1InputSrv);
    copyRef(d.fsr1OutDbgSrv,  out.fsr1OutputSrv);
    out.renderWidth  = d.renderWidth;
    out.renderHeight = d.renderHeight;
    ReleaseSRWLockShared(&g_upscaler->lock);
    return any;
}

void ReleaseUpscalerDebugSrvs(UpscalerDebugSrvs& srvs) noexcept {
    SafeRelease(srvs.currHdrSrv);
    SafeRelease(srvs.upscaledHdrSrv);
    SafeRelease(srvs.fsr1InputSrv);
    SafeRelease(srvs.fsr1OutputSrv);
    srvs = UpscalerDebugSrvs{};
}

} // namespace ru::display
