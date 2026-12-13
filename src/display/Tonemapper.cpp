// SPDX-License-Identifier: MIT
#include "display/Tonemapper.h"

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
#include <intrin.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

// PostProcessSystem::drawTonemap (0x1405CE8B0..0x1405CF21A)
//   void __fastcall drawTonemap(void* ppDrawCtx, const void* tonemapParams)
constexpr uintptr_t kAddrDrawTonemap             = 0x1405CE8B0ULL;
constexpr uintptr_t kAddrDrawTonemapEnd          = 0x1405CF21AULL;
constexpr uintptr_t kAddrDrawFinalPostTonemapRet = 0x1405C4F45ULL;

constexpr uint8_t kSigDrawTonemap[16] = {
    0x48, 0x8B, 0xC4,       // mov rax, rsp
    0x48, 0x89, 0x58, 0x18, // mov qword ptr [rax + 0x18], rbx
    0x55,                   // push rbp
    0x56,                   // push rsi
    0x57,                   // push rdi
    0x41, 0x56,             // push r14
    0x41, 0x57,             // push r15
    0x48, 0x8D,             // lea rbp, [rax - 0x168] (first 2 bytes)
};

// Verified Frostbite PostProcessDrawContext / Dx11RenderContext / Dx11Texture offsets:
constexpr uintptr_t kOffPpDrawCtxInvWidth      = 0x0010ULL; // float 1/W
constexpr uintptr_t kOffPpDrawCtxInvHeight     = 0x0014ULL; // float 1/H
constexpr uintptr_t kOffPpDrawCtxViewport      = 0x0020ULL; // float[4]: x, y, w, h
constexpr uintptr_t kOffPpDrawCtxRenderContext = 0x0030ULL; // Dx11RenderContext*
constexpr uintptr_t kOffDx11CtxD3dContext      = 0x0018ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCurrentRt       = 0x0028ULL; // Dx11RenderTarget*
constexpr uintptr_t kOffDx11RtRtv0             = 0x0028ULL; // ID3D11RenderTargetView* rtv[0]
constexpr uintptr_t kOffDx11TextureSrv         = 0x00B0ULL; // ID3D11ShaderResourceView* m_srv

// Verified TonemapParams offsets (0x140 bytes, ctor 0x1405B71F0, consumer 0x1405CE8B0):
constexpr uintptr_t kOffTmMainTexture          = 0x0000ULL; // Dx11Texture*
constexpr uintptr_t kOffTmBloomTexture         = 0x0008ULL; // Dx11Texture*
constexpr uintptr_t kOffTmBloomScale           = 0x0010ULL; // float[3]
constexpr uintptr_t kOffTmColorScale           = 0x0030ULL; // float
constexpr uintptr_t kOffTmVignetteScale        = 0x0034ULL; // float[2]
constexpr uintptr_t kOffTmVignetteExponent     = 0x003CULL; // float
constexpr uintptr_t kOffTmVignetteOpacity      = 0x004CULL; // float (vignetteColor.w)
constexpr uintptr_t kOffTmTonemapMethod        = 0x0090ULL; // int32_t (0=Linear,1=Filmic,2=FilmicNeutral)
constexpr uintptr_t kOffTmChromoScale          = 0x0094ULL; // float
constexpr uintptr_t kOffTmChromoOffset         = 0x0098ULL; // float
constexpr uintptr_t kOffTmFilmGrainTexture     = 0x00D0ULL; // Dx11Texture*
constexpr uintptr_t kOffTmColorGradingTexture  = 0x00D8ULL; // Dx11Texture* (32^3 3D LUT)
constexpr uintptr_t kOffTmFilmGrainColorScale  = 0x00E0ULL; // float[3]
constexpr uintptr_t kOffTmFilmGrainScaleOffset = 0x00F0ULL; // float[4]
constexpr uintptr_t kOffTmFilmGrainLinear      = 0x0100ULL; // uint8_t
constexpr uintptr_t kOffTmDistortionTexture    = 0x0108ULL; // Dx11Texture*
constexpr uintptr_t kOffTmDistortionScaleOff   = 0x0110ULL; // float[4]
constexpr uintptr_t kOffTmIronsightsDofEnable  = 0x0128ULL; // uint8_t
constexpr uintptr_t kOffTmIronsightsDofTex     = 0x0130ULL; // Dx11Texture*
constexpr uintptr_t kOffTmIronsightsDofFade    = 0x0138ULL; // float
constexpr uintptr_t kOffTmIronsightsHdrComp    = 0x013CULL; // float

constexpr uint32_t kFlagBloom         = 1U << 0;
constexpr uint32_t kFlagColorGrading  = 1U << 1;
constexpr uint32_t kFlagFilmGrain     = 1U << 2;
constexpr uint32_t kFlagChromo        = 1U << 3;
constexpr uint32_t kFlagDistortion    = 1U << 4;
constexpr uint32_t kFlagIronsightsDof = 1U << 5;

// Fused 64x64x64 3D LUT dimensions and log2 shaper parameters.
// Exact analytic GT7 / AgX + Frostbite's 32^3 color grading LUT are fused in a CS pass
// (~7-8 us on rebuild, 0 us cached), leaving the fullscreen PS at ~25 DXBC slots and 3 SFU ops.
constexpr uint32_t kFusedLutDim  = 64U;
constexpr float    kGt7ShaperEps = 0.0025f;
constexpr float    kAgxShaperEps = 0.0020f;
constexpr float    kShaperHMax   = 16.0f;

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
// Constant Buffers & HLSL Shaders (Fused 64^3 3D LUT GT7 / AgX Combine Pass)
// ============================================================================

struct alignas(16) TonemapCombineCB {
    float    bloomScale[3]{};
    float    colorScale = 1.0f;

    float    vignetteScaleOffset[4]{};

    float    shaperParams[4]{}; // x = eps, y = hMax, z = coordScale, w = coordBias

    float    vignetteInvExp = 1.0f;
    float    chromoScale    = 0.0f;
    float    chromoOffsetU  = 0.0f;
    uint32_t flags          = 0U;

    float    distortionScaleOffset[4]{};

    float    ironsightsFade       = 0.0f;
    float    ironsightsInvHdrComp = 1.0f;
    float    pad0                 = 0.0f;
    float    pad1                 = 0.0f;

    float    filmGrainColorScale[3]{};
    float    pad2 = 0.0f;

    float    filmGrainScaleOffset[4]{};
};
static_assert(sizeof(TonemapCombineCB) == 128, "TonemapCombineCB size mismatch");

struct alignas(16) TonemapBakeCB {
    uint32_t lutDim          = kFusedLutDim;
    uint32_t useColorGrading = 1U;
    float    shaperEps       = kGt7ShaperEps;
    float    logLo           = 0.0f;

    float    logSpan = 1.0f;
    float    pad[3]{};
};
static_assert(sizeof(TonemapBakeCB) == 32, "TonemapBakeCB size mismatch");

constexpr char kTonemapCombineHlsl[] = R"HLSL(
// Fused 64^3 3D LUT Gran Turismo 7 (Rec.2020 GTToneMappingCurveV2) & AgX Combine Pass.
// Compute shaders bake exact analytic GT7 / AgX + Frostbite's 32^3 Color Grading LUT into
// a 64^3 R10G10B10A2_UNORM (or RGBA8_UNORM fallback) 3D LUT; pixel shaders perform a single
// log2 shaper + trilinear 3D lookup (~25 DXBC slots, 3 SFU ops for tonemapping).

Texture2D<float4> gMainTex       : register(t0);
Texture2D<float4> gBloomTex      : register(t1);
Texture3D<float4> gColorLutTex   : register(t2); // CS: Frostbite 32^3 LUT | PS: baked 64^3 fused LUT
Texture2D<float4> gFilmGrainTex  : register(t3);
Texture2D<float4> gDistortionTex : register(t4);
Texture2D<float4> gIronsightsTex : register(t5);

RWTexture3D<unorm float4> gOutLut3D : register(u0);

SamplerState gMainSampler  : register(s0);
SamplerState gLinearClamp  : register(s1);
SamplerState gGrainSampler : register(s2);

