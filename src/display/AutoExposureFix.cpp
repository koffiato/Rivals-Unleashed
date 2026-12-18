// SPDX-License-Identifier: MIT
#include "display/AutoExposureFix.h"
#include "display/D3d11Helpers.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11_1.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

// WorldRenderer::drawView (.pdata 0x1406DF0C0..0x1406E2B9C)
// Call site immediately before PostProcessSystem::drawFinalPost (0x1406E1F79):
//   0x1406e1f68: lea r8, [rbp + 0xe0]            ; FinalPostParams* (+0x00 = PostProcessView*)
//   0x1406e1f6f: mov rdx, r14                    ; Dx11RenderContext*
//   0x1406e1f72: mov rcx, qword ptr [r15 + 0xa8] ; PostProcessSystem*
constexpr uintptr_t kAddrWorldRendererDrawViewStart       = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrWorldRendererDrawViewEnd         = 0x1406E2B9CULL;
constexpr uintptr_t kAddrDrawViewBeforeFinalPostSite      = 0x1406E1F68ULL;

// PostProcessSystem::drawFinalPost (.pdata 0x1405C38C0..0x1405C5513)
//   0x1405c3d64: start of ForceExposure check / drawAutoExposure / readback / adaptation block
//   0x1405c402b: resume after exposure adaptation (live-outs: xmm8=m_exposure, r14=0, rsi=gpps)
//   0x1405c4a12: unconditional copyTexture(m_luminanceTarget -> m_exposureStagingTex[idx])
//   0x1405c4a3c: resume after staging copy (live-out: r12=[rbp-0x80]=Dx11RenderContext*)
constexpr uintptr_t kAddrDrawFinalPostStart               = 0x1405C38C0ULL;
constexpr uintptr_t kAddrDrawFinalPostEnd                 = 0x1405C5513ULL;
constexpr uintptr_t kAddrDrawFinalPostAeSite              = 0x1405C3D64ULL;
constexpr uintptr_t kAddrDrawFinalPostAeResume            = 0x1405C402BULL;
constexpr uintptr_t kAddrDrawFinalPostStagingCopySite     = 0x1405C4A12ULL;
constexpr uintptr_t kAddrDrawFinalPostStagingCopyResume   = 0x1405C4A3CULL;

// Dx11RenderDevice::tryMap (.pdata 0x1405F7B40..0x1405F7B65) — RHI-10:
// Vanilla tests `cmp eax, DXGI_ERROR_WAS_STILL_DRAWING; setne al`, returning true with
// outLock->pData == nullptr on non-WAS_STILL_DRAWING failures (e.g. DEVICE_REMOVED / OOM).
constexpr uintptr_t kAddrDx11TryMapStart                  = 0x1405F7B40ULL;
constexpr uintptr_t kAddrDx11TryMapEnd                    = 0x1405F7B65ULL;

// Verified struct offsets:
constexpr uintptr_t kOffWorldRendererFrameCount           = 0x0200ULL; // uint32_t frameCount
constexpr uintptr_t kOffViewCurrRenderView                = 0x05D0ULL; // RenderView currView (+0x20 fwd, +0x30 pos)
constexpr uintptr_t kOffViewIsCameraCut                   = 0x1810ULL; // uint8_t isCameraCut

constexpr uintptr_t kOffPpSystemSettings                  = 0x0008ULL; // GlobalPostProcessSettings*
constexpr uintptr_t kOffDx11CtxD3dContext                 = 0x0018ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11TextureSrv                    = 0x00B0ULL; // ID3D11ShaderResourceView*

constexpr uintptr_t kOffFinalPostView                     = 0x0000ULL; // PostProcessView*
constexpr uintptr_t kOffFinalPostHdrScale                 = 0x0020ULL; // float hdrScale
constexpr uintptr_t kOffFinalPostAutoExposureArea         = 0x0028ULL; // float autoExposureArea
constexpr uintptr_t kOffFinalPostSrcHdrTex                = 0x0030ULL; // Dx11Texture*
constexpr uintptr_t kOffFinalPostTonemapState             = 0x0060ULL; // TonemapComponentState*

constexpr uintptr_t kOffTonemapMiddleGray                 = 0x0018ULL; // float
constexpr uintptr_t kOffTonemapMinExposure                = 0x001CULL; // float
constexpr uintptr_t kOffTonemapMaxExposure                = 0x0020ULL; // float
constexpr uintptr_t kOffTonemapAdjustTime                 = 0x0024ULL; // float

constexpr uintptr_t kOffGppsForceMiddleGray               = 0x008CULL; // float (> 0 overrides MiddleGray)
constexpr uintptr_t kOffGppsForceExposure                 = 0x00ACULL; // float (!= -1.0f forces exposure)
constexpr uintptr_t kOffGppsExposureClampEnable           = 0x01E5ULL; // uint8_t
constexpr uintptr_t kOffGppsDirectExposureEnable          = 0x01E6ULL; // uint8_t
constexpr uintptr_t kOffGppsDownsampleLogAvgEnable        = 0x01EFULL; // uint8_t

constexpr uintptr_t kOffPpViewExposure                    = 0x1050ULL; // float m_exposure
constexpr uintptr_t kOffPpViewRawExposure                 = 0x1054ULL; // float m_rawExposure
constexpr uintptr_t kOffPpViewResetExposure               = 0x1058ULL; // uint8_t m_resetExposure
constexpr uintptr_t kOffPpViewAccumDt                     = 0x105CULL; // float m_accumDt
constexpr uintptr_t kOffPpViewAccumRealDt                 = 0x1060ULL; // float m_accumRealDt

// Fixed 16x16 = 256 threadgroup grid for Pass 1 (256 threads/group -> 65,536 coalesced threads).
// Every pixel in [rectMin, rectMax) is visited exactly once regardless of resolution.
constexpr uint32_t kGridDimX       = 16u;
constexpr uint32_t kGridDimY       = 16u;
constexpr uint32_t kPartialCount   = kGridDimX * kGridDimY; // 256
constexpr uint32_t kStagingRingLen = 4u;
constexpr size_t   kMaxTrackedViews = 8u;

// Camera-cut detection thresholds (CAM-02):
// At 500 km/h (139 m/s), a 100 ms stutter moves ~13.9 m, so >25 m unambiguously signals a
// teleport / respawn / hideout transition, while >12 m combined with >60 deg view flip catches
// cinematic / crash / bust cuts without false-triggering during normal driving or look-behind.
constexpr float kCameraCutDistSqHard      = 25.0f * 25.0f;
constexpr float kCameraCutDistSqWithRot   = 12.0f * 12.0f;
constexpr float kCameraCutFwdDotThreshold = 0.5f;

// ============================================================================
// Constant Buffer & Full-Coverage FP32 Compute Shaders
// ============================================================================

struct alignas(16) AutoExposureCB {
    uint32_t rectMinX = 0u;
    uint32_t rectMinY = 0u;
    uint32_t rectMaxX = 1u;
    uint32_t rectMaxY = 1u;

    float    lumaWeightsScaled[3]{ 0.2126f, 0.7152f, 0.0722f };
    uint32_t useLogAverage = 1u;

    uint32_t partialCount = kPartialCount;
    uint32_t pad[3]{};
};
static_assert(sizeof(AutoExposureCB) == 48, "AutoExposureCB size mismatch");

