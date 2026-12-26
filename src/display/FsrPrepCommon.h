// SPDX-License-Identifier: MIT
#pragma once

#include "display/D3d11Helpers.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace ru::display {

struct alignas(16) FsrPrepCB {
    uint32_t internalDims[2]{};
    float    rcpInternal[2]{};
    float    nearPlane            = 0.1f;
    float    farPlane             = 1000.0f;
    uint32_t hasReactive          = 0u;
    uint32_t stage24HalfRes       = 0u;
    float    stage24DiffGain      = 5.0f;
    float    stage24DiffThreshold = 0.015f;
    float    stage24MaxClamp      = 1.0f;
    uint32_t pad0                 = 0u;
};
static_assert(sizeof(FsrPrepCB) == 48, "FsrPrepCB size mismatch");

inline constexpr char kHlslFsrPrep[] = R"HLSL(
Texture2D<float4> g_srcHdr       : register(t0);
Texture2D<float>  g_depthTex     : register(t1);
#if !SHARED_MV
Texture2D<float2> g_mvTex        : register(t2);
#endif
#if !SHARED_REACTIVE
Texture2D<float>  g_reactiveTex  : register(t3);
#if FUSE_STAGE24
Texture2D<float4> g_stage24PreTm : register(t4);
#endif
#endif

#if USE_R11G11B10_OUT
RWTexture2D<float3>      g_outColor    : register(u0);
#else
RWTexture2D<float4>      g_outColor    : register(u0);
#endif
RWTexture2D<float>       g_outDepth    : register(u1);
#if !SHARED_MV
RWTexture2D<float2>      g_outMv       : register(u2);
#endif
#if !SHARED_REACTIVE
RWTexture2D<unorm float> g_outReactive : register(u3);
#endif

SamplerState g_linearClamp : register(s0);
SamplerState g_pointClamp  : register(s1);

cbuffer FsrPrepParams : register(b0)
{
    uint2  g_internalDims;
    float2 g_rcpInternal;
    float  g_nearPlane;
    float  g_farPlane;
    uint   g_hasReactive;
    uint   g_stage24HalfRes;
    float  g_stage24DiffGain;
    float  g_stage24DiffThreshold;
    float  g_stage24MaxClamp;
    uint   g_pad0;
};

float3 SanitizeHdr(float3 c)
{
    return all(isfinite(c)) ? clamp(c, 0.0f, 65504.0f) : float3(0.0f, 0.0f, 0.0f);
}

#if !DEPTH_IS_RAW
float LinearToNdcDepth(float z)
{
    if (isfinite(z) && z < g_farPlane)
    {
        float denom = max(z, g_nearPlane) * max(g_farPlane - g_nearPlane, 1e-4f);
        return saturate((g_farPlane * (z - g_nearPlane)) / denom);
    }
    return 1.0f;
}
#endif

#if !SHARED_MV
float2 SanitizeMv(float2 mv)
{
    return all(isfinite(mv)) ? mv : float2(0.0f, 0.0f);
}
#endif

#if !SHARED_REACTIVE && FUSE_STAGE24
float EvalStage24Diff(float3 preTm, float3 postHdr)
{
    float  peak   = max(postHdr.r, max(postHdr.g, postHdr.b));
    float3 postTm = postHdr * rcp(1.0f + peak);
    float3 diff   = abs(postTm - preTm);
    float  mag    = max(diff.r, max(diff.g, diff.b)) + dot(diff, float3(0.299f, 0.587f, 0.114f)) * 0.5f;
    float  r      = saturate((mag - g_stage24DiffThreshold) * g_stage24DiffGain);
    return min(r, g_stage24MaxClamp);
}
#endif

void WriteColor(int2 px, float3 hdr)
{
#if USE_R11G11B10_OUT
    g_outColor[px] = hdr;
#else
    g_outColor[px] = float4(hdr, 1.0f);
#endif
}

