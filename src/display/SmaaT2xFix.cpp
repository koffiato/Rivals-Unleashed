// SPDX-License-Identifier: MIT
#include "display/SmaaT2xFix.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <MinHook.h>
#include <safetyhook.hpp>

#include <d3d11.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ru::display {

namespace {

// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) addresses & signatures:
constexpr uintptr_t kExeScanStart = 0x140001000ULL;
constexpr uintptr_t kRdataStart   = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd     = 0x1419F0288ULL;

// WorldRenderer::drawView — inside the `PostProcessAntialiasingMode == 5` (SmaaT2x) branch,
// right before setting up SmaaParams and calling PostProcessSystem::drawSmaa (0x1406E2541).
//   0x1406E245D: 83 BA 44 02 00 00 05   cmp dword ptr [rdx + 0x244], 5
//   0x1406E2464: 0F 85 C6 00 00 00      jne 0x1406e2530
//   0x1406E246A: B8 01 00 00 00         mov eax, 1
//   0x1406E246F: 89 85 30 10 00 00      mov dword ptr [rbp + 0x1030], eax
constexpr uintptr_t kAddrWorldRendererSmaaT2xCheck = 0x1406E245DULL;
constexpr uintptr_t kAddrWorldRendererSmaaT2xHook  = 0x1406E246AULL;

// PostProcessSystem::drawSmaaTemporalReprojection (0x1405CB610..0x1405CB78D)
constexpr uintptr_t kAddrDrawSmaaTemporalReprojection = 0x1405CB610ULL;
// PostProcessSystem::drawQuad (0x1405C90F0..0x1405C915C)
constexpr uintptr_t kAddrPostProcessDrawQuad          = 0x1405C90F0ULL;
// RenderView::updateMatrices (0x1405B22C0) — refreshes cached projectionMatrix (+0x2D0) when dirty (+0x90 & 1)
constexpr uintptr_t kAddrRenderViewUpdateMatrices     = 0x1405B22C0ULL;

// Verified Frostbite global shader parameter IDs used by drawSmaaTemporalReprojection (0x1405CB6AE..0x1405CB756):
constexpr uintptr_t kGlobalParamMainTexture  = 0x141D360BCULL; // t0 (currColor)
constexpr uintptr_t kGlobalParamMainTexture2 = 0x141D360C0ULL; // t1 (prevColor)
constexpr uintptr_t kGlobalParamMainTexture4 = 0x141D360C8ULL; // t3 (repurposed for 1x depth texture)
constexpr uintptr_t kGlobalParamRcpFrame     = 0x141D362ACULL; // cb0[0] (rcpFrame)

// Verified WorldRenderer / WorldRendererView / RenderView / Dx11RenderContext offsets:
constexpr uintptr_t kOffWorldRendererSettings     = 0x00C8ULL;  // WorldRenderSettings*
constexpr uintptr_t kOffWorldRendererFrameCount   = 0x0200ULL;  // uint32_t frameCount
constexpr uintptr_t kOffWrsReadOnlyDepthEnable    = 0x0115ULL;  // bool ReadOnlyDepthEnable

constexpr uintptr_t kOffViewDepthTexReadOnly      = 0x00E8ULL;  // Dx11Texture* 1x depth (ReadOnlyDepthEnable != 0)
constexpr uintptr_t kOffViewDepthTexFallback      = 0x0508ULL;  // Dx11Texture* 1x depth (ReadOnlyDepthEnable == 0)
constexpr uintptr_t kOffViewIndex                 = 0x0560ULL;  // uint32_t viewIndex (0..1)
constexpr uintptr_t kOffViewCurrRenderView        = 0x05D0ULL;  // RenderView currView (jittered)
constexpr uintptr_t kOffViewPrevRenderView        = 0x0EF0ULL;  // RenderView prevView (un-jittered)
constexpr uintptr_t kOffViewIsCameraCut           = 0x1810ULL;  // uint8_t isCameraCut (WorldViewParams + 0x12A0)
constexpr uintptr_t kOffViewInternalWidth         = 0x329B0ULL; // uint32_t scaled internal width
constexpr uintptr_t kOffViewInternalHeight        = 0x329B4ULL; // uint32_t scaled internal height

constexpr uintptr_t kOffRenderViewTransform       = 0x0000ULL;  // float[4][4] right/up/forward/trans (rows)
constexpr uintptr_t kOffRenderViewJitterOffset    = 0x0040ULL;  // float2 (jx, jy) in screen fraction
constexpr uintptr_t kOffRenderViewDirtyFlags      = 0x0090ULL;  // uint32_t dirty bitmask (bit 0 = matrices dirty)
constexpr uintptr_t kOffRenderViewProjMatrix      = 0x02D0ULL;  // float[4][4] row-vector projection matrix

constexpr uintptr_t kOffPpDrawCtxRcpFrame         = 0x0010ULL;  // float4 rcpFrame
constexpr uintptr_t kOffPpDrawCtxRenderContext    = 0x0030ULL;  // Dx11RenderContext*
constexpr uintptr_t kOffDx11CtxD3D11Context       = 0x0018ULL;  // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCachedPS           = 0x1D00ULL;  // cached Dx11PixelShader*

// Exact Frostbite 3 Dx11SamplerDesc layout matched at 0x1405CB6B4..0x1405CB6EB
struct alignas(4) FrostbiteSamplerDesc {
    uint32_t addressU = 2;       // +0x00 Clamp
    uint32_t addressV = 2;       // +0x04 Clamp
    uint32_t addressW = 2;       // +0x08 Clamp
    uint32_t minFilter = 2;      // +0x0C Linear
    uint32_t magFilter = 2;      // +0x10 Linear
    uint32_t mipFilter = 0;      // +0x14 Point
    uint32_t mipLodBias = 0;     // +0x18
    uint32_t maxAnisotropy = 16; // +0x1C
    uint32_t compareFunc = 1;    // +0x20
    uint8_t  borderColor = 0;    // +0x24
    uint8_t  pad[3]{};           // +0x25..+0x27
    uint32_t flags = 0;          // +0x28
};
static_assert(sizeof(FrostbiteSamplerDesc) == 0x2C, "Unexpected FrostbiteSamplerDesc size");

// Exact 12-byte Frostbite DepthStencilDesc copied at 0x1405CB682..0x1405CB699 (depth/stencil off)
constexpr uint8_t kDepthStencilDisabledDesc[12] = {
    0x00, 0x00, 0xFF, 0xFF, 0x07, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00,
};

// Constant buffer bound at PS slot b1 (16-byte aligned, 96 bytes)
struct alignas(16) SmaaT2xConstantBuffer {
    float currClipToPrevClip[16]{}; // row_major float4x4 (row-vector: clipPrev = mul(clipCurr, M))
    float rcpFrame[2]{};            // (1/W, 1/H)
    float frameSize[2]{};           // (W, H)
    float isCameraCut = 1.0f;       // 1.0 = bypass temporal blend (cut / first frame / resize)
    float reversedZ = 0.0f;         // 0.0 = standard DX11 Z (0=near, 1=far), 1.0 = reversed-Z
    float maxBlendWeight = 0.50f;   // 0.50 = true 2-frame RGSS FIR
    float reserved = 0.0f;
};
static_assert(sizeof(SmaaT2xConstantBuffer) == 96, "Unexpected SmaaT2xConstantBuffer size");

// Per-frame data passed from WorldRenderer::drawView (0x1406E246A) to drawSmaaTemporalReprojection (0x1405CB610).
// Protected by SRWLOCK — zero thread_local usage (keeps PE .tls section count strictly zero).
struct PendingT2xFrame {
    bool valid = false;
    bool isCameraCut = true;
    bool reversedZ = false;
    uint32_t viewIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameCount = 0;
    void* depthTexture = nullptr;
    float currClipToPrevClip[16]{};
};

// Custom HLSL ps_5_0 replacement for Dx11/SMAATemporalReprojection.
// Matches Frostbite's shipped VS (0x4E1A70) output signature (SV_Position + TEXCOORD0 float2)
// and Frostbite's t0/t1/t3/s0 bindings, adding cb1 (b1) for exact FP32 reprojection.
constexpr const char kSmaaT2xReprojectionHlsl[] = R"HLSL(
Texture2D<float4> currColorTex : register(t0);
Texture2D<float4> prevColorTex : register(t1);
Texture2D<float>  depthTex     : register(t3);
SamplerState      linearClamp  : register(s0);

cbuffer SmaaT2xParams : register(b1)
{
    row_major float4x4 currClipToPrevClip;
    float2 rcpFrame;
    float2 frameSize;
    float  isCameraCut;
    float  reversedZ;
    float  maxBlendWeight;
    float  reserved;
};

struct PSInput
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float3 RGBToYCoCg(float3 c)
{
    return float3(
         0.25 * c.r + 0.50 * c.g + 0.25 * c.b,
         0.50 * c.r              - 0.50 * c.b,
        -0.25 * c.r + 0.50 * c.g - 0.25 * c.b
    );
}

float3 YCoCgToRGB(float3 ycc)
{
    float tmp = ycc.x - ycc.z;
    return saturate(float3(tmp + ycc.y, ycc.x + ycc.z, tmp - ycc.y));
}

// Ray-AABB intersection from prevYcc toward box center (Playdead/Inside TAA clip):
// preserves hue/chroma on bright brake lights, police lightbars, and speculars without color clipping artifacts.
float3 ClipAABB(float3 aabbMin, float3 aabbMax, float3 prevSample)
{
    float3 pClip = 0.5 * (aabbMax + aabbMin);
    float3 eClip = 0.5 * (aabbMax - aabbMin) + 1e-5;
    float3 vClip = prevSample - pClip;
    float3 vUnit = vClip / eClip;
    float3 aUnit = abs(vUnit);
    float  maUnit = max(aUnit.x, max(aUnit.y, aUnit.z));
    if (maUnit > 1.0)
    {
        return pClip + vClip / maUnit;
    }
    return prevSample;
}

float4 main(PSInput input) : SV_Target
{
    int2 maxPx = max(int2(frameSize) - int2(1, 1), int2(0, 0));
    int2 px    = clamp(int2(input.pos.xy), int2(0, 0), maxPx);

    float4 curr = currColorTex.Load(int3(px, 0));
    if (isCameraCut > 0.5)
    {
        return curr;
    }

    // 1. 5-tap X-pattern closest-depth dilation (point Load: zero bilinear depth corruption at silhouettes).
    //    Ensures foreground car edges reproject with foreground car depth rather than background road depth.
    int2 pxTL = clamp(px + int2(-1, -1), int2(0, 0), maxPx);
    int2 pxTR = clamp(px + int2( 1, -1), int2(0, 0), maxPx);
    int2 pxBL = clamp(px + int2(-1,  1), int2(0, 0), maxPx);
    int2 pxBR = clamp(px + int2( 1,  1), int2(0, 0), maxPx);

    float dC  = depthTex.Load(int3(px,   0));
    float dTL = depthTex.Load(int3(pxTL, 0));
    float dTR = depthTex.Load(int3(pxTR, 0));
    float dBL = depthTex.Load(int3(pxBL, 0));
    float dBR = depthTex.Load(int3(pxBR, 0));

    float bestDepth = dC;
    int2  bestPx    = px;

    if (reversedZ > 0.5)
    {
        if (dTL > bestDepth) { bestDepth = dTL; bestPx = pxTL; }
        if (dTR > bestDepth) { bestDepth = dTR; bestPx = pxTR; }
        if (dBL > bestDepth) { bestDepth = dBL; bestPx = pxBL; }
        if (dBR > bestDepth) { bestDepth = dBR; bestPx = pxBR; }
    }
    else
    {
        if (dTL < bestDepth) { bestDepth = dTL; bestPx = pxTL; }
        if (dTR < bestDepth) { bestDepth = dTR; bestPx = pxTR; }
        if (dBL < bestDepth) { bestDepth = dBL; bestPx = pxBL; }
        if (dBR < bestDepth) { bestDepth = dBR; bestPx = pxBR; }
    }

    // 2. Exact FP32 un-jittered reprojection from dilated foreground depth to previous frame UV.
    float2 bestUV   = (float2(bestPx) + 0.5) * rcpFrame;
    float2 ndcCurr  = float2(bestUV.x * 2.0 - 1.0, 1.0 - bestUV.y * 2.0);
    float4 prevClip = mul(float4(ndcCurr.x, ndcCurr.y, bestDepth, 1.0), currClipToPrevClip);
    if (!(prevClip.w > 1e-6))
    {
        return curr;
    }

    float2 prevNdc    = prevClip.xy / prevClip.w;
    float2 prevBestUV = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
    float2 velocityUV = prevBestUV - bestUV;
    float2 reprojUV   = input.uv + velocityUV;

    // Reject samples reprojecting outside the previous frame viewport (and any NaN depth).
    if (!all(reprojUV >= 0.0 && reprojUV <= 1.0))
    {
        return curr;
    }

    float3 prevRgb = prevColorTex.SampleLevel(linearClamp, reprojUV, 0.0).rgb;

    // 3. 3x3 YCoCg variance + min/max neighborhood clamping around current SMAA 1x frame.
    //    Eliminates 1-frame ghosting on moving cops/traffic/wheels/taillights (since Rivals has
    //    MotionBlurGeometryPassEnable=false) while preserving full 2x RGSS subpixel AA on wires/edges.
    float3 c00 = RGBToYCoCg(currColorTex.Load(int3(pxTL, 0)).rgb);
    float3 c10 = RGBToYCoCg(currColorTex.Load(int3(clamp(px + int2( 0, -1), int2(0, 0), maxPx), 0)).rgb);
    float3 c20 = RGBToYCoCg(currColorTex.Load(int3(pxTR, 0)).rgb);
    float3 c01 = RGBToYCoCg(currColorTex.Load(int3(clamp(px + int2(-1,  0), int2(0, 0), maxPx), 0)).rgb);
    float3 c11 = RGBToYCoCg(curr.rgb);
    float3 c21 = RGBToYCoCg(currColorTex.Load(int3(clamp(px + int2( 1,  0), int2(0, 0), maxPx), 0)).rgb);
    float3 c02 = RGBToYCoCg(currColorTex.Load(int3(pxBL, 0)).rgb);
    float3 c12 = RGBToYCoCg(currColorTex.Load(int3(clamp(px + int2( 0,  1), int2(0, 0), maxPx), 0)).rgb);
    float3 c22 = RGBToYCoCg(currColorTex.Load(int3(pxBR, 0)).rgb);

    float3 minYcc = min(c11, min(min(min(c00, c10), min(c20, c01)), min(min(c21, c02), min(c12, c22))));
    float3 maxYcc = max(c11, max(max(max(c00, c10), max(c20, c01)), max(max(c21, c02), max(c12, c22))));

    float3 m1    = (c00 + c10 + c20 + c01 + c11 + c21 + c02 + c12 + c22) * (1.0 / 9.0);
    float3 m2    = (c00*c00 + c10*c10 + c20*c20 + c01*c01 + c11*c11 + c21*c21 + c02*c02 + c12*c12 + c22*c22) * (1.0 / 9.0);
    float3 sigma = sqrt(max(m2 - m1 * m1, 0.0));

    // Pixel motion speed (pixels per render frame):
    // - Near rest (< 0.35 px): wider box (gamma=2.0 clamped to 3x3 min/max) keeps 100% of 1-px wire/specular RGSS.
    // - Under motion: tightens smoothly to gamma=1.0 to eliminate moving-car and disocclusion ghosting.
    float velPx    = length(velocityUV * frameSize);
    float motionT  = saturate((velPx - 0.35) / 8.0);
    float gamma    = lerp(2.00, 1.00, motionT);

    float3 boxMin  = max(minYcc, m1 - gamma * sigma);
    float3 boxMax  = min(maxYcc, m1 + gamma * sigma);

    float3 prevYcc     = RGBToYCoCg(prevRgb);
    float3 clampedYcc  = ClipAABB(boxMin, boxMax, prevYcc);
    float3 clampedRgb  = YCoCgToRGB(clampedYcc);

    // 4. 2-frame FIR temporal blend:
    //    True 0.50 weight at rest (exact 2x RGSS averaging of (+0.25,-0.25) and (-0.25,+0.25)),
    //    tapering gently under high-speed bilinear reprojection to preserve texture sharpness.
    float blendW = lerp(maxBlendWeight, 0.38, saturate(velPx / 24.0));
    float3 finalRgb = lerp(curr.rgb, clampedRgb, blendW);

    return float4(finalRgb, curr.a);
}
)HLSL";