struct StagingResult {
    float meanValue;
    float validCount;
    float useLogAverage;
    float pad;
};
static_assert(sizeof(StagingResult) == 16, "StagingResult size mismatch");

constexpr char kAutoExposureReduce1Hlsl[] = R"HLSL(
// Pass 1: Full-coverage 16x16 strided FP32 luminance reduction (Rec.709).
// Visits 100% of pixels inside [gRectMin, gRectMax) with warp-coalesced loads,
// guarding against NaN/Inf/negative HDR values before log(lum + 1e-5).

Texture2D<float4>          gHdrTex     : register(t0);
RWStructuredBuffer<float2> gPartialOut : register(u0);

cbuffer AutoExposureParams : register(b0)
{
    uint   gRectMinX;
    uint   gRectMinY;
    uint   gRectMaxX;
    uint   gRectMaxY;

    float3 gLumaWeightsScaled;
    uint   gUseLogAverage;

    uint   gPartialCount;
    uint3  gPad;
};

groupshared float gsSum[256];
groupshared float gsCount[256];

bool IsFiniteF32(float x)
{
    return (asuint(x) & 0x7F800000u) != 0x7F800000u;
}

[numthreads(16, 16, 1)]
void CS_LogLumaReduce1(
    uint3 gid  : SV_GroupID,
    uint3 gtid : SV_GroupThreadID,
    uint  gidx : SV_GroupIndex)
{
    float localSum   = 0.0f;
    float localCount = 0.0f;

    const uint startX = gRectMinX + gid.x * 16u + gtid.x;
    const uint startY = gRectMinY + gid.y * 16u + gtid.y;

    for (uint y = startY; y < gRectMaxY; y += 256u)
    {
        for (uint x = startX; x < gRectMaxX; x += 256u)
        {
            float3 rgb = gHdrTex.Load(int3(x, y, 0)).rgb;
            if (IsFiniteF32(rgb.r) && IsFiniteF32(rgb.g) && IsFiniteF32(rgb.b))
            {
                rgb = max(rgb, 0.0f);
                float lum = dot(rgb, gLumaWeightsScaled);
                if (IsFiniteF32(lum))
                {
                    localSum   += (gUseLogAverage != 0u) ? log(lum + 1e-5f) : lum;
                    localCount += 1.0f;
                }
            }
        }
    }

    gsSum[gidx]   = localSum;
    gsCount[gidx] = localCount;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 128u; stride > 0u; stride >>= 1u)
    {
        if (gidx < stride)
        {
            gsSum[gidx]   += gsSum[gidx + stride];
            gsCount[gidx] += gsCount[gidx + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (gidx == 0u)
    {
        gPartialOut[gid.y * 16u + gid.x] = float2(gsSum[0], gsCount[0]);
    }
}
)HLSL";

constexpr char kAutoExposureReduce2Hlsl[] = R"HLSL(
// Pass 2: Reduces the 256 partial group sums into a single 16-byte FP32 result.

StructuredBuffer<float2>   gPartialIn : register(t0);
RWStructuredBuffer<float4> gFinalOut  : register(u0);

cbuffer AutoExposureParams : register(b0)
{
    uint   gRectMinX;
    uint   gRectMinY;
    uint   gRectMaxX;
    uint   gRectMaxY;

    float3 gLumaWeightsScaled;
    uint   gUseLogAverage;

    uint   gPartialCount;
    uint3  gPad;
};

groupshared float gsSum[256];
groupshared float gsCount[256];

bool IsFiniteF32(float x)
{
    return (asuint(x) & 0x7F800000u) != 0x7F800000u;
}

[numthreads(256, 1, 1)]
void CS_LogLumaReduce2(uint gidx : SV_GroupIndex)
{
    float2 p = (gidx < gPartialCount) ? gPartialIn[gidx] : float2(0.0f, 0.0f);
    gsSum[gidx]   = IsFiniteF32(p.x) ? p.x : 0.0f;
    gsCount[gidx] = IsFiniteF32(p.y) ? p.y : 0.0f;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 128u; stride > 0u; stride >>= 1u)
    {
        if (gidx < stride)
        {
            gsSum[gidx]   += gsSum[gidx + stride];
            gsCount[gidx] += gsCount[gidx + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (gidx == 0u)
    {
        float totalCount = gsCount[0];
        float meanVal    = (totalCount > 0.5f) ? (gsSum[0] / totalCount) : 0.0f;
        gFinalOut[0]     = float4(meanVal, totalCount, (float)gUseLogAverage, 0.0f);
    }
}
)HLSL";

// ============================================================================
// GPU & Per-View State (Zero thread_local, Zero Dynamic Global Destructors)
// ============================================================================

struct StagingSlot {
    ID3D11Buffer* buf          = nullptr;
    uint64_t      submittedGen = 0ULL;
};

struct ViewAeState {
    uintptr_t   ppViewAddr        = 0ULL;
    uint64_t    lastTouchSeq      = 0ULL;

    // Camera-cut tracking updated from WorldRenderer::drawView:
    bool        hasCameraHistory  = false;
    uint32_t    lastFrameCount    = 0u;
    float       lastCamPos[3]{};
    float       lastCamFwd[3]{};
    bool        pendingCameraCut  = false;

    // Exposure ring & state machine:
    uint64_t    currentGen        = 0ULL;
    uint64_t    minValidGen       = 1ULL;
    uint64_t    lastConsumedGen   = 0ULL;
    uint32_t    nextWriteSlot     = 0u;
    bool        pendingSnap       = false;
    bool        wasForced         = false;
    StagingSlot ring[kStagingRingLen]{};
};

struct GpuAeResources {
    ID3D11Device*              device         = nullptr;
    ID3D11ComputeShader*       csReduce1      = nullptr;
    ID3D11ComputeShader*       csReduce2      = nullptr;
    ID3D11Buffer*              cbParams       = nullptr;
    ID3D11Buffer*              partialBuf     = nullptr;
    ID3D11ShaderResourceView*  partialSrv     = nullptr;
    ID3D11UnorderedAccessView* partialUav     = nullptr;
    ID3D11Buffer*              finalBuf       = nullptr;
    ID3D11UnorderedAccessView* finalUav       = nullptr;
    bool                       compileFailed  = false;
};

SRWLOCK g_stateLock = SRWLOCK_INIT;
GpuAeResources g_gpu{};
ViewAeState g_views[kMaxTrackedViews]{};
uint64_t g_touchSeq = 0ULL;

std::atomic<bool>      g_installed{ false };
std::atomic<uint32_t>  g_activeCalls{ 0u };
std::atomic<uintptr_t> g_customHandledView{ 0ULL };
std::atomic<bool>      g_loggedFirstActive{ false };
std::atomic<bool>      g_loggedTryMapNullGuard{ false };

ru::NoDestruct<SafetyHookMid>    g_drawViewCutHook{};
ru::NoDestruct<SafetyHookMid>    g_drawFinalPostAeHook{};
ru::NoDestruct<SafetyHookMid>    g_drawFinalPostStagingHook{};
ru::NoDestruct<SafetyHookInline> g_tryMapHook{};

void ReleaseViewRingsLocked() noexcept {
    for (auto& v : g_views) {
        for (auto& slot : v.ring) {
            SafeRelease(slot.buf);
            slot.submittedGen = 0ULL;
        }
        v.currentGen      = 0ULL;
        v.minValidGen     = 1ULL;
        v.lastConsumedGen = 0ULL;
        v.nextWriteSlot   = 0u;
        v.pendingSnap     = false;
        v.wasForced       = false;
    }
}

void ReleaseGpuResourcesLocked() noexcept {
    ReleaseViewRingsLocked();
    SafeRelease(g_gpu.finalUav);
    SafeRelease(g_gpu.finalBuf);
    SafeRelease(g_gpu.partialUav);
    SafeRelease(g_gpu.partialSrv);
    SafeRelease(g_gpu.partialBuf);
    SafeRelease(g_gpu.cbParams);
    SafeRelease(g_gpu.csReduce2);
    SafeRelease(g_gpu.csReduce1);
    SafeRelease(g_gpu.device);
    g_gpu.compileFailed = false;
}

ViewAeState* GetOrCreateViewLocked(uintptr_t ppViewAddr) noexcept {
    if (ppViewAddr == 0ULL) {
        return nullptr;
    }
    const uint64_t seq = ++g_touchSeq;
    ViewAeState* freeSlot = nullptr;
    ViewAeState* lruSlot  = &g_views[0];
    for (auto& v : g_views) {
        if (v.ppViewAddr == ppViewAddr) {
            v.lastTouchSeq = seq;
            return &v;
        }
        if (v.ppViewAddr == 0ULL && freeSlot == nullptr) {
            freeSlot = &v;
        }
        if (v.lastTouchSeq < lruSlot->lastTouchSeq) {
            lruSlot = &v;
        }
    }

    ViewAeState* chosen = (freeSlot != nullptr) ? freeSlot : lruSlot;
    for (auto& slot : chosen->ring) {
        slot.submittedGen = 0ULL;
    }
    chosen->ppViewAddr       = ppViewAddr;
    chosen->lastTouchSeq     = seq;
    chosen->hasCameraHistory = false;
    chosen->lastFrameCount   = 0u;
    chosen->lastCamPos[0]    = 0.0f;
    chosen->lastCamPos[1]    = 0.0f;
    chosen->lastCamPos[2]    = 0.0f;
    chosen->lastCamFwd[0]    = 0.0f;
    chosen->lastCamFwd[1]    = 0.0f;
    chosen->lastCamFwd[2]    = 1.0f;
    chosen->pendingCameraCut = false;
    chosen->currentGen       = 0ULL;
    chosen->minValidGen      = 1ULL;
    chosen->lastConsumedGen  = 0ULL;
    chosen->nextWriteSlot    = 0u;
    chosen->pendingSnap      = true;
    chosen->wasForced        = false;
    return chosen;
}

bool EnsureStagingRingLocked(ID3D11Device* dev, ViewAeState& st) noexcept {
    for (uint32_t i = 0u; i < kStagingRingLen; ++i) {
        if (st.ring[i].buf != nullptr) {
            continue;
        }
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth      = sizeof(StagingResult);
        desc.Usage          = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateBuffer(&desc, nullptr, &st.ring[i].buf)) || st.ring[i].buf == nullptr) {
            return false;
        }
        st.ring[i].submittedGen = 0ULL;
    }
    return true;
}

