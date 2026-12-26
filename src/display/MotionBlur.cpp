// SPDX-License-Identifier: MIT
#include "display/MotionBlur.h"
#include "display/D3d11Helpers.h"
#include "display/MotionVectors.h"

#include "core/Callbacks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <windows.h>
#include <d3d11_1.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

using ru::mem::SafeRelease;

// Verified engine structure offsets.
constexpr size_t kOffWorldRendererSettings      = 0x00C8ULL;
constexpr size_t kOffWorldRendererGameDeltaTime = 0x0204ULL;
constexpr size_t kOffWorldRendererRealDeltaTime = 0x0210ULL;

constexpr size_t kOffWrsMotionBlurScale         = 0x0078ULL;
constexpr size_t kOffWrsMotionBlurMax           = 0x0080ULL;
constexpr size_t kOffWrsMotionBlurMaxFrameTime  = 0x0094ULL;
constexpr size_t kOffWrsMotionBlurEnable        = 0x0106ULL;

constexpr size_t kOffViewIndex                  = 0x0560ULL;
constexpr size_t kOffViewIsCameraCut            = 0x1810ULL;
constexpr size_t kOffViewVemMotionBlurScale     = 0x324D8ULL;
constexpr size_t kOffViewVemMotionBlurMax       = 0x324DCULL;
constexpr size_t kOffViewVemRadialBlurCenter    = 0x324E4ULL;
constexpr size_t kOffViewVemRadialBlurOffset    = 0x324ECULL;
constexpr size_t kOffViewVemRadialBlurScale     = 0x324F0ULL;
constexpr size_t kOffViewVemMotionBlurEnable    = 0x324F4ULL;
constexpr size_t kOffViewVemMotionBlurCentered  = 0x324F5ULL;
constexpr size_t kOffViewVemRadialBlurEnable    = 0x324F6ULL;

constexpr uint32_t kMaxViews                    = 2u;
constexpr uint32_t kTileSize                    = 16u;
constexpr uint32_t kTileBucketCount             = 9u; // 0: Tier0 Copy, 1..4: Tier1 2/4/6/8p, 5..8: Tier2 2/4/6/8p
constexpr uint32_t kMvPassKindMotionBlur        = 3u;
constexpr float    kReferenceShutterTime        = 1.0f / 30.0f;
constexpr float    kPairThresh2Frac             = 0.0021f;  // ~4 px @ 1080p, ~8 px @ 4K.
constexpr float    kPairThresh4Frac             = 0.00625f; // ~12 px @ 1080p, ~24 px @ 4K.
constexpr float    kPairThresh6Frac             = 0.0146f;  // ~28 px @ 1080p, ~56 px @ 4K.

// ---------------------------------------------------------------------------
// Embedded HLSL Shaders
// ---------------------------------------------------------------------------

constexpr char kHlslMotionBlurCommon[] = R"HLSL(
cbuffer MotionBlurCB : register(b0) {
    uint2  g_frameDims;
    uint2  g_tileDims;
    float2 g_rcpFrame;
    float2 g_velScalePx;
    float  g_maxBlurPx;
    float  g_centerBias;
    float  g_ignTimeOffset;
    uint   g_maxTiles;
    float4 g_radialParams;
    float  g_radialOffsetScaled;
    float  g_pairThresh2Px;
    float  g_pairThresh4Px;
    float  g_pairThresh6Px;
    uint   g_colorFlags;
    uint3  g_padColor;
};

float ClampDepth(float d) {
    return (d > 0.001f && d < 1024.0f) ? d : 1024.0f;
}
)HLSL";

constexpr char kHlslMotionBlurTileMinMaxCs[] = R"HLSL(
Texture2D<float2>             g_mvTex           : register(t0);
Texture2D<float>              g_linearDepthTex  : register(t1);
RWTexture2D<float2>           g_tileMaxOut      : register(u0);
RWTexture2D<float4>           g_tileBoundsOut   : register(u1);
RWTexture2D<float4>           g_halfVelDepthOut : register(u2);
SamplerState                  g_ptClamp         : register(s0);

#ifndef MV_RES_MODE
#define MV_RES_MODE 0
#endif

float2 ClampVelPx(float2 vPx) {
    float lenSq = dot(vPx, vPx);
    float maxSq = g_maxBlurPx * g_maxBlurPx;
    if (lenSq > maxSq) {
        vPx *= (g_maxBlurPx * rsqrt(lenSq));
    }
    return vPx;
}

float2 EvalClampedVelPxFromMv(float2 mv, float2 uv) {
    if (!all(isfinite(mv))) {
        mv = float2(0.0f, 0.0f);
    }
    float2 vPx = mv * g_velScalePx;
#if RADIAL_BLUR
    float2 d    = g_radialParams.xy - uv;
    float2 rMag = saturate(abs(d) * g_radialParams.zw + g_radialOffsetScaled);
    float2 rVel = sign(d) * rMag * float2(g_frameDims);
    vPx += rVel;
#endif
    return ClampVelPx(vPx);
}

float2 EvalClampedVelPx(uint2 c) {
    float2 uv = (float2(c) + 0.5f) * g_rcpFrame;
    return EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, uv, 0.0f), uv);
}

groupshared float2 gs_maxVel[64];
groupshared float4 gs_bounds[64];

[numthreads(8, 8, 1)]
void CS_TileMinMax(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    if (gid.x >= g_tileDims.x || gid.y >= g_tileDims.y) {
        return;
    }

    uint2  basePx = gid.xy * 16u + gtid.xy * 2u;
    float2 bestV;
    float2 minV;
    float2 maxV;

#if (MV_RES_MODE == 2) && !RADIAL_BLUR
    // Exact 2:1 MV/depth vs color resolution (e.g. 720p -> 1440p): all 4 pixels in
    // each 2x2 block map to the exact same MV and linear-depth texel.
    int3   halfCoord = int3(int2(gid.xy * 8u + gtid.xy), 0);
    float2 mv        = g_mvTex.Load(halfCoord);
    float  repZ      = ClampDepth(g_linearDepthTex.Load(halfCoord));
    if (!all(isfinite(mv))) {
        mv = float2(0.0f, 0.0f);
    }
    float2 repV = ClampVelPx(mv * g_velScalePx);
    if (basePx.x < g_frameDims.x && basePx.y < g_frameDims.y) {
        g_halfVelDepthOut[gid.xy * 8u + gtid.xy] = float4(repV, repZ, 0.0f);
    }
    bestV = repV;
    minV  = repV;
    maxV  = repV;
#else
#if (MV_RES_MODE == 1) && !RADIAL_BLUR
    // Exact 1:1 MV/depth vs color resolution: 3 hardware Gather ops replace 8 SampleLevels.
    // Gather layout for uv at center of 2x2 block: w=(0,0), z=(1,0), x=(0,1), y=(1,1).
    float2 uv2x2 = (float2(basePx) + 1.0f) * g_rcpFrame;
    float4 mvR   = g_mvTex.GatherRed(g_ptClamp, uv2x2);
    float4 mvG   = g_mvTex.GatherGreen(g_ptClamp, uv2x2);
    float4 z4    = g_linearDepthTex.GatherRed(g_ptClamp, uv2x2);

    float2 mv00  = float2(mvR.w, mvG.w);
    float2 mv10  = float2(mvR.z, mvG.z);
    float2 mv01  = float2(mvR.x, mvG.x);
    float2 mv11  = float2(mvR.y, mvG.y);

    float2 v00   = ClampVelPx((all(isfinite(mv00)) ? mv00 : float2(0.0f, 0.0f)) * g_velScalePx);
    float2 v10   = ClampVelPx((all(isfinite(mv10)) ? mv10 : float2(0.0f, 0.0f)) * g_velScalePx);
    float2 v01   = ClampVelPx((all(isfinite(mv01)) ? mv01 : float2(0.0f, 0.0f)) * g_velScalePx);
    float2 v11   = ClampVelPx((all(isfinite(mv11)) ? mv11 : float2(0.0f, 0.0f)) * g_velScalePx);

    float z00 = ClampDepth(z4.w);
    float z10 = ClampDepth(z4.z);
    float z01 = ClampDepth(z4.x);
    float z11 = ClampDepth(z4.y);
#else
    uint2 maxPx  = g_frameDims - 1u;
    uint2 c00    = min(basePx + uint2(0u, 0u), maxPx);
    uint2 c10    = min(basePx + uint2(1u, 0u), maxPx);
    uint2 c01    = min(basePx + uint2(0u, 1u), maxPx);
    uint2 c11    = min(basePx + uint2(1u, 1u), maxPx);

    float2 v00 = EvalClampedVelPx(c00);
    float2 v10 = EvalClampedVelPx(c10);
    float2 v01 = EvalClampedVelPx(c01);
    float2 v11 = EvalClampedVelPx(c11);

    float z00 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c00) + 0.5f) * g_rcpFrame, 0.0f));
    float z10 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c10) + 0.5f) * g_rcpFrame, 0.0f));
    float z01 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c01) + 0.5f) * g_rcpFrame, 0.0f));
    float z11 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c11) + 0.5f) * g_rcpFrame, 0.0f));
#endif

    float  repZ = z00;
    float2 repV = v00;
    if (z10 < repZ) { repZ = z10; repV = v10; }
    if (z01 < repZ) { repZ = z01; repV = v01; }
    if (z11 < repZ) { repZ = z11; repV = v11; }

    if (basePx.x < g_frameDims.x && basePx.y < g_frameDims.y) {
        g_halfVelDepthOut[gid.xy * 8u + gtid.xy] = float4(repV, repZ, 0.0f);
    }

    bestV = v00;
    float bestL = dot(v00, v00);
    float l10   = dot(v10, v10);
    if (l10 > bestL) { bestV = v10; bestL = l10; }
    float l01   = dot(v01, v01);
    if (l01 > bestL) { bestV = v01; bestL = l01; }
    float l11   = dot(v11, v11);
    if (l11 > bestL) { bestV = v11; }

    minV = min(min(v00, v10), min(v01, v11));
    maxV = max(max(v00, v10), max(v01, v11));
#endif

    uint tid = gtid.y * 8u + gtid.x;
    gs_maxVel[tid] = bestV;
    gs_bounds[tid] = float4(minV, maxV);
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 32u; stride > 0u; stride >>= 1u) {
        if (tid < stride) {
            float2 a = gs_maxVel[tid];
            float2 b = gs_maxVel[tid + stride];
            if (dot(b, b) > dot(a, a)) {
                gs_maxVel[tid] = b;
            }
            float4 b0 = gs_bounds[tid];
            float4 b1 = gs_bounds[tid + stride];
            gs_bounds[tid] = float4(min(b0.xy, b1.xy), max(b0.zw, b1.zw));
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0u) {
        g_tileMaxOut[gid.xy]    = gs_maxVel[0];
        g_tileBoundsOut[gid.xy] = gs_bounds[0];
    }
}
)HLSL";

constexpr char kHlslMotionBlurScatter[] = R"HLSL(
Texture2D<float2> g_tileMaxTex : register(t0);

struct ScatterOut {
    float4 svPos : SV_Position;
    float2 vel   : TEXCOORD0;
};