// D3DCompile typedef (loaded dynamically from d3dcompiler_47.dll so we add zero static import dependency)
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

using FnDrawSmaaTemporalReprojection = void(__fastcall*)(void* ppDrawCtx, void* currTex, void* prevTex, void* velTex);
using FnPostProcessDrawQuad          = void(__fastcall*)(void* ppDrawCtx);
using FnRenderViewUpdateMatrices     = void(__fastcall*)(void* renderView);

// Dx11RenderContext vtable function signatures (verified from 0x1405CB610..0x1405CB769)
using FnCtxSetShaderProgram = void(__fastcall*)(void* renderCtx, uint32_t programId, const void* permFlags);
using FnCtxSetBlendState    = void(__fastcall*)(void* renderCtx, uint32_t blendMode);
using FnCtxSetDepthStencil  = void(__fastcall*)(void* renderCtx, const void* dsDesc);
using FnCtxSetTexture       = void(__fastcall*)(void* renderCtx, uint32_t paramId, void* texture, const void* samplerDesc);
using FnCtxSetVecParam      = void(__fastcall*)(void* renderCtx, uint32_t paramId, const float* vec4);

constexpr uint32_t kMaxViewContinuitySlots = 2U;

struct ViewContinuityState {
    uint32_t lastWidth = 0;
    uint32_t lastHeight = 0;
    uint32_t lastFrameCount = 0;
    bool lastWasCameraCut = true;
    bool hasPrevFrame = false;
};