[numthreads(8, 8, 1)]
void CS_FsrPrep(uint3 dtid : SV_DispatchThreadID)
{
    int2 maxPx = int2((int)g_internalDims.x - 1, (int)g_internalDims.y - 1);
    int2 px00  = int2(dtid.xy * 2u);
    if (px00.x > maxPx.x || px00.y > maxPx.y)
    {
        return;
    }

    int2 px10 = int2(min(px00.x + 1, maxPx.x), px00.y);
    int2 px01 = int2(px00.x, min(px00.y + 1, maxPx.y));
    int2 px11 = int2(min(px00.x + 1, maxPx.x), min(px00.y + 1, maxPx.y));
    bool v10  = (px00.x + 1 <= maxPx.x);
    bool v01  = (px00.y + 1 <= maxPx.y);
    bool v11  = v10 && v01;

    float3 c00 = SanitizeHdr(g_srcHdr.Load(int3(px00, 0)).rgb);
    float3 c10 = v10 ? SanitizeHdr(g_srcHdr.Load(int3(px10, 0)).rgb) : c00;
    float3 c01 = v01 ? SanitizeHdr(g_srcHdr.Load(int3(px01, 0)).rgb) : c00;
    float3 c11 = v11 ? SanitizeHdr(g_srcHdr.Load(int3(px11, 0)).rgb) : (v10 ? c10 : c01);

    WriteColor(px00, c00);
    if (v10) WriteColor(px10, c10);
    if (v01) WriteColor(px01, c01);
    if (v11) WriteColor(px11, c11);

#if DEPTH_IS_RAW
    float2 gatherUv = (float2(px00) + 1.0f) * g_rcpInternal;
    float4 d4       = g_depthTex.GatherRed(g_pointClamp, gatherUv);
    // Gather order: w=(0,0), z=(1,0), x=(0,1), y=(1,1)
    g_outDepth[px00] = isfinite(d4.w) ? saturate(d4.w) : 1.0f;
    if (v10) g_outDepth[px10] = isfinite(d4.z) ? saturate(d4.z) : 1.0f;
    if (v01) g_outDepth[px01] = isfinite(d4.x) ? saturate(d4.x) : 1.0f;
    if (v11) g_outDepth[px11] = isfinite(d4.y) ? saturate(d4.y) : 1.0f;
#else
    g_outDepth[px00] = LinearToNdcDepth(g_depthTex.Load(int3(px00, 0)));
    if (v10) g_outDepth[px10] = LinearToNdcDepth(g_depthTex.Load(int3(px10, 0)));
    if (v01) g_outDepth[px01] = LinearToNdcDepth(g_depthTex.Load(int3(px01, 0)));
    if (v11) g_outDepth[px11] = LinearToNdcDepth(g_depthTex.Load(int3(px11, 0)));
#endif

#if !SHARED_MV
    g_outMv[px00] = SanitizeMv(g_mvTex.Load(int3(px00, 0)));
    if (v10) g_outMv[px10] = SanitizeMv(g_mvTex.Load(int3(px10, 0)));
    if (v01) g_outMv[px01] = SanitizeMv(g_mvTex.Load(int3(px01, 0)));
    if (v11) g_outMv[px11] = SanitizeMv(g_mvTex.Load(int3(px11, 0)));
#endif

#if !SHARED_REACTIVE
    float r00 = 0.0f;
    float r10 = 0.0f;
    float r01 = 0.0f;
    float r11 = 0.0f;
    if (g_hasReactive != 0u)
    {
        r00 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px00) + 0.5f) * g_rcpInternal, 0.0f));
        if (v10) r10 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px10) + 0.5f) * g_rcpInternal, 0.0f));
        if (v01) r01 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px01) + 0.5f) * g_rcpInternal, 0.0f));
        if (v11) r11 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px11) + 0.5f) * g_rcpInternal, 0.0f));
    }
