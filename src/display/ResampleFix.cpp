// SPDX-License-Identifier: MIT
#include "display/ResampleFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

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

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

// PostProcessSystem::drawRenderScaleResampleLanczos (0x1405C9690..0x1405C972F)
//   void __fastcall drawRenderScaleResampleLanczos(void* ppDrawCtx, void* srcTex, void* lutTex)
constexpr uintptr_t kAddrDrawRenderScaleResampleLanczos    = 0x1405C9690ULL;
constexpr uintptr_t kAddrDrawRenderScaleResampleLanczosEnd = 0x1405C972FULL;

constexpr uint8_t kSigDrawRenderScaleLanczos[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, // mov qword ptr [rsp+0x08], rbx
    0x48, 0x89, 0x74, 0x24, 0x10, // mov qword ptr [rsp+0x10], rsi
    0x57,                         // push rdi
    0x48, 0x83, 0xEC, 0x50,       // sub rsp, 0x50
};

// Verified Frostbite struct offsets (matched in SmaaT2xFix, DiaphragmDof, and ArOverlayFix):
constexpr uintptr_t kOffPpDrawCtxRenderContext = 0x0030ULL; // Dx11RenderContext*
constexpr uintptr_t kOffDx11CtxD3dContext      = 0x0018ULL; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCurrentRt       = 0x0028ULL; // Dx11RenderTarget*
constexpr uintptr_t kOffDx11RtRtv0             = 0x0028ULL; // ID3D11RenderTargetView* rtv[0]
constexpr uintptr_t kOffDx11TextureSrv         = 0x00B0ULL; // ID3D11ShaderResourceView* m_srv

constexpr uint32_t kMinTextureDim = 16U;
constexpr uint32_t kMaxTextureDim = 16384U;
constexpr uint32_t kLutPhases     = 257U; // 0..256 inclusive for exact [0, 1] endpoints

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
// Constant Buffer & HLSL Shaders (1-Pass Same-Sign Bilinear Scaled Sinc)
// ============================================================================

struct alignas(16) ResampleCB {
    float rcpSrcWidth  = 1.0f;
    float rcpSrcHeight = 1.0f;
    float srcPerDstX   = 1.0f;
    float srcPerDstY   = 1.0f;
};
static_assert(sizeof(ResampleCB) == 16, "ResampleCB size mismatch");

constexpr char kResampleHlsl[] = R"HLSL(
Texture2D<float4> gSrcTex : register(t0);
Texture2D<float4> gLutTex : register(t1);
SamplerState      gLinearClamp : register(s0);

cbuffer ResampleParams : register(b0)
{
    float rcpSrcWidth;
    float rcpSrcHeight;
    float srcPerDstX;
    float srcPerDstY;
};

struct VSOut
{
    float4 pos : SV_Position;
};

VSOut VS_FullscreenTriangle(uint vertexId : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 PS_Resample4x4(VSOut input) : SV_Target
{
    float cx = input.pos.x * srcPerDstX - 0.5;
    float cy = input.pos.y * srcPerDstY - 0.5;
    float bx = floor(cx);
    float by = floor(cy);

    int ix = clamp((int)floor((cx - bx) * 256.0 + 0.5), 0, 256);
    int iy = clamp((int)floor((cy - by) * 256.0 + 0.5), 0, 256);

    float4 ox = gLutTex.Load(int3(ix, 0, 0));
    float4 wx = gLutTex.Load(int3(ix, 1, 0));
    float4 oy = gLutTex.Load(int3(iy, 2, 0));
    float4 wy = gLutTex.Load(int3(iy, 3, 0));

    float4 ux = (bx + ox + 0.5) * rcpSrcWidth;
    float4 uy = (by + oy + 0.5) * rcpSrcHeight;

    float3 row0 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.x), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.x), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.x), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.x), 0).rgb * wx.w;

    float3 row1 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.y), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.y), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.y), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.y), 0).rgb * wx.w;

    float3 row2 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.z), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.z), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.z), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.z), 0).rgb * wx.w;

    float3 row3 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.w), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.w), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.w), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.w), 0).rgb * wx.w;

    float3 acc = row0 * wy.x + row1 * wy.y + row2 * wy.z + row3 * wy.w;
    return float4(saturate(acc), 1.0);
}

