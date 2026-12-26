// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display::mv_detail {

// ---------------------------------------------------------------------------
// HLSL Shader Sources
// ---------------------------------------------------------------------------

inline constexpr char kHlslCameraMv[] = R"(
Texture2D<float> g_depthTex : register(t0);

cbuffer CamMvCB : register(b0) {
    float4 g_reprojX;
    float4 g_reprojY;
    float4 g_reprojZ;
    float4 g_reprojW;
    float4 g_reprojSkyX;
    float4 g_reprojSkyY;
    float4 g_reprojSkyZ;
    float4 g_reprojSkyW;
    float2 g_rcpFrame;
    float2 g_pad;
};

struct CamMvVsOut {
    float4 svPos    : SV_Position;
    float2 uv       : TEXCOORD0;
    float3 geomBase : TEXCOORD1;
    float3 skyBase  : TEXCOORD2;
};

CamMvVsOut VS_CameraMotionVectors(uint vid : SV_VertexID) {
    float2 uv = float2((vid << 1u) & 2u, vid & 2u);
    CamMvVsOut o;
    o.svPos    = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.uv       = uv;
    o.geomBase = uv.x * g_reprojX.xyz + uv.y * g_reprojY.xyz + g_reprojW.xyz;
    o.skyBase  = uv.x * g_reprojSkyX.xyz + uv.y * g_reprojSkyY.xyz + g_reprojSkyW.xyz;
    return o;
}

float2 PS_CameraMotionVectors(CamMvVsOut input) : SV_Target0 {
    float d = g_depthTex.Load(int3(int2(input.svPos.xy), 0));
    bool isSky = asuint(d) >= 0x3F7FFFEFu;
    float3 base = isSky ? input.skyBase : input.geomBase;
    float3 zTerm = isSky ? g_reprojSkyZ.xyz : g_reprojZ.xyz;
    float3 p = mad(d, zTerm, base);
    if (abs(p.z) < 1e-7f) {
        return float2(0.0f, 0.0f);
    }
    float2 prevUv = p.xy * rcp(p.z);
    return clamp(prevUv - input.uv, -65000.0f, 65000.0f);
}
)";

inline constexpr char kHlslReactive[] = R"(
Texture2D<float4> g_preTmIn  : register(t0);
Texture2D<float4> g_postHdr  : register(t1);
SamplerState      g_linClamp : register(s0);

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    uint2  g_reactiveDims;
};

struct ReactiveDiffSnapOut {
    float  reactive : SV_Target0;
    float4 postTm   : SV_Target1;
};

float3 SanitizeHdrColor(float3 c) {
    // D3D11 max(NaN, 0) yields 0; min(+Inf, 65504) preserves overflowed HDR peaks as max FP16.
    return min(max(c, float3(0.0f, 0.0f, 0.0f)), float3(65504.0f, 65504.0f, 65504.0f));
}

float4 PS_ReactiveSnapshot(float4 svPos : SV_Position) : SV_Target0 {
#if HALF_RES
    float2 uv = svPos.xy * (2.0f * g_rcpFullFrame);
    float3 hdr = SanitizeHdrColor(g_preTmIn.SampleLevel(g_linClamp, uv, 0.0f).rgb);
#else
    float3 hdr = SanitizeHdrColor(g_preTmIn.Load(int3(int2(svPos.xy), 0)).rgb);
#endif
    float peak = max(hdr.r, max(hdr.g, hdr.b));
    return float4(hdr * rcp(1.0f + peak), 0.0f);
}

float ComputeReactiveSample(float2 svPosXY, out float3 outPostTm) {
    int2 xy = int2(svPosXY);
    float3 preTm = g_preTmIn.Load(int3(xy, 0)).rgb;
#if HALF_RES
    float2 uv = svPosXY * (2.0f * g_rcpFullFrame);
    float3 post = SanitizeHdrColor(g_postHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb);
#else
    float3 post = SanitizeHdrColor(g_postHdr.Load(int3(xy, 0)).rgb);
#endif
    float peak = max(post.r, max(post.g, post.b));
    float3 postTm = post * rcp(1.0f + peak);
    outPostTm = postTm;
    float3 diff = abs(postTm - preTm);
    float mag = max(diff.r, max(diff.g, diff.b)) + dot(diff, float3(0.299f, 0.587f, 0.114f)) * 0.5f;
    float r = saturate((mag - g_diffThreshold) * g_diffGain);
    return min(r, g_maxClamp);
}

