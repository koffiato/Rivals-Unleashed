// SPDX-License-Identifier: MIT
#include "profiler/BufferViewer.h"
#include "profiler/HudOverlay.h"

#include "core/Logger.h"
#include "core/Memory.h"
#include "core/RuntimeState.h"
#include "display/D3d11Helpers.h"
#include "display/MotionVectors.h"
#include "display/Vbao.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ru::profiler {
namespace {

using ru::mem::SafeRelease;

constexpr char kBufferViewerHlsl[] = R"(
cbuffer BufferViewerCB : register(b0) {
    uint   gMode;
    float  gMvScale;
    float2 gDims;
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
    } else if (gMode == 4u) {
        float ao = saturate(gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).x);
        rgb = ao.xxx;
    } else if (gMode == 5u) {
        float z = s0.x;
        float logZ = isfinite(z) ? saturate(log2(1.0f + max(z, 0.0f)) * (1.0f / 12.0f)) : 1.0f;
        rgb = logZ.xxx;
    } else if (gMode == 6u) {
        rgb = IsSkyDepth(input.uv) ? kSkyMaskColor : s0.rgb;
        if (input.uv.x < 0.22f && input.uv.y > 0.78f) {
            float2 pipUv = float2(input.uv.x / 0.22f, (input.uv.y - 0.78f) / 0.22f);
            float4 pipGb0 = gTex0.SampleLevel(gPointClamp, pipUv, 0.0f);
            rgb = IsSkyDepth(pipUv) ? kSkyMaskColor : pipGb0.aaa;
            if (input.uv.x > 0.218f || input.uv.y < 0.782f) {
                rgb = float3(0.90f, 0.90f, 0.90f);
            }
        }
    } else if (gMode == 7u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            float3 linAlb = max(s0.rgb * s0.rgb, 1e-6f);
            rgb = pow(linAlb, 1.0f / 2.2f);
        }
    } else if (gMode == 8u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            uint matId = (uint)round(saturate(s0.w) * 255.0f);
            float3 matCol = MatIdToColor(matId);
            float ao = (matId == 3u) ? 1.0f : lerp(0.45f, 1.0f, saturate(s0.x));
            rgb = matCol * ao;
        }
    } else if (gMode == 9u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            float3 hdr = max(s0.rgb, 0.0f);
            hdr = isfinite(hdr) ? hdr : float3(0.0f, 0.0f, 0.0f);
            float3 tm = hdr / (1.0f + hdr);
            rgb = pow(max(tm, 1e-6f), 1.0f / 2.2f);
        }
    }

    return float4(saturate(rgb), 1.0f);
}
)";

struct alignas(16) BufferViewerCB {
    uint32_t mode    = 0u;
    float    mvScale = 0.25f;
    float    dims[2]{};
};
static_assert(sizeof(BufferViewerCB) == 16u);

std::atomic<int>          g_mode{static_cast<int>(BufferViewMode::Off)};
std::atomic<bool>         g_shuttingDown{false};
std::atomic<uint32_t>     g_activeCalls{0u};
SRWLOCK                   g_viewerLock = SRWLOCK_INIT;

ID3D11Device*             g_dev        = nullptr;
ID3D11VertexShader*       g_vs         = nullptr;
ID3D11PixelShader*        g_ps         = nullptr;
ID3D11Buffer*             g_cb            = nullptr;
ID3D11SamplerState*       g_sampler       = nullptr;
ID3D11SamplerState*       g_linearSampler = nullptr;
ID3D11BlendState*         g_blend         = nullptr;
ID3D11RasterizerState*    g_rast       = nullptr;
ID3D11DepthStencilState*  g_depth      = nullptr;
bool                      g_initFailed = false;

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

void ReleaseResourcesLocked() noexcept {
    SafeRelease(g_depth);
    SafeRelease(g_rast);
    SafeRelease(g_blend);
    SafeRelease(g_linearSampler);
    SafeRelease(g_sampler);
    SafeRelease(g_cb);
    SafeRelease(g_ps);
    SafeRelease(g_vs);
    SafeRelease(g_dev);
    g_initFailed = false;
}

bool EnsureResources(ID3D11Device* dev) noexcept {
    if (g_dev == dev && g_vs != nullptr && g_ps != nullptr) {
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
    const size_t srcLen = sizeof(kBufferViewerHlsl) - 1u;
    if (!ru::display::CompileHlslShader("BufferViewer", kBufferViewerHlsl, srcLen, "BufferViewer.hlsl", "VS_BufferViewer", "vs_5_0", vsBlob) ||
        !ru::display::CompileHlslShader("BufferViewer", kBufferViewerHlsl, srcLen, "BufferViewer.hlsl", "PS_BufferViewer", "ps_5_0", psBlob)) {
        SafeRelease(vsBlob);
        SafeRelease(psBlob);
        ReleaseResourcesLocked();
        g_initFailed = true;
        return false;
    }

    HRESULT hr = dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_vs);
    if (SUCCEEDED(hr)) {
        hr = dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_ps);
    }
    SafeRelease(vsBlob);
    SafeRelease(psBlob);
    if (FAILED(hr) || g_vs == nullptr || g_ps == nullptr) {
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
    ID3D11ShaderResourceView* psSrvs[2]{};
    ID3D11SamplerState*       psSamps[2]{};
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
        ctx->PSGetShaderResources(0, 2, psSrvs);
        ctx->PSGetSamplers(0, 2, psSamps);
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
        ctx->PSSetShaderResources(0, 2, psSrvs);
        ctx->PSSetSamplers(0, 2, psSamps);
        psCbs.RestorePS(ctx, 0);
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
        SafeRelease(psSrvs[0]);
        SafeRelease(psSrvs[1]);
        SafeRelease(psSamps[0]);
        SafeRelease(psSamps[1]);
    }
};