float4 PS_Resample3x3(VSOut input) : SV_Target
{
    float cx = input.pos.x * srcPerDstX - 0.5;
    float cy = input.pos.y * srcPerDstY - 0.5;
    float bx = floor(cx);
    float by = floor(cy);

    int ix = clamp((int)floor((cx - bx) * 256.0 + 0.5), 0, 256);
    int iy = clamp((int)floor((cy - by) * 256.0 + 0.5), 0, 256);

    float3 ox = gLutTex.Load(int3(ix, 0, 0)).xyz;
    float3 wx = gLutTex.Load(int3(ix, 1, 0)).xyz;
    float3 oy = gLutTex.Load(int3(iy, 2, 0)).xyz;
    float3 wy = gLutTex.Load(int3(iy, 3, 0)).xyz;

    float3 ux = (bx + ox + 0.5) * rcpSrcWidth;
    float3 uy = (by + oy + 0.5) * rcpSrcHeight;

    float3 row0 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.x), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.x), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.x), 0).rgb * wx.z;

    float3 row1 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.y), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.y), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.y), 0).rgb * wx.z;

    float3 row2 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.z), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.z), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.z), 0).rgb * wx.z;

    float3 acc = row0 * wy.x + row1 * wy.y + row2 * wy.z;
    return float4(saturate(acc), 1.0);
}
)HLSL";

// ============================================================================
// CPU Same-Sign Bilinear-Paired Scaled Windowed-Sinc LUT Builder
// ============================================================================

struct RawTap {
    int   idx = 0;
    float w   = 0.0f;
};

struct BilinTap {
    float coord = 0.0f;
    float w     = 0.0f;
};

float EvalScaledWindowedSinc(float x, float windowPower) noexcept {
    const float ax = std::fabs(x);
    if (ax < 1e-6f) {
        return 1.0f;
    }
    if (ax >= 2.0f) {
        return 0.0f;
    }
    constexpr float kPi = 3.14159265358979323846f;
    const float pix     = kPi * ax;
    const float pixHalf = 0.5f * pix;
    const float sincMain = std::sin(pix) / pix;
    const float sincWin  = (std::max)(0.0f, std::sin(pixHalf) / pixHalf);
    return sincMain * std::pow(sincWin, windowPower);
}

bool BuildAxisBilinearLut(
    float srcPerDst,
    float* outOffsets4,
    float* outWeights4,
    uint32_t& outMaxTaps,
    float& outScale,
    float& outWindowPower) noexcept {
    const float scale = std::clamp((std::max)(1.0f, srcPerDst), 1.0f, 2.0f);
    const float rampT = std::clamp((scale - 1.0f) / 0.25f, 0.0f, 1.0f);
    const float winPow = 1.0f - 0.55f * rampT; // 1.0 upscaling/native -> 0.45 downscaling (>=125%)

    outScale       = scale;
    outWindowPower = winPow;
    outMaxTaps     = 0;

    const float radius = 2.0f * scale;

    for (uint32_t phIdx = 0; phIdx < kLutPhases; ++phIdx) {
        const float ph = static_cast<float>(phIdx) / 256.0f;
        const int firstTap = static_cast<int>(std::ceil(ph - radius));
        const int lastTap  = static_cast<int>(std::floor(ph + radius));

        RawTap rawTaps[16]{};
        size_t rawCount = 0;
        float wSum = 0.0f;

        for (int t = firstTap; t <= lastTap; ++t) {
            const float w = EvalScaledWindowedSinc((static_cast<float>(t) - ph) / scale, winPow);
            if (std::fabs(w) <= 1e-7f) {
                continue;
            }
            if (rawCount >= 16U) {
                return false;
            }
            rawTaps[rawCount++] = RawTap{t, w};
            wSum += w;
        }

        if (rawCount == 0U || std::fabs(wSum) <= 1e-6f) {
            for (int c = 0; c < 4; ++c) {
                outOffsets4[phIdx * 4U + c] = 0.0f;
                outWeights4[phIdx * 4U + c] = (c == 0) ? 1.0f : 0.0f;
            }
            outMaxTaps = (std::max)(outMaxTaps, 1U);
            continue;
        }

        const float invSum = 1.0f / wSum;
        for (size_t i = 0; i < rawCount; ++i) {
            rawTaps[i].w *= invSum;
        }

        BilinTap bTaps[8]{};
        size_t bCount = 0;
        for (size_t i = 0; i < rawCount;) {
            if (bCount >= 8U) {
                return false;
            }
            const RawTap& a = rawTaps[i];
            if (i + 1U < rawCount) {
                const RawTap& b = rawTaps[i + 1U];
                if ((a.w * b.w) > 0.0f && b.idx == (a.idx + 1)) {
                    const float ws = a.w + b.w;
                    bTaps[bCount++] = BilinTap{
                        static_cast<float>(a.idx) + (b.w / ws),
                        ws,
                    };
                    i += 2U;
                    continue;
                }
            }
            bTaps[bCount++] = BilinTap{static_cast<float>(a.idx), a.w};
            i += 1U;
        }

        if (bCount > 4U) {
            return false;
        }
        outMaxTaps = (std::max)(outMaxTaps, static_cast<uint32_t>(bCount));

        for (size_t c = 0; c < 4U; ++c) {
            if (c < bCount) {
                outOffsets4[phIdx * 4U + c] = bTaps[c].coord;
                outWeights4[phIdx * 4U + c] = bTaps[c].w;
            } else {
                outOffsets4[phIdx * 4U + c] = 0.0f;
                outWeights4[phIdx * 4U + c] = 0.0f;
            }
        }
    }

    return true;
}

