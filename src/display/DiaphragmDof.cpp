// SPDX-License-Identifier: MIT
#include "display/DiaphragmDof.h"
#include "display/D3d11Helpers.h"
#include "display/MotionVectors.h"
#include "display/RenderPipeline.h"
#include "display/TemporalAa.h"

#include "core/Callbacks.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Singletons.h"
#include "interpolation/CameraInterpolation.h"
#include "interpolation/VehicleInterpolation.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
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
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Layout
// ============================================================================

// PostProcessSystem::drawSpriteDof (0x1405CB8F0..0x1405CC630, .pdata verified len = 0xD40)
//   void __fastcall drawSpriteDof(PostProcessSystem* rcx, Dx11RenderContext* rdx, const DrawSpriteDofParams* r8)
constexpr uintptr_t kAddrDrawSpriteDof       = 0x1405CB8F0ULL;
constexpr uintptr_t kAddrDrawSpriteDofMinEnd = 0x1405CC630ULL;

constexpr uint8_t kSigDrawSpriteDof[16] = {
    0x48, 0x8B, 0xC4,       // mov rax, rsp
    0x55,                   // push rbp
    0x56,                   // push rsi
    0x57,                   // push rdi
    0x41, 0x54,             // push r12
    0x41, 0x55,             // push r13
    0x41, 0x56,             // push r14
    0x41, 0x57,             // push r15
    0x48, 0x8D,             // lea rbp, [rax - 0x2C8]
};

// Verified DrawSpriteDofParams (WorldRenderer::drawView 0x1406E1A4A..0x1406E1AF7):
constexpr uintptr_t kOffParamsLinearDepthTex = 0x00ULL; // Dx11Texture* (already linear Z in meters)
constexpr uintptr_t kOffParamsSrcHdrTex      = 0x08ULL; // Dx11Texture* (pre-tonemap linear HDR color)
constexpr uintptr_t kOffParamsDstHdrRt       = 0x18ULL; // Dx11RenderTarget* (ping-pong linear HDR output)
constexpr uintptr_t kOffParamsDofState       = 0x20ULL; // const DofComponentState*
constexpr uintptr_t kOffParamsVignetteState  = 0x28ULL; // const VignetteState* (nullable)
constexpr uintptr_t kOffParamsPpView         = 0x30ULL; // PostProcessView* (+0x14 width, +0x18 height)
constexpr uintptr_t kOffParamsDofIsSprite    = 0x38ULL; // uint8_t (DofMethod == Sprite)
constexpr uintptr_t kOffParamsBlurIsSprite   = 0x39ULL; // uint8_t (BlurMethod == BlurMethod_Sprite)

// Verified PostProcessSystem / PostProcessView / Dx11RenderContext / Dx11Texture / Dx11RenderTarget offsets:
constexpr uintptr_t kOffPpsGpps              = 0x08ULL; // GlobalPostProcessSettings*
constexpr uintptr_t kOffPpViewIndex          = 0x10ULL; // uint32_t m_viewIndex (0 = Main)
constexpr uintptr_t kOffPpViewWidth          = 0x14ULL; // uint32_t full internal width
constexpr uintptr_t kOffPpViewHeight         = 0x18ULL; // uint32_t full internal height
constexpr uintptr_t kOffDx11CtxD3dContext    = 0x18ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11RtRtv0           = 0x28ULL; // ID3D11RenderTargetView* rtv[0]
constexpr uintptr_t kOffDx11TextureSrv       = 0xB0ULL; // ID3D11ShaderResourceView* m_srv

// Verified DofComponentState offsets (0x1405CB9F0..0x1405CBAA7):
constexpr uintptr_t kOffDofStateFocusDist    = 0x04ULL; // float FocusDistance (m)
constexpr uintptr_t kOffDofStateBlurFactor   = 0x08ULL; // float BlurFactor
constexpr uintptr_t kOffDofStateBlurAdd      = 0x0CULL; // float BlurAdd
constexpr uintptr_t kOffDofStateBlurFilter   = 0x10ULL; // uint32_t BlurFilter (0=None)
constexpr uintptr_t kOffDofStateFarStart     = 0x40ULL; // float SpriteDofFarStart (relative to FocusDist)
constexpr uintptr_t kOffDofStateFarEnd       = 0x44ULL; // float SpriteDofFarEnd (relative to FocusDist)
constexpr uintptr_t kOffDofStateMaxBlur      = 0x48ULL; // float SpriteDofMaxBlur (% of screen height)
constexpr uintptr_t kOffDofStateEnable       = 0x58ULL; // uint8_t Enable

// Verified VignetteState offsets (0x1405CBA70..0x1405CBB30 & 0x1405D4D70):
constexpr uintptr_t kOffVignetteBlurScale    = 0x20ULL; // float (scaled by 9.0 when +0x70 != 0)
constexpr uintptr_t kOffVignetteExtraBlurAdd = 0x24ULL; // float
constexpr uintptr_t kOffVignetteBlurEnable   = 0x70ULL; // uint8_t

// Verified GlobalPostProcessSettings override offsets (0x1405CB9F0..0x1405CBAAB):
constexpr uintptr_t kOffGppsForceDofBlurFactor  = 0xB4ULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsForceDofBlurAdd     = 0xB8ULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsForceDofFocusDist   = 0xBCULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsForceSpriteFarStart = 0xDCULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsForceSpriteFarEnd   = 0xE0ULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsForceSpriteBlurMax  = 0xE4ULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsForceVignetteScale  = 0xE8ULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsForceVignetteExp    = 0xF0ULL; // float (-1 = defer)
constexpr uintptr_t kOffGppsBlurEnable          = 0x1E8ULL; // uint8_t GlobalPostProcessSettings.BlurEnable (VignetteEnable is +0x1F2)

// Verified WorldRendererView / RenderView / Player Vehicle offsets (WorldRenderer::drawView & SmaaT2xFix & PhotoModeCamera):
constexpr uintptr_t kOffWrViewDofState          = 0x31DE0ULL; // DofComponentState inline inside WorldRendererView
constexpr uintptr_t kOffWrViewLinearDepthTex    = 0x00518ULL; // Dx11Texture* linearDepthTex
constexpr uintptr_t kOffWrViewCurrRenderView    = 0x005D0ULL; // RenderView inline inside WorldRendererView
constexpr uintptr_t kOffWrViewIsCameraCut       = 0x01810ULL; // uint8_t isCameraCut (WorldViewParams + 0x12A0)
constexpr uintptr_t kOffRenderViewTransform     = 0x00000ULL; // float[16], world position at +0x30
constexpr uintptr_t kOffRenderViewNearPlane     = 0x0006CULL; // float nearPlane (RenderView::setNearPlane @ 0x1405AF460)
constexpr uintptr_t kOffRenderViewProjMatrix    = 0x002D0ULL; // float[16], m11 at +0x14 (index 5)

constexpr uintptr_t kGlobalLocalPlayerVehiclePtr = ru::frostbite::kGlobalLocalPlayerVehicle;
constexpr uintptr_t kOffVehicleEntityComponent   = 0x0618ULL;      // ClientRaceVehicleComponent*
constexpr uintptr_t kOffVehicleTransformCache    = 0x1360ULL;      // fb::LinearTransform (pos at +0x30)
constexpr uintptr_t kOffVehicleInterpolatedValue = 0x13F0ULL;      // fb::LinearTransform (pos at +0x30)

constexpr uint32_t kMaxKernelTaps = 160U; // Max 6 concentric 7-blade rings = 1 + 7 + 14 + 21 + 28 + 35 + 42 = 148 taps
constexpr uint32_t kPyramidMips   = 5U;   // Mips 0..4 (W/2..W/32) for gap-free solid bokeh discs.
constexpr float    kPi            = 3.14159265358979323846f;

// ============================================================================
// Constant Buffers (16-byte aligned, matched identically to HLSL cb0 / cb1)
// ============================================================================

struct alignas(16) DofFrameCB {
    float fullSize[2];       // (W, H)
    float rcpFullSize[2];    // (1/W, 1/H)

    float halfSize[2];       // (W/2, H/2)
    float rcpHalfSize[2];    // (2/W, 2/H)

    float tileSize[2];       // (W/8, H/8)
    float rcpTileSize[2];    // (8/W, 8/H)

    // Unified physical thin-lens CoC:
    //   cocScale = (fMm * fMm) / (N * max(S_mm - fMm, 100.0)) * (H / 24.0) * 0.5  [full-res radius in px]
    //   signedRadiusPx = clamp(cocScale * (z - focusDist) / max(z, 0.05), -maxRadiusPx, +maxRadiusPx)
    float focusDistM;        // S (meters)
    float thinLensScalePx;   // full-res radius scale (0 = hyperfocal passthrough)
    float maxRadiusPx;       // hard clamp in full-res pixels (e.g. min(0.036*H, 76.0))
    float aspectRatio;       // W / H (for circular radial corner cat's-eye)

    float catsEyeStrength;   // mechanical lens-barrel corner vignetting (0.34 @ f/1.4 -> 0.00 @ f/8+)
    float tapCountF;         // active kernel tap count (43, 71, 106, or 148)
    float rcpRingCount;      // 1.0 / ringCount (drives exact per-pixel mip LOD so bokeh discs are 100% solid)
    float bokehHighlightPop; // energy-preserving specular highlight prominence (cancels out on uniform regions)

    // Car-bounded AF sampling window (UV rect) & linear-Z gate (meters) + target percentile
    float afUvRect[4];       // (uMin, vMin, uMax, vMax) in [0..1]
    float afZRange[4];       // (zMinM, zMaxM, percentile [0.10..0.50], 0) strict depth gate for player car / subject
    float dofPerfParams[4];  // (tileDilateRadius [1..10], maxPyramidMip [0..4], skipNearField, blendFloorPx)
    float temporalParams[4]; // (temporalIgnPhase, temporalTaaActive [0 or 1], 0, 0)
};
static_assert(sizeof(DofFrameCB) == 144, "DofFrameCB must match HLSL cb0");

struct alignas(16) DofKernelCB {
    // Each tap: xy = normalized 7-blade diaphragm offset [-1..+1], z = Far weight (rim), w = Near weight (soft)
    float taps[kMaxKernelTaps][4];
};
static_assert(sizeof(DofKernelCB) == kMaxKernelTaps * 16, "DofKernelCB must match HLSL cb1");

// ============================================================================
// Embedded HLSL Shaders (7-Blade Real Cinema Prime Near + Far Diaphragm Bokeh)
// ============================================================================

static constexpr char kDiaphragmDofHlsl[] = R"HLSL(
cbuffer FrameCB : register(b0)
{
    float2 gFullSize;
    float2 gRcpFullSize;
    float2 gHalfSize;
    float2 gRcpHalfSize;
    float2 gTileSize;
    float2 gRcpTileSize;

    float  gFocusDistM;
    float  gThinLensScalePx;
    float  gMaxRadiusPx;
    float  gAspect;

    float  gCatsEyeStrength;
    float  gTapCount;
    float  gRcpRingCount;
    float  gBokehHighlightPop;

    float4 gAfUvRect;        // (uMin, vMin, uMax, vMax) in [0..1]
    float4 gAfZRange;        // (zMinM, zMaxM, percentile, 0) strict linear-Z gate
    float4 gDofPerfParams;   // (tileDilateRadius [1..21], maxPyramidMip [0..4], skipNear, blendFloorPx)
    float4 gTemporalParams;  // (temporalIgnPhase, temporalTaaActive [0 or 1], decodeSrgbInput, encodeSrgbOutput)
};

cbuffer KernelCB : register(b1)
{
    // xy = 7-blade shaped diaphragm offset, z = Far ring weight (bright rim), w = Near ring weight (soft)
    float4 gKernel[160];
};

Texture2D<float4> gSrcHdr      : register(t0);
Texture2D<float>  gLinearZ     : register(t1);
Texture2D<float4> gHalfFar     : register(t2);
Texture2D<float4> gHalfNear    : register(t3);
Texture2D<float2> gHalfCoc     : register(t4);
Texture2D<float>  gNearTileMax : register(t5);