ScatterOut VS_VelocityScatter(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    ScatterOut o;
    uint tx = iid % g_tileDims.x;
    uint ty = iid / g_tileDims.x;
    float2 v = g_tileMaxTex.Load(int3(tx, ty, 0));
    float lenSq = dot(v, v);
    if (lenSq < 0.25f) {
        o.svPos = float4(0.0f, 0.0f, 0.0f, 0.0f);
        o.vel   = float2(0.0f, 0.0f);
        return o;
    }

    float speed = sqrt(lenSq);
    float2 dir  = v / speed;
    float2 perp = float2(-dir.y, dir.x);

    float sx = ((vid & 1u) != 0u) ? 1.0f : -1.0f;
    float sy = ((vid & 2u) != 0u) ? 1.0f : -1.0f;

    // Conservative half-extents: half blur span + 1 full tile along motion axis,
    // and 1 full tile orthogonal for diagonal rotation and tile-lookup jitter.
    float extAlong = 0.5f * speed + 16.0f;
    float extPerp  = 16.0f;

    float2 centerPx = (float2(tx, ty) + 0.5f) * 16.0f - g_centerBias * v;
    float2 cornerPx = centerPx + dir * (sx * extAlong) + perp * (sy * extPerp);

    float2 tileGridPx = float2(g_tileDims) * 16.0f;
    float2 uv         = cornerPx / tileGridPx;
    float2 ndc        = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

    // Encode smaller depth for faster velocities so hardware LESS depth keeps
    // the exact largest-magnitude vector without component-wise angle corruption.
    float z = saturate(1.0f - speed / max(g_maxBlurPx, 1.0f));
    o.svPos = float4(ndc, z, 1.0f);
    o.vel   = v;
    return o;
}

float2 PS_VelocityScatter(ScatterOut input) : SV_Target0 {
    return input.vel;
}
)HLSL";

constexpr char kHlslMotionBlurTileClassifyCs[] = R"HLSL(
Texture2D<float2> g_scatterMaxTex : register(t0);
Texture2D<float4> g_tileBoundsTex : register(t1);
RWBuffer<uint>    g_tileListOut   : register(u0);
RWBuffer<uint>    g_indirectArgs  : register(u1);

bool TileIsDiscontinuous(
    int2   tc,
    int2   maxTile,
    float2 vMax,
    float  speedSq,
    float  internalThreshSq,
    float  minSpeedSq,
    float  maxSpeedUpSq) {
    int2   c     = clamp(tc, int2(0, 0), maxTile);
    float4 b     = g_tileBoundsTex.Load(int3(c, 0));
    float2 vSpan = b.zw - b.xy;
    if (dot(vSpan, vSpan) >= internalThreshSq) {
        return true;
    }
    float2 vMid  = 0.5f * (b.xy + b.zw);
    float  midSq = dot(vMid, vMid);
    if (midSq < minSpeedSq || midSq > maxSpeedUpSq) {
        return true;
    }
    // Exact algebraic equivalent of dot(vMid, vMax) < 0.88 * sqrt(midSq) * sqrt(speedSq)
    // (0.88 * 0.88 = 0.7744) with zero sqrt calls.
    float dp = dot(vMid, vMax);
    if (dp < 0.0f || (dp * dp) < (0.7744f * midSq * speedSq)) {
        return true;
    }
    return false;
}

groupshared uint gs_bucketCount[9];
groupshared uint gs_bucketBase[9];

