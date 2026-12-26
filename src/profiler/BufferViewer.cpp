// SPDX-License-Identifier: MIT
#include "profiler/BufferViewer.h"
#include "profiler/HudOverlay.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "display/D3d11Helpers.h"
#include "profiler/ProfilerHostClient.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ru::profiler {
namespace {

using ru::mem::SafeRelease;

constexpr uint32_t kMvConsumerProfilerViewer = 1u << 1;
constexpr uint8_t  kAaFsr3                   = 6u;
constexpr uint8_t  kAaFsr4                   = 7u;

bool IsFidelityFxTemporalUpscalerMode(uint8_t mode) noexcept {
    return mode == kAaFsr3 || mode == kAaFsr4;
}

constexpr char kBufferViewerHlsl[] = R"(
cbuffer BufferViewerCB : register(b0) {
    uint   gMode;
    float  gMvScale;
    float2 gDims;
    uint   gSubMode;
    uint   gHasSrv1;
    float2 gJitterUvOffset;
};

Texture2D<float4> gTex0 : register(t0);
Texture2D<float4> gTex1 : register(t1);
SamplerState      gPointClamp  : register(s0);
SamplerState      gLinearClamp : register(s1);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VS_BufferViewer(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2u, vid & 2u);
    o.uv  = uv;
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return o;
}

float3 HsvToRgb(float3 hsv) {
    float4 K = float4(1.0f, 2.0f / 3.0f, 1.0f / 3.0f, 3.0f);
    float3 p = abs(frac(hsv.xxx + K.xyz) * 6.0f - K.www);
    return hsv.z * lerp(K.xxx, saturate(p - K.xxx), hsv.y);
}

float3 MvToHsvColor(float2 mvUv, float2 dims) {
    float2 mvPx = mvUv * dims;
    float mag = length(mvPx);
    if (mag <= 0.005f) {
        return float3(0.0f, 0.0f, 0.0f);
    }
    float angle = atan2(mvPx.y, mvPx.x);
    float hue = frac(angle * (1.0f / 6.28318530718f) + 1.0f);
    float val = saturate(log2(1.0f + mag) * 0.20f);
    return HsvToRgb(float3(hue, 0.95f, val));
}

float3 ReactiveHeatmap(float r) {
    float t = saturate(r);
    if (t < 0.005f) {
        return float3(0.02f, 0.02f, 0.04f);
    }
    float3 c0 = float3(0.05f, 0.25f, 0.85f);
    float3 c1 = float3(0.10f, 0.85f, 0.90f);
    float3 c2 = float3(0.95f, 0.85f, 0.15f);
    float3 c3 = float3(1.00f, 0.20f, 0.15f);
    if (t < 0.33f) {
        return lerp(c0, c1, t * 3.0f);
    }
    if (t < 0.66f) {
        return lerp(c1, c2, (t - 0.33f) * 3.0f);
    }
    return lerp(c2, c3, (t - 0.66f) * 2.941176f);
}

float3 MatIdToColor(uint matId) {
    if (matId == 0u) return float3(0.75f, 0.75f, 0.75f);
    if (matId == 1u) return float3(0.25f, 0.85f, 0.95f);
    if (matId == 2u) return float3(1.00f, 0.55f, 0.20f);
    if (matId == 3u) return float3(0.95f, 0.25f, 0.85f);
    if (matId == 4u) return float3(0.95f, 0.90f, 0.25f);
    float t = saturate((float)(matId - 5u) * (1.0f / 250.0f));
    return lerp(float3(0.10f, 0.42f, 0.16f), float3(0.45f, 0.98f, 0.35f), t);
}

bool IsSkyDepth(float2 uv) {
    float rawD = gTex1.SampleLevel(gPointClamp, uv, 0.0f).x;
    return asuint(rawD) >= 0x3F7FFFEFu;
}

float4 PS_BufferViewer(VSOut input) : SV_Target {
    float4 s0 = gTex0.SampleLevel(gPointClamp, input.uv, 0.0f);
    float3 rgb = float3(0.0f, 0.0f, 0.0f);
    float alpha = 1.0f;
    const float3 kSkyMaskColor = float3(0.03f, 0.04f, 0.06f);

    if (gMode == 1u) {
        rgb = MvToHsvColor(s0.xy, gDims);
    } else if (gMode == 2u) {
        float3 hsv = MvToHsvColor(s0.xy, gDims);
        float tag = gTex1.SampleLevel(gPointClamp, input.uv, 0.0f).x;
        if (tag > 0.5f) {
            rgb = lerp(float3(1.0f, 0.28f, 0.12f), max(hsv, float3(0.35f, 0.12f, 0.10f)), 0.55f);
        } else {
            rgb = lerp(float3(0.05f, 0.08f, 0.14f), hsv * 0.45f, 0.60f);
        }
    } else if (gMode == 3u) {
        float r = gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).x;
        rgb = ReactiveHeatmap(r);
    } else if (gMode == 5u) {
        float ao = saturate(gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).x);
        rgb = ao.xxx;
    } else if (gMode == 6u) {
        float z = s0.x;
        float logZ = isfinite(z) ? saturate(log2(1.0f + max(z, 0.0f)) * (1.0f / 12.0f)) : 1.0f;
        rgb = logZ.xxx;
    } else if (gMode == 7u) {
        rgb = IsSkyDepth(input.uv) ? kSkyMaskColor : s0.rgb;
        if (input.uv.x < 0.22f && input.uv.y > 0.78f) {
            float2 pipUv = float2(input.uv.x / 0.22f, (input.uv.y - 0.78f) / 0.22f);
            float4 pipGb0 = gTex0.SampleLevel(gPointClamp, pipUv, 0.0f);
            rgb = IsSkyDepth(pipUv) ? kSkyMaskColor : pipGb0.aaa;
            if (input.uv.x > 0.218f || input.uv.y < 0.782f) {
                rgb = float3(0.90f, 0.90f, 0.90f);
            }
        }
    } else if (gMode == 8u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            float3 linAlb = max(s0.rgb * s0.rgb, 1e-6f);
            rgb = pow(linAlb, 1.0f / 2.2f);
        }
    } else if (gMode == 9u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            uint matId = (uint)round(saturate(s0.w) * 255.0f);
            float3 matCol = MatIdToColor(matId);
            float ao = (matId == 3u) ? 1.0f : lerp(0.45f, 1.0f, saturate(s0.x));
            rgb = matCol * ao;
        }
    } else if (gMode == 10u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            float3 hdr = max(s0.rgb, 0.0f);
            hdr = isfinite(hdr) ? hdr : float3(0.0f, 0.0f, 0.0f);
            float3 tm = hdr / (1.0f + hdr);
            rgb = pow(max(tm, 1e-6f), 1.0f / 2.2f);
        }
    } else if (gMode == 11u) {
        float3 c = gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).rgb;
        if (gSubMode == 1u) {
            c = max(c, 0.0f);
            c = all(isfinite(c)) ? c : float3(0.0f, 0.0f, 0.0f);
            float3 tm = c / (1.0f + c);
            rgb = pow(max(tm, 1e-6f), 1.0f / 2.2f);
        } else {
            rgb = saturate(c);
        }
    } else if (gMode == 12u) {
        float2 uv1 = saturate(input.uv + gJitterUvOffset);
        float3 a = gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).rgb;
        float3 b = gTex1.SampleLevel(gLinearClamp, uv1, 0.0f).rgb;
        if (gSubMode == 1u) {
            a = max(a, 0.0f);
            a = all(isfinite(a)) ? a : float3(0.0f, 0.0f, 0.0f);
            a = pow(max(a / (1.0f + a), 1e-6f), 1.0f / 2.2f);
            b = max(b, 0.0f);
            b = all(isfinite(b)) ? b : float3(0.0f, 0.0f, 0.0f);
            b = pow(max(b / (1.0f + b), 1e-6f), 1.0f / 2.2f);
        } else {
            a = saturate(a);
            b = saturate(b);
        }
        float3 diff = abs(a - b);
        float mag = max(diff.r, max(diff.g, diff.b));
        float lumA = dot(a, float3(0.2126f, 0.7152f, 0.0722f));
        float vis = smoothstep(0.015f, 0.20f, mag);
        float3 heat = ReactiveHeatmap(saturate((mag - 0.015f) * 6.0f));
        rgb = lerp((lumA * 0.18f).xxx, heat, vis);
    }

    return float4(saturate(rgb), alpha);
}
)";