float PS_ReactiveDiff(float4 svPos : SV_Position) : SV_Target0 {
    float3 postTm;
    return ComputeReactiveSample(svPos.xy, postTm);
}

ReactiveDiffSnapOut PS_ReactiveDiffAndSnap(float4 svPos : SV_Position) {
    float3 postTm;
    ReactiveDiffSnapOut o;
    o.reactive = ComputeReactiveSample(svPos.xy, postTm);
    o.postTm   = float4(postTm, 0.0f);
    return o;
}

float PS_ReactiveAccum(float4 svPos : SV_Position) : SV_Target0 {
    float3 postTm;
    float curR = ComputeReactiveSample(svPos.xy, postTm);
    if (curR <= 0.0f) {
        discard;
    }
    return curR;
}
)";

inline constexpr char kHlslReactiveSnapCs[] = R"(
Texture2D<float4>         g_srcHdr   : register(t0);
SamplerState              g_linClamp : register(s0);
RWTexture2D<unorm float4> u_preTmOut : register(u0);

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    uint2  g_reactiveDims;
};

float3 SanitizeHdrColor(float3 c) {
    return min(max(c, float3(0.0f, 0.0f, 0.0f)), float3(65504.0f, 65504.0f, 65504.0f));
}

[numthreads(8, 8, 1)]
void CS_ReactiveSnapshot(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
#if HALF_RES
    float2 uv = (float2(dtid.xy) + 0.5f) * (2.0f * g_rcpFullFrame);
    float3 hdr = SanitizeHdrColor(g_srcHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb);
#else
    float3 hdr = SanitizeHdrColor(g_srcHdr.Load(int3(int2(dtid.xy), 0)).rgb);
#endif
    float peak = max(hdr.r, max(hdr.g, hdr.b));
    u_preTmOut[dtid.xy] = float4(hdr * rcp(1.0f + peak), 0.0f);
}
)";

inline constexpr char kHlslReactiveCs[] = R"(
Texture2D<float4>         g_preTmIn  : register(t0);
Texture2D<float4>         g_postHdr  : register(t1);
SamplerState              g_linClamp : register(s0);
RWTexture2D<unorm float>  u_reactive : register(u0);
RWTexture2D<unorm float4> u_preTm2   : register(u1);

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    uint2  g_reactiveDims;
};

float3 SanitizeHdrColor(float3 c) {
    return min(max(c, float3(0.0f, 0.0f, 0.0f)), float3(65504.0f, 65504.0f, 65504.0f));
}

float ComputeReactiveCs(uint2 xy, out float3 outPostTm) {
    float3 preTm = g_preTmIn.Load(int3(int2(xy), 0)).rgb;
#if HALF_RES
    float2 uv = (float2(xy) + 0.5f) * (2.0f * g_rcpFullFrame);
    float3 post = SanitizeHdrColor(g_postHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb);
#else
    float3 post = SanitizeHdrColor(g_postHdr.Load(int3(int2(xy), 0)).rgb);
#endif
    float peak = max(post.r, max(post.g, post.b));
    float3 postTm = post * rcp(1.0f + peak);
    outPostTm = postTm;
    float3 diff = abs(postTm - preTm);
    float mag = max(diff.r, max(diff.g, diff.b)) + dot(diff, float3(0.299f, 0.587f, 0.114f)) * 0.5f;
    float r = saturate((mag - g_diffThreshold) * g_diffGain);
    return min(r, g_maxClamp);
}

[numthreads(8, 8, 1)]
void CS_ReactiveDiff(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
    float3 postTm;
    u_reactive[dtid.xy] = ComputeReactiveCs(dtid.xy, postTm);
}