cbuffer TonemapCombineParams : register(b0)
{
    float3 gBloomScale;
    float  gColorScale;

    float4 gVignetteScaleOffset;

    float4 gShaperParams; // x = eps, y = hMax, z = coordScale, w = coordBias

    float  gVignetteInvExp;
    float  gChromoScale;
    float  gChromoOffsetU;
    uint   gFlags;

    float4 gDistortionScaleOffset;

    float  gIronsightsFade;
    float  gIronsightsInvHdrComp;
    float  gPad0;
    float  gPad1;

    float3 gFilmGrainColorScale;
    float  gPad2;

    float4 gFilmGrainScaleOffset;
};

cbuffer TonemapBakeParams : register(b1)
{
    uint   gLutDim;
    uint   gUseColorGrading;
    float  gBakeShaperEps;
    float  gBakeLogLo;

    float  gBakeLogSpan;
    float3 gBakePad;
};

static const uint FLAG_BLOOM          = 1u << 0;
static const uint FLAG_COLOR_GRADING  = 1u << 1;
static const uint FLAG_FILM_GRAIN     = 1u << 2;
static const uint FLAG_CHROMO         = 1u << 3;
static const uint FLAG_DISTORTION     = 1u << 4;
static const uint FLAG_IRONSIGHTS_DOF = 1u << 5;

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VS_FullscreenTriangle(uint vertexId : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv  = uv;
    return o;
}

// ============================================================================
// Exact Analytic GT7 & AgX Operators (Executed in 64^3 Compute Bake)
// ============================================================================

float3 Rec709ToRec2020(float3 c)
{
    return float3(
        dot(c, float3(0.6274038959, 0.3292830384, 0.0433130657)),
        dot(c, float3(0.0690972894, 0.9195403951, 0.0113623156)),
        dot(c, float3(0.0163914389, 0.0880133079, 0.8955952532))
    );
}

float3 Rec2020ToRec709(float3 c)
{
    return float3(
        dot(c, float3( 1.6604910021, -0.5876411388, -0.0728498633)),
        dot(c, float3(-0.1245504745,  1.1328998971, -0.0083494226)),
        dot(c, float3(-0.0181507634, -0.1005788980,  1.1187296614))
    );
}

// GTToneMappingCurveV2 tuned for NFS Rivals (peak = 2.5 = 250 nits,
// alpha = 0.005, linearSection = 0.22, midPoint = 0.538, toeStrength = 1.07, pure gamma 2.2 OETF).
// Toe 1.07 cancels pure gamma 2.2's dark-end lift vs vanilla sqrt so night shadows match Default,
// while keeping wide highlight headroom (x_clip = 10.9411 fb = HDR 5.82 @ 1.88x gain).
float EvaluateGt7CurveV2(float x)
{
    if (x <= 0.0)
    {
        return 0.0;
    }
    if (x < 0.55)
    {
        float ratio     = x * (1.0 / 0.538);
        float t         = saturate(ratio);
        float wLinear   = t * t * (3.0 - 2.0 * t);
        float toeMapped = 0.538 * pow(max(ratio, 1e-30), 1.07);
        return lerp(toeMapped, x, wLinear);
    }
    // k = 0.7839195980, kA = 2.5097989950, kB = -2.5947312277, kC = -0.5102564103
    return 2.5097989950 - 2.5947312277 * exp(x * -0.5102564103);
}

float3 ApplyGt7TonemapSdr(float3 hdrRec709)
{
    static const float kExposureGain = 1.88;
    static const float kPeakFb       = 2.5;
    static const float kSdrScale     = 0.4; // 1.0 / 2.5

    float3 rgb2020 = max(Rec709ToRec2020(max(hdrRec709, 0.0) * kExposureGain), 0.0);
    float3 mapped2020 = float3(
        EvaluateGt7CurveV2(rgb2020.r),
        EvaluateGt7CurveV2(rgb2020.g),
        EvaluateGt7CurveV2(rgb2020.b)
    );
    float3 sdr2020 = min(mapped2020, kPeakFb) * kSdrScale;
    float3 cl      = saturate(Rec2020ToRec709(sdr2020));
    return (cl > 0.0) ? pow(max(cl, 1e-30), 1.0 / 2.2) : 0.0;
}

// AgX (Troy Sobotka inset/outset gamut transform + analytic log2 sigmoid) tuned for NFS Rivals:
//   minEV = -11.5, maxEV = +2.8 (white clip @ HDR 6.96), pivot MiddleGray = 0.25 -> 0.468,
//   slope = 1.88, toePower = 1.25, shoulderPower = 2.60. Row-normalized matrices (exact D65 white).
float EvaluateAgxSigmoid(float v)
{
    static const float kMinEv    = -11.5;
    static const float kMaxEv    =  2.8;
    static const float kInvSpan  =  0.0699300699; // 1 / 14.3
    static const float kX0       =  0.6643356643; // (log2(0.25) - minEV) / 14.3
    static const float kY0       =  0.468;
    static const float kSlope    =  1.88;
    static const float kToeDen   =  4.0170940171; // slope / y0
    static const float kPToe     =  1.25;
    static const float kInvPToe  =  0.8;          // 1 / 1.25
    static const float kShdDen   =  3.5338345865; // slope / (1 - y0)
    static const float kPShd     =  2.60;
    static const float kInvPShd  =  0.3846153846; // 1 / 2.60
    static const float kLo       =  0.0870041327;
    static const float kInvRange =  1.2185251327; // 1 / (hi - lo)

    float lv = clamp(log2(max(v, 1e-10)), kMinEv, kMaxEv);
    float x  = (lv - kMinEv) * kInvSpan;
    float y;
    if (x < kX0)
    {
        float dx = kX0 - x;
        float d  = dx * kToeDen;
        float p  = (d > 0.0) ? pow(max(d, 1e-30), kPToe) : 0.0;
        y = kY0 - (kSlope * dx) * pow(1.0 + p, -kInvPToe);
    }
    else
    {
        float dx = x - kX0;
        float d  = dx * kShdDen;
        float p  = (d > 0.0) ? pow(max(d, 1e-30), kPShd) : 0.0;
        y = kY0 + (kSlope * dx) * pow(1.0 + p, -kInvPShd);
    }
    return saturate((y - kLo) * kInvRange);
}

float3 ApplyAgxTonemapSdr(float3 hdrRec709)
{
    float3 c = max(hdrRec709, 0.0);
    float3 inset = float3(
        dot(c, float3(0.8423641575, 0.0784229025, 0.0792129399)),
        dot(c, float3(0.0423298082, 0.8785011356, 0.0791690562)),
        dot(c, float3(0.0423776793, 0.0784373471, 0.8791849736))
    );
    float3 sig = float3(
        EvaluateAgxSigmoid(inset.r),
        EvaluateAgxSigmoid(inset.g),
        EvaluateAgxSigmoid(inset.b)
    );
    float3 outset = float3(
        dot(sig, float3( 1.1970422683, -0.0980172550, -0.0990250133)),
        dot(sig, float3(-0.0529040673,  1.1518605166, -0.0989564493)),
        dot(sig, float3(-0.0529788612, -0.0980398231,  1.1510186844))
    );
    return saturate(outset);
}

float3 InvertLogShaper(uint3 dtid)
{
    float3 u = float3(dtid) / float(gLutDim - 1u);
    return max(exp2(gBakeLogLo + u * gBakeLogSpan) - gBakeShaperEps, 0.0);
}

[numthreads(4, 4, 4)]
void CS_BakeGt7Lut(uint3 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= gLutDim))
    {
        return;
    }
    float3 hdr = InvertLogShaper(dtid);
    float3 ldr = ApplyGt7TonemapSdr(hdr);
    if (gUseColorGrading != 0u)
    {
        ldr = gColorLutTex.SampleLevel(gLinearClamp, ldr * 0.96875 + 0.015625, 0).rgb;
    }
    gOutLut3D[dtid] = float4(ldr, 1.0);
}

[numthreads(4, 4, 4)]
void CS_BakeAgxLut(uint3 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= gLutDim))
    {
        return;
    }
    float3 hdr = InvertLogShaper(dtid);
    float3 ldr = ApplyAgxTonemapSdr(hdr);
    if (gUseColorGrading != 0u)
    {
        ldr = gColorLutTex.SampleLevel(gLinearClamp, ldr * 0.96875 + 0.015625, 0).rgb;
    }
    gOutLut3D[dtid] = float4(ldr, 1.0);
}

// ============================================================================
// Fullscreen Combine Pixel Shaders (Shared by GT7 and AgX via Fused 64^3 LUT)
// ============================================================================

