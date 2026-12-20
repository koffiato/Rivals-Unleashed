// SPDX-License-Identifier: MIT
#include "display/TiledLightsFix.h"
#include "display/D3d11Helpers.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <d3d11.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::display {
namespace {

// WorldRenderer::validateSettings (.pdata 0x1406F5850..0x1406F5E6E):
//   0x1406F5938: 81 78 04 86 80 00 00  cmp dword ptr [rax+4], 0x8086 ; Intel vendor ID
//   0x1406F593F: 75 0E                 jne 0x1406F594F
//   0x1406F5941: ... mov byte ptr [rax+0x296], 0 ; disables LightTileCsEnable on Intel GPUs
constexpr uintptr_t kAddrValidateSettingsBegin   = 0x1406F5850ULL;
constexpr uintptr_t kAddrValidateSettingsEnd     = 0x1406F5E6EULL;
constexpr uintptr_t kAddrIntelBlacklistCmp       = 0x1406F5938ULL;
constexpr uintptr_t kAddrIntelBlacklistJne       = 0x1406F593FULL;

constexpr uint8_t kExpectedIntelBlacklist[9] = {
    0x81, 0x78, 0x04, 0x86, 0x80, 0x00, 0x00, // cmp dword ptr [rax+4], 0x8086
    0x75, 0x0E,                               // jne 0x1406F594F
};
constexpr uint8_t kExpectedIntelJne[2] = {0x75, 0x0E};
constexpr uint8_t kPatchedIntelJmp[2]  = {0xEB, 0x0E};

// LightRenderer::drawTiledLightsCs (body chunk .pdata 0x1406DD7B4..0x1406DE284):
//   0x1406DE1E7: FF 90 20 02 00 00  call qword ptr [rax+0x220] ; Dx11RenderContext::dispatch
// At 0x1406DE1E7:
//   rcx / rbx            = Dx11RenderContext* (+0x18 = ID3D11DeviceContext*, +0x1D18 = cached CS wrapper, +0x1F4C = shaderId)
//   r14                  = LightTilePassParams* (+0xD1 = uint8 twoUavSsssEnable)
//   shaderId == 0x89     = single-pass DeferredPointLightCS (f9f34547 1-UAV / 2db676e3 2-UAV SSSS)
constexpr uintptr_t kAddrDrawTiledCsChunkBegin   = 0x1406DD7B4ULL;
constexpr uintptr_t kAddrDrawTiledCsChunkEnd     = 0x1406DE284ULL;
constexpr uintptr_t kAddrDrawTiledCsDispatchCall = 0x1406DE1E7ULL;

constexpr uint8_t kSigDrawTiledCsDispatch[8] = {
    0xFF, 0x90, 0x20, 0x02, 0x00, 0x00, // call qword ptr [rax+0x220]
    0x8B, 0xF7,                         // mov esi, edi
};

constexpr uint32_t  kShaderIdDeferredPointLightCs = 0x89u;
constexpr uintptr_t kOffDx11CtxD3dContext         = 0x0018ULL;
constexpr uintptr_t kOffDx11CtxCachedCs           = 0x1D18ULL;
constexpr uintptr_t kOffDx11CtxShaderId           = 0x1F4CULL;
constexpr uintptr_t kOffPassParamsTwoUav          = 0x00D1ULL;
constexpr uintptr_t kOffLightRendererWrs          = 0x0218ULL;
constexpr uintptr_t kOffWrsMultisampleCount       = 0x00A0ULL;
constexpr uintptr_t kOffWrsGBufferLayout          = 0x0188ULL; // 0/1 = 4-MRT retail layout, 2 = split-specular 2-MRT

// Optimized SM 5.0 replacement for DeferredPointLightCS (f9f34547 1-UAV & 2db676e3 2-UAV SSSS):
//   - True 6-plane tile frustum culling (eliminates < 8 px interior light pop-out).
//   - Non-sky per-tile [minD, maxD] + 32-bit 2.5D Z-bitmask (eliminates silhouette depth-edge explosion).
//   - Early-out when tileLightCount == 0 before loading GB0..GB2 or writing u0/u1.
//   - Per-light att <= 0 early-out & NdotL > 0 specular guard before Blinn-Phong exp2.
//   - +0.5 pixel-center reconstruction & matId == 3 YCbCr car-paint colored F0 decode.
constexpr char kDeferredPointLightCsHlsl[] = R"HLSL(
struct PointLight {
    float3 pos;
    float  threshold;
    float3 color;
    float  invSqrRadius;
    float3 subColor;
    float  attenuationOffset;
    float4 sideVector;
    float  specularScale;
    float  lineHalfWidth;
    float2 pad;
    float  translucencyAmbient;
    float  translucencyPower;
    float  translucencyScale;
    float  translucencyDistortion;
};

cbuffer cb0 : register(b0) {
    float4 invVP0;
    float4 invVP1;
    float4 invVP2;
    float4 invVP3;
    float3 cameraPos;
    float  _padCam;
    float4 frustumPlanes[6];
    uint2  resolution;
    float2 invResolution;
    uint2  HTileResolution;
    float  subRolloff;
    float  msaaThreshold;
    uint   pointLightCount;
    uint   mode;
    uint   maxOverdrawCount;
    uint   _padEnd;
};

Texture2D<float4>              g_gbufferTexture0    : register(t0);
Texture2D<float4>              g_gbufferTexture1    : register(t1);
Texture2D<float4>              g_gbufferTexture2    : register(t2);
Texture2D<float4>              g_depthTexture       : register(t3);
StructuredBuffer<PointLight>   pointLights          : register(t6);
Texture2D<float4>              g_DepthMinMaxTexture : register(t8);

RWTexture2D<float4>            outputTexture0       : register(u0);
#if TWO_UAV
RWTexture2D<float4>            outputTexture1       : register(u1);
#endif

groupshared float3 g_planeN[4];
groupshared float3 g_viewFwd;
groupshared uint   g_minDepthUint;
groupshared uint   g_maxDepthUint;
groupshared uint   g_tileDepthMask;
groupshared uint   g_tileLightCount;
groupshared uint   g_tileLightIndices[512];

float3 UnprojectClip(float2 ndc, float depth) {
    float4 clip = float4(ndc.x, ndc.y, depth, 1.0f);
    float4 relH = float4(
        dot(clip, invVP0),
        dot(clip, invVP1),
        dot(clip, invVP2),
        dot(clip, invVP3));
    return relH.xyz / relH.w;
}

float3 OrientNormal(float3 n, float3 center) {
    float lenSq = dot(n, n);
    float3 unitN = n * rsqrt(max(lenSq, 1e-20f));
    return (dot(unitN, center) < 0.0f) ? -unitN : unitN;
}

[numthreads(16, 16, 1)]
void CS_DeferredPointLight(
    uint3 gid        : SV_GroupID,
    uint3 gtid       : SV_GroupThreadID,
    uint  groupIndex : SV_GroupIndex)
{
    float2 tileMinMax = g_DepthMinMaxTexture.Load(int3(gid.xy, 0)).xy;
    if (tileMinMax.x >= 1.0f || pointLightCount == 0u) {
        return;
    }

    if (groupIndex == 0u) {
        g_minDepthUint   = 0x7F7FFFFFu;
        g_maxDepthUint   = 0u;
        g_tileDepthMask  = 0u;
        g_tileLightCount = 0u;

        float2 tileMinUv = float2(gid.xy * 16u) * invResolution;
        float2 tileMaxUv = float2((gid.xy + 1u) * 16u) * invResolution;
        float2 ndcMin = tileMinUv * 2.0f - 1.0f;
        float2 ndcMax = tileMaxUv * 2.0f - 1.0f;

        // Unproject the 4 tile corners near the far plane (z = 0.99f) to avoid float32
        // cancellation at 4K + narrow FOV, and derive g_viewFwd from full-screen NDC axes.
        float3 p00 = UnprojectClip(float2(ndcMin.x, -ndcMin.y), 0.99f);
        float3 p10 = UnprojectClip(float2(ndcMax.x, -ndcMin.y), 0.99f);
        float3 p01 = UnprojectClip(float2(ndcMin.x, -ndcMax.y), 0.99f);
        float3 p11 = UnprojectClip(float2(ndcMax.x, -ndcMax.y), 0.99f);
        float3 center = 0.25f * (p00 + p10 + p01 + p11);

        float3 fullRight = UnprojectClip(float2(1.0f, 0.0f), 0.99f) - UnprojectClip(float2(-1.0f, 0.0f), 0.99f);
        float3 fullUp    = UnprojectClip(float2(0.0f, 1.0f), 0.99f) - UnprojectClip(float2(0.0f, -1.0f), 0.99f);
        float3 fullCtr   = UnprojectClip(float2(0.0f, 0.0f), 0.99f);

        g_planeN[0] = OrientNormal(cross(p00, p01), center); // Left
        g_planeN[1] = OrientNormal(cross(p11, p10), center); // Right
        g_planeN[2] = OrientNormal(cross(p10, p00), center); // Top
        g_planeN[3] = OrientNormal(cross(p01, p11), center); // Bottom
        g_viewFwd   = OrientNormal(cross(fullRight, fullUp), fullCtr);
    }

    GroupMemoryBarrierWithGroupSync();

    uint2 px = gid.xy * 16u + gtid.xy;
    bool inBounds = (px.x < resolution.x && px.y < resolution.y);
    float rawZ = inBounds ? g_depthTexture.Load(int3(px, 0)).x : 1.0f;
    bool isValidPixel = inBounds && (rawZ < 1.0f);

    float3 relPos = float3(0.0f, 0.0f, 0.0f);
    float  linZ   = 0.0f;
    if (isValidPixel) {
        float2 uv = (float2(px) + 0.5f) * invResolution;
        float2 ndc = uv * 2.0f - 1.0f;
        relPos = UnprojectClip(float2(ndc.x, -ndc.y), rawZ);
        linZ = dot(g_viewFwd, relPos);
        if (linZ > 0.0f) {
            uint zBits = asuint(linZ);
            InterlockedMin(g_minDepthUint, zBits);
            InterlockedMax(g_maxDepthUint, zBits);
        } else {
            isValidPixel = false;
        }
    }

    GroupMemoryBarrierWithGroupSync();

    if (g_maxDepthUint == 0u) {
        return;
    }

    float tileMinD = asfloat(g_minDepthUint);
    float tileMaxD = asfloat(g_maxDepthUint);
    float invRange32 = 32.0f / max(tileMaxD - tileMinD, 1e-4f);

    if (isValidPixel) {
        uint bucket = (uint)clamp(floor((linZ - tileMinD) * invRange32), 0.0f, 31.0f);
        InterlockedOr(g_tileDepthMask, 1u << bucket);
    }

    GroupMemoryBarrierWithGroupSync();

    uint depthMask = g_tileDepthMask;
    uint count = pointLightCount;
    float3 nL = g_planeN[0];
    float3 nR = g_planeN[1];
    float3 nT = g_planeN[2];
    float3 nB = g_planeN[3];
    float3 fwd = g_viewFwd;

    for (uint i = groupIndex; i < count; i += 256u) {
        PointLight light = pointLights[i];
        float radius = rsqrt(max(light.invSqrRadius, 1e-12f)) + light.lineHalfWidth;
        float d = dot(fwd, light.pos);

        if (d + radius >= tileMinD && d - radius <= tileMaxD &&
            dot(nL, light.pos) >= -radius &&
            dot(nR, light.pos) >= -radius &&
            dot(nT, light.pos) >= -radius &&
            dot(nB, light.pos) >= -radius) {
            uint bMin = (uint)clamp(floor(((d - radius) - tileMinD) * invRange32), 0.0f, 31.0f);
            uint bMax = (uint)clamp(floor(((d + radius) - tileMinD) * invRange32), 0.0f, 31.0f);
            uint lightMask = (0xFFFFFFFFu >> (31u - (bMax - bMin))) << bMin;
            if ((lightMask & depthMask) != 0u) {
                uint dst = 0u;
                InterlockedAdd(g_tileLightCount, 1u, dst);
                if (dst < 512u) {
                    g_tileLightIndices[dst] = i;
                }
            }
        }
    }

    GroupMemoryBarrierWithGroupSync();

    uint tileLights = min(g_tileLightCount, 512u);
    if (tileLights == 0u || !isValidPixel) {
        return;
    }

    float4 gb0 = g_gbufferTexture0.Load(int3(px, 0));
    float3 N = normalize(gb0.xyz * 2.0f - 1.0f);
    float specPow = exp2(gb0.w * 11.0f) * 1.443f + 1.443f;
    float specNorm = specPow * 0.086625f + 0.875f;

    float4 gb1 = g_gbufferTexture1.Load(int3(px, 0));
    float4 gb1Sq = gb1 * gb1;
    float3 albedo = gb1Sq.rgb;

    float4 gb2 = g_gbufferTexture2.Load(int3(px, 0));
    int matId = (int)round(gb2.w * 255.0f);

    float3 specColor;
    if (matId == 3) {
        float y16 = (gb1.w * 65280.0f + gb2.y * 255.0f) * (1.0f / 65535.0f);
        float cb = gb2.x;
        float cr = gb2.z;
        float3 srgbF0;
        srgbF0.r = saturate(y16 + 1.574806f * cr - 0.787403f);
        srgbF0.g = saturate(y16 - 0.187323f * cb - 0.468126f * cr + 0.327724f);
        srgbF0.b = saturate(y16 + 1.855599f * cb - 0.927799f);
        specColor = srgbF0 * srgbF0;
    } else {
        specColor = gb1Sq.www;
    }

    float3 Vdir = normalize(relPos);
    bool isSubsurface = (matId == 2);
    bool isFoliage = (matId >= 5);
    float invSubRolloffPlus1 = 1.0f / (subRolloff + 1.0f);
    float2 folThick = float2(1.0f - saturate(gb2.y), 1.0f - saturate(gb2.w - 0.019608f));

    float3 diffAccum = float3(0.0f, 0.0f, 0.0f);
    float3 specAccum = float3(0.0f, 0.0f, 0.0f);

    for (uint li = 0u; li < tileLights; ++li) {
        uint lightIdx = g_tileLightIndices[li];
        PointLight light = pointLights[lightIdx];

        float3 toPx = relPos - light.pos;
        float t = clamp(dot(toPx, light.sideVector.xyz) * light.sideVector.w, -0.5f, 0.5f);
        float3 Lvec = (light.pos + t * light.sideVector.xyz) - relPos;
        float distSq = dot(Lvec, Lvec);
        float att = max(1.0f / (distSq + light.attenuationOffset) + light.threshold, 0.0f);
        if (att <= 0.0f) {
            continue;
        }

        float invDist = rsqrt(max(distSq, 1e-12f));
        float3 L = Lvec * invDist;
        float NdotLRaw = dot(N, L);
        float NdotL = saturate(NdotLRaw);
        float3 directIrrad = light.color * (NdotL * att);
        diffAccum += directIrrad;

        if (NdotL > 0.0f && light.specularScale > 0.0f) {
            float3 H = normalize(L - Vdir);
            float NdotH = saturate(dot(N, H));
            float spec = specNorm * exp2(NdotH * specPow - specPow);
            specAccum += (spec * light.specularScale) * directIrrad;
        }

#if !TWO_UAV
        if (isSubsurface) {
            float wrap = saturate((NdotLRaw + subRolloff) * invSubRolloffPlus1);
            float wrapSmooth = wrap * wrap * (3.0f - 2.0f * wrap);
            float ndlSmooth = NdotL * NdotL * (3.0f - 2.0f * NdotL);
            float subAmt = max(wrapSmooth - ndlSmooth, 0.0f);
            diffAccum += light.subColor * (subAmt * att);
        }
#endif

        if (isFoliage) {
            float3 transVec = N * light.translucencyDistortion + L;
            float VdotT = saturate(dot(-Vdir, -transVec));
            float2 folAtt = exp2(folThick * (light.translucencyPower * -1.442695f));
            float folTerm = (VdotT * light.translucencyScale + light.translucencyAmbient) * (folAtt.x + folAtt.y);
            diffAccum += light.color * (folTerm * att);
        }
    }

#if TWO_UAV
    float3 specOut = specColor * specAccum;
    float nonSssMask = isSubsurface ? 0.0f : 1.0f;
    float3 out0 = albedo * diffAccum + specOut * nonSssMask;
    if (any(out0 > 0.0f)) {
        outputTexture0[px] = float4(out0, 1.0f);
    }
    if (any(specOut > 0.0f)) {
        outputTexture1[px] = float4(specOut, 1.0f);
    }
#else
    float3 out0 = albedo * diffAccum + specColor * specAccum;
    if (any(out0 > 0.0f)) {
        outputTexture0[px] = float4(out0, 1.0f);
    }
#endif
}
)HLSL";