SamplerState gLinearClamp : register(s0);
SamplerState gPointClamp  : register(s1);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VS_Fullscreen(uint vid : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv  = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

// Signed physical CoC radius in FULL-RES pixels (< 0 Near foreground, > 0 Far background).
float ComputeSignedRadiusPx(float rawZ)
{
    // Guard sky/invalid/infinite depth cleanly into far field
    float z = (rawZ > 0.001 && rawZ < 1e7) ? clamp(rawZ, 0.05, 10000.0) : 10000.0;
    float r = gThinLensScalePx * (z - gFocusDistM) / z;
    return clamp(r, -gMaxRadiusPx, gMaxRadiusPx);
}

// Gentle HDR firefly & NaN clamp (keeps bright headlights/taillights/glints blazing while blocking Inf/NaN)
float3 SanitizeHdr(float3 c)
{
    c = isfinite(c) ? clamp(c, 0.0, 65504.0) : float3(0.0, 0.0, 0.0);
    float peak = max(c.r, max(c.g, c.b));
    if (peak > 128.0)
    {
        c *= (128.0 / peak);
    }
    return c;
}

float3 SrgbToLinear(float3 c)
{
    c = saturate(c);
    return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

float3 LinearToSrgb(float3 c)
{
    return max(1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055, 0.0);
}

// Per-pixel Interleaved Gradient Noise [0..1) used only to break discrete ring stepping at large Near radii
float InterleavedGradientNoise(float2 p)
{
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

// ----------------------------------------------------------------------------
// Pass 0: Fast Passthrough Copy (when frame is optically hyperfocal)
// ----------------------------------------------------------------------------
float4 PS_Copy(VSOut inp) : SV_Target0
{
    return gSrcHdr.SampleLevel(gPointClamp, inp.uv, 0);
}

// ----------------------------------------------------------------------------
// Pass 1: Signed CoC + Bleed-Free Half-Res Near/Far Prefilter (W/2 x H/2)
// ----------------------------------------------------------------------------
struct PrefilterOut
{
    float4 farColorAndR  : SV_Target0; // rgb = radius-premult Far HDR, a = Far radius (half-res px)
    float4 nearColorAndR : SV_Target1; // rgb = coverage-premult Near HDR, a = Near coverage [0..1]
    float2 cocMinMax     : SV_Target2; // r = coverage-premult Near radius (half px), g = Far radius (half px)
};

PrefilterOut PS_Prefilter(VSOut inp)
{
    float2 baseUv = inp.uv;
    float2 hOff   = gRcpFullSize * 0.5;

    float2 uvs[4] = {
        baseUv + float2(-hOff.x, -hOff.y),
        baseUv + float2( hOff.x, -hOff.y),
        baseUv + float2(-hOff.x,  hOff.y),
        baseUv + float2( hOff.x,  hOff.y)
    };

    float3 farSum   = 0.0;
    float  farWSum  = 0.0;
    float  farRMax  = 0.0;

    float3 nearSum  = 0.0;
    float  nearWSum = 0.0;
    float  nearRSum = 0.0;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float3 rgb = SanitizeHdr(gSrcHdr.SampleLevel(gPointClamp, uvs[i], 0).rgb);
        if (gTemporalParams.z > 0.5)
        {
            rgb = SrgbToLinear(rgb);
        }
        float  z   = gLinearZ.SampleLevel(gPointClamp, uvs[i], 0).r;
        float  rFull = ComputeSignedRadiusPx(z);
        float  rHalf = rFull * 0.5;

        // Far field (> 0): pure energy-conserving average (NO Karis crush so specular headlights/taillights
        // keep 100% of their HDR punch and bloom into vivid 7-blade bokeh discs)
        float farR    = max(0.0, rHalf);
        float farMask = smoothstep(0.18, 0.75, farR);
        farSum  += rgb * farMask;
        farWSum += farMask;
        farRMax  = max(farRMax, farR);

        // Near field (< 0): coverage-premultiplied foreground bokeh (keeps sub-0.36px raindrops crisp)
        float nearR    = max(0.0, -rHalf);
        float nearMask = smoothstep(0.18, 0.75, nearR);
        nearSum  += rgb * nearMask;
        nearWSum += nearMask;
        nearRSum += nearR * nearMask;
    }

    PrefilterOut o;
    float3 farCol  = (farWSum  > 1e-5) ? (farSum  / farWSum) : float3(0.0, 0.0, 0.0);
    float  outFarR = (farWSum  > 1e-5) ? farRMax : 0.0;
    o.farColorAndR = float4(farCol * outFarR, outFarR);

    // Pure 2x2 linear box averages of (rgb * mask, mask) and (nearR * mask):
    // Background texels stay (0,0,0,0), so hardware bilinear/trilinear filtering across any mip
    // recovers exact foreground color (s.rgb / cov) AND exact foreground radius (sRCov / cov)
    // with zero background color bleed and zero max-dilation mip block inflation.
    float  nearCov  = nearWSum * 0.25;
    float3 nearPrem = nearSum  * 0.25;
    float  nearRCov = nearRSum * 0.25;
    o.nearColorAndR = (nearCov > 1e-4) ? float4(nearPrem, nearCov) : float4(0.0, 0.0, 0.0, 0.0);
    o.cocMinMax     = float2((nearCov > 1e-4) ? nearRCov : 0.0, outFarR);
    return o;
}

struct PrefilterFarOut
{
    float4 farColorAndR : SV_Target0; // rgb = radius-premult Far HDR, a = Far radius (half-res px)
    float2 cocMinMax    : SV_Target1; // r = 0, g = Far radius (half px)
};

PrefilterFarOut PS_Prefilter_FarOnly(VSOut inp)
{
    float2 baseUv = inp.uv;
    float2 hOff   = gRcpFullSize * 0.5;

    float2 uvs[4] = {
        baseUv + float2(-hOff.x, -hOff.y),
        baseUv + float2( hOff.x, -hOff.y),
        baseUv + float2(-hOff.x,  hOff.y),
        baseUv + float2( hOff.x,  hOff.y)
    };

    float3 farSum  = 0.0;
    float  farWSum = 0.0;
    float  farRMax = 0.0;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float3 rgb = SanitizeHdr(gSrcHdr.SampleLevel(gPointClamp, uvs[i], 0).rgb);
        if (gTemporalParams.z > 0.5)
        {
            rgb = SrgbToLinear(rgb);
        }
        float  z   = gLinearZ.SampleLevel(gPointClamp, uvs[i], 0).r;
        float  rHalf = ComputeSignedRadiusPx(z) * 0.5;

        float farR    = max(0.0, rHalf);
        float farMask = smoothstep(0.18, 0.75, farR);
        farSum  += rgb * farMask;
        farWSum += farMask;
        farRMax  = max(farRMax, farR);
    }

    PrefilterFarOut o;
    float3 farCol  = (farWSum > 1e-5) ? (farSum / farWSum) : float3(0.0, 0.0, 0.0);
    float  outFarR = (farWSum > 1e-5) ? farRMax : 0.0;
    o.farColorAndR = float4(farCol * outFarR, outFarR);
    o.cocMinMax    = float2(0.0, outFarR);
    return o;
}

// ----------------------------------------------------------------------------
// Pass 1B: Bleed-Free Energy-Conserving 2x2 Pyramid Downsample (Mips 1..maxMip)
// Keeps sharp in-focus car pixels (s.a == 0) completely isolated from Far & Near mips
// while rendering into separate scratch targets (zero same-texture RTV+SRV hazard).
// ----------------------------------------------------------------------------
struct PyramidDownOut
{
    float4 farMip  : SV_Target0;
    float4 nearMip : SV_Target1;
    float2 cocMip  : SV_Target2;
};

PyramidDownOut PS_DownsamplePyramid(VSOut inp)
{
    uint sw = 1, sh = 1;
    gHalfFar.GetDimensions(sw, sh);
    float2 h = 0.5 / float2(max(sw, 1U), max(sh, 1U));

    float2 offs[4] = {
        float2(-h.x, -h.y), float2( h.x, -h.y),
        float2(-h.x,  h.y), float2( h.x,  h.y)
    };

    float3 farRgb  = 0.0;
    float  farRSum = 0.0;
    float  farWSum = 0.0;

    float4 nearSum = 0.0;
    float  nearRCovSum = 0.0;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float2 uv = inp.uv + offs[i];

        float4 sf = gHalfFar.SampleLevel(gPointClamp, uv, 0);
        if (sf.a > 0.08)
        {
            farRgb  += sf.rgb;
            farRSum += sf.a;
            farWSum += 1.0;
        }

        // Pure linear 2x2 box average on premultiplied Near (rgb*cov, cov) & (nearR*cov):
        // preserves exact physical coverage integrals without max-dilating thin foreground edges.
        nearSum     += gHalfNear.SampleLevel(gPointClamp, uv, 0);
        nearRCovSum += gHalfCoc.SampleLevel(gPointClamp, uv, 0).r;
    }

    PyramidDownOut o;
    o.farMip  = (farWSum > 0.5) ? float4(farRgb / farWSum, farRSum / farWSum) : float4(0.0, 0.0, 0.0, 0.0);
    o.nearMip = nearSum * 0.25;
    o.cocMip  = float2(nearRCovSum * 0.25, (farWSum > 0.5) ? (farRSum / farWSum) : 0.0);
    return o;
}
)HLSL" R"HLSL(
// ----------------------------------------------------------------------------
// Pass 2A/2B/2C: Tile Reduce + Dynamic Separable Near CoC Dilation (W/8 x H/8, R16_FLOAT)
// Pass 2A reduces each 4x4 half-res block ONCE via 4 GatherRed ops; Passes 2B/2C dilate across
// dynamic +/- gDofPerfParams.x tiles (1..21) so f/11 driving only dilates +/- 2..4 tiles while
// wide-open f/1.4 (up to 8K supersampled captures) dilates the full CoC over sharp silhouettes.
// ----------------------------------------------------------------------------
float PS_TileReduce(VSOut inp) : SV_Target0
{
    float2 c      = inp.uv;
    float2 subOff = gRcpHalfSize;
    float  maxR   = 0.0;
    float  capR   = gMaxRadiusPx * 0.5;
    float2 qOff[4] = {
        float2(-subOff.x, -subOff.y), float2( subOff.x, -subOff.y),
        float2(-subOff.x,  subOff.y), float2( subOff.x,  subOff.y)
    };
    [unroll]
    for (int q = 0; q < 4; ++q)
    {
        float2 quv = c + qOff[q];
        float4 rc  = gHalfCoc.GatherRed(gPointClamp, quv);
        float4 cv  = gHalfNear.GatherAlpha(gPointClamp, quv);
        float4 r4  = (cv > 0.05) ? min(rc / max(cv, 0.05), capR) : 0.0;
        maxR = max(maxR, max(max(r4.x, r4.y), max(r4.z, r4.w)));
    }
    return maxR;
}

float PS_TileMaxH(VSOut inp) : SV_Target0
{
    int rad = clamp((int)(gDofPerfParams.x + 0.5), 1, 21);
    float maxNear = 0.0;
    float2 stepX  = float2(gRcpTileSize.x, 0.0);

    [loop]
    for (int i = -rad; i <= rad; ++i)
    {
        float n = gNearTileMax.SampleLevel(gPointClamp, inp.uv + stepX * float(i), 0).r;
        maxNear = max(maxNear, n);
    }
    return maxNear;
}

float PS_TileMaxV(VSOut inp) : SV_Target0
{
    int rad = clamp((int)(gDofPerfParams.x + 0.5), 1, 21);
    float maxNear = 0.0;
    float2 stepY  = float2(0.0, gRcpTileSize.y);

    [loop]
    for (int i = -rad; i <= rad; ++i)
    {
        float n = gNearTileMax.SampleLevel(gPointClamp, inp.uv + stepY * float(i), 0).r;
        maxNear = max(maxNear, n);
    }
    return maxNear;
}

// ----------------------------------------------------------------------------
// Pass 3A/3B: Split Far & Near 7-Blade Cinema Prime Diaphragm Gather (W/2 x H/2)
// Splitting Far and Near into separate shaders reduces VGPR pressure and avoids
// stalling Far waves on Near-field dilation work in wide-open shots.
// ----------------------------------------------------------------------------
float4 PS_DiaphragmGatherFar(VSOut inp) : SV_Target0
{
    float2 coc        = gHalfCoc.SampleLevel(gPointClamp, inp.uv, 0).rg;
    float  centerFarR = coc.g;
    float  halfFloor  = gDofPerfParams.w * 0.5;

    if (centerFarR <= halfFloor)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    int   tapCount = (int)(gTapCount + 0.5);
    float maxLod   = gDofPerfParams.y;

    float2 halfCeFar = float2(0.0, 0.0);
    bool   doCatsEye = (gCatsEyeStrength > 0.002);
    if (doCatsEye)
    {
        float2 fromCenter = (inp.uv - 0.5) * float2(gAspect, 1.0);
        float  normR = min(length(fromCenter) * 1.45, 1.0);
        float2 dir   = (normR > 1e-4) ? normalize(fromCenter) : float2(0.0, 0.0);
        halfCeFar    = dir * (gCatsEyeStrength * normR * 0.66);
    }

    float4 farAcc = float4(0.0, 0.0, 0.0, 0.0);
    float  tapSpacingPx = centerFarR * gRcpRingCount;
    float  farLod       = clamp(log2(max(tapSpacingPx * 1.18, 1.0)), 0.0, maxLod);

    bool   useTempRotF = (gTemporalParams.y > 0.5) && (centerFarR > 1.0);
    float  jitBlendF   = useTempRotF ? smoothstep(1.0, 2.5, centerFarR) : 0.0;
    float  ignAF       = frac(InterleavedGradientNoise(inp.pos.xy) + gTemporalParams.x);
    float  ignRF       = frac(InterleavedGradientNoise(inp.pos.xy + float2(17.0, 31.0)) + gTemporalParams.x * 1.61803399);
    float  rotAngF     = (ignAF - 0.5) * (6.2831853 / 7.0) * 0.45 * jitBlendF;
    float  sRotF       = sin(rotAngF);
    float  cRotF       = cos(rotAngF);
    float  radJitF     = 1.0 + (ignRF - 0.5) * (gRcpRingCount * 0.75) * jitBlendF;
    float2 uvScale     = gRcpHalfSize * (centerFarR * radJitF);

    [loop]
    for (int i = 0; i < tapCount; ++i)
    {
        float4 k       = gKernel[i];
        float2 baseOff = k.xy;
        float2 off     = useTempRotF
            ? float2(baseOff.x * cRotF - baseOff.y * sRotF,
                     baseOff.x * sRotF + baseOff.y * cRotF)
            : baseOff;

        float ceMask = 1.0;
        if (doCatsEye)
        {
            float rb = max(length(off - halfCeFar), length(off + halfCeFar));
            ceMask = 1.0 - smoothstep(0.94, 1.06, rb);
            if (ceMask <= 0.001)
            {
                continue;
            }
        }

        float2 suv = inp.uv + off * uvScale;
        float4 s   = gHalfFar.SampleLevel(gLinearClamp, suv, farLod);
        float  sR  = s.a;
        if (sR > 0.08)
        {
            float3 sRgb      = s.rgb / sR;
            float  tapDistPx = length(off) * centerFarR * radJitF;
            float  reach     = smoothstep(tapDistPx - 1.5, tapDistPx - 0.1, sR + 0.75);
            float  depthGate = saturate(sR / max(centerFarR * 0.65, 0.25));
            float  luma      = dot(sRgb, float3(0.2126, 0.7152, 0.0722));
            float  hlPop     = gBokehHighlightPop * smoothstep(1.0, 3.0, centerFarR);
            float  hlCurve   = (gTemporalParams.z > 0.5) ? smoothstep(0.35, 0.95, luma) : smoothstep(0.50, 5.0, luma);
            float  hlBoost   = 1.0 + hlCurve * hlPop;
            float  covFrac   = saturate(sR / max(centerFarR, 0.25));
            float  farOverCenter = max(sR / max(centerFarR, 0.25), 1.0);
            float  areaWeight    = 1.0 / (farOverCenter * farOverCenter);
            float  w             = k.z * ceMask * reach * depthGate * hlBoost * covFrac * areaWeight;
            farAcc += float4(sRgb * w, w);
        }
    }

    if (farAcc.a > 1e-5)
    {
        float farA = saturate(farAcc.a * 3.0);
        return float4((farAcc.rgb / farAcc.a) * farA, farA);
    }

    float4 cFar = gHalfFar.SampleLevel(gPointClamp, inp.uv, 0);
    float  farA = (cFar.a > 0.10) ? 1.0 : 0.0;
    float3 cRgb = (cFar.a > 1e-4) ? (cFar.rgb / cFar.a) : float3(0.0, 0.0, 0.0);
    return float4(cRgb * farA, farA);
}

float4 PS_DiaphragmGatherNear(VSOut inp) : SV_Target0
{
    float dilNearR  = gNearTileMax.SampleLevel(gLinearClamp, inp.uv, 0).r;
    float halfFloor = max(0.25, gDofPerfParams.w * 0.5);
    if (dilNearR <= halfFloor)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    float2 coc         = gHalfCoc.SampleLevel(gPointClamp, inp.uv, 0).rg;
    float  cNearCov    = gHalfNear.SampleLevel(gPointClamp, inp.uv, 0).a;
    float  maxHalfR    = gMaxRadiusPx * 0.5;
    float  centerNearR = (cNearCov > 0.05) ? min(coc.r / cNearCov, maxHalfR) : 0.0;

    int   tapCount = (int)(gTapCount + 0.5);
    float maxLod   = gDofPerfParams.y;

    float2 halfCeNear = float2(0.0, 0.0);
    bool   doCatsEye  = (gCatsEyeStrength > 0.002);
    if (doCatsEye)
    {
        float2 fromCenter = (inp.uv - 0.5) * float2(gAspect, 1.0);
        float  normR = min(length(fromCenter) * 1.45, 1.0);
        float2 dir   = (normR > 1e-4) ? normalize(fromCenter) : float2(0.0, 0.0);
        halfCeNear   = dir * (gCatsEyeStrength * normR * 1.32 * 0.275);
    }

    float4 nearAcc   = float4(0.0, 0.0, 0.0, 0.0);
    float  covSum    = 0.0;
    float  wTotal    = 0.0;
    float  tapSpace  = dilNearR * gRcpRingCount;
    float  nearLod   = clamp(log2(max(tapSpace * 1.15, 1.0)), 0.0, maxLod);
    float  reachSoft = max(1.5, tapSpace * 0.70);

    bool   useTempRotN = (gTemporalParams.y > 0.5);
    float  jitBlend    = useTempRotN
        ? max(smoothstep(5.0, 12.0, dilNearR), smoothstep(1.0, 2.5, dilNearR) * 0.75)
        : smoothstep(5.0, 12.0, dilNearR);
    float  ignA     = useTempRotN
        ? frac(InterleavedGradientNoise(inp.pos.xy) + gTemporalParams.x)
        : InterleavedGradientNoise(inp.pos.xy);
    float  ignR     = useTempRotN
        ? frac(InterleavedGradientNoise(inp.pos.xy + float2(17.0, 31.0)) + gTemporalParams.x * 1.61803399)
        : InterleavedGradientNoise(inp.pos.xy + float2(17.0, 31.0));
    float  rotAng   = (ignA - 0.5) * (6.2831853 / 7.0) * 0.55 * jitBlend;
    float  sRot     = sin(rotAng);
    float  cRot     = cos(rotAng);
    float  radJit   = 1.0 + (ignR - 0.5) * (gRcpRingCount * 0.90) * jitBlend;
    float2 uvScale  = gRcpHalfSize * (dilNearR * radJit);

    [loop]
    for (int i = 0; i < tapCount; ++i)
    {
        float4 k = gKernel[i];
        float2 baseOff = -k.xy;
        float2 off     = float2(baseOff.x * cRot - baseOff.y * sRot,
                                baseOff.x * sRot + baseOff.y * cRot);

        float ceMask = 1.0;
        if (doCatsEye)
        {
            float rb = max(length(off - halfCeNear), length(off + halfCeNear));
            ceMask = 1.0 - smoothstep(0.92, 1.08, rb);
            if (ceMask <= 0.001)
            {
                continue;
            }
        }

        float kw = k.w * ceMask;
        wTotal += kw;

        float2 suv = inp.uv + off * uvScale;
        float4 s   = gHalfNear.SampleLevel(gLinearClamp, suv, nearLod);
        float  cov = s.a;

        if (cov > 0.004)
        {
            float  sRCov     = gHalfCoc.SampleLevel(gLinearClamp, suv, nearLod).r;
            float  sR        = min(sRCov / cov, maxHalfR);
            float3 sRgb      = s.rgb / cov;
            float  tapDistPx = length(off) * dilNearR * radJit;
            float  reach     = smoothstep(tapDistPx - reachSoft, tapDistPx + reachSoft * 0.5, sR + 0.75);
            float  w         = kw * reach * cov;
            nearAcc += float4(sRgb * w, w);
            covSum  += w * smoothstep(0.22, 1.25, sR);
        }
    }

    float  rawCov    = (nearAcc.a > 1e-5 && wTotal > 1e-5) ? saturate(covSum / wTotal) : 0.0;
    float  haloAlpha = saturate(rawCov * 2.25);
    float3 nearCol   = (nearAcc.a > 1e-5) ? (nearAcc.rgb / nearAcc.a) : float3(0.0, 0.0, 0.0);
    float  alpha     = haloAlpha;

    if (centerNearR > 0.30 && dilNearR > centerNearR * 1.65)
    {
        float4 selfAcc   = float4(0.0, 0.0, 0.0, 0.0);
        float  selfLod   = clamp(log2(max(centerNearR * 0.72, 1.0)), 0.0, maxLod);
        float2 selfScale = gRcpHalfSize * (centerNearR * 0.72 / max(gRcpRingCount, 0.1));

        float4 sc = gHalfNear.SampleLevel(gLinearClamp, inp.uv, selfLod);
        if (sc.a > 0.02)
        {
            selfAcc += float4(sc.rgb, sc.a);
        }
        [unroll]
        for (int j = 1; j <= 7; ++j)
        {
            float2 offSelf = -gKernel[j].xy;
            float4 ss = gHalfNear.SampleLevel(gLinearClamp, inp.uv + offSelf * selfScale, selfLod);
            if (ss.a > 0.02)
            {
                float ssR = min(gHalfCoc.SampleLevel(gLinearClamp, inp.uv + offSelf * selfScale, selfLod).r / ss.a, maxHalfR);
                if (ssR <= centerNearR * 1.75)
                {
                    selfAcc += float4(ss.rgb, ss.a);
                }
            }
        }
        if (selfAcc.a > 1e-4)
        {
            float3 selfCol   = selfAcc.rgb / selfAcc.a;
            float  selfAlpha = smoothstep(halfFloor, 1.35, centerNearR);
            nearCol = (nearAcc.a > 1e-5) ? lerp(selfCol, nearCol, haloAlpha) : selfCol;
            alpha   = max(haloAlpha, selfAlpha);
        }
    }

    if (alpha > 1e-5)
    {
        alpha *= smoothstep(halfFloor, 1.20, dilNearR);
        return float4(nearCol * alpha, alpha);
    }
    return float4(0.0, 0.0, 0.0, 0.0);
}
)HLSL" R"HLSL(
// ----------------------------------------------------------------------------
// Pass 4: Soft 3x3 Tent Cleanup (Near Foreground ONLY, W/2 x H/2)
// Far bokeh bypasses tent blur completely so 7-blade edges & glowing rims stay RAZOR-SHARP.
// ----------------------------------------------------------------------------
float4 PS_NearTentCleanup(VSOut inp) : SV_Target0
{
    float2 d = gRcpHalfSize * 0.60;

    float4 nearSum = gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2(-d.x, -d.y), 0)
                   + gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2( d.x, -d.y), 0)
                   + gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2(-d.x,  d.y), 0)
                   + gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2( d.x,  d.y), 0);

    return nearSum * 0.25;
}

// ----------------------------------------------------------------------------
// Pass 5: Full-Res Linear HDR Composite (W x H -> Frostbite dstHdrRt)
// Layers: Far 7-Blade Cinema Bokeh -> Full-Res Car -> Soft Near Bokeh
// ----------------------------------------------------------------------------
float4 PS_Composite(VSOut inp) : SV_Target0
{
    float4 sharp   = gSrcHdr.SampleLevel(gPointClamp, inp.uv, 0);
    sharp.rgb      = isfinite(sharp.rgb) ? max(sharp.rgb, 0.0) : float3(0.0, 0.0, 0.0);
    if (gTemporalParams.z > 0.5)
    {
        sharp.rgb = SrgbToLinear(sharp.rgb);
    }
    float  z       = gLinearZ.SampleLevel(gPointClamp, inp.uv, 0).r;
    float  rFull   = ComputeSignedRadiusPx(z);

    float4 farB    = gHalfFar.SampleLevel(gLinearClamp, inp.uv, 0);
    bool   skipNear = (gDofPerfParams.z > 0.5);

    // Un-premultiply cleanly (zero dark fringe around sharp car silhouette)
    float3 farCol   = (farB.a > 1e-4) ? (farB.rgb / farB.a) : sharp.rgb;
    // Smooth optical lens bokeh roll-off matching gDofPerfParams.w floor
    float  farBlend = smoothstep(gDofPerfParams.w, 2.25, max(0.0, rFull)) * saturate(farB.a);
    // For heavily blurred thin foreground edges (rFull < -1.5 px) where blurred far background exists
    // at the silhouette boundary, blend base toward farCol so residual (1 - nearAlpha) never stamps
    // a hard 1-px foreground silhouette cutout line.
    float  fgEdgeHide = skipNear ? 0.0 : (smoothstep(-1.5, -5.0, rFull) * saturate(farB.a));
    float3 col        = lerp(sharp.rgb, farCol, max(farBlend, fgEdgeHide));

    // Soft Near foreground bokeh composited smoothly OVER sharp car / Far background
    if (!skipNear)
    {
        float4 nearB     = gHalfNear.SampleLevel(gLinearClamp, inp.uv, 0);
        float3 nearCol   = (nearB.a > 1e-4) ? (nearB.rgb / nearB.a) : col;
        float  nearAlpha = saturate(nearB.a);
        col = lerp(col, nearCol, nearAlpha);
    }

    if (gTemporalParams.w > 0.5)
    {
        col = LinearToSrgb(col);
    }
    return float4(col, isfinite(sharp.a) ? sharp.a : 1.0);
}

float4 PS_Composite_FarOnly(VSOut inp) : SV_Target0
{
    float4 sharp    = gSrcHdr.SampleLevel(gPointClamp, inp.uv, 0);
    sharp.rgb       = isfinite(sharp.rgb) ? max(sharp.rgb, 0.0) : float3(0.0, 0.0, 0.0);
    if (gTemporalParams.z > 0.5)
    {
        sharp.rgb = SrgbToLinear(sharp.rgb);
    }
    float  z        = gLinearZ.SampleLevel(gPointClamp, inp.uv, 0).r;
    float  rFull    = ComputeSignedRadiusPx(z);

    float4 farB     = gHalfFar.SampleLevel(gLinearClamp, inp.uv, 0);
    float3 farCol   = (farB.a > 1e-4) ? (farB.rgb / farB.a) : sharp.rgb;
    float  farBlend = smoothstep(gDofPerfParams.w, 2.25, max(0.0, rFull)) * saturate(farB.a);
    float3 col      = lerp(sharp.rgb, farCol, farBlend);

    if (gTemporalParams.w > 0.5)
    {
        col = LinearToSrgb(col);
    }
    return float4(col, isfinite(sharp.a) ? sharp.a : 1.0);
}

// ----------------------------------------------------------------------------
// Pass 6 (1x1 pixel): Center-Crosshair 3x3 Median Spot-Focus (.r), Multi-Zone Subject AF (.g),
// and Coarse Full-Screen Min Scene Depth (.b) for lossless near-field/passthrough gating
// ----------------------------------------------------------------------------
float4 PS_SampleFocusMeter(VSOut inp) : SV_Target0
{
    // 1. Center 3x3 median spot-focus meter (Photo Mode L3)
    float2 c    = float2(0.5, 0.5);
    float2 step = gRcpFullSize * 2.0;

    float d[9];
    int idx = 0;
    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            float rawZ = gLinearZ.SampleLevel(gPointClamp, c + float2(float(ox), float(oy)) * step, 0).r;
            d[idx++] = (rawZ > 0.001 && rawZ < 1e7) ? clamp(rawZ, 0.05, 10000.0) : 10000.0;
        }
    }

    // Exact 9-element bubble/insertion sort up to median (element 4); runs on a single pixel.
    [unroll]
    for (int i = 0; i < 5; ++i)
    {
        [unroll]
        for (int j = i + 1; j < 9; ++j)
        {
            float lo = min(d[i], d[j]);
            float hi = max(d[i], d[j]);
            d[i] = lo;
            d[j] = hi;
        }
    }
    float centerMedian = d[4];

    // 2. 5x5 Car-Bounded Surface AF:
    //    Samples strictly inside gAfUvRect (projected 3D player-car OBB in driving/exit/crashes,
    //    or Hideout hero framing box) and rejects any tap outside gAfZRange (foreground road,
    //    barriers, sparks, background walls/sky/signs). Returns -1.0 when occluded (0 valid taps)
    //    so CPU holds the known car distance instead of hunting into the background.
    float zGrid[25];
    uint validCount = 0U;
    uint gIdx = 0U;
    [unroll]
    for (uint gy = 0U; gy < 5U; ++gy)
    {
        float ty = 0.12 + float(gy) * 0.19;
        float v  = lerp(gAfUvRect.y, gAfUvRect.w, ty);
        [unroll]
        for (uint gx = 0U; gx < 5U; ++gx)
        {
            float tx = 0.12 + float(gx) * 0.19;
            float u  = lerp(gAfUvRect.x, gAfUvRect.z, tx);
            float rawZ = gLinearZ.SampleLevel(gPointClamp, float2(u, v), 0).r;
            bool ok = (rawZ >= gAfZRange.x && rawZ <= gAfZRange.y);
            zGrid[gIdx++] = ok ? rawZ : 100000.0;
            validCount += ok ? 1U : 0U;
        }
    }

    // Partial selection sort of the 11 nearest samples (indices 0..10) on 1 single pixel
    [loop]
    for (uint a = 0U; a < 11U; ++a)
    {
        [loop]
        for (uint b = a + 1U; b < 25U; ++b)
        {
            float lo = min(zGrid[a], zGrid[b]);
            float hi = max(zGrid[a], zGrid[b]);
            zGrid[a] = lo;
            zGrid[b] = hi;
        }
    }

    float zoneAf = -1.0;
    if (validCount >= 5U)
    {
        // Select the configured percentile band (gAfZRange.z: ~0.14 on full-car Garage views so a pointed
        // 3/4 front nose/badge/headlight isn't skipped by the larger cabin/door area, ~0.30 on car-OBB
        // Exit/Crash shots and macro rim close-ups).
        uint k = clamp(uint(float(validCount) * gAfZRange.z), 1U, 9U);
        k = min(k, validCount - 2U);
        zoneAf = (zGrid[k - 1U] + zGrid[k] + zGrid[k + 1U]) * (1.0 / 3.0);
    }
    else if (validCount >= 3U)
    {
        zoneAf = (zGrid[0] + zGrid[1] + zGrid[2]) * (1.0 / 3.0);
    }
    else if (validCount >= 1U)
    {
        zoneAf = zGrid[0];
    }

    // 3. Coarse 12x8 full-screen minimum depth scan on 1 single thread (~2 us) so deep-focus gameplay
    //    frames know actual closest foreground geometry instead of assuming an object at 0.15 m.
    float minSceneZ = 10000.0;
    [loop]
    for (uint sy = 0U; sy < 8U; ++sy)
    {
        float sv = (float(sy) + 0.5) * (1.0 / 8.0);
        [unroll]
        for (uint sx = 0U; sx < 12U; ++sx)
        {
            float su = (float(sx) + 0.5) * (1.0 / 12.0);
            float sz = gLinearZ.SampleLevel(gPointClamp, float2(su, sv), 0).r;
            if (sz > 0.05 && sz < 10000.0)
            {
                minSceneZ = min(minSceneZ, sz);
            }
        }
    }

    return float4(centerMedian, zoneAf, minSceneZ, 0.0);
}
)HLSL";