float3 SampleFusedTonemapLut(float3 hdr)
{
    float3 lutCoord = log2(clamp(hdr, 0.0, gShaperParams.y) + gShaperParams.x) * gShaperParams.z + gShaperParams.w;
    return gColorLutTex.SampleLevel(gLinearClamp, lutCoord, 0).rgb;
}

// Static branch-free fast path for steady-state gameplay (Bloom + [Fused ColorGrading] + FilmGrain).
float4 PS_TonemapFusedFast07(VSOut input) : SV_Target0
{
    float2 uv   = input.uv;
    float2 vPos = uv * gVignetteScaleOffset.xy + gVignetteScaleOffset.zw;
    float  vRad = max(1.0 - dot(vPos, vPos), 0.0);
    float  vig  = (vRad > 0.0) ? pow(vRad, gVignetteInvExp) : 0.0;

    float3 color = gMainTex.SampleLevel(gMainSampler, uv, 0).rgb;
    float3 bloom = gBloomTex.SampleLevel(gLinearClamp, uv, 0).rgb;
    float3 hdr   = (color + bloom * gBloomScale) * (gColorScale * vig);

    float3 ldr = SampleFusedTonemapLut(hdr);

    float2 gUv = uv * gFilmGrainScaleOffset.xy + gFilmGrainScaleOffset.zw;
    float  n   = gFilmGrainTex.SampleLevel(gGrainSampler, gUv, 0).r - 0.5;
    ldr += n * gFilmGrainColorScale;

    return float4(ldr, dot(ldr, float3(0.299, 0.587, 0.114)));
}

// Full-feature path for optional Distortion, Chromostereopsis, Ironsights DoF, or disabled Bloom/Grain.
float4 PS_TonemapFusedUber(VSOut input) : SV_Target0
{
    float2 uv  = input.uv;
    float2 uvD = uv;

    if ((gFlags & FLAG_DISTORTION) != 0u)
    {
        float2 dist = gDistortionTex.SampleLevel(gLinearClamp, uv, 0).xy;
        uvD += dist * gDistortionScaleOffset.xy + gDistortionScaleOffset.zw;
    }

    float gShift = 0.0;
    float bShift = 0.0;
    if ((gFlags & FLAG_CHROMO) != 0u)
    {
        float2 fromCenter = uvD - 0.5;
        gShift = gMainTex.SampleLevel(gMainSampler, uvD + fromCenter * gChromoOffsetU, 0).g;
        bShift = gMainTex.SampleLevel(gMainSampler, uvD - fromCenter * gChromoOffsetU, 0).b;
    }

    float3 color = gMainTex.SampleLevel(gMainSampler, uvD, 0).rgb;
    float3 bloom = float3(0.0, 0.0, 0.0);
    if ((gFlags & FLAG_BLOOM) != 0u)
    {
        bloom = gBloomTex.SampleLevel(gLinearClamp, uvD, 0).rgb;
    }

    if ((gFlags & FLAG_IRONSIGHTS_DOF) != 0u)
    {
        float4 isDof = gIronsightsTex.SampleLevel(gLinearClamp, uv, 0);
        float3 isHdr = (isDof.rgb * isDof.rgb) * gIronsightsInvHdrComp;
        float  isW   = isDof.a * gIronsightsFade;
        color = lerp(color, isHdr, isW);
    }

    if ((gFlags & FLAG_CHROMO) != 0u)
    {
        color.g = lerp(color.g, gShift, gChromoScale);
        color.b = lerp(color.b, bShift, gChromoScale);
    }

    float2 vPos = uv * gVignetteScaleOffset.xy + gVignetteScaleOffset.zw;
    float  vRad = max(1.0 - dot(vPos, vPos), 0.0);
    float  vig  = (vRad > 0.0) ? pow(vRad, gVignetteInvExp) : 0.0;
    float3 hdr  = (color + bloom * gBloomScale) * (gColorScale * vig);

    float3 ldr = SampleFusedTonemapLut(hdr);

    if ((gFlags & FLAG_FILM_GRAIN) != 0u)
    {
        float2 gUv = uv * gFilmGrainScaleOffset.xy + gFilmGrainScaleOffset.zw;
        float  n   = gFilmGrainTex.SampleLevel(gGrainSampler, gUv, 0).r - 0.5;
        ldr += n * gFilmGrainColorScale;
    }

    return float4(ldr, dot(ldr, float3(0.299, 0.587, 0.114)));
}
)HLSL";

// ============================================================================
// Persistent Hook & D3D11 State (Zero thread_local, Zero std::mutex)
// ============================================================================

ru::NoDestruct<SafetyHookInline> g_drawTonemapHook{};
std::atomic<bool>                g_installed{false};
std::atomic<bool>                g_shuttingDown{false};
std::atomic<uint32_t>            g_activeHookCalls{0};

std::atomic<int>      g_globalMode{static_cast<int>(TonemapperMode::Default)};
std::atomic<int>      g_photoModeOverride{static_cast<int>(TonemapperOverride::None)};
std::atomic<bool>     g_colorGradingTrackerActive{false};
std::atomic<uint64_t> g_colorGradingLutGen{1ULL};

ru::seh::FaultSite g_sehFaultSite{"Tonemapper::ExtractInputs"};

SRWLOCK                  g_d3dLock         = SRWLOCK_INIT;
HMODULE                  g_d3dCompiler     = nullptr;
ID3D11Device*            g_device          = nullptr;
bool                     g_compileFailed   = false;
uint64_t                 g_resourceEpoch   = 0ULL;
DXGI_FORMAT              g_fusedLutFormat  = DXGI_FORMAT_UNKNOWN;

ID3D11VertexShader*      g_vs              = nullptr;
ID3D11ComputeShader*     g_csBakeGt7       = nullptr;
ID3D11ComputeShader*     g_csBakeAgx       = nullptr;
ID3D11PixelShader*       g_psFusedFast07   = nullptr;
ID3D11PixelShader*       g_psFusedUber     = nullptr;
ID3D11Buffer*            g_cb0             = nullptr;
ID3D11Buffer*            g_cbBake          = nullptr;
ID3D11Texture3D*         g_fusedLutTex     = nullptr;
ID3D11ShaderResourceView*  g_fusedLutSrv   = nullptr;
ID3D11UnorderedAccessView* g_fusedLutUav   = nullptr;
ID3D11SamplerState*      g_pointClamp      = nullptr;
ID3D11SamplerState*      g_linearClamp     = nullptr;
ID3D11SamplerState*      g_pointWrap       = nullptr;
ID3D11SamplerState*      g_linearWrap      = nullptr;
ID3D11RasterizerState*   g_rsState         = nullptr;
ID3D11DepthStencilState* g_dsState         = nullptr;
ID3D11BlendState*        g_bsState         = nullptr;

// Protected by g_d3dLock: tracks what is currently baked into g_fusedLutTex.
bool                      g_cachedLutValid    = false;
TonemapperMode            g_cachedLutMode     = TonemapperMode::Default;
ID3D11ShaderResourceView* g_cachedColorLutSrv = nullptr;
uint64_t                  g_cachedColorLutGen = 0ULL;

std::atomic<int> g_lastLoggedActiveMode{-1};