[numthreads(8, 8, 1)]
void CS_TileClassify(uint3 dtid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx < 9u) {
        gs_bucketCount[gidx] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    bool inBounds  = (dtid.x < g_tileDims.x && dtid.y < g_tileDims.y);
    uint bucket    = 0u;
    uint localSlot = 0u;

    if (inBounds) {
        int2   tile    = int2(dtid.xy);
        int2   maxTile = int2(g_tileDims) - 1;
        float2 vMax    = g_scatterMaxTex.Load(int3(tile, 0));
        float  speedSq = dot(vMax, vMax);

        if (speedSq >= 0.25f) {
            float maxSpeed         = sqrt(speedSq);
            float internalThresh   = max(2.5f, 0.22f * maxSpeed);
            float internalThreshSq = internalThresh * internalThresh;
            float minSpeed         = max(0.25f * maxSpeed, 0.55f * maxSpeed - 2.0f);
            float minSpeedSq       = minSpeed * minSpeed;
            float maxSpeedUp       = 1.65f * maxSpeed + 3.0f;
            float maxSpeedUpSq     = maxSpeedUp * maxSpeedUp;

            bool isBoundary = false;

            // Check immediate 3x3 ring around this tile to cover local discontinuities and tile jitter.
            for (int dy = -1; dy <= 1 && !isBoundary; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (TileIsDiscontinuous(tile + int2(dx, dy), maxTile, vMax, speedSq,
                                            internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                        isBoundary = true;
                        break;
                    }
                }
            }

            // Walk the exact 2D DDA footprint of this 16x16 tile along [centerBias - 0.5, centerBias + 0.5] * vMax
            // so fast uniform background tiles whose blur rays reach a static car, pole, or crossing object take
            // Tier 2, while smooth perspective road and wall gradients stay on Tier 1.
            if (!isBoundary && maxSpeed > 16.0f) {
                float2 vTile   = vMax * (1.0f / 16.0f);
                float2 p0      = float2(tile) + (g_centerBias - 0.5f) * vTile;
                float2 p1      = p0 + vTile;
                int2   base    = int2(floor(p0));
                int2   endBase = int2(floor(p1));

                if (TileIsDiscontinuous(base,              maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                    TileIsDiscontinuous(base + int2(1, 0), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                    TileIsDiscontinuous(base + int2(0, 1), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                    TileIsDiscontinuous(base + int2(1, 1), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                    isBoundary = true;
                } else {
                    int   stepX   = (vTile.x >= 0.0f) ? 1 : -1;
                    int   stepY   = (vTile.y >= 0.0f) ? 1 : -1;
                    float tDeltaX = (abs(vTile.x) > 1e-6f) ? abs(1.0f / vTile.x) : 1e30f;
                    float tDeltaY = (abs(vTile.y) > 1e-6f) ? abs(1.0f / vTile.y) : 1e30f;
                    float nextX   = (vTile.x >= 0.0f) ? (float(base.x + 1) - p0.x) : (p0.x - float(base.x));
                    float nextY   = (vTile.y >= 0.0f) ? (float(base.y + 1) - p0.y) : (p0.y - float(base.y));
                    float tMaxX   = (abs(vTile.x) > 1e-6f) ? (nextX * tDeltaX) : 1e30f;
                    float tMaxY   = (abs(vTile.y) > 1e-6f) ? (nextY * tDeltaY) : 1e30f;
                    int   maxIter = min(abs(endBase.x - base.x) + abs(endBase.y - base.y), 40);
                    int   leadX   = (stepX > 0) ? 1 : 0;
                    int   leadY   = (stepY > 0) ? 1 : 0;

                    for (int iter = 0; iter < maxIter; ++iter) {
                        if (min(tMaxX, tMaxY) > 1.0001f) {
                            break;
                        }
                        if (tMaxX < tMaxY) {
                            base.x += stepX;
                            tMaxX  += tDeltaX;
                            if (TileIsDiscontinuous(base + int2(leadX, 0), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                                TileIsDiscontinuous(base + int2(leadX, 1), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                                isBoundary = true;
                                break;
                            }
                        } else {
                            base.y += stepY;
                            tMaxY  += tDeltaY;
                            if (TileIsDiscontinuous(base + int2(0, leadY), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                                TileIsDiscontinuous(base + int2(1, leadY), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                                isBoundary = true;
                                break;
                            }
                        }
                    }
                }
            }

            uint pairIdx = (maxSpeed <= g_pairThresh2Px) ? 0u :
                           ((maxSpeed <= g_pairThresh4Px) ? 1u :
                            ((maxSpeed <= g_pairThresh6Px) ? 2u : 3u));
            bucket = (isBoundary ? 5u : 1u) + pairIdx;
        }

        InterlockedAdd(gs_bucketCount[bucket], 1u, localSlot);
    }

    GroupMemoryBarrierWithGroupSync();

    if (gidx < 9u) {
        uint cnt  = gs_bucketCount[gidx];
        uint base = 0u;
        if (cnt > 0u) {
            InterlockedAdd(g_indirectArgs[gidx * 4u + 1u], cnt, base);
        }
        gs_bucketBase[gidx] = base;
    }

    GroupMemoryBarrierWithGroupSync();

    if (inBounds) {
        uint packed = (dtid.x & 0xFFFFu) | (dtid.y << 16u);
        g_tileListOut[bucket * g_maxTiles + gs_bucketBase[bucket] + localSlot] = packed;
    }
}
)HLSL";

constexpr char kHlslMotionBlurFilter[] = R"HLSL(
Buffer<uint>      g_tileList        : register(t0);
Texture2D<float2> g_vsScatterMaxTex : register(t1);

Texture2D<float4> g_hdrTex          : register(t0);
Texture2D<float2> g_mvTex           : register(t1);
Texture2D<float>  g_linearDepthTex  : register(t2);
Texture2D<float2> g_scatterMaxTex   : register(t3);
Texture2D<float4> g_halfVelDepthTex : register(t4);
SamplerState      g_linClamp        : register(s0);
SamplerState      g_ptClamp         : register(s1);

#ifndef PAIR_COUNT
#define PAIR_COUNT 8u
#endif
#ifndef SRGB_MODE
#define SRGB_MODE 0
#endif
#ifndef TRAILING_SHUTTER
#define TRAILING_SHUTTER 0
#endif

struct TileQuadOut {
    float4 svPos : SV_Position;
};

struct TileQuadVelOut {
    float4                 svPos : SV_Position;
    nointerpolation float2 vMax  : TEXCOORD0;
};

float2 TileQuadCornerNdc(uint tx, uint ty, uint vid) {
    float  x0 = float(tx * 16u);
    float  y0 = float(ty * 16u);
    float  x1 = float(min((tx + 1u) * 16u, g_frameDims.x));
    float  y1 = float(min((ty + 1u) * 16u, g_frameDims.y));
    float2 px = float2(((vid & 1u) != 0u) ? x1 : x0, ((vid & 2u) != 0u) ? y1 : y0);
    float2 uv = px * g_rcpFrame;
    return float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
}

TileQuadOut VS_TileQuad(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    TileQuadOut o;
    uint packed = g_tileList[iid];
    uint tx     = packed & 0xFFFFu;
    uint ty     = packed >> 16u;
    o.svPos     = float4(TileQuadCornerNdc(tx, ty, vid), 0.0f, 1.0f);
    return o;
}

TileQuadVelOut VS_TileQuadVel(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    TileQuadVelOut o;
    uint packed = g_tileList[iid];
    uint tx     = packed & 0xFFFFu;
    uint ty     = packed >> 16u;
    o.svPos     = float4(TileQuadCornerNdc(tx, ty, vid), 0.0f, 1.0f);
    o.vMax      = g_vsScatterMaxTex.Load(int3(tx, ty, 0));
    return o;
}

float3 SanitizeHdr(float3 c) {
    return min(max(c, float3(0.0f, 0.0f, 0.0f)), float3(65504.0f, 65504.0f, 65504.0f));
}

float3 SrgbToLinear(float3 c) {
    c = saturate(c);
    return c * (c * (c * 0.305306011f + 0.682171111f) + 0.012522878f);
}

float3 LinearToSrgb(float3 c) {
    c = max(c, 0.0f);
    float3 s1 = sqrt(c);
    float3 s2 = sqrt(s1);
    float3 s3 = sqrt(s2);
    return saturate(0.662002687f * s1 + 0.684122060f * s2 - 0.323583601f * s3 - 0.0225411470f * c);
}

float3 ReadColor(float3 c) {
    c = SanitizeHdr(c);
#if SRGB_MODE
    return ((g_colorFlags & 1u) != 0u) ? SrgbToLinear(c) : c;
#else
    return c;
#endif
}

float3 WriteColor(float3 c) {
#if SRGB_MODE
    return ((g_colorFlags & 2u) != 0u) ? LinearToSrgb(c) : c;
#else
    return c;
#endif
}

float InterleavedGradientNoise(float2 posPx) {
    return frac(52.9829189f * frac(dot(posPx, float2(0.06711056f, 0.00583715f))));
}

float2 EvalClampedVelPxFromMv(float2 mv, float2 uv) {
    if (!all(isfinite(mv))) {
        mv = float2(0.0f, 0.0f);
    }
    float2 vPx = mv * g_velScalePx;
#if RADIAL_BLUR
    float2 d    = g_radialParams.xy - uv;
    float2 rMag = saturate(abs(d) * g_radialParams.zw + g_radialOffsetScaled);
    vPx += sign(d) * rMag * float2(g_frameDims);
#endif
    float lenSq = dot(vPx, vPx);
    float maxSq = g_maxBlurPx * g_maxBlurPx;
    if (lenSq > maxSq) {
        vPx *= (g_maxBlurPx * rsqrt(lenSq));
    }
    return vPx;
}

float SoftDepthCompare(float zFront, float zBack, float invSoftZ) {
    return saturate(1.0f - (zFront - zBack) * invSoftZ);
}

float VelocityReachAlongDir(float2 v, float2 stepDir, bool trailing) {
    float proj = dot(v, stepDir);
    return trailing ? max(proj, 0.0f) : (0.5f * abs(proj));
}

float3 EvalBoundaryPair(
    float2 uv,
    float3 cCenter,
    float  zCenter,
    float  invSoftZ,
    float2 stepVec,
    float  stepLen,
    float2 stepDir,
    float  reachC,
    bool   trailing,
    float  t) {
    float  uPos   = g_centerBias + 0.5f * t;
    float  uNeg   = g_centerBias - 0.5f * t;
    float  dPxPos = abs(uPos) * stepLen;
    float  dPxNeg = abs(uNeg) * stepLen;

    float2 rawUvPos = uv + (uPos * stepVec) * g_rcpFrame;
    float2 rawUvNeg = uv + (uNeg * stepVec) * g_rcpFrame;
    bool   inPos    = all(rawUvPos >= 0.0f) && all(rawUvPos <= 1.0f);
    bool   inNeg    = all(rawUvNeg >= 0.0f) && all(rawUvNeg <= 1.0f);
    float2 uvPos    = saturate(rawUvPos);
    float2 uvNeg    = saturate(rawUvNeg);

    float3 cPos  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, uvPos, 0.0f).rgb);
    float3 cNeg  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, uvNeg, 0.0f).rgb);
    float3 vzPos = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvPos, 0.0f).xyz;
    float3 vzNeg = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvNeg, 0.0f).xyz;
    float2 vPos  = vzPos.xy;
    float  zPos  = vzPos.z;
    float2 vNeg  = vzNeg.xy;
    float  zNeg  = vzNeg.z;

    float reachPos = VelocityReachAlongDir(vPos, stepDir, trailing);
    float fgPos    = SoftDepthCompare(zPos, zCenter, invSoftZ);
    float bgPos    = SoftDepthCompare(zCenter, zPos, invSoftZ);
    float covPosS  = saturate((reachPos - dPxPos) + 0.5f);
    float covPosC  = saturate((reachC   - dPxPos) + 0.5f);
    float wPos     = inPos ? saturate(max(fgPos * covPosS, bgPos * covPosC)) : 0.0f;

    float reachNeg = VelocityReachAlongDir(vNeg, stepDir, trailing);
    float fgNeg    = SoftDepthCompare(zNeg, zCenter, invSoftZ);
    float bgNeg    = SoftDepthCompare(zCenter, zNeg, invSoftZ);
    float covNegS  = saturate((reachNeg - dPxNeg) + 0.5f);
    float covNegC  = saturate((reachC   - dPxNeg) + 0.5f);
    float wNeg     = inNeg ? saturate(max(fgNeg * covNegS, bgNeg * covNegC)) : 0.0f;

    // Mirror opposite valid background sample when a moving background sample is occluded by
    // a closer non-blurring silhouette or goes off-screen, otherwise fill with cCenter.
    bool   posOccludedBg = (!inPos || bgPos < 0.5f) && (wPos < 0.5f) && (covPosC > 0.5f);
    bool   negOccludedBg = (!inNeg || bgNeg < 0.5f) && (wNeg < 0.5f) && (covNegC > 0.5f);
    float3 fillPos       = (posOccludedBg && inNeg && wNeg > 0.5f && bgNeg > 0.5f) ? cNeg : cCenter;
    float3 fillNeg       = (negOccludedBg && inPos && wPos > 0.5f && bgPos > 0.5f) ? cPos : cCenter;

    return lerp(fillPos, cPos, wPos) + lerp(fillNeg, cNeg, wNeg);
}

// Specialized symmetric centered-shutter pair (centerBias == 0, dPxPos == dPxNeg).
float3 EvalBoundaryPairCentered(
    float2 uv,
    float3 cCenter,
    float  zCenter,
    float  invSoftZ,
    float2 halfStepUv,
    float  halfStepLen,
    float2 halfStepDir,
    float  reachC,
    float  t) {
    float  dPx      = t * halfStepLen;
    float2 offUv    = t * halfStepUv;
    float2 rawUvPos = uv + offUv;
    float2 rawUvNeg = uv - offUv;
    bool   inPos    = all(rawUvPos >= 0.0f) && all(rawUvPos <= 1.0f);
    bool   inNeg    = all(rawUvNeg >= 0.0f) && all(rawUvNeg <= 1.0f);
    float2 uvPos    = saturate(rawUvPos);
    float2 uvNeg    = saturate(rawUvNeg);

    float3 cPos  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, uvPos, 0.0f).rgb);
    float3 cNeg  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, uvNeg, 0.0f).rgb);
    float3 vzPos = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvPos, 0.0f).xyz;
    float3 vzNeg = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvNeg, 0.0f).xyz;
    float2 vPos  = vzPos.xy;
    float  zPos  = vzPos.z;
    float2 vNeg  = vzNeg.xy;
    float  zNeg  = vzNeg.z;

    float covC     = saturate((reachC - dPx) + 0.5f);
    float reachPos = abs(dot(vPos, halfStepDir));
    float fgPos    = SoftDepthCompare(zPos, zCenter, invSoftZ);
    float bgPos    = SoftDepthCompare(zCenter, zPos, invSoftZ);
    float covPosS  = saturate((reachPos - dPx) + 0.5f);
    float wPos     = inPos ? saturate(max(fgPos * covPosS, bgPos * covC)) : 0.0f;

    float reachNeg = abs(dot(vNeg, halfStepDir));
    float fgNeg    = SoftDepthCompare(zNeg, zCenter, invSoftZ);
    float bgNeg    = SoftDepthCompare(zCenter, zNeg, invSoftZ);
    float covNegS  = saturate((reachNeg - dPx) + 0.5f);
    float wNeg     = inNeg ? saturate(max(fgNeg * covNegS, bgNeg * covC)) : 0.0f;

    bool   posOccludedBg = (!inPos || bgPos < 0.5f) && (wPos < 0.5f) && (covC > 0.5f);
    bool   negOccludedBg = (!inNeg || bgNeg < 0.5f) && (wNeg < 0.5f) && (covC > 0.5f);
    float3 fillPos       = (posOccludedBg && inNeg && wNeg > 0.5f && bgNeg > 0.5f) ? cNeg : cCenter;
    float3 fillNeg       = (negOccludedBg && inPos && wPos > 0.5f && bgPos > 0.5f) ? cPos : cCenter;

    return lerp(fillPos, cPos, wPos) + lerp(fillNeg, cNeg, wNeg);
}

// Tier 0: Static tile passthrough (single HDR load, minimal registers).
float4 PS_Tier0_Copy(TileQuadOut input) : SV_Target0 {
    float4 c = g_hdrTex.Load(int3(int2(input.svPos.xy), 0));
#if SRGB_MODE
    uint cf = g_colorFlags & 3u;
    if (cf == 0u || cf == 3u) {
        return c;
    }
    return float4(WriteColor(ReadColor(c.rgb)), c.a);
#else
    return c;
#endif
}

// Tier 1: Uniform motion fast path (color-only unrolled gather, zero depth/neighbor MV reads).
float4 PS_Tier1_Uniform(TileQuadOut input) : SV_Target0 {
    int2   px   = int2(input.svPos.xy);
    float4 hdrC = g_hdrTex.Load(int3(px, 0));
    float2 uv   = input.svPos.xy * g_rcpFrame;
    float2 vC   = EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, uv, 0.0f), uv);
    if (dot(vC, vC) < 0.25f) {
#if SRGB_MODE
        uint cf = g_colorFlags & 3u;
        return (cf == 0u || cf == 3u) ? hdrC : float4(WriteColor(ReadColor(hdrC.rgb)), hdrC.a);
#else
        return hdrC;
#endif
    }

    float  j      = frac(InterleavedGradientNoise(input.svPos.xy) + g_ignTimeOffset);
    float2 biasUv = (g_centerBias * vC) * g_rcpFrame;
    float2 halfUv = (0.5f * vC) * g_rcpFrame;
    float3 accum  = float3(0.0f, 0.0f, 0.0f);
    float  wSum   = 0.0f;

    [unroll]
    for (uint k = 0u; k < PAIR_COUNT; ++k) {
        float  t   = (float(k) + j) * (1.0f / float(PAIR_COUNT));
        float2 off = halfUv * t;
        float2 uvP = uv + biasUv + off;
        float2 uvN = uv + biasUv - off;
        float  wP  = (all(uvP >= 0.0f) && all(uvP <= 1.0f)) ? 1.0f : 0.0f;
        float  wN  = (all(uvN >= 0.0f) && all(uvN <= 1.0f)) ? 1.0f : 0.0f;
        float3 cP  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, saturate(uvP), 0.0f).rgb);
        float3 cN  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, saturate(uvN), 0.0f).rgb);
        accum += cP * wP + cN * wN;
        wSum  += wP + wN;
    }

    return float4(WriteColor((wSum > 0.5f) ? (accum / wSum) : ReadColor(hdrC.rgb)), hdrC.a);
}