bool EnsureGpuResourcesLocked(ID3D11Device* dev) noexcept {
    if (dev == nullptr) {
        return false;
    }
    if (g_gpu.device == dev && g_gpu.csReduce1 != nullptr && g_gpu.csReduce2 != nullptr) {
        return true;
    }
    if (g_gpu.device == dev && g_gpu.compileFailed) {
        return false;
    }

    ReleaseGpuResourcesLocked();

    ID3DBlob* cs1Blob = nullptr;
    ID3DBlob* cs2Blob = nullptr;
    if (!CompileHlslShader("AutoExposureFix", kAutoExposureReduce1Hlsl, std::strlen(kAutoExposureReduce1Hlsl), "AutoExposureReduce1.hlsl", "CS_LogLumaReduce1", "cs_5_0", cs1Blob) ||
        !CompileHlslShader("AutoExposureFix", kAutoExposureReduce2Hlsl, std::strlen(kAutoExposureReduce2Hlsl), "AutoExposureReduce2.hlsl", "CS_LogLumaReduce2", "cs_5_0", cs2Blob)) {
        SafeRelease(cs1Blob);
        SafeRelease(cs2Blob);
        dev->AddRef();
        g_gpu.device        = dev;
        g_gpu.compileFailed = true;
        return false;
    }

    HRESULT hr1 = dev->CreateComputeShader(cs1Blob->GetBufferPointer(), cs1Blob->GetBufferSize(), nullptr, &g_gpu.csReduce1);
    HRESULT hr2 = dev->CreateComputeShader(cs2Blob->GetBufferPointer(), cs2Blob->GetBufferSize(), nullptr, &g_gpu.csReduce2);
    SafeRelease(cs1Blob);
    SafeRelease(cs2Blob);
    if (FAILED(hr1) || FAILED(hr2) || !g_gpu.csReduce1 || !g_gpu.csReduce2) {
        ReleaseGpuResourcesLocked();
        dev->AddRef();
        g_gpu.device        = dev;
        g_gpu.compileFailed = true;
        ru::log::Warn("AutoExposureFix: CreateComputeShader failed (hr1=0x%08lX, hr2=0x%08lX).",
                      static_cast<unsigned long>(hr1), static_cast<unsigned long>(hr2));
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth      = sizeof(AutoExposureCB);
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&cbDesc, nullptr, &g_gpu.cbParams)) || !g_gpu.cbParams) {
        ReleaseGpuResourcesLocked();
        return false;
    }

    D3D11_BUFFER_DESC partialDesc{};
    partialDesc.ByteWidth           = kPartialCount * sizeof(float) * 2u;
    partialDesc.Usage               = D3D11_USAGE_DEFAULT;
    partialDesc.BindFlags           = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    partialDesc.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    partialDesc.StructureByteStride = sizeof(float) * 2u;
    if (FAILED(dev->CreateBuffer(&partialDesc, nullptr, &g_gpu.partialBuf)) || !g_gpu.partialBuf) {
        ReleaseGpuResourcesLocked();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format              = DXGI_FORMAT_UNKNOWN;
    srvDesc.ViewDimension       = D3D11_SRV_DIMENSION_BUFFER;
    srvDesc.Buffer.FirstElement = 0u;
    srvDesc.Buffer.NumElements  = kPartialCount;
    if (FAILED(dev->CreateShaderResourceView(g_gpu.partialBuf, &srvDesc, &g_gpu.partialSrv)) || !g_gpu.partialSrv) {
        ReleaseGpuResourcesLocked();
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC partialUavDesc{};
    partialUavDesc.Format              = DXGI_FORMAT_UNKNOWN;
    partialUavDesc.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
    partialUavDesc.Buffer.FirstElement = 0u;
    partialUavDesc.Buffer.NumElements  = kPartialCount;
    if (FAILED(dev->CreateUnorderedAccessView(g_gpu.partialBuf, &partialUavDesc, &g_gpu.partialUav)) || !g_gpu.partialUav) {
        ReleaseGpuResourcesLocked();
        return false;
    }

    D3D11_BUFFER_DESC finalDesc{};
    finalDesc.ByteWidth           = sizeof(StagingResult);
    finalDesc.Usage               = D3D11_USAGE_DEFAULT;
    finalDesc.BindFlags           = D3D11_BIND_UNORDERED_ACCESS;
    finalDesc.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    finalDesc.StructureByteStride = sizeof(StagingResult);
    if (FAILED(dev->CreateBuffer(&finalDesc, nullptr, &g_gpu.finalBuf)) || !g_gpu.finalBuf) {
        ReleaseGpuResourcesLocked();
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC finalUavDesc{};
    finalUavDesc.Format              = DXGI_FORMAT_UNKNOWN;
    finalUavDesc.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
    finalUavDesc.Buffer.FirstElement = 0u;
    finalUavDesc.Buffer.NumElements  = 1u;
    if (FAILED(dev->CreateUnorderedAccessView(g_gpu.finalBuf, &finalUavDesc, &g_gpu.finalUav)) || !g_gpu.finalUav) {
        ReleaseGpuResourcesLocked();
        return false;
    }

    dev->AddRef();
    g_gpu.device = dev;
    return true;
}

bool DispatchLuminanceReductionSeh(
    ID3D11DeviceContext* d3dCtx,
    ID3D11ShaderResourceView* hdrSrv,
    const AutoExposureCB& cbData,
    ID3D11Buffer* destStagingBuf) noexcept {
    if (!d3dCtx || !hdrSrv || !destStagingBuf) {
        return false;
    }

    bool ok = false;
    ID3D11DeviceContext1* d3dCtx1 = nullptr;
    ID3D11RenderTargetView* prevRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ID3D11ComputeShader* prevCs = nullptr;
    SavedConstantBuffers<1> prevCsCb0{};
    ID3D11ShaderResourceView* prevCsSrv0 = nullptr;
    ID3D11UnorderedAccessView* prevCsUav0 = nullptr;
    bool stateSaved = false;

    __try {
        (void)d3dCtx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&d3dCtx1));

        // Save raw D3D11 OM + CS bindings so Frostbite's Dx11RenderContext state caches
        // and any active RTV/SRV bindings are completely unaffected (RHI-02/RHI-03).
        d3dCtx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, &prevDsv);
        d3dCtx->CSGetShader(&prevCs, nullptr, nullptr);
        prevCsCb0.SaveCS(d3dCtx, 0u, d3dCtx1);
        d3dCtx->CSGetShaderResources(0u, 1u, &prevCsSrv0);
        d3dCtx->CSGetUnorderedAccessViews(0u, 1u, &prevCsUav0);
        stateSaved = true;

        // Upload CB params
        D3D11_MAPPED_SUBRESOURCE mappedCb{};
        if (SUCCEEDED(d3dCtx->Map(g_gpu.cbParams, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mappedCb)) &&
            mappedCb.pData != nullptr) {
            std::memcpy(mappedCb.pData, &cbData, sizeof(cbData));
            d3dCtx->Unmap(g_gpu.cbParams, 0u);

            // Unbind RTVs before binding HDR scene texture as CS SRV to prevent D3D11 hazard.
            ID3D11RenderTargetView* nullRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);

            ID3D11ShaderResourceView* nullSrv = nullptr;
            ID3D11UnorderedAccessView* nullUav = nullptr;
            static constexpr UINT kKeepUavCount = ~0u;

            // Pass 1: full-coverage strided reduction -> 256 partial (sum, count) pairs.
            d3dCtx->CSSetShader(g_gpu.csReduce1, nullptr, 0u);
            d3dCtx->CSSetConstantBuffers(0u, 1u, &g_gpu.cbParams);
            d3dCtx->CSSetShaderResources(0u, 1u, &hdrSrv);
            d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &g_gpu.partialUav, &kKeepUavCount);
            d3dCtx->Dispatch(kGridDimX, kGridDimY, 1u);

            // Unbind Pass 1 UAV before binding partialBuf as Pass 2 SRV.
            d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &nullUav, &kKeepUavCount);
            d3dCtx->CSSetShaderResources(0u, 1u, &nullSrv);

            // Pass 2: 256 -> 1 final FP32 reduction.
            d3dCtx->CSSetShader(g_gpu.csReduce2, nullptr, 0u);
            d3dCtx->CSSetShaderResources(0u, 1u, &g_gpu.partialSrv);
            d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &g_gpu.finalUav, &kKeepUavCount);
            d3dCtx->Dispatch(1u, 1u, 1u);

            // Unbind Pass 2 resources before staging copy and state restore.
            d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &nullUav, &kKeepUavCount);
            d3dCtx->CSSetShaderResources(0u, 1u, &nullSrv);

            d3dCtx->CopyResource(destStagingBuf, g_gpu.finalBuf);
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }

    if (stateSaved) {
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ID3D11ShaderResourceView* nullSrv = nullptr;
        static constexpr UINT kKeepUavCount = ~0u;
        d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &nullUav, &kKeepUavCount);
        d3dCtx->CSSetShaderResources(0u, 1u, &nullSrv);
        d3dCtx->CSSetShader(prevCs, nullptr, 0u);
        prevCsCb0.RestoreCS(d3dCtx, 0u, d3dCtx1);
        d3dCtx->CSSetShaderResources(0u, 1u, &prevCsSrv0);
        d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &prevCsUav0, &kKeepUavCount);
        d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, prevRtvs, prevDsv);
    }

    for (auto& rtv : prevRtvs) {
        SafeRelease(rtv);
    }
    SafeRelease(prevDsv);
    SafeRelease(prevCs);
    prevCsCb0.Release();
    SafeRelease(prevCsSrv0);
    SafeRelease(prevCsUav0);
    SafeRelease(d3dCtx1);
    return ok;
}