// ============================================================================
// Hook & D3D11 State (Zero thread_local, Zero std::mutex)
// ============================================================================

ru::NoDestruct<SafetyHookInline> g_drawLanczosHook;
std::atomic<bool>                g_installed{false};
std::atomic<bool>                g_shuttingDown{false};
std::atomic<uint32_t>            g_activeHookCalls{0};

ru::seh::FaultSite g_sehFaultSite{"ResampleFix::ExtractInputs"};

SRWLOCK           g_d3dLock       = SRWLOCK_INIT;
HMODULE           g_d3dCompiler   = nullptr;
ID3D11Device*     g_device        = nullptr;
bool              g_compileFailed = false;

ID3D11VertexShader*      g_vs          = nullptr;
ID3D11PixelShader*       g_ps4x4       = nullptr;
ID3D11PixelShader*       g_ps3x3       = nullptr;
ID3D11Buffer*            g_cb0         = nullptr;
ID3D11SamplerState*      g_linearClamp = nullptr;
ID3D11RasterizerState*   g_rsState     = nullptr;
ID3D11DepthStencilState* g_dsState     = nullptr;
ID3D11BlendState*        g_bsState     = nullptr;

ID3D11Texture2D*          g_lutTex      = nullptr;
ID3D11ShaderResourceView* g_lutSrv      = nullptr;
uint32_t                  g_lutSrcW     = 0;
uint32_t                  g_lutSrcH     = 0;
uint32_t                  g_lutDstW     = 0;
uint32_t                  g_lutDstH     = 0;
uint32_t                  g_lutMaxTapsX = 4;
uint32_t                  g_lutMaxTapsY = 4;
float                     g_lutScaleX   = 1.0f;
float                     g_lutScaleY   = 1.0f;
float                     g_lutPowX     = 1.0f;
float                     g_lutPowY     = 1.0f;

std::atomic<bool> g_hasCachedLut{false};

uint32_t g_lastLoggedSrcW = 0;
uint32_t g_lastLoggedSrcH = 0;
uint32_t g_lastLoggedDstW = 0;
uint32_t g_lastLoggedDstH = 0;