// Tier 2: Boundary reconstruction (fully unrolled per pair count, Jimenez Soft-Z + Guertin dual-direction).
float4 PS_Tier2_Boundary(TileQuadVelOut input) : SV_Target0 {
    int2   px      = int2(input.svPos.xy);
    float4 hdrC    = g_hdrTex.Load(int3(px, 0));
    float3 cCenter = ReadColor(hdrC.rgb);
    float2 uv      = input.svPos.xy * g_rcpFrame;
    float2 vC      = EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, uv, 0.0f), uv);
    float  lenC    = length(vC);

    float  jTileX  = InterleavedGradientNoise(input.svPos.xy + float2(17.0f, 31.0f));
    float  jTileY  = InterleavedGradientNoise(input.svPos.xy + float2(43.0f, 11.0f));
    int2   jitTile = clamp(int2(floor((input.svPos.xy + (float2(jTileX, jTileY) - 0.5f) * 8.0f) * (1.0f / 16.0f))),
                           int2(0, 0), int2(g_tileDims) - 1);
    float2 vDom    = g_scatterMaxTex.Load(int3(jitTile, 0));
    float  lenDom  = length(vDom);
    if (lenDom < 0.5f) {
        vDom   = input.vMax;
        lenDom = length(vDom);
    }
    if (max(lenC, lenDom) < 0.5f) {
#if SRGB_MODE
        uint cf = g_colorFlags & 3u;
        return (cf == 0u || cf == 3u) ? hdrC : float4(WriteColor(cCenter), hdrC.a);
#else
        return hdrC;
#endif
    }

    float  zCenter  = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, uv, 0.0f));
    float  softZ    = clamp(0.05f * zCenter, 0.15f, 2.0f);
    float  invSoftZ = rcp(softZ);

    bool   splitDir = (lenC > 1.5f) && (lenDom > 1.5f) &&
                      (dot(vC, vDom) < 0.85f * lenC * lenDom || lenC < 0.7f * lenDom);
    float2 mainVec  = (lenC > lenDom) ? vC : vDom;
    float  mainLen  = max(length(mainVec), 1e-4f);
    float2 mainDir  = mainVec / mainLen;

    float       j        = frac(InterleavedGradientNoise(input.svPos.xy) + g_ignTimeOffset);
    float3      accum    = float3(0.0f, 0.0f, 0.0f);
    const float rcpPairs = 1.0f / float(PAIR_COUNT);

#if !TRAILING_SHUTTER
    float2 mainHalfUv  = (0.5f * mainVec) * g_rcpFrame;
    float  mainHalfLen = 0.5f * mainLen;
    float2 mainHalfDir = 0.5f * mainDir;
    float  reachCMain  = abs(dot(vC, mainHalfDir));

    if (!splitDir) {
#if PAIR_COUNT == 2u
        [unroll]
#else
        [loop]
#endif
        for (uint k = 0u; k < PAIR_COUNT; ++k) {
            accum += EvalBoundaryPairCentered(
                uv, cCenter, zCenter, invSoftZ,
                mainHalfUv, mainHalfLen, mainHalfDir, reachCMain,
                (float(k) + j) * rcpPairs);
        }
    } else {
        float  altLen     = max(lenC, 1e-4f);
        float2 altDir     = vC / altLen;
        float2 altHalfUv  = (0.5f * vC) * g_rcpFrame;
        float  altHalfLen = 0.5f * altLen;
        float2 altHalfDir = 0.5f * altDir;
        float  reachCAlt  = 0.5f * lenC;
#if PAIR_COUNT == 2u
        [unroll]
#else
        [loop]
#endif
        for (uint k = 0u; k < PAIR_COUNT; k += 2u) {
            accum += EvalBoundaryPairCentered(
                uv, cCenter, zCenter, invSoftZ,
                mainHalfUv, mainHalfLen, mainHalfDir, reachCMain,
                (float(k) + j) * rcpPairs);
            accum += EvalBoundaryPairCentered(
                uv, cCenter, zCenter, invSoftZ,
                altHalfUv, altHalfLen, altHalfDir, reachCAlt,
                (float(k + 1u) + j) * rcpPairs);
        }
    }
#else
    float  reachCMain = VelocityReachAlongDir(vC, mainDir, true);
    float2 altVec     = splitDir ? vC : mainVec;
    float  altLen     = splitDir ? max(lenC, 1e-4f) : mainLen;
    float2 altDir     = splitDir ? (vC / altLen) : mainDir;
    float  reachCAlt  = splitDir ? lenC : reachCMain;

    [loop]
    for (uint k = 0u; k < PAIR_COUNT; ++k) {
        bool  useAlt = splitDir && ((k & 1u) != 0u);
        float t      = (float(k) + j) * rcpPairs;
        accum += EvalBoundaryPair(
            uv, cCenter, zCenter, invSoftZ,
            useAlt ? altVec : mainVec,
            useAlt ? altLen : mainLen,
            useAlt ? altDir : mainDir,
            useAlt ? reachCAlt : reachCMain,
            true,
            t);
    }
#endif

    return float4(WriteColor(accum * (0.5f * rcpPairs)), hdrC.a);
}
)HLSL";

// ---------------------------------------------------------------------------
// Constant Buffer & State Structs
// ---------------------------------------------------------------------------

struct alignas(16) MotionBlurCB {
    uint32_t frameDims[2]{};
    uint32_t tileDims[2]{};
    float    rcpFrame[2]{};
    float    velScalePx[2]{};
    float    maxBlurPx          = 57.6f;
    float    centerBias         = 0.0f;
    float    ignTimeOffset      = 0.0f;
    uint32_t maxTiles           = 0u;
    float    radialParams[4]{};
    float    radialOffsetScaled = 0.0f;
    float    pairThresh2Px      = 4.0f;
    float    pairThresh4Px      = 12.0f;
    float    pairThresh6Px      = 28.0f;
    uint32_t colorFlags         = 0u;
    uint32_t padColor[3]{};
};
static_assert(sizeof(MotionBlurCB) == 96u && (sizeof(MotionBlurCB) % 16u == 0u), "MotionBlurCB layout mismatch");

struct ShaderAssets {
    ID3D11Device*            dev                = nullptr;
    ID3D11ComputeShader*     csTileMinMax[4]{}; // 0: rad0/m0, 1: rad1/m0, 2: rad0/m1 (1:1 Gather), 3: rad0/m2 (2:1 Load)
    ID3D11VertexShader*      vsScatter          = nullptr;
    ID3D11PixelShader*       psScatter          = nullptr;
    ID3D11ComputeShader*     csTileClassify     = nullptr;
    ID3D11VertexShader*      vsTileQuad         = nullptr;
    ID3D11VertexShader*      vsTileQuadVel      = nullptr;
    ID3D11PixelShader*       psTier0Copy[2]{};  // [srgb 0/1]
    ID3D11PixelShader*       psTier1[4][2][2]{};    // [pairIdx 0..3][rad 0/1][srgb 0/1]
    ID3D11PixelShader*       psTier2[4][2][2][2]{}; // [pairIdx 0..3][rad 0/1][srgb 0/1][trailing 0/1]
    ID3D11Buffer*            cbParams           = nullptr;
    ID3D11Buffer*            tileArgsInitBuf    = nullptr;
    ID3D11SamplerState*      sampLinearClamp    = nullptr;
    ID3D11SamplerState*      sampPointClamp     = nullptr;
    ID3D11RasterizerState*   rsCullNone         = nullptr;
    ID3D11DepthStencilState* dssDisabled        = nullptr;
    ID3D11DepthStencilState* dssScatterLess     = nullptr;
    ID3D11BlendState*        bsOpaque           = nullptr;
    bool                     compiled           = false;
};

struct PerViewResources {
    ID3D11Device*             dev               = nullptr;
    uint32_t                  width             = 0u;
    uint32_t                  height            = 0u;
    uint32_t                  tileW             = 0u;
    uint32_t                  tileH             = 0u;

    ID3D11Texture2D*          tileMaxTex        = nullptr;
    ID3D11UnorderedAccessView* tileMaxUav       = nullptr;
    ID3D11ShaderResourceView* tileMaxSrv        = nullptr;

    ID3D11Texture2D*          tileBoundsTex     = nullptr;
    ID3D11UnorderedAccessView* tileBoundsUav    = nullptr;
    ID3D11ShaderResourceView* tileBoundsSrv     = nullptr;

    ID3D11Texture2D*          halfVelDepthTex   = nullptr;
    ID3D11UnorderedAccessView* halfVelDepthUav  = nullptr;
    ID3D11ShaderResourceView* halfVelDepthSrv   = nullptr;

    ID3D11Texture2D*          scatterMaxTex     = nullptr;
    ID3D11RenderTargetView*   scatterMaxRtv     = nullptr;
    ID3D11ShaderResourceView* scatterMaxSrv     = nullptr;

    ID3D11Texture2D*          scatterDepthTex   = nullptr;
    ID3D11DepthStencilView*   scatterDepthDsv   = nullptr;

    ID3D11Buffer*             tileListBuf       = nullptr;
    ID3D11UnorderedAccessView* tileListUav      = nullptr;
    ID3D11ShaderResourceView* tileListSrv[kTileBucketCount]{};

    ID3D11Buffer*             tileArgsBuf       = nullptr;
    ID3D11UnorderedAccessView* tileArgsUav      = nullptr;

    struct PendingMotionBlur {
        bool                      valid           = false;
        bool                      useRadial       = false;
        float                     velScaleUv      = 0.0f;
        float                     maxBlurUv       = 0.0f;
        float                     centerBias      = 0.0f;
        float                     radialCenter[2] = { 0.5f, 0.5f };
        float                     radialOffset    = 0.3f;
        float                     radialScale     = 0.1f;
        ID3D11ShaderResourceView* mvSrv           = nullptr;
        ID3D11ShaderResourceView* linearDepthSrv  = nullptr;
    } pending{};

    bool                      hasFrozenParams       = false;
    struct MotionBlurFrameParams {
        float   realDt          = 0.0f;
        float   wrsScale        = 0.1f;
        float   vemScale        = 1.0f;
        float   maxBlurUv       = 0.03f;
        uint8_t vemCentered     = 1u;
        uint8_t useRadial       = 0u;
        float   radialCenter[2] = { 0.5f, 0.5f };
        float   radialOffset    = 0.3f;
        float   radialScale     = 0.1f;
    } frozenParams{};
};

using MotionBlurFrameParams = PerViewResources::MotionBlurFrameParams;

struct RuntimeState {
    SRWLOCK          lock = SRWLOCK_INIT;
    ShaderAssets     shaders{};
    PerViewResources views[kMaxViews]{};
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<RuntimeState>>);
ru::NoDestruct<RuntimeState> g_mb{};
ru::seh::FaultSite           g_mbFault{"MotionBlur::MemoryAccess"};

std::atomic<bool> g_installed{false};
std::atomic<bool> g_shuttingDown{false};
std::atomic<bool> g_precompileStarted{false};
std::atomic<bool> g_loggedFirstDraw{false};
SRWLOCK                   g_pmMbLock = SRWLOCK_INIT;
PhotoModeMotionBlurParams g_pmMbParams{};

// ---------------------------------------------------------------------------
// Shader Precompilation & Resource Lifecycle
// ---------------------------------------------------------------------------