SRWLOCK g_frameLock = SRWLOCK_INIT;
PendingT2xFrame g_pendingFrame{};
ViewContinuityState g_viewContinuity[kMaxViewContinuitySlots]{};

SRWLOCK g_d3dLock = SRWLOCK_INIT;
ID3D11Device* g_cachedDevice = nullptr;
ID3D11PixelShader* g_customPS = nullptr;
ID3D11Buffer* g_cb1 = nullptr;
bool g_shaderCompileFailed = false;
HMODULE g_d3dCompilerModule = nullptr;

ru::NoDestruct<SafetyHookMid> g_midHookCaptureSmaaT2x{};
FnDrawSmaaTemporalReprojection g_origDrawSmaaTemporalReprojection = nullptr;
bool g_canCallUpdateMatrices = false;
std::atomic<bool> g_installed{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<bool> g_loggedFirstCustomDraw{false};

struct ActiveHookCallGuard {
    ActiveHookCallGuard() noexcept {
        g_activeHookCalls.fetch_add(1U, std::memory_order_acq_rel);
    }
    ~ActiveHookCallGuard() noexcept {
        g_activeHookCalls.fetch_sub(1U, std::memory_order_release);
    }
    ActiveHookCallGuard(const ActiveHookCallGuard&) = delete;
    ActiveHookCallGuard& operator=(const ActiveHookCallGuard&) = delete;
};

constexpr bool IsPlausiblePtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

bool VerifyPdataFunctionBounds(uintptr_t fnStart, uintptr_t expectedMinEnd) noexcept {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION rtFn = RtlLookupFunctionEntry(fnStart, &imageBase, nullptr);
    if (!rtFn || imageBase == 0) {
        return false;
    }
    const uintptr_t actualStart = static_cast<uintptr_t>(imageBase) + rtFn->BeginAddress;
    const uintptr_t actualEnd   = static_cast<uintptr_t>(imageBase) + rtFn->EndAddress;
    return actualStart == fnStart && actualEnd >= expectedMinEnd;
}

// Double-precision 4x4 row-major matrix multiplication (C = A * B)
void MulMat4d(const double A[4][4], const double B[4][4], double C[4][4]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            C[r][c] = A[r][0] * B[0][c] +
                      A[r][1] * B[1][c] +
                      A[r][2] * B[2][c] +
                      A[r][3] * B[3][c];
        }
    }
}

