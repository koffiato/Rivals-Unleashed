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
    float    nearPlane     = 0.1f;
    float    farPlane      = 1000.0f;
    uint32_t hasReactive   = 0u;
    uint32_t depthIsRawNdc = 0u;
};
static_assert(sizeof(FsrPrepCB) == 32, "FsrPrepCB size mismatch");

inline constexpr char kHlslFsrPrep[] = R"HLSL(
Texture2D<float4> g_srcHdr      : register(t0);
Texture2D<float>  g_depthTex    : register(t1);
Texture2D<float2> g_mvTex       : register(t2);
Texture2D<float>  g_reactiveTex : register(t3);

#if USE_R11G11B10_OUT
RWTexture2D<float3>      g_outColor    : register(u0);
#else
RWTexture2D<float4>      g_outColor    : register(u0);
#endif
RWTexture2D<float>       g_outDepth    : register(u1);
RWTexture2D<float2>      g_outMv       : register(u2);
RWTexture2D<unorm float> g_outReactive : register(u3);

SamplerState g_linearClamp : register(s0);

cbuffer FsrPrepParams : register(b0)
{
    uint2  g_internalDims;
    float2 g_rcpInternal;
    float  g_nearPlane;
    float  g_farPlane;
    uint   g_hasReactive;
    uint   g_depthIsRawNdc;
};

[numthreads(8, 8, 1)]
void CS_FsrPrep(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_internalDims.x || dtid.y >= g_internalDims.y)
    {
        return;
    }

    int2 px = int2(dtid.xy);
    float2 uv = (float2(px) + 0.5f) * g_rcpInternal;

    float3 hdr = g_srcHdr.Load(int3(px, 0)).rgb;
    hdr = all(isfinite(hdr)) ? clamp(hdr, 0.0f, 65504.0f) : float3(0.0f, 0.0f, 0.0f);
#if USE_R11G11B10_OUT
    g_outColor[px] = hdr;
#else
    g_outColor[px] = float4(hdr, 1.0f);
#endif

    float ndcZ = 1.0f;
    if (g_depthIsRawNdc != 0u)
    {
        float d = g_depthTex.Load(int3(px, 0));
        ndcZ = isfinite(d) ? saturate(d) : 1.0f;
    }
    else
    {
        float z = g_depthTex.Load(int3(px, 0));
        if (isfinite(z) && z < g_farPlane)
        {
            float denom = max(z, g_nearPlane) * max(g_farPlane - g_nearPlane, 1e-4f);
            ndcZ = saturate((g_farPlane * (z - g_nearPlane)) / denom);
        }
    }
    g_outDepth[px] = ndcZ;

    float2 mv = g_mvTex.Load(int3(px, 0));
    if (!all(isfinite(mv)))
    {
        mv = float2(0.0f, 0.0f);
    }
    g_outMv[px] = mv;

    float r = (g_hasReactive != 0u) ? saturate(g_reactiveTex.SampleLevel(g_linearClamp, uv, 0.0f)) : 0.0f;
    g_outReactive[px] = r;
}
)HLSL";

struct FsrPrepObjects {
    ID3D11ComputeShader* csR11      = nullptr;
    ID3D11ComputeShader* csRgba16   = nullptr;
    ID3D11Buffer*        cb         = nullptr;
    ID3D11SamplerState*  sampLinear = nullptr;

    void Release() noexcept {
        SafeRelease(sampLinear);
        SafeRelease(cb);
        SafeRelease(csRgba16);
        SafeRelease(csR11);
    }
};
static_assert(std::is_trivially_destructible_v<FsrPrepObjects>);

inline bool EnsureFsrPrepObjects(
    ID3D11Device* dev,
    const char* logTag,
    FsrPrepObjects& objs,
    bool useR11G11B10 = true) noexcept {
    ID3D11ComputeShader*& targetCs = useR11G11B10 ? objs.csR11 : objs.csRgba16;
    if (targetCs != nullptr && objs.cb != nullptr && objs.sampLinear != nullptr) {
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
    if (targetCs == nullptr) {
        static constexpr D3D_SHADER_MACRO kMacrosR11[]    = { {"USE_R11G11B10_OUT", "1"}, {nullptr, nullptr} };
        static constexpr D3D_SHADER_MACRO kMacrosRgba16[] = { {"USE_R11G11B10_OUT", "0"}, {nullptr, nullptr} };
        const D3D_SHADER_MACRO* macros = useR11G11B10 ? kMacrosR11 : kMacrosRgba16;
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
    uint32_t                   renderWidth,
    uint32_t                   renderHeight,
    float                      nearPlane,
    float                      farPlane,
    ID3D11UnorderedAccessView* const outUavs[4],
    bool                       useR11G11B10 = true) noexcept {
    ID3D11ComputeShader* cs = useR11G11B10 ? objs.csR11 : objs.csRgba16;
    if (cs == nullptr || objs.cb == nullptr || objs.sampLinear == nullptr) {
        return;
    }

    SavedCsState<4u, 4u, 1u, 1u> saved{};
    saved.Save(ctx);

    FsrPrepCB cb{};
    cb.internalDims[0] = renderWidth;
    cb.internalDims[1] = renderHeight;
    cb.rcpInternal[0]  = 1.0f / static_cast<float>(renderWidth);
    cb.rcpInternal[1]  = 1.0f / static_cast<float>(renderHeight);
    cb.nearPlane       = nearPlane;
    cb.farPlane        = farPlane;
    cb.hasReactive     = (reactiveSrv != nullptr) ? 1u : 0u;
    cb.depthIsRawNdc   = depthIsRawNdc ? 1u : 0u;
    UpdateDynamicConstantBuffer(ctx, objs.cb, cb);

    ID3D11ShaderResourceView* srvs[4] = { hdrSrv, depthSrv, mvSrv, reactiveSrv };
    ctx->CSSetShader(cs, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &objs.cb);
    ctx->CSSetSamplers(0u, 1u, &objs.sampLinear);
    ctx->CSSetShaderResources(0u, 4u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 4u, outUavs, nullptr);
    ctx->Dispatch((renderWidth + 7u) / 8u, (renderHeight + 7u) / 8u, 1u);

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