template <typename T>
void SafeRelease(T*& ptr) noexcept {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

void ReleaseAllD3DResourcesLocked() noexcept {
    SafeRelease(g_bsState);
    SafeRelease(g_dsState);
    SafeRelease(g_rsState);
    SafeRelease(g_linearWrap);
    SafeRelease(g_pointWrap);
    SafeRelease(g_linearClamp);
    SafeRelease(g_pointClamp);
    SafeRelease(g_fusedLutUav);
    SafeRelease(g_fusedLutSrv);
    SafeRelease(g_fusedLutTex);
    SafeRelease(g_cbBake);
    SafeRelease(g_cb0);
    SafeRelease(g_psFusedUber);
    SafeRelease(g_psFusedFast07);
    SafeRelease(g_csBakeAgx);
    SafeRelease(g_csBakeGt7);
    SafeRelease(g_vs);
    g_device            = nullptr;
    g_fusedLutFormat    = DXGI_FORMAT_UNKNOWN;
    g_cachedLutValid    = false;
    g_cachedLutMode     = TonemapperMode::Default;
    g_cachedColorLutSrv = nullptr;
    g_cachedColorLutGen = 0ULL;
    ++g_resourceEpoch;
}

bool CompileShader(
    FnD3DCompile fnCompile,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob) noexcept {
    outBlob = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = fnCompile(
        kTonemapCombineHlsl,
        sizeof(kTonemapCombineHlsl) - 1,
        "TonemapCombine.hlsl",
        nullptr,
        nullptr,
        entryPoint,
        target,
        0x8000u, // D3DCOMPILE_OPTIMIZATION_LEVEL3
        0,
        &outBlob,
        &errors);
    if (FAILED(hr) || !outBlob) {
        const char* errText = (errors && errors->GetBufferPointer())
                                  ? static_cast<const char*>(errors->GetBufferPointer())
                                  : "(no compiler message)";
        log::Error("Tonemapper: D3DCompile(%s, %s) failed (hr=0x%08lX): %s",
                   entryPoint, target, static_cast<unsigned long>(hr), errText);
        SafeRelease(errors);
        SafeRelease(outBlob);
        return false;
    }
    SafeRelease(errors);
    return true;
}

bool TryCreateFusedLut3DLocked(ID3D11Device* device, DXGI_FORMAT fmt) noexcept {
    D3D11_TEXTURE3D_DESC td{};
    td.Width     = kFusedLutDim;
    td.Height    = kFusedLutDim;
    td.Depth     = kFusedLutDim;
    td.MipLevels = 1;
    td.Format    = fmt;
    td.Usage     = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    ID3D11Texture3D* tex = nullptr;
    if (FAILED(device->CreateTexture3D(&td, nullptr, &tex)) || !tex) {
        return false;
    }
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(device->CreateShaderResourceView(tex, nullptr, &srv)) || !srv) {
        SafeRelease(tex);
        return false;
    }
    ID3D11UnorderedAccessView* uav = nullptr;
    if (FAILED(device->CreateUnorderedAccessView(tex, nullptr, &uav)) || !uav) {
        SafeRelease(srv);
        SafeRelease(tex);
        return false;
    }
    g_fusedLutTex    = tex;
    g_fusedLutSrv    = srv;
    g_fusedLutUav    = uav;
    g_fusedLutFormat = fmt;
    return true;
}

bool EnsureShadersAndStatesLocked(ID3D11Device* device) noexcept {
    if (!device) {
        return false;
    }
    if (g_device == device && g_vs && g_csBakeGt7 && g_csBakeAgx &&
        g_psFusedFast07 && g_psFusedUber && g_cb0 && g_cbBake &&
        g_fusedLutTex && g_fusedLutSrv && g_fusedLutUav &&
        g_pointClamp && g_linearClamp && g_pointWrap && g_linearWrap &&
        g_rsState && g_dsState && g_bsState) {
        return true;
    }
    if (g_compileFailed && g_device == device) {
        return false;
    }

    ReleaseAllD3DResourcesLocked();
    g_device        = device;
    g_compileFailed = false;

    if (!g_d3dCompiler) {
        g_d3dCompiler = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!g_d3dCompiler) {
            g_d3dCompiler = LoadLibraryW(L"d3dcompiler_47.dll");
        }
        if (!g_d3dCompiler) {
            log::Error("Tonemapper: failed to load d3dcompiler_47.dll (err=%lu).", GetLastError());
            g_compileFailed = true;
            return false;
        }
    }

    auto fnCompile = reinterpret_cast<FnD3DCompile>(GetProcAddress(g_d3dCompiler, "D3DCompile"));
    if (!fnCompile) {
        log::Error("Tonemapper: D3DCompile export missing in d3dcompiler_47.dll.");
        g_compileFailed = true;
        return false;
    }

    ID3DBlob* vsBlob       = nullptr;
    ID3DBlob* csGt7Blob    = nullptr;
    ID3DBlob* csAgxBlob    = nullptr;
    ID3DBlob* psFast07Blob = nullptr;
    ID3DBlob* psUberBlob   = nullptr;
    if (!CompileShader(fnCompile, "VS_FullscreenTriangle", "vs_5_0", vsBlob) ||
        !CompileShader(fnCompile, "CS_BakeGt7Lut", "cs_5_0", csGt7Blob) ||
        !CompileShader(fnCompile, "CS_BakeAgxLut", "cs_5_0", csAgxBlob) ||
        !CompileShader(fnCompile, "PS_TonemapFusedFast07", "ps_5_0", psFast07Blob) ||
        !CompileShader(fnCompile, "PS_TonemapFusedUber", "ps_5_0", psUberBlob)) {
        SafeRelease(psUberBlob);
        SafeRelease(psFast07Blob);
        SafeRelease(csAgxBlob);
        SafeRelease(csGt7Blob);
        SafeRelease(vsBlob);
        g_compileFailed = true;
        return false;
    }

    HRESULT hr = device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_vs);
    SafeRelease(vsBlob);
    if (SUCCEEDED(hr) && g_vs) {
        hr = device->CreateComputeShader(csGt7Blob->GetBufferPointer(), csGt7Blob->GetBufferSize(), nullptr, &g_csBakeGt7);
    }
    SafeRelease(csGt7Blob);
    if (SUCCEEDED(hr) && g_csBakeGt7) {
        hr = device->CreateComputeShader(csAgxBlob->GetBufferPointer(), csAgxBlob->GetBufferSize(), nullptr, &g_csBakeAgx);
    }
    SafeRelease(csAgxBlob);
    if (SUCCEEDED(hr) && g_csBakeAgx) {
        hr = device->CreatePixelShader(psFast07Blob->GetBufferPointer(), psFast07Blob->GetBufferSize(), nullptr, &g_psFusedFast07);
    }
    SafeRelease(psFast07Blob);
    if (SUCCEEDED(hr) && g_psFusedFast07) {
        hr = device->CreatePixelShader(psUberBlob->GetBufferPointer(), psUberBlob->GetBufferSize(), nullptr, &g_psFusedUber);
    }
    SafeRelease(psUberBlob);

    if (FAILED(hr) || !g_vs || !g_csBakeGt7 || !g_csBakeAgx || !g_psFusedFast07 || !g_psFusedUber) {
        log::Error("Tonemapper: failed to create DX11 shader objects (hr=0x%08lX).", static_cast<unsigned long>(hr));
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth      = sizeof(TonemapCombineCB);
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &g_cb0)) || !g_cb0) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    cbDesc.ByteWidth = sizeof(TonemapBakeCB);
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &g_cbBake)) || !g_cbBake) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    // Prefer 10-bit R10G10B10A2_UNORM for the 64^3 fused LUT; fall back to mandatory RGBA8_UNORM on legacy FL 11.0 GPUs.
    if (!TryCreateFusedLut3DLocked(device, DXGI_FORMAT_R10G10B10A2_UNORM) &&
        !TryCreateFusedLut3DLocked(device, DXGI_FORMAT_R8G8B8A8_UNORM)) {
        log::Error("Tonemapper: failed to create 64^3 fused 3D LUT texture/UAV.");
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    auto createSampler = [&](D3D11_FILTER filter, D3D11_TEXTURE_ADDRESS_MODE addr, ID3D11SamplerState*& out) -> bool {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter         = filter;
        sd.AddressU       = addr;
        sd.AddressV       = addr;
        sd.AddressW       = addr;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD         = 0.0f;
        sd.MaxLOD         = D3D11_FLOAT32_MAX;
        return SUCCEEDED(device->CreateSamplerState(&sd, &out)) && out != nullptr;
    };

    if (!createSampler(D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP, g_pointClamp) ||
        !createSampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, g_linearClamp) ||
        !createSampler(D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP, g_pointWrap) ||
        !createSampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP, g_linearWrap)) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode        = D3D11_FILL_SOLID;
    rsDesc.CullMode        = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = FALSE;
    if (FAILED(device->CreateRasterizerState(&rsDesc, &g_rsState)) || !g_rsState) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable    = FALSE;
    dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsDesc.StencilEnable  = FALSE;
    if (FAILED(device->CreateDepthStencilState(&dsDesc, &g_dsState)) || !g_dsState) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    D3D11_BLEND_DESC bsDesc{};
    bsDesc.RenderTarget[0].BlendEnable           = FALSE;
    bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bsDesc, &g_bsState)) || !g_bsState) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        return false;
    }

    log::Info("Tonemapper: compiled fused 64^3 3D LUT (%s) GT7 / AgX DX11 Combine pipeline.",
              (g_fusedLutFormat == DXGI_FORMAT_R10G10B10A2_UNORM) ? "R10G10B10A2" : "RGBA8");
    return true;
}