constexpr char kMbTileOverlayHlsl[] = R"(
Buffer<uint> g_tileList : register(t0);

cbuffer MbTileOverlayCB : register(b0) {
    uint2  g_frameDims;
    uint   g_bucket;
    float  g_pad0;
    float4 g_tileColor;
};

struct MbTileOut {
    float4 svPos   : SV_Position;
    float2 localUv : TEXCOORD0;
};

MbTileOut VS_MbTileOverlay(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    MbTileOut o;
    uint packed = g_tileList[iid];
    uint tx = packed & 0xFFFFu;
    uint ty = packed >> 16u;
    float x0 = float(tx * 16u);
    float y0 = float(ty * 16u);
    float x1 = float(min((tx + 1u) * 16u, g_frameDims.x));
    float y1 = float(min((ty + 1u) * 16u, g_frameDims.y));
    float2 px = float2(((vid & 1u) != 0u) ? x1 : x0, ((vid & 2u) != 0u) ? y1 : y0);
    float2 uv = px / float2(g_frameDims);
    o.svPos   = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    o.localUv = (px - float2(x0, y0)) * (1.0f / 16.0f);
    return o;
}

float4 PS_MbTileOverlay(MbTileOut input) : SV_Target0 {
    float3 rgb   = g_tileColor.rgb;
    float  alpha = g_tileColor.a;
    float2 dPx   = min(input.localUv, 1.0f - input.localUv) / max(fwidth(input.localUv), 1e-5f);
    if (min(dPx.x, dPx.y) < 0.75f) {
        rgb *= 0.45f;
        alpha = max(alpha, 0.55f);
    }
    return float4(saturate(rgb), alpha);
}
)";

constexpr char kHlslVelocityTagPs[] = R"(
#if DEPTH_SHELL
Texture2D<float> g_sceneDepth : register(t0);
#endif

struct PSIn {
    float4 svPos   : SV_Position;
    float3 currUvW : TEXCOORD0;
    float3 prevUvW : TEXCOORD1;
    float2 clipZW  : TEXCOORD2;
};

struct PSOut {
    float2 mv  : SV_Target0;
    float  tag : SV_Target1;
};

PSOut PS_VelocityTagOut(PSIn input) {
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
    PSOut o;
    o.mv  = prevUv - currUv;
    o.tag = 1.0f;
    return o;
}
)";

constexpr uint32_t kMbBucketCount = 9u;

struct alignas(16) MbTileOverlayCB {
    uint32_t frameDims[2]{};
    uint32_t bucket = 0u;
    float    pad0   = 0.0f;
    float    tileColor[4]{};
};
static_assert(sizeof(MbTileOverlayCB) == 32u);

// GPU-load heatmap palette: dark tint (idle T0) -> blue/teal/emerald (T1 2/4/6/8p) -> yellow/orange/red/magenta (T2 2/4/6/8p).
constexpr float kMbLoadPalette[kMbBucketCount][4] = {
    { 0.06f, 0.08f, 0.14f, 0.22f },
    { 0.08f, 0.28f, 0.72f, 0.38f },
    { 0.05f, 0.50f, 0.78f, 0.44f },
    { 0.06f, 0.72f, 0.68f, 0.48f },
    { 0.14f, 0.84f, 0.42f, 0.50f },
    { 0.88f, 0.90f, 0.16f, 0.54f },
    { 1.00f, 0.62f, 0.08f, 0.60f },
    { 1.00f, 0.24f, 0.14f, 0.64f },
    { 1.00f, 0.06f, 0.58f, 0.68f },
};

struct alignas(16) BufferViewerCB {
    uint32_t mode    = 0u;
    float    mvScale = 0.25f;
    float    dims[2]{};
    uint32_t subMode = 0u;
    uint32_t hasSrv1 = 0u;
    float    jitterUvOffset[2]{};
};
static_assert(sizeof(BufferViewerCB) == 32u);

std::atomic<int>          g_mode{static_cast<int>(BufferViewMode::Off)};
std::atomic<bool>         g_shuttingDown{false};
std::atomic<uint32_t>     g_activeCalls{0u};
SRWLOCK                   g_viewerLock = SRWLOCK_INIT;

ID3D11Device*             g_dev        = nullptr;
ID3D11VertexShader*       g_vs         = nullptr;
ID3D11PixelShader*        g_ps         = nullptr;
ID3D11VertexShader*       g_vsMbTile   = nullptr;
ID3D11PixelShader*        g_psMbTile   = nullptr;
ID3D11Buffer*             g_cb            = nullptr;
ID3D11Buffer*             g_cbMbTile      = nullptr;
ID3D11Buffer*             g_mbArgsReadback[2]{};
bool                      g_mbArgsPending[2]{};
uint32_t                  g_mbArgsSlot    = 0u;
uint32_t                  g_mbCounts[kMbBucketCount]{};
bool                      g_mbCountsValid = false;
std::atomic<bool>         g_mbOverlayReset{false};
ID3D11SamplerState*       g_sampler       = nullptr;
ID3D11SamplerState*       g_linearSampler = nullptr;
ID3D11BlendState*         g_blend         = nullptr;
ID3D11BlendState*         g_alphaBlend    = nullptr;
ID3D11RasterizerState*    g_rast       = nullptr;
ID3D11DepthStencilState*  g_depth      = nullptr;
bool                      g_initFailed = false;

SRWLOCK                   g_tagDebugLock  = SRWLOCK_INIT;
ID3D11Device*             g_dynTagDev     = nullptr;
ID3D11Texture2D*          g_dynTagTex     = nullptr;
ID3D11RenderTargetView*   g_dynTagRtv     = nullptr;
ID3D11ShaderResourceView* g_dynTagSrv     = nullptr;
uint32_t                  g_dynTagW       = 0u;
uint32_t                  g_dynTagH       = 0u;
ID3D11PixelShader*        g_psVelTag[2]{};
bool                      g_tagInitFailed = false;

void ReleaseTagDebugResourcesLocked() noexcept {
    SafeRelease(g_dynTagSrv);
    SafeRelease(g_dynTagRtv);
    SafeRelease(g_dynTagTex);
    SafeRelease(g_psVelTag[0]);
    SafeRelease(g_psVelTag[1]);
    SafeRelease(g_dynTagDev);
    g_dynTagW       = 0u;
    g_dynTagH       = 0u;
    g_tagInitFailed = false;
}