[numthreads(8, 8, 1)]
void CS_ReactiveDiffAndSnap(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
    float3 postTm;
    u_reactive[dtid.xy] = ComputeReactiveCs(dtid.xy, postTm);
    u_preTm2[dtid.xy]   = float4(postTm, 0.0f);
}

[numthreads(8, 8, 1)]
void CS_ReactiveAccum(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
    float3 postTm;
    float curR = ComputeReactiveCs(dtid.xy, postTm);
    if (curR <= 0.0f) {
        return;
    }
    u_reactive[dtid.xy] = max(u_reactive[dtid.xy], curR);
}
)";

inline constexpr char kHlslEmitterStampVs[] = R"(
cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

#if EMITTER_MODE != 0
cbuffer EmitterWorldCB : register(b1) {
    row_major float4x4 g_currCrWorld;
};
#endif

struct VSIn {
#if EMITTER_MODE == 0
    float4 pos        : POSITION;
    float4 quadParams : TEXCOORD0;
#else
    float3 pos        : POSITION;
#if EMITTER_MODE == 1
    float4 instWorld0 : TEXCOORD1;
    float4 instWorld1 : TEXCOORD2;
    float4 instWorld2 : TEXCOORD3;
#endif
#endif
};

struct VSOut {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

#if EMITTER_MODE == 1
float3 Transform3x4(float3 p, float4 r0, float4 r1, float4 r2) {
    float4 v = float4(p, 1.0f);
    return float3(dot(v, r0), dot(v, r1), dot(v, r2));
}
#endif

VSOut VS_EmitterReactiveStamp(VSIn input) {
#if EMITTER_MODE == 0
    if (input.quadParams.x == 0.0f) {
        VSOut dead;
        dead.svPos  = float4(0.0f, 0.0f, 0.0f, 0.0f);
        dead.clipZW = float2(0.0f, 0.0f);
        return dead;
    }
    precise float3 crPos = input.pos.xyz - g_viewCurrCamPos.xyz;
#elif EMITTER_MODE == 1
    float3 instW = Transform3x4(input.pos, input.instWorld0, input.instWorld1, input.instWorld2);
    precise float3 crPos = mul(float4(instW, 1.0f), g_currCrWorld).xyz;
#else
    precise float3 crPos = mul(float4(input.pos, 1.0f), g_currCrWorld).xyz;
#endif
    VSOut o;
    o.svPos  = mul(float4(crPos, 1.0f), g_currCrViewProjJit);
    o.clipZW = o.svPos.zw;
    return o;
}
)";

inline constexpr char kHlslEmitterStampPs[] = R"(
Texture2D<float> g_sceneDepth : register(t0);
#if HALF_RES
SamplerState     g_linClamp   : register(s0);

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    float2 g_rPad;
};
#endif

struct PSIn {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

float PS_EmitterReactiveStamp(PSIn input) : SV_Target0 {
    float zUnb = (abs(input.clipZW.y) > 1e-6f) ? (input.clipZW.x / input.clipZW.y) : 2.0f;
    float dz   = abs(ddx(zUnb)) + abs(ddy(zUnb));
#if HALF_RES
    float2 uv = (floor(input.svPos.xy) * 2.0f + 1.0f) * g_rcpFullFrame;
    float4 z4 = g_sceneDepth.GatherRed(g_linClamp, uv);
    float tol = clamp(max(4.0e-6f, dz), 4.0e-6f, 3.0e-4f);
    bool4 hit = (asuint(z4) < 0x3F7FFFEFu) && (abs(zUnb.xxxx - z4) <= tol.xxxx);
    if (!any(hit)) {
        discard;
    }
#else
    float zBuf = g_sceneDepth.Load(int3(int2(input.svPos.xy), 0));
    if (asuint(zBuf) >= 0x3F7FFFEFu) {
        discard;
    }
    float tol = clamp(max(4.0e-6f, 1.5f * dz), 4.0e-6f, 1.5e-4f);
    if (abs(zUnb - zBuf) > tol) {
        discard;
    }
#endif
    return 1.0f;
}
)";