// Double-precision 4x4 Gauss-Jordan matrix inversion with partial pivoting.
bool InvertMat4d(const double inM[4][4], double outInv[4][4]) noexcept {
    double aug[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            aug[r][c]     = inM[r][c];
            aug[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }

    for (int col = 0; col < 4; ++col) {
        int pivotRow = col;
        double maxAbs = std::fabs(aug[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            const double v = std::fabs(aug[r][col]);
            if (v > maxAbs) {
                maxAbs = v;
                pivotRow = r;
            }
        }
        if (!(maxAbs > 1e-12) || !std::isfinite(maxAbs)) {
            return false;
        }
        if (pivotRow != col) {
            for (int c = 0; c < 8; ++c) {
                std::swap(aug[col][c], aug[pivotRow][c]);
            }
        }
        const double invPivot = 1.0 / aug[col][col];
        for (int c = 0; c < 8; ++c) {
            aug[col][c] *= invPivot;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == col) {
                continue;
            }
            const double factor = aug[r][col];
            if (factor != 0.0) {
                for (int c = 0; c < 8; ++c) {
                    aug[r][c] -= factor * aug[col][c];
                }
            }
        }
    }

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (!std::isfinite(aug[r][c + 4])) {
                return false;
            }
            outInv[r][c] = aug[r][c + 4];
        }
    }
    return true;
}

bool ComputeReprojectionMatrixFromViewsSeh(
    uintptr_t wrViewAddr,
    uintptr_t wrAddr,
    PendingT2xFrame& outFrame) noexcept {
    if (!IsPlausiblePtr(wrViewAddr) || !IsPlausiblePtr(wrAddr)) {
        return false;
    }

    float currXf[16]{};
    float prevXf[16]{};
    float currProjF[16]{};
    float prevProjF[16]{};
    float currJitter[2]{};
    float prevJitter[2]{};
    uint8_t nativeCut = 1;
    uint32_t viewIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameCount = 0;
    void* depthTex = nullptr;

    __try {
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (!IsPlausiblePtr(wrsAddr)) {
            return false;
        }
        const uint8_t readOnlyDepth = *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsReadOnlyDepthEnable);
        depthTex = *reinterpret_cast<void* const*>(
            wrViewAddr + (readOnlyDepth ? kOffViewDepthTexReadOnly : kOffViewDepthTexFallback));
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(depthTex))) {
            return false;
        }

        const uint32_t rawViewIndex = *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewIndex);
        viewIndex  = (rawViewIndex < kMaxViewContinuitySlots) ? rawViewIndex : 0U;
        width      = *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewInternalWidth);
        height     = *reinterpret_cast<const uint32_t*>(wrViewAddr + kOffViewInternalHeight);
        frameCount = *reinterpret_cast<const uint32_t*>(wrAddr + kOffWorldRendererFrameCount);
        nativeCut  = *reinterpret_cast<const uint8_t*>(wrViewAddr + kOffViewIsCameraCut);

        if (width == 0 || height == 0 || width > 16384 || height > 16384) {
            return false;
        }

        const uintptr_t currViewAddr = wrViewAddr + kOffViewCurrRenderView;
        const uintptr_t prevViewAddr = wrViewAddr + kOffViewPrevRenderView;

        // When Motion Blur is Off, WorldRenderer skips CalcVelocityFromZBuffer (0x1406E1018..0x1406E106D),
        // so prevView's cached projectionMatrix (+0x2D0) may still be marked dirty (+0x90 & 1).
        // Flush via Frostbite's RenderView::updateMatrices (0x1405B22C0) before reading +0x2D0.
        if (g_canCallUpdateMatrices) {
            const auto fnUpdate = reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices);
            if ((*reinterpret_cast<const uint8_t*>(currViewAddr + kOffRenderViewDirtyFlags) & 1u) != 0) {
                fnUpdate(reinterpret_cast<void*>(currViewAddr));
            }
            if ((*reinterpret_cast<const uint8_t*>(prevViewAddr + kOffRenderViewDirtyFlags) & 1u) != 0) {
                fnUpdate(reinterpret_cast<void*>(prevViewAddr));
            }
        }

        std::memcpy(currXf,     reinterpret_cast<const void*>(currViewAddr + kOffRenderViewTransform),    sizeof(currXf));
        std::memcpy(prevXf,     reinterpret_cast<const void*>(prevViewAddr + kOffRenderViewTransform),    sizeof(prevXf));
        std::memcpy(currJitter, reinterpret_cast<const void*>(currViewAddr + kOffRenderViewJitterOffset), sizeof(currJitter));
        std::memcpy(prevJitter, reinterpret_cast<const void*>(prevViewAddr + kOffRenderViewJitterOffset), sizeof(prevJitter));
        std::memcpy(currProjF,  reinterpret_cast<const void*>(currViewAddr + kOffRenderViewProjMatrix),   sizeof(currProjF));
        std::memcpy(prevProjF,  reinterpret_cast<const void*>(prevViewAddr + kOffRenderViewProjMatrix),   sizeof(prevProjF));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    // Build un-jittered projection matrices in double precision.
    // Verified from buildProjectionMatrix (0x1405A064D..0x1405A0797):
    //   m20_jittered = m20_unjittered + 2.0 * jitter.x
    //   m21_jittered = m21_unjittered + 2.0 * jitter.y
    double currProj[4][4]{};
    double prevProj[4][4]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            currProj[r][c] = static_cast<double>(currProjF[r * 4 + c]);
            prevProj[r][c] = static_cast<double>(prevProjF[r * 4 + c]);
        }
    }
    currProj[2][0] -= 2.0 * static_cast<double>(currJitter[0]);
    currProj[2][1] -= 2.0 * static_cast<double>(currJitter[1]);
    prevProj[2][0] -= 2.0 * static_cast<double>(prevJitter[0]);
    prevProj[2][1] -= 2.0 * static_cast<double>(prevJitter[1]);

    // Camera-relative world transforms (matches WorldRenderer 0x1406E1190..0x1406E14BA):
    //   currWorldRel = [curr.right, curr.up, curr.forward, (0, 0, 0, 1)]
    //   prevCamRel   = [prev.right, prev.up, prev.forward, (prev.trans - curr.trans, 1)]
    double currWorldRel[4][4] = {
        {currXf[0],  currXf[1],  currXf[2],  0.0},
        {currXf[4],  currXf[5],  currXf[6],  0.0},
        {currXf[8],  currXf[9],  currXf[10], 0.0},
        {0.0,        0.0,        0.0,        1.0},
    };
    double prevCamRel[4][4] = {
        {prevXf[0],  prevXf[1],  prevXf[2],  0.0},
        {prevXf[4],  prevXf[5],  prevXf[6],  0.0},
        {prevXf[8],  prevXf[9],  prevXf[10], 0.0},
        {static_cast<double>(prevXf[12]) - static_cast<double>(currXf[12]),
         static_cast<double>(prevXf[13]) - static_cast<double>(currXf[13]),
         static_cast<double>(prevXf[14]) - static_cast<double>(currXf[14]),
         1.0},
    };

    double invCurrProj[4][4]{};
    double prevViewRel[4][4]{};
    bool mathOk = InvertMat4d(currProj, invCurrProj) && InvertMat4d(prevCamRel, prevViewRel);

    double tmp1[4][4]{};
    double tmp2[4][4]{};
    double currToPrev[4][4]{};
    if (mathOk) {
        MulMat4d(invCurrProj, currWorldRel, tmp1);
        MulMat4d(tmp1, prevViewRel, tmp2);
        MulMat4d(tmp2, prevProj, currToPrev);
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                if (!std::isfinite(currToPrev[r][c])) {
                    mathOk = false;
                }
            }
        }
    }

    outFrame.valid        = true;
    outFrame.viewIndex    = viewIndex;
    outFrame.width        = width;
    outFrame.height       = height;
    outFrame.frameCount   = frameCount;
    outFrame.depthTexture = depthTex;
    // For RH DX11 standard Z [0,1]: proj[3][2] = near*far/(near-far) < 0.
    // For RH DX11 reversed Z [1,0]: proj[3][2] = near*far/(far-near) > 0.
    outFrame.reversedZ    = (currProj[3][2] > 0.0);

    bool isCut = (nativeCut != 0) || !mathOk;
    if (!mathOk) {
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                outFrame.currClipToPrevClip[r * 4 + c] = (r == c) ? 1.0f : 0.0f;
            }
        }
    } else {
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                outFrame.currClipToPrevClip[r * 4 + c] = static_cast<float>(currToPrev[r][c]);
            }
        }
    }

    AcquireSRWLockExclusive(&g_frameLock);
    const ViewContinuityState& prev = g_viewContinuity[viewIndex];
    const bool discontinuous =
        !prev.hasPrevFrame ||
        prev.lastWidth != width ||
        prev.lastHeight != height ||
        frameCount != (prev.lastFrameCount + 1U);

    outFrame.isCameraCut = isCut || discontinuous;
    g_pendingFrame       = outFrame;
    ReleaseSRWLockExclusive(&g_frameLock);
    return true;
}