ru::RuProfilerStageBTagTargets StageBTagDebugCallback(void* devPtr, uint32_t width, uint32_t height) noexcept {
    ru::RuProfilerStageBTagTargets out{};
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        GetBufferViewMode() != BufferViewMode::MvDynamicVsCam ||
        devPtr == nullptr || width == 0u || height == 0u) {
        return out;
    }

    auto* dev = static_cast<ID3D11Device*>(devPtr);
    AcquireSRWLockExclusive(&g_tagDebugLock);
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        GetBufferViewMode() != BufferViewMode::MvDynamicVsCam) {
        ReleaseSRWLockExclusive(&g_tagDebugLock);
        return out;
    }

    if (g_dynTagDev != dev) {
        ReleaseTagDebugResourcesLocked();
        g_dynTagDev = dev;
        g_dynTagDev->AddRef();
    }
    if (g_tagInitFailed) {
        ReleaseSRWLockExclusive(&g_tagDebugLock);
        return out;
    }

    if (g_psVelTag[0] == nullptr || g_psVelTag[1] == nullptr) {
        SafeRelease(g_psVelTag[0]);
        SafeRelease(g_psVelTag[1]);
        bool ok = true;
        for (uint32_t t = 0u; t < 2u && ok; ++t) {
            const D3D_SHADER_MACRO m[] = {
                {"DEPTH_SHELL", (t != 0u) ? "1" : "0"},
                {nullptr, nullptr},
            };
            ID3DBlob* blob = nullptr;
            ok = ru::display::CompileHlslShader(
                "BufferViewer", kHlslVelocityTagPs, sizeof(kHlslVelocityTagPs) - 1u,
                "VelocityTagPs.hlsl", "PS_VelocityTagOut", "ps_5_0", blob, m);
            if (ok) {
                ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_psVelTag[t]));
                SafeRelease(blob);
            }
        }
        if (!ok || g_psVelTag[0] == nullptr || g_psVelTag[1] == nullptr) {
            SafeRelease(g_psVelTag[0]);
            SafeRelease(g_psVelTag[1]);
            g_tagInitFailed = true;
            ReleaseSRWLockExclusive(&g_tagDebugLock);
            return out;
        }
    }

    if (g_dynTagTex == nullptr || g_dynTagRtv == nullptr || g_dynTagSrv == nullptr ||
        g_dynTagW != width || g_dynTagH != height) {
        SafeRelease(g_dynTagSrv);
        SafeRelease(g_dynTagRtv);
        SafeRelease(g_dynTagTex);
        g_dynTagW = 0u;
        g_dynTagH = 0u;

        D3D11_TEXTURE2D_DESC td{};
        td.Width            = width;
        td.Height           = height;
        td.MipLevels        = 1u;
        td.ArraySize        = 1u;
        td.Format           = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_dynTagTex)) ||
            FAILED(dev->CreateRenderTargetView(g_dynTagTex, nullptr, &g_dynTagRtv)) ||
            FAILED(dev->CreateShaderResourceView(g_dynTagTex, nullptr, &g_dynTagSrv))) {
            SafeRelease(g_dynTagSrv);
            SafeRelease(g_dynTagRtv);
            SafeRelease(g_dynTagTex);
            ReleaseSRWLockExclusive(&g_tagDebugLock);
            return out;
        }
        g_dynTagW = width;
        g_dynTagH = height;
    }

    g_dynTagRtv->AddRef();
    g_psVelTag[0]->AddRef();
    g_psVelTag[1]->AddRef();
    out.tagRtv   = g_dynTagRtv;
    out.psOpaque = g_psVelTag[0];
    out.psShell  = g_psVelTag[1];
    out.active   = true;
    ReleaseSRWLockExclusive(&g_tagDebugLock);
    return out;
}

struct ViewerCallGuard {
    bool entered = false;

    ViewerCallGuard() noexcept {
        if (g_shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        AcquireSRWLockShared(&g_viewerLock);
        if (g_shuttingDown.load(std::memory_order_acquire)) {
            ReleaseSRWLockShared(&g_viewerLock);
            return;
        }
        g_activeCalls.fetch_add(1u, std::memory_order_acq_rel);
        entered = true;
    }

    ~ViewerCallGuard() noexcept {
        if (entered) {
            g_activeCalls.fetch_sub(1u, std::memory_order_acq_rel);
            ReleaseSRWLockShared(&g_viewerLock);
        }
    }

    ViewerCallGuard(const ViewerCallGuard&) = delete;
    ViewerCallGuard& operator=(const ViewerCallGuard&) = delete;
};

void ResetMbReadbackStateLocked() noexcept {
    g_mbArgsPending[0] = false;
    g_mbArgsPending[1] = false;
    g_mbArgsSlot       = 0u;
    std::memset(g_mbCounts, 0, sizeof(g_mbCounts));
    g_mbCountsValid    = false;
}

void ReleaseResourcesLocked() noexcept {
    SafeRelease(g_depth);
    SafeRelease(g_rast);
    SafeRelease(g_alphaBlend);
    SafeRelease(g_blend);
    SafeRelease(g_linearSampler);
    SafeRelease(g_sampler);
    SafeRelease(g_mbArgsReadback[0]);
    SafeRelease(g_mbArgsReadback[1]);
    ResetMbReadbackStateLocked();
    SafeRelease(g_cbMbTile);
    SafeRelease(g_cb);
    SafeRelease(g_psMbTile);
    SafeRelease(g_vsMbTile);
    SafeRelease(g_ps);
    SafeRelease(g_vs);
    SafeRelease(g_dev);
    g_initFailed = false;
}

bool EnsureResources(ID3D11Device* dev) noexcept {
    if (g_dev == dev && g_vs != nullptr && g_ps != nullptr &&
        g_vsMbTile != nullptr && g_psMbTile != nullptr) {
        return true;
    }
    if (g_dev == dev && g_initFailed) {
        return false;
    }
    ReleaseResourcesLocked();
    g_dev = dev;
    g_dev->AddRef();

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* mbVsBlob = nullptr;
    ID3DBlob* mbPsBlob = nullptr;
    const size_t srcLen = sizeof(kBufferViewerHlsl) - 1u;
    const size_t mbLen  = sizeof(kMbTileOverlayHlsl) - 1u;
    if (!ru::display::CompileHlslShader("BufferViewer", kBufferViewerHlsl, srcLen, "BufferViewer.hlsl", "VS_BufferViewer", "vs_5_0", vsBlob) ||
        !ru::display::CompileHlslShader("BufferViewer", kBufferViewerHlsl, srcLen, "BufferViewer.hlsl", "PS_BufferViewer", "ps_5_0", psBlob) ||
        !ru::display::CompileHlslShader("BufferViewer", kMbTileOverlayHlsl, mbLen, "MbTileOverlay.hlsl", "VS_MbTileOverlay", "vs_5_0", mbVsBlob) ||
        !ru::display::CompileHlslShader("BufferViewer", kMbTileOverlayHlsl, mbLen, "MbTileOverlay.hlsl", "PS_MbTileOverlay", "ps_5_0", mbPsBlob)) {
        SafeRelease(vsBlob);
        SafeRelease(psBlob);
        SafeRelease(mbVsBlob);
        SafeRelease(mbPsBlob);
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    HRESULT hr = dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_vs);
    if (SUCCEEDED(hr)) {
        hr = dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_ps);
    }
    if (SUCCEEDED(hr)) {
        hr = dev->CreateVertexShader(mbVsBlob->GetBufferPointer(), mbVsBlob->GetBufferSize(), nullptr, &g_vsMbTile);
    }
    if (SUCCEEDED(hr)) {
        hr = dev->CreatePixelShader(mbPsBlob->GetBufferPointer(), mbPsBlob->GetBufferSize(), nullptr, &g_psMbTile);
    }
    SafeRelease(vsBlob);
    SafeRelease(psBlob);
    SafeRelease(mbVsBlob);
    SafeRelease(mbPsBlob);
    if (FAILED(hr) || g_vs == nullptr || g_ps == nullptr || g_vsMbTile == nullptr || g_psMbTile == nullptr) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth      = sizeof(BufferViewerCB);
    cbd.Usage          = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &g_cb))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    cbd.ByteWidth = sizeof(MbTileOverlayCB);
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &g_cbMbTile))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    for (uint32_t i = 0u; i < 2u; ++i) {
        D3D11_BUFFER_DESC sbd{};
        sbd.ByteWidth      = kMbBucketCount * 16u;
        sbd.Usage          = D3D11_USAGE_STAGING;
        sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateBuffer(&sbd, nullptr, &g_mbArgsReadback[i]))) {
            ReleaseResourcesLocked();
            g_initFailed = true;
            return false;
        }
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    if (FAILED(dev->CreateSamplerState(&sd, &g_sampler))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(dev->CreateSamplerState(&sd, &g_linearSampler))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable           = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bd, &g_blend))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_BLEND_DESC abd{};
    abd.RenderTarget[0].BlendEnable           = TRUE;
    abd.RenderTarget[0].SrcBlend              = D3D11_BLEND_SRC_ALPHA;
    abd.RenderTarget[0].DestBlend             = D3D11_BLEND_INV_SRC_ALPHA;
    abd.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
    abd.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
    abd.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ZERO;
    abd.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
    abd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&abd, &g_alphaBlend))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode        = D3D11_FILL_SOLID;
    rd.CullMode        = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(dev->CreateRasterizerState(&rd, &g_rast))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable    = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(dev->CreateDepthStencilState(&dsd, &g_depth))) {
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    return true;
}