template <typename T>
void SafeRelease(T*& ptr) noexcept {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

void ReleaseLutLocked() noexcept {
    SafeRelease(g_lutSrv);
    SafeRelease(g_lutTex);
    g_lutSrcW     = 0;
    g_lutSrcH     = 0;
    g_lutDstW     = 0;
    g_lutDstH     = 0;
    g_lutMaxTapsX = 4;
    g_lutMaxTapsY = 4;
    g_lutScaleX   = 1.0f;
    g_lutScaleY   = 1.0f;
    g_lutPowX     = 1.0f;
    g_lutPowY     = 1.0f;
    g_hasCachedLut.store(false, std::memory_order_release);
}

void ReleaseAllD3DResourcesLocked() noexcept {
    ReleaseLutLocked();
    SafeRelease(g_bsState);
    SafeRelease(g_dsState);
    SafeRelease(g_rsState);
    SafeRelease(g_linearClamp);
    SafeRelease(g_cb0);
    SafeRelease(g_ps3x3);
    SafeRelease(g_ps4x4);
    SafeRelease(g_vs);
    g_device = nullptr;
}

bool CompileShader(
    FnD3DCompile fnCompile,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob) noexcept {
    outBlob = nullptr;
    ID3DBlob* errors = nullptr;
    // D3DCOMPILE_OPTIMIZATION_LEVEL3 = (1u << 15) = 0x8000
    const HRESULT hr = fnCompile(
        kResampleHlsl,
        sizeof(kResampleHlsl) - 1,
        "ResampleFixSignedBilin.hlsl",
        nullptr,
        nullptr,
        entryPoint,
        target,
        0x8000u,
        0,
        &outBlob,
        &errors);
    if (FAILED(hr) || !outBlob) {
        const char* errText = (errors && errors->GetBufferPointer())
                                  ? static_cast<const char*>(errors->GetBufferPointer())
                                  : "(no compiler message)";
        log::Error("ResampleFix: HLSL compile failed for %s (%s) hr=0x%08lX: %s",
                   entryPoint, target, static_cast<unsigned long>(hr), errText);
        SafeRelease(errors);
        SafeRelease(outBlob);
        return false;
    }
    SafeRelease(errors);
    return true;
}

bool EnsureShadersAndStatesLocked(ID3D11Device* device) noexcept {
    if (!device) {
        return false;
    }
    if (g_device == device && g_vs && g_ps4x4 && g_ps3x3 && g_cb0 &&
        g_linearClamp && g_rsState && g_dsState && g_bsState) {
        return true;
    }
    if (g_compileFailed && g_device == device) {
        return false;
    }

    ReleaseAllD3DResourcesLocked();
    g_device        = device;
    g_compileFailed = false;

    if (!g_d3dCompiler) {
        g_d3dCompiler = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!g_d3dCompiler) {
            log::Error("ResampleFix: failed to load d3dcompiler_47.dll (err=%lu).", GetLastError());
            g_compileFailed = true;
            return false;
        }
    }

    const auto fnCompile = reinterpret_cast<FnD3DCompile>(
        GetProcAddress(g_d3dCompiler, "D3DCompile"));
    if (!fnCompile) {
        log::Error("ResampleFix: D3DCompile export not found in d3dcompiler_47.dll.");
        g_compileFailed = true;
        return false;
    }

    ID3DBlob* vsBlob    = nullptr;
    ID3DBlob* ps4x4Blob = nullptr;
    ID3DBlob* ps3x3Blob = nullptr;
    const bool compiled =
        CompileShader(fnCompile, "VS_FullscreenTriangle", "vs_5_0", vsBlob) &&
        CompileShader(fnCompile, "PS_Resample4x4", "ps_5_0", ps4x4Blob) &&
        CompileShader(fnCompile, "PS_Resample3x3", "ps_5_0", ps3x3Blob);

    if (!compiled) {
        SafeRelease(vsBlob);
        SafeRelease(ps4x4Blob);
        SafeRelease(ps3x3Blob);
        ReleaseAllD3DResourcesLocked();
        g_device        = device;
        g_compileFailed = true;
        return false;
    }

    const HRESULT hrVs    = device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_vs);
    const HRESULT hrPs4x4 = device->CreatePixelShader(ps4x4Blob->GetBufferPointer(), ps4x4Blob->GetBufferSize(), nullptr, &g_ps4x4);
    const HRESULT hrPs3x3 = device->CreatePixelShader(ps3x3Blob->GetBufferPointer(), ps3x3Blob->GetBufferSize(), nullptr, &g_ps3x3);
    SafeRelease(vsBlob);
    SafeRelease(ps4x4Blob);
    SafeRelease(ps3x3Blob);

    if (FAILED(hrVs) || FAILED(hrPs4x4) || FAILED(hrPs3x3) || !g_vs || !g_ps4x4 || !g_ps3x3) {
        log::Error("ResampleFix: shader creation failed (hrVs=0x%08lX, hrPs4=0x%08lX, hrPs3=0x%08lX).",
                   static_cast<unsigned long>(hrVs),
                   static_cast<unsigned long>(hrPs4x4),
                   static_cast<unsigned long>(hrPs3x3));
        ReleaseAllD3DResourcesLocked();
        g_device        = device;
        g_compileFailed = true;
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth      = sizeof(ResampleCB);
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbDesc, nullptr, &g_cb0)) || !g_cb0) {
        log::Error("ResampleFix: failed to create constant buffer cb0.");
        ReleaseAllD3DResourcesLocked();
        g_device        = device;
        g_compileFailed = true;
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MaxLOD         = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sampDesc, &g_linearClamp)) || !g_linearClamp) {
        log::Error("ResampleFix: failed to create linear clamp sampler.");
        ReleaseAllD3DResourcesLocked();
        g_device        = device;
        g_compileFailed = true;
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode        = D3D11_FILL_SOLID;
    rsDesc.CullMode        = D3D11_CULL_NONE;
    rsDesc.ScissorEnable   = FALSE;
    rsDesc.DepthClipEnable = FALSE;
    if (FAILED(device->CreateRasterizerState(&rsDesc, &g_rsState)) || !g_rsState) {
        log::Error("ResampleFix: failed to create rasterizer state.");
        ReleaseAllD3DResourcesLocked();
        g_device        = device;
        g_compileFailed = true;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable   = FALSE;
    dsDesc.StencilEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&dsDesc, &g_dsState)) || !g_dsState) {
        log::Error("ResampleFix: failed to create depth-stencil state.");
        ReleaseAllD3DResourcesLocked();
        g_device        = device;
        g_compileFailed = true;
        return false;
    }

    D3D11_BLEND_DESC bsDesc{};
    bsDesc.RenderTarget[0].BlendEnable           = FALSE;
    bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bsDesc, &g_bsState)) || !g_bsState) {
        log::Error("ResampleFix: failed to create blend state.");
        ReleaseAllD3DResourcesLocked();
        g_device        = device;
        g_compileFailed = true;
        return false;
    }

    log::Info("ResampleFix: compiled 1-pass same-sign bilinear shaders (vs_5_0 + ps_5_0 3x3/4x4).");
    return true;
}