void MidHook_CaptureSmaaT2xView(SafetyHookContext& ctx) {
    ActiveHookCallGuard activeGuard;
    PendingT2xFrame frame{};
    if (!ComputeReprojectionMatrixFromViewsSeh(ctx.rsi, ctx.r15, frame)) {
        AcquireSRWLockExclusive(&g_frameLock);
        g_pendingFrame.valid = false;
        ReleaseSRWLockExclusive(&g_frameLock);
    }
}

void ReleaseD3DResourcesLocked() noexcept {
    if (g_cb1) {
        g_cb1->Release();
        g_cb1 = nullptr;
    }
    if (g_customPS) {
        g_customPS->Release();
        g_customPS = nullptr;
    }
    g_cachedDevice = nullptr;
}

bool EnsureD3DResourcesLocked(ID3D11Device* device, bool& outDeviceChanged) noexcept {
    outDeviceChanged = false;
    if (!device) {
        return false;
    }
    if (g_cachedDevice == device && g_customPS && g_cb1) {
        return true;
    }
    if (g_shaderCompileFailed && g_cachedDevice == device) {
        return false;
    }

    outDeviceChanged = (g_cachedDevice != device);
    ReleaseD3DResourcesLocked();
    g_cachedDevice = device;
    g_shaderCompileFailed = false;

    if (!g_d3dCompilerModule) {
        g_d3dCompilerModule = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!g_d3dCompilerModule) {
            log::Error("SmaaT2xFix: failed to load d3dcompiler_47.dll (err=%lu).", GetLastError());
            g_shaderCompileFailed = true;
            return false;
        }
    }

    const auto fnCompile = reinterpret_cast<FnD3DCompile>(
        GetProcAddress(g_d3dCompilerModule, "D3DCompile"));
    if (!fnCompile) {
        log::Error("SmaaT2xFix: D3DCompile export not found in d3dcompiler_47.dll.");
        g_shaderCompileFailed = true;
        return false;
    }

    ID3DBlob* bytecode = nullptr;
    ID3DBlob* errors   = nullptr;
    // D3DCOMPILE_OPTIMIZATION_LEVEL3 = (1 << 15)
    const HRESULT hrCompile = fnCompile(
        kSmaaT2xReprojectionHlsl,
        sizeof(kSmaaT2xReprojectionHlsl) - 1,
        "SmaaT2xReprojection.hlsl",
        nullptr,
        nullptr,
        "main",
        "ps_5_0",
        (1u << 15),
        0,
        &bytecode,
        &errors);

    if (FAILED(hrCompile) || !bytecode) {
        const char* errText = (errors && errors->GetBufferPointer())
                                  ? static_cast<const char*>(errors->GetBufferPointer())
                                  : "(no compiler message)";
        log::Error("SmaaT2xFix: HLSL compile failed (hr=0x%08lX): %s",
                   static_cast<unsigned long>(hrCompile), errText);
        if (errors) {
            errors->Release();
        }
        if (bytecode) {
            bytecode->Release();
        }
        g_shaderCompileFailed = true;
        return false;
    }
    if (errors) {
        errors->Release();
        errors = nullptr;
    }

    const HRESULT hrPS = device->CreatePixelShader(
        bytecode->GetBufferPointer(),
        bytecode->GetBufferSize(),
        nullptr,
        &g_customPS);
    bytecode->Release();
    if (FAILED(hrPS) || !g_customPS) {
        log::Error("SmaaT2xFix: CreatePixelShader failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrPS));
        ReleaseD3DResourcesLocked();
        g_cachedDevice = device;
        g_shaderCompileFailed = true;
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth      = sizeof(SmaaT2xConstantBuffer);
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    const HRESULT hrCB = device->CreateBuffer(&cbDesc, nullptr, &g_cb1);
    if (FAILED(hrCB) || !g_cb1) {
        log::Error("SmaaT2xFix: CreateBuffer(cb1) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrCB));
        ReleaseD3DResourcesLocked();
        g_cachedDevice = device;
        g_shaderCompileFailed = true;
        return false;
    }

    log::Info("SmaaT2xFix: compiled custom FP32 depth-reprojection + YCoCg 3x3 clamp ps_5_0 shader.");
    return true;
}

bool ExecuteCustomTemporalReprojectionSeh(
    void* ppDrawCtx,
    void* currTex,
    void* prevTex,
    const PendingT2xFrame& frame,
    bool& outEffectiveCameraCut) noexcept {
    outEffectiveCameraCut = true;
    if (!ppDrawCtx || !currTex || !prevTex || !frame.depthTexture) {
        return false;
    }

    uintptr_t renderCtxAddr = 0;
    uintptr_t renderCtxVft  = 0;
    ID3D11DeviceContext* d3dCtx = nullptr;
    float rcpFrameVec[4]{};

    __try {
        const auto ppAddr = reinterpret_cast<uintptr_t>(ppDrawCtx);
        std::memcpy(rcpFrameVec, reinterpret_cast<const void*>(ppAddr + kOffPpDrawCtxRcpFrame), sizeof(rcpFrameVec));
        renderCtxAddr = *reinterpret_cast<const uintptr_t*>(ppAddr + kOffPpDrawCtxRenderContext);
        if (!IsPlausiblePtr(renderCtxAddr)) {
            return false;
        }
        renderCtxVft = *reinterpret_cast<const uintptr_t*>(renderCtxAddr);
        if (!mem::IsRangeWithin(renderCtxVft, 0x1D0ULL, kRdataStart, kRdataEnd)) {
            return false;
        }
        d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3D11Context);
        if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return false;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        return false;
    }

    ID3D11PixelShader* psLocal = nullptr;
    ID3D11Buffer* cbLocal      = nullptr;
    bool deviceChanged         = false;
    AcquireSRWLockExclusive(&g_d3dLock);
    const bool ready = EnsureD3DResourcesLocked(d3dDev, deviceChanged);
    if (ready) {
        psLocal = g_customPS;
        cbLocal = g_cb1;
        psLocal->AddRef();
        cbLocal->AddRef();
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    d3dDev->Release();

    if (deviceChanged) {
        AcquireSRWLockExclusive(&g_frameLock);
        for (auto& slot : g_viewContinuity) {
            slot = ViewContinuityState{};
        }
        ReleaseSRWLockExclusive(&g_frameLock);
    }

    if (!ready || !psLocal || !cbLocal) {
        if (psLocal) psLocal->Release();
        if (cbLocal) cbLocal->Release();
        return false;
    }

    bool ok = false;
    bool boundDepthTex = false;
    bool swappedPsAndCb1 = false;
    FnCtxSetTexture fnSetTexCleanup = nullptr;
    uint32_t paramMainTex4Cleanup = 0;
    FrostbiteSamplerDesc linearClamp{};

    __try {
        auto* renderCtx = reinterpret_cast<void*>(renderCtxAddr);
        const auto fnSetProg    = *reinterpret_cast<const FnCtxSetShaderProgram*>(renderCtxVft + 0x0F8ULL);
        const auto fnSetBlend   = *reinterpret_cast<const FnCtxSetBlendState*>(renderCtxVft + 0x128ULL);
        const auto fnSetDs      = *reinterpret_cast<const FnCtxSetDepthStencil*>(renderCtxVft + 0x130ULL);
        const auto fnSetVsVec   = *reinterpret_cast<const FnCtxSetVecParam*>(renderCtxVft + 0x180ULL);
        const auto fnSetTex     = *reinterpret_cast<const FnCtxSetTexture*>(renderCtxVft + 0x1A0ULL);

        const uint32_t paramMainTex  = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture);
        const uint32_t paramMainTex2 = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture2);
        const uint32_t paramMainTex4 = *reinterpret_cast<const uint32_t*>(kGlobalParamMainTexture4);
        const uint32_t paramRcpFrame = *reinterpret_cast<const uint32_t*>(kGlobalParamRcpFrame);

        fnSetTexCleanup = fnSetTex;
        paramMainTex4Cleanup = paramMainTex4;

        // 1. Bind Frostbite's ShaderProgram 0x6A (SMAATemporalReprojection, permutation 1 = reprojection)
        //    so Frostbite sets up VS, input layout, RS/BS/DS, and reflection for t0, t1, t3, s0, cb0.
        uint32_t permFlags[4] = {1u, 0u, 0u, 0u};
        fnSetProg(renderCtx, 0x6Au, permFlags);
        fnSetBlend(renderCtx, 0u);
        fnSetDs(renderCtx, kDepthStencilDisabledDesc);

        fnSetTex(renderCtx, paramMainTex,  currTex,            &linearClamp); // t0 + s0
        fnSetTex(renderCtx, paramMainTex2, prevTex,            &linearClamp); // t1
        fnSetTex(renderCtx, paramMainTex4, frame.depthTexture, &linearClamp); // t3 (1x depth texture)
        boundDepthTex = true;
        fnSetVsVec(renderCtx, paramRcpFrame, rcpFrameVec);

        // 2. Upload per-frame FP32 reprojection constants into cb1.
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(d3dCtx->Map(cbLocal, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            SmaaT2xConstantBuffer cb{};
            std::memcpy(cb.currClipToPrevClip, frame.currClipToPrevClip, sizeof(cb.currClipToPrevClip));
            cb.rcpFrame[0]    = 1.0f / static_cast<float>(frame.width);
            cb.rcpFrame[1]    = 1.0f / static_cast<float>(frame.height);
            cb.frameSize[0]   = static_cast<float>(frame.width);
            cb.frameSize[1]   = static_cast<float>(frame.height);
            const bool effectiveCut = (frame.isCameraCut || deviceChanged);
            outEffectiveCameraCut = effectiveCut;
            cb.isCameraCut    = effectiveCut ? 1.0f : 0.0f;
            cb.reversedZ      = frame.reversedZ ? 1.0f : 0.0f;
            cb.maxBlendWeight = 0.50f;
            cb.reserved       = 0.0f;
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            d3dCtx->Unmap(cbLocal, 0);

            // 3. Swap PS to our custom ps_5_0 and bind cb1 (Frostbite's flushState at 0x1405EE0D0
            //    only touches cb0 and never overwrites PSSetShader or cb1).
            d3dCtx->PSSetShader(psLocal, nullptr, 0);
            swappedPsAndCb1 = true;
            d3dCtx->PSSetConstantBuffers(1, 1, &cbLocal);

            // 4. Submit fullscreen quad via Frostbite's native PostProcessSystem::drawQuad.
            reinterpret_cast<FnPostProcessDrawQuad>(kAddrPostProcessDrawQuad)(ppDrawCtx);

            // 5. Cleanly unbind depth SRV (t3) FIRST while [renderCtx + kOffDx11CtxCachedPS]
            //    still points to ShaderProgram 0x6A's Dx11PixelShader (setTexture dereferences
            //    [rcx + 0x1D00] without a null check), then unbind cb1 + D3D11 PS and invalidate
            //    Frostbite's cached PS pointer so the next pass re-binds its own shader cleanly.
            fnSetTex(renderCtx, paramMainTex4, nullptr, &linearClamp);
            ID3D11ShaderResourceView* nullSrv = nullptr;
            d3dCtx->PSSetShaderResources(3, 1, &nullSrv);
            boundDepthTex = false;

            ID3D11Buffer* nullCb = nullptr;
            d3dCtx->PSSetConstantBuffers(1, 1, &nullCb);
            d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
            swappedPsAndCb1 = false;

            ok = true;
            if (!g_loggedFirstCustomDraw.exchange(true, std::memory_order_relaxed)) {
                log::Info("SmaaT2xFix: active on %ux%u (reversedZ=%d, cut=%d).",
                          frame.width, frame.height, frame.reversedZ ? 1 : 0, (frame.isCameraCut || deviceChanged) ? 1 : 0);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }

    // Ensure depth SRV (t3), cb1, D3D11 PS, and Frostbite's cached PS slot are restored even if
    // Map() failed or drawQuad() faulted inside the SEH block. Always unbind t3 BEFORE zeroing
    // kOffDx11CtxCachedPS so Dx11RenderContext::setTexture never dereferences a null cached PS.
    if (boundDepthTex) {
        __try {
            if (fnSetTexCleanup &&
                *reinterpret_cast<void* const*>(renderCtxAddr + kOffDx11CtxCachedPS) != nullptr) {
                fnSetTexCleanup(reinterpret_cast<void*>(renderCtxAddr),
                                paramMainTex4Cleanup,
                                nullptr,
                                &linearClamp);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        __try {
            ID3D11ShaderResourceView* nullSrv = nullptr;
            d3dCtx->PSSetShaderResources(3, 1, &nullSrv);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPsAndCb1) {
        __try {
            ID3D11Buffer* nullCb = nullptr;
            d3dCtx->PSSetConstantBuffers(1, 1, &nullCb);
            d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    psLocal->Release();
    cbLocal->Release();
    return ok;
}

void __fastcall Hooked_DrawSmaaTemporalReprojection(
    void* ppDrawCtx,
    void* currTex,
    void* prevTex,
    void* velTex) {
    ActiveHookCallGuard activeGuard;
    const auto orig = g_origDrawSmaaTemporalReprojection;

    PendingT2xFrame frame{};
    AcquireSRWLockExclusive(&g_frameLock);
    frame = g_pendingFrame;
    g_pendingFrame.valid = false; // consume one-shot per drawView
    ReleaseSRWLockExclusive(&g_frameLock);

    bool effectiveCameraCut = true;
    if (frame.valid && ExecuteCustomTemporalReprojectionSeh(ppDrawCtx, currTex, prevTex, frame, effectiveCameraCut)) {
        const uint32_t slot = (frame.viewIndex < kMaxViewContinuitySlots) ? frame.viewIndex : 0U;
        AcquireSRWLockExclusive(&g_frameLock);
        g_viewContinuity[slot].lastWidth        = frame.width;
        g_viewContinuity[slot].lastHeight       = frame.height;
        g_viewContinuity[slot].lastFrameCount   = frame.frameCount;
        g_viewContinuity[slot].lastWasCameraCut = effectiveCameraCut;
        g_viewContinuity[slot].hasPrevFrame     = true;
        ReleaseSRWLockExclusive(&g_frameLock);
        return;
    }

    if (orig) {
        orig(ppDrawCtx, currTex, prevTex, velTex);
    }
}

} // namespace

void InstallSmaaT2xFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verify WorldRenderer::drawView SMAA T2x branch bytes at 0x1406E245D..0x1406E2475 (24 bytes):
    static constexpr uint8_t kSigWorldRendererSmaaT2x[24] = {
        0x83, 0xBA, 0x44, 0x02, 0x00, 0x00, 0x05, // cmp dword ptr [rdx+0x244], 5
        0x0F, 0x85, 0xC6, 0x00, 0x00, 0x00,       // jne 0x1406e2530
        0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax, 1
        0x89, 0x85, 0x30, 0x10, 0x00, 0x00,       // mov [rbp+0x1030], eax
    };
    if (!mem::IsMemoryReadable(kAddrWorldRendererSmaaT2xCheck, sizeof(kSigWorldRendererSmaaT2x)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrWorldRendererSmaaT2xCheck),
                    kSigWorldRendererSmaaT2x,
                    sizeof(kSigWorldRendererSmaaT2x)) != 0) {
        log::Warn("SmaaT2xFix: WorldRenderer::drawView signature mismatch at 0x%llX; skipping.",
                  static_cast<unsigned long long>(kAddrWorldRendererSmaaT2xCheck));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verify PostProcessSystem::drawSmaaTemporalReprojection .pdata bounds + 24-byte prologue:
    static constexpr uint8_t kSigDrawSmaaTemporal[24] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, // mov [rsp+0x08], rbx
        0x48, 0x89, 0x74, 0x24, 0x10, // mov [rsp+0x10], rsi
        0x48, 0x89, 0x7C, 0x24, 0x18, // mov [rsp+0x18], rdi
        0x55,                         // push rbp
        0x41, 0x56,                   // push r14
        0x41, 0x57,                   // push r15
        0x48, 0x8B, 0xEC,             // mov rbp, rsp
        0x48,                         // sub rsp, 0x80 (prefix)
    };
    if (!VerifyPdataFunctionBounds(kAddrDrawSmaaTemporalReprojection, kAddrDrawSmaaTemporalReprojection + 0x170ULL) ||
        !mem::IsMemoryReadable(kAddrDrawSmaaTemporalReprojection, sizeof(kSigDrawSmaaTemporal)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrDrawSmaaTemporalReprojection),
                    kSigDrawSmaaTemporal,
                    sizeof(kSigDrawSmaaTemporal)) != 0) {
        log::Warn("SmaaT2xFix: drawSmaaTemporalReprojection .pdata/prologue mismatch at 0x%llX; skipping.",
                  static_cast<unsigned long long>(kAddrDrawSmaaTemporalReprojection));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verify RenderView::updateMatrices (0x1405B22C0) prologue before allowing dirty-bit flush calls:
    static constexpr uint8_t kSigRenderViewUpdateMatrices[16] = {
        0x48, 0x8B, 0xC4,                   // mov rax, rsp
        0x53,                               // push rbx
        0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, // sub rsp, 0x130
        0x0F, 0x29, 0x70, 0xE8,             // movaps [rax-0x18], xmm6
        0x0F,                               // movaps [rax-0x28], xmm7 (prefix)
    };
    g_canCallUpdateMatrices =
        VerifyPdataFunctionBounds(kAddrRenderViewUpdateMatrices, kAddrRenderViewUpdateMatrices + 0x200ULL) &&
        mem::IsMemoryReadable(kAddrRenderViewUpdateMatrices, sizeof(kSigRenderViewUpdateMatrices)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrRenderViewUpdateMatrices),
                    kSigRenderViewUpdateMatrices,
                    sizeof(kSigRenderViewUpdateMatrices)) == 0;

    auto midRes = safetyhook::MidHook::create(
        reinterpret_cast<void*>(kAddrWorldRendererSmaaT2xHook),
        &MidHook_CaptureSmaaT2xView);
    if (!midRes) {
        log::Error("SmaaT2xFix: failed to install mid-hook at 0x%llX.",
                   static_cast<unsigned long long>(kAddrWorldRendererSmaaT2xHook));
        g_installed.store(false, std::memory_order_release);
        return;
    }
    g_midHookCaptureSmaaT2x = std::move(*midRes);

    const MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        g_midHookCaptureSmaaT2x->reset();
        g_installed.store(false, std::memory_order_release);
        log::Error("SmaaT2xFix: MH_Initialize failed (%d).", static_cast<int>(mhInit));
        return;
    }

    auto* drawSmaaTarget = reinterpret_cast<LPVOID>(kAddrDrawSmaaTemporalReprojection);
    if (MH_CreateHook(
            drawSmaaTarget,
            reinterpret_cast<LPVOID>(&Hooked_DrawSmaaTemporalReprojection),
            reinterpret_cast<LPVOID*>(&g_origDrawSmaaTemporalReprojection)) != MH_OK ||
        MH_EnableHook(drawSmaaTarget) != MH_OK) {
        MH_RemoveHook(drawSmaaTarget);
        g_origDrawSmaaTemporalReprojection = nullptr;
        g_midHookCaptureSmaaT2x->reset();
        g_installed.store(false, std::memory_order_release);
        log::Error("SmaaT2xFix: failed to hook drawSmaaTemporalReprojection at 0x%llX.",
                   static_cast<unsigned long long>(kAddrDrawSmaaTemporalReprojection));
        return;
    }

    log::Info("SmaaT2xFix: armed view-capture mid-hook @ 0x%llX and temporal reprojection hook @ 0x%llX.",
              static_cast<unsigned long long>(kAddrWorldRendererSmaaT2xHook),
              static_cast<unsigned long long>(kAddrDrawSmaaTemporalReprojection));
}

SmaaT2xViewStatus GetSmaaT2xLastViewStatus(uint32_t viewIndex) noexcept {
    SmaaT2xViewStatus out{};
    if (viewIndex >= kMaxViewContinuitySlots) {
        return out;
    }

    AcquireSRWLockShared(&g_frameLock);
    const ViewContinuityState& slot = g_viewContinuity[viewIndex];
    out.width        = slot.lastWidth;
    out.height       = slot.lastHeight;
    out.frameCount   = slot.lastFrameCount;
    out.wasCameraCut = slot.hasPrevFrame ? slot.lastWasCameraCut : true;
    out.active       = slot.hasPrevFrame;
    ReleaseSRWLockShared(&g_frameLock);
    return out;
}

void ShutdownSmaaT2xFix() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    auto* target = reinterpret_cast<LPVOID>(kAddrDrawSmaaTemporalReprojection);
    if (g_origDrawSmaaTemporalReprojection) {
        MH_DisableHook(target);
    }
    g_midHookCaptureSmaaT2x->reset();

    for (int i = 0; i < 100 && g_activeHookCalls.load(std::memory_order_acquire) != 0U; ++i) {
        Sleep(1);
    }

    if (g_origDrawSmaaTemporalReprojection &&
        g_activeHookCalls.load(std::memory_order_acquire) == 0U) {
        MH_RemoveHook(target);
        g_origDrawSmaaTemporalReprojection = nullptr;
    }

    AcquireSRWLockExclusive(&g_frameLock);
    g_pendingFrame = PendingT2xFrame{};
    for (auto& slot : g_viewContinuity) {
        slot = ViewContinuityState{};
    }
    ReleaseSRWLockExclusive(&g_frameLock);

    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseD3DResourcesLocked();
    g_shaderCompileFailed = false;
    // Never call FreeLibrary(g_d3dCompilerModule) here: ShutdownSmaaT2xFix may run from
    // DllMain(DLL_PROCESS_DETACH) under the OS Loader Lock.
    ReleaseSRWLockExclusive(&g_d3dLock);

    g_loggedFirstCustomDraw.store(false, std::memory_order_relaxed);
}

} // namespace ru::display