void ApplyConsumerFlagsForMode(BufferViewMode mode) noexcept {
    const int idx = static_cast<int>(mode);
    const bool needMvConsumer = (mode != BufferViewMode::Off && mode != BufferViewMode::AmbientOcclusion);
    const bool needDynTag     = (mode == BufferViewMode::MvDynamicVsCam);
    const bool needDbgSrvs    = (idx >= static_cast<int>(BufferViewMode::LinearDepth));

    ru::display::SetDynamicTagDebugActive(needDynTag);
    ru::display::SetDebugSrvsCaptureActive(needDbgSrvs);
    ru::display::SetMvConsumerActive(ru::display::MvConsumer::ProfilerViewer, needMvConsumer);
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
        case BufferViewMode::AmbientOcclusion:     return "Ambient Occlusion";
        case BufferViewMode::LinearDepth:          return "Linear Depth (R32F)";
        case BufferViewMode::Gb0NormalsSmoothness: return "GB0 Normals/Smooth";
        case BufferViewMode::Gb1Albedo:            return "GB1 Albedo";
        case BufferViewMode::Gb2MatIdAo:           return "GB2 MatID/Baked AO";
        case BufferViewMode::Gb3GiEmissive:        return "GB3 GI/Emissive";
        default:                                   return "Unknown";
    }
}

void RenderBufferViewer(void* swapChainPtr) noexcept {
    const BufferViewMode mode = GetBufferViewMode();
    if (mode == BufferViewMode::Off || swapChainPtr == nullptr || ru::state::IsPhotoModeActive()) {
        return;
    }

    ViewerCallGuard guard;
    if (!guard.entered) {
        return;
    }

    const int modeIdx = static_cast<int>(mode);
    ID3D11ShaderResourceView* srv0      = nullptr;
    ID3D11ShaderResourceView* srv1      = nullptr;
    ID3D11ShaderResourceView* ownedSrv0 = nullptr;
    uint32_t srcW = 0u;
    uint32_t srcH = 0u;

    if (modeIdx >= 1 && modeIdx <= 3) {
        const auto res = ru::display::GetMotionVectorViewResources(0u);
        srcW = res.width;
        srcH = res.height;
        if (res.valid) {
            if (mode == BufferViewMode::MvHsvDirMag) {
                srv0 = res.mvSrv;
            } else if (mode == BufferViewMode::MvDynamicVsCam) {
                srv0 = res.mvSrv;
                srv1 = res.dynamicTagSrv;
            } else if (mode == BufferViewMode::ReactiveMask) {
                srv0 = res.reactiveSrv;
            }
        }
        const bool ready = (mode == BufferViewMode::MvDynamicVsCam) ? (srv0 != nullptr && srv1 != nullptr) : (srv0 != nullptr);
        if (!ready) {
            UpdateHudBannerForMode(mode, true);
            return;
        }
    } else if (mode == BufferViewMode::AmbientOcclusion) {
        const auto aoDbg = ru::display::GetVbaoDebugSrv();
        if (!aoDbg.valid || aoDbg.aoSrv == nullptr) {
            UpdateHudBannerForMode(mode, true);
            return;
        }
        srv0      = aoDbg.aoSrv;
        ownedSrv0 = aoDbg.aoSrv;
        srcW      = aoDbg.width;
        srcH      = aoDbg.height;
    } else {
        const auto dbg = ru::display::GetViewDebugSrvs(0u);
        srcW = dbg.width;
        srcH = dbg.height;
        if (mode == BufferViewMode::LinearDepth) {
            srv0 = dbg.linearDepthSrv;
        } else if (modeIdx >= 6 && modeIdx <= 9) {
            srv0 = dbg.gbufferSrvs[modeIdx - 6];
            srv1 = dbg.rawDepthSrv;
        }
        if (srv0 == nullptr || srcW == 0u || srcH == 0u) {
            UpdateHudBannerForMode(mode, true);
            return;
        }
    }

    UpdateHudBannerForMode(mode, false);

    auto* swapChain = static_cast<IDXGISwapChain*>(swapChainPtr);
    ID3D11Device* dev = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
        SafeRelease(ownedSrv0);
        return;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (ctx == nullptr) {
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        return;
    }

    ID3D11Texture2D* backbuf = nullptr;
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))) || backbuf == nullptr) {
        SafeRelease(ctx);
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        return;
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    backbuf->GetDesc(&bbDesc);
    if (bbDesc.Width == 0u || bbDesc.Height == 0u || !EnsureResources(dev)) {
        SafeRelease(backbuf);
        SafeRelease(ctx);
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        return;
    }

    ID3D11RenderTargetView* rtv = nullptr;
    const HRESULT rtvHr = dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
    SafeRelease(backbuf);
    if (FAILED(rtvHr) || rtv == nullptr) {
        SafeRelease(ctx);
        SafeRelease(dev);
        SafeRelease(ownedSrv0);
        return;
    }

    BufferViewerCB cbData{};
    cbData.mode    = static_cast<uint32_t>(modeIdx);
    cbData.mvScale = 0.25f;
    cbData.dims[0] = static_cast<float>(srcW);
    cbData.dims[1] = static_cast<float>(srcH);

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
}

void ShutdownBufferViewer() noexcept {
    g_mode.store(static_cast<int>(BufferViewMode::Off), std::memory_order_release);
    ru::display::SetDynamicTagDebugActive(false);
    ru::display::SetDebugSrvsCaptureActive(false);
    ru::display::SetMvConsumerActive(ru::display::MvConsumer::ProfilerViewer, false);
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
}

} // namespace ru::profiler