bool EnsureLutLocked(
    ID3D11Device* device,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH) noexcept {
    if (g_lutTex && g_lutSrv &&
        g_lutSrcW == srcW && g_lutSrcH == srcH &&
        g_lutDstW == dstW && g_lutDstH == dstH) {
        return true;
    }

    ReleaseLutLocked();

    const float srcPerDstX = static_cast<float>(srcW) / static_cast<float>(dstW);
    const float srcPerDstY = static_cast<float>(srcH) / static_cast<float>(dstH);

    // 4 rows x 257 phases x 4 floats (row 0=ox, 1=wx, 2=oy, 3=wy) -> 16,448 bytes total
    float lutData[4U * kLutPhases * 4U]{};
    uint32_t maxTapsX = 0;
    uint32_t maxTapsY = 0;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float powX   = 1.0f;
    float powY   = 1.0f;

    if (!BuildAxisBilinearLut(
            srcPerDstX,
            &lutData[0U * kLutPhases * 4U],
            &lutData[1U * kLutPhases * 4U],
            maxTapsX,
            scaleX,
            powX) ||
        !BuildAxisBilinearLut(
            srcPerDstY,
            &lutData[2U * kLutPhases * 4U],
            &lutData[3U * kLutPhases * 4U],
            maxTapsY,
            scaleY,
            powY)) {
        log::Error("ResampleFix: failed to build bilinear LUT for %ux%u -> %ux%u.",
                   srcW, srcH, dstW, dstH);
        return false;
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width            = kLutPhases;
    texDesc.Height           = 4U;
    texDesc.MipLevels        = 1U;
    texDesc.ArraySize        = 1U;
    texDesc.Format           = DXGI_FORMAT_R32G32B32A32_FLOAT;
    texDesc.SampleDesc.Count = 1U;
    texDesc.Usage            = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem     = lutData;
    initData.SysMemPitch = kLutPhases * 4U * sizeof(float);

    const HRESULT hrTex = device->CreateTexture2D(&texDesc, &initData, &g_lutTex);
    if (FAILED(hrTex) || !g_lutTex) {
        log::Error("ResampleFix: CreateTexture2D(257x4, R32G32B32A32_FLOAT) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrTex));
        ReleaseLutLocked();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format                    = texDesc.Format;
    srvDesc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels       = 1U;
    const HRESULT hrSrv = device->CreateShaderResourceView(g_lutTex, &srvDesc, &g_lutSrv);
    if (FAILED(hrSrv) || !g_lutSrv) {
        log::Error("ResampleFix: CreateShaderResourceView(LUT) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrSrv));
        ReleaseLutLocked();
        return false;
    }

    g_lutSrcW     = srcW;
    g_lutSrcH     = srcH;
    g_lutDstW     = dstW;
    g_lutDstH     = dstH;
    g_lutMaxTapsX = maxTapsX;
    g_lutMaxTapsY = maxTapsY;
    g_lutScaleX   = scaleX;
    g_lutScaleY   = scaleY;
    g_lutPowX     = powX;
    g_lutPowY     = powY;
    g_hasCachedLut.store(true, std::memory_order_release);
    return true;
}

// AddRef'd local COM snapshot so immediate-context draws hold independent refs outside g_d3dLock.
struct PipelineSnapshot {
    ID3D11VertexShader*       vs          = nullptr;
    ID3D11PixelShader*        ps          = nullptr;
    ID3D11Buffer*             cb0         = nullptr;
    ID3D11SamplerState*       linearClamp = nullptr;
    ID3D11ShaderResourceView* lutSrv      = nullptr;
    ID3D11RasterizerState*    rs          = nullptr;
    ID3D11DepthStencilState*  ds          = nullptr;
    ID3D11BlendState*         bs          = nullptr;
    bool                      use3x3      = false;
    float                     scaleX      = 1.0f;
    float                     scaleY      = 1.0f;
    float                     powX        = 1.0f;
    float                     powY        = 1.0f;

    ~PipelineSnapshot() noexcept {
        SafeRelease(bs);
        SafeRelease(ds);
        SafeRelease(rs);
        SafeRelease(lutSrv);
        SafeRelease(linearClamp);
        SafeRelease(cb0);
        SafeRelease(ps);
        SafeRelease(vs);
    }

    PipelineSnapshot() = default;
    PipelineSnapshot(const PipelineSnapshot&) = delete;
    PipelineSnapshot& operator=(const PipelineSnapshot&) = delete;
};

bool AcquirePipelineSnapshot(
    ID3D11Device* device,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH,
    PipelineSnapshot& out) noexcept {
    bool ok = false;
    AcquireSRWLockExclusive(&g_d3dLock);
    if (EnsureShadersAndStatesLocked(device) &&
        EnsureLutLocked(device, srcW, srcH, dstW, dstH)) {
        const bool use3x3 = (g_lutMaxTapsX <= 3U && g_lutMaxTapsY <= 3U);
        out.use3x3      = use3x3;
        out.vs          = g_vs;                               out.vs->AddRef();
        out.ps          = use3x3 ? g_ps3x3 : g_ps4x4;         out.ps->AddRef();
        out.cb0         = g_cb0;                              out.cb0->AddRef();
        out.linearClamp = g_linearClamp;                      out.linearClamp->AddRef();
        out.lutSrv      = g_lutSrv;                           out.lutSrv->AddRef();
        out.rs          = g_rsState;                          out.rs->AddRef();
        out.ds          = g_dsState;                          out.ds->AddRef();
        out.bs          = g_bsState;                          out.bs->AddRef();
        out.scaleX      = g_lutScaleX;
        out.scaleY      = g_lutScaleY;
        out.powX        = g_lutPowX;
        out.powY        = g_lutPowY;
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    return ok;
}

struct ScopedD3D11State {
    ID3D11DeviceContext* ctx = nullptr;

    ID3D11VertexShader*      vs = nullptr;
    ID3D11PixelShader*       ps = nullptr;
    ID3D11GeometryShader*    gs = nullptr;
    ID3D11HullShader*        hs = nullptr;
    ID3D11DomainShader*      ds = nullptr;
    ID3D11InputLayout*       il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

    ID3D11BlendState*        blend = nullptr;
    float                    blendFactor[4]{};
    UINT                     sampleMask = 0xFFFFFFFFU;
    ID3D11DepthStencilState* depthStencil = nullptr;
    UINT                     stencilRef = 0;
    ID3D11RasterizerState*   rasterizer = nullptr;

    ID3D11ShaderResourceView* psSrvs[2]{};
    ID3D11SamplerState*       psSampler0 = nullptr;
    ID3D11Buffer*             psCb0      = nullptr;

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
        ctx->PSGetShaderResources(0, 2, psSrvs);
        ctx->PSGetSamplers(0, 1, &psSampler0);
        ctx->PSGetConstantBuffers(0, 1, &psCb0);
    }

    ~ScopedD3D11State() noexcept {
        if (!ctx) {
            return;
        }
        ctx->PSSetShaderResources(0, 2, psSrvs);
        ctx->PSSetSamplers(0, 1, &psSampler0);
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

        SafeRelease(psSrvs[0]);
        SafeRelease(psSrvs[1]);
        SafeRelease(psSampler0);
        SafeRelease(psCb0);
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

// POD input struct for SEH extraction (no destructors inside __try).
struct LanczosInputs {
    ID3D11DeviceContext*      d3dCtx = nullptr;
    ID3D11ShaderResourceView* srcSrv = nullptr;
    ID3D11RenderTargetView*   dstRtv = nullptr;
};

bool ExtractLanczosInputsSeh(void* ppDrawCtx, void* srcTex, LanczosInputs& out) noexcept {
    const auto ppAddr  = reinterpret_cast<uintptr_t>(ppDrawCtx);
    const auto srcAddr = reinterpret_cast<uintptr_t>(srcTex);
    if (!ru::seh::IsPlausibleUserPtr(ppAddr) || !ru::seh::IsPlausibleUserPtr(srcAddr)) {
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
                    auto* srcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(srcAddr + kOffDx11TextureSrv);
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dstRtv)) &&
                        ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcSrv))) {
                        out.d3dCtx = d3dCtx;
                        out.dstRtv = dstRtv;
                        out.srcSrv = srcSrv;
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

bool QueryTexture2DDimensions(
    ID3D11Resource* resource,
    uint32_t& outW,
    uint32_t& outH,
    uint32_t& outSampleCount) noexcept {
    outW           = 0;
    outH           = 0;
    outSampleCount = 0;
    if (!resource) {
        return false;
    }

    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        return false;
    }

    ID3D11Texture2D* tex2d = nullptr;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d))) || !tex2d) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    tex2d->GetDesc(&desc);
    tex2d->Release();

    outW           = desc.Width;
    outH           = desc.Height;
    outSampleCount = desc.SampleDesc.Count;
    return true;
}