// ============================================================================
// Internal D3D11 State & Synchronization (Zero thread_local, Zero .tls)
// ============================================================================

struct RenderTargetPair {
    ID3D11Texture2D*          tex = nullptr;
    ID3D11RenderTargetView*   rtv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;

    void Release() noexcept {
        if (srv) { srv->Release(); srv = nullptr; }
        if (rtv) { rtv->Release(); rtv = nullptr; }
        if (tex) { tex->Release(); tex = nullptr; }
    }
};

struct PyramidTarget {
    ID3D11Texture2D*          tex = nullptr;
    ID3D11RenderTargetView*   rtv0 = nullptr;
    ID3D11ShaderResourceView* srvMip0 = nullptr;
    ID3D11ShaderResourceView* srvFull = nullptr;
    // Separate per-mip scratch textures for mips 1..4 so Pass 1B NEVER binds two mips of the same
    // compressed FP16 texture simultaneously as RTV + SRV (eliminates AMD RDNA 2 DCC mip-tail TDR).
    RenderTargetPair          scratch[kPyramidMips - 1]{};
    uint32_t                  mipW[kPyramidMips]{};
    uint32_t                  mipH[kPyramidMips]{};

    void Release() noexcept {
        if (srvFull) { srvFull->Release(); srvFull = nullptr; }
        if (srvMip0) { srvMip0->Release(); srvMip0 = nullptr; }
        if (rtv0)    { rtv0->Release();    rtv0    = nullptr; }
        for (uint32_t i = 0; i < kPyramidMips - 1; ++i) {
            scratch[i].Release();
        }
        for (uint32_t i = 0; i < kPyramidMips; ++i) {
            mipW[i] = mipH[i] = 0;
        }
        if (tex) { tex->Release(); tex = nullptr; }
    }
};

SRWLOCK g_paramsLock = SRWLOCK_INIT;
DiaphragmDofPhotoParams g_photoParams{};

SRWLOCK g_d3dLock = SRWLOCK_INIT;
ID3D11Device*             g_device        = nullptr;
bool                      g_compileFailed = false;

ID3D11VertexShader*       g_vsFullscreen    = nullptr;
ID3D11PixelShader*        g_psCopy          = nullptr;
ID3D11PixelShader*        g_psPrefilter        = nullptr;
ID3D11PixelShader*        g_psPrefilterFarOnly = nullptr;
ID3D11PixelShader*        g_psDownsamplePyr    = nullptr;
ID3D11PixelShader*        g_psTileReduce       = nullptr;
ID3D11PixelShader*        g_psTileMaxH         = nullptr;
ID3D11PixelShader*        g_psTileMaxV         = nullptr;
ID3D11PixelShader*        g_psGatherFar        = nullptr;
ID3D11PixelShader*        g_psGatherNear       = nullptr;
ID3D11PixelShader*        g_psNearTent         = nullptr;
ID3D11PixelShader*        g_psComposite        = nullptr;
ID3D11PixelShader*        g_psCompositeFarOnly = nullptr;
ID3D11PixelShader*        g_psFocusMeter       = nullptr;

ID3D11Buffer*             g_cbFrame       = nullptr;
ID3D11Buffer*             g_cbKernel      = nullptr;
ID3D11SamplerState*       g_sampLinear    = nullptr;
ID3D11SamplerState*       g_sampPoint     = nullptr;
ID3D11BlendState*         g_blendOpaque   = nullptr;
ID3D11DepthStencilState*  g_dsDisabled    = nullptr;
ID3D11RasterizerState*    g_rsNoCull      = nullptr;

uint32_t                  g_rtFullW       = 0;
uint32_t                  g_rtFullH       = 0;
uint32_t                  g_rtHalfW       = 0;
uint32_t                  g_rtHalfH       = 0;
uint32_t                  g_rtTileW       = 0;
uint32_t                  g_rtTileH       = 0;

PyramidTarget             g_rtFarPyr{};     // Half-res RGBA16F 5-mip pyramid (bleed-free Far color + radius)
PyramidTarget             g_rtNearPyr{};    // Half-res RGBA16F 5-mip pyramid (coverage-premult Near color + cov)
PyramidTarget             g_rtCocHalf{};    // Half-res RG16F   5-mip pyramid (coverage-premult NearR, FarR)
RenderTargetPair          g_rtFarB{};       // Half-res RGBA16F (Direct crisp Far Gather -> Composite)
RenderTargetPair          g_rtNearB{};      // Half-res RGBA16F (Near Gather output)
RenderTargetPair          g_rtNearClean{};  // Half-res RGBA16F (Soft Near Tent cleanup output)
RenderTargetPair          g_rtTileMaxH{};   // 1/8-res  R16F    (TileMax H)
RenderTargetPair          g_rtTileMaxV{};    // 1/8-res  R16F    (TileMax V)
RenderTargetPair          g_rtFocusMeter{};  // 1x1      RGBA32F (.r = center median, .g = multi-zone AF, .b = minSceneZ)
constexpr uint32_t        kFocusStagingSlots = 3U;
ID3D11Texture2D*          g_stagingDepth[kFocusStagingSlots]{};
uint64_t                  g_depthStagingFrameCount = 0;
uint64_t                  g_depthLastReadFrameIdx  = 0;
bool                      g_depthHasRead           = false;
bool                      g_minSceneZValid         = false;
float                     g_minSceneZMeters        = 0.35f;
uint32_t                  g_postCutNearGuardFrames = 0U;
std::atomic<float>        g_centerDepthMeters{-1.0f};
std::atomic<float>        g_activeFocusMeters{-1.0f};

// Diopter-space (1/S) continuous AF motor + smooth iris / AF-to-car-focus blend state (guarded by g_d3dLock)
bool                      g_afValid            = false;
float                     g_afTargetDiopter    = 0.2f;
float                     g_afSmoothedDiopter  = 0.2f;
float                     g_afLastRawMeters    = -1.0f;
bool                      g_afPrevCamValid     = false;
float                     g_afPrevCamPos[3]{};
bool                      g_afSnapPending      = false;
uint64_t                  g_afCutFrameIndex    = 0;
bool                      g_pmWasAutoFocus     = false;
bool                      g_opticsPrimed       = false;
float                     g_liveLog2FStop      = 3.4594316f; // log2(11.0f)
float                     g_liveAfBlend        = 0.0f;       // 1.0 = car-surface AF, 0.0 = car-center focus
LARGE_INTEGER             g_afQpcFreq{};
LARGE_INTEGER             g_afLastQpc{};
int                       g_lastLoggedDofMode  = 0; // 0=none, 1=gameplay, 2=garage, 3=exitOrCrash

void ReleaseDeferredDofLocked() noexcept;

// Cached CPU kernel parameters so we only rebuild & upload cbKernel when fStop or ringCount changes.
float                     g_cachedKernelFStop = -1.0f;
int                       g_cachedKernelRings = -1;
int                       g_cachedTapCount    = 0;
float                     g_cachedCatsEye     = 0.0f;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_drawSpriteDofHook{};
std::atomic<bool>         g_installed{false};
std::atomic<bool>         g_shuttingDown{false};
std::atomic<uint32_t>     g_activeHookCalls{0};
std::atomic<bool>         g_loggedFirstDraw{false};
ru::seh::FaultSite        g_sehFaultSite{"DiaphragmDof::ExtractInputs"};

// ============================================================================
// Real 7-Blade Cinema Prime Dynamic Iris Curve & CPU Kernel Generator
// ============================================================================

struct CinemaIrisCurve {
    float irisSharpness = 0.48f; // 0 = circle, 1 = crisp 7-blade heptagon
    float catsEye       = 0.12f; // mechanical lens-barrel corner clipping
    float farRim        = 0.36f; // asymmetric spherical aberration glowing Far rim (Near is always soft 0.0)
};

// Smooth log2(fStop) interpolation matching Cooke / Zeiss Super Speed 7-blade cinema prime
// with distinct, jewel-like Cinema outer rim & legible 7-blade diaphragm silhouette:
//   f/1.4: iris=0.16, catsEye=0.34, farRim=0.58
//   f/2.0: iris=0.44, catsEye=0.24, farRim=0.54
//   f/2.8: iris=0.70, catsEye=0.14, farRim=0.48
//   f/4.0: iris=0.86, catsEye=0.06, farRim=0.40
//   f/5.6: iris=0.94, catsEye=0.02, farRim=0.30
//   f/8.0+:iris=0.98, catsEye=0.00, farRim=0.18
CinemaIrisCurve EvaluateCinema7BladeCurve(float fStop) noexcept {
    struct Knot { float stop; float iris; float ce; float rim; };
    static constexpr Knot kKnots[6] = {
        {1.4f, 0.16f, 0.34f, 0.58f},
        {2.0f, 0.44f, 0.24f, 0.54f},
        {2.8f, 0.70f, 0.14f, 0.48f},
        {4.0f, 0.86f, 0.06f, 0.40f},
        {5.6f, 0.94f, 0.02f, 0.30f},
        {8.0f, 0.98f, 0.00f, 0.18f},
    };
    const float N = (std::clamp)(fStop, 1.4f, 22.0f);
    if (N <= kKnots[0].stop) {
        return {kKnots[0].iris, kKnots[0].ce, kKnots[0].rim};
    }
    if (N >= kKnots[5].stop) {
        return {kKnots[5].iris, kKnots[5].ce, kKnots[5].rim};
    }
    const float logN = std::log2(N);
    for (int i = 0; i < 5; ++i) {
        if (N <= kKnots[i + 1].stop) {
            const float l0 = std::log2(kKnots[i].stop);
            const float l1 = std::log2(kKnots[i + 1].stop);
            const float t  = (std::clamp)((logN - l0) / (std::max)(l1 - l0, 1e-4f), 0.0f, 1.0f);
            return {
                kKnots[i].iris + (kKnots[i + 1].iris - kKnots[i].iris) * t,
                kKnots[i].ce   + (kKnots[i + 1].ce   - kKnots[i].ce)   * t,
                kKnots[i].rim  + (kKnots[i + 1].rim  - kKnots[i].rim)  * t,
            };
        }
    }
    return {kKnots[5].iris, kKnots[5].ce, kKnots[5].rim};
}

// Precomputes exact 7-fold symmetric concentric rings (R=3:43, R=4:71, R=5:106, R=6:148 taps)
// directly into DofKernelCB on CPU so the GPU pays ZERO trig instructions per tap.
int Build7BladeCinemaKernel(float fStop, int ringCount, DofKernelCB& outCb, float& outCatsEye) noexcept {
    constexpr int   kBlades = 7;
    constexpr float kSector = 2.0f * kPi / static_cast<float>(kBlades);
    constexpr float kRot    = -kPi / 14.0f; // Classic organic Cinema heptagon (flat base, soft top apex)
    const float     cosHalf = std::cos(0.5f * kSector);

    const int R = (std::clamp)(ringCount, 1, 6);
    const CinemaIrisCurve curve = EvaluateCinema7BladeCurve(fStop);
    outCatsEye = curve.catsEye;

    std::memset(&outCb, 0, sizeof(outCb));

    int idx = 0;
    float farWSum  = 0.0f;
    float nearWSum = 0.0f;

    auto evalWeights = [&](float u, float& wFar, float& wNear) noexcept {
        // Asymmetric Spherical Aberration:
        //   Far: punchy glowing outer cinema rim (u^4 concentrates luminous ring cleanly on the 7-blade perimeter)
        //   Near: feathered soft-edge melt (Rim = 0.0)
        const float centerFar = 1.0f - 0.32f * curve.farRim;
        const float rimFar    = 1.0f + 0.95f * curve.farRim;
        const float u2        = u * u;
        wFar  = centerFar + (rimFar - centerFar) * (u2 * u2);
        wNear = 0.90f * (1.0f - 0.36f * u2);
    };

    // Ring 0: center tap
    {
        float wf = 1.0f, wn = 1.0f;
        evalWeights(0.0f, wf, wn);
        outCb.taps[idx][0] = 0.0f;
        outCb.taps[idx][1] = 0.0f;
        outCb.taps[idx][2] = wf;
        outCb.taps[idx][3] = wn;
        farWSum  += wf;
        nearWSum += wn;
        ++idx;
    }

    // Concentric 7-fold symmetric rings (every ring has 7 * r taps -> exact vertex & edge alignment)
    for (int r = 1; r <= R; ++r) {
        const float u = static_cast<float>(r) / static_cast<float>(R);
        const int tapsInRing = kBlades * r;
        float wf = 1.0f, wn = 1.0f;
        evalWeights(u, wf, wn);

        for (int k = 0; k < tapsInRing && idx < static_cast<int>(kMaxKernelTaps); ++k) {
            const float localTheta = (2.0f * kPi * static_cast<float>(k)) / static_cast<float>(tapsInRing);
            const float theta      = localTheta + kRot;
            // Exact polar 7-blade polygon radius aligned to localTheta so corner vertices stay sharp on all rings.
            float a = std::fmod(localTheta, kSector);
            if (a < 0.0f) a += kSector;
            a -= 0.5f * kSector;
            const float rPoly = cosHalf / (std::max)(std::cos(a), 0.1f);
            // Smooth dynamic iris blend: round wide open -> crisp 7-blade heptagon stopped down
            const float rShaped = u * ((1.0f - curve.irisSharpness) + curve.irisSharpness * rPoly);

            outCb.taps[idx][0] = rShaped * std::cos(theta);
            outCb.taps[idx][1] = rShaped * std::sin(theta);
            outCb.taps[idx][2] = wf;
            outCb.taps[idx][3] = wn;
            farWSum  += wf;
            nearWSum += wn;
            ++idx;
        }
    }

    // Normalize weights so weighted averages stay well-conditioned in [0..1]
    const float invFar  = (farWSum  > 1e-5f) ? (1.0f / farWSum)  : 1.0f;
    const float invNear = (nearWSum > 1e-5f) ? (1.0f / nearWSum) : 1.0f;
    for (int i = 0; i < idx; ++i) {
        outCb.taps[i][2] *= invFar;
        outCb.taps[i][3] *= invNear;
    }
    return idx;
}

// ============================================================================
// D3D11 Resource Management & Full Context State Save/Restore
// ============================================================================

void ReleaseTargetsLocked() noexcept {
    g_rtFarPyr.Release();
    g_rtNearPyr.Release();
    g_rtCocHalf.Release();
    g_rtFarB.Release();
    g_rtNearB.Release();
    g_rtNearClean.Release();
    g_rtTileMaxH.Release();
    g_rtTileMaxV.Release();
    g_rtFullW = g_rtFullH = g_rtHalfW = g_rtHalfH = g_rtTileW = g_rtTileH = 0;
}

void ReleaseAllD3DResourcesLocked() noexcept {
    ReleaseDeferredDofLocked();
    ReleaseTargetsLocked();
    if (g_vsFullscreen)    { g_vsFullscreen->Release();    g_vsFullscreen    = nullptr; }
    if (g_psCopy)          { g_psCopy->Release();          g_psCopy          = nullptr; }
    if (g_psPrefilter)        { g_psPrefilter->Release();        g_psPrefilter        = nullptr; }
    if (g_psPrefilterFarOnly) { g_psPrefilterFarOnly->Release(); g_psPrefilterFarOnly = nullptr; }
    if (g_psDownsamplePyr)    { g_psDownsamplePyr->Release();    g_psDownsamplePyr    = nullptr; }
    if (g_psTileReduce)       { g_psTileReduce->Release();       g_psTileReduce       = nullptr; }
    if (g_psTileMaxH)         { g_psTileMaxH->Release();         g_psTileMaxH         = nullptr; }
    if (g_psTileMaxV)         { g_psTileMaxV->Release();         g_psTileMaxV         = nullptr; }
    if (g_psGatherFar)        { g_psGatherFar->Release();        g_psGatherFar        = nullptr; }
    if (g_psGatherNear)       { g_psGatherNear->Release();       g_psGatherNear       = nullptr; }
    if (g_psNearTent)         { g_psNearTent->Release();         g_psNearTent         = nullptr; }
    if (g_psComposite)        { g_psComposite->Release();        g_psComposite        = nullptr; }
    if (g_psCompositeFarOnly) { g_psCompositeFarOnly->Release(); g_psCompositeFarOnly = nullptr; }
    if (g_psFocusMeter)       { g_psFocusMeter->Release();       g_psFocusMeter       = nullptr; }
    g_rtFocusMeter.Release();
    for (auto*& st : g_stagingDepth) { if (st) { st->Release(); st = nullptr; } }
    g_depthStagingFrameCount = 0;
    g_depthLastReadFrameIdx  = 0;
    g_depthHasRead           = false;
    g_minSceneZValid         = false;
    g_minSceneZMeters        = 0.35f;
    g_postCutNearGuardFrames = 0U;
    g_centerDepthMeters.store(-1.0f, std::memory_order_release);
    g_activeFocusMeters.store(-1.0f, std::memory_order_release);
    g_afValid           = false;
    g_afTargetDiopter   = 0.2f;
    g_afSmoothedDiopter = 0.2f;
    g_afLastRawMeters   = -1.0f;
    g_afPrevCamValid    = false;
    g_afSnapPending     = false;
    g_afCutFrameIndex   = 0;
    g_pmWasAutoFocus    = false;
    g_opticsPrimed      = false;
    g_liveLog2FStop     = 3.4594316f;
    g_liveAfBlend       = 0.0f;
    g_afLastQpc.QuadPart = 0;
    g_lastLoggedDofMode = 0;
    if (g_cbFrame)      { g_cbFrame->Release();      g_cbFrame      = nullptr; }
    if (g_cbKernel)     { g_cbKernel->Release();     g_cbKernel     = nullptr; }
    if (g_sampLinear)   { g_sampLinear->Release();   g_sampLinear   = nullptr; }
    if (g_sampPoint)    { g_sampPoint->Release();    g_sampPoint    = nullptr; }
    if (g_blendOpaque)  { g_blendOpaque->Release();  g_blendOpaque  = nullptr; }
    if (g_dsDisabled)   { g_dsDisabled->Release();   g_dsDisabled   = nullptr; }
    if (g_rsNoCull)     { g_rsNoCull->Release();     g_rsNoCull     = nullptr; }
    if (g_device)       { g_device->Release();       g_device       = nullptr; }
    g_cachedKernelFStop = -1.0f;
    g_cachedKernelRings = -1;
    g_cachedTapCount    = 0;
    g_cachedCatsEye     = -1.0f;
}

bool CreateRenderTargetPair(
    ID3D11Device* device,
    uint32_t w,
    uint32_t h,
    DXGI_FORMAT fmt,
    RenderTargetPair& out) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width              = w;
    td.Height             = h;
    td.MipLevels          = 1;
    td.ArraySize          = 1;
    td.Format             = fmt;
    td.SampleDesc.Count   = 1;
    td.SampleDesc.Quality = 0;
    td.Usage              = D3D11_USAGE_DEFAULT;
    td.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&td, nullptr, &out.tex)) || !out.tex) {
        out.Release();
        return false;
    }
    if (FAILED(device->CreateRenderTargetView(out.tex, nullptr, &out.rtv)) || !out.rtv) {
        out.Release();
        return false;
    }
    if (FAILED(device->CreateShaderResourceView(out.tex, nullptr, &out.srv)) || !out.srv) {
        out.Release();
        return false;
    }
    return true;
}