struct SavedViewerState {
    ID3D11RasterizerState*    rast       = nullptr;
    ID3D11BlendState*         blend      = nullptr;
    FLOAT                     blendFac[4]{};
    UINT                      sampleMask = 0u;
    ID3D11DepthStencilState*  depth      = nullptr;
    UINT                      stencilRef = 0u;
    UINT                      vpCount    = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT            vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    ID3D11RenderTargetView*   rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView*   dsv        = nullptr;
    ID3D11InputLayout*        layout     = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  topo       = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader*       vs         = nullptr;
    ID3D11PixelShader*        ps         = nullptr;
    ID3D11GeometryShader*     gs         = nullptr;
    ID3D11HullShader*         hs         = nullptr;
    ID3D11DomainShader*       ds         = nullptr;
    ID3D11ShaderResourceView* vsSrvs[1]{};
    ID3D11ShaderResourceView* psSrvs[2]{};
    ID3D11SamplerState*       psSamps[2]{};
    ru::display::SavedConstantBuffers<1> vsCbs{};
    ru::display::SavedConstantBuffers<1> psCbs{};

    void Save(ID3D11DeviceContext* ctx) noexcept {
        ctx->RSGetState(&rast);
        ctx->OMGetBlendState(&blend, blendFac, &sampleMask);
        ctx->OMGetDepthStencilState(&depth, &stencilRef);
        ctx->RSGetViewports(&vpCount, vps);
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ctx->IAGetInputLayout(&layout);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        ctx->VSGetShaderResources(0, 1, vsSrvs);
        ctx->PSGetShaderResources(0, 2, psSrvs);
        ctx->PSGetSamplers(0, 2, psSamps);
        vsCbs.SaveVS(ctx, 0);
        psCbs.SavePS(ctx, 0);
    }

    void Restore(ID3D11DeviceContext* ctx) noexcept {
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        ctx->RSSetViewports(vpCount, vps);
        ctx->RSSetState(rast);
        ctx->OMSetBlendState(blend, blendFac, sampleMask);
        ctx->OMSetDepthStencilState(depth, stencilRef);
        ctx->IASetInputLayout(layout);
        ctx->IASetPrimitiveTopology(topo);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        ctx->HSSetShader(hs, nullptr, 0);
        ctx->DSSetShader(ds, nullptr, 0);
        ctx->VSSetShaderResources(0, 1, vsSrvs);
        ctx->PSSetShaderResources(0, 2, psSrvs);
        ctx->PSSetSamplers(0, 2, psSamps);
        vsCbs.RestoreVS(ctx, 0);
        psCbs.RestorePS(ctx, 0);
        vsCbs.Release();
        psCbs.Release();

        for (auto*& rtv : rtvs) { SafeRelease(rtv); }
        SafeRelease(dsv);
        SafeRelease(rast);
        SafeRelease(blend);
        SafeRelease(depth);
        SafeRelease(layout);
        SafeRelease(vs);
        SafeRelease(ps);
        SafeRelease(gs);
        SafeRelease(hs);
        SafeRelease(ds);
        SafeRelease(vsSrvs[0]);
        SafeRelease(psSrvs[0]);
        SafeRelease(psSrvs[1]);
        SafeRelease(psSamps[0]);
        SafeRelease(psSamps[1]);
    }
};

void ApplyConsumerFlagsForMode(BufferViewMode mode) noexcept {
    const int idx = static_cast<int>(mode);
    const bool needMvConsumer =
        (mode == BufferViewMode::MvHsvDirMag) ||
        (mode == BufferViewMode::MvDynamicVsCam) ||
        (mode == BufferViewMode::ReactiveMask) ||
        (idx >= static_cast<int>(BufferViewMode::LinearDepth) &&
         idx <= static_cast<int>(BufferViewMode::Gb3GiEmissive));
    const bool needDynTag      = (mode == BufferViewMode::MvDynamicVsCam);
    const bool needDbgSrvs     = (idx >= static_cast<int>(BufferViewMode::LinearDepth) &&
                                  idx <= static_cast<int>(BufferViewMode::Gb3GiEmissive));
    const bool needTemporalDbg = (mode == BufferViewMode::ReactiveMask ||
                                  mode == BufferViewMode::UpscaledOutput ||
                                  mode == BufferViewMode::UpscalerDiff ||
                                  mode == BufferViewMode::FsrDebugView);
    const bool needFsrDebugView = (mode == BufferViewMode::FsrDebugView);

    const auto* api = GetActiveProfilerHostApi();
    if (needDynTag) {
        if (api != nullptr && api->setStageBTagDebugHook != nullptr) {
            api->setStageBTagDebugHook(&StageBTagDebugCallback);
        }
    } else {
        if (api != nullptr && api->setStageBTagDebugHook != nullptr) {
            api->setStageBTagDebugHook(nullptr);
        }
        AcquireSRWLockExclusive(&g_tagDebugLock);
        ReleaseTagDebugResourcesLocked();
        ReleaseSRWLockExclusive(&g_tagDebugLock);
    }
    if (mode != BufferViewMode::MotionBlurTiles) {
        g_mbOverlayReset.store(true, std::memory_order_release);
    }
    if (api != nullptr) {
        if (api->setDebugSrvsCaptureActive != nullptr) {
            api->setDebugSrvsCaptureActive(needDbgSrvs);
        }
        if (api->setTemporalDebugSrvsCaptureActive != nullptr) {
            api->setTemporalDebugSrvsCaptureActive(needTemporalDbg);
        }
        if (api->setFsrDebugViewActive != nullptr) {
            api->setFsrDebugViewActive(needFsrDebugView);
        }
        if (api->setMvConsumerActive != nullptr) {
            api->setMvConsumerActive(kMvConsumerProfilerViewer, needMvConsumer);
        }
    }
}