constexpr D3D_SHADER_MACRO kMacrosOneUav[] = {
    {"TWO_UAV", "0"},
    {nullptr, nullptr},
};
constexpr D3D_SHADER_MACRO kMacrosTwoUav[] = {
    {"TWO_UAV", "1"},
    {nullptr, nullptr},
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_dispatchMidHook{};
std::atomic<uint32_t>         g_activeCalls{0u};
std::atomic<bool>             g_installed{false};
std::atomic<bool>             g_intelPatchApplied{false};
std::atomic<bool>             g_loggedActive{false};

SRWLOCK              g_shaderLock = SRWLOCK_INIT;
ID3D11Device*        g_cachedDevice = nullptr;
ID3D11ComputeShader* g_csOneUav = nullptr;
ID3D11ComputeShader* g_csTwoUav = nullptr;
bool                 g_compileFailed = false;

void ReleaseShadersLocked() noexcept {
    SafeRelease(g_csTwoUav);
    SafeRelease(g_csOneUav);
    g_cachedDevice = nullptr;
}

bool EnsureShadersReady(ID3D11DeviceContext* d3dCtx, bool twoUav, ID3D11ComputeShader*& outCs) noexcept {
    outCs = nullptr;
    if (!d3dCtx) {
        return false;
    }

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (!dev) {
        return false;
    }

    AcquireSRWLockExclusive(&g_shaderLock);
    if (g_cachedDevice != dev) {
        ReleaseShadersLocked();
        g_cachedDevice  = dev;
        g_compileFailed = false;
    }

    if (!g_compileFailed && (g_csOneUav == nullptr || g_csTwoUav == nullptr)) {
        ID3DBlob* blob1 = nullptr;
        ID3DBlob* blob2 = nullptr;
        const bool ok1 = CompileHlslShader(
            "TiledLightsFix",
            kDeferredPointLightCsHlsl,
            sizeof(kDeferredPointLightCsHlsl) - 1u,
            "CS_DeferredPointLight_1UAV",
            "CS_DeferredPointLight",
            "cs_5_0",
            blob1,
            kMacrosOneUav);
        const bool ok2 = ok1 && CompileHlslShader(
            "TiledLightsFix",
            kDeferredPointLightCsHlsl,
            sizeof(kDeferredPointLightCsHlsl) - 1u,
            "CS_DeferredPointLight_2UAV",
            "CS_DeferredPointLight",
            "cs_5_0",
            blob2,
            kMacrosTwoUav);

        bool created = false;
        if (ok1 && ok2 && blob1 && blob2) {
            const HRESULT hr1 = dev->CreateComputeShader(
                blob1->GetBufferPointer(), blob1->GetBufferSize(), nullptr, &g_csOneUav);
            const HRESULT hr2 = SUCCEEDED(hr1)
                ? dev->CreateComputeShader(blob2->GetBufferPointer(), blob2->GetBufferSize(), nullptr, &g_csTwoUav)
                : E_FAIL;
            created = SUCCEEDED(hr1) && SUCCEEDED(hr2) && g_csOneUav && g_csTwoUav;
        }
        SafeRelease(blob2);
        SafeRelease(blob1);

        if (!created) {
            SafeRelease(g_csTwoUav);
            SafeRelease(g_csOneUav);
            g_compileFailed = true;
            ru::log::Warn("TiledLightsFix: failed to compile/create replacement compute shaders; falling back to stock CS.");
        }
    }

    ID3D11ComputeShader* chosen = twoUav ? g_csTwoUav : g_csOneUav;
    if (chosen) {
        chosen->AddRef();
        outCs = chosen;
    }
    ReleaseSRWLockExclusive(&g_shaderLock);
    dev->Release();
    return outCs != nullptr;
}

void OnDrawTiledCsDispatchMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);

    const uintptr_t renderCtx = ctx.rcx;
    const uintptr_t passParams = ctx.r14;
    const uintptr_t lightRenderer = ctx.r15;
    if (!ru::seh::IsPlausibleUserPtr(renderCtx) ||
        !ru::seh::IsPlausibleUserPtr(passParams) ||
        !ru::seh::IsPlausibleUserPtr(lightRenderer)) {
        return;
    }

    // Only replace non-MSAA Texture2D 4-MRT permutations (f9f34547 1-UAV / 2db676e3 2-UAV SSSS).
    // Verified at 0x1406DE11C..0x1406DE14B: perm = (([wrs+0x188] << 4 | [wrs+0xA0]) << 1) | twoUav.
    // Retail NFS Rivals uses GBufferLayout (+0x188) = 1 (layout 2 is split-specular 2-MRT).
    uintptr_t wrsAddr = 0u;
    uint32_t msaaCount = 0u;
    uint32_t gbufLayout = 0u;
    if (!ru::seh::SafeReadPtr(lightRenderer + kOffLightRendererWrs, wrsAddr) ||
        !ru::seh::IsPlausibleUserPtr(wrsAddr) ||
        !ru::seh::SafeReadU32(wrsAddr + kOffWrsMultisampleCount, msaaCount) ||
        !ru::seh::SafeReadU32(wrsAddr + kOffWrsGBufferLayout, gbufLayout) ||
        msaaCount > 1u ||
        (gbufLayout & 0xFFFFu) >= 2u) {
        return;
    }

    uint32_t shaderId = 0u;
    uintptr_t d3dCtxPtr = 0u;
    uint8_t twoUavFlag = 0u;
    if (!ru::seh::SafeReadU32(renderCtx + kOffDx11CtxShaderId, shaderId) ||
        shaderId != kShaderIdDeferredPointLightCs ||
        !ru::seh::SafeReadPtr(renderCtx + kOffDx11CtxD3dContext, d3dCtxPtr) ||
        !ru::seh::IsPlausibleUserPtr(d3dCtxPtr) ||
        !ru::seh::SafeReadU8(passParams + kOffPassParamsTwoUav, twoUavFlag)) {
        return;
    }

    auto* d3dCtx = reinterpret_cast<ID3D11DeviceContext*>(d3dCtxPtr);
    ID3D11ShaderResourceView* srv0 = nullptr;
    d3dCtx->CSGetShaderResources(0u, 1u, &srv0);
    bool isTexture2D = false;
    if (srv0 != nullptr) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srv0->GetDesc(&srvDesc);
        isTexture2D = (srvDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D);
        srv0->Release();
    }
    if (!isTexture2D) {
        return;
    }

    ID3D11ComputeShader* replacementCs = nullptr;
    if (!EnsureShadersReady(d3dCtx, twoUavFlag != 0u, replacementCs)) {
        return;
    }

    d3dCtx->CSSetShader(replacementCs, nullptr, 0u);
    replacementCs->Release();

    // Invalidate Dx11RenderContext's cached CS wrapper pointer so subsequent setComputeShader
    // calls never skip CSSetShader thinking the stock shader is still bound.
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(renderCtx + kOffDx11CtxCachedCs, 0ULL);

    if (!g_loggedActive.exchange(true, std::memory_order_acq_rel)) {
        ru::log::Info("TiledLightsFix: optimized DeferredPointLightCS active (6-plane + 2.5D Z-mask, %s).",
                      twoUavFlag != 0u ? "2-UAV SSSS" : "1-UAV");
    }
}

} // namespace