constexpr D3D_SHADER_MACRO kMacrosTileM0R0[] = { {"RADIAL_BLUR", "0"}, {"MV_RES_MODE", "0"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTileM0R1[] = { {"RADIAL_BLUR", "1"}, {"MV_RES_MODE", "0"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTileM1R0[] = { {"RADIAL_BLUR", "0"}, {"MV_RES_MODE", "1"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTileM2R0[] = { {"RADIAL_BLUR", "0"}, {"MV_RES_MODE", "2"}, {nullptr, nullptr} };
constexpr const D3D_SHADER_MACRO* kTileMinMaxMacros[4] = {
    kMacrosTileM0R0, kMacrosTileM0R1, kMacrosTileM1R0, kMacrosTileM2R0
};
constexpr const char* kTileMinMaxNames[4] = {
    "MB_TileMinMax_R0_M0", "MB_TileMinMax_R1_M0", "MB_TileMinMax_R0_M1", "MB_TileMinMax_R0_M2"
};
constexpr D3D_SHADER_MACRO kMacrosTier0S0[] = { {"RADIAL_BLUR", "0"}, {"SRGB_MODE", "0"}, {"TRAILING_SHUTTER", "0"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTier0S1[] = { {"RADIAL_BLUR", "0"}, {"SRGB_MODE", "1"}, {"TRAILING_SHUTTER", "0"}, {nullptr, nullptr} };

constexpr const char* kPairCountStrs[4] = { "2u", "4u", "6u", "8u" };
constexpr const char* kTier1Names[4][2][2] = {
    { { "MB_Tier1_P2_R0_S0", "MB_Tier1_P2_R0_S1" }, { "MB_Tier1_P2_R1_S0", "MB_Tier1_P2_R1_S1" } },
    { { "MB_Tier1_P4_R0_S0", "MB_Tier1_P4_R0_S1" }, { "MB_Tier1_P4_R1_S0", "MB_Tier1_P4_R1_S1" } },
    { { "MB_Tier1_P6_R0_S0", "MB_Tier1_P6_R0_S1" }, { "MB_Tier1_P6_R1_S0", "MB_Tier1_P6_R1_S1" } },
    { { "MB_Tier1_P8_R0_S0", "MB_Tier1_P8_R0_S1" }, { "MB_Tier1_P8_R1_S0", "MB_Tier1_P8_R1_S1" } },
};
constexpr const char* kTier2Names[4][2][2][2] = {
    {
        { { "MB_Tier2_P2_R0_S0_T0", "MB_Tier2_P2_R0_S0_T1" }, { "MB_Tier2_P2_R0_S1_T0", "MB_Tier2_P2_R0_S1_T1" } },
        { { "MB_Tier2_P2_R1_S0_T0", "MB_Tier2_P2_R1_S0_T1" }, { "MB_Tier2_P2_R1_S1_T0", "MB_Tier2_P2_R1_S1_T1" } },
    },
    {
        { { "MB_Tier2_P4_R0_S0_T0", "MB_Tier2_P4_R0_S0_T1" }, { "MB_Tier2_P4_R0_S1_T0", "MB_Tier2_P4_R0_S1_T1" } },
        { { "MB_Tier2_P4_R1_S0_T0", "MB_Tier2_P4_R1_S0_T1" }, { "MB_Tier2_P4_R1_S1_T0", "MB_Tier2_P4_R1_S1_T1" } },
    },
    {
        { { "MB_Tier2_P6_R0_S0_T0", "MB_Tier2_P6_R0_S0_T1" }, { "MB_Tier2_P6_R0_S1_T0", "MB_Tier2_P6_R0_S1_T1" } },
        { { "MB_Tier2_P6_R1_S0_T0", "MB_Tier2_P6_R1_S0_T1" }, { "MB_Tier2_P6_R1_S1_T0", "MB_Tier2_P6_R1_S1_T1" } },
    },
    {
        { { "MB_Tier2_P8_R0_S0_T0", "MB_Tier2_P8_R0_S0_T1" }, { "MB_Tier2_P8_R0_S1_T0", "MB_Tier2_P8_R0_S1_T1" } },
        { { "MB_Tier2_P8_R1_S0_T0", "MB_Tier2_P8_R1_S0_T1" }, { "MB_Tier2_P8_R1_S1_T0", "MB_Tier2_P8_R1_S1_T1" } },
    },
};

void FillFilterMacros(size_t pairIdx, size_t radIdx, size_t srgbIdx, size_t trailIdx, D3D_SHADER_MACRO out[5]) noexcept {
    out[0] = { "RADIAL_BLUR",      radIdx   ? "1" : "0" };
    out[1] = { "PAIR_COUNT",       kPairCountStrs[pairIdx] };
    out[2] = { "SRGB_MODE",        srgbIdx  ? "1" : "0" };
    out[3] = { "TRAILING_SHUTTER", trailIdx ? "1" : "0" };
    out[4] = { nullptr, nullptr };
}

void StartAsyncShaderPrecompile() noexcept {
    bool expected = false;
    if (!g_precompileStarted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    auto pre = [](const char* src, size_t len, const char* name, const char* ep,
                  const char* tgt, const D3D_SHADER_MACRO* defs, bool high) noexcept {
        PrecompileHlslShaderWithPrefixAsync(
            "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
            src, len, name, ep, tgt, defs, kD3dCompileOptLevel3, high);
    };

    pre(kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u, kTileMinMaxNames[0], "CS_TileMinMax", "cs_5_0", kTileMinMaxMacros[0], true);
    pre(kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u, kTileMinMaxNames[2], "CS_TileMinMax", "cs_5_0", kTileMinMaxMacros[2], true);
    pre(kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u, kTileMinMaxNames[3], "CS_TileMinMax", "cs_5_0", kTileMinMaxMacros[3], true);
    pre(kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u, "MB_ScatterVS", "VS_VelocityScatter", "vs_5_0", nullptr, true);
    pre(kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u, "MB_ScatterPS", "PS_VelocityScatter", "ps_5_0", nullptr, true);
    pre(kHlslMotionBlurTileClassifyCs, sizeof(kHlslMotionBlurTileClassifyCs) - 1u, "MB_TileClassify", "CS_TileClassify", "cs_5_0", nullptr, true);
    pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVS", "VS_TileQuad", "vs_5_0", kMacrosTier0S0, true);
    pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVelVS", "VS_TileQuadVel", "vs_5_0", kMacrosTier0S0, true);
    pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_Tier0_Copy_S0", "PS_Tier0_Copy", "ps_5_0", kMacrosTier0S0, true);

    D3D_SHADER_MACRO defs[5]{};
    for (size_t p = 0u; p < 4u; ++p) {
        FillFilterMacros(p, 0u, 0u, 0u, defs);
        pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, kTier1Names[p][0][0], "PS_Tier1_Uniform", "ps_5_0", defs, true);
        pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, kTier2Names[p][0][0][0], "PS_Tier2_Boundary", "ps_5_0", defs, true);
    }
}

void ReleaseShaderAssetsLocked(ShaderAssets& s) noexcept {
    for (auto*& cs : s.csTileMinMax) SafeRelease(cs);
    SafeRelease(s.vsScatter);
    SafeRelease(s.psScatter);
    SafeRelease(s.csTileClassify);
    SafeRelease(s.vsTileQuad);
    SafeRelease(s.vsTileQuadVel);
    for (auto*& ps : s.psTier0Copy) SafeRelease(ps);
    for (size_t p = 0u; p < 4u; ++p) {
        for (size_t r = 0u; r < 2u; ++r) {
            for (size_t sr = 0u; sr < 2u; ++sr) {
                SafeRelease(s.psTier1[p][r][sr]);
                for (size_t tr = 0u; tr < 2u; ++tr) {
                    SafeRelease(s.psTier2[p][r][sr][tr]);
                }
            }
        }
    }
    SafeRelease(s.cbParams);
    SafeRelease(s.tileArgsInitBuf);
    SafeRelease(s.sampLinearClamp);
    SafeRelease(s.sampPointClamp);
    SafeRelease(s.rsCullNone);
    SafeRelease(s.dssDisabled);
    SafeRelease(s.dssScatterLess);
    SafeRelease(s.bsOpaque);
    SafeRelease(s.dev);
    s.compiled = false;
}

void ReleasePendingMotionBlurLocked(PerViewResources& v) noexcept {
    SafeRelease(v.pending.mvSrv);
    SafeRelease(v.pending.linearDepthSrv);
    v.pending.valid = false;
}

void ReleaseViewResourcesLocked(PerViewResources& v, bool clearFrozen = true, bool clearPending = true) noexcept {
    SafeRelease(v.tileMaxSrv);
    SafeRelease(v.tileMaxUav);
    SafeRelease(v.tileMaxTex);
    SafeRelease(v.tileBoundsSrv);
    SafeRelease(v.tileBoundsUav);
    SafeRelease(v.tileBoundsTex);
    SafeRelease(v.halfVelDepthSrv);
    SafeRelease(v.halfVelDepthUav);
    SafeRelease(v.halfVelDepthTex);
    SafeRelease(v.scatterMaxSrv);
    SafeRelease(v.scatterMaxRtv);
    SafeRelease(v.scatterMaxTex);
    SafeRelease(v.scatterDepthDsv);
    SafeRelease(v.scatterDepthTex);
    for (auto*& srv : v.tileListSrv) SafeRelease(srv);
    SafeRelease(v.tileListUav);
    SafeRelease(v.tileListBuf);
    SafeRelease(v.tileArgsUav);
    SafeRelease(v.tileArgsBuf);
    SafeRelease(v.dev);
    v.width  = 0u;
    v.height = 0u;
    v.tileW  = 0u;
    v.tileH  = 0u;
    if (clearFrozen) {
        v.hasFrozenParams = false;
    }
    if (clearPending) {
        ReleasePendingMotionBlurLocked(v);
    }
}

bool EnsureVariantShadersLocked(
    ID3D11Device* dev,
    ShaderAssets& s,
    size_t        tileCsIdx,
    size_t        radIdx,
    size_t        srgbIdx,
    size_t        trailIdx) noexcept {
    if (s.csTileMinMax[tileCsIdx] == nullptr) {
        if (!CompileAndCreateComputeShaderWithPrefix(
                dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u,
                kTileMinMaxNames[tileCsIdx], "CS_TileMinMax", s.csTileMinMax[tileCsIdx], kTileMinMaxMacros[tileCsIdx])) {
            return false;
        }
    }
    if (s.psTier0Copy[srgbIdx] == nullptr) {
        if (!CompileAndCreatePixelShaderWithPrefix(
                dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u,
                srgbIdx ? "MB_Tier0_Copy_S1" : "MB_Tier0_Copy_S0", "PS_Tier0_Copy",
                s.psTier0Copy[srgbIdx], srgbIdx ? kMacrosTier0S1 : kMacrosTier0S0)) {
            return false;
        }
    }
    D3D_SHADER_MACRO defs[5]{};
    for (size_t p = 0u; p < 4u; ++p) {
        if (s.psTier1[p][radIdx][srgbIdx] == nullptr) {
            FillFilterMacros(p, radIdx, srgbIdx, 0u, defs);
            if (!CompileAndCreatePixelShaderWithPrefix(
                    dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                    kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u,
                    kTier1Names[p][radIdx][srgbIdx], "PS_Tier1_Uniform",
                    s.psTier1[p][radIdx][srgbIdx], defs)) {
                return false;
            }
        }
        if (s.psTier2[p][radIdx][srgbIdx][trailIdx] == nullptr) {
            FillFilterMacros(p, radIdx, srgbIdx, trailIdx, defs);
            if (!CompileAndCreatePixelShaderWithPrefix(
                    dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                    kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u,
                    kTier2Names[p][radIdx][srgbIdx][trailIdx], "PS_Tier2_Boundary",
                    s.psTier2[p][radIdx][srgbIdx][trailIdx], defs)) {
                return false;
            }
        }
    }
    return true;
}

bool EnsureShadersReadyLocked(
    ID3D11Device* dev,
    ShaderAssets& s,
    size_t        tileCsIdx,
    size_t        radIdx,
    size_t        srgbIdx,
    size_t        trailIdx) noexcept {
    if (s.compiled && s.dev == dev) {
        return EnsureVariantShadersLocked(dev, s, tileCsIdx, radIdx, srgbIdx, trailIdx);
    }

    ReleaseShaderAssetsLocked(s);
    if (dev == nullptr) {
        return false;
    }

    auto cs = [&](const char* src, size_t len, const char* name, const char* ep,
                  const D3D_SHADER_MACRO* defs, ID3D11ComputeShader*& out) noexcept {
        return CompileAndCreateComputeShaderWithPrefix(
            dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
            src, len, name, ep, out, defs);
    };
    auto vs = [&](const char* src, size_t len, const char* name, const char* ep,
                  const D3D_SHADER_MACRO* defs, ID3D11VertexShader*& out) noexcept {
        return CompileAndCreateVertexShaderWithPrefix(
            dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
            src, len, name, ep, out, nullptr, defs);
    };

    bool ok = true;
    ok = ok && vs(kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u, "MB_ScatterVS", "VS_VelocityScatter", nullptr, s.vsScatter);
    ok = ok && CompileAndCreatePixelShaderWithPrefix(
        dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
        kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u,
        "MB_ScatterPS", "PS_VelocityScatter", s.psScatter, nullptr);
    ok = ok && cs(kHlslMotionBlurTileClassifyCs, sizeof(kHlslMotionBlurTileClassifyCs) - 1u, "MB_TileClassify", "CS_TileClassify", nullptr, s.csTileClassify);
    ok = ok && vs(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVS", "VS_TileQuad", kMacrosTier0S0, s.vsTileQuad);
    ok = ok && vs(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVelVS", "VS_TileQuadVel", kMacrosTier0S0, s.vsTileQuadVel);
    ok = ok && EnsureVariantShadersLocked(dev, s, tileCsIdx, radIdx, srgbIdx, trailIdx);

    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(MotionBlurCB), s.cbParams);
    if (ok) {
        uint32_t initArgs[kTileBucketCount * 4u]{};
        for (uint32_t b = 0u; b < kTileBucketCount; ++b) {
            initArgs[b * 4u + 0u] = 4u; // VertexCountPerInstance (TRIANGLESTRIP quad).
        }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(initArgs);
        bd.Usage     = D3D11_USAGE_IMMUTABLE;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initData{ initArgs, 0u, 0u };
        ok = SUCCEEDED(dev->CreateBuffer(&bd, &initData, &s.tileArgsInitBuf));
    }

    ok = ok && CreateClampSampler(dev, true, s.sampLinearClamp);
    ok = ok && CreateClampSampler(dev, false, s.sampPointClamp);
    ok = ok && CreateCullNoneRasterizerState(dev, true, s.rsCullNone);
    ok = ok && CreateDepthStencilState(dev, false, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS, s.dssDisabled);
    ok = ok && CreateDepthStencilState(dev, true, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS, s.dssScatterLess);
    ok = ok && CreateOpaqueBlendState(dev, s.bsOpaque, 1u);

    if (!ok) {
        ReleaseShaderAssetsLocked(s);
        return false;
    }

    dev->AddRef();
    s.dev      = dev;
    s.compiled = true;
    return true;
}

bool EnsureTileTargetsLocked(
    PerViewResources& v,
    ID3D11Device*     dev,
    uint32_t          width,
    uint32_t          height) noexcept {
    const uint32_t tileW = (width + kTileSize - 1u) / kTileSize;
    const uint32_t tileH = (height + kTileSize - 1u) / kTileSize;

    if (v.dev == dev && v.width == width && v.height == height &&
        v.tileW == tileW && v.tileH == tileH &&
        v.tileMaxTex != nullptr && v.tileBoundsTex != nullptr &&
        v.halfVelDepthTex != nullptr &&
        v.scatterMaxTex != nullptr && v.scatterDepthTex != nullptr &&
        v.tileListBuf != nullptr && v.tileArgsBuf != nullptr) {
        return true;
    }

    // Preserve frozen shutter/scale scalars and active pending state across same-device resizes.
    const bool deviceChanged = (v.dev != dev);
    ReleaseViewResourcesLocked(v, deviceChanged, deviceChanged);
    dev->AddRef();
    v.dev    = dev;
    v.width  = width;
    v.height = height;
    v.tileW  = tileW;
    v.tileH  = tileH;

    bool ok = true;
    ok = ok && CreateTex2dUavSrv(dev, tileW, tileH, DXGI_FORMAT_R16G16_FLOAT, v.tileMaxTex, v.tileMaxUav, v.tileMaxSrv);
    ok = ok && CreateTex2dUavSrv(dev, tileW, tileH, DXGI_FORMAT_R16G16B16A16_FLOAT, v.tileBoundsTex, v.tileBoundsUav, v.tileBoundsSrv);
    ok = ok && CreateTex2dUavSrv(dev, (width + 1u) / 2u, (height + 1u) / 2u, DXGI_FORMAT_R16G16B16A16_FLOAT, v.halfVelDepthTex, v.halfVelDepthUav, v.halfVelDepthSrv);
    ok = ok && CreateTex2dRtSrv(dev, tileW, tileH, DXGI_FORMAT_R16G16_FLOAT, v.scatterMaxTex, v.scatterMaxRtv, v.scatterMaxSrv);

    if (ok) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = tileW;
        td.Height           = tileH;
        td.MipLevels        = 1u;
        td.ArraySize        = 1u;
        td.Format           = DXGI_FORMAT_D16_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_DEPTH_STENCIL;
        ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &v.scatterDepthTex)) &&
             SUCCEEDED(dev->CreateDepthStencilView(v.scatterDepthTex, nullptr, &v.scatterDepthDsv));
    }

    if (ok) {
        const uint32_t maxTiles = tileW * tileH;
        const uint32_t totalElems = kTileBucketCount * maxTiles;

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = totalElems * sizeof(uint32_t);
        bd.Usage     = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        ok = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &v.tileListBuf));

        if (ok) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format              = DXGI_FORMAT_R32_UINT;
            ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0u;
            ud.Buffer.NumElements  = totalElems;
            ok = SUCCEEDED(dev->CreateUnorderedAccessView(v.tileListBuf, &ud, &v.tileListUav));
        }

        for (uint32_t b = 0u; b < kTileBucketCount && ok; ++b) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format              = DXGI_FORMAT_R32_UINT;
            sd.ViewDimension       = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement = b * maxTiles;
            sd.Buffer.NumElements  = maxTiles;
            ok = SUCCEEDED(dev->CreateShaderResourceView(v.tileListBuf, &sd, &v.tileListSrv[b]));
        }
    }

    if (ok) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = kTileBucketCount * 16u;
        bd.Usage     = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        ok = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &v.tileArgsBuf));

        if (ok) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format              = DXGI_FORMAT_R32_UINT;
            ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0u;
            ud.Buffer.NumElements  = kTileBucketCount * 4u;
            ok = SUCCEEDED(dev->CreateUnorderedAccessView(v.tileArgsBuf, &ud, &v.tileArgsUav));
        }
    }

    if (!ok) {
        ReleaseViewResourcesLocked(v, deviceChanged, deviceChanged);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// D3D11 State Guard & SEH Frame Input Reader
// ---------------------------------------------------------------------------

using SavedMotionBlurState = SavedCombinedD3dState<2u, 5u, 2u, 1u, 2u, 3u, 1u, 1u, 1u, 2u>;

struct MotionBlurFrameInputs {
    uint8_t  wrsEnable       = 0u;
    uint8_t  vemEnable       = 0u;
    uint8_t  vemCentered     = 1u;
    uint8_t  vemRadialEnable = 0u;
    uint8_t  isCameraCut     = 0u;
    uint32_t viewIdx         = 0u;
    float    wrsScale        = 0.1f;
    float    wrsMax          = 0.03f;
    float    wrsMaxFrameTime = 0.1f;
    float    gameDt          = 0.0f;
    float    realDt          = 0.0f;
    float    vemScale        = 1.0f;
    float    vemMax          = 0.0f;
    float    radialCenter[2] = { 0.5f, 0.5f };
    float    radialOffset    = 0.3f;
    float    radialScale     = 0.1f;
};

bool ReadMotionBlurInputsSeh(
    uintptr_t              wrAddr,
    uintptr_t              viewAddr,
    uintptr_t              renderCtxAddr,
    MotionBlurFrameInputs& out) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) ||
            !ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            return false;
        }
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        out.wrsEnable       = *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurEnable);
        out.wrsScale        = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurScale);
        out.wrsMax          = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurMax);
        out.wrsMaxFrameTime = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurMaxFrameTime);

        if (out.wrsEnable == 0u) {
            return true;
        }

        out.gameDt          = *reinterpret_cast<const float*>(wrAddr + kOffWorldRendererGameDeltaTime);
        out.realDt          = *reinterpret_cast<const float*>(wrAddr + kOffWorldRendererRealDeltaTime);

        const uint32_t rawIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        if (rawIdx >= kMaxViews) {
            return false;
        }
        out.viewIdx         = rawIdx;
        out.isCameraCut     = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut);
        out.vemEnable       = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemMotionBlurEnable);
        out.vemCentered     = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemMotionBlurCentered);
        out.vemRadialEnable = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemRadialBlurEnable);
        out.vemScale        = *reinterpret_cast<const float*>(viewAddr + kOffViewVemMotionBlurScale);
        out.vemMax          = *reinterpret_cast<const float*>(viewAddr + kOffViewVemMotionBlurMax);
        out.radialCenter[0] = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurCenter);
        out.radialCenter[1] = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurCenter + 4u);
        out.radialOffset    = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurOffset);
        out.radialScale     = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurScale);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mbFault, GetExceptionCode())) {
        return false;
    }
}