bool TryReadStagingSlotSeh(
    ID3D11DeviceContext* d3dCtx,
    ID3D11Buffer* stagingBuf,
    StagingResult& outResult) noexcept {
    if (!d3dCtx || !stagingBuf) {
        return false;
    }
    bool ok = false;
    __try {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = d3dCtx->Map(stagingBuf, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (SUCCEEDED(hr) && mapped.pData != nullptr) {
            std::memcpy(&outResult, mapped.pData, sizeof(outResult));
            d3dCtx->Unmap(stagingBuf, 0u);
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    return ok;
}

bool QueryHdrTextureDimsSeh(
    ID3D11ShaderResourceView* hdrSrv,
    uint32_t& outW,
    uint32_t& outH,
    uint32_t& outSampleCount) noexcept {
    outW = 0u;
    outH = 0u;
    outSampleCount = 0u;
    if (!hdrSrv) {
        return false;
    }
    bool ok = false;
    ID3D11Resource* res = nullptr;
    ID3D11Texture2D* tex2d = nullptr;
    __try {
        hdrSrv->GetResource(&res);
        if (res != nullptr &&
            SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d))) &&
            tex2d != nullptr) {
            D3D11_TEXTURE2D_DESC desc{};
            tex2d->GetDesc(&desc);
            outW = desc.Width;
            outH = desc.Height;
            outSampleCount = desc.SampleDesc.Count;
            ok = (outW > 0u && outH > 0u);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    SafeRelease(tex2d);
    SafeRelease(res);
    return ok;
}

// ============================================================================
// Hooks
// ============================================================================

// Hook 1: WorldRenderer::drawView @ 0x1406E1F68 (immediately before drawFinalPost)
// Observes WorldRendererView camera transform + native isCameraCut + frameCount to
// detect teleports, hideout transitions, and cinematic cuts (Bug #6 / CAM-02).
void OnDrawViewBeforeFinalPostMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }

    uintptr_t ppViewAddr = 0ULL;
    if (!ru::seh::SafeReadPtr(ctx.rbp + 0xE0ULL + kOffFinalPostView, ppViewAddr) ||
        !ru::seh::IsPlausibleAlignedPtr(ppViewAddr, 8u)) {
        return;
    }

    const uintptr_t wrViewAddr = ctx.rsi;
    const uintptr_t wrAddr     = ctx.r15;
    if (!ru::seh::IsPlausibleAlignedPtr(wrViewAddr, 8u) ||
        !ru::seh::IsPlausibleAlignedPtr(wrAddr, 8u)) {
        return;
    }

    uint8_t nativeCut = 0u;
    uint32_t frameCount = 0u;
    float camFwd[3]{};
    float camPos[3]{};
    if (!ru::seh::SafeReadU8(wrViewAddr + kOffViewIsCameraCut, nativeCut) ||
        !ru::seh::SafeReadU32(wrAddr + kOffWorldRendererFrameCount, frameCount) ||
        !ru::seh::SafeReadF32(wrViewAddr + kOffViewCurrRenderView + 0x20ULL, camFwd[0]) ||
        !ru::seh::SafeReadF32(wrViewAddr + kOffViewCurrRenderView + 0x24ULL, camFwd[1]) ||
        !ru::seh::SafeReadF32(wrViewAddr + kOffViewCurrRenderView + 0x28ULL, camFwd[2]) ||
        !ru::seh::SafeReadF32(wrViewAddr + kOffViewCurrRenderView + 0x30ULL, camPos[0]) ||
        !ru::seh::SafeReadF32(wrViewAddr + kOffViewCurrRenderView + 0x34ULL, camPos[1]) ||
        !ru::seh::SafeReadF32(wrViewAddr + kOffViewCurrRenderView + 0x38ULL, camPos[2])) {
        return;
    }

    if (!std::isfinite(camPos[0]) || !std::isfinite(camPos[1]) || !std::isfinite(camPos[2]) ||
        !std::isfinite(camFwd[0]) || !std::isfinite(camFwd[1]) || !std::isfinite(camFwd[2])) {
        return;
    }

    AcquireSRWLockExclusive(&g_stateLock);
    if (ViewAeState* st = GetOrCreateViewLocked(ppViewAddr)) {
        bool isCut = (nativeCut != 0u) || !st->hasCameraHistory;
        if (!isCut) {
            const uint32_t frameDelta = (frameCount >= st->lastFrameCount)
                ? (frameCount - st->lastFrameCount)
                : 999u;
            if (frameDelta > 2u) {
                isCut = true;
            } else if (frameDelta >= 1u) {
                const float dx = camPos[0] - st->lastCamPos[0];
                const float dy = camPos[1] - st->lastCamPos[1];
                const float dz = camPos[2] - st->lastCamPos[2];
                const float distSq = dx * dx + dy * dy + dz * dz;
                const float fwdDot = camFwd[0] * st->lastCamFwd[0] +
                                     camFwd[1] * st->lastCamFwd[1] +
                                     camFwd[2] * st->lastCamFwd[2];
                if (!std::isfinite(distSq) || distSq > kCameraCutDistSqHard ||
                    (distSq > kCameraCutDistSqWithRot && fwdDot < kCameraCutFwdDotThreshold)) {
                    isCut = true;
                }
            }
        }

        if (isCut) {
            st->pendingCameraCut = true;
        }
        st->hasCameraHistory = true;
        st->lastFrameCount   = frameCount;
        st->lastCamPos[0]    = camPos[0];
        st->lastCamPos[1]    = camPos[1];
        st->lastCamPos[2]    = camPos[2];
        st->lastCamFwd[0]    = camFwd[0];
        st->lastCamFwd[1]    = camFwd[1];
        st->lastCamFwd[2]    = camFwd[2];
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

// Hook 2: PostProcessSystem::drawFinalPost @ 0x1405C3D64 -> resume @ 0x1405C402B
void OnDrawFinalPostAutoExposureMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    g_customHandledView.store(0ULL, std::memory_order_release);

    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }

    const uintptr_t ppSystemAddr = ctx.r13;
    const uintptr_t renderCtxAddr = ctx.r14;
    const uintptr_t ppViewAddr   = ctx.rbx;
    const uintptr_t paramsAddr   = ctx.rdi;
    if (!ru::seh::IsPlausibleAlignedPtr(ppSystemAddr, 8u) ||
        !ru::seh::IsPlausibleAlignedPtr(renderCtxAddr, 8u) ||
        !ru::seh::IsPlausibleAlignedPtr(ppViewAddr, 8u) ||
        !ru::seh::IsPlausibleAlignedPtr(paramsAddr, 8u)) {
        return;
    }

    uintptr_t gppsAddr = 0ULL;
    uintptr_t tonemapStateAddr = 0ULL;
    uintptr_t d3dCtxPtrVal = 0ULL;
    uintptr_t srcHdrTexAddr = 0ULL;
    if (!ru::seh::SafeReadPtr(ppSystemAddr + kOffPpSystemSettings, gppsAddr) ||
        !ru::seh::IsPlausibleAlignedPtr(gppsAddr, 8u) ||
        !ru::seh::SafeReadPtr(paramsAddr + kOffFinalPostTonemapState, tonemapStateAddr) ||
        !ru::seh::IsPlausibleAlignedPtr(tonemapStateAddr, 8u) ||
        !ru::seh::SafeReadPtr(renderCtxAddr + kOffDx11CtxD3dContext, d3dCtxPtrVal) ||
        !ru::seh::IsPlausibleAlignedPtr(d3dCtxPtrVal, 8u)) {
        return;
    }

    // Read settings & current PostProcessView state
    float forceExposure = -1.0f;
    float forceMiddleGray = -1.0f;
    uint8_t exposureClampEnable = 1u;
    uint8_t directExposureEnable = 0u;
    uint8_t useLogAvgEnable = 1u;
    float tmMiddleGray = 0.25f;
    float minExposure = 0.3f;
    float maxExposure = 3.0f;
    float adjustTime = 1.0f;
    float hdrScale = 1.0f;
    float autoExposureArea = 1.0f;
    float prevExposure = 1.0f;
    float prevRawExposure = 1.0f;
    uint8_t nativeResetFlag = 0u;
    float accumRealDt = 0.0f;

    if (!ru::seh::SafeReadF32(gppsAddr + kOffGppsForceExposure, forceExposure) ||
        !ru::seh::SafeReadF32(gppsAddr + kOffGppsForceMiddleGray, forceMiddleGray) ||
        !ru::seh::SafeReadU8(gppsAddr + kOffGppsExposureClampEnable, exposureClampEnable) ||
        !ru::seh::SafeReadU8(gppsAddr + kOffGppsDirectExposureEnable, directExposureEnable) ||
        !ru::seh::SafeReadU8(gppsAddr + kOffGppsDownsampleLogAvgEnable, useLogAvgEnable) ||
        !ru::seh::SafeReadF32(tonemapStateAddr + kOffTonemapMiddleGray, tmMiddleGray) ||
        !ru::seh::SafeReadF32(tonemapStateAddr + kOffTonemapMinExposure, minExposure) ||
        !ru::seh::SafeReadF32(tonemapStateAddr + kOffTonemapMaxExposure, maxExposure) ||
        !ru::seh::SafeReadF32(tonemapStateAddr + kOffTonemapAdjustTime, adjustTime) ||
        !ru::seh::SafeReadF32(paramsAddr + kOffFinalPostHdrScale, hdrScale) ||
        !ru::seh::SafeReadF32(paramsAddr + kOffFinalPostAutoExposureArea, autoExposureArea) ||
        !ru::seh::SafeReadF32(ppViewAddr + kOffPpViewExposure, prevExposure) ||
        !ru::seh::SafeReadF32(ppViewAddr + kOffPpViewRawExposure, prevRawExposure) ||
        !ru::seh::SafeReadU8(ppViewAddr + kOffPpViewResetExposure, nativeResetFlag) ||
        !ru::seh::SafeReadF32(ppViewAddr + kOffPpViewAccumRealDt, accumRealDt)) {
        return;
    }

    const float middleGray = (std::isfinite(forceMiddleGray) && forceMiddleGray > 0.0f)
        ? forceMiddleGray
        : (std::isfinite(tmMiddleGray) ? tmMiddleGray : 0.25f);
    if (!std::isfinite(minExposure)) minExposure = 0.3f;
    if (!std::isfinite(maxExposure)) maxExposure = 3.0f;
    if (maxExposure < minExposure) std::swap(minExposure, maxExposure);
    if (!std::isfinite(adjustTime)) adjustTime = 1.0f;
    if (!std::isfinite(hdrScale) || hdrScale <= 0.0f) hdrScale = 1.0f;

    auto commitAndResume = [&](float outExp, float outRawExp, bool clearReset, bool clearDt) noexcept {
        (void)ru::seh::WriteFieldSafeNoProtect<float>(ppViewAddr + kOffPpViewExposure, outExp);
        (void)ru::seh::WriteFieldSafeNoProtect<float>(ppViewAddr + kOffPpViewRawExposure, outRawExp);
        if (clearReset) {
            (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(ppViewAddr + kOffPpViewResetExposure, 0u);
        }
        if (clearDt) {
            (void)ru::seh::WriteFieldSafeNoProtect<float>(ppViewAddr + kOffPpViewAccumDt, 0.0f);
            (void)ru::seh::WriteFieldSafeNoProtect<float>(ppViewAddr + kOffPpViewAccumRealDt, 0.0f);
        }
        // Match all live-outs expected at 0x1405C402B:
        ctx.xmm8.f32[0] = outExp;
        ctx.r14         = 0ULL;
        ctx.rsi         = gppsAddr;
        ctx.rip         = kAddrDrawFinalPostAeResume;
        g_customHandledView.store(ppViewAddr, std::memory_order_release);
    };

    // Bug #7: When ForceExposure != -1.0f, skip GPU luminance dispatch AND skip the staging copy
    // so stale values never pollute the 4-frame readback ring.
    if (std::isfinite(forceExposure) && forceExposure != -1.0f) {
        AcquireSRWLockExclusive(&g_stateLock);
        if (ViewAeState* st = GetOrCreateViewLocked(ppViewAddr)) {
            st->wasForced = true;
        }
        ReleaseSRWLockExclusive(&g_stateLock);
        commitAndResume(forceExposure, forceExposure, false, true);
        return;
    }

    // Resolve source HDR SRV and verify non-MSAA Texture2D dimensions.
    if (!ru::seh::SafeReadPtr(paramsAddr + kOffFinalPostSrcHdrTex, srcHdrTexAddr) ||
        !ru::seh::IsPlausibleAlignedPtr(srcHdrTexAddr, 8u)) {
        return;
    }
    uintptr_t hdrSrvPtrVal = 0ULL;
    if (!ru::seh::SafeReadPtr(srcHdrTexAddr + kOffDx11TextureSrv, hdrSrvPtrVal) ||
        !ru::seh::IsPlausibleAlignedPtr(hdrSrvPtrVal, 8u)) {
        return;
    }

    auto* d3dCtx = reinterpret_cast<ID3D11DeviceContext*>(d3dCtxPtrVal);
    auto* hdrSrv = reinterpret_cast<ID3D11ShaderResourceView*>(hdrSrvPtrVal);

    uint32_t texW = 0u;
    uint32_t texH = 0u;
    uint32_t sampleCount = 0u;
    if (!QueryHdrTextureDimsSeh(hdrSrv, texW, texH, sampleCount) || sampleCount > 1u) {
        return;
    }

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (!dev) {
        return;
    }

    // Bug #8: Continuous aspect-preserving centered metering box in actual HDR texture pixels,
    // honored identically for both log-average and linear-average modes (no 0.999 -> 1.0 jump).
    const float area = std::clamp(std::isfinite(autoExposureArea) ? autoExposureArea : 1.0f, 0.02f, 1.0f);
    const float halfSpan = 0.5f * area;
    const float u0 = 0.5f - halfSpan;
    const float u1 = 0.5f + halfSpan;
    uint32_t rectMinX = static_cast<uint32_t>(std::floor(u0 * static_cast<float>(texW)));
    uint32_t rectMaxX = static_cast<uint32_t>(std::ceil(u1 * static_cast<float>(texW)));
    uint32_t rectMinY = static_cast<uint32_t>(std::floor(u0 * static_cast<float>(texH)));
    uint32_t rectMaxY = static_cast<uint32_t>(std::ceil(u1 * static_cast<float>(texH)));
    rectMinX = std::min(rectMinX, texW - 1u);
    rectMinY = std::min(rectMinY, texH - 1u);
    rectMaxX = std::clamp(rectMaxX, rectMinX + 1u, texW);
    rectMaxY = std::clamp(rectMaxY, rectMinY + 1u, texH);

    AutoExposureCB cb{};
    cb.rectMinX             = rectMinX;
    cb.rectMinY             = rectMinY;
    cb.rectMaxX             = rectMaxX;
    cb.rectMaxY             = rectMaxY;
    // Rec.709 linear luminance weights pre-scaled by FinalPostParams.hdrScale (matches 0x1405C06FB).
    cb.lumaWeightsScaled[0] = 0.2126f * hdrScale;
    cb.lumaWeightsScaled[1] = 0.7152f * hdrScale;
    cb.lumaWeightsScaled[2] = 0.0722f * hdrScale;
    cb.useLogAverage        = (useLogAvgEnable != 0u) ? 1u : 0u;
    cb.partialCount         = kPartialCount;

    AcquireSRWLockExclusive(&g_stateLock);
    const bool gpuReady = EnsureGpuResourcesLocked(dev);
    ViewAeState* st = gpuReady ? GetOrCreateViewLocked(ppViewAddr) : nullptr;
    const bool ringReady = (st != nullptr) && EnsureStagingRingLocked(dev, *st);
    if (!gpuReady || !ringReady) {
        ReleaseSRWLockExclusive(&g_stateLock);
        SafeRelease(dev);
        return; // Seamless fallback to vanilla drawAutoExposure
    }

    const uint64_t thisFrameGen = ++st->currentGen;

    // Invalidate pre-cut / pre-ForceExposure slots when entering a fresh exposure regime:
    if (st->wasForced) {
        st->wasForced   = false;
        st->minValidGen = thisFrameGen;
    }
    if (st->pendingCameraCut) {
        st->pendingCameraCut = false;
        st->minValidGen      = thisFrameGen;
        st->pendingSnap      = true;
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(ppViewAddr + kOffPpViewResetExposure, 1u);
        nativeResetFlag = 1u;
    } else if (nativeResetFlag != 0u && !st->pendingSnap) {
        st->minValidGen = thisFrameGen;
        st->pendingSnap = true;
    }

    // Attempt non-blocking readback from the freshest completed valid staging slot (N-1 .. N-4).
    // Never reads zero-initialized slots (submittedGen == 0 < minValidGen) or stale pre-cut slots.
    bool gotValidReadback = false;
    StagingResult sample{};
    for (uint32_t back = 1u; back <= kStagingRingLen; ++back) {
        const uint32_t idx = (st->nextWriteSlot + kStagingRingLen - back) & (kStagingRingLen - 1u);
        StagingSlot& slot = st->ring[idx];
        if (slot.buf == nullptr ||
            slot.submittedGen < st->minValidGen ||
            slot.submittedGen <= st->lastConsumedGen) {
            continue;
        }
        StagingResult candidate{};
        if (TryReadStagingSlotSeh(d3dCtx, slot.buf, candidate)) {
            st->lastConsumedGen = slot.submittedGen;
            sample              = candidate;
            gotValidReadback    = true;
            break;
        }
    }

    // Dispatch this frame's full-coverage CS luminance reduction into the oldest ring slot.
    const uint32_t writeIdx = st->nextWriteSlot & (kStagingRingLen - 1u);
    if (DispatchLuminanceReductionSeh(d3dCtx, hdrSrv, cb, st->ring[writeIdx].buf)) {
        st->ring[writeIdx].submittedGen = thisFrameGen;
        st->nextWriteSlot = (writeIdx + 1u) & (kStagingRingLen - 1u);
    }

    const bool pendingSnap = st->pendingSnap;
    bool consumedValidLum = false;
    float newExposure    = std::isfinite(prevExposure) ? prevExposure : 1.0f;
    float newRawExposure = std::isfinite(prevRawExposure) ? prevRawExposure : newExposure;

    if (gotValidReadback && std::isfinite(sample.meanValue) && std::isfinite(sample.validCount) && sample.validCount > 0.5f) {
        const float avgLum = (sample.useLogAverage > 0.5f)
            ? std::exp(std::clamp(sample.meanValue, -20.0f, 20.0f))
            : sample.meanValue;

        if (std::isfinite(avgLum) && avgLum >= 1e-5f && avgLum <= 10000.01f) {
            const float rawTarget = middleGray / (avgLum + 1e-4f);
            const float clampedTarget = (exposureClampEnable != 0u)
                ? std::clamp(rawTarget, minExposure, maxExposure)
                : rawTarget;

            const bool shouldSnap =
                (directExposureEnable != 0u) ||
                (adjustTime <= 0.01f) ||
                pendingSnap ||
                (nativeResetFlag != 0u);

            if (shouldSnap) {
                newExposure    = clampedTarget;
                newRawExposure = rawTarget;
            } else {
                // Bug #4: Frame-rate-invariant exponential adaptation 1 - exp(-dt / ExposureAdjustTime).
                const float dt = std::max(0.0f, std::isfinite(accumRealDt) ? accumRealDt : 0.0f);
                const float alpha = std::clamp(1.0f - std::exp(-dt / adjustTime), 0.0f, 1.0f);
                newExposure    = newExposure + alpha * (clampedTarget - newExposure);
                newRawExposure = newRawExposure + alpha * (rawTarget - newRawExposure);
            }

            st->pendingSnap  = false;
            consumedValidLum = true;
        }
    }

    ReleaseSRWLockExclusive(&g_stateLock);
    SafeRelease(dev);

    // Final [MinExposure, MaxExposure] clamp matching 0x1405C3FB6..0x1405C3FE2.
    if (exposureClampEnable != 0u) {
        newExposure = std::clamp(newExposure, minExposure, maxExposure);
    }

    if (!g_loggedFirstActive.exchange(true, std::memory_order_relaxed)) {
        ru::log::Info(
            "AutoExposureFix: Active full-coverage FP32 CS luminance metering (%ux%u, rect=[%u,%u..%u,%u], logAvg=%u).",
            texW,
            texH,
            rectMinX,
            rectMinY,
            rectMaxX,
            rectMaxY,
            static_cast<unsigned>(cb.useLogAverage));
    }

    // Bugs #1 & #2: Clear m_resetExposure and m_accumDt/m_accumRealDt ONLY when a valid
    // readback was actually applied; preserve both across WAS_STILL_DRAWING / cold-start frames.
    commitAndResume(newExposure, newRawExposure, consumedValidLum, consumedValidLum);
}

// Hook 3: PostProcessSystem::drawFinalPost @ 0x1405C4A12 -> resume @ 0x1405C4A3C
// Skips vanilla copyTexture(m_luminanceTarget -> m_exposureStagingTex[idx]) whenever our
// CS auto-exposure path (or ForceExposure guard) handled this frame, while preserving live-out r12.
void OnDrawFinalPostStagingCopyMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const uintptr_t handledView = g_customHandledView.exchange(0ULL, std::memory_order_acq_rel);
    if (handledView == 0ULL || handledView != ctx.rbx) {
        return;
    }

    // 0x1405C4A1D loads r12 = [rbp - 0x80] (Dx11RenderContext*), later consumed at 0x1405C505F.
    uintptr_t renderCtx = 0ULL;
    if (ru::seh::SafeReadPtr(ctx.rbp - 0x80ULL, renderCtx)) {
        ctx.r12 = renderCtx;
    }
    ctx.rip = kAddrDrawFinalPostStagingCopyResume;
}