bool CreatePyramidTarget(
    ID3D11Device* device,
    uint32_t w,
    uint32_t h,
    DXGI_FORMAT fmt,
    PyramidTarget& out) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width              = w;
    td.Height             = h;
    td.MipLevels          = kPyramidMips;
    td.ArraySize          = 1;
    td.Format             = fmt;
    td.SampleDesc.Count   = 1;
    td.SampleDesc.Quality = 0;
    td.Usage              = D3D11_USAGE_DEFAULT;
    td.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&td, nullptr, &out.tex)) || !out.tex) {
        out.Release();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC fullSrvDesc{};
    fullSrvDesc.Format                    = fmt;
    fullSrvDesc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    fullSrvDesc.Texture2D.MostDetailedMip = 0;
    fullSrvDesc.Texture2D.MipLevels       = kPyramidMips;
    if (FAILED(device->CreateShaderResourceView(out.tex, &fullSrvDesc, &out.srvFull)) || !out.srvFull) {
        out.Release();
        return false;
    }

    uint32_t mw = w;
    uint32_t mh = h;
    for (uint32_t m = 0; m < kPyramidMips; ++m) {
        out.mipW[m] = mw;
        out.mipH[m] = mh;

        if (m == 0) {
            D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
            rtvDesc.Format             = fmt;
            rtvDesc.ViewDimension      = D3D11_RTV_DIMENSION_TEXTURE2D;
            rtvDesc.Texture2D.MipSlice = 0;
            if (FAILED(device->CreateRenderTargetView(out.tex, &rtvDesc, &out.rtv0)) || !out.rtv0) {
                out.Release();
                return false;
            }

            D3D11_SHADER_RESOURCE_VIEW_DESC mipSrvDesc{};
            mipSrvDesc.Format                    = fmt;
            mipSrvDesc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
            mipSrvDesc.Texture2D.MostDetailedMip = 0;
            mipSrvDesc.Texture2D.MipLevels       = 1;
            if (FAILED(device->CreateShaderResourceView(out.tex, &mipSrvDesc, &out.srvMip0)) || !out.srvMip0) {
                out.Release();
                return false;
            }
        } else {
            if (!CreateRenderTargetPair(device, mw, mh, fmt, out.scratch[m - 1])) {
                out.Release();
                return false;
            }
        }

        mw = (std::max)(1U, mw >> 1U);
        mh = (std::max)(1U, mh >> 1U);
    }
    return true;
}

bool EnsureShadersAndStatesLocked(ID3D11Device* device) noexcept {
    if (!device) {
        return false;
    }
    if (g_device == device && g_vsFullscreen && g_psComposite && g_cbFrame && g_cbKernel) {
        return true;
    }
    if (g_compileFailed && g_device == device) {
        return false;
    }

    ReleaseAllD3DResourcesLocked();
    device->AddRef();
    g_device = device;
    g_compileFailed = false;

    auto failCompile = [&]() noexcept -> bool {
        ReleaseAllD3DResourcesLocked();
        device->AddRef();
        g_device = device;
        g_compileFailed = true;
        return false;
    };

    auto makeVS = [&](const char* entry, ID3D11VertexShader** out) -> bool {
        ID3DBlob* blob = nullptr;
        if (!CompileHlslShader(
                "DiaphragmDof",
                kDiaphragmDofHlsl,
                sizeof(kDiaphragmDofHlsl) - 1,
                "DiaphragmDof.hlsl",
                entry,
                "vs_5_0",
                blob)) {
            return false;
        }
        const HRESULT hr = device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
        SafeRelease(blob);
        return SUCCEEDED(hr) && *out != nullptr;
    };
    auto makePS = [&](const char* entry, ID3D11PixelShader** out) -> bool {
        ID3DBlob* blob = nullptr;
        if (!CompileHlslShader(
                "DiaphragmDof",
                kDiaphragmDofHlsl,
                sizeof(kDiaphragmDofHlsl) - 1,
                "DiaphragmDof.hlsl",
                entry,
                "ps_5_0",
                blob)) {
            return false;
        }
        const HRESULT hr = device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
        SafeRelease(blob);
        return SUCCEEDED(hr) && *out != nullptr;
    };

    if (!makeVS("VS_Fullscreen",          &g_vsFullscreen)       ||
        !makePS("PS_Copy",                &g_psCopy)             ||
        !makePS("PS_Prefilter",           &g_psPrefilter)        ||
        !makePS("PS_Prefilter_FarOnly",   &g_psPrefilterFarOnly) ||
        !makePS("PS_DownsamplePyramid",   &g_psDownsamplePyr)    ||
        !makePS("PS_TileReduce",          &g_psTileReduce)       ||
        !makePS("PS_TileMaxH",            &g_psTileMaxH)         ||
        !makePS("PS_TileMaxV",            &g_psTileMaxV)         ||
        !makePS("PS_DiaphragmGatherFar",  &g_psGatherFar)        ||
        !makePS("PS_DiaphragmGatherNear", &g_psGatherNear)       ||
        !makePS("PS_NearTentCleanup",     &g_psNearTent)         ||
        !makePS("PS_Composite",           &g_psComposite)        ||
        !makePS("PS_Composite_FarOnly",   &g_psCompositeFarOnly) ||
        !makePS("PS_SampleFocusMeter",    &g_psFocusMeter)) {
        return failCompile();
    }

    // 1x1 RGBA32_FLOAT target + 3-slot ring staging buffer for zero-stall spot-focus + AF + minSceneZ
    if (CreateRenderTargetPair(device, 1U, 1U, DXGI_FORMAT_R32G32B32A32_FLOAT, g_rtFocusMeter)) {
        D3D11_TEXTURE2D_DESC stdDesc{};
        stdDesc.Width              = 1;
        stdDesc.Height             = 1;
        stdDesc.MipLevels          = 1;
        stdDesc.ArraySize          = 1;
        stdDesc.Format             = DXGI_FORMAT_R32G32B32A32_FLOAT;
        stdDesc.SampleDesc.Count   = 1;
        stdDesc.Usage              = D3D11_USAGE_STAGING;
        stdDesc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
        for (uint32_t i = 0; i < kFocusStagingSlots; ++i) {
            (void)device->CreateTexture2D(&stdDesc, nullptr, &g_stagingDepth[i]);
        }
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    cbDesc.ByteWidth = sizeof(DofFrameCB);
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &g_cbFrame)) || !g_cbFrame) {
        return failCompile();
    }
    cbDesc.ByteWidth = sizeof(DofKernelCB);
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &g_cbKernel)) || !g_cbKernel) {
        return failCompile();
    }

    D3D11_SAMPLER_DESC sd{};
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(device->CreateSamplerState(&sd, &g_sampLinear))) {
        return failCompile();
    }
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(device->CreateSamplerState(&sd, &g_sampPoint))) {
        return failCompile();
    }

    D3D11_BLEND_DESC bd{};
    bd.IndependentBlendEnable = FALSE;
    bd.RenderTarget[0].BlendEnable           = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd, &g_blendOpaque))) {
        return failCompile();
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable   = FALSE;
    dsd.StencilEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&dsd, &g_dsDisabled))) {
        return failCompile();
    }

    D3D11_RASTERIZER_DESC rsd{};
    rsd.FillMode              = D3D11_FILL_SOLID;
    rsd.CullMode              = D3D11_CULL_NONE;
    rsd.DepthClipEnable       = TRUE;
    rsd.ScissorEnable         = FALSE;
    if (FAILED(device->CreateRasterizerState(&rsd, &g_rsNoCull))) {
        return failCompile();
    }

    log::Info("DiaphragmDof: compiled 7-blade Cinema Prime Near+Far Mipmapped Bokeh DX11 shaders (vs_5_0 + 13x ps_5_0).");
    return true;
}

bool EnsureRenderTargetsLocked(ID3D11Device* device, uint32_t fullW, uint32_t fullH) noexcept {
    if (fullW < 64U || fullH < 64U || fullW > 16384U || fullH > 16384U) {
        return false;
    }
    if (g_rtFullW == fullW && g_rtFullH == fullH && g_rtFarPyr.srvFull && g_rtNearClean.srv && g_rtTileMaxV.srv) {
        return true;
    }

    ReleaseTargetsLocked();

    const uint32_t halfW = (fullW + 1U) / 2U;
    const uint32_t halfH = (fullH + 1U) / 2U;
    const uint32_t tileW = (std::max)(1U, (halfW + 3U) / 4U);
    const uint32_t tileH = (std::max)(1U, (halfH + 3U) / 4U);

    if (!CreatePyramidTarget(device, halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, g_rtFarPyr)     ||
        !CreatePyramidTarget(device, halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, g_rtNearPyr)    ||
        !CreatePyramidTarget(device, halfW, halfH, DXGI_FORMAT_R16G16_FLOAT,       g_rtCocHalf)    ||
        !CreateRenderTargetPair(device, halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, g_rtFarB)    ||
        !CreateRenderTargetPair(device, halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, g_rtNearB)   ||
        !CreateRenderTargetPair(device, halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, g_rtNearClean)||
        !CreateRenderTargetPair(device, tileW, tileH, DXGI_FORMAT_R16_FLOAT,          g_rtTileMaxH)||
        !CreateRenderTargetPair(device, tileW, tileH, DXGI_FORMAT_R16_FLOAT,          g_rtTileMaxV)) {
        ReleaseTargetsLocked();
        log::Error("DiaphragmDof: failed to allocate half-res/tile targets for %ux%u.", fullW, fullH);
        return false;
    }

    g_rtFullW = fullW;
    g_rtFullH = fullH;
    g_rtHalfW = halfW;
    g_rtHalfH = halfH;
    g_rtTileW = tileW;
    g_rtTileH = tileH;
    return true;
}

// Complete D3D11 immediate-context state guard so Frostbite's Dx11RenderContext cache sees zero drift.
using ScopedD3D11State = ScopedD3dState<SavedCombinedD3dState<
    D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, 16u, 2u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, true, true>>;

// ============================================================================
// SEH Parameter Extraction From Frostbite PostProcessSystem::drawSpriteDof
// ============================================================================

struct SpriteDofCallInputs {
    ID3D11DeviceContext*      d3dCtx   = nullptr;
    ID3D11ShaderResourceView* depthSrv = nullptr;
    ID3D11ShaderResourceView* srcSrv   = nullptr;
    ID3D11RenderTargetView*   dstRtv   = nullptr;
    uint32_t                  width    = 0;
    uint32_t                  height   = 0;

    // Vanilla Frostbite DofComponentState / GPPS values (used outside Photo Mode, e.g. garage exit)
    uint8_t                   dofIsSprite             = 0;
    uint8_t                   hasActiveVignetteOrAddBlur = 0;
    float                     vanillaFocusDist        = 10.0f;
    float                     vanillaFarStart         = 5.0f;
    float                     vanillaFarEnd           = 20.0f;
    float                     vanillaBlurMaxPct       = 0.0f; // 0..100 (% of view height)
    float                     vanillaBlurFactor       = 1.0f;

    // Live WorldRendererView / RenderView camera & player car focus / projected 3D OBB telemetry:
    uint8_t                   isCameraCut             = 0;
    bool                      hasCamPos               = false;
    float                     camPos[3]{};
    bool                      hasCamMatrices          = false;
    float                     camXf[16]{};
    float                     camProj[16]{};
    uintptr_t                 localCarComp            = 0;
    bool                      hasLiveCarFocus         = false;
    float                     localCarCenter[3]{};
    float                     camToCarDist            = 0.0f;
    float                     camToCarPlanarZ         = 0.0f;
    bool                      carAnyCornerInFront     = false;
    float                     liveVerticalFovDeg      = 53.0f;
    float                     liveFocalLengthMm       = 24.0f;
    float                     liveNearPlane           = 0.25f;
    bool                      hasCarScreenBox         = false;
    float                     carUvMin[2]{0.0f, 0.0f};
    float                     carUvMax[2]{1.0f, 1.0f};
    float                     carZMin                 = 0.35f;
    float                     carZMax                 = 250.0f;
};

struct PendingDofState {
    bool                valid = false;
    SpriteDofCallInputs inputs{};
};

struct PreparedDofState {
    DofFrameCB                fcb{};
    ID3D11ShaderResourceView* depthSrv      = nullptr;
    uint32_t                  maxMipNeeded  = 0U;
    uint32_t                  fullW         = 0U;
    uint32_t                  fullH         = 0U;
    int                       targetRings   = 0;
    bool                      valid         = false;
    bool                      skipNearField = false;
    uint8_t                   pad[6]{};
};
static_assert(sizeof(PreparedDofState) == 176U, "PreparedDofState must stay 16-byte aligned");

PendingDofState  g_pendingDof{};
PreparedDofState g_preparedDof{};

void ReleasePendingDofLocked() noexcept {
    if (g_pendingDof.inputs.depthSrv) {
        g_pendingDof.inputs.depthSrv->Release();
        g_pendingDof.inputs.depthSrv = nullptr;
    }
    g_pendingDof.valid  = false;
    g_pendingDof.inputs = SpriteDofCallInputs{};
}

void ReleasePreparedDofLocked() noexcept {
    if (g_preparedDof.depthSrv) {
        g_preparedDof.depthSrv->Release();
        g_preparedDof.depthSrv = nullptr;
    }
    g_preparedDof.valid         = false;
    g_preparedDof.skipNearField = false;
    g_preparedDof.maxMipNeeded  = 0U;
    g_preparedDof.fullW         = 0U;
    g_preparedDof.fullH         = 0U;
    g_preparedDof.targetRings   = 0;
}

void ReleaseDeferredDofLocked() noexcept {
    ReleasePendingDofLocked();
    ReleasePreparedDofLocked();
}

struct ProjectedVehicleBox {
    bool  hasFocus         = false;
    bool  hasBox           = false;
    bool  anyCornerInFront = false;
    float center[3]{};
    float dist             = 0.0f;
    float planarZ          = 0.0f;
    float uvMin[2]{0.0f, 0.0f};
    float uvMax[2]{1.0f, 1.0f};
    float zMin             = 0.35f;
    float zMax             = 250.0f;
};

ProjectedVehicleBox ProjectVehicleObb(
    const float carXf[16],
    const float camXf[16],
    const float camProj[16],
    bool camProjValid) noexcept {
    ProjectedVehicleBox res{};
    const float rSq = carXf[0] * carXf[0] + carXf[1] * carXf[1] + carXf[2] * carXf[2];
    const float uSq = carXf[4] * carXf[4] + carXf[5] * carXf[5] + carXf[6] * carXf[6];
    const float fSq = carXf[8] * carXf[8] + carXf[9] * carXf[9] + carXf[10] * carXf[10];
    const bool carBasisOk =
        std::isfinite(rSq) && std::isfinite(uSq) && std::isfinite(fSq) &&
        rSq > 0.5f && rSq < 2.0f && uSq > 0.5f && uSq < 2.0f && fSq > 0.5f && fSq < 2.0f;

    const float cx = carXf[12] + (carBasisOk ? (0.65f * carXf[4]) : 0.0f);
    const float cy = carXf[13] + (carBasisOk ? (0.65f * carXf[5]) : 0.65f);
    const float cz = carXf[14] + (carBasisOk ? (0.65f * carXf[6]) : 0.0f);
    const float dx = cx - camXf[12];
    const float dy = cy - camXf[13];
    const float dz = cz - camXf[14];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(dist) || dist >= 500.0f) {
        return res;
    }

    // View-space planar Z along camera LookDir (-camXf.row2) matches gLinearZ on off-center framing.
    const float centerPlanarZ = -(dx * camXf[8] + dy * camXf[9] + dz * camXf[10]);

    res.hasFocus  = true;
    res.center[0] = cx;
    res.center[1] = cy;
    res.center[2] = cz;
    res.dist      = dist;
    res.planarZ   = (std::isfinite(centerPlanarZ) && centerPlanarZ > 0.25f) ? centerPlanarZ : dist;

    if (!camProjValid || !carBasisOk) {
        return res;
    }

    constexpr float kClipNearW = 0.25f;
    static constexpr float kLx[2] = {-1.05f, 1.05f};
    static constexpr float kLy[2] = { 0.12f, 1.48f};
    static constexpr float kLz[2] = {-2.45f, 2.45f};

    float cX[8]{}, cY[8]{}, cW[8]{};
    bool  cValid[8]{};
    int cornerIdx = 0;
    for (int ix = 0; ix < 2; ++ix) {
        for (int iy = 0; iy < 2; ++iy) {
            for (int iz = 0; iz < 2; ++iz) {
                const float wx = carXf[12] + carXf[0] * kLx[ix] + carXf[4] * kLy[iy] + carXf[8]  * kLz[iz];
                const float wy = carXf[13] + carXf[1] * kLx[ix] + carXf[5] * kLy[iy] + carXf[9]  * kLz[iz];
                const float wz = carXf[14] + carXf[2] * kLx[ix] + carXf[6] * kLy[iy] + carXf[10] * kLz[iz];
                const float px = wx - camXf[12];
                const float py = wy - camXf[13];
                const float pz = wz - camXf[14];
                const float vx = px * camXf[0] + py * camXf[1] + pz * camXf[2];
                const float vy = px * camXf[4] + py * camXf[5] + pz * camXf[6];
                const float vz = px * camXf[8] + py * camXf[9] + pz * camXf[10];
                const float clipX = vx * camProj[0] + vy * camProj[4] + vz * camProj[8]  + camProj[12];
                const float clipY = vx * camProj[1] + vy * camProj[5] + vz * camProj[9]  + camProj[13];
                const float clipW = vx * camProj[3] + vy * camProj[7] + vz * camProj[11] + camProj[15];
                cX[cornerIdx] = clipX;
                cY[cornerIdx] = clipY;
                cW[cornerIdx] = clipW;
                cValid[cornerIdx] = std::isfinite(clipX) && std::isfinite(clipY) && std::isfinite(clipW);
                if (cValid[cornerIdx] && clipW > kClipNearW) {
                    res.anyCornerInFront = true;
                }
                ++cornerIdx;
            }
        }
    }

    float uMin = 1.0f, vMin = 1.0f, uMax = 0.0f, vMax = 0.0f;
    float zMin = 1e6f, zMax = 0.0f;
    int projectedPoints = 0;
    auto acceptClipPoint = [&](float clipX, float clipY, float clipW) noexcept {
        if (!std::isfinite(clipW) || clipW < kClipNearW * 0.99f) {
            return;
        }
        const float invW = 1.0f / clipW;
        const float u = 0.5f + 0.5f * (clipX * invW);
        const float v = 0.5f - 0.5f * (clipY * invW);
        if (std::isfinite(u) && std::isfinite(v)) {
            uMin = (std::min)(uMin, u);
            vMin = (std::min)(vMin, v);
            uMax = (std::max)(uMax, u);
            vMax = (std::max)(vMax, v);
            zMin = (std::min)(zMin, clipW);
            zMax = (std::max)(zMax, clipW);
            ++projectedPoints;
        }
    };

    for (int i = 0; i < 8; ++i) {
        if (cValid[i] && cW[i] > kClipNearW) {
            acceptClipPoint(cX[i], cY[i], cW[i]);
        }
    }

    // Clip all 12 OBB edges against clipW == kClipNearW so close-up shots (where front/rear corners
    // fall behind the camera) retain the exact near-plane screen footprint and zMin bracket.
    static constexpr int kObbEdges[12][2] = {
        {0, 1}, {2, 3}, {4, 5}, {6, 7},
        {0, 2}, {1, 3}, {4, 6}, {5, 7},
        {0, 4}, {1, 5}, {2, 6}, {3, 7},
    };
    for (const auto& e : kObbEdges) {
        const int a = e[0];
        const int b = e[1];
        if (!cValid[a] || !cValid[b]) {
            continue;
        }
        const bool aIn = (cW[a] > kClipNearW);
        const bool bIn = (cW[b] > kClipNearW);
        if (aIn != bIn) {
            const float denom = cW[b] - cW[a];
            if (std::fabs(denom) > 1e-6f) {
                const float t = (kClipNearW - cW[a]) / denom;
                acceptClipPoint(
                    cX[a] + t * (cX[b] - cX[a]),
                    cY[a] + t * (cY[b] - cY[a]),
                    kClipNearW);
            }
        }
    }

    if (projectedPoints >= 2) {
        const float cuMin = (std::clamp)(uMin, 0.02f, 0.98f);
        const float cvMin = (std::clamp)(vMin, 0.02f, 0.98f);
        const float cuMax = (std::clamp)(uMax, 0.02f, 0.98f);
        const float cvMax = (std::clamp)(vMax, 0.02f, 0.98f);
        if ((cuMax - cuMin) >= 0.012f && (cvMax - cvMin) >= 0.012f &&
            std::isfinite(zMin) && std::isfinite(zMax) && zMax >= zMin) {
            res.hasBox   = true;
            res.uvMin[0] = cuMin;
            res.uvMin[1] = cvMin;
            res.uvMax[0] = cuMax;
            res.uvMax[1] = cvMax;
            res.zMin     = zMin;
            res.zMax     = zMax;
        }
    }
    return res;
}

bool ProjectWorldPointToUv(
    const float worldPt[3],
    const float camXf[16],
    const float camProj[16],
    float& outU,
    float& outV) noexcept {
    const float px = worldPt[0] - camXf[12];
    const float py = worldPt[1] - camXf[13];
    const float pz = worldPt[2] - camXf[14];
    const float vx = px * camXf[0] + py * camXf[1] + pz * camXf[2];
    const float vy = px * camXf[4] + py * camXf[5] + pz * camXf[6];
    const float vz = px * camXf[8] + py * camXf[9] + pz * camXf[10];
    const float clipX = vx * camProj[0] + vy * camProj[4] + vz * camProj[8]  + camProj[12];
    const float clipY = vx * camProj[1] + vy * camProj[5] + vz * camProj[9]  + camProj[13];
    const float clipW = vx * camProj[3] + vy * camProj[7] + vz * camProj[11] + camProj[15];
    if (!std::isfinite(clipW) || clipW <= 0.25f) {
        return false;
    }
    const float invW = 1.0f / clipW;
    const float u = 0.5f + 0.5f * (clipX * invW);
    const float v = 0.5f - 0.5f * (clipY * invW);
    if (!std::isfinite(u) || !std::isfinite(v)) {
        return false;
    }
    outU = u;
    outV = v;
    return true;
}

float UvDistToBoxCenter(float u, float v, const float uvMin[2], const float uvMax[2]) noexcept {
    const float cu = 0.5f * (uvMin[0] + uvMax[0]);
    const float cv = 0.5f * (uvMin[1] + uvMax[1]);
    const float du = u - cu;
    const float dv = v - cv;
    return std::sqrt(du * du + dv * dv);
}