#if FUSE_STAGE24
    if (g_stage24HalfRes != 0u)
    {
        float3 preTm = g_stage24PreTm.Load(int3(int2(dtid.xy), 0)).rgb;
        float3 avgH  = 0.25f * (c00 + c10 + c01 + c11);
        float  curR  = EvalStage24Diff(preTm, avgH);
        r00 = max(r00, curR);
        r10 = max(r10, curR);
        r01 = max(r01, curR);
        r11 = max(r11, curR);
    }
    else
    {
        r00 = max(r00, EvalStage24Diff(g_stage24PreTm.Load(int3(px00, 0)).rgb, c00));
        if (v10) r10 = max(r10, EvalStage24Diff(g_stage24PreTm.Load(int3(px10, 0)).rgb, c10));
        if (v01) r01 = max(r01, EvalStage24Diff(g_stage24PreTm.Load(int3(px01, 0)).rgb, c01));
        if (v11) r11 = max(r11, EvalStage24Diff(g_stage24PreTm.Load(int3(px11, 0)).rgb, c11));
    }
#endif
    g_outReactive[px00] = r00;
    if (v10) g_outReactive[px10] = r10;
    if (v01) g_outReactive[px01] = r01;
    if (v11) g_outReactive[px11] = r11;
#endif
}
)HLSL";

inline uint32_t FsrPrepVariantIndex(
    bool useR11G11B10,
    bool sharedMv,
    bool sharedReactive,
    bool depthIsRawNdc,
    bool fuseStage24) noexcept {
    if (sharedReactive) {
        fuseStage24 = false;
    }
    return (useR11G11B10 ? 1u : 0u) |
           (sharedMv ? 2u : 0u) |
           (sharedReactive ? 4u : 0u) |
           (depthIsRawNdc ? 8u : 0u) |
           (fuseStage24 ? 16u : 0u);
}

struct FsrPrepObjects {
    ID3D11ComputeShader* csVariants[32]{};
    ID3D11Buffer*        cb         = nullptr;
    ID3D11SamplerState*  sampLinear = nullptr;
    ID3D11SamplerState*  sampPoint  = nullptr;

    void Release() noexcept {
        SafeRelease(sampPoint);
        SafeRelease(sampLinear);
        SafeRelease(cb);
        for (auto*& cs : csVariants) {
            SafeRelease(cs);
        }
    }
};
static_assert(std::is_trivially_destructible_v<FsrPrepObjects>);

inline bool EnsureFsrPrepObjects(
    ID3D11Device*   dev,
    const char*     logTag,
    FsrPrepObjects& objs,
    bool            useR11G11B10   = true,
    bool            sharedMv       = false,
    bool            sharedReactive = false,
    bool            depthIsRawNdc  = true,
    bool            fuseStage24    = false) noexcept {
    if (sharedReactive) {
        fuseStage24 = false;
    }
    const uint32_t idx = FsrPrepVariantIndex(useR11G11B10, sharedMv, sharedReactive, depthIsRawNdc, fuseStage24);
    ID3D11ComputeShader*& targetCs = objs.csVariants[idx];
    if (targetCs != nullptr && objs.cb != nullptr && objs.sampLinear != nullptr && objs.sampPoint != nullptr) {
        return true;
    }

    if (objs.cb == nullptr && !CreateDynamicConstantBuffer(dev, sizeof(FsrPrepCB), objs.cb)) {
        objs.Release();
        return false;
    }
    if (objs.sampLinear == nullptr && !CreateClampSampler(dev, true, objs.sampLinear)) {
        objs.Release();
        return false;
    }
    if (objs.sampPoint == nullptr && !CreateClampSampler(dev, false, objs.sampPoint)) {
        objs.Release();
        return false;
    }
    if (targetCs == nullptr) {
        const D3D_SHADER_MACRO macros[] = {
            {"USE_R11G11B10_OUT", useR11G11B10 ? "1" : "0"},
            {"SHARED_MV",         sharedMv ? "1" : "0"},
            {"SHARED_REACTIVE",   sharedReactive ? "1" : "0"},
            {"DEPTH_IS_RAW",      depthIsRawNdc ? "1" : "0"},
            {"FUSE_STAGE24",      fuseStage24 ? "1" : "0"},
            {nullptr, nullptr},
        };
        if (!CompileAndCreateComputeShader(
                dev, logTag, kHlslFsrPrep, sizeof(kHlslFsrPrep) - 1u,
                "FsrPrep.hlsl", "CS_FsrPrep", targetCs, macros)) {
            SafeRelease(targetCs);
            return false;
        }
    }
    return true;
}