void ReleaseMotionBlurResources() noexcept {
    AcquireSRWLockExclusive(&g_mb->lock);
    for (uint32_t i = 0u; i < kMaxViews; ++i) {
        ReleaseViewResourcesLocked(g_mb->views[i]);
    }
    ReleaseShaderAssetsLocked(g_mb->shaders);
    ReleaseSRWLockExclusive(&g_mb->lock);
}

void OnCleanExitMotionBlur() noexcept {
    g_shuttingDown.store(true, std::memory_order_release);
    ReleaseMotionBlurResources();
}

} // namespace

// ---------------------------------------------------------------------------
// Public Interface
// ---------------------------------------------------------------------------

void InstallMotionBlur() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    StartAsyncShaderPrecompile();
    ru::events::RegisterOnCleanExit(&OnCleanExitMotionBlur);
    log::Info("MotionBlur: installed Stage 20 scatter-as-gather subsystem.");
}

void SetPhotoModeMotionBlurParams(const PhotoModeMotionBlurParams& params) noexcept {
    AcquireSRWLockExclusive(&g_pmMbLock);
    g_pmMbParams = params;
    ReleaseSRWLockExclusive(&g_pmMbLock);
}

MotionBlurTileSnapshot GetMotionBlurTileSnapshot(uint32_t viewIndex) noexcept {
    MotionBlurTileSnapshot out{};
    if (g_shuttingDown.load(std::memory_order_acquire) || viewIndex >= kMaxViews) {
        return out;
    }
    AcquireSRWLockShared(&g_mb->lock);
    const PerViewResources& v = g_mb->views[viewIndex];
    bool hasAll = (v.tileArgsBuf != nullptr && v.tileW > 0u && v.tileH > 0u && v.width > 0u && v.height > 0u);
    for (uint32_t b = 0u; b < kTileBucketCount && hasAll; ++b) {
        hasAll = (v.tileListSrv[b] != nullptr);
    }
    if (hasAll) {
        for (uint32_t b = 0u; b < kTileBucketCount; ++b) {
            v.tileListSrv[b]->AddRef();
            out.tileListSrv[b] = v.tileListSrv[b];
        }
        v.tileArgsBuf->AddRef();
        out.tileArgsBuf = v.tileArgsBuf;
        out.width       = v.width;
        out.height      = v.height;
        out.tileW       = v.tileW;
        out.tileH       = v.tileH;
        out.valid       = true;
    }
    ReleaseSRWLockShared(&g_mb->lock);
    return out;
}