void PadAfBoxRect(const float uvMin[2], const float uvMax[2], float outRect[4]) noexcept {
    constexpr float kMinAfSpan = 0.045f;
    float u0 = uvMin[0];
    float v0 = uvMin[1];
    float u1 = uvMax[0];
    float v1 = uvMax[1];
    if ((u1 - u0) < kMinAfSpan) {
        const float cu = 0.5f * (u0 + u1);
        u0 = (std::clamp)(cu - 0.5f * kMinAfSpan, 0.02f, 0.98f);
        u1 = (std::clamp)(cu + 0.5f * kMinAfSpan, 0.02f, 0.98f);
    }
    if ((v1 - v0) < kMinAfSpan) {
        const float cv = 0.5f * (v0 + v1);
        v0 = (std::clamp)(cv - 0.5f * kMinAfSpan, 0.02f, 0.98f);
        v1 = (std::clamp)(cv + 0.5f * kMinAfSpan, 0.02f, 0.98f);
    }
    outRect[0] = u0;
    outRect[1] = v0;
    outRect[2] = u1;
    outRect[3] = v1;
}

bool ExtractDrawSpriteDofInputsSeh(
    void* pps,
    void* renderCtx,
    const void* params,
    SpriteDofCallInputs& out) noexcept {
    const auto ppsAddr = reinterpret_cast<uintptr_t>(pps);
    const auto ctxAddr = reinterpret_cast<uintptr_t>(renderCtx);
    const auto parAddr = reinterpret_cast<uintptr_t>(params);
    if (!ru::seh::IsPlausibleUserPtr(ppsAddr) || !ru::seh::IsPlausibleUserPtr(ctxAddr) || !ru::seh::IsPlausibleUserPtr(parAddr)) {
        return false;
    }

    bool ok = false;
    __try {
        const auto* par = static_cast<const uint8_t*>(params);
        const uintptr_t depthTexAddr = *reinterpret_cast<const uintptr_t*>(par + kOffParamsLinearDepthTex);
        const uintptr_t srcTexAddr   = *reinterpret_cast<const uintptr_t*>(par + kOffParamsSrcHdrTex);
        const uintptr_t dstRtAddr    = *reinterpret_cast<const uintptr_t*>(par + kOffParamsDstHdrRt);
        const uintptr_t dofStateAddr = *reinterpret_cast<const uintptr_t*>(par + kOffParamsDofState);
        const uintptr_t vigStateAddr = *reinterpret_cast<const uintptr_t*>(par + kOffParamsVignetteState);
        const uintptr_t ppViewAddr   = *reinterpret_cast<const uintptr_t*>(par + kOffParamsPpView);
        const uint8_t   dofIsSprite  = par[kOffParamsDofIsSprite];
        const uint8_t   blurIsSprite = par[kOffParamsBlurIsSprite];

        if (ru::seh::IsPlausibleUserPtr(depthTexAddr) && ru::seh::IsPlausibleUserPtr(srcTexAddr) &&
            ru::seh::IsPlausibleUserPtr(dstRtAddr) && ru::seh::IsPlausibleUserPtr(ppViewAddr)) {
            const uint32_t ppViewIndex = *reinterpret_cast<const uint32_t*>(ppViewAddr + kOffPpViewIndex);
            if (ppViewIndex != 0U) {
                return false;
            }
            out.d3dCtx      = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffDx11CtxD3dContext);
            out.depthSrv    = *reinterpret_cast<ID3D11ShaderResourceView* const*>(depthTexAddr + kOffDx11TextureSrv);
            out.srcSrv      = *reinterpret_cast<ID3D11ShaderResourceView* const*>(srcTexAddr   + kOffDx11TextureSrv);
            out.dstRtv      = *reinterpret_cast<ID3D11RenderTargetView* const*>(dstRtAddr      + kOffDx11RtRtv0);
            out.width       = *reinterpret_cast<const uint32_t*>(ppViewAddr + kOffPpViewWidth);
            out.height      = *reinterpret_cast<const uint32_t*>(ppViewAddr + kOffPpViewHeight);
            out.dofIsSprite = dofIsSprite;

            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.d3dCtx))   &&
                ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.depthSrv)) &&
                ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.srcSrv))   &&
                ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.dstRtv))) {
                // Read vanilla DofComponentState + VignetteState + GPPS overrides identically to 0x1405CB9F0..0x1405CBD30 & 0x1405D4D70
                const uintptr_t gppsAddr = *reinterpret_cast<const uintptr_t*>(ppsAddr + kOffPpsGpps);
                float    blurFactor        = 1.0f;
                float    dofBlurAdd        = 0.0f;
                uint32_t blurFilter        = 0u;
                float    focusDist         = 10.0f;
                float    farStart          = 5.0f;
                float    farEnd            = 20.0f;
                float    blurMaxPct        = 0.0f;
                float    vigBlurScale      = 0.0f;
                float    vigExtraBlurAdd   = 0.0f;
                uint8_t  vigBlurEnable     = 0u;
                float    gppsForceBlurAdd  = -1.0f;
                float    gppsForceVigScale = -1.0f;
                float    gppsForceVigExp   = -1.0f;
                uint8_t  gppsBlurEnable = 1u;

                if (ru::seh::IsPlausibleUserPtr(dofStateAddr)) {
                    const auto* ds = reinterpret_cast<const uint8_t*>(dofStateAddr);
                    std::memcpy(&focusDist,  ds + kOffDofStateFocusDist,  4);
                    std::memcpy(&blurFactor, ds + kOffDofStateBlurFactor, 4);
                    std::memcpy(&dofBlurAdd, ds + kOffDofStateBlurAdd,    4);
                    std::memcpy(&blurFilter, ds + kOffDofStateBlurFilter, 4);
                    std::memcpy(&farStart,   ds + kOffDofStateFarStart,   4);
                    std::memcpy(&farEnd,     ds + kOffDofStateFarEnd,     4);
                    const uint8_t dofEn = ds[kOffDofStateEnable];
                    if (dofEn != 0u && dofIsSprite != 0u) {
                        std::memcpy(&blurMaxPct, ds + kOffDofStateMaxBlur, 4);
                    }
                }
                if (ru::seh::IsPlausibleUserPtr(vigStateAddr)) {
                    const auto* vs = reinterpret_cast<const uint8_t*>(vigStateAddr);
                    std::memcpy(&vigBlurScale,    vs + kOffVignetteBlurScale,    4);
                    std::memcpy(&vigExtraBlurAdd, vs + kOffVignetteExtraBlurAdd, 4);
                    vigBlurEnable = vs[kOffVignetteBlurEnable];
                }
                if (ru::seh::IsPlausibleUserPtr(gppsAddr)) {
                    const auto* gp = reinterpret_cast<const uint8_t*>(gppsAddr);
                    float fVal = -1.0f;
                    std::memcpy(&fVal, gp + kOffGppsForceDofBlurFactor,  4); if (fVal != -1.0f) blurFactor = fVal;
                    std::memcpy(&fVal, gp + kOffGppsForceDofFocusDist,   4); if (fVal != -1.0f) focusDist  = fVal;
                    std::memcpy(&fVal, gp + kOffGppsForceSpriteFarStart, 4); if (fVal != -1.0f) farStart   = fVal;
                    std::memcpy(&fVal, gp + kOffGppsForceSpriteFarEnd,   4); if (fVal != -1.0f) farEnd     = fVal;
                    std::memcpy(&fVal, gp + kOffGppsForceSpriteBlurMax,  4); if (fVal != -1.0f) blurMaxPct = fVal;
                    std::memcpy(&gppsForceBlurAdd,  gp + kOffGppsForceDofBlurAdd,    4);
                    std::memcpy(&gppsForceVigScale, gp + kOffGppsForceVignetteScale, 4);
                    std::memcpy(&gppsForceVigExp,   gp + kOffGppsForceVignetteExp,   4);
                    gppsBlurEnable = gp[kOffGppsBlurEnable];
                }

                bool activeVigOrAdd = false;
                if (blurIsSprite != 0u && blurFilter != 0u && gppsBlurEnable != 0u) {
                    float effBlurAdd = dofBlurAdd + vigExtraBlurAdd;
                    if (gppsForceBlurAdd != -1.0f) {
                        effBlurAdd = gppsForceBlurAdd;
                    }
                    float effVigScale = (vigBlurEnable != 0u && vigBlurScale > 1e-6f) ? (vigBlurScale * 9.0f) : 0.0f;
                    if (gppsForceVigScale != -1.0f) {
                        effVigScale = gppsForceVigScale;
                    }
                    if (gppsForceVigExp != -1.0f && gppsForceVigExp < 0.0f) {
                        effVigScale = 0.0f;
                    }
                    activeVigOrAdd = (std::isfinite(effBlurAdd) && effBlurAdd > 1e-6f) ||
                                     (std::isfinite(effVigScale) && effVigScale > 1e-6f);
                }
                out.hasActiveVignetteOrAddBlur = activeVigOrAdd ? 1u : 0u;

                out.vanillaFocusDist  = std::isfinite(focusDist)  ? (std::clamp)(focusDist,  0.2f, 5000.0f) : 10.0f;
                out.vanillaFarStart   = std::isfinite(farStart)   ? (std::clamp)(farStart,   0.0f, 5000.0f) : 5.0f;
                out.vanillaFarEnd     = std::isfinite(farEnd)     ? (std::clamp)(farEnd, out.vanillaFarStart + 0.05f, 10000.0f) : (out.vanillaFarStart + 10.0f);
                out.vanillaBlurFactor = std::isfinite(blurFactor) ? (std::clamp)(blurFactor, 0.0f, 4.0f)    : 1.0f;
                out.vanillaBlurMaxPct = std::isfinite(blurMaxPct) ? (std::clamp)(blurMaxPct, 0.0f, 100.0f)  : 0.0f;

                if (dofStateAddr > kOffWrViewDofState) {
                    const uintptr_t wrViewAddr = dofStateAddr - kOffWrViewDofState;
                    if (ru::seh::IsPlausibleUserPtr(wrViewAddr) &&
                        ru::seh::IsPlausibleUserPtr(wrViewAddr + kOffWrViewCurrRenderView + kOffRenderViewProjMatrix + 64ULL)) {
                        const uintptr_t wrDepthTex = *reinterpret_cast<const uintptr_t*>(wrViewAddr + kOffWrViewLinearDepthTex);
                        if (wrDepthTex == depthTexAddr) {
                            if (ru::seh::IsPlausibleUserPtr(wrViewAddr + kOffWrViewIsCameraCut + 1ULL)) {
                                out.isCameraCut = *reinterpret_cast<const uint8_t*>(wrViewAddr + kOffWrViewIsCameraCut);
                            }
                            const uintptr_t currViewAddr = wrViewAddr + kOffWrViewCurrRenderView;
                            float camXf[16]{};
                            float camProj[16]{};
                            float nearPlaneVal = 0.25f;
                            std::memcpy(camXf,   reinterpret_cast<const void*>(currViewAddr + kOffRenderViewTransform),  sizeof(camXf));
                            std::memcpy(&nearPlaneVal, reinterpret_cast<const void*>(currViewAddr + kOffRenderViewNearPlane), sizeof(nearPlaneVal));
                            std::memcpy(camProj, reinterpret_cast<const void*>(currViewAddr + kOffRenderViewProjMatrix), sizeof(camProj));
                            if (std::isfinite(nearPlaneVal) && nearPlaneVal > 0.005f && nearPlaneVal < 10.0f) {
                                out.liveNearPlane = (std::clamp)(nearPlaneVal, 0.05f, 2.0f);
                            }

                            const bool camPosValid =
                                std::isfinite(camXf[12]) && std::isfinite(camXf[13]) && std::isfinite(camXf[14]);
                            if (camPosValid) {
                                out.hasCamPos = true;
                                out.camPos[0] = camXf[12];
                                out.camPos[1] = camXf[13];
                                out.camPos[2] = camXf[14];
                            }

                            const float m11 = camProj[5];
                            const bool camProjValid = std::isfinite(m11) && (m11 > 0.1f) && (m11 < 20.0f);
                            if (camProjValid) {
                                out.liveVerticalFovDeg = 2.0f * std::atan(1.0f / m11) * (180.0f / kPi);
                                out.liveFocalLengthMm  = (std::clamp)(12.0f * m11, 14.0f, 200.0f);
                            }
                            if (camPosValid && camProjValid) {
                                out.hasCamMatrices = true;
                                std::memcpy(out.camXf, camXf, sizeof(out.camXf));
                                std::memcpy(out.camProj, camProj, sizeof(out.camProj));
                            }

                            const uintptr_t carEntity = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
                            if (ru::seh::IsPlausibleUserPtr(carEntity)) {
                                const uintptr_t comp = *reinterpret_cast<const uintptr_t*>(carEntity + kOffVehicleEntityComponent);
                                if (ru::seh::IsPlausibleUserPtr(comp)) {
                                    out.localCarComp = comp;
                                    float carXf[16]{};
                                    bool gotCarXf = false;
                                    float interpXf[16]{};
                                    std::memcpy(interpXf, reinterpret_cast<const void*>(comp + kOffVehicleInterpolatedValue), sizeof(interpXf));
                                    const float interpSq = interpXf[12] * interpXf[12] + interpXf[13] * interpXf[13] + interpXf[14] * interpXf[14];
                                    if (std::isfinite(interpXf[12]) && std::isfinite(interpXf[13]) && std::isfinite(interpXf[14]) &&
                                        interpSq > 1e-6f) {
                                        std::memcpy(carXf, interpXf, sizeof(carXf));
                                        gotCarXf = true;
                                    } else {
                                        float cacheXf[16]{};
                                        std::memcpy(cacheXf, reinterpret_cast<const void*>(comp + kOffVehicleTransformCache), sizeof(cacheXf));
                                        const float cacheSq = cacheXf[12] * cacheXf[12] + cacheXf[13] * cacheXf[13] + cacheXf[14] * cacheXf[14];
                                        if (std::isfinite(cacheXf[12]) && std::isfinite(cacheXf[13]) && std::isfinite(cacheXf[14]) &&
                                            cacheSq > 1e-6f) {
                                            std::memcpy(carXf, cacheXf, sizeof(carXf));
                                            gotCarXf = true;
                                        }
                                    }

                                    if (gotCarXf && camPosValid) {
                                        const ProjectedVehicleBox localBox =
                                            ProjectVehicleObb(carXf, camXf, camProj, camProjValid);
                                        if (localBox.hasFocus) {
                                            out.hasLiveCarFocus     = true;
                                            out.localCarCenter[0]   = localBox.center[0];
                                            out.localCarCenter[1]   = localBox.center[1];
                                            out.localCarCenter[2]   = localBox.center[2];
                                            out.camToCarDist        = localBox.dist;
                                            out.camToCarPlanarZ     = localBox.planarZ;
                                            out.carAnyCornerInFront = localBox.anyCornerInFront;
                                            if (localBox.hasBox) {
                                                out.hasCarScreenBox = true;
                                                out.carUvMin[0]     = localBox.uvMin[0];
                                                out.carUvMin[1]     = localBox.uvMin[1];
                                                out.carUvMax[0]     = localBox.uvMax[0];
                                                out.carUvMax[1]     = localBox.uvMax[1];
                                                out.carZMin         = localBox.zMin;
                                                out.carZMax         = localBox.zMax;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                ok = true;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_sehFaultSite, GetExceptionCode())) {
        ok = false;
    }
    ru::seh::ReportFaultOnce(g_sehFaultSite);
    return ok;
}

void SetViewport(ID3D11DeviceContext* ctx, uint32_t w, uint32_t h) noexcept {
    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(w);
    vp.Height   = static_cast<float>(h);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ctx->RSSetViewports(1, &vp);
}

bool CopyHdrPassthroughLocked(
    ID3D11DeviceContext*      d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView*   dstRtv,
    uint32_t                  width,
    uint32_t                  height) noexcept {
    if (!d3dCtx || !srcSrv || !dstRtv) {
        return false;
    }

    ID3D11Resource* dstRes = nullptr;
    ID3D11Resource* srcRes = nullptr;
    dstRtv->GetResource(&dstRes);
    srcSrv->GetResource(&srcRes);
    if (!dstRes || !srcRes) {
        if (srcRes) srcRes->Release();
        if (dstRes) dstRes->Release();
        return false;
    }
    if (dstRes == srcRes) {
        srcRes->Release();
        dstRes->Release();
        return true;
    }

    ID3D11Texture2D* copySrc = nullptr;
    ID3D11Texture2D* copyDst = nullptr;
    uint32_t fullW = width;
    uint32_t fullH = height;
    ID3D11Texture2D* s2d = nullptr;
    ID3D11Texture2D* d2d = nullptr;
    if (SUCCEEDED(srcRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&s2d))) && s2d &&
        SUCCEEDED(dstRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&d2d))) && d2d) {
        D3D11_TEXTURE2D_DESC sd{};
        D3D11_TEXTURE2D_DESC dd{};
        s2d->GetDesc(&sd);
        d2d->GetDesc(&dd);
        if (dd.Width >= 64U && dd.Height >= 64U) {
            fullW = dd.Width;
            fullH = dd.Height;
        }
        if (sd.Width == dd.Width && sd.Height == dd.Height &&
            sd.Format == dd.Format && sd.MipLevels == dd.MipLevels &&
            sd.ArraySize == dd.ArraySize &&
            sd.SampleDesc.Count == dd.SampleDesc.Count &&
            sd.SampleDesc.Quality == dd.SampleDesc.Quality) {
            copySrc = s2d;
            copyDst = d2d;
            s2d = nullptr;
            d2d = nullptr;
        }
    }
    if (d2d) d2d->Release();
    if (s2d) s2d->Release();
    srcRes->Release();
    dstRes->Release();

    if (copySrc && copyDst) {
        ScopedD3D11State stateGuard(d3dCtx);
        ID3D11RenderTargetView* const nullRtvs[3]{};
        d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
        d3dCtx->CopyResource(copyDst, copySrc);
        copyDst->Release();
        copySrc->Release();
        return true;
    }

    ID3D11Device* device = nullptr;
    d3dCtx->GetDevice(&device);
    if (!device) {
        return false;
    }
    const bool ready = EnsureShadersAndStatesLocked(device);
    device->Release();
    if (!ready || !g_vsFullscreen || !g_psCopy || !g_rsNoCull || !g_dsDisabled || !g_blendOpaque || !g_sampPoint) {
        return false;
    }

    ScopedD3D11State stateGuard(d3dCtx);
    ID3D11ShaderResourceView* const nullSrvs[16]{};
    ID3D11RenderTargetView*   const nullRtvs[3]{};
    ID3D11SamplerState*       const samplers[2] = {g_sampLinear, g_sampPoint};
    const float zeroFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
    d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
    d3dCtx->IASetInputLayout(nullptr);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx->VSSetShader(g_vsFullscreen, nullptr, 0);
    d3dCtx->GSSetShader(nullptr, nullptr, 0);
    d3dCtx->HSSetShader(nullptr, nullptr, 0);
    d3dCtx->DSSetShader(nullptr, nullptr, 0);
    d3dCtx->CSSetShader(nullptr, nullptr, 0);
    d3dCtx->RSSetState(g_rsNoCull);
    d3dCtx->OMSetDepthStencilState(g_dsDisabled, 0);
    d3dCtx->OMSetBlendState(g_blendOpaque, zeroFactor, 0xFFFFFFFFU);
    d3dCtx->PSSetSamplers(0, 2, samplers);
    d3dCtx->OMSetRenderTargets(1, &dstRtv, nullptr);
    SetViewport(d3dCtx, fullW, fullH);
    d3dCtx->PSSetShader(g_psCopy, nullptr, 0);
    d3dCtx->PSSetShaderResources(0, 1, &srcSrv);
    d3dCtx->Draw(3, 0);
    d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
    d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
    return true;
}

bool PrepareDeferredDofImpl(
    ID3D11DeviceContext* d3dCtx,
    uint32_t             colorWidth,
    uint32_t             colorHeight) noexcept {
    if (!d3dCtx || colorWidth < 64U || colorHeight < 64U) {
        return false;
    }

    ID3D11Device* device = nullptr;
    d3dCtx->GetDevice(&device);
    if (!device) {
        return false;
    }

    DiaphragmDofPhotoParams pm{};
    AcquireSRWLockShared(&g_paramsLock);
    pm = g_photoParams;
    ReleaseSRWLockShared(&g_paramsLock);

    AcquireSRWLockExclusive(&g_d3dLock);
    ReleasePreparedDofLocked();
    if (!g_pendingDof.valid || !g_pendingDof.inputs.depthSrv) {
        ReleasePendingDofLocked();
        ReleaseSRWLockExclusive(&g_d3dLock);
        device->Release();
        return false;
    }

    SpriteDofCallInputs in = g_pendingDof.inputs;
    in.d3dCtx = d3dCtx;
    in.width  = colorWidth;
    in.height = colorHeight;
    in.depthSrv->AddRef();
    ReleasePendingDofLocked();

    const bool ready = EnsureShadersAndStatesLocked(device) && EnsureRenderTargetsLocked(device, colorWidth, colorHeight);
    device->Release();
    if (!ready) {
        in.depthSrv->Release();
        ReleaseSRWLockExclusive(&g_d3dLock);
        return false;
    }
    const uint32_t fullW = g_rtFullW;
    const uint32_t fullH = g_rtFullH;

    // Poll the 3-slot async focus-meter ring buffer (zero GPU stall) BEFORE computing frame focus
    if (g_afQpcFreq.QuadPart == 0) {
        QueryPerformanceFrequency(&g_afQpcFreq);
    }
    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    float afDtSec = 1.0f / 60.0f;
    if (g_afLastQpc.QuadPart != 0 && g_afQpcFreq.QuadPart > 0 && nowQpc.QuadPart > g_afLastQpc.QuadPart) {
        const double rawDt = static_cast<double>(nowQpc.QuadPart - g_afLastQpc.QuadPart) /
                             static_cast<double>(g_afQpcFreq.QuadPart);
        afDtSec = (std::clamp)(static_cast<float>(rawDt), 0.001f, 0.1f);
    }
    g_afLastQpc = nowQpc;

    // Detect hard camera cuts using Frostbite's authoritative isCameraCut flag plus a framerate-independent
    // speed-safe teleport threshold so 30-60 FPS high-speed driving (> 320 km/h) never false-triggers AF snaps.
    float camJumpMeters = 0.0f;
    if (in.hasCamPos) {
        if (g_afPrevCamValid) {
            const float dx = in.camPos[0] - g_afPrevCamPos[0];
            const float dy = in.camPos[1] - g_afPrevCamPos[1];
            const float dz = in.camPos[2] - g_afPrevCamPos[2];
            camJumpMeters = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        std::memcpy(g_afPrevCamPos, in.camPos, sizeof(g_afPrevCamPos));
        g_afPrevCamValid = true;
    }
    const float maxTrackingStepM = (std::max)(3.5f, 160.0f * afDtSec);
    if (in.isCameraCut != 0u || camJumpMeters > maxTrackingStepM) {
        g_afSnapPending   = true;
        g_afCutFrameIndex = g_depthStagingFrameCount;
    }

    // Compute exact frame CB + effective f-stop & max expected half-res radius for adaptive ring count
    DofFrameCB fcb{};
    fcb.fullSize[0]    = static_cast<float>(g_rtFullW);
    fcb.fullSize[1]    = static_cast<float>(g_rtFullH);
    fcb.rcpFullSize[0] = 1.0f / fcb.fullSize[0];
    fcb.rcpFullSize[1] = 1.0f / fcb.fullSize[1];
    fcb.halfSize[0]    = static_cast<float>(g_rtHalfW);
    fcb.halfSize[1]    = static_cast<float>(g_rtHalfH);
    fcb.rcpHalfSize[0] = 1.0f / fcb.halfSize[0];
    fcb.rcpHalfSize[1] = 1.0f / fcb.halfSize[1];
    fcb.tileSize[0]    = static_cast<float>(g_rtTileW);
    fcb.tileSize[1]    = static_cast<float>(g_rtTileH);
    fcb.rcpTileSize[0] = 1.0f / fcb.tileSize[0];
    fcb.rcpTileSize[1] = 1.0f / fcb.tileSize[1];

    // Default AF sampling box (overridden below per active scene / player car 3D OBB)
    fcb.afUvRect[0] = 0.28f;
    fcb.afUvRect[1] = 0.26f;
    fcb.afUvRect[2] = 0.80f;
    fcb.afUvRect[3] = 0.72f;
    fcb.afZRange[0] = 0.35f;
    fcb.afZRange[1] = 250.0f;
    fcb.afZRange[2] = 0.30f;

    // Max full-res CoC radius: up to 3.6% of screen height (scales cleanly up to 8K supersampled captures)
    const float maxRadiusPx = (std::min)(fcb.fullSize[1] * 0.036f, 160.0f);
    fcb.maxRadiusPx = maxRadiusPx;
    fcb.aspectRatio = fcb.fullSize[0] / (std::max)(fcb.fullSize[1], 1.0f);

    // Poll the 3-slot async focus-meter ring buffer (zero GPU stall) BEFORE computing frame focus.
    // D3D11_MAP_READ on STAGING resources is only valid on immediate contexts (E_INVALIDARG on deferred).
    const bool isImmediateCtx =
        (in.d3dCtx != nullptr) && (in.d3dCtx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE);
    bool     hasFreshMeter   = false;
    uint64_t freshMeterFrame = 0;
    float    freshAfRawM     = -1.0f;
    if (isImmediateCtx && g_depthStagingFrameCount > 0) {
        const uint64_t maxLookback = (std::min)(g_depthStagingFrameCount, static_cast<uint64_t>(kFocusStagingSlots - 1U));
        for (uint64_t lag = 1; lag <= maxLookback; ++lag) {
            const uint64_t candFrameIdx = g_depthStagingFrameCount - lag;
            if (g_depthHasRead && candFrameIdx <= g_depthLastReadFrameIdx) {
                break;
            }
            ID3D11Texture2D* st = g_stagingDepth[candFrameIdx % kFocusStagingSlots];
            if (!st) {
                continue;
            }
            D3D11_MAPPED_SUBRESOURCE dm{};
            if (SUCCEEDED(in.d3dCtx->Map(st, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &dm)) && dm.pData) {
                float meter[4]{-1.0f, -1.0f, 0.35f, 0.0f};
                std::memcpy(meter, dm.pData, sizeof(meter));
                in.d3dCtx->Unmap(st, 0);
                g_depthLastReadFrameIdx = candFrameIdx;
                g_depthHasRead          = true;

                if (std::isfinite(meter[0]) && meter[0] >= 0.05f && meter[0] <= 10000.0f) {
                    g_centerDepthMeters.store(meter[0], std::memory_order_release);
                }
                if (std::isfinite(meter[2]) && meter[2] >= 0.05f && meter[2] <= 10000.0f) {
                    g_minSceneZMeters = meter[2];
                    g_minSceneZValid  = true;
                }
                hasFreshMeter   = true;
                freshMeterFrame = candFrameIdx;
                freshAfRawM     = std::isfinite(meter[1]) ? meter[1] : -1.0f;
                g_afLastRawMeters = freshAfRawM;
                break;
            }
        }
    }

    constexpr float kCinemaSensorBoost = 1.85f;
    auto computeThinLensCocPx = [&](float fMm, float fStop, float focusM) noexcept -> float {
        const float f   = (std::clamp)(fMm, 14.0f, 200.0f);
        const float N   = (std::clamp)(fStop, 1.4f, 22.0f);
        const float sMm = (std::clamp)(focusM, 0.3f, 500.0f) * 1000.0f;
        return 0.5f * kCinemaSensorBoost *
               ((f * f) / (N * (std::max)(sMm - f, 100.0f))) *
               (fcb.fullSize[1] / 24.0f);
    };

    float focusDistM     = 10.0f;
    float cocScalePx     = 0.0f;
    float effectiveFStop = 11.0f;

    if (pm.active) {
        // Photo Mode: user-controlled focal length & f-stop on the same cinema sensor gate, with:
        //   - Live rendered camProj focal length (12 * m11) so CoC tracks smoothed prime zoom transitions
        //     with zero main-to-render-thread skew (falls back to pm.focalLengthMm if matrices unavailable)
        //   - Auto (pm.useAutoFocus): live GPU car-bounded AF (or macro/center subject AF when close/off-car)
        //   - Car / Manual (!pm.useAutoFocus): exact pm.focusDistM
        const float rawFocal = in.hasCamMatrices
            ? in.liveFocalLengthMm
            : (std::isfinite(pm.focalLengthMm) ? pm.focalLengthMm : 35.0f);
        const float rawFStop = std::isfinite(pm.fStop)         ? pm.fStop         : 5.6f;
        const float rawFocus = std::isfinite(pm.focusDistM)    ? pm.focusDistM    : 6.0f;
        const float fMm      = (std::clamp)(rawFocal, 14.0f, 200.0f);
        const float N        = (std::clamp)(rawFStop, 1.4f, 22.0f);
        const float anchorM  = (std::clamp)(rawFocus, 0.3f, 500.0f);

        float S = anchorM;
        if (!pm.disableDof && pm.useAutoFocus) {
            float anchorCarDist = anchorM;
            float zBracketMin   = 0.30f;
            float zBracketMax   = 500.0f;
            float afPercentile  = 0.25f;

            if (in.hasLiveCarFocus && in.hasCarScreenBox) {
                anchorCarDist = (std::clamp)(in.camToCarPlanarZ, 0.30f, 500.0f);
                const float boxW = in.carUvMax[0] - in.carUvMin[0];
                const float boxH = in.carUvMax[1] - in.carUvMin[1];
                const bool isMacroFill = (boxW > 0.85f && boxH > 0.80f) || (in.camToCarDist < 1.5f);
                if (isMacroFill) {
                    // Tight close-up overflowing the viewport: lock onto the centered detail (rim/headlight/badge).
                    fcb.afUvRect[0] = 0.36f;
                    fcb.afUvRect[1] = 0.28f;
                    fcb.afUvRect[2] = 0.64f;
                    fcb.afUvRect[3] = 0.64f;
                    zBracketMin     = (std::max)(in.carZMin - 0.35f, 0.25f);
                    zBracketMax     = in.carZMax + 0.35f;
                    afPercentile    = 0.30f;
                } else {
                    fcb.afUvRect[0] = in.carUvMin[0];
                    fcb.afUvRect[1] = in.carUvMin[1];
                    fcb.afUvRect[2] = in.carUvMax[0];
                    fcb.afUvRect[3] = in.carUvMax[1];
                    zBracketMin     = (std::max)(in.carZMin - 0.35f, 0.30f);
                    zBracketMax     = in.carZMax + 0.35f;
                    afPercentile    = 0.25f;
                }
            } else if (in.hasLiveCarFocus && in.carAnyCornerInFront && in.camToCarDist < 1.2f) {
                // Extreme macro close-up facing the car with no screen box: sample centered detail in front of lens.
                anchorCarDist   = (std::clamp)(in.camToCarPlanarZ, 0.30f, 3.0f);
                fcb.afUvRect[0] = 0.36f;
                fcb.afUvRect[1] = 0.26f;
                fcb.afUvRect[2] = 0.64f;
                fcb.afUvRect[3] = 0.66f;
                zBracketMin     = 0.25f;
                zBracketMax     = 3.0f;
                afPercentile    = 0.25f;
            } else {
                // Player car is out of frame (Free-Fly photographing scenery/rivals): center-reticle subject AF.
                fcb.afUvRect[0] = 0.38f;
                fcb.afUvRect[1] = 0.38f;
                fcb.afUvRect[2] = 0.62f;
                fcb.afUvRect[3] = 0.62f;
                zBracketMin     = 0.30f;
                zBracketMax     = 500.0f;
                afPercentile    = 0.30f;
            }
            fcb.afZRange[0] = zBracketMin;
            fcb.afZRange[1] = zBracketMax;
            fcb.afZRange[2] = afPercentile;

            if (!g_pmWasAutoFocus) {
                g_afSnapPending   = true;
                g_afCutFrameIndex = g_depthStagingFrameCount;
                g_pmWasAutoFocus  = true;
            }

            const float anchorDiopter = 1.0f / (std::clamp)(anchorCarDist, 0.30f, 500.0f);
            if (!pm.captureBoost) {
                if (hasFreshMeter) {
                    const bool postCutFrame = (!g_afSnapPending) || (freshMeterFrame >= g_afCutFrameIndex);
                    if (postCutFrame) {
                        if (freshAfRawM >= 0.25f && freshAfRawM <= 500.0f) {
                            const float clampedM = (std::clamp)(freshAfRawM, zBracketMin, zBracketMax);
                            g_afTargetDiopter = 1.0f / (std::clamp)(clampedM, 0.30f, 500.0f);
                        } else {
                            g_afTargetDiopter = anchorDiopter;
                        }
                        if (!g_afValid || g_afSnapPending) {
                            g_afSmoothedDiopter = g_afTargetDiopter;
                            g_afValid           = true;
                            g_afSnapPending     = false;
                        }
                    }
                }
            }

            if (g_afValid && !g_afSnapPending) {
                if (!pm.captureBoost) {
                    constexpr float kAfTauSec = 0.045f;
                    const float afAlpha = 1.0f - std::exp(-afDtSec / kAfTauSec);
                    g_afSmoothedDiopter += (g_afTargetDiopter - g_afSmoothedDiopter) * afAlpha;
                }
                const float rawSmoothM = 1.0f / (std::max)(g_afSmoothedDiopter, 1.0f / 500.0f);
                S = (std::clamp)(rawSmoothM, zBracketMin, zBracketMax);
            } else {
                // Hold the last Photo Mode focus distance across the 1-2 frame async staging latency
                // when unlocking AF-L or switching Manual/Car -> Auto (avoids any transient blur flash);
                // on fresh Photo Mode entry g_activeFocusMeters is -1.0f so it initializes to anchorCarDist.
                const float prevPmFocus = g_activeFocusMeters.load(std::memory_order_relaxed);
                const float holdM = (std::isfinite(prevPmFocus) && prevPmFocus >= 0.30f && prevPmFocus <= 500.0f)
                    ? prevPmFocus
                    : anchorCarDist;
                g_afSmoothedDiopter = 1.0f / holdM;
                g_afTargetDiopter   = g_afSmoothedDiopter;
                S = holdM;
            }
        } else {
            g_pmWasAutoFocus  = false;
            g_afSnapPending   = true;
            g_afCutFrameIndex = g_depthStagingFrameCount;
        }

        // When pm.disableDof is true (Manual Focus at 500m), zero CoC forces lossless CopyResource
        // passthrough while keeping Pass 6 (1x1 FocusMeter) live for crosshair spot-focus; store -1.0f
        // in g_activeFocusMeters so switching Manual -> Auto snaps straight to the car without blur flash.
        cocScalePx     = pm.disableDof ? 0.0f : computeThinLensCocPx(fMm, N, S);
        focusDistM     = S;
        effectiveFStop = N;
        g_opticsPrimed = false;
        g_lastLoggedDofMode = 0;
        g_activeFocusMeters.store(pm.disableDof ? -1.0f : focusDistM, std::memory_order_release);
    } else {
        g_pmWasAutoFocus = false;
        g_activeFocusMeters.store(-1.0f, std::memory_order_release);
        // Preserve native active vignette/add blur (ESF/EMP hits) or non-sprite calls cleanly outside Photo Mode.
        if (in.dofIsSprite == 0 || in.hasActiveVignetteOrAddBlur != 0) {
            g_afSnapPending   = true;
            g_afCutFrameIndex = g_depthStagingFrameCount;
            in.depthSrv->Release();
            ReleaseSRWLockExclusive(&g_d3dLock);
            return false;
        }

        // Unified real-camera optical system across ALL game states using live 35mm focal length (12 * m11):
        //   - Garage / Hideout (ve_hideout_player/cop: vFocus >= 1m, vFarEnd <= 20m): f/2.8, car-bounded AF
        //   - Garage Exits (garage_vis_env: vFocus < 0.5m, vFarEnd = 10m) & Crashes/Events (vFocus < 0.5m, vFarEnd = 100m):
        //     f/4.0, player-car-OBB-bounded AF (or Cinebot rival bracket on AI takedown cams)
        //   - Gameplay Driving & Transitions (ves_* / RT DRIVE / crash exit: vFocus > 0.5m, vFarEnd > 20m):
        //     smoothly closes iris to f/11.0 and smoothly hands AF off to car focus
        const bool dofDisabledInScene     = (in.vanillaBlurMaxPct <= 1e-4f);
        const bool isHideoutVisEnv        = (in.vanillaFocusDist >= 1.0f) && (in.vanillaFarEnd <= 20.0f);
        const bool isGameplayOrTransition = (in.vanillaFocusDist > 0.5f)  && (in.vanillaFarEnd > 20.0f);

        const bool isTimelineCutscene     = ru::interp::IsActiveCameraTimelineCutscene();
        fb::Vec3   cinebotFocusWorld{};
        float      cinebotDist            = -1.0f;
        bool       cinebotIsExternalDrive = false;
        const bool rawHasCinebotFocus     =
            !isTimelineCutscene &&
            ru::interp::GetLastCinebotFocus(cinebotFocusWorld, cinebotDist, &cinebotIsExternalDrive);
        if (!rawHasCinebotFocus && !isTimelineCutscene) {
            cinebotDist = ru::interp::GetLastCinebotTargetDistance();
        }
        const bool hasCinebotDist =
            !isTimelineCutscene &&
            std::isfinite(cinebotDist) && (cinebotDist >= 1.0f) && (cinebotDist <= 250.0f);
        // Never trust a 3D Cinebot target point whose distance is out of range (or stale under a Timeline camera).
        const bool hasCinebotFocus = rawHasCinebotFocus && hasCinebotDist;

        float localCarToFocusDist = 1e6f;
        if (in.hasLiveCarFocus && hasCinebotFocus) {
            const float dx = in.localCarCenter[0] - cinebotFocusWorld.x;
            const float dy = in.localCarCenter[1] - cinebotFocusWorld.y;
            const float dz = in.localCarCenter[2] - cinebotFocusWorld.z;
            const float d  = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (std::isfinite(d)) {
                localCarToFocusDist = d;
            }
        }

        // ExternalDrivingControllerEntity (Chase / Far Chase / Look Back) is the sole Cinebot controller
        // that sets shot.safeTargetValid == true, while Hood / Bumper driving sits within 2.5m of the car.
        // Any other active non-Hideout camera (Event Start / Pursuit Reveal / Takedown / Crash / Garage Exit /
        // Timeline Cutscene) is treated as cinematic even if Frostbite's VisEnv flips vanillaFocusDist > 0.5m
        // mid-sweep (as happens during Pursuit / Event start sweeps).
        const bool isHoodOrBumperDriving =
            isGameplayOrTransition && in.hasLiveCarFocus && (in.camToCarDist <= 2.5f);
        const bool isCinematicCamera =
            !isHideoutVisEnv && !isHoodOrBumperDriving &&
            (isTimelineCutscene || !isGameplayOrTransition ||
             (hasCinebotFocus && !cinebotIsExternalDrive));

        // Select a non-player targeted vehicle (event-start sweeps, Interceptor/Hot Pursuit reveals,
        // AI crash/takedown cameras) whenever a cinematic camera targets or frames another live vehicle.
        // Normal driving (ExternalDrivingControllerEntity / Hood / Bumper) has isCinematicCamera == false,
        // so traffic, oncoming cops, or Look Back never steal focus.
        bool                hasTargetedOtherVehicle = false;
        ProjectedVehicleBox targetedOtherBox{};
        if (isCinematicCamera && in.hasCamMatrices) {
            float aimU = 0.5f;
            float aimV = 0.5f;
            if (hasCinebotFocus) {
                const float focusPt[3] = {cinebotFocusWorld.x, cinebotFocusWorld.y, cinebotFocusWorld.z};
                float projU = 0.5f, projV = 0.5f;
                if (ProjectWorldPointToUv(focusPt, in.camXf, in.camProj, projU, projV) &&
                    projU >= 0.05f && projU <= 0.95f && projV >= 0.05f && projV <= 0.95f) {
                    aimU = projU;
                    aimV = projV;
                }
            }

            const bool  localOnScreen   = in.hasLiveCarFocus && in.hasCarScreenBox;
            const float localEdgeDist   = localOnScreen
                ? UvDistToBox(aimU, aimV, in.carUvMin, in.carUvMax)
                : 1.0f;
            const float localCenterDist = localOnScreen
                ? UvDistToBoxCenter(aimU, aimV, in.carUvMin, in.carUvMax)
                : 1.0f;

            ru::interp::ActiveVehicleSnapshot vehs[32]{};
            const size_t vehCount =
                ru::interp::SnapshotActiveVehicleTransforms(in.camPos, 250.0f, vehs, 32u);
            if (vehCount > 0u) {
                const bool hasRealCinebotDepth =
                    hasCinebotFocus && (std::fabs(cinebotDist - 5.0f) > 0.25f);
                float bestScore = 1e9f;
                for (size_t i = 0; i < vehCount; ++i) {
                    if (reinterpret_cast<uintptr_t>(vehs[i].component) == in.localCarComp) {
                        continue;
                    }
                    const ProjectedVehicleBox box =
                        ProjectVehicleObb(vehs[i].transform, in.camXf, in.camProj, true);
                    if (!box.hasFocus || !box.hasBox || box.dist < 1.2f || box.dist > 250.0f) {
                        continue;
                    }

                    float dFocus3d = 1e6f;
                    if (hasCinebotFocus) {
                        const float fx = box.center[0] - cinebotFocusWorld.x;
                        const float fy = box.center[1] - cinebotFocusWorld.y;
                        const float fz = box.center[2] - cinebotFocusWorld.z;
                        dFocus3d = std::sqrt(fx * fx + fy * fy + fz * fz);
                    }

                    const float candEdgeDist   = UvDistToBox(aimU, aimV, box.uvMin, box.uvMax);
                    const float candCenterDist = UvDistToBoxCenter(aimU, aimV, box.uvMin, box.uvMax);

                    float candScore = 1e9f;
                    if (hasCinebotFocus && std::isfinite(dFocus3d) && dFocus3d <= 6.5f &&
                        (!in.hasLiveCarFocus || (dFocus3d + 1.5f < localCarToFocusDist))) {
                        // Tier 0: Cinebot's 3D shot.target sits directly on/adjacent to this vehicle
                        // and strictly closer to it than to the player car.
                        candScore = dFocus3d;
                    } else {
                        // Tier 1: Scale-invariant screen-space hero framing (handles 5m-normalized
                        // TargetingComposer, off-center ScreenSpaceComposer sweeps, and Timeline cameras
                        // when the player car has left the frame or slid to the edge while this vehicle
                        // occupies the center of the camera's view).
                        const bool localOffScreen = !localOnScreen;
                        const bool localPushedToEdge =
                            localOnScreen &&
                            (localEdgeDist > 0.08f || localCenterDist > 0.26f) &&
                            (!hasCinebotFocus || localCarToFocusDist > 4.0f);
                        if ((localOffScreen && (candEdgeDist <= 0.16f || candCenterDist <= 0.25f)) ||
                            (localPushedToEdge && candEdgeDist <= 0.12f && (candCenterDist + 0.08f < localCenterDist))) {
                            const float depthTie = hasRealCinebotDepth
                                ? (0.02f * std::fabs(box.dist - cinebotDist))
                                : 0.0f;
                            candScore = 10.0f + candEdgeDist * 20.0f + candCenterDist * 10.0f + depthTie;
                        }
                    }

                    if (candScore < bestScore) {
                        bestScore               = candScore;
                        targetedOtherBox        = box;
                        hasTargetedOtherVehicle = true;
                    }
                }
            }
        }

        const bool hasNonNormalizedCinebotDist =
            hasCinebotFocus && (std::fabs(cinebotDist - 5.0f) > 0.15f);
        const bool isCinebotFallbackTarget =
            isCinematicCamera && !hasTargetedOtherVehicle && hasNonNormalizedCinebotDist &&
            (!in.hasLiveCarFocus || !in.hasCarScreenBox || localCarToFocusDist > 6.0f);
        const bool isOffScreenCinematicCenterAf =
            isCinematicCamera && !hasTargetedOtherVehicle && !isCinebotFallbackTarget &&
            (!in.hasLiveCarFocus || (!in.hasCarScreenBox && in.camToCarDist >= 2.5f));

        float targetFStop   = 4.0f;
        float targetAfBlend = 1.0f;
        int   curMode       = 3;
        const char* modeLabel = "Exit/Crash";
        if (isHideoutVisEnv) {
            targetFStop   = 2.8f;
            targetAfBlend = 1.0f;
            curMode       = 2;
            modeLabel     = "Garage";
        } else if (hasTargetedOtherVehicle || isCinebotFallbackTarget || isOffScreenCinematicCenterAf) {
            targetFStop   = 4.0f;
            targetAfBlend = 1.0f;
            curMode       = 4;
            modeLabel     = "Target/Event";
        } else if (isCinematicCamera) {
            targetFStop   = 4.0f;
            targetAfBlend = 1.0f;
            curMode       = 3;
            modeLabel     = "Exit/Crash";
        } else {
            targetFStop   = 11.0f;
            targetAfBlend = 0.0f;
            curMode       = 1;
            modeLabel     = "Gameplay";
        }

        // Compute anchor car distance & tight subject-only AF bounding box + linear-Z gate
        float anchorCarDist = 6.0f;
        float zBracketMin   = 0.35f;
        float zBracketMax   = 250.0f;
        float afPercentile  = 0.30f;
        bool  usedCarObb    = false;
        if (isHideoutVisEnv) {
            // Hideout showcase car is a prop (0x141D89B58 is null); Cinebot target anchors to it,
            // though on front-on customization cams (Stripes/Decals) shot.target sits near the rear axle
            // (anchor ~5.7-6.1m while the front nose is ~2.4m). Keep zBracketMin open (0.35m, no foreground
            // occluders exist in the indoor studio) so front noses are never clipped out.
            // Smoothly narrow the AF zone & percentile on tight detail close-ups (anchor <= 3.2m, e.g. Paint Rims)
            // to the centered hero detail [0.36..0.64, 0.24..0.60] @ 30th pct, while full-car angles
            // (anchor >= 4.2m: Main Garage, Performance Upgrades, Stripes, Decals) cover [0.26..0.88, 0.26..0.72]
            // @ 14th pct so pointed 3/4 front noses/badges/headlights on either side lock sharp instead of
            // falling back onto the larger cabin/door area behind them.
            anchorCarDist = hasCinebotDist
                ? (std::clamp)(cinebotDist, 1.0f, 30.0f)
                : (std::clamp)(in.vanillaFocusDist, 1.5f, 15.0f);
            const float closeUpT = (std::clamp)((4.2f - anchorCarDist) / 1.0f, 0.0f, 1.0f);
            fcb.afUvRect[0] = 0.26f + (0.36f - 0.26f) * closeUpT;
            fcb.afUvRect[1] = 0.26f + (0.24f - 0.26f) * closeUpT;
            fcb.afUvRect[2] = 0.88f + (0.64f - 0.88f) * closeUpT;
            fcb.afUvRect[3] = 0.72f + (0.60f - 0.72f) * closeUpT;
            zBracketMin     = 0.35f;
            zBracketMax     = anchorCarDist + 2.8f;
            afPercentile    = 0.14f + (0.30f - 0.14f) * closeUpT;
        } else if (hasTargetedOtherVehicle) {
            // Event start sweep / Interceptor reveal / AI takedown camera: project the exact 3D OBB
            // of the targeted vehicle so GPU AF locks cleanly onto it as the camera sweeps.
            anchorCarDist   = (std::clamp)(targetedOtherBox.planarZ, 1.0f, 250.0f);
            PadAfBoxRect(targetedOtherBox.uvMin, targetedOtherBox.uvMax, fcb.afUvRect);
            zBracketMin     = (std::max)(targetedOtherBox.zMin - 0.35f, 0.35f);
            zBracketMax     = targetedOtherBox.zMax + 0.35f;
            usedCarObb      = true;
        } else if (isCinebotFallbackTarget) {
            // Fallback when targeted subject is non-race (heli/traffic/roadblock) or mid-sweep.
            anchorCarDist   = (std::clamp)(cinebotDist, 1.2f, 250.0f);
            fcb.afUvRect[0] = 0.28f;
            fcb.afUvRect[1] = 0.26f;
            fcb.afUvRect[2] = 0.72f;
            fcb.afUvRect[3] = 0.74f;
            zBracketMin     = (std::max)(anchorCarDist - 3.5f, 0.35f);
            zBracketMax     = anchorCarDist + 3.5f;
        } else if (isOffScreenCinematicCenterAf) {
            // Cinematic camera with player car off-screen and no matched race vehicle / 3D Cinebot depth:
            // sample the centered subject in frame instead of focusing on the off-screen player car behind camera.
            anchorCarDist   = hasCinebotDist
                ? (std::clamp)(cinebotDist, 1.2f, 250.0f)
                : (std::clamp)(in.vanillaFocusDist, 1.5f, 250.0f);
            fcb.afUvRect[0] = 0.32f;
            fcb.afUvRect[1] = 0.28f;
            fcb.afUvRect[2] = 0.68f;
            fcb.afUvRect[3] = 0.68f;
            zBracketMin     = 0.35f;
            zBracketMax     = 250.0f;
        } else if (in.hasLiveCarFocus) {
            // Player car present (Gameplay, Garage Exit, Player Crashes):
            // Hood/Bumper (< 2.2m) focuses 10m down the road ONLY in Gameplay/Transition, never in close crashes.
            anchorCarDist = (isGameplayOrTransition && in.camToCarDist < 2.2f)
                ? 10.0f
                : (std::clamp)(in.camToCarPlanarZ, 1.0f, 500.0f);
            if (in.hasCarScreenBox) {
                PadAfBoxRect(in.carUvMin, in.carUvMax, fcb.afUvRect);
                zBracketMin     = (std::max)(in.carZMin - 0.35f, 0.35f);
                zBracketMax     = in.carZMax + 0.35f;
                usedCarObb      = true;
            } else {
                fcb.afUvRect[0] = 0.28f;
                fcb.afUvRect[1] = 0.26f;
                fcb.afUvRect[2] = 0.72f;
                fcb.afUvRect[3] = 0.74f;
                zBracketMin     = (std::max)(anchorCarDist - 2.8f, 0.35f);
                zBracketMax     = anchorCarDist + 2.8f;
            }
        } else {
            anchorCarDist   = hasCinebotDist
                ? (std::clamp)(cinebotDist, 1.2f, 250.0f)
                : (std::clamp)(in.vanillaFocusDist, 1.5f, 250.0f);
            fcb.afUvRect[0] = 0.28f;
            fcb.afUvRect[1] = 0.26f;
            fcb.afUvRect[2] = 0.72f;
            fcb.afUvRect[3] = 0.74f;
            zBracketMin     = (std::max)(anchorCarDist - 2.8f, 0.35f);
            zBracketMax     = anchorCarDist + 2.8f;
        }
        fcb.afZRange[0] = zBracketMin;
        fcb.afZRange[1] = zBracketMax;
        fcb.afZRange[2] = afPercentile;

        // Smooth iris (log2 f-stop) & AF-to-car-focus blend (snap immediately on huge teleport or first frame)
        const float targetLog2N  = std::log2(targetFStop);
        const float maxTeleportStepM = (std::max)(10.0f, 220.0f * afDtSec);
        const bool  hardTeleport = (!g_opticsPrimed) ||
                                   (in.isCameraCut != 0u && camJumpMeters > 6.0f) ||
                                   (camJumpMeters > maxTeleportStepM);
        if (hardTeleport) {
            g_liveLog2FStop          = targetLog2N;
            g_liveAfBlend            = targetAfBlend;
            g_opticsPrimed           = true;
            g_minSceneZValid         = false;
            g_postCutNearGuardFrames = 4U;
        } else {
            constexpr float kIrisTauSec = 0.22f;
            const float irisAlpha = 1.0f - std::exp(-afDtSec / kIrisTauSec);
            g_liveLog2FStop += (targetLog2N - g_liveLog2FStop) * irisAlpha;
            g_liveAfBlend   += (targetAfBlend - g_liveAfBlend) * irisAlpha;
        }
        const float liveN = (std::clamp)(std::exp2(g_liveLog2FStop), 1.4f, 22.0f);

        // Update brisk car-surface AF motor (45ms tau in diopter space, instant cut snap, occluded fallback)
        const float anchorDiopter = 1.0f / (std::clamp)(anchorCarDist, 0.6f, 250.0f);
        if (hasFreshMeter) {
            const bool postCutFrame = (!g_afSnapPending) || (freshMeterFrame >= g_afCutFrameIndex);
            if (postCutFrame) {
                if (freshAfRawM >= 0.35f && freshAfRawM <= 500.0f) {
                    const float clampedM = (std::clamp)(freshAfRawM, zBracketMin, zBracketMax);
                    g_afTargetDiopter = 1.0f / (std::clamp)(clampedM, 0.6f, 250.0f);
                } else {
                    // Car temporarily occluded or not yet rendered: relax gently toward anchor car distance
                    g_afTargetDiopter = anchorDiopter;
                }
                if (!g_afValid || g_afSnapPending) {
                    g_afSmoothedDiopter = g_afTargetDiopter;
                    g_afValid           = true;
                    g_afSnapPending     = false;
                }
            }
        }

        float carSurfaceAfM = anchorCarDist;
        if (g_afValid && !g_afSnapPending) {
            constexpr float kAfTauSec = 0.045f;
            const float afAlpha = 1.0f - std::exp(-afDtSec / kAfTauSec);
            g_afSmoothedDiopter += (g_afTargetDiopter - g_afSmoothedDiopter) * afAlpha;
            const float rawSmoothM = 1.0f / (std::max)(g_afSmoothedDiopter, 1.0f / 250.0f);
            // g_afTargetDiopter is already clamped to [zBracketMin, zBracketMax]; keeping the smoothed
            // output unclamped against per-vehicle brackets lets smooth sweep-back focus pulls glide
            // cleanly between vehicles while hard cuts still snap via g_afSnapPending.
            carSurfaceAfM = (std::clamp)(rawSmoothM, 0.35f, 250.0f);
        } else {
            // Immediately hold known car distance during the 1-frame cut latency window (zero stale focus flash)
            g_afSmoothedDiopter = anchorDiopter;
            g_afTargetDiopter   = anchorDiopter;
        }

        // Smooth optical focus handoff in diopter space between car-surface AF and anchor car focus
        const float invAnchor = 1.0f / (std::clamp)(anchorCarDist, 0.6f, 500.0f);
        const float invAf     = 1.0f / (std::clamp)(carSurfaceAfM, 0.6f, 500.0f);
        const float invFinal  = invAnchor + (invAf - invAnchor) * (std::clamp)(g_liveAfBlend, 0.0f, 1.0f);
        const float S         = (std::clamp)(1.0f / (std::max)(invFinal, 1.0f / 500.0f), 0.6f, 500.0f);
        const float fMm       = (std::clamp)(in.liveFocalLengthMm, 14.0f, 200.0f);

        focusDistM     = S;
        effectiveFStop = liveN;
        if (dofDisabledInScene) {
            cocScalePx     = 0.0f;
            g_opticsPrimed = false;
        } else {
            cocScalePx = computeThinLensCocPx(fMm, liveN, S);
        }

        const bool modeChanged = (g_lastLoggedDofMode != curMode);
        if (!dofDisabledInScene && modeChanged) {
            log::Debug("DiaphragmDof: [%s] %.1fmm f/%.1f->f/%.1f on %ux%u (S=%.2fm, afSurf=%.2fm, anchor=%.2fm, afBlend=%.2f, afRaw=%.2fm, cFoc=%.2fm, extDrv=%d, zBox=[%.2f..%.2f], carBox=%d [%.2f..%.2f,%.2f..%.2f], vFoV=%.1fdeg, cocScale=%.2fpx).",
                       modeLabel, fMm, liveN, targetFStop, fullW, fullH, S, carSurfaceAfM, anchorCarDist,
                       g_liveAfBlend, g_afLastRawMeters, hasCinebotDist ? cinebotDist : -1.0f,
                       cinebotIsExternalDrive ? 1 : 0,
                       zBracketMin, zBracketMax, usedCarObb ? 1 : 0,
                       fcb.afUvRect[0], fcb.afUvRect[2], fcb.afUvRect[1], fcb.afUvRect[3],
                       in.liveVerticalFovDeg, cocScalePx);
            g_lastLoggedDofMode = curMode;
        }
    }

    fcb.focusDistM      = focusDistM;
    fcb.thinLensScalePx = cocScalePx;

    // Estimate worst-case CoC across infinity and actual near-plane foreground.
    // Outside Photo Mode and post-cut warmup frames, use the conservative async GPU minSceneZ
    // (0.75x safety margin) so stopped-down f/11 gameplay doesn't over-allocate pyramid mips,
    // tile dilation, or full gather passes for hypothetical objects 15 cm from the lens.
    const float nearFloorM    = pm.active
        ? (std::clamp)(in.liveNearPlane, 0.05f, 0.45f)
        : (std::clamp)(in.liveNearPlane, 0.15f, 0.45f);
    if (in.isCameraCut != 0u) {
        g_minSceneZValid         = false;
        g_postCutNearGuardFrames = 4U;
    } else if (g_postCutNearGuardFrames > 0U) {
        --g_postCutNearGuardFrames;
    }
    const bool useLiveMinZ =
        !pm.active && g_minSceneZValid && (g_postCutNearGuardFrames == 0U) && (effectiveFStop >= 7.5f);
    const float effectiveNearZ = useLiveMinZ
        ? (std::clamp)(g_minSceneZMeters * 0.75f, nearFloorM, focusDistM)
        : nearFloorM;

    const float farEstR       = (std::min)(cocScalePx, maxRadiusPx);
    const float nearEstR      = (std::min)(cocScalePx * 1.5f, maxRadiusPx);
    const float nearRefFullPx = (std::min)(
        cocScalePx * (std::max)(focusDistM / 0.85f - 1.0f, 0.0f),
        maxRadiusPx);
    const float nearMaxFullPx = (std::min)(
        cocScalePx * (std::max)(focusDistM / effectiveNearZ - 1.0f, 0.0f),
        maxRadiusPx);
    // For stopped-down f/11 gameplay, keep the whole-screen ring count anchored to far-field + typical
    // gameplay near radius (nearEstR) so the 0.75x tile-dilation safety margin on chase-cam asphalt
    // (~2m) doesn't promote normal f/11 driving up to R=3 (43 taps), while still ramping smoothly to
    // R=2..3 whenever real foreground geometry passes close enough to exceed ~5 full-px CoC.
    const float nearRingEstPx = useLiveMinZ
        ? (std::min)(nearMaxFullPx, (std::max)(nearEstR, nearMaxFullPx - 3.0f))
        : nearEstR;
    const float estHalfRadius = (pm.active || effectiveFStop < 8.0f)
        ? (0.5f * (std::max)(farEstR, nearRefFullPx))
        : (0.5f * (std::max)(farEstR, nearRingEstPx));
    // Smoothly ramp blendFloorPx across f/6.5..f/8.5 for non-PhotoMode cameras so stopped-down
    // gameplay driving reaches 0.75 px (hardware CopyResource passthrough for sub-pixel blur)
    // while Garage, cinematics, and Photo Mode stay at 0.45 px with zero step pop at f/8.0.
    const float stopT        = pm.active ? 0.0f : (std::clamp)((effectiveFStop - 6.5f) / 2.0f, 0.0f, 1.0f);
    const float smoothStopT  = stopT * stopT * (3.0f - 2.0f * stopT);
    const float blendFloorPx = 0.45f + (0.75f - 0.45f) * smoothStopT;
    const bool skipDofPassthrough = ((std::max)(farEstR, nearMaxFullPx) < blendFloorPx);
    const bool skipNearField = (!skipDofPassthrough) && useLiveMinZ && (nearMaxFullPx < blendFloorPx);

    // Choose adaptive concentric 7-blade ring count (R=1/8 taps stays sub-texel oversampled up to
    // 1.05 half-px / 2.1 full-px on f/11 gameplay DoF; R=2/22 taps up to 3px; R=3..5 for crisp
    // heptagons; R=6/148 taps on <=4K Photo Mode PNG shutter capture, capped at R=5/106 taps on >4K
    // supersampled captures to avoid TDR bursts).
    int targetRings = 4;
    if (pm.active && pm.captureBoost) {
        const uint64_t totalPx = static_cast<uint64_t>(fullW) * static_cast<uint64_t>(fullH);
        targetRings = (totalPx > (3840ULL * 2160ULL)) ? 5 : 6;
    } else if (!pm.active && estHalfRadius <= 1.05f) {
        targetRings = 1; // 8 taps: exact 7-blade symmetry, sub-texel oversampled on <= 2.1px f/11 gameplay
    } else if (estHalfRadius <= 1.5f) {
        targetRings = 2; // 22 taps: 3x oversampled on sub-3px driving DoF
    } else if (estHalfRadius <= 3.5f) {
        targetRings = 3; // 43 taps: crisp ~0.35ms @ 4K
    } else if (estHalfRadius <= 9.0f) {
        targetRings = 4; // 71 taps: sharp 7-blade ~0.55ms @ 4K
    } else {
        targetRings = 5; // 106 taps: lush wide-open f/1.4 ~0.85ms @ 4K
    }

    const bool captureBoost    = pm.active && pm.captureBoost;
    const bool temporalTaaActive = false;

    // Dynamic lossless tile dilation & pyramid mip depth covering actual active foreground/background CoC.
    const float nearMaxHalfPx = skipNearField ? 0.0f : (0.5f * nearMaxFullPx);
    const int tileDilateRadius = (std::clamp)(
        static_cast<int>(std::ceil(nearMaxHalfPx / 4.0f)) + 1,
        1,
        21);
    const float maxActiveHalfR = (std::max)(0.5f * farEstR, nearMaxHalfPx);
    const float maxTapSpacing  = maxActiveHalfR * (1.0f / static_cast<float>((std::max)(targetRings, 1))) * 1.18f;
    const uint32_t maxMipNeeded = (maxTapSpacing > 1.02f)
        ? (std::min)(static_cast<uint32_t>(std::ceil(std::log2(maxTapSpacing))), kPyramidMips - 1U)
        : 0U;

    fcb.dofPerfParams[0] = static_cast<float>(tileDilateRadius);
    fcb.dofPerfParams[1] = static_cast<float>(maxMipNeeded);
    fcb.dofPerfParams[2] = skipNearField ? 1.0f : 0.0f;
    fcb.dofPerfParams[3] = blendFloorPx;

    (void)captureBoost;
    (void)temporalTaaActive;
    fcb.temporalParams[0] = 0.0f;
    fcb.temporalParams[1] = 0.0f;
    fcb.temporalParams[2] = 0.0f;
    fcb.temporalParams[3] = 0.0f;

    // Rebuild & upload CPU-precomputed 7-blade cinema kernel ONLY when fStop (below f/8 clamp) or ring count changes.
    const float kernelCurveStop = (std::min)(effectiveFStop, 8.0f);
    if (g_cachedTapCount == 0 || g_cachedCatsEye < 0.0f ||
        std::fabs(kernelCurveStop - g_cachedKernelFStop) > 0.05f || targetRings != g_cachedKernelRings) {
        DofKernelCB kcb{};
        float ce = 0.0f;
        const int taps = Build7BladeCinemaKernel(effectiveFStop, targetRings, kcb, ce);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(in.d3dCtx->Map(g_cbKernel, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            in.depthSrv->Release();
            ReleaseSRWLockExclusive(&g_d3dLock);
            return false;
        }
        std::memcpy(mapped.pData, &kcb, sizeof(kcb));
        in.d3dCtx->Unmap(g_cbKernel, 0);
        g_cachedKernelFStop = kernelCurveStop;
        g_cachedKernelRings = targetRings;
        g_cachedTapCount    = taps;
        g_cachedCatsEye     = ce;
    }

    fcb.catsEyeStrength   = g_cachedCatsEye;
    fcb.tapCountF         = static_cast<float>(g_cachedTapCount);
    fcb.rcpRingCount      = 1.0f / static_cast<float>((std::max)(targetRings, 1));
    fcb.bokehHighlightPop = 0.55f;

    // Upload frame CB for Pass 6 FocusMeter (ExecuteDeferredDof re-uploads with sRGB flags).
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(in.d3dCtx->Map(g_cbFrame, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            in.depthSrv->Release();
            ReleaseSRWLockExclusive(&g_d3dLock);
            return false;
        }
        std::memcpy(mapped.pData, &fcb, sizeof(fcb));
        in.d3dCtx->Unmap(g_cbFrame, 0);
    }

    // Pass 6 (Always active on immediate contexts, 1x1 pixel): Stall-free center 3x3 median spot-focus (.r) + 5x5 Multi-Zone AF (.g)
    if (isImmediateCtx && g_psFocusMeter && g_rtFocusMeter.rtv && g_rtFocusMeter.tex &&
        g_stagingDepth[0] && g_stagingDepth[1] && g_stagingDepth[2]) {
        ScopedD3D11State stateGuard(in.d3dCtx);

        ID3D11ShaderResourceView* const nullSrvs[16]{};
        ID3D11RenderTargetView*   const nullRtvs[3]{};
        ID3D11SamplerState*       const samplers[2] = {g_sampLinear, g_sampPoint};
        ID3D11Buffer*             const cbs[2]      = {g_cbFrame, g_cbKernel};
        const float zeroFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};

        in.d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
        in.d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
        in.d3dCtx->IASetInputLayout(nullptr);
        in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        in.d3dCtx->VSSetShader(g_vsFullscreen, nullptr, 0);
        in.d3dCtx->GSSetShader(nullptr, nullptr, 0);
        in.d3dCtx->HSSetShader(nullptr, nullptr, 0);
        in.d3dCtx->DSSetShader(nullptr, nullptr, 0);
        in.d3dCtx->CSSetShader(nullptr, nullptr, 0);
        in.d3dCtx->RSSetState(g_rsNoCull);
        in.d3dCtx->OMSetDepthStencilState(g_dsDisabled, 0);
        in.d3dCtx->OMSetBlendState(g_blendOpaque, zeroFactor, 0xFFFFFFFFU);
        in.d3dCtx->PSSetSamplers(0, 2, samplers);
        in.d3dCtx->PSSetConstantBuffers(0, 2, cbs);

        in.d3dCtx->OMSetRenderTargets(1, &g_rtFocusMeter.rtv, nullptr);
        SetViewport(in.d3dCtx, 1U, 1U);
        in.d3dCtx->PSSetShader(g_psFocusMeter, nullptr, 0);
        in.d3dCtx->PSSetShaderResources(1, 1, &in.depthSrv);
        in.d3dCtx->Draw(3, 0);

        // Unbind g_rtFocusMeter.rtv BEFORE CopyResource so AMD DX11 never copies from an actively bound RTV.
        in.d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
        in.d3dCtx->PSSetShaderResources(0, 16, nullSrvs);

        const uint32_t writeSlot = static_cast<uint32_t>(g_depthStagingFrameCount % kFocusStagingSlots);
        if (g_stagingDepth[writeSlot]) {
            in.d3dCtx->CopyResource(g_stagingDepth[writeSlot], g_rtFocusMeter.tex);
            ++g_depthStagingFrameCount;
        }
    }

    if (skipDofPassthrough) {
        in.depthSrv->Release();
        ReleaseSRWLockExclusive(&g_d3dLock);
        return false;
    }

    g_preparedDof.valid         = true;
    g_preparedDof.skipNearField = skipNearField;
    g_preparedDof.maxMipNeeded  = maxMipNeeded;
    g_preparedDof.fullW         = fullW;
    g_preparedDof.fullH         = fullH;
    g_preparedDof.targetRings   = targetRings;
    g_preparedDof.fcb           = fcb;
    g_preparedDof.depthSrv      = in.depthSrv;
    ReleaseSRWLockExclusive(&g_d3dLock);
    return true;
}

bool ExecuteDeferredDofImpl(
    ID3D11DeviceContext*      d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView*   dstRtv,
    bool                      decodeSrgbInput,
    bool                      encodeSrgbOutput) noexcept {
    if (!d3dCtx || !srcSrv || !dstRtv) {
        return false;
    }

    AcquireSRWLockExclusive(&g_d3dLock);
    if (!g_preparedDof.valid || !g_preparedDof.depthSrv) {
        ReleasePreparedDofLocked();
        ReleaseSRWLockExclusive(&g_d3dLock);
        return false;
    }

    PreparedDofState prep = g_preparedDof;
    g_preparedDof.valid    = false;
    g_preparedDof.depthSrv = nullptr;

    // Verify dstRtv does not alias srcSrv or depthSrv (prevents D3D11 SRV/RTV simultaneous-bind hazard).
    {
        ID3D11Resource* dstRes   = nullptr;
        ID3D11Resource* srcRes   = nullptr;
        ID3D11Resource* depthRes = nullptr;
        dstRtv->GetResource(&dstRes);
        srcSrv->GetResource(&srcRes);
        prep.depthSrv->GetResource(&depthRes);
        const bool aliased = (dstRes != nullptr) && (dstRes == srcRes || dstRes == depthRes);
        if (depthRes) depthRes->Release();
        if (srcRes)   srcRes->Release();
        if (dstRes)   dstRes->Release();
        if (aliased) {
            prep.depthSrv->Release();
            ReleaseSRWLockExclusive(&g_d3dLock);
            return false;
        }
    }

    prep.fcb.temporalParams[2] = decodeSrgbInput ? 1.0f : 0.0f;
    prep.fcb.temporalParams[3] = encodeSrgbOutput ? 1.0f : 0.0f;
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d3dCtx->Map(g_cbFrame, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            prep.depthSrv->Release();
            ReleaseSRWLockExclusive(&g_d3dLock);
            return false;
        }
        std::memcpy(mapped.pData, &prep.fcb, sizeof(prep.fcb));
        d3dCtx->Unmap(g_cbFrame, 0);
    }

    const bool skipNearField = prep.skipNearField;
    const uint32_t maxMipNeeded = prep.maxMipNeeded;

    {
        ScopedD3D11State stateGuard(d3dCtx);

        ID3D11ShaderResourceView* const nullSrvs[16]{};
        ID3D11RenderTargetView*   const nullRtvs[3]{};
        ID3D11SamplerState*       const samplers[2] = {g_sampLinear, g_sampPoint};
        ID3D11Buffer*             const cbs[2]      = {g_cbFrame, g_cbKernel};

        d3dCtx->IASetInputLayout(nullptr);
        d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3dCtx->VSSetShader(g_vsFullscreen, nullptr, 0);
        d3dCtx->GSSetShader(nullptr, nullptr, 0);
        d3dCtx->HSSetShader(nullptr, nullptr, 0);
        d3dCtx->DSSetShader(nullptr, nullptr, 0);
        d3dCtx->CSSetShader(nullptr, nullptr, 0);
        d3dCtx->RSSetState(g_rsNoCull);
        d3dCtx->OMSetDepthStencilState(g_dsDisabled, 0);
        const float zeroFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        d3dCtx->OMSetBlendState(g_blendOpaque, zeroFactor, 0xFFFFFFFFU);
        d3dCtx->PSSetSamplers(0, 2, samplers);
        d3dCtx->PSSetConstantBuffers(0, 2, cbs);

        // Pass 1A: Signed CoC + Bleed-Free Half-Res Prefilter (Mip 0: W/2 x H/2)
        d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
        SetViewport(d3dCtx, g_rtHalfW, g_rtHalfH);
        if (skipNearField) {
            ID3D11RenderTargetView* p1FarRtvs[2] = {g_rtFarPyr.rtv0, g_rtCocHalf.rtv0};
            d3dCtx->OMSetRenderTargets(2, p1FarRtvs, nullptr);
            d3dCtx->PSSetShader(g_psPrefilterFarOnly, nullptr, 0);
        } else {
            ID3D11RenderTargetView* p1Rtvs[3] = {g_rtFarPyr.rtv0, g_rtNearPyr.rtv0, g_rtCocHalf.rtv0};
            d3dCtx->OMSetRenderTargets(3, p1Rtvs, nullptr);
            d3dCtx->PSSetShader(g_psPrefilter, nullptr, 0);
        }
        ID3D11ShaderResourceView* p1Srvs[2] = {srcSrv, prep.depthSrv};
        d3dCtx->PSSetShaderResources(0, 2, p1Srvs);
        d3dCtx->Draw(3, 0);

        // Pass 1B: Bleed-Free Pyramid Downsample (Mips 1..maxMipNeeded) into separate scratch textures,
        // followed by CopySubresourceRegion into g_rtFarPyr/g_rtNearPyr/g_rtCocHalf AFTER unbinding all RTVs/SRVs.
        if (maxMipNeeded > 0U) {
            d3dCtx->PSSetShader(g_psDownsamplePyr, nullptr, 0);
            for (uint32_t m = 1; m <= maxMipNeeded; ++m) {
                d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
                d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
                ID3D11RenderTargetView* mipRtvs[3] = {
                    g_rtFarPyr.scratch[m - 1].rtv,
                    skipNearField ? nullptr : g_rtNearPyr.scratch[m - 1].rtv,
                    g_rtCocHalf.scratch[m - 1].rtv
                };
                d3dCtx->OMSetRenderTargets(3, mipRtvs, nullptr);
                SetViewport(d3dCtx, g_rtFarPyr.mipW[m], g_rtFarPyr.mipH[m]);
                ID3D11ShaderResourceView* mipSrvs[3] = {
                    (m == 1) ? g_rtFarPyr.srvMip0  : g_rtFarPyr.scratch[m - 2].srv,
                    skipNearField ? nullptr : ((m == 1) ? g_rtNearPyr.srvMip0 : g_rtNearPyr.scratch[m - 2].srv),
                    (m == 1) ? g_rtCocHalf.srvMip0 : g_rtCocHalf.scratch[m - 2].srv
                };
                d3dCtx->PSSetShaderResources(2, 3, mipSrvs);
                d3dCtx->Draw(3, 0);
            }
            d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
            d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
            for (uint32_t m = 1; m <= maxMipNeeded; ++m) {
                d3dCtx->CopySubresourceRegion(g_rtFarPyr.tex,  m, 0, 0, 0, g_rtFarPyr.scratch[m - 1].tex,  0, nullptr);
                if (!skipNearField) {
                    d3dCtx->CopySubresourceRegion(g_rtNearPyr.tex, m, 0, 0, 0, g_rtNearPyr.scratch[m - 1].tex, 0, nullptr);
                }
                d3dCtx->CopySubresourceRegion(g_rtCocHalf.tex, m, 0, 0, 0, g_rtCocHalf.scratch[m - 1].tex, 0, nullptr);
            }
        }

        if (!skipNearField) {
            // Pass 2A: TileMax Near CoC 4x4 Reduce ONCE (W/8 x H/8 -> g_rtTileMaxV)
            d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
            d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
            d3dCtx->OMSetRenderTargets(1, &g_rtTileMaxV.rtv, nullptr);
            SetViewport(d3dCtx, g_rtTileW, g_rtTileH);
            d3dCtx->PSSetShader(g_psTileReduce, nullptr, 0);
            ID3D11ShaderResourceView* p2aSrvs[2] = {g_rtNearPyr.srvMip0, g_rtCocHalf.srvMip0};
            d3dCtx->PSSetShaderResources(3, 2, p2aSrvs);
            d3dCtx->Draw(3, 0);

            // Pass 2B: TileMax Near CoC Horizontal Dilate (W/8 x H/8: g_rtTileMaxV -> g_rtTileMaxH)
            d3dCtx->OMSetRenderTargets(1, nullRtvs, nullptr);
            d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
            d3dCtx->OMSetRenderTargets(1, &g_rtTileMaxH.rtv, nullptr);
            d3dCtx->PSSetShader(g_psTileMaxH, nullptr, 0);
            d3dCtx->PSSetShaderResources(5, 1, &g_rtTileMaxV.srv);
            d3dCtx->Draw(3, 0);

            // Pass 2C: TileMax Near CoC Vertical Dilate (W/8 x H/8: g_rtTileMaxH -> g_rtTileMaxV)
            d3dCtx->OMSetRenderTargets(1, nullRtvs, nullptr);
            d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
            d3dCtx->OMSetRenderTargets(1, &g_rtTileMaxV.rtv, nullptr);
            d3dCtx->PSSetShader(g_psTileMaxV, nullptr, 0);
            d3dCtx->PSSetShaderResources(5, 1, &g_rtTileMaxH.srv);
            d3dCtx->Draw(3, 0);
        }

        // Pass 3A: Far-field 7-blade diaphragm gather (W/2 x H/2 -> g_rtFarB)
        d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
        d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
        d3dCtx->OMSetRenderTargets(1, &g_rtFarB.rtv, nullptr);
        SetViewport(d3dCtx, g_rtHalfW, g_rtHalfH);
        d3dCtx->PSSetShader(g_psGatherFar, nullptr, 0);
        ID3D11ShaderResourceView* p3FarSrvs[3] = {
            g_rtFarPyr.srvFull, nullptr, g_rtCocHalf.srvFull
        };
        d3dCtx->PSSetShaderResources(2, 3, p3FarSrvs);
        d3dCtx->Draw(3, 0);

        // Pass 3B + Pass 4: Near-field soft gather & 3x3 tent cleanup (active when near field exists)
        if (!skipNearField) {
            d3dCtx->OMSetRenderTargets(1, nullRtvs, nullptr);
            d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
            d3dCtx->OMSetRenderTargets(1, &g_rtNearB.rtv, nullptr);
            d3dCtx->PSSetShader(g_psGatherNear, nullptr, 0);
            ID3D11ShaderResourceView* p3NearSrvs[3] = {
                g_rtNearPyr.srvFull, g_rtCocHalf.srvFull, g_rtTileMaxV.srv
            };
            d3dCtx->PSSetShaderResources(3, 3, p3NearSrvs);
            d3dCtx->Draw(3, 0);

            d3dCtx->OMSetRenderTargets(1, nullRtvs, nullptr);
            d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
            d3dCtx->OMSetRenderTargets(1, &g_rtNearClean.rtv, nullptr);
            d3dCtx->PSSetShader(g_psNearTent, nullptr, 0);
            d3dCtx->PSSetShaderResources(3, 1, &g_rtNearB.srv);
            d3dCtx->Draw(3, 0);
        }

        // Pass 5: Full-Res Composite (W x H -> dstRtv)
        d3dCtx->OMSetRenderTargets(2, nullRtvs, nullptr);
        d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
        d3dCtx->OMSetRenderTargets(1, &dstRtv, nullptr);
        SetViewport(d3dCtx, g_rtFullW, g_rtFullH);
        d3dCtx->PSSetShader(skipNearField ? g_psCompositeFarOnly : g_psComposite, nullptr, 0);
        ID3D11ShaderResourceView* p5Srvs[4] = {
            srcSrv, prep.depthSrv, g_rtFarB.srv, skipNearField ? nullptr : g_rtNearClean.srv
        };
        d3dCtx->PSSetShaderResources(0, 4, p5Srvs);
        d3dCtx->Draw(3, 0);

        d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
        d3dCtx->OMSetRenderTargets(3, nullRtvs, nullptr);
    }

    prep.depthSrv->Release();
    const int logTapCount = g_cachedTapCount;
    ReleaseSRWLockExclusive(&g_d3dLock);

    if (!g_loggedFirstDraw.exchange(true, std::memory_order_acq_rel)) {
        log::Info("DiaphragmDof: active post-AA on %ux%u (7-blade Cinema Prime Near+Far, %d rings / %d taps).",
                  prep.fullW, prep.fullH, prep.targetRings, logTapCount);
    }
    return true;
}

void __fastcall Hooked_DrawSpriteDof(void* pps, void* renderCtx, const void* params) {
    ru::hooks::ScopedActiveCall<uint32_t> guard(g_activeHookCalls);
    bool extractedView0 = false;
    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        SpriteDofCallInputs inputs{};
        if (ExtractDrawSpriteDofInputsSeh(pps, renderCtx, params, inputs)) {
            extractedView0 = true;

            DiaphragmDofPhotoParams pm{};
            AcquireSRWLockShared(&g_paramsLock);
            pm = g_photoParams;
            ReleaseSRWLockShared(&g_paramsLock);

            const bool useStockDof =
                !pm.active && (inputs.dofIsSprite == 0 || inputs.hasActiveVignetteOrAddBlur != 0);
            if (!useStockDof) {
                AcquireSRWLockExclusive(&g_d3dLock);
                const bool copied = CopyHdrPassthroughLocked(
                    inputs.d3dCtx, inputs.srcSrv, inputs.dstRtv, inputs.width, inputs.height);
                if (copied) {
                    ReleasePendingDofLocked();
                    ReleasePreparedDofLocked();
                    inputs.depthSrv->AddRef();
                    g_pendingDof.inputs        = inputs;
                    g_pendingDof.inputs.d3dCtx = nullptr;
                    g_pendingDof.inputs.srcSrv = nullptr;
                    g_pendingDof.inputs.dstRtv = nullptr;
                    g_pendingDof.valid         = true;
                } else {
                    ReleaseDeferredDofLocked();
                }
                ReleaseSRWLockExclusive(&g_d3dLock);

                if (copied) {
                    NotifyPipelineDofPassthrough(0u, true);
                    return;
                }
            } else {
                ResetDeferredDof(0u);
            }
        }
    }

    // Inform MotionVectors whenever view 0 falls back to stock drawSpriteDof so Stage 22->24
    // never keeps a stale passthrough prediction across ESF/EMP vignette or init fallback frames.
    if (extractedView0) {
        NotifyPipelineDofPassthrough(0u, false);
    }

    // Fallback to original Frostbite drawSpriteDof if initialization failed, ESF/EMP active, or shutting down.
    if (*g_drawSpriteDofHook) {
        g_drawSpriteDofHook->call<void>(pps, renderCtx, params);
    }
}

} // namespace