inline constexpr char kHlslVelocityPs[] = R"(
#if DEPTH_SHELL
Texture2D<float> g_sceneDepth : register(t0);
#endif

struct PSIn {
    float4 svPos   : SV_Position;
    float3 currUvW : TEXCOORD0;
    float3 prevUvW : TEXCOORD1;
    float2 clipZW  : TEXCOORD2;
};

float2 PS_VelocityOut(PSIn input) : SV_Target0 {
#if DEPTH_SHELL
    float zUnb = (abs(input.clipZW.y) > 1e-6f) ? (input.clipZW.x / input.clipZW.y) : 2.0f;
    float dz   = abs(ddx(zUnb)) + abs(ddy(zUnb));
    float zBuf = g_sceneDepth.Load(int3(int2(input.svPos.xy), 0));
    if (asuint(zBuf) >= 0x3F7FFFEFu) {
        discard;
    }
    float tol = clamp(max(4.0e-6f, 1.5f * dz), 4.0e-6f, 1.5e-4f);
    if (abs(zUnb - zBuf) > tol) {
        discard;
    }
#endif
    if (abs(input.currUvW.z) < 1e-6f || abs(input.prevUvW.z) < 1e-6f) {
        discard;
    }
    float2 currUv = input.currUvW.xy * rcp(input.currUvW.z);
    float2 prevUv = input.prevUvW.xy * rcp(input.prevUvW.z);
    return clamp(prevUv - currUv, -65000.0f, 65000.0f);
}
)";

inline constexpr char kHlslStageBCommon[] = R"(
cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

struct VSOut {
    float4 svPos   : SV_Position;
    float3 currUvW : TEXCOORD0;
    float3 prevUvW : TEXCOORD1;
    float2 clipZW  : TEXCOORD2;
};

float3 Transform3x4(float3 p, float4 r0, float4 r1, float4 r2) {
    float4 v = float4(p, 1.0f);
    return float3(dot(v, r0), dot(v, r1), dot(v, r2));
}

#if HAS_PROC_ANIM
float3 EvalProcBending(float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    float  windLen    = length(windDirT.xyz);
    float  bendWeight = saturate(windLen * 0.1f + color0.z);
    float  bendFactor = (bendWeight + animP.x) * windLen * animP.w;
    float  t          = (windLen + localPos.y) * bendFactor + 1.0f;
    t = t * t;
    t = t * t - t;

    float3 bentPos  = float3(windDirT.x * t + localPos.x, localPos.y, windDirT.z * t + localPos.z);
    float  origLen  = length(localPos);
    float3 baseBent = (dot(bentPos, bentPos) > 1e-12f) ? (normalize(bentPos) * origLen) : localPos;

    float  leafZ    = color0.y * 2.0f - 1.0f;
    float  posSum   = dot(localPos, float3(1.0f, 1.0f, 1.0f));
    float  dotBase  = dot(baseBent, (leafZ + posSum).xxx);
    float4 wavesIn  = float4(dotBase, dotBase, posSum, posSum) + windDirT.w;

    float4 waves    = frac(wavesIn * float4(1.975f, 0.793f, 0.375f, 0.193f)) * 2.0f - 1.0f;
    float  freqT    = (windLen * animP.y) * 0.25f;
    float4 tri      = frac(waves * freqT + 0.5f) * 2.0f - 1.0f;
    float4 a        = abs(tri);
    float4 ss       = a * a * (3.0f - 2.0f * a);

    float3 waveSum     = ss.yyw + ss.xxz;
    float3 detailScale = float3(normal.x * animP.w, normal.z * animP.w, (windLen * (color0.z * animP.z)) * 0.5f);
    float3 detailOff   = waveSum * detailScale;

    float3 combined = baseBent + (color0.x + color0.y) * detailOff;
    float  maskSum  = color0.x + color0.y + color0.z;
    return localPos + maskSum * (combined - localPos);
}