bool RenderSignedBilinearSinc(const LanczosInputs& in) noexcept {
    if (!in.d3dCtx || !in.srcSrv || !in.dstRtv) {
        return false;
    }

    ID3D11Resource* srcRes = nullptr;
    ID3D11Resource* dstRes = nullptr;
    in.srcSrv->GetResource(&srcRes);
    in.dstRtv->GetResource(&dstRes);

    uint32_t srcW = 0, srcH = 0, srcSamples = 0;
    uint32_t dstW = 0, dstH = 0, dstSamples = 0;
    const bool sameResource = (!srcRes || !dstRes || srcRes == dstRes);
    const bool gotSrc = !sameResource && QueryTexture2DDimensions(srcRes, srcW, srcH, srcSamples);
    const bool gotDst = !sameResource && QueryTexture2DDimensions(dstRes, dstW, dstH, dstSamples);
    SafeRelease(srcRes);
    SafeRelease(dstRes);

    if (!gotSrc || !gotDst || srcSamples != 1U || dstSamples != 1U) {
        return false;
    }
    if (srcW < kMinTextureDim || srcW > kMaxTextureDim ||
        srcH < kMinTextureDim || srcH > kMaxTextureDim ||
        dstW < kMinTextureDim || dstW > kMaxTextureDim ||
        dstH < kMinTextureDim || dstH > kMaxTextureDim) {
        return false;
    }
    if (srcW == dstW && srcH == dstH) {
        return false;
    }

    // Cross-check Frostbite's active RTV & viewport before modifying shader state.
    ID3D11RenderTargetView* boundRtv0 = nullptr;
    in.d3dCtx->OMGetRenderTargets(1, &boundRtv0, nullptr);
    const bool rtvMatch = (boundRtv0 == in.dstRtv);
    SafeRelease(boundRtv0);
    if (!rtvMatch) {
        return false;
    }

    UINT numViewports = 1U;
    D3D11_VIEWPORT dstVp{};
    in.d3dCtx->RSGetViewports(&numViewports, &dstVp);
    if (numViewports < 1U ||
        dstVp.TopLeftX != 0.0f ||
        dstVp.TopLeftY != 0.0f ||
        dstVp.Width != static_cast<float>(dstW) ||
        dstVp.Height != static_cast<float>(dstH)) {
        return false;
    }

    ID3D11Device* device = nullptr;
    in.d3dCtx->GetDevice(&device);
    if (!device) {
        return false;
    }

    PipelineSnapshot snap;
    const bool acquired = AcquirePipelineSnapshot(device, srcW, srcH, dstW, dstH, snap);
    device->Release();
    if (!acquired) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(in.d3dCtx->Map(snap.cb0, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    ResampleCB cb{};
    cb.rcpSrcWidth  = 1.0f / static_cast<float>(srcW);
    cb.rcpSrcHeight = 1.0f / static_cast<float>(srcH);
    cb.srcPerDstX   = static_cast<float>(srcW) / static_cast<float>(dstW);
    cb.srcPerDstY   = static_cast<float>(srcH) / static_cast<float>(dstH);
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    in.d3dCtx->Unmap(snap.cb0, 0);

    ScopedD3D11State savedState(in.d3dCtx);

    in.d3dCtx->GSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->HSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->DSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->IASetInputLayout(nullptr);
    in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    in.d3dCtx->RSSetState(snap.rs);
    in.d3dCtx->OMSetDepthStencilState(snap.ds, 0);
    constexpr float kBlendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    in.d3dCtx->OMSetBlendState(snap.bs, kBlendFactor, 0xFFFFFFFFU);
    in.d3dCtx->VSSetShader(snap.vs, nullptr, 0);
    in.d3dCtx->PSSetShader(snap.ps, nullptr, 0);
    in.d3dCtx->PSSetConstantBuffers(0, 1, &snap.cb0);
    in.d3dCtx->PSSetSamplers(0, 1, &snap.linearClamp);

    ID3D11ShaderResourceView* srvs[2] = {in.srcSrv, snap.lutSrv};
    in.d3dCtx->PSSetShaderResources(0, 2, srvs);
    in.d3dCtx->Draw(3, 0);

    if (srcW != g_lastLoggedSrcW || srcH != g_lastLoggedSrcH ||
        dstW != g_lastLoggedDstW || dstH != g_lastLoggedDstH) {
        g_lastLoggedSrcW = srcW;
        g_lastLoggedSrcH = srcH;
        g_lastLoggedDstW = dstW;
        g_lastLoggedDstH = dstH;
        log::Info("ResampleFix: active 1-pass Same-Sign Bilinear %s (%ux%u -> %ux%u, scale=%.2fx%.2f, p=%.2fx%.2f).",
                  snap.use3x3 ? "3x3" : "4x4",
                  srcW, srcH, dstW, dstH,
                  snap.scaleX, snap.scaleY,
                  snap.powX, snap.powY);
    }
    return true;
}

void __fastcall Hooked_DrawRenderScaleResampleLanczos(
    void* ppDrawCtx,
    void* srcTex,
    void* lutTex) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        LanczosInputs inputs{};
        if (ExtractLanczosInputsSeh(ppDrawCtx, srcTex, inputs) &&
            RenderSignedBilinearSinc(inputs)) {
            return;
        }
    }

    if (*g_drawLanczosHook) {
        g_drawLanczosHook->call<void>(ppDrawCtx, srcTex, lutTex);
    }
}

} // namespace