void InstallDiaphragmDof() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnCleanExit([]() {
        g_shuttingDown.store(true, std::memory_order_release);
        AcquireSRWLockExclusive(&g_d3dLock);
        ReleaseAllD3DResourcesLocked();
        ReleaseSRWLockExclusive(&g_d3dLock);
    });

    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawSpriteDof,
            kAddrDrawSpriteDofMinEnd,
            kSigDrawSpriteDof,
            sizeof(kSigDrawSpriteDof),
            "PostProcessSystem::drawSpriteDof",
            false)) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);
    if (!ru::hooks::InstallInlineHook(
            g_drawSpriteDofHook,
            kAddrDrawSpriteDof,
            reinterpret_cast<void*>(&Hooked_DrawSpriteDof),
            "PostProcessSystem::drawSpriteDof")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    log::Info("DiaphragmDof: installed global 7-blade Cinema Prime Near+Far Bokeh hook @ 0x%llX.",
              static_cast<unsigned long long>(kAddrDrawSpriteDof));

    static constexpr const char* kDofPsEntries[] = {
        "PS_Copy",
        "PS_Prefilter",
        "PS_Prefilter_FarOnly",
        "PS_DownsamplePyramid",
        "PS_TileReduce",
        "PS_TileMaxH",
        "PS_TileMaxV",
        "PS_DiaphragmGatherFar",
        "PS_DiaphragmGatherNear",
        "PS_NearTentCleanup",
        "PS_Composite",
        "PS_Composite_FarOnly",
        "PS_SampleFocusMeter",
    };
    PrecompileHlslShaderAsync("DiaphragmDof", kDiaphragmDofHlsl, sizeof(kDiaphragmDofHlsl) - 1,
                              "DiaphragmDof.hlsl", "VS_Fullscreen", "vs_5_0", nullptr, kD3dCompileOptLevel3, false);
    for (const char* entry : kDofPsEntries) {
        PrecompileHlslShaderAsync("DiaphragmDof", kDiaphragmDofHlsl, sizeof(kDiaphragmDofHlsl) - 1,
                                  "DiaphragmDof.hlsl", entry, "ps_5_0", nullptr, kD3dCompileOptLevel3, false);
    }
}