struct PipelineSnapshot {
    uint64_t                   epoch         = 0ULL;
    ID3D11VertexShader*        vs            = nullptr;
    ID3D11ComputeShader*       csBakeGt7     = nullptr;
    ID3D11ComputeShader*       csBakeAgx     = nullptr;
    ID3D11PixelShader*         psFusedFast07 = nullptr;
    ID3D11PixelShader*         psFusedUber   = nullptr;
    ID3D11Buffer*              cb0           = nullptr;
    ID3D11Buffer*              cbBake        = nullptr;
    ID3D11ShaderResourceView*  fusedLutSrv   = nullptr;
    ID3D11UnorderedAccessView* fusedLutUav   = nullptr;
    ID3D11SamplerState*        pointClamp    = nullptr;
    ID3D11SamplerState*        linearClamp   = nullptr;
    ID3D11SamplerState*        pointWrap     = nullptr;
    ID3D11SamplerState*        linearWrap    = nullptr;
    ID3D11RasterizerState*     rs            = nullptr;
    ID3D11DepthStencilState*   ds            = nullptr;
    ID3D11BlendState*          bs            = nullptr;

    ~PipelineSnapshot() noexcept {
        SafeRelease(bs);
        SafeRelease(ds);
        SafeRelease(rs);
        SafeRelease(linearWrap);
        SafeRelease(pointWrap);
        SafeRelease(linearClamp);
        SafeRelease(pointClamp);
        SafeRelease(fusedLutUav);
        SafeRelease(fusedLutSrv);
        SafeRelease(cbBake);
        SafeRelease(cb0);
        SafeRelease(psFusedUber);
        SafeRelease(psFusedFast07);
        SafeRelease(csBakeAgx);
        SafeRelease(csBakeGt7);
        SafeRelease(vs);
    }

    PipelineSnapshot() = default;
    PipelineSnapshot(const PipelineSnapshot&) = delete;
    PipelineSnapshot& operator=(const PipelineSnapshot&) = delete;
};

bool AcquirePipelineSnapshot(
    ID3D11Device* device,
    TonemapperMode mode,
    ID3D11ShaderResourceView* colorLutSrv,
    uint64_t colorLutGen,
    bool trackerActive,
    PipelineSnapshot& out,
    bool& outNeedsBake) noexcept {
    bool ok = false;
    outNeedsBake = true;
    AcquireSRWLockExclusive(&g_d3dLock);
    if (EnsureShadersAndStatesLocked(device)) {
        out.epoch         = g_resourceEpoch;
        out.vs            = g_vs;            out.vs->AddRef();
        out.csBakeGt7     = g_csBakeGt7;     out.csBakeGt7->AddRef();
        out.csBakeAgx     = g_csBakeAgx;     out.csBakeAgx->AddRef();
        out.psFusedFast07 = g_psFusedFast07; out.psFusedFast07->AddRef();
        out.psFusedUber   = g_psFusedUber;   out.psFusedUber->AddRef();
        out.cb0           = g_cb0;           out.cb0->AddRef();
        out.cbBake        = g_cbBake;        out.cbBake->AddRef();
        out.fusedLutSrv   = g_fusedLutSrv;   out.fusedLutSrv->AddRef();
        out.fusedLutUav   = g_fusedLutUav;   out.fusedLutUav->AddRef();
        out.pointClamp    = g_pointClamp;    out.pointClamp->AddRef();
        out.linearClamp   = g_linearClamp;   out.linearClamp->AddRef();
        out.pointWrap     = g_pointWrap;     out.pointWrap->AddRef();
        out.linearWrap    = g_linearWrap;    out.linearWrap->AddRef();
        out.rs            = g_rsState;       out.rs->AddRef();
        out.ds            = g_dsState;       out.ds->AddRef();
        out.bs            = g_bsState;       out.bs->AddRef();

        // Skip re-baking when the exact (mode, Frostbite LUT SRV, ColorGradingUpdater generation)
        // is already baked into g_fusedLutTex. If the ColorGradingUpdater hook is inactive
        // (e.g. PhotoMode disabled), always re-bake (~7 us) so zone transitions stay live.
        const bool cacheHit =
            trackerActive &&
            g_cachedLutValid &&
            (g_cachedLutMode == mode) &&
            (g_cachedColorLutSrv == colorLutSrv) &&
            (g_cachedColorLutGen == colorLutGen);
        outNeedsBake = !cacheHit;
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    return ok;
}

void CommitFusedLutCache(
    uint64_t expectedEpoch,
    TonemapperMode mode,
    ID3D11ShaderResourceView* colorLutSrv,
    uint64_t colorLutGen) noexcept {
    AcquireSRWLockExclusive(&g_d3dLock);
    if (g_resourceEpoch == expectedEpoch) {
        g_cachedLutValid    = true;
        g_cachedLutMode     = mode;
        g_cachedColorLutSrv = colorLutSrv;
        g_cachedColorLutGen = colorLutGen;
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
}

struct ScopedD3D11ComputeState {
    ID3D11DeviceContext*       ctx  = nullptr;
    ID3D11ComputeShader*       cs   = nullptr;
    ID3D11Buffer*              cb1  = nullptr;
    ID3D11ShaderResourceView*  srv2 = nullptr;
    ID3D11SamplerState*        smp1 = nullptr;
    ID3D11UnorderedAccessView* uav0 = nullptr;

    explicit ScopedD3D11ComputeState(ID3D11DeviceContext* c) noexcept : ctx(c) {
        if (!ctx) {
            return;
        }
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->CSGetConstantBuffers(1, 1, &cb1);
        ctx->CSGetShaderResources(2, 1, &srv2);
        ctx->CSGetSamplers(1, 1, &smp1);
        ctx->CSGetUnorderedAccessViews(0, 1, &uav0);
    }

    ~ScopedD3D11ComputeState() noexcept {
        if (!ctx) {
            return;
        }
        ID3D11UnorderedAccessView* const nullUav = nullptr;
        ID3D11ShaderResourceView* const  nullSrv = nullptr;
        constexpr UINT kKeepCount = ~0U;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, &kKeepCount);
        ctx->CSSetShaderResources(2, 1, &nullSrv);

        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetConstantBuffers(1, 1, &cb1);
        ctx->CSSetShaderResources(2, 1, &srv2);
        ctx->CSSetSamplers(1, 1, &smp1);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav0, &kKeepCount);

        SafeRelease(uav0);
        SafeRelease(smp1);
        SafeRelease(srv2);
        SafeRelease(cb1);
        SafeRelease(cs);
    }

    ScopedD3D11ComputeState(const ScopedD3D11ComputeState&) = delete;
    ScopedD3D11ComputeState& operator=(const ScopedD3D11ComputeState&) = delete;
};

struct ScopedD3D11State {
    ID3D11DeviceContext* ctx = nullptr;

    ID3D11VertexShader*       vs   = nullptr;
    ID3D11PixelShader*        ps   = nullptr;
    ID3D11GeometryShader*     gs   = nullptr;
    ID3D11HullShader*         hs   = nullptr;
    ID3D11DomainShader*       ds   = nullptr;
    ID3D11InputLayout*        il   = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

    ID3D11BlendState*         blend = nullptr;
    float                     blendFactor[4]{};
    UINT                      sampleMask = 0xFFFFFFFFU;
    ID3D11DepthStencilState*  depthStencil = nullptr;
    UINT                      stencilRef = 0;
    ID3D11RasterizerState*    rasterizer = nullptr;

    ID3D11RenderTargetView*   rtv0 = nullptr;
    ID3D11DepthStencilView*   dsv  = nullptr;
    UINT                      numViewports = 1;
    D3D11_VIEWPORT            viewport{};

    ID3D11ShaderResourceView* psSrvs[6]{};
    ID3D11SamplerState*       psSamplers[3]{};
    ID3D11Buffer*             psCb0 = nullptr;

    explicit ScopedD3D11State(ID3D11DeviceContext* c) noexcept : ctx(c) {
        if (!ctx) {
            return;
        }
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        ctx->IAGetInputLayout(&il);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->OMGetBlendState(&blend, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&depthStencil, &stencilRef);
        ctx->RSGetState(&rasterizer);
        ctx->OMGetRenderTargets(1, &rtv0, &dsv);
        ctx->RSGetViewports(&numViewports, &viewport);
        ctx->PSGetShaderResources(0, 6, psSrvs);
        ctx->PSGetSamplers(0, 3, psSamplers);
        ctx->PSGetConstantBuffers(0, 1, &psCb0);
    }