void InstallTiledLightsFix() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    bool anyInstalled = false;

    // 1. Un-blacklist Intel Arc GPUs (0x8086) in WorldRenderer::validateSettings.
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrIntelBlacklistCmp,
            kAddrValidateSettingsBegin,
            kAddrValidateSettingsEnd,
            "TiledLightsFix::validateSettings",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrIntelBlacklistCmp,
            kExpectedIntelBlacklist,
            sizeof(kExpectedIntelBlacklist),
            "TiledLightsFix::intelBlacklist")) {
        if (ru::mem::PatchBytesVerified(
                kAddrIntelBlacklistJne,
                kExpectedIntelJne,
                kPatchedIntelJmp,
                sizeof(kPatchedIntelJmp),
                "TiledLightsFix::unblacklistIntel")) {
            g_intelPatchApplied.store(true, std::memory_order_release);
            anyInstalled = true;
            ru::log::Info("TiledLightsFix: un-blacklisted Intel GPUs (0x8086) for tiled compute point lights @ 0x%llX.",
                          static_cast<unsigned long long>(kAddrIntelBlacklistJne));
        }
    }

    // 2. Hook LightRenderer::drawTiledLightsCs dispatch to bind optimized 1-UAV / 2-UAV CS.
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawTiledCsDispatchCall,
            kAddrDrawTiledCsChunkBegin,
            kAddrDrawTiledCsChunkEnd,
            "TiledLightsFix::drawTiledLightsCs",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeCalls, 200);
        if (tx.AddMidVerified(
                g_dispatchMidHook,
                kAddrDrawTiledCsDispatchCall,
                kSigDrawTiledCsDispatch,
                sizeof(kSigDrawTiledCsDispatch),
                &OnDrawTiledCsDispatchMid,
                "TiledLightsFix::dispatch")) {
            tx.Commit();
            anyInstalled = true;
            PrecompileHlslShaderAsync(
                "TiledLightsFix",
                kDeferredPointLightCsHlsl,
                sizeof(kDeferredPointLightCsHlsl) - 1u,
                "CS_DeferredPointLight_1UAV",
                "CS_DeferredPointLight",
                "cs_5_0",
                kMacrosOneUav);
            PrecompileHlslShaderAsync(
                "TiledLightsFix",
                kDeferredPointLightCsHlsl,
                sizeof(kDeferredPointLightCsHlsl) - 1u,
                "CS_DeferredPointLight_2UAV",
                "CS_DeferredPointLight",
                "cs_5_0",
                kMacrosTwoUav);
            ru::log::Info("TiledLightsFix: armed DeferredPointLightCS replacement @ 0x%llX.",
                          static_cast<unsigned long long>(kAddrDrawTiledCsDispatchCall));
        } else {
            tx.Rollback();
            ru::log::Warn("TiledLightsFix: drawTiledLightsCs dispatch verification failed; rolled back.");
        }
    }

    if (!anyInstalled) {
        g_installed.store(false, std::memory_order_release);
    }
}

void ShutdownTiledLightsFix() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_dispatchMidHook) {
        (void)g_dispatchMidHook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
        g_dispatchMidHook->reset();
    }

    if (g_intelPatchApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)ru::mem::PatchBytes(kAddrIntelBlacklistJne, kExpectedIntelJne, sizeof(kExpectedIntelJne));
    }

    AcquireSRWLockExclusive(&g_shaderLock);
    ReleaseShadersLocked();
    g_compileFailed = false;
    ReleaseSRWLockExclusive(&g_shaderLock);
    g_loggedActive.store(false, std::memory_order_release);
}

} // namespace ru::display