void ResetDeferredMotionBlur(uint32_t viewIndex) noexcept {
    if (viewIndex >= kMaxViews) {
        return;
    }
    AcquireSRWLockExclusive(&g_mb->lock);
    ReleasePendingMotionBlurLocked(g_mb->views[viewIndex]);
    ReleaseSRWLockExclusive(&g_mb->lock);
}

void CaptureMotionBlurForView(
    void* worldRenderer,
    void* view,
    void* renderCtx) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        worldRenderer == nullptr || view == nullptr || renderCtx == nullptr) {
        return;
    }

    MotionBlurFrameInputs in{};
    if (!ReadMotionBlurInputsSeh(
            reinterpret_cast<uintptr_t>(worldRenderer),
            reinterpret_cast<uintptr_t>(view),
            reinterpret_cast<uintptr_t>(renderCtx),
            in)) {
        return;
    }

    if (in.wrsEnable == 0u) {
        if (g_mb->shaders.compiled) {
            ReleaseMotionBlurResources();
        } else {
            ResetDeferredMotionBlur(0u);
        }
        return;
    }

    if (in.viewIdx != 0u) {
        return;
    }

    ResetDeferredMotionBlur(0u);

    // Use render-thread gameDeltaTime so pause transitions stay synchronized with MotionVectors.
    const bool simPaused = !std::isfinite(in.gameDt) || in.gameDt <= 1e-6f;

    PhotoModeMotionBlurParams pmMb{};
    AcquireSRWLockShared(&g_pmMbLock);
    pmMb = g_pmMbParams;
    ReleaseSRWLockShared(&g_pmMbLock);
    if (pmMb.active && (!std::isfinite(pmMb.blurScale) || pmMb.blurScale <= 1e-5f)) {
        return;
    }

    const MotionVectorViewResources mvRes = GetMotionVectorViewResources(in.viewIdx);
    ID3D11ShaderResourceView* activeMvSrv = nullptr;
    MotionBlurFrameParams eff{};

    if (!simPaused) {
        if (in.vemEnable == 0u || in.isCameraCut != 0u ||
            !std::isfinite(in.wrsMaxFrameTime) || in.gameDt > in.wrsMaxFrameTime ||
            !std::isfinite(in.realDt) || in.realDt <= 1e-5f) {
            if (in.vemEnable == 0u || in.isCameraCut != 0u) {
                AcquireSRWLockExclusive(&g_mb->lock);
                g_mb->views[in.viewIdx].hasFrozenParams = false;
                ReleaseSRWLockExclusive(&g_mb->lock);
            }
            return;
        }
        if (!mvRes.valid || mvRes.mvSrv == nullptr || mvRes.linearDepthSrv == nullptr ||
            mvRes.width < 4u || mvRes.height < 4u) {
            return;
        }

        activeMvSrv          = mvRes.mvSrv;
        eff.realDt           = in.realDt;
        eff.wrsScale         = std::isfinite(in.wrsScale) ? std::max(0.0f, in.wrsScale) : 0.1f;
        eff.vemScale         = std::isfinite(in.vemScale) ? std::max(0.0f, in.vemScale) : 1.0f;
        const float wrsMaxUv = (std::isfinite(in.wrsMax) && in.wrsMax > 0.0f) ? in.wrsMax : 0.03f;
        eff.maxBlurUv        = (std::isfinite(in.vemMax) && in.vemMax > 0.0f) ? in.vemMax : wrsMaxUv;
        eff.vemCentered      = in.vemCentered;
        eff.useRadial        = ((in.vemRadialEnable != 0u) &&
                                std::isfinite(in.radialScale) && std::fabs(in.radialScale) > 1e-5f) ? 1u : 0u;
        eff.radialCenter[0]  = std::isfinite(in.radialCenter[0]) ? in.radialCenter[0] : 0.5f;
        eff.radialCenter[1]  = std::isfinite(in.radialCenter[1]) ? in.radialCenter[1] : 0.5f;
        eff.radialOffset     = std::isfinite(in.radialOffset) ? in.radialOffset : 0.3f;
        eff.radialScale      = in.radialScale;

        AcquireSRWLockExclusive(&g_mb->lock);
        PerViewResources& fv = g_mb->views[in.viewIdx];
        fv.hasFrozenParams = true;
        fv.frozenParams    = eff;
        ReleaseSRWLockExclusive(&g_mb->lock);
    } else {
        if (in.vemEnable == 0u || !mvRes.valid || !mvRes.pausedMbActive ||
            mvRes.motionBlurMvSrv == nullptr || mvRes.linearDepthSrv == nullptr ||
            mvRes.width < 4u || mvRes.height < 4u) {
            return;
        }
        AcquireSRWLockShared(&g_mb->lock);
        const PerViewResources& fv = g_mb->views[in.viewIdx];
        const bool haveFrozen = fv.hasFrozenParams;
        if (haveFrozen) {
            eff = fv.frozenParams;
        }
        ReleaseSRWLockShared(&g_mb->lock);
        if (!haveFrozen || !std::isfinite(eff.realDt) || eff.realDt <= 1e-5f) {
            return;
        }
        if (mvRes.pausedMbCameraMoved) {
            eff.useRadial = 0u;
        }
        activeMvSrv = mvRes.motionBlurMvSrv;
    }

    if (pmMb.active && simPaused) {
        eff.useRadial = 0u;
    }
    const bool useRadial = (eff.useRadial != 0u);

    const float shutterRatio = std::clamp(kReferenceShutterTime / eff.realDt, 0.25f, 16.0f);
    float velScaleUv = 2.0f * eff.wrsScale * eff.vemScale * shutterRatio;
    float maxBlurUv  = eff.maxBlurUv;
    if (pmMb.active) {
        velScaleUv *= std::clamp(pmMb.blurScale, 0.0f, 8.0f);
        maxBlurUv  *= std::clamp(pmMb.maxBlurScale, 1.0f, 4.0f);
    }

    if (velScaleUv <= 1e-5f && !useRadial) {
        return;
    }

    AcquireSRWLockExclusive(&g_mb->lock);
    PerViewResources& pv = g_mb->views[in.viewIdx];
    ReleasePendingMotionBlurLocked(pv);
    pv.pending.valid           = true;
    pv.pending.useRadial       = useRadial;
    pv.pending.velScaleUv      = velScaleUv;
    pv.pending.maxBlurUv       = maxBlurUv;
    pv.pending.centerBias      = (eff.vemCentered != 0u) ? 0.0f : 0.5f;
    pv.pending.radialCenter[0] = eff.radialCenter[0];
    pv.pending.radialCenter[1] = eff.radialCenter[1];
    pv.pending.radialOffset    = eff.radialOffset;
    pv.pending.radialScale     = eff.radialScale;
    pv.pending.mvSrv           = activeMvSrv;
    pv.pending.linearDepthSrv  = mvRes.linearDepthSrv;
    pv.pending.mvSrv->AddRef();
    pv.pending.linearDepthSrv->AddRef();
    ReleaseSRWLockExclusive(&g_mb->lock);
}

bool HasPendingDeferredMotionBlur(uint32_t viewIndex) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire) || viewIndex >= kMaxViews) {
        return false;
    }
    AcquireSRWLockShared(&g_mb->lock);
    const PerViewResources& pv = g_mb->views[viewIndex];
    const bool ready = pv.pending.valid && pv.pending.mvSrv != nullptr && pv.pending.linearDepthSrv != nullptr;
    ReleaseSRWLockShared(&g_mb->lock);
    return ready;
}