    ~ScopedD3D11State() noexcept {
        if (!ctx) {
            return;
        }
        ID3D11ShaderResourceView* const nullSrvs[6]{};
        ctx->PSSetShaderResources(0, 6, nullSrvs);
        ctx->OMSetRenderTargets(1, &rtv0, dsv);
        if (numViewports > 0) {
            ctx->RSSetViewports(1, &viewport);
        }
        ctx->PSSetShaderResources(0, 6, psSrvs);
        ctx->PSSetSamplers(0, 3, psSamplers);
        ctx->PSSetConstantBuffers(0, 1, &psCb0);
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

        for (auto*& srv : psSrvs) {
            SafeRelease(srv);
        }
        for (auto*& samp : psSamplers) {
            SafeRelease(samp);
        }
        SafeRelease(psCb0);
        SafeRelease(dsv);
        SafeRelease(rtv0);
        SafeRelease(rasterizer);
        SafeRelease(depthStencil);
        SafeRelease(blend);
        SafeRelease(il);
        SafeRelease(ds);
        SafeRelease(hs);
        SafeRelease(gs);
        SafeRelease(ps);
        SafeRelease(vs);
    }

    ScopedD3D11State(const ScopedD3D11State&) = delete;
    ScopedD3D11State& operator=(const ScopedD3D11State&) = delete;
};

// POD struct extracted under SEH (zero non-trivial destructors inside __try).
struct TonemapInputs {
    ID3D11DeviceContext*      d3dCtx = nullptr;
    ID3D11RenderTargetView*   dstRtv = nullptr;

    ID3D11ShaderResourceView* mainSrv       = nullptr;
    ID3D11ShaderResourceView* bloomSrv      = nullptr;
    ID3D11ShaderResourceView* colorLutSrv   = nullptr;
    ID3D11ShaderResourceView* filmGrainSrv  = nullptr;
    ID3D11ShaderResourceView* distortionSrv = nullptr;
    ID3D11ShaderResourceView* ironsightsSrv = nullptr;

    float    invWidth  = 0.0f;
    float    invHeight = 0.0f;
    float    vp[4]{};

    float    bloomScale[3]{};
    float    colorScale       = 1.0f;
    float    vignetteScale[2]{};
    float    vignetteExponent = 1.0f;
    float    vignetteOpacity  = 0.0f;
    int32_t  tonemapMethod    = 2;
    float    chromoScale      = 0.0f;
    float    chromoOffset     = 0.0f;
    float    filmGrainColorScale[3]{};
    float    filmGrainScaleOffset[4]{};
    uint8_t  filmGrainLinear  = 0;
    float    distortionScaleOffset[4]{};
    uint8_t  ironsightsEnable = 0;
    float    ironsightsFade   = 0.0f;
    float    ironsightsHdrComp = 1.0f;
};

ID3D11ShaderResourceView* ReadTextureSrvUnchecked(uintptr_t dx11TexAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(dx11TexAddr)) {
        return nullptr;
    }
    auto* srv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(dx11TexAddr + kOffDx11TextureSrv);
    return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srv)) ? srv : nullptr;
}

bool ExtractTonemapInputsSeh(void* ppDrawCtx, const void* tonemapParams, TonemapInputs& out) noexcept {
    const auto ppAddr = reinterpret_cast<uintptr_t>(ppDrawCtx);
    const auto tmAddr = reinterpret_cast<uintptr_t>(tonemapParams);
    if (!ru::seh::IsPlausibleUserPtr(ppAddr) || !ru::seh::IsPlausibleUserPtr(tmAddr)) {
        return false;
    }

    bool ok = false;
    __try {
        const auto renderCtxAddr = *reinterpret_cast<const uintptr_t*>(ppAddr + kOffPpDrawCtxRenderContext);
        if (ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            const auto renderCtxVft = *reinterpret_cast<const uintptr_t*>(renderCtxAddr);
            if (renderCtxVft >= kRdataStart && renderCtxVft < kRdataEnd) {
                auto* d3dCtx     = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
                const auto dstRt = *reinterpret_cast<const uintptr_t*>(renderCtxAddr + kOffDx11CtxCurrentRt);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) &&
                    ru::seh::IsPlausibleUserPtr(dstRt)) {
                    auto* dstRtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(dstRt + kOffDx11RtRtv0);
                    const auto mainTexAddr = *reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmMainTexture);
                    auto* mainSrv = ReadTextureSrvUnchecked(mainTexAddr);
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dstRtv)) && mainSrv != nullptr) {
                        out.d3dCtx   = d3dCtx;
                        out.dstRtv   = dstRtv;
                        out.mainSrv  = mainSrv;
                        out.invWidth  = *reinterpret_cast<const float*>(ppAddr + kOffPpDrawCtxInvWidth);
                        out.invHeight = *reinterpret_cast<const float*>(ppAddr + kOffPpDrawCtxInvHeight);
                        std::memcpy(out.vp, reinterpret_cast<const void*>(ppAddr + kOffPpDrawCtxViewport), sizeof(out.vp));

                        out.bloomSrv      = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmBloomTexture));
                        out.colorLutSrv   = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmColorGradingTexture));
                        out.filmGrainSrv  = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmFilmGrainTexture));
                        out.distortionSrv = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmDistortionTexture));
                        out.ironsightsEnable = *reinterpret_cast<const uint8_t*>(tmAddr + kOffTmIronsightsDofEnable);
                        if (out.ironsightsEnable != 0u) {
                            out.ironsightsSrv = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmIronsightsDofTex));
                        }

                        std::memcpy(out.bloomScale, reinterpret_cast<const void*>(tmAddr + kOffTmBloomScale), sizeof(out.bloomScale));
                        out.colorScale       = *reinterpret_cast<const float*>(tmAddr + kOffTmColorScale);
                        std::memcpy(out.vignetteScale, reinterpret_cast<const void*>(tmAddr + kOffTmVignetteScale), sizeof(out.vignetteScale));
                        out.vignetteExponent = *reinterpret_cast<const float*>(tmAddr + kOffTmVignetteExponent);
                        out.vignetteOpacity  = *reinterpret_cast<const float*>(tmAddr + kOffTmVignetteOpacity);
                        out.tonemapMethod    = *reinterpret_cast<const int32_t*>(tmAddr + kOffTmTonemapMethod);
                        out.chromoScale      = *reinterpret_cast<const float*>(tmAddr + kOffTmChromoScale);
                        out.chromoOffset     = *reinterpret_cast<const float*>(tmAddr + kOffTmChromoOffset);
                        std::memcpy(out.filmGrainColorScale, reinterpret_cast<const void*>(tmAddr + kOffTmFilmGrainColorScale), sizeof(out.filmGrainColorScale));
                        std::memcpy(out.filmGrainScaleOffset, reinterpret_cast<const void*>(tmAddr + kOffTmFilmGrainScaleOffset), sizeof(out.filmGrainScaleOffset));
                        out.filmGrainLinear  = *reinterpret_cast<const uint8_t*>(tmAddr + kOffTmFilmGrainLinear);
                        std::memcpy(out.distortionScaleOffset, reinterpret_cast<const void*>(tmAddr + kOffTmDistortionScaleOff), sizeof(out.distortionScaleOffset));
                        out.ironsightsFade    = *reinterpret_cast<const float*>(tmAddr + kOffTmIronsightsDofFade);
                        out.ironsightsHdrComp = *reinterpret_cast<const float*>(tmAddr + kOffTmIronsightsHdrComp);
                        ok = true;
                    }
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_sehFaultSite, GetExceptionCode())) {
        ok = false;
    }
    ru::seh::ReportFaultOnce(g_sehFaultSite);
    return ok;
}

bool HasRtvAlias(ID3D11RenderTargetView* dstRtv, ID3D11ShaderResourceView* const* srvs, size_t count) noexcept {
    ID3D11Resource* dstRes = nullptr;
    dstRtv->GetResource(&dstRes);
    if (!dstRes) {
        return true;
    }
    bool aliased = false;
    for (size_t i = 0; i < count; ++i) {
        if (!srvs[i]) {
            continue;
        }
        ID3D11Resource* srcRes = nullptr;
        srvs[i]->GetResource(&srcRes);
        if (srcRes) {
            if (srcRes == dstRes) {
                aliased = true;
            }
            srcRes->Release();
            if (aliased) {
                break;
            }
        }
    }
    dstRes->Release();
    return aliased;
}