float3 EvalProcWindCloth(float3 localPos, float3 color0, float4 animP, float4 windDirT) {
    float  d   = dot(localPos, float3(0.5f, 0.5f, 0.5f));
    float4 w   = animP.xxyy * 0.5f + d;
    w = frac(w * float4(0.775f, 0.393f, 0.775f, 0.493f)) * 2.0f - 1.0f;
    w = frac(w * 2.0f + 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float3 off = (ss.yww + ss.xzz) * windDirT.xyz * animP.z * 4.0f;
    return localPos + off * color0.x;
}

float3 EvalProcAnimLocal(uint mode, float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    if (mode == 1u) {
        return EvalProcBending(localPos, normal, color0, animP, windDirT);
    }
    if (mode == 2u) {
        return EvalProcWindCloth(localPos, color0, animP, windDirT);
    }
    return localPos;
}

float3 EvalProcWiggleWorldDelta(float3 worldAbsPos, float3 worldNormal, float3 color0, float4 animP) {
    float  x   = dot(worldAbsPos, float3(1.5f, 1.5f, 1.5f)) + color0.y;
    float4 w   = animP.xyxy * 0.8f + x;
    w = frac(w * float4(0.775f, 0.775f, 0.393f, 0.493f));
    w = frac(w * 2.0f - 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float4 r   = ss * animP.zzww;
    float3 s   = r.zww + r.xyy;
    float3 nXZ = float3(worldNormal.x, 0.0f, worldNormal.z);
    return (s * nXZ) * color0.x;
}
#endif
)";

inline constexpr char kHlslCompositeVs[] = R"(
cbuffer CompositeCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    row_major float4x4 g_chassisDelta;
    float4 g_deformScale;
    float4 g_deformOffset;
    float4 g_prevDeformScale;
    float4 g_prevDeformOffset;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    uint4  g_partVisLo;
    uint4  g_partVisHi;
    uint4  g_wheelMaskLo;
    uint4  g_wheelMaskHi;
#if HAS_PARTS
    float4 g_currPartMats[192 * 3];
    float4 g_prevPartMats[192 * 3];
#endif
};

#if HAS_DEFORM
Texture3D<float4> g_deformTex     : register(t0);
Texture3D<float4> g_prevDeformTex : register(t1);
SamplerState      g_deformSamp    : register(s0);
#endif