inline void DispatchFsrPrepPass(
    ID3D11DeviceContext*       ctx,
    const FsrPrepObjects&      objs,
    ID3D11ShaderResourceView*  hdrSrv,
    ID3D11ShaderResourceView*  depthSrv,
    bool                       depthIsRawNdc,
    ID3D11ShaderResourceView*  mvSrv,
    ID3D11ShaderResourceView*  reactiveSrv,
    ID3D11ShaderResourceView*  stage24PreTmSrv,
    bool                       stage24HalfRes,
    uint32_t                   renderWidth,
    uint32_t                   renderHeight,
    float                      nearPlane,
    float                      farPlane,
    ID3D11UnorderedAccessView* const outUavs[4],
    bool                       useR11G11B10   = true,
    bool                       sharedMv       = false,
    bool                       sharedReactive = false) noexcept {
    const bool fuseStage24 = (!sharedReactive) && (stage24PreTmSrv != nullptr);
    const uint32_t idx = FsrPrepVariantIndex(useR11G11B10, sharedMv, sharedReactive, depthIsRawNdc, fuseStage24);
    ID3D11ComputeShader* cs = objs.csVariants[idx];
    if (cs == nullptr || objs.cb == nullptr || objs.sampLinear == nullptr || objs.sampPoint == nullptr) {
        return;
    }

    SavedCsState<5u, 4u, 2u, 1u> saved{};
    saved.Save(ctx);

    FsrPrepCB cb{};
    cb.internalDims[0]      = renderWidth;
    cb.internalDims[1]      = renderHeight;
    cb.rcpInternal[0]       = 1.0f / static_cast<float>(renderWidth);
    cb.rcpInternal[1]       = 1.0f / static_cast<float>(renderHeight);
    cb.nearPlane            = nearPlane;
    cb.farPlane             = farPlane;
    cb.hasReactive          = (reactiveSrv != nullptr) ? 1u : 0u;
    cb.stage24HalfRes       = stage24HalfRes ? 1u : 0u;
    cb.stage24DiffGain      = stage24HalfRes ? 5.0f : 4.0f;
    cb.stage24DiffThreshold = stage24HalfRes ? 0.015f : 0.02f;
    cb.stage24MaxClamp      = 1.0f;
    UpdateDynamicConstantBuffer(ctx, objs.cb, cb);

    ID3D11ShaderResourceView* srvs[5] = {
        hdrSrv,
        depthSrv,
        sharedMv ? nullptr : mvSrv,
        sharedReactive ? nullptr : reactiveSrv,
        fuseStage24 ? stage24PreTmSrv : nullptr,
    };
    ID3D11SamplerState* samps[2] = { objs.sampLinear, objs.sampPoint };
    ID3D11UnorderedAccessView* uavs[4] = {
        outUavs[0],
        outUavs[1],
        sharedMv ? nullptr : outUavs[2],
        sharedReactive ? nullptr : outUavs[3],
    };
    ctx->CSSetShader(cs, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &objs.cb);
    ctx->CSSetSamplers(0u, 2u, samps);
    ctx->CSSetShaderResources(0u, 5u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 4u, uavs, nullptr);
    ctx->Dispatch((renderWidth + 15u) / 16u, (renderHeight + 15u) / 16u, 1u);

    saved.Restore(ctx);
}

inline float MeasureQpcDeltaMs(
    const LARGE_INTEGER& qpcFreq,
    LARGE_INTEGER&       lastQpc,
    bool&                hasLastQpc) noexcept {
    float dtMs = 16.6667f;
    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    if (hasLastQpc && qpcFreq.QuadPart > 0) {
        const double ms = static_cast<double>(nowQpc.QuadPart - lastQpc.QuadPart) * 1000.0 /
                          static_cast<double>(qpcFreq.QuadPart);
        if (std::isfinite(ms) && ms > 0.1) {
            dtMs = std::clamp(static_cast<float>(ms), 1.0f, 250.0f);
        }
    }
    lastQpc    = nowQpc;
    hasLastQpc = true;
    return dtMs;
}

} // namespace ru::display