void SetDiaphragmDofPhotoParams(const DiaphragmDofPhotoParams& params) noexcept {
    bool clearPhotoFocus = false;
    AcquireSRWLockExclusive(&g_paramsLock);
    // Preserve g_activeFocusMeters across in-session AF-L unlock / Manual|Car -> Auto transitions
    // so RenderDiaphragmDof holds the previous focus distance during the 1-2 frame staging latency.
    clearPhotoFocus = (!params.active) || (!g_photoParams.active);
    g_photoParams = params;
    ReleaseSRWLockExclusive(&g_paramsLock);
    if (!params.active) {
        g_centerDepthMeters.store(-1.0f, std::memory_order_release);
    }
    if (clearPhotoFocus) {
        g_activeFocusMeters.store(-1.0f, std::memory_order_release);
    }
}

float GetCenterCrosshairDepthMeters() noexcept {
    return g_centerDepthMeters.load(std::memory_order_acquire);
}

float GetActiveDofFocusMeters() noexcept {
    return g_activeFocusMeters.load(std::memory_order_acquire);
}

void ResetDeferredDof(uint32_t viewIndex) noexcept {
    if (viewIndex != 0u) {
        return;
    }
    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseDeferredDofLocked();
    ReleaseSRWLockExclusive(&g_d3dLock);
}

bool PrepareDeferredDof(
    ID3D11DeviceContext* d3dCtx,
    uint32_t             colorWidth,
    uint32_t             colorHeight) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        ResetDeferredDof(0u);
        return false;
    }
    return PrepareDeferredDofImpl(d3dCtx, colorWidth, colorHeight);
}

bool ExecuteDeferredDof(
    ID3D11DeviceContext*      d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView*   dstRtv,
    bool                      decodeSrgbInput,
    bool                      encodeSrgbOutput) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        ResetDeferredDof(0u);
        return false;
    }
    return ExecuteDeferredDofImpl(d3dCtx, srcSrv, dstRtv, decodeSrgbInput, encodeSrgbOutput);
}

} // namespace ru::display