struct VSIn {
    float3 pos : POSITION;
#if HAS_DEFORM
    float3 deformDelta : TEXCOORD2;
#endif
#if HAS_PARTS
#if BONE_IDX_FLOAT
    float4 partIdx : BLENDINDICES0;
#else
    uint4  partIdx : BLENDINDICES0;
#endif
#endif
#if HAS_INSTANCED
    float4 instWorld0 : TEXCOORD3;
    float4 instWorld1 : TEXCOORD4;
    float4 instWorld2 : TEXCOORD5;
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

bool TestBit192(uint idx, uint4 lo, uint2 hi) {
    uint wordIdx = idx >> 5u;
    uint bitIdx  = idx & 31u;
    uint word    = (wordIdx == 0u) ? lo.x :
                   (wordIdx == 1u) ? lo.y :
                   (wordIdx == 2u) ? lo.z :
                   (wordIdx == 3u) ? lo.w :
                   (wordIdx == 4u) ? hi.x : hi.y;
    return ((word >> bitIdx) & 1u) != 0u;
}

bool IsCompositePartVisible(uint partIdx) {
    if (g_partVisHi.z == 0u || partIdx >= 192u) {
        return true;
    }
    return TestBit192(partIdx, g_partVisLo, g_partVisHi.xy);
}

bool IsWheelPart(uint partIdx) {
    return (partIdx < 192u) && TestBit192(partIdx, g_wheelMaskLo, g_wheelMaskHi.xy);
}

VSOut VS_CompositeVelocity(VSIn input) {
#if HAS_PARTS
#if BONE_IDX_FLOAT
    uint partIndex = min((uint)(input.partIdx.x * g_deformOffset.w + 0.5f), 191u);
#else
    uint partIndex = min((uint)input.partIdx.x, 191u);
#endif
    if (g_wheelMaskHi.w == 0u && !IsCompositePartVisible(partIndex)) {
        VSOut hidden;
        hidden.svPos   = float4(0.0f, 0.0f, 0.0f, 0.0f);
        hidden.currUvW = float3(0.0f, 0.0f, 0.0f);
        hidden.prevUvW = float3(0.0f, 0.0f, 0.0f);
        hidden.clipZW  = float2(0.0f, 0.0f);
        return hidden;
    }
#endif

    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;
#if HAS_DEFORM
    if (g_deformScale.w > 0.5f) {
        float3 currUvw = input.pos * g_deformScale.xyz + g_deformOffset.xyz;
        float  currW   = g_deformTex.SampleLevel(g_deformSamp, currUvw, 0.0f).x;
        currLocal = input.pos + input.deformDelta * currW;
    }
    if (g_prevDeformScale.w > 0.5f) {
        float3 prevUvw = input.pos * g_prevDeformScale.xyz + g_prevDeformOffset.xyz;
        float  prevW   = g_prevDeformTex.SampleLevel(g_deformSamp, prevUvw, 0.0f).x;
        prevLocal = input.pos + input.deformDelta * prevW;
    }
#endif
#if HAS_PROC_ANIM
    uint procMode = g_partVisHi.w;
    currLocal = EvalProcAnimLocal(procMode, currLocal, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(procMode, prevLocal, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel;
    float3 prevWorldRel;
#if HAS_PARTS
    if (g_wheelMaskHi.w != 0u) {
        uint clampedPart = min(partIndex, min(g_wheelMaskHi.w - 1u, 191u));
        uint idx = clampedPart * 3u;
        currWorldRel = Transform3x4(currLocal, g_currPartMats[idx], g_currPartMats[idx + 1u], g_currPartMats[idx + 2u]);
        if (g_wheelMaskHi.z != 0u || IsWheelPart(clampedPart)) {
            prevWorldRel = mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz;
        } else {
            prevWorldRel = Transform3x4(prevLocal, g_prevPartMats[idx], g_prevPartMats[idx + 1u], g_prevPartMats[idx + 2u]);
        }
    } else
#endif
    {
#if HAS_INSTANCED
        float3 baseCurr = Transform3x4(currLocal, input.instWorld0, input.instWorld1, input.instWorld2);
        float3 basePrev = Transform3x4(prevLocal, input.instWorld0, input.instWorld1, input.instWorld2);
        currWorldRel = mul(float4(baseCurr, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = (g_wheelMaskHi.z != 0u)
            ? mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz
            : mul(float4(basePrev, 1.0f), g_prevCrWorld).xyz;
#else
        currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = (g_wheelMaskHi.z != 0u)
            ? mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz
            : mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
#endif
    }

#if HAS_PROC_ANIM
    if (g_partVisHi.w == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif

    precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
    precise float3 gbCrPos    = gbWorldPos - g_viewCurrCamPos.xyz;
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
    o.clipZW   = o.svPos.zw;
    return o;
}
)";

inline constexpr char kHlslRigidVs[] = R"(
cbuffer RigidCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    uint   g_procAnimMode;
    uint3  g_pad;
};

struct VSIn {
    float3 pos : POSITION;
#if HAS_INSTANCED
    float4 instWorld0 : TEXCOORD1;
    float4 instWorld1 : TEXCOORD2;
    float4 instWorld2 : TEXCOORD3;
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

VSOut VS_RigidVelocity(VSIn input) {
    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;
#if HAS_PROC_ANIM
    currLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel;
    float3 prevWorldRel;
#if HAS_INSTANCED
    float3 currW = Transform3x4(currLocal, input.instWorld0, input.instWorld1, input.instWorld2);
    float3 prevW = Transform3x4(prevLocal, input.instWorld0, input.instWorld1, input.instWorld2);
    currWorldRel = currW - g_viewCurrCamPos.xyz;
    prevWorldRel = prevW - g_viewPrevCamPos.xyz;
#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 instN = float3(dot(input.normal, input.instWorld0.xyz), dot(input.normal, input.instWorld1.xyz), dot(input.normal, input.instWorld2.xyz));
        currWorldRel += EvalProcWiggleWorldDelta(currW, instN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevW, instN, input.color0.xyz, g_animParamsPrev);
    }
#endif
#else
    currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
    prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif
#endif
    precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
    precise float3 gbCrPos    = gbWorldPos - g_viewCurrCamPos.xyz;
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
    o.clipZW   = o.svPos.zw;
    return o;
}
)";

inline constexpr char kHlslSkinnedVs[] = R"(
cbuffer SkinnedCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    float4 g_currSvCamPos;
    float4 g_prevSvCamPos;
    uint   g_boneCount;
    float  g_boneIdxScale;
    uint   g_procAnimMode;
    uint   g_pad;
#if HAS_BONES
    float4 g_currBoneMats[256 * 3];
    float4 g_prevBoneMats[256 * 3];
#endif
};

struct VSIn {
    float3 pos : POSITION;
#if HAS_BONES
#if BONE_IDX_FLOAT
    float4 boneIdx0 : BLENDINDICES0;
#else
    uint4  boneIdx0 : BLENDINDICES0;
#endif
#if !SINGLE_BONE
    float4 boneWeight0 : BLENDWEIGHT0;
#endif
#if HAS_BONES8
#if BONE_IDX_FLOAT
    float4 boneIdx1 : BLENDINDICES1;
#else
    uint4  boneIdx1 : BLENDINDICES1;
#endif
    float4 boneWeight1 : BLENDWEIGHT1;
#endif
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

VSOut VS_SkinnedVelocity(VSIn input) {
    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;

#if HAS_PROC_ANIM
    currLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel = float3(0.0f, 0.0f, 0.0f);
    float3 prevWorldRel = float3(0.0f, 0.0f, 0.0f);
    bool   usedBones    = false;

#if HAS_BONES
    if (g_boneCount > 0u) {
        uint maxBoneIdx = g_boneCount - 1u;
#if SINGLE_BONE
#if BONE_IDX_FLOAT
        uint idx0 = min((uint)(input.boneIdx0.x * g_boneIdxScale + 0.5f), maxBoneIdx) * 3u;
#else
        uint idx0 = min((uint)input.boneIdx0.x, maxBoneIdx) * 3u;
#endif
        precise float3 currOrig = Transform3x4(currLocal, g_currBoneMats[idx0], g_currBoneMats[idx0 + 1u], g_currBoneMats[idx0 + 2u]);
        precise float3 prevOrig = Transform3x4(prevLocal, g_prevBoneMats[idx0], g_prevBoneMats[idx0 + 1u], g_prevBoneMats[idx0 + 2u]);
        precise float3 currCr   = currOrig - g_currSvCamPos.xyz;
        currWorldRel = currCr;
        prevWorldRel = prevOrig - g_prevSvCamPos.xyz;
        usedBones    = true;
#else
        // Match the native G-Buffer skinned vertex shader order (z, w, y, x) with mad()
        // accumulation and subtract the offset camera position afterward so bone matrices
        // stay in origin-relative space without world-space FP32 quantization.
        float wSum = dot(input.boneWeight0, float4(1.0f, 1.0f, 1.0f, 1.0f));
#if BONE_IDX_FLOAT
        uint4 bIdx0 = min((uint4)(input.boneIdx0.zwyx * g_boneIdxScale + 0.5f), maxBoneIdx.xxxx) * 3u;
#else
        uint4 bIdx0 = min((uint4)input.boneIdx0.zwyx, maxBoneIdx.xxxx) * 3u;
#endif
        float3 currOrig = input.boneWeight0.z * Transform3x4(currLocal, g_currBoneMats[bIdx0.x], g_currBoneMats[bIdx0.x + 1u], g_currBoneMats[bIdx0.x + 2u]);
        currOrig = mad(input.boneWeight0.w, Transform3x4(currLocal, g_currBoneMats[bIdx0.y], g_currBoneMats[bIdx0.y + 1u], g_currBoneMats[bIdx0.y + 2u]), currOrig);
        currOrig = mad(input.boneWeight0.y, Transform3x4(currLocal, g_currBoneMats[bIdx0.z], g_currBoneMats[bIdx0.z + 1u], g_currBoneMats[bIdx0.z + 2u]), currOrig);
        currOrig = mad(input.boneWeight0.x, Transform3x4(currLocal, g_currBoneMats[bIdx0.w], g_currBoneMats[bIdx0.w + 1u], g_currBoneMats[bIdx0.w + 2u]), currOrig);

        float3 prevOrig = input.boneWeight0.z * Transform3x4(prevLocal, g_prevBoneMats[bIdx0.x], g_prevBoneMats[bIdx0.x + 1u], g_prevBoneMats[bIdx0.x + 2u]);
        prevOrig = mad(input.boneWeight0.w, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.y], g_prevBoneMats[bIdx0.y + 1u], g_prevBoneMats[bIdx0.y + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight0.y, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.z], g_prevBoneMats[bIdx0.z + 1u], g_prevBoneMats[bIdx0.z + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight0.x, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.w], g_prevBoneMats[bIdx0.w + 1u], g_prevBoneMats[bIdx0.w + 2u]), prevOrig);
#if HAS_BONES8
        wSum += dot(input.boneWeight1, float4(1.0f, 1.0f, 1.0f, 1.0f));
#if BONE_IDX_FLOAT
        uint4 bIdx1 = min((uint4)(input.boneIdx1.zwyx * g_boneIdxScale + 0.5f), maxBoneIdx.xxxx) * 3u;
#else
        uint4 bIdx1 = min((uint4)input.boneIdx1.zwyx, maxBoneIdx.xxxx) * 3u;
#endif
        currOrig = mad(input.boneWeight1.z, Transform3x4(currLocal, g_currBoneMats[bIdx1.x], g_currBoneMats[bIdx1.x + 1u], g_currBoneMats[bIdx1.x + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.w, Transform3x4(currLocal, g_currBoneMats[bIdx1.y], g_currBoneMats[bIdx1.y + 1u], g_currBoneMats[bIdx1.y + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.y, Transform3x4(currLocal, g_currBoneMats[bIdx1.z], g_currBoneMats[bIdx1.z + 1u], g_currBoneMats[bIdx1.z + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.x, Transform3x4(currLocal, g_currBoneMats[bIdx1.w], g_currBoneMats[bIdx1.w + 1u], g_currBoneMats[bIdx1.w + 2u]), currOrig);

        prevOrig = mad(input.boneWeight1.z, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.x], g_prevBoneMats[bIdx1.x + 1u], g_prevBoneMats[bIdx1.x + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.w, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.y], g_prevBoneMats[bIdx1.y + 1u], g_prevBoneMats[bIdx1.y + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.y, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.z], g_prevBoneMats[bIdx1.z + 1u], g_prevBoneMats[bIdx1.z + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.x, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.w], g_prevBoneMats[bIdx1.w + 1u], g_prevBoneMats[bIdx1.w + 2u]), prevOrig);
#endif
        if (wSum >= 1e-4f) {
            precise float3 currCr = currOrig - g_currSvCamPos.xyz;
            currWorldRel = currCr;
            prevWorldRel = prevOrig - g_prevSvCamPos.xyz;
            usedBones    = true;
        } else {
            currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
            prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
        }
#endif
    } else
#endif
    {
        currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
    }

#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif

    precise float3 gbCrPos;
    if (usedBones) {
        gbCrPos = currWorldRel;
    } else {
        precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
        gbCrPos = gbWorldPos - g_viewCurrCamPos.xyz;
    }
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
    o.clipZW   = o.svPos.zw;
    return o;
}
)";


} // namespace ru::display::mv_detail