const char* AaNameForBanner(uint8_t mode, const ru::RuProfilerHostApi* api) noexcept {
    switch (mode) {
        case 0u: return "OFF";
        case 1u: return "FXAA-L";
        case 2u: return "FXAA-M";
        case 3u: return "FXAA";
        case 4u: return "SMAA";
        case 5u: return "SMAA T2x";
        case kAaFsr3:
            return (api != nullptr && api->getFsrDisplayName != nullptr) ? api->getFsrDisplayName(kAaFsr3) : "FSR 3";
        case kAaFsr4:
            return (api != nullptr && api->getFsrDisplayName != nullptr) ? api->getFsrDisplayName(kAaFsr4) : "FSR 4";
        default: return "Unknown";
    }
}

const char* PresetNameForBanner(uint8_t preset) noexcept {
    switch (preset) {
        case 0u: return "NativeAA";
        case 1u: return "Quality";
        case 2u: return "Balanced";
        case 3u: return "Perf";
        case 4u: return "UltraPerf";
        default: return "Custom";
    }
}

void FormatTelemetryBannerTag(
    const ru::RuProfilerUpscalerTelemetry& telem,
    const ru::RuProfilerHostApi* api,
    char (&outBuf)[80]) noexcept {
    char modePart[32]{};
    if (telem.fsr1ConditionalActive) {
        std::snprintf(modePart, sizeof(modePart), "%s+FSR1", AaNameForBanner(telem.effectiveAa, api));
    } else {
        std::snprintf(modePart, sizeof(modePart), "%s", AaNameForBanner(telem.effectiveAa, api));
    }

    char scalePart[24]{};
    if (IsFidelityFxTemporalUpscalerMode(telem.effectiveAa)) {
        std::snprintf(scalePart, sizeof(scalePart), "%s", PresetNameForBanner(telem.preset));
    } else {
        const int pct = static_cast<int>(std::lround(telem.effectiveScaleFactor * 100.0f));
        std::snprintf(scalePart, sizeof(scalePart), "%d%%", pct);
    }

    std::snprintf(outBuf, sizeof(outBuf), "%s %s", modePart, scalePart);
}

struct UpscalerDebugSrvsGuard {
    const ru::RuProfilerHostApi*    api  = nullptr;
    ru::RuProfilerUpscalerDebugSrvs srvs{};
    bool valid = false;

    ~UpscalerDebugSrvsGuard() noexcept {
        if (valid && api != nullptr && api->releaseUpscalerDebugSrvs != nullptr) {
            api->releaseUpscalerDebugSrvs(&srvs);
        }
    }
};

bool TryQuerySrvDimensions(ID3D11ShaderResourceView* srv, uint32_t& outW, uint32_t& outH) noexcept {
    outW = 0u;
    outH = 0u;
    if (srv == nullptr) {
        return false;
    }
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (res == nullptr) {
        return false;
    }
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex != nullptr) {
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        outW = td.Width;
        outH = td.Height;
        tex->Release();
    }
    res->Release();
    return (outW > 0u && outH > 0u);
}

void UpdateHudBannerForMode(BufferViewMode mode, bool waiting) noexcept {
    if (mode == BufferViewMode::Off) {
        SetHudBufferBanner("");
        return;
    }
    char banner[160]{};
    const int idx = static_cast<int>(mode);
    const int maxIdx = static_cast<int>(BufferViewMode::Count) - 1;
    const char* name = GetBufferViewModeName(mode);
    if (waiting) {
        std::snprintf(banner, sizeof(banner), "F7 [%d/%d] %s (no view)", idx, maxIdx, name);
    } else {
        std::snprintf(banner, sizeof(banner), "F7 [%d/%d] %s", idx, maxIdx, name);
    }
    SetHudBufferBanner(banner);
}

} // namespace

void StepBufferViewMode(int delta) noexcept {
    constexpr int kCount = static_cast<int>(BufferViewMode::Count);
    const int prev = g_mode.load(std::memory_order_acquire);
    int next = (prev + delta) % kCount;
    if (next < 0) {
        next += kCount;
    }
    g_mode.store(next, std::memory_order_release);

    const auto mode = static_cast<BufferViewMode>(next);
    ApplyConsumerFlagsForMode(mode);
    UpdateHudBannerForMode(mode, false);
    if (mode == BufferViewMode::Off) {
        ShowHudToast("Buffer Viewer: Off", 1.5);
    }
}

BufferViewMode GetBufferViewMode() noexcept {
    return static_cast<BufferViewMode>(g_mode.load(std::memory_order_acquire));
}

const char* GetBufferViewModeName(BufferViewMode mode) noexcept {
    switch (mode) {
        case BufferViewMode::Off:                  return "Off";
        case BufferViewMode::MvHsvDirMag:          return "MV HSV Dir+Mag";
        case BufferViewMode::MvDynamicVsCam:       return "Dynamic vs Cam MVs";
        case BufferViewMode::ReactiveMask:         return "Reactive Mask (R8)";
        case BufferViewMode::MotionBlurTiles:      return "MB Tiles (T0/T1/T2)";
        case BufferViewMode::AmbientOcclusion:     return "Ambient Occlusion";
        case BufferViewMode::LinearDepth:          return "Linear Depth (R32F)";
        case BufferViewMode::Gb0NormalsSmoothness: return "GB0 Normals/Smooth";
        case BufferViewMode::Gb1Albedo:            return "GB1 Albedo";
        case BufferViewMode::Gb2MatIdAo:           return "GB2 MatID/Baked AO";
        case BufferViewMode::Gb3GiEmissive:        return "GB3 GI/Emissive";
        case BufferViewMode::UpscaledOutput:       return "Upscaled Output";
        case BufferViewMode::UpscalerDiff:         return "Upscaler Diff (6x)";
        case BufferViewMode::FsrDebugView:         return "FSR Debug View";
        default:                                   return "Unknown";
    }
}