float SanitizeFinite(float v, float fallback) noexcept {
    return std::isfinite(v) ? v : fallback;
}

bool RenderTonemapCombine(const TonemapInputs& in, TonemapperMode mode) noexcept {
    if (!in.d3dCtx || !in.dstRtv || !in.mainSrv || mode == TonemapperMode::Default) {
        return false;
    }
    if (!std::isfinite(in.vp[0]) || !std::isfinite(in.vp[1]) ||
        !std::isfinite(in.vp[2]) || !std::isfinite(in.vp[3]) ||
        in.vp[2] < 16.0f || in.vp[3] < 16.0f ||
        in.vp[2] > 16384.0f || in.vp[3] > 16384.0f) {
        return false;
    }

    bool colorLutIs3d = false;
    if (in.colorLutSrv != nullptr) {
        D3D11_SHADER_RESOURCE_VIEW_DESC lutDesc{};
        in.colorLutSrv->GetDesc(&lutDesc);
        colorLutIs3d = (lutDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D);
    }
    ID3D11ShaderResourceView* const gameLutSrv = colorLutIs3d ? in.colorLutSrv : nullptr;

    ID3D11ShaderResourceView* const aliasCheckSrvs[6] = {
        in.mainSrv,
        in.bloomSrv,
        gameLutSrv,
        in.filmGrainSrv,
        in.distortionSrv,
        (in.ironsightsEnable != 0u) ? in.ironsightsSrv : nullptr,
    };
    if (HasRtvAlias(in.dstRtv, aliasCheckSrvs, 6)) {
        return false;
    }

    ID3D11Device* device = nullptr;
    in.d3dCtx->GetDevice(&device);
    if (!device) {
        return false;
    }

    const uint64_t lutGen        = g_colorGradingLutGen.load(std::memory_order_acquire);
    const bool     trackerActive = g_colorGradingTrackerActive.load(std::memory_order_acquire);

    PipelineSnapshot snap;
    bool needsBake = true;
    const bool acquired = AcquirePipelineSnapshot(device, mode, gameLutSrv, lutGen, trackerActive, snap, needsBake);
    device->Release();
    if (!acquired) {
        return false;
    }

    const bool  useAgx   = (mode == TonemapperMode::AgX);
    const float eps      = useAgx ? kAgxShaperEps : kGt7ShaperEps;
    const float logLo    = std::log2(eps);
    const float logHi    = std::log2(kShaperHMax + eps);
    const float logSpan  = logHi - logLo;
    const float lutScale = static_cast<float>(kFusedLutDim - 1U) / static_cast<float>(kFusedLutDim);
    const float lutBias  = 0.5f / static_cast<float>(kFusedLutDim);

    TonemapCombineCB cb{};
    uint32_t flags = 0U;

    const float b0 = SanitizeFinite(in.bloomScale[0], 0.0f);
    const float b1 = SanitizeFinite(in.bloomScale[1], 0.0f);
    const float b2 = SanitizeFinite(in.bloomScale[2], 0.0f);
    if (in.bloomSrv != nullptr && (std::fabs(b0) > 1e-6f || std::fabs(b1) > 1e-6f || std::fabs(b2) > 1e-6f)) {
        flags |= kFlagBloom;
        cb.bloomScale[0] = b0;
        cb.bloomScale[1] = b1;
        cb.bloomScale[2] = b2;
    }

    cb.colorScale = SanitizeFinite(in.colorScale, 1.0f);

    const float vigOp  = (std::max)(SanitizeFinite(in.vignetteOpacity, 0.0f), 0.0f);
    const float sqrtOp = std::sqrt(vigOp);
    const float vigSx  = SanitizeFinite(in.vignetteScale[0], 2.0f);
    const float vigSy  = SanitizeFinite(in.vignetteScale[1], 2.0f);
    const float vigExp = SanitizeFinite(in.vignetteExponent, 1.0f);
    cb.vignetteScaleOffset[0] = vigSx * sqrtOp;
    cb.vignetteScaleOffset[1] = vigSy * sqrtOp;
    cb.vignetteScaleOffset[2] = -0.5f * vigSx * sqrtOp;
    cb.vignetteScaleOffset[3] = -0.5f * vigSy * sqrtOp;
    cb.vignetteInvExp         = (std::fabs(vigExp) > 1e-6f) ? (1.0f / vigExp) : 1.0f;

    cb.shaperParams[0] = eps;
    cb.shaperParams[1] = kShaperHMax;
    cb.shaperParams[2] = lutScale / logSpan;
    cb.shaperParams[3] = (-logLo / logSpan) * lutScale + lutBias;

    const float chromoScale = SanitizeFinite(in.chromoScale, 0.0f);
    if (chromoScale > 0.0f) {
        float rawOff = SanitizeFinite(in.chromoOffset, 0.0f);
        const float invW = SanitizeFinite(in.invWidth, 0.0f);
        if (rawOff != 0.0f && invW > 1e-6f && invW < 0.05f) {
            // Preserve DisplayAndInputFix's 1920px-baseline resolution-invariant CA scaling.
            const float wInt  = 1.0f / invW;
            const float scale = (std::clamp)(wInt / 1920.0f, 0.25f, 8.0f);
            rawOff *= scale;
        }
        flags |= kFlagChromo;
        cb.chromoScale   = chromoScale;
        cb.chromoOffsetU = rawOff * ((invW > 0.0f) ? invW : (1.0f / in.vp[2]));
    }

    if (in.distortionSrv != nullptr) {
        flags |= kFlagDistortion;
        for (int i = 0; i < 4; ++i) {
            cb.distortionScaleOffset[i] = SanitizeFinite(in.distortionScaleOffset[i], 0.0f);
        }
    }

    if (in.ironsightsEnable != 0u && in.ironsightsSrv != nullptr) {
        flags |= kFlagIronsightsDof;
        const float hdrComp = SanitizeFinite(in.ironsightsHdrComp, 1.0f);
        cb.ironsightsFade       = SanitizeFinite(in.ironsightsFade, 0.0f);
        cb.ironsightsInvHdrComp = (std::fabs(hdrComp) > 1e-6f) ? (1.0f / hdrComp) : 1.0f;
    }

    if (colorLutIs3d) {
        flags |= kFlagColorGrading;
    }

    if (in.filmGrainSrv != nullptr) {
        flags |= kFlagFilmGrain;
        for (int i = 0; i < 3; ++i) {
            cb.filmGrainColorScale[i] = SanitizeFinite(in.filmGrainColorScale[i], 0.0f);
        }
        for (int i = 0; i < 4; ++i) {
            cb.filmGrainScaleOffset[i] = SanitizeFinite(in.filmGrainScaleOffset[i], 0.0f);
        }
    }

    cb.flags = flags;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(in.d3dCtx->Map(snap.cb0, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    in.d3dCtx->Unmap(snap.cb0, 0);

    ScopedD3D11State savedState(in.d3dCtx);

    // Unbind PS SRVs first so g_fusedLutTex cannot be bound as an SRV during the optional CS bake.
    ID3D11ShaderResourceView* const nullSrvs[6]{};
    in.d3dCtx->PSSetShaderResources(0, 6, nullSrvs);

    if (needsBake) {
        TonemapBakeCB bakeCb{};
        bakeCb.lutDim          = kFusedLutDim;
        bakeCb.useColorGrading = colorLutIs3d ? 1U : 0U;
        bakeCb.shaperEps       = eps;
        bakeCb.logLo           = logLo;
        bakeCb.logSpan         = logSpan;

        D3D11_MAPPED_SUBRESOURCE bakeMapped{};
        if (FAILED(in.d3dCtx->Map(snap.cbBake, 0, D3D11_MAP_WRITE_DISCARD, 0, &bakeMapped)) || !bakeMapped.pData) {
            return false;
        }
        std::memcpy(bakeMapped.pData, &bakeCb, sizeof(bakeCb));
        in.d3dCtx->Unmap(snap.cbBake, 0);

        {
            ScopedD3D11ComputeState savedCs(in.d3dCtx);
            in.d3dCtx->CSSetShader(useAgx ? snap.csBakeAgx : snap.csBakeGt7, nullptr, 0);
            in.d3dCtx->CSSetConstantBuffers(1, 1, &snap.cbBake);
            in.d3dCtx->CSSetShaderResources(2, 1, &gameLutSrv);
            in.d3dCtx->CSSetSamplers(1, 1, &snap.linearClamp);
            constexpr UINT kKeepCount = ~0U;
            in.d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap.fusedLutUav, &kKeepCount);

            constexpr UINT kGroups = (kFusedLutDim + 3U) / 4U;
            in.d3dCtx->Dispatch(kGroups, kGroups, kGroups);
        }

        CommitFusedLutCache(snap.epoch, mode, gameLutSrv, lutGen);
    }

    ID3D11RenderTargetView* dst = in.dstRtv;
    in.d3dCtx->OMSetRenderTargets(1, &dst, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = in.vp[0];
    vp.TopLeftY = in.vp[1];
    vp.Width    = in.vp[2];
    vp.Height   = in.vp[3];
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
    in.d3dCtx->OMSetBlendState(snap.bs, kBlendFactor, 0xFFFFFFFFU);

    // Color grading is already fused into snap.fusedLutSrv, so 0x05 and 0x07 both take the zero-branch fast path.
    const bool useFast07 = ((flags & ~kFlagColorGrading) == (kFlagBloom | kFlagFilmGrain));
    in.d3dCtx->VSSetShader(snap.vs, nullptr, 0);
    in.d3dCtx->PSSetShader(useFast07 ? snap.psFusedFast07 : snap.psFusedUber, nullptr, 0);
    in.d3dCtx->PSSetConstantBuffers(0, 1, &snap.cb0);

    const bool mainNeedsLinear = ((flags & (kFlagDistortion | kFlagChromo)) != 0U);
    ID3D11SamplerState* const samplers[3] = {
        mainNeedsLinear ? snap.linearClamp : snap.pointClamp,
        snap.linearClamp,
        (in.filmGrainLinear != 0u) ? snap.linearWrap : snap.pointWrap,
    };
    in.d3dCtx->PSSetSamplers(0, 3, samplers);

    ID3D11ShaderResourceView* const psSrvs[6] = {
        in.mainSrv,
        in.bloomSrv,
        snap.fusedLutSrv,
        in.filmGrainSrv,
        in.distortionSrv,
        (in.ironsightsEnable != 0u) ? in.ironsightsSrv : nullptr,
    };
    in.d3dCtx->PSSetShaderResources(0, 6, psSrvs);

    in.d3dCtx->Draw(3, 0);

    const int modeTag = static_cast<int>(mode);
    const int prevLogged = g_lastLoggedActiveMode.exchange(modeTag, std::memory_order_acq_rel);
    if (prevLogged != modeTag) {
        log::Info("Tonemapper: %s active (vp=%.0fx%.0f, flags=0x%02X, path=%s).",
                  useAgx ? "AgX" : "GT7 (Rec.2020)",
                  vp.Width,
                  vp.Height,
                  flags,
                  useFast07 ? "fused64-fast07" : "fused64-uber");
    }
    return true;
}

TonemapperMode ResolveActiveTonemapMode() noexcept {
    switch (static_cast<TonemapperOverride>(g_photoModeOverride.load(std::memory_order_acquire))) {
    case TonemapperOverride::Default: return TonemapperMode::Default;
    case TonemapperOverride::AgX:     return TonemapperMode::AgX;
    case TonemapperOverride::GT7:     return TonemapperMode::GT7;
    case TonemapperOverride::None:
    default:                          break;
    }
    const auto globalMode = static_cast<TonemapperMode>(g_globalMode.load(std::memory_order_acquire));
    if (globalMode == TonemapperMode::AgX || globalMode == TonemapperMode::GT7) {
        return globalMode;
    }
    return TonemapperMode::Default;
}

void __fastcall Hooked_DrawTonemap(void* ppDrawCtx, const void* tonemapParams) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        const TonemapperMode activeMode = ResolveActiveTonemapMode();
        if (activeMode != TonemapperMode::Default) {
            const auto retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
            TonemapInputs inputs{};
            if (ExtractTonemapInputsSeh(ppDrawCtx, tonemapParams, inputs)) {
                // Skip WorldRenderer::drawView Path B debug raw-gamma calls (Linear, no LUT, return != drawFinalPost).
                const bool isMainScenePass =
                    (retAddr == kAddrDrawFinalPostTonemapRet) ||
                    (inputs.tonemapMethod != 0) ||
                    (inputs.colorLutSrv != nullptr);
                if (isMainScenePass && RenderTonemapCombine(inputs, activeMode)) {
                    return;
                }
            }
        } else {
            const int prevLogged = g_lastLoggedActiveMode.exchange(0, std::memory_order_acq_rel);
            if (prevLogged > 0) {
                log::Info("Tonemapper: switched back to vanilla Frostbite tonemapper.");
            }
        }
    }

    if (*g_drawTonemapHook) {
        g_drawTonemapHook->call<void>(ppDrawCtx, tonemapParams);
    }
}

} // namespace