void InstallResampleFix() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawRenderScaleResampleLanczos,
            kAddrDrawRenderScaleResampleLanczosEnd,
            kSigDrawRenderScaleLanczos,
            sizeof(kSigDrawRenderScaleLanczos),
            "PostProcessSystem::drawRenderScaleResampleLanczos",
            true)) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);
    auto hookRes = SafetyHookInline::create(
        reinterpret_cast<void*>(kAddrDrawRenderScaleResampleLanczos),
        reinterpret_cast<void*>(&Hooked_DrawRenderScaleResampleLanczos),
        SafetyHookInline::StartDisabled);
    if (!hookRes) {
        log::Error("ResampleFix: failed to create SafetyHookInline for drawRenderScaleResampleLanczos at 0x%llX.",
                   static_cast<unsigned long long>(kAddrDrawRenderScaleResampleLanczos));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    *g_drawLanczosHook = std::move(*hookRes);
    if (!(*g_drawLanczosHook).enable()) {
        log::Error("ResampleFix: failed to enable SafetyHookInline for drawRenderScaleResampleLanczos at 0x%llX.",
                   static_cast<unsigned long long>(kAddrDrawRenderScaleResampleLanczos));
        g_drawLanczosHook->reset();
        g_installed.store(false, std::memory_order_release);
        return;
    }

    log::Info("ResampleFix: hooked PostProcessSystem::drawRenderScaleResampleLanczos @ 0x%llX.",
              static_cast<unsigned long long>(kAddrDrawRenderScaleResampleLanczos));
}