void RenderBufferViewer(void* swapChainPtr) noexcept {
    const auto* api = GetActiveProfilerHostApi();
    const BufferViewMode mode = GetBufferViewMode();
    if (api == nullptr || mode == BufferViewMode::Off || swapChainPtr == nullptr || HostIsPhotoModeActive()) {
        return;
    }

    ViewerCallGuard guard;
    if (!guard.entered) {
        return;
    }

    const int modeIdx = static_cast<int>(mode);

    if (mode == BufferViewMode::MotionBlurTiles) {
        ru::RuProfilerMbTileSnapshot snap{};
        if (api->getMotionBlurTileSnapshot != nullptr) {
            api->getMotionBlurTileSnapshot(0u, &snap);
        }
        auto releaseSnap = [&]() noexcept {
            auto* argsBuf = static_cast<ID3D11Buffer*>(snap.tileArgsBuf);
            SafeRelease(argsBuf);
            snap.tileArgsBuf = nullptr;
            for (auto*& srvPtr : snap.tileListSrv) {
                auto* srv = static_cast<ID3D11ShaderResourceView*>(srvPtr);
                SafeRelease(srv);
                srvPtr = nullptr;
            }
        };
        if (!snap.valid) {
            releaseSnap();
            UpdateHudBannerForMode(mode, true);
            return;
        }

        auto* swapChain = static_cast<IDXGISwapChain*>(swapChainPtr);
        ID3D11Device* dev = nullptr;
        if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
            releaseSnap();
            return;
        }
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx == nullptr) {
            SafeRelease(dev);
            releaseSnap();
            return;
        }

        ID3D11Texture2D* backbuf = nullptr;
        if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))) || backbuf == nullptr) {
            SafeRelease(ctx);
            SafeRelease(dev);
            releaseSnap();
            return;
        }

        D3D11_TEXTURE2D_DESC bbDesc{};
        backbuf->GetDesc(&bbDesc);
        if (bbDesc.Width == 0u || bbDesc.Height == 0u || !EnsureResources(dev)) {
            SafeRelease(backbuf);
            SafeRelease(ctx);
            SafeRelease(dev);
            releaseSnap();
            return;
        }

        ID3D11RenderTargetView* rtv = nullptr;
        const HRESULT rtvHr = dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
        SafeRelease(backbuf);
        if (FAILED(rtvHr) || rtv == nullptr) {
            SafeRelease(ctx);
            SafeRelease(dev);
            releaseSnap();
            return;
        }

        if (g_mbOverlayReset.exchange(false, std::memory_order_acq_rel)) {
            ResetMbReadbackStateLocked();
        }

        const uint32_t readSlot = g_mbArgsSlot ^ 1u;
        if (g_mbArgsPending[readSlot]) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(ctx->Map(g_mbArgsReadback[readSlot], 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) &&
                mapped.pData != nullptr) {
                const auto* args = static_cast<const uint32_t*>(mapped.pData);
                for (uint32_t b = 0u; b < kMbBucketCount; ++b) {
                    g_mbCounts[b] = args[b * 4u + 1u];
                }
                g_mbCountsValid = true;
                ctx->Unmap(g_mbArgsReadback[readSlot], 0u);
                g_mbArgsPending[readSlot] = false;
            }
        }
        auto* argsBuf = static_cast<ID3D11Buffer*>(snap.tileArgsBuf);
        ctx->CopyResource(g_mbArgsReadback[g_mbArgsSlot], argsBuf);
        g_mbArgsPending[g_mbArgsSlot] = true;
        g_mbArgsSlot ^= 1u;

        if (g_mbCountsValid) {
            const uint32_t total = snap.tileW * snap.tileH;
            auto pct = [total](uint32_t c) -> int {
                return (total > 0u) ? static_cast<int>((static_cast<uint64_t>(c) * 100u + total / 2u) / total) : 0;
            };
            const uint32_t c0  = g_mbCounts[0];
            const uint32_t c12 = g_mbCounts[1];
            const uint32_t c14 = g_mbCounts[2];
            const uint32_t c16 = g_mbCounts[3];
            const uint32_t c18 = g_mbCounts[4];
            const uint32_t c22 = g_mbCounts[5];
            const uint32_t c24 = g_mbCounts[6];
            const uint32_t c26 = g_mbCounts[7];
            const uint32_t c28 = g_mbCounts[8];
            char banner[160]{};
            std::snprintf(
                banner, sizeof(banner),
                "F7 [%d/%d] MB Tiles | T0:%d%% T1:%d%%(%d/%d/%d/%d) T2:%d%%(%d/%d/%d/%d)",
                modeIdx, static_cast<int>(BufferViewMode::Count) - 1,
                pct(c0),
                pct(c12 + c14 + c16 + c18), pct(c12), pct(c14), pct(c16), pct(c18),
                pct(c22 + c24 + c26 + c28), pct(c22), pct(c24), pct(c26), pct(c28));
            SetHudBufferBanner(banner);
        } else {
            UpdateHudBannerForMode(mode, false);
        }

        SavedViewerState saved{};
        saved.Save(ctx);

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(bbDesc.Width), static_cast<float>(bbDesc.Height), 0.0f, 1.0f };
        ctx->RSSetViewports(1u, &vp);
        ctx->OMSetRenderTargets(1u, &rtv, nullptr);
        ctx->RSSetState(g_rast);
        const FLOAT zeroFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
        ctx->OMSetBlendState(g_alphaBlend, zeroFactor, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(g_depth, 0u);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(g_vsMbTile, nullptr, 0u);
        ctx->PSSetShader(g_psMbTile, nullptr, 0u);
        ctx->GSSetShader(nullptr, nullptr, 0u);
        ctx->HSSetShader(nullptr, nullptr, 0u);
        ctx->DSSetShader(nullptr, nullptr, 0u);
        ctx->VSSetConstantBuffers(0u, 1u, &g_cbMbTile);
        ctx->PSSetConstantBuffers(0u, 1u, &g_cbMbTile);

        for (uint32_t b = 0u; b < kMbBucketCount; ++b) {
            MbTileOverlayCB cb{};
            cb.frameDims[0] = snap.width;
            cb.frameDims[1] = snap.height;
            cb.bucket       = b;
            std::memcpy(cb.tileColor, kMbLoadPalette[b], sizeof(cb.tileColor));
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(ctx->Map(g_cbMbTile, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData != nullptr) {
                std::memcpy(mapped.pData, &cb, sizeof(cb));
                ctx->Unmap(g_cbMbTile, 0u);
                auto* tileSrv = static_cast<ID3D11ShaderResourceView*>(snap.tileListSrv[b]);
                ctx->VSSetShaderResources(0u, 1u, &tileSrv);
                ctx->DrawInstancedIndirect(argsBuf, b * 16u);
            }
        }

        ID3D11ShaderResourceView* nullVsSrv = nullptr;
        ctx->VSSetShaderResources(0u, 1u, &nullVsSrv);
        saved.Restore(ctx);

        SafeRelease(rtv);
        SafeRelease(ctx);
        SafeRelease(dev);
        releaseSnap();
        return;
    }

    ID3D11ShaderResourceView* srv0      = nullptr;
    ID3D11ShaderResourceView* srv1      = nullptr;
    ID3D11ShaderResourceView* ownedSrv0 = nullptr;
    ID3D11ShaderResourceView* ownedSrv1 = nullptr;
    uint32_t srcW    = 0u;
    uint32_t srcH    = 0u;
    uint32_t subMode = 0u;
    uint32_t hasSrv1 = 0u;
    UpscalerDebugSrvsGuard upDbg{ api };
    if ((mode == BufferViewMode::ReactiveMask ||
         mode == BufferViewMode::UpscaledOutput ||
         mode == BufferViewMode::UpscalerDiff) &&
        api->getUpscalerDebugSrvs != nullptr) {
        upDbg.valid = api->getUpscalerDebugSrvs(&upDbg.srvs);
    }

    if (modeIdx >= 1 && modeIdx <= 3) {
        ru::RuProfilerMvResources res{};
        if (api->getMotionVectorViewResources != nullptr) {
            api->getMotionVectorViewResources(0u, &res);
        }
        srcW = res.width;
        srcH = res.height;
        if (mode == BufferViewMode::MvHsvDirMag && res.valid) {
            srv0 = static_cast<ID3D11ShaderResourceView*>(res.mvSrv);
        } else if (mode == BufferViewMode::MvDynamicVsCam && res.valid) {
            srv0 = static_cast<ID3D11ShaderResourceView*>(res.mvSrv);
            AcquireSRWLockShared(&g_tagDebugLock);
            if (g_dynTagSrv != nullptr) {
                g_dynTagSrv->AddRef();
                srv1      = g_dynTagSrv;
                ownedSrv1 = g_dynTagSrv;
                hasSrv1   = 1u;
            }
            ReleaseSRWLockShared(&g_tagDebugLock);
        } else if (mode == BufferViewMode::ReactiveMask) {
            if (res.valid && res.reactiveSrv != nullptr) {
                srv0    = static_cast<ID3D11ShaderResourceView*>(res.reactiveSrv);
                subMode = 0u;
            }
            if (srv0 != nullptr && (srcW == 0u || srcH == 0u)) {
                (void)TryQuerySrvDimensions(srv0, srcW, srcH);
            }
        }
        const bool ready = (mode == BufferViewMode::MvDynamicVsCam) ? (srv0 != nullptr && srv1 != nullptr) : (srv0 != nullptr);
        if (!ready) {
            SafeRelease(ownedSrv1);
            UpdateHudBannerForMode(mode, true);
            return;
        }
    } else if (mode == BufferViewMode::AmbientOcclusion) {
        ru::RuProfilerGtaoDebug aoDbg{};
        if (api->getGtaoDebugSrv != nullptr) {
            api->getGtaoDebugSrv(&aoDbg);
        }
        if (!aoDbg.valid || aoDbg.aoSrv == nullptr) {
            UpdateHudBannerForMode(mode, true);
            return;
        }
        srv0      = static_cast<ID3D11ShaderResourceView*>(aoDbg.aoSrv);
        ownedSrv0 = srv0;
        srcW      = aoDbg.width;
        srcH      = aoDbg.height;
    } else if (mode == BufferViewMode::UpscaledOutput) {
        ru::RuProfilerUpscalerTelemetry telem{};
        if (api->getUpscalerTelemetry != nullptr) {
            api->getUpscalerTelemetry(&telem);
        }
        void* rawLdrSrv = nullptr;
        if (telem.fsr1ConditionalActive && upDbg.valid && upDbg.srvs.fsr1OutputSrv != nullptr) {
            srv0    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.fsr1OutputSrv);
            subMode = 0u;
        } else if (api->getUpscaledDisplayLdrInfo != nullptr &&
                   api->getUpscaledDisplayLdrInfo(0u, &rawLdrSrv, nullptr, &srcW, &srcH) &&
                   rawLdrSrv != nullptr) {
            ownedSrv0 = static_cast<ID3D11ShaderResourceView*>(rawLdrSrv);
            srv0      = ownedSrv0;
            subMode   = 0u;
        } else if (upDbg.valid && upDbg.srvs.upscaledHdrSrv != nullptr) {
            srv0    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.upscaledHdrSrv);
            subMode = 1u;
        } else if (upDbg.valid && upDbg.srvs.fsr1OutputSrv != nullptr) {
            srv0    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.fsr1OutputSrv);
            subMode = 0u;
        }
        if (srv0 != nullptr && (srcW == 0u || srcH == 0u)) {
            (void)TryQuerySrvDimensions(srv0, srcW, srcH);
        }
        if (srv0 == nullptr || srcW == 0u || srcH == 0u) {
            SafeRelease(ownedSrv0);
            UpdateHudBannerForMode(mode, true);
            return;
        }
    } else if (mode == BufferViewMode::FsrDebugView) {
        ru::RuProfilerUpscalerTelemetry telem{};
        if (api->getUpscalerTelemetry != nullptr) {
            api->getUpscalerTelemetry(&telem);
        }
        if (!IsFidelityFxTemporalUpscalerMode(telem.effectiveAa)) {
            UpdateHudBannerForMode(mode, true);
            return;
        }
        void* rawLdrSrv = nullptr;
        if (api->getUpscaledDisplayLdrInfo != nullptr &&
            api->getUpscaledDisplayLdrInfo(0u, &rawLdrSrv, nullptr, &srcW, &srcH) &&
            rawLdrSrv != nullptr) {
            ownedSrv0 = static_cast<ID3D11ShaderResourceView*>(rawLdrSrv);
            srv0      = ownedSrv0;
            subMode   = 0u;
        } else if (upDbg.valid && upDbg.srvs.upscaledHdrSrv != nullptr) {
            srv0    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.upscaledHdrSrv);
            subMode = 1u;
        }
        if (srv0 != nullptr && (srcW == 0u || srcH == 0u)) {
            (void)TryQuerySrvDimensions(srv0, srcW, srcH);
        }
        if (srv0 == nullptr || srcW == 0u || srcH == 0u) {
            SafeRelease(ownedSrv0);
            UpdateHudBannerForMode(mode, true);
            return;
        }
    } else if (mode == BufferViewMode::UpscalerDiff) {
        ru::RuProfilerUpscalerTelemetry telem{};
        if (api->getUpscalerTelemetry != nullptr) {
            api->getUpscalerTelemetry(&telem);
        }
        if (upDbg.valid) {
            if (telem.fsr1ConditionalActive &&
                upDbg.srvs.fsr1OutputSrv != nullptr &&
                upDbg.srvs.fsr1InputSrv != nullptr) {
                srv0    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.fsr1OutputSrv);
                srv1    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.fsr1InputSrv);
                subMode = 0u;
            } else if (upDbg.srvs.upscaledHdrSrv != nullptr &&
                       upDbg.srvs.currHdrSrv != nullptr) {
                srv0    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.upscaledHdrSrv);
                srv1    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.currHdrSrv);
                subMode = 1u;
            } else if (upDbg.srvs.fsr1OutputSrv != nullptr && upDbg.srvs.fsr1InputSrv != nullptr) {
                srv0    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.fsr1OutputSrv);
                srv1    = static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.fsr1InputSrv);
                subMode = 0u;
            }
        }
        if (srv0 == nullptr || srv1 == nullptr || !TryQuerySrvDimensions(srv0, srcW, srcH)) {
            UpdateHudBannerForMode(mode, true);
            return;
        }
        hasSrv1 = 1u;
    } else {
        constexpr int kGb0Idx = static_cast<int>(BufferViewMode::Gb0NormalsSmoothness);
        constexpr int kGb3Idx = static_cast<int>(BufferViewMode::Gb3GiEmissive);
        ru::RuProfilerDebugBuffers dbg{};
        if (api->getViewDebugSrvs != nullptr) {
            api->getViewDebugSrvs(0u, &dbg);
        }
        srcW = dbg.width;
        srcH = dbg.height;
        if (mode == BufferViewMode::LinearDepth) {
            srv0 = static_cast<ID3D11ShaderResourceView*>(dbg.linearDepthSrv);
        } else if (modeIdx >= kGb0Idx && modeIdx <= kGb3Idx) {
            srv0 = static_cast<ID3D11ShaderResourceView*>(dbg.gbufferSrvs[modeIdx - kGb0Idx]);
            srv1 = static_cast<ID3D11ShaderResourceView*>(dbg.rawDepthSrv);
            hasSrv1 = (srv1 != nullptr) ? 1u : 0u;
        }
        if (srv0 == nullptr || srcW == 0u || srcH == 0u) {
            UpdateHudBannerForMode(mode, true);
            return;
        }
    }

    if (mode == BufferViewMode::UpscaledOutput ||
        mode == BufferViewMode::UpscalerDiff ||
        mode == BufferViewMode::FsrDebugView) {
        ru::RuProfilerUpscalerTelemetry telem{};
        if (api->getUpscalerTelemetry != nullptr) {
            api->getUpscalerTelemetry(&telem);
        }
        char tag[80]{};
        FormatTelemetryBannerTag(telem, api, tag);
        const uint32_t inW  = (telem.renderWidth > 0u) ? telem.renderWidth : srcW;
        const uint32_t inH  = (telem.renderHeight > 0u) ? telem.renderHeight : srcH;
        const uint32_t outW = (telem.displayWidth > 0u) ? telem.displayWidth : srcW;
        const uint32_t outH = (telem.displayHeight > 0u) ? telem.displayHeight : srcH;
        char banner[160]{};
        if (mode == BufferViewMode::UpscaledOutput) {
            std::snprintf(
                banner,
                sizeof(banner),
                "F7 [%d/%d] Upscaled Output | %s (%ux%u->%ux%u) MIP:%.2f",
                modeIdx,
                static_cast<int>(BufferViewMode::Count) - 1,
                tag,
                inW, inH, outW, outH,
                static_cast<double>(telem.mipBiasApplied));
        } else if (mode == BufferViewMode::FsrDebugView) {
            std::snprintf(
                banner,
                sizeof(banner),
                "F7 [%d/%d] FSR Debug View | %s (%ux%u->%ux%u)",
                modeIdx,
                static_cast<int>(BufferViewMode::Count) - 1,
                tag,
                inW, inH, outW, outH);
        } else {
            std::snprintf(
                banner,
                sizeof(banner),
                "F7 [%d/%d] Upscaler Diff (6x) | %s (%ux%u vs %ux%u)",
                modeIdx,
                static_cast<int>(BufferViewMode::Count) - 1,
                tag,
                inW, inH, outW, outH);
        }
        SetHudBufferBanner(banner);
    } else {
        UpdateHudBannerForMode(mode, false);
    }

    auto* swapChain = static_cast<IDXGISwapChain*>(swapChainPtr);
    ID3D11Device* dev = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
        SafeRelease(ownedSrv0);
        SafeRelease(ownedSrv1);
        return;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (ctx == nullptr) {
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        SafeRelease(ownedSrv1);
        return;
    }

    ID3D11Texture2D* backbuf = nullptr;
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))) || backbuf == nullptr) {
        SafeRelease(ctx);
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        SafeRelease(ownedSrv1);
        return;
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    backbuf->GetDesc(&bbDesc);
    if (bbDesc.Width == 0u || bbDesc.Height == 0u || !EnsureResources(dev)) {
        SafeRelease(backbuf);
        SafeRelease(ctx);
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        SafeRelease(ownedSrv1);
        return;
    }

    ID3D11RenderTargetView* rtv = nullptr;
    const HRESULT rtvHr = dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
    SafeRelease(backbuf);
    if (FAILED(rtvHr) || rtv == nullptr) {
        SafeRelease(ctx);
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        SafeRelease(ownedSrv1);
        return;
    }

    BufferViewerCB cbData{};
    cbData.mode    = (mode == BufferViewMode::FsrDebugView)
        ? static_cast<uint32_t>(BufferViewMode::UpscaledOutput)
        : static_cast<uint32_t>(modeIdx);
    cbData.mvScale = 0.25f;
    cbData.dims[0] = static_cast<float>(srcW);
    cbData.dims[1] = static_cast<float>(srcH);
    cbData.subMode = subMode;
    cbData.hasSrv1 = hasSrv1;
    if (mode == BufferViewMode::UpscalerDiff && subMode == 1u &&
        upDbg.valid && srv1 == static_cast<ID3D11ShaderResourceView*>(upDbg.srvs.currHdrSrv)) {
        const uint32_t jW = (upDbg.srvs.renderWidth > 0u) ? upDbg.srvs.renderWidth : srcW;
        const uint32_t jH = (upDbg.srvs.renderHeight > 0u) ? upDbg.srvs.renderHeight : srcH;
        if (jW > 0u && jH > 0u) {
            float jxPx = 0.0f;
            float jyPx = 0.0f;
            if (api->getLastRenderedJitterPx != nullptr) {
                api->getLastRenderedJitterPx(&jxPx, &jyPx);
            }
            cbData.jitterUvOffset[0] = -jxPx / static_cast<float>(jW);
            cbData.jitterUvOffset[1] = +jyPx / static_cast<float>(jH);
        }
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(ctx->Map(g_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData != nullptr) {
        std::memcpy(mapped.pData, &cbData, sizeof(cbData));
        ctx->Unmap(g_cb, 0);

        SavedViewerState saved{};
        saved.Save(ctx);

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(bbDesc.Width), static_cast<float>(bbDesc.Height), 0.0f, 1.0f };
        ctx->RSSetViewports(1u, &vp);
        ctx->OMSetRenderTargets(1u, &rtv, nullptr);
        ctx->RSSetState(g_rast);
        const FLOAT zeroFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
        ctx->OMSetBlendState(g_blend, zeroFactor, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(g_depth, 0u);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(g_vs, nullptr, 0u);
        ctx->PSSetShader(g_ps, nullptr, 0u);
        ctx->GSSetShader(nullptr, nullptr, 0u);
        ctx->HSSetShader(nullptr, nullptr, 0u);
        ctx->DSSetShader(nullptr, nullptr, 0u);
        ctx->PSSetConstantBuffers(0u, 1u, &g_cb);
        ID3D11ShaderResourceView* srvs[2] = { srv0, srv1 };
        ctx->PSSetShaderResources(0u, 2u, srvs);
        ID3D11SamplerState* samps[2] = { g_sampler, g_linearSampler };
        ctx->PSSetSamplers(0u, 2u, samps);

        ctx->Draw(3u, 0u);

        ID3D11ShaderResourceView* nullSrvs[2]{ nullptr, nullptr };
        ctx->PSSetShaderResources(0u, 2u, nullSrvs);

        saved.Restore(ctx);
    }

    SafeRelease(rtv);
    SafeRelease(ctx);
    SafeRelease(dev);
    SafeRelease(ownedSrv0);
    SafeRelease(ownedSrv1);
}

void ShutdownBufferViewer() noexcept {
    if (const auto* api = GetActiveProfilerHostApi(); api != nullptr) {
        if (api->setStageBTagDebugHook != nullptr) {
            api->setStageBTagDebugHook(nullptr);
        }
        if (api->setDebugSrvsCaptureActive != nullptr) {
            api->setDebugSrvsCaptureActive(false);
        }
        if (api->setTemporalDebugSrvsCaptureActive != nullptr) {
            api->setTemporalDebugSrvsCaptureActive(false);
        }
        if (api->setFsrDebugViewActive != nullptr) {
            api->setFsrDebugViewActive(false);
        }
        if (api->setMvConsumerActive != nullptr) {
            api->setMvConsumerActive(kMvConsumerProfilerViewer, false);
        }
    }
    g_mode.store(static_cast<int>(BufferViewMode::Off), std::memory_order_release);
    SetHudBufferBanner("");

    g_shuttingDown.store(true, std::memory_order_seq_cst);
    AcquireSRWLockExclusive(&g_viewerLock);
    while (g_activeCalls.load(std::memory_order_acquire) != 0u) {
        ReleaseSRWLockExclusive(&g_viewerLock);
        SwitchToThread();
        AcquireSRWLockExclusive(&g_viewerLock);
    }
    ReleaseResourcesLocked();
    ReleaseSRWLockExclusive(&g_viewerLock);

    AcquireSRWLockExclusive(&g_tagDebugLock);
    ReleaseTagDebugResourcesLocked();
    ReleaseSRWLockExclusive(&g_tagDebugLock);
}

} // namespace ru::profiler