// Hook 4: Dx11RenderDevice::tryMap (0x1405F7B40) — RHI-10 global guard:
// Ensures non-WAS_STILL_DRAWING Map failures (which leave outLock->pData == nullptr) return false
// instead of true, preventing callers from invoking Unmap on an unmapped resource.
bool __fastcall Hooked_Dx11TryMap(
    void* dev,
    void* resource,
    uint32_t subresource,
    uint32_t mapType,
    void* outLock) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const bool ok = (*g_tryMapHook)
        ? g_tryMapHook->call<bool>(dev, resource, subresource, mapType, outLock)
        : false;
    if (!ok || outLock == nullptr) {
        return false;
    }
    uintptr_t mappedPtr = 0ULL;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(outLock), mappedPtr) || mappedPtr == 0ULL) {
        if (!g_loggedTryMapNullGuard.exchange(true, std::memory_order_relaxed)) {
            ru::log::Warn("AutoExposureFix: Guarded Dx11RenderDevice::tryMap returning true with null pData (RHI-10).");
        }
        return false;
    }
    return true;
}

} // namespace

void InstallAutoExposureFix() noexcept {
    if (g_installed.load(std::memory_order_acquire)) {
        return;
    }
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kSigDrawViewBeforeFinalPost[17] = {
        0x4C, 0x8D, 0x85, 0xE0, 0x00, 0x00, 0x00, // lea r8, [rbp + 0xe0]
        0x49, 0x8B, 0xD6,                         // mov rdx, r14
        0x49, 0x8B, 0x8F, 0xA8, 0x00, 0x00, 0x00, // mov rcx, qword ptr [r15 + 0xa8]
    };
    static constexpr uint8_t kSigDrawFinalPostAe[16] = {
        0x49, 0x8B, 0x75, 0x08,                   // mov rsi, qword ptr [r13 + 8]
        0xF3, 0x0F, 0x10, 0x86, 0xAC, 0x00, 0x00, 0x00, // movss xmm0, dword ptr [rsi + 0xac]
        0x41, 0x0F, 0x2E, 0xC6,                   // ucomiss xmm0, xmm14
    };
    static constexpr uint8_t kSigDrawFinalPostAeResume[12] = {
        0x41, 0x8D, 0x56, 0x02,                   // lea edx, [r14 + 2]
        0xF3, 0x0F, 0x10, 0x3D, 0x55, 0xEB, 0xE0, 0x00, // movss xmm7, [rip + 0xe0eb55]
    };
    static constexpr uint8_t kSigDrawFinalPostStagingCopy[15] = {
        0x48, 0x8B, 0x43, 0x20,                   // mov rax, qword ptr [rbx + 0x20]
        0x4C, 0x8B, 0x40, 0x08,                   // mov r8, qword ptr [rax + 8]
        0x8B, 0x43, 0x48,                         // mov eax, dword ptr [rbx + 0x48]
        0x4C, 0x8B, 0x65, 0x80,                   // mov r12, qword ptr [rbp - 0x80]
    };
    static constexpr uint8_t kSigDrawFinalPostStagingCopyResume[11] = {
        0x48, 0x8B, 0x97, 0xA0, 0x00, 0x00, 0x00, // mov rdx, qword ptr [rdi + 0xa0]
        0x48, 0x8D, 0x4D, 0xE0,                   // lea rcx, [rbp - 0x20]
    };
    static constexpr uint8_t kSigDx11TryMap[14] = {
        0x48, 0x83, 0xEC, 0x38,                   // sub rsp, 0x38
        0x48, 0x8B, 0x44, 0x24, 0x60,             // mov rax, qword ptr [rsp + 0x60]
        0xC6, 0x44, 0x24, 0x28, 0x00,             // mov byte ptr [rsp + 0x28], 0
    };

    const bool drawViewPdataOk = ru::hooks::VerifyFunctionPdataContaining(
        kAddrDrawViewBeforeFinalPostSite,
        kAddrWorldRendererDrawViewStart,
        kAddrWorldRendererDrawViewEnd,
        "WorldRenderer::drawView",
        true);
    const bool drawFinalPostPdataOk = ru::hooks::VerifyFunctionPdata(
        kAddrDrawFinalPostStart,
        kAddrDrawFinalPostEnd,
        "PostProcessSystem::drawFinalPost",
        true);
    const bool resumeAeOk =
        ru::mem::IsMemoryReadable(kAddrDrawFinalPostAeResume, sizeof(kSigDrawFinalPostAeResume)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrDrawFinalPostAeResume),
            kSigDrawFinalPostAeResume,
            sizeof(kSigDrawFinalPostAeResume)) == 0;
    const bool resumeCopyOk =
        ru::mem::IsMemoryReadable(kAddrDrawFinalPostStagingCopyResume, sizeof(kSigDrawFinalPostStagingCopyResume)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrDrawFinalPostStagingCopyResume),
            kSigDrawFinalPostStagingCopyResume,
            sizeof(kSigDrawFinalPostStagingCopyResume)) == 0;

    if (!drawViewPdataOk || !drawFinalPostPdataOk || !resumeAeOk || !resumeCopyOk) {
        ru::log::Warn(
            "AutoExposureFix: .pdata or resume verification failed (drawView=%d, drawFinalPost=%d, resumeAe=%d, resumeCopy=%d); skipping.",
            drawViewPdataOk ? 1 : 0,
            drawFinalPostPdataOk ? 1 : 0,
            resumeAeOk ? 1 : 0,
            resumeCopyOk ? 1 : 0);
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200);
    const bool coreHooksOk =
        tx.AddMidVerified(
            g_drawViewCutHook,
            kAddrDrawViewBeforeFinalPostSite,
            kSigDrawViewBeforeFinalPost,
            sizeof(kSigDrawViewBeforeFinalPost),
            &OnDrawViewBeforeFinalPostMid,
            "WorldRenderer::drawView camera-cut capture") &&
        tx.AddMidVerified(
            g_drawFinalPostAeHook,
            kAddrDrawFinalPostAeSite,
            kSigDrawFinalPostAe,
            sizeof(kSigDrawFinalPostAe),
            &OnDrawFinalPostAutoExposureMid,
            "PostProcessSystem::drawFinalPost auto-exposure") &&
        tx.AddMidVerified(
            g_drawFinalPostStagingHook,
            kAddrDrawFinalPostStagingCopySite,
            kSigDrawFinalPostStagingCopy,
            sizeof(kSigDrawFinalPostStagingCopy),
            &OnDrawFinalPostStagingCopyMid,
            "PostProcessSystem::drawFinalPost staging copy");

    if (!coreHooksOk) {
        tx.Rollback();
        ru::log::Warn("AutoExposureFix: Failed to install core PostProcessSystem auto-exposure hooks.");
        return;
    }

    const bool tryMapOk = tx.AddInlineVerified(
        g_tryMapHook,
        kAddrDx11TryMapStart,
        kAddrDx11TryMapEnd,
        kSigDx11TryMap,
        sizeof(kSigDx11TryMap),
        reinterpret_cast<void*>(&Hooked_Dx11TryMap),
        "Dx11RenderDevice::tryMap",
        true);

    g_installed.store(true, std::memory_order_release);
    tx.Commit();

    PrecompileHlslShaderAsync("AutoExposureFix", kAutoExposureReduce1Hlsl, std::strlen(kAutoExposureReduce1Hlsl),
                              "AutoExposureReduce1.hlsl", "CS_LogLumaReduce1", "cs_5_0");
    PrecompileHlslShaderAsync("AutoExposureFix", kAutoExposureReduce2Hlsl, std::strlen(kAutoExposureReduce2Hlsl),
                              "AutoExposureReduce2.hlsl", "CS_LogLumaReduce2", "cs_5_0");

    ru::log::Info(
        "AutoExposureFix: Installed full-coverage CS metering, exponential adaptation, camera-cut reset, and tryMap guard (tryMap=%d).",
        tryMapOk ? 1 : 0);
}