void SetTonemapperMode(TonemapperMode mode) noexcept {
    g_globalMode.store(static_cast<int>(mode), std::memory_order_release);
}

void SetPhotoModeTonemapperOverride(TonemapperOverride overrideMode) noexcept {
    g_photoModeOverride.store(static_cast<int>(overrideMode), std::memory_order_release);
}

bool IsTonemapperInstalled() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

void SetColorGradingTrackerActive(bool active) noexcept {
    g_colorGradingTrackerActive.store(active, std::memory_order_release);
    g_colorGradingLutGen.fetch_add(1ULL, std::memory_order_release);
}

void NotifyColorGradingLutUpdated() noexcept {
    g_colorGradingLutGen.fetch_add(1ULL, std::memory_order_release);
}

void InstallTonemapper() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_globalMode.store(static_cast<int>(Config::Get().tonemapper), std::memory_order_release);
    g_photoModeOverride.store(static_cast<int>(TonemapperOverride::None), std::memory_order_release);

    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawTonemap,
            kAddrDrawTonemapEnd,
            kSigDrawTonemap,
            sizeof(kSigDrawTonemap),
            "PostProcessSystem::drawTonemap",
            true)) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);
    auto hookRes = SafetyHookInline::create(
        reinterpret_cast<void*>(kAddrDrawTonemap),
        reinterpret_cast<void*>(&Hooked_DrawTonemap),
        SafetyHookInline::StartDisabled);
    if (!hookRes) {
        log::Error("Tonemapper: failed to create SafetyHookInline for drawTonemap at 0x%llX.",
                   static_cast<unsigned long long>(kAddrDrawTonemap));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    *g_drawTonemapHook = std::move(*hookRes);
    if (!(*g_drawTonemapHook).enable()) {
        log::Error("Tonemapper: failed to enable SafetyHookInline for drawTonemap at 0x%llX.",
                   static_cast<unsigned long long>(kAddrDrawTonemap));
        g_drawTonemapHook->reset();
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const char* modeName = "Default";
    const TonemapperMode curMode = Config::Get().tonemapper;
    if (curMode == TonemapperMode::AgX) {
        modeName = "AgX";
    } else if (curMode == TonemapperMode::GT7) {
        modeName = "GT7";
    }
    log::Info("Tonemapper: hooked PostProcessSystem::drawTonemap @ 0x%llX (mode=%s).",
              static_cast<unsigned long long>(kAddrDrawTonemap), modeName);
}

void ShutdownTonemapper() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);
    g_photoModeOverride.store(static_cast<int>(TonemapperOverride::None), std::memory_order_release);

    if (*g_drawTonemapHook) {
        (void)g_drawTonemapHook->disable();
    }

    const bool drained = ru::hooks::DrainActiveCalls(g_activeHookCalls, 1000);
    if (drained) {
        if (*g_drawTonemapHook) {
            g_drawTonemapHook->reset();
        }
    } else {
        log::Warn("Tonemapper: shutdown drain timed out; retaining disabled trampoline.");
    }

    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseAllD3DResourcesLocked();
    g_compileFailed = false;
    ReleaseSRWLockExclusive(&g_d3dLock);
    g_lastLoggedActiveMode.store(-1, std::memory_order_release);
}

} // namespace ru::display