bool ExecuteDeferredMotionBlur(
    ID3D11DeviceContext*      d3dCtx,
    uint32_t                  viewIndex,
    ID3D11ShaderResourceView* srcColorSrv,
    ID3D11RenderTargetView*   dstColorRtv,
    uint32_t                  colorWidth,
    uint32_t                  colorHeight,
    bool                      decodeSrgbInput,
    bool                      encodeSrgbOutput) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire) || viewIndex >= kMaxViews ||
        d3dCtx == nullptr || srcColorSrv == nullptr || dstColorRtv == nullptr ||
        colorWidth < 16u || colorHeight < 16u) {
        ResetDeferredMotionBlur(viewIndex);
        return false;
    }

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (dev == nullptr) {
        ResetDeferredMotionBlur(viewIndex);
        return false;
    }

    AcquireSRWLockExclusive(&g_mb->lock);
    PerViewResources& v = g_mb->views[viewIndex];
    ShaderAssets&     s = g_mb->shaders;

    PerViewResources::PendingMotionBlur p = v.pending;
    v.pending = PerViewResources::PendingMotionBlur{};

    if (!p.valid || p.mvSrv == nullptr || p.linearDepthSrv == nullptr) {
        SafeRelease(p.mvSrv);
        SafeRelease(p.linearDepthSrv);
        ReleaseSRWLockExclusive(&g_mb->lock);
        SafeRelease(dev);
        return false;
    }

    const size_t radIdx   = p.useRadial ? 1u : 0u;
    const size_t srgbIdx  = (decodeSrgbInput || encodeSrgbOutput) ? 1u : 0u;
    const size_t trailIdx = (p.centerBias > 0.25f) ? 1u : 0u;

    size_t tileCsIdx = radIdx;
    if (!p.useRadial) {
        D3D11_TEXTURE2D_DESC mvDesc{};
        D3D11_TEXTURE2D_DESC dpDesc{};
        ID3D11Resource* mvRes = nullptr;
        ID3D11Resource* dpRes = nullptr;
        p.mvSrv->GetResource(&mvRes);
        p.linearDepthSrv->GetResource(&dpRes);
        if (mvRes != nullptr && dpRes != nullptr &&
            QueryTexture2DDesc(mvRes, mvDesc) && QueryTexture2DDesc(dpRes, dpDesc) &&
            mvDesc.Width == dpDesc.Width && mvDesc.Height == dpDesc.Height) {
            if (mvDesc.Width == colorWidth && mvDesc.Height == colorHeight) {
                tileCsIdx = 2u;
            } else if (mvDesc.Width * 2u == colorWidth && mvDesc.Height * 2u == colorHeight) {
                tileCsIdx = 3u;
            }
        }
        SafeRelease(dpRes);
        SafeRelease(mvRes);
    }

    const bool ready =
        EnsureShadersReadyLocked(dev, s, tileCsIdx, radIdx, srgbIdx, trailIdx) &&
        EnsureTileTargetsLocked(v, dev, colorWidth, colorHeight);

    if (!ready) {
        SafeRelease(p.mvSrv);
        SafeRelease(p.linearDepthSrv);
        ReleaseSRWLockExclusive(&g_mb->lock);
        SafeRelease(dev);
        return false;
    }

    const float frameWf   = static_cast<float>(colorWidth);
    const float frameHf   = static_cast<float>(colorHeight);
    const float maxBlurPx = std::clamp(p.maxBlurUv * frameWf, 4.0f, 384.0f);

    MotionBlurCB cb{};
    cb.frameDims[0]  = colorWidth;
    cb.frameDims[1]  = colorHeight;
    cb.tileDims[0]   = v.tileW;
    cb.tileDims[1]   = v.tileH;
    cb.rcpFrame[0]   = 1.0f / frameWf;
    cb.rcpFrame[1]   = 1.0f / frameHf;
    cb.velScalePx[0] = p.velScaleUv * frameWf;
    cb.velScalePx[1] = p.velScaleUv * frameHf;
    cb.maxBlurPx     = maxBlurPx;
    cb.centerBias    = p.centerBias;
    cb.ignTimeOffset = 0.0f;
    cb.maxTiles      = v.tileW * v.tileH;
    cb.pairThresh2Px = std::max(3.0f, kPairThresh2Frac * frameWf);
    cb.pairThresh4Px = std::max(6.0f, kPairThresh4Frac * frameWf);
    cb.pairThresh6Px = std::max(14.0f, kPairThresh6Frac * frameWf);
    cb.colorFlags    = (decodeSrgbInput ? 1u : 0u) | (encodeSrgbOutput ? 2u : 0u);
    if (p.useRadial) {
        const float aspectHOverW = frameHf / frameWf;
        cb.radialParams[0]    = p.radialCenter[0];
        cb.radialParams[1]    = p.radialCenter[1];
        cb.radialParams[2]    = p.radialScale;
        cb.radialParams[3]    = aspectHOverW * p.radialScale;
        cb.radialOffsetScaled = -(p.radialOffset * p.radialScale);
    }

    ID3D11DeviceContext* ctx = d3dCtx;

    NotifyMvGpuPass(ctx, kMvPassKindMotionBlur, true);

    SavedMotionBlurState saved{};
    saved.Save(ctx);

    UpdateDynamicConstantBuffer(ctx, s.cbParams, cb);

    ID3D11RenderTargetView*    nullRtvs[2]{};
    ID3D11ShaderResourceView*  nullSrvs[5]{};
    ID3D11UnorderedAccessView* nullUavs[3]{};
    ID3D11SamplerState*        nullCsSamp = nullptr;
    const float                blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    ctx->OMSetRenderTargets(2u, nullRtvs, nullptr);
    ctx->GSSetShader(nullptr, nullptr, 0u);
    ctx->HSSetShader(nullptr, nullptr, 0u);
    ctx->DSSetShader(nullptr, nullptr, 0u);

    // Pass 1: CS_TileMinMax (16x16 tiles via 8x8 single-wave threadgroups, also packs half-res vel+Z).
    ctx->CSSetShader(s.csTileMinMax[tileCsIdx], nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &s.cbParams);
    ctx->CSSetSamplers(0u, 1u, &s.sampPointClamp);
    ID3D11ShaderResourceView*  p1Srvs[2] = { p.mvSrv, p.linearDepthSrv };
    ctx->CSSetShaderResources(0u, 2u, p1Srvs);
    ID3D11UnorderedAccessView* p1Uavs[3] = { v.tileMaxUav, v.tileBoundsUav, v.halfVelDepthUav };
    ctx->CSSetUnorderedAccessViews(0u, 3u, p1Uavs, nullptr);
    ctx->Dispatch(v.tileW, v.tileH, 1u);
    ctx->CSSetUnorderedAccessViews(0u, 3u, nullUavs, nullptr);
    ctx->CSSetShaderResources(0u, 2u, nullSrvs);
    ctx->CSSetSamplers(0u, 1u, &nullCsSamp);

    // Pass 2: Hardware VS/PS_VelocityScatter into tile-resolution RG16F + D16.
    const float clearVel[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ctx->ClearRenderTargetView(v.scatterMaxRtv, clearVel);
    ctx->ClearDepthStencilView(v.scatterDepthDsv, D3D11_CLEAR_DEPTH, 1.0f, 0u);

    const D3D11_VIEWPORT tileVp = MakeViewport(v.tileW, v.tileH);

    ctx->OMSetRenderTargets(1u, &v.scatterMaxRtv, v.scatterDepthDsv);
    ctx->RSSetViewports(1u, &tileVp);
    ctx->RSSetState(s.rsCullNone);
    ctx->OMSetDepthStencilState(s.dssScatterLess, 0u);
    ctx->OMSetBlendState(s.bsOpaque, blendFactor, 0xFFFFFFFFu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(s.vsScatter, nullptr, 0u);
    ctx->PSSetShader(s.psScatter, nullptr, 0u);
    ctx->VSSetConstantBuffers(0u, 1u, &s.cbParams);
    ctx->VSSetShaderResources(0u, 1u, &v.tileMaxSrv);
    ctx->DrawInstanced(4u, v.tileW * v.tileH, 0u, 0u);

    ctx->VSSetShaderResources(0u, 2u, nullSrvs);
    ctx->OMSetRenderTargets(1u, nullRtvs, nullptr);

    // Pass 2.5: CS_TileClassify (discontinuity DDA walk + group-compacted 9-bucket indirect tile lists).
    ctx->CopyResource(v.tileArgsBuf, s.tileArgsInitBuf);
    ID3D11ShaderResourceView*  p25Srvs[2] = { v.scatterMaxSrv, v.tileBoundsSrv };
    ID3D11UnorderedAccessView* p25Uavs[2] = { v.tileListUav, v.tileArgsUav };
    ctx->CSSetShader(s.csTileClassify, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &s.cbParams);
    ctx->CSSetShaderResources(0u, 2u, p25Srvs);
    ctx->CSSetUnorderedAccessViews(0u, 2u, p25Uavs, nullptr);
    ctx->Dispatch((v.tileW + 7u) / 8u, (v.tileH + 7u) / 8u, 1u);
    ctx->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
    ctx->CSSetShaderResources(0u, 2u, nullSrvs);
    ctx->CSSetShader(nullptr, nullptr, 0u);

    // Pass 3: 9-bucket DrawInstancedIndirect tile quads (srcColorSrv -> dstColorRtv, 1:1 coverage).
    const D3D11_VIEWPORT fullVp = MakeViewport(colorWidth, colorHeight);
    ID3D11SamplerState* p3Samps[2] = { s.sampLinearClamp, s.sampPointClamp };

    ctx->OMSetRenderTargets(1u, &dstColorRtv, nullptr);
    ctx->RSSetViewports(1u, &fullVp);
    ctx->RSSetState(s.rsCullNone);
    ctx->OMSetDepthStencilState(s.dssDisabled, 0u);
    ctx->OMSetBlendState(s.bsOpaque, blendFactor, 0xFFFFFFFFu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetConstantBuffers(0u, 1u, &s.cbParams);
    ctx->PSSetConstantBuffers(0u, 1u, &s.cbParams);
    ctx->PSSetSamplers(0u, 2u, p3Samps);

    // Bucket 0: Tier 0 static copy.
    ctx->VSSetShader(s.vsTileQuad, nullptr, 0u);
    ctx->VSSetShaderResources(0u, 1u, &v.tileListSrv[0]);
    ctx->PSSetShader(s.psTier0Copy[srgbIdx], nullptr, 0u);
    ctx->PSSetShaderResources(0u, 1u, &srcColorSrv);
    ctx->DrawInstancedIndirect(v.tileArgsBuf, 0u);

    // Buckets 1..4: Tier 1 uniform unrolled 2/4/6/8-pair gather (color + MV only).
    ID3D11ShaderResourceView* t1Srvs[2] = { srcColorSrv, p.mvSrv };
    ctx->PSSetShaderResources(0u, 2u, t1Srvs);
    for (uint32_t pair = 0u; pair < 4u; ++pair) {
        const uint32_t bucket = 1u + pair;
        ctx->VSSetShaderResources(0u, 1u, &v.tileListSrv[bucket]);
        ctx->PSSetShader(s.psTier1[pair][radIdx][srgbIdx], nullptr, 0u);
        ctx->DrawInstancedIndirect(v.tileArgsBuf, bucket * 16u);
    }

    // Buckets 5..8: Tier 2 boundary 2/4/6/8-pair Soft-Z + Guertin dual-direction reconstruction.
    ID3D11ShaderResourceView* t2PsSrvs[5] = {
        srcColorSrv,
        p.mvSrv,
        p.linearDepthSrv,
        v.scatterMaxSrv,
        v.halfVelDepthSrv,
    };
    ctx->VSSetShader(s.vsTileQuadVel, nullptr, 0u);
    ctx->VSSetShaderResources(1u, 1u, &v.scatterMaxSrv);
    ctx->PSSetShaderResources(0u, 5u, t2PsSrvs);
    for (uint32_t pair = 0u; pair < 4u; ++pair) {
        const uint32_t bucket = 5u + pair;
        ctx->VSSetShaderResources(0u, 1u, &v.tileListSrv[bucket]);
        ctx->PSSetShader(s.psTier2[pair][radIdx][srgbIdx][trailIdx], nullptr, 0u);
        ctx->DrawInstancedIndirect(v.tileArgsBuf, bucket * 16u);
    }

    ctx->VSSetShaderResources(0u, 2u, nullSrvs);
    ctx->PSSetShaderResources(0u, 5u, nullSrvs);
    ctx->OMSetRenderTargets(1u, nullRtvs, nullptr);

    saved.Restore(ctx);

    NotifyMvGpuPass(ctx, kMvPassKindMotionBlur, false);

    const uint32_t logTw = v.tileW;
    const uint32_t logTh = v.tileH;
    const bool logRadial = p.useRadial;
    SafeRelease(p.mvSrv);
    SafeRelease(p.linearDepthSrv);
    ReleaseSRWLockExclusive(&g_mb->lock);
    SafeRelease(dev);

    if (!g_loggedFirstDraw.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "MotionBlur: post-AA active (%ux%u, tiles=%ux%u, maxPx=%.1f, radial=%u, srgbIn=%u, srgbOut=%u).",
            colorWidth, colorHeight, logTw, logTh, maxBlurPx,
            logRadial ? 1u : 0u, decodeSrgbInput ? 1u : 0u, encodeSrgbOutput ? 1u : 0u);
    }
    return true;
}

} // namespace ru::display