void ShutdownAutoExposureFix() noexcept {
    g_installed.store(false, std::memory_order_release);
    g_customHandledView.store(0ULL, std::memory_order_release);

    if (*g_drawViewCutHook) {
        (void)g_drawViewCutHook->disable();
    }
    if (*g_drawFinalPostAeHook) {
        (void)g_drawFinalPostAeHook->disable();
    }
    if (*g_drawFinalPostStagingHook) {
        (void)g_drawFinalPostStagingHook->disable();
    }
    if (*g_tryMapHook) {
        (void)g_tryMapHook->disable();
    }

    if (ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
        if (*g_drawViewCutHook) {
            g_drawViewCutHook->reset();
        }
        if (*g_drawFinalPostAeHook) {
            g_drawFinalPostAeHook->reset();
        }
        if (*g_drawFinalPostStagingHook) {
            g_drawFinalPostStagingHook->reset();
        }
        if (*g_tryMapHook) {
            g_tryMapHook->reset();
        }
        AcquireSRWLockExclusive(&g_stateLock);
        ReleaseGpuResourcesLocked();
        for (auto& v : g_views) {
            v.ppViewAddr       = 0ULL;
            v.hasCameraHistory = false;
            v.pendingCameraCut = false;
        }
        ReleaseSRWLockExclusive(&g_stateLock);
    }
}

} // namespace ru::display