void ShutdownResampleFix() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);
    if (*g_drawLanczosHook) {
        (void)(*g_drawLanczosHook).disable();
    }

    if (!ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        log::Warn("ResampleFix: %u hook call(s) still active at shutdown.",
                  g_activeHookCalls.load(std::memory_order_acquire));
    }
    g_drawLanczosHook->reset();

    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseAllD3DResourcesLocked();
    g_compileFailed  = false;
    g_lastLoggedSrcW = 0;
    g_lastLoggedSrcH = 0;
    g_lastLoggedDstW = 0;
    g_lastLoggedDstH = 0;
    HMODULE compilerMod = g_d3dCompiler;
    g_d3dCompiler       = nullptr;
    ReleaseSRWLockExclusive(&g_d3dLock);

    if (compilerMod) {
        FreeLibrary(compilerMod);
    }
}

bool IsResampleFixInstalled() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

void ReleaseResampleCache() noexcept {
    if (!g_hasCachedLut.load(std::memory_order_acquire)) {
        return;
    }

    ID3D11Texture2D*          texToRelease = nullptr;
    ID3D11ShaderResourceView* srvToRelease = nullptr;
    uint32_t                  releasedW    = 0;
    uint32_t                  releasedH    = 0;

    AcquireSRWLockExclusive(&g_d3dLock);
    if (g_lutTex || g_lutSrv) {
        texToRelease  = g_lutTex;
        srvToRelease  = g_lutSrv;
        releasedW     = g_lutSrcW;
        releasedH     = g_lutSrcH;
        g_lutTex      = nullptr;
        g_lutSrv      = nullptr;
        g_lutSrcW     = 0;
        g_lutSrcH     = 0;
        g_lutDstW     = 0;
        g_lutDstH     = 0;
        g_lutMaxTapsX = 4;
        g_lutMaxTapsY = 4;
        g_lutScaleX   = 1.0f;
        g_lutScaleY   = 1.0f;
        g_lutPowX     = 1.0f;
        g_lutPowY     = 1.0f;
        g_hasCachedLut.store(false, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_d3dLock);

    const bool releasedAny = (texToRelease || srvToRelease);
    SafeRelease(srvToRelease);
    SafeRelease(texToRelease);

    if (releasedAny) {
        log::Info("ResampleFix: released cached bilinear LUT (%ux%u).", releasedW, releasedH);
    }
}

} // namespace ru::display
