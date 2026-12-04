// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeCapture.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "display/SmaaT2xFix.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <objbase.h>
#include <shlobj.h>
#include <wincodec.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <string>
#include <type_traits>
#include <vector>

namespace ru::photomode {
namespace {

// Verified NFS14.exe v1.4.0.0 retail x64 (ImageBase = 0x140000000) WorldRenderer::drawView bounds & pre-resample site:
constexpr uintptr_t kAddrDrawViewStart       = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrDrawViewMinEnd      = 0x1406E2B9CULL;
constexpr uintptr_t kAddrDrawViewPreResample = 0x1406E2565ULL;

// Verified 23-byte instruction signature at 0x1406E2565 (pre-resample / post-AA convergence point):
//   0x1406E2565: 80 BE A5 27 03 00 00   cmp byte ptr [rsi + 0x327A5], 0
//   0x1406E256C: 0F 84 D8 00 00 00      je  0x1406E264A
//   0x1406E2572: 49 8B 06               mov rax, qword ptr [r14]
//   0x1406E2575: 48 8B 96 C0 29 03 00   mov rdx, qword ptr [rsi + 0x329C0]
constexpr uint8_t kSigDrawViewPreResample[23] = {
    0x80, 0xBE, 0xA5, 0x27, 0x03, 0x00, 0x00,
    0x0F, 0x84, 0xD8, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x06,
    0x48, 0x8B, 0x96, 0xC0, 0x29, 0x03, 0x00,
};

// Verified Frostbite 3 WorldRenderer / WorldRendererView / Dx11RenderContext / Dx11RenderTarget / Dx11Texture offsets:
constexpr uintptr_t kOffWorldRendererSettings      = 0x00C8ULL;  // WorldRenderSettings*
constexpr uintptr_t kOffWorldRendererFrameCount    = 0x0200ULL;  // uint32_t frameCount
constexpr uintptr_t kOffWrsPostProcessAaMode       = 0x0244ULL;  // int32_t PostProcessAntialiasingMode (0..5)

constexpr uintptr_t kOffViewLdrTextureArray        = 0x00A0ULL;  // Dx11Texture* ldrTex[3] (+0xA0, +0xA8, +0xB0)
constexpr uintptr_t kOffViewIndex                  = 0x0560ULL;  // uint32_t viewIndex (0 = Main, 1 = RearView mirror)
constexpr uintptr_t kOffViewUseRenderScaleResample = 0x327A5ULL; // uint8_t useRenderScaleResample
constexpr uintptr_t kOffViewInternalWidth          = 0x329B0ULL; // uint32_t W_int
constexpr uintptr_t kOffViewInternalHeight         = 0x329B4ULL; // uint32_t H_int
constexpr uintptr_t kOffViewOutputRenderTarget     = 0x329C0ULL; // Dx11RenderTarget* SwapChain output RT

constexpr uintptr_t kOffDx11CtxD3dContext          = 0x0018ULL;  // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxActiveRt            = 0x0028ULL;  // Dx11RenderTarget* currently bound RT
constexpr uintptr_t kOffDx11RtRtv0                 = 0x0028ULL;  // ID3D11RenderTargetView* rtv[0]
constexpr uintptr_t kOffDx11TextureD3dTex          = 0x0098ULL;  // ID3D11Texture2D* m_texture
constexpr uintptr_t kOffDx11TextureSrv             = 0x00B0ULL;  // ID3D11ShaderResourceView* m_srv

constexpr uint32_t kMaxD3d11TextureDim    = 16384U;
constexpr uint32_t kMinCaptureDim         = 64U;
constexpr uint32_t kMaxScaleBumpWaitFrames = 10U;
constexpr uint32_t kMaxT2xConvergeFrames   = 6U;
constexpr size_t   kMaxQueuedEncodeJobs    = 2U;

// Inline verified Windows SDK GUIDs (eliminates any static windowscodecs.lib / uuid.lib link requirement):
constexpr GUID kClsidWicImagingFactory1 = {
    0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}
};
constexpr GUID kGuidContainerFormatPng = {
    0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}
};
constexpr GUID kGuidWicPixelFormat24bppBGR = {
    0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c}
};
constexpr GUID kFolderIdDocuments = {
    0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7}
};

enum class CapturePhase : uint32_t {
    Idle = 0,
    Armed,
    WaitingScaleBump,
    WaitingT2xConverge,
    WaitingSettle,
};

struct DrawViewFrameInfo {
    uint32_t viewIndex = 0xFFFFFFFFU;
    uint32_t wInt = 0;
    uint32_t hInt = 0;
    uint32_t frameCount = 0;
    int32_t aaMode = -1;
    uint8_t useResample = 0;
    ID3D11DeviceContext* d3dCtx = nullptr;
    uintptr_t fbTexAddr = 0;
    uintptr_t outputRtAddr = 0;
    uintptr_t activeRtAddr = 0;
};

struct EncodeJob {
    std::vector<uint8_t> rawPixels;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    float cropAspect = 0.0f;
    void (*onComplete)(bool ok, const wchar_t* path, uint32_t w, uint32_t h) = nullptr;
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<std::deque<EncodeJob>>>);

ru::NoDestruct<SafetyHookMid> g_midHookDrawViewPreResample{};
std::atomic<bool> g_installed{false};
std::atomic<bool> g_shuttingDown{false};
std::atomic<uint32_t> g_activeHookCalls{0};

// Render-thread capture state machine (protected by g_stateLock; fast-path phase read via g_phaseAtomic):
SRWLOCK g_stateLock = SRWLOCK_INIT;
std::atomic<uint32_t> g_phaseAtomic{static_cast<uint32_t>(CapturePhase::Idle)};
CapturePhase g_phase = CapturePhase::Idle;
CaptureRequest g_activeReq{};
uint32_t g_targetW = 0;
uint32_t g_targetH = 0;
uint32_t g_phaseFramesElapsed = 0;
uint32_t g_warmupStartFrameCount = 0;
bool g_scaleBumpApplied = false;

// Background Win32 PNG encoder worker (strictly zero thread_local / zero .tls):
SRWLOCK g_queueLock = SRWLOCK_INIT;
ru::NoDestruct<std::deque<EncodeJob>> g_encodeQueue{};
std::atomic<size_t> g_pendingEncodeCount{0};
std::atomic<bool> g_workerStop{false};
HANDLE g_workerWakeEvent = nullptr;
HANDLE g_workerThread = nullptr;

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

bool VerifyPdataBoundsContaining(uintptr_t siteAddr, uintptr_t expectedStart, uintptr_t expectedMinEnd) noexcept {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION rtFn = RtlLookupFunctionEntry(siteAddr, &imageBase, nullptr);
    if (!rtFn || imageBase == 0) {
        return false;
    }
    const uintptr_t actualStart = static_cast<uintptr_t>(imageBase) + rtFn->BeginAddress;
    const uintptr_t actualEnd   = static_cast<uintptr_t>(imageBase) + rtFn->EndAddress;
    return actualStart == expectedStart &&
           actualEnd >= expectedMinEnd &&
           siteAddr >= actualStart &&
           siteAddr < actualEnd;
}

// Exact Frostbite 3 GameRenderer::buildViews (0x1402A89A9..0x1402A89FD) scaling math:
void ComputeFrostbiteScaledDimensions(
    uint32_t vpW,
    uint32_t vpH,
    float scale,
    uint32_t& outW,
    uint32_t& outH) noexcept {
    int w = static_cast<int>(static_cast<float>(vpW) * scale);
    int h = static_cast<int>(static_cast<float>(vpH) * scale);
    if (std::fabs(scale - 1.0f) > 0.0001f) {
        w = (w + 3) & ~3;
        h = (h + 3) & ~3;
    }
    outW = (w > 0) ? static_cast<uint32_t>(w) : 0U;
    outH = (h > 0) ? static_cast<uint32_t>(h) : 0U;
}

bool ReadDrawViewContextSeh(
    uintptr_t rsi,
    uintptr_t r15,
    uintptr_t r14,
    uintptr_t rbx,
    DrawViewFrameInfo& outInfo) noexcept {
    if (!IsPlausiblePtr(rsi) || !IsPlausiblePtr(r15) || !IsPlausiblePtr(r14)) {
        return false;
    }

    __try {
        outInfo.viewIndex = *reinterpret_cast<const uint32_t*>(rsi + kOffViewIndex);
        if (outInfo.viewIndex != 0U) {
            return false;
        }

        outInfo.useResample  = *reinterpret_cast<const uint8_t*>(rsi + kOffViewUseRenderScaleResample);
        outInfo.wInt         = *reinterpret_cast<const uint32_t*>(rsi + kOffViewInternalWidth);
        outInfo.hInt         = *reinterpret_cast<const uint32_t*>(rsi + kOffViewInternalHeight);
        outInfo.frameCount   = *reinterpret_cast<const uint32_t*>(r15 + kOffWorldRendererFrameCount);
        outInfo.outputRtAddr = *reinterpret_cast<const uintptr_t*>(rsi + kOffViewOutputRenderTarget);
        outInfo.activeRtAddr = *reinterpret_cast<const uintptr_t*>(r14 + kOffDx11CtxActiveRt);
        outInfo.d3dCtx       = *reinterpret_cast<ID3D11DeviceContext* const*>(r14 + kOffDx11CtxD3dContext);

        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(r15 + kOffWorldRendererSettings);
        if (IsPlausiblePtr(wrsAddr)) {
            outInfo.aaMode = *reinterpret_cast<const int32_t*>(wrsAddr + kOffWrsPostProcessAaMode);
        } else {
            outInfo.aaMode = -1;
        }

        if (outInfo.useResample != 0U) {
            const uintptr_t ldrIdx = static_cast<uintptr_t>(rbx & 1ULL);
            outInfo.fbTexAddr = *reinterpret_cast<const uintptr_t*>(rsi + ldrIdx * sizeof(uintptr_t) + kOffViewLdrTextureArray);
        } else {
            outInfo.fbTexAddr = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    return IsPlausiblePtr(reinterpret_cast<uintptr_t>(outInfo.d3dCtx)) &&
           outInfo.wInt >= kMinCaptureDim &&
           outInfo.hInt >= kMinCaptureDim &&
           outInfo.wInt <= kMaxD3d11TextureDim &&
           outInfo.hInt <= kMaxD3d11TextureDim;
}

bool ReadDx11TexturePointersSeh(
    uintptr_t fbTexAddr,
    ID3D11ShaderResourceView*& outSrv,
    ID3D11Texture2D*& outTex) noexcept {
    outSrv = nullptr;
    outTex = nullptr;
    if (!IsPlausiblePtr(fbTexAddr)) {
        return false;
    }
    __try {
        outSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbTexAddr + kOffDx11TextureSrv);
        outTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbTexAddr + kOffDx11TextureD3dTex);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outSrv = nullptr;
        outTex = nullptr;
        return false;
    }
}

bool ReadDx11RenderTargetRtv0Seh(uintptr_t rtAddr, ID3D11RenderTargetView*& outRtv0) noexcept {
    outRtv0 = nullptr;
    if (!IsPlausiblePtr(rtAddr)) {
        return false;
    }
    __try {
        outRtv0 = *reinterpret_cast<ID3D11RenderTargetView* const*>(rtAddr + kOffDx11RtRtv0);
        return IsPlausiblePtr(reinterpret_cast<uintptr_t>(outRtv0));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outRtv0 = nullptr;
        return false;
    }
}

bool QueryTexture2DFromViewSeh(ID3D11View* view, ID3D11Texture2D*& outTex2d) noexcept {
    outTex2d = nullptr;
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(view))) {
        return false;
    }
    ID3D11Resource* res = nullptr;
    __try {
        view->GetResource(&res);
        if (res) {
            const HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&outTex2d));
            ID3D11Resource* toRelease = res;
            res = nullptr;
            toRelease->Release();
            if (FAILED(hr)) {
                outTex2d = nullptr;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (res) {
            res->Release();
        }
        outTex2d = nullptr;
        return false;
    }
    return outTex2d != nullptr;
}

bool AddRefTexture2DSeh(ID3D11Texture2D* rawTex, ID3D11Texture2D*& outTex2d) noexcept {
    outTex2d = nullptr;
    if (!IsPlausiblePtr(reinterpret_cast<uintptr_t>(rawTex))) {
        return false;
    }
    __try {
        rawTex->AddRef();
        outTex2d = rawTex;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outTex2d = nullptr;
        return false;
    }
}

bool QueryOutputViewportDimensions(
    const DrawViewFrameInfo& info,
    uint32_t& outVpW,
    uint32_t& outVpH) noexcept {
    outVpW = 0;
    outVpH = 0;

    // 1. Prefer the SwapChain output RT ([rsi + 0x329C0] -> rtv[0]) texture dimensions.
    ID3D11RenderTargetView* outRtv = nullptr;
    if (ReadDx11RenderTargetRtv0Seh(info.outputRtAddr, outRtv)) {
        ID3D11Texture2D* outTex = nullptr;
        if (QueryTexture2DFromViewSeh(outRtv, outTex)) {
            D3D11_TEXTURE2D_DESC desc{};
            outTex->GetDesc(&desc);
            outTex->Release();
            if (desc.Width >= kMinCaptureDim && desc.Height >= kMinCaptureDim &&
                desc.Width <= kMaxD3d11TextureDim && desc.Height <= kMaxD3d11TextureDim) {
                outVpW = desc.Width;
                outVpH = desc.Height;
                return true;
            }
        }
    }

    // 2. When unscaled (100%), W_int x H_int is already the exact output viewport.
    if (info.useResample == 0U) {
        outVpW = info.wInt;
        outVpH = info.hInt;
        return true;
    }

    // 3. Fallback: derive from currently active resolution scale.
    const float activeTemp = ru::engine::GetTemporaryResolutionScaleOverride();
    const float currentScale = (activeTemp > 0.0f)
        ? std::clamp(activeTemp, 0.50f, 2.00f)
        : std::clamp(static_cast<float>(Config::Get().resolutionScale) / 100.0f, 0.50f, 1.50f);
    if (currentScale > 0.01f) {
        outVpW = static_cast<uint32_t>(std::llround(static_cast<double>(info.wInt) / static_cast<double>(currentScale)));
        outVpH = static_cast<uint32_t>(std::llround(static_cast<double>(info.hInt) / static_cast<double>(currentScale)));
        return outVpW >= kMinCaptureDim && outVpH >= kMinCaptureDim;
    }
    return false;
}

// Bulletproof 12-case post-AA surface acquisition (all 6 AA modes x scaled/unscaled):
// - Scaled   ([rsi+0x327A5] != 0): read Dx11Texture* at [rsi + (ebx&1)*8 + 0xA0] -> m_srv (+0xB0) -> GetResource.
// - Unscaled ([rsi+0x327A5] == 0): read active RT via OMGetRenderTargets(1, &rtv0, nullptr) -> GetResource
//   (NEVER read [rsi+0xA8] at 100% scale, as that is the SMAA edge map!).
bool AcquirePostAaSurface(
    const DrawViewFrameInfo& info,
    ID3D11Texture2D*& outSrcTex,
    D3D11_TEXTURE2D_DESC& outDesc) noexcept {
    outSrcTex = nullptr;
    outDesc = D3D11_TEXTURE2D_DESC{};

    if (info.useResample != 0U) {
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11Texture2D* rawTex = nullptr;
        if (ReadDx11TexturePointersSeh(info.fbTexAddr, srv, rawTex)) {
            if (!QueryTexture2DFromViewSeh(srv, outSrcTex)) {
                AddRefTexture2DSeh(rawTex, outSrcTex);
            }
        }
    } else {
        ID3D11RenderTargetView* rtv0 = nullptr;
        info.d3dCtx->OMGetRenderTargets(1U, &rtv0, nullptr);
        if (rtv0) {
            QueryTexture2DFromViewSeh(rtv0, outSrcTex);
            rtv0->Release();
        }
        if (!outSrcTex) {
            ID3D11RenderTargetView* fallbackRtv = nullptr;
            if (ReadDx11RenderTargetRtv0Seh(info.activeRtAddr, fallbackRtv)) {
                QueryTexture2DFromViewSeh(fallbackRtv, outSrcTex);
            }
        }
    }

    if (!outSrcTex) {
        log::Warn("PhotoModeCapture: failed to acquire post-AA surface (useResample=%u, aa=%d, W=%u, H=%u).",
                  static_cast<unsigned>(info.useResample), info.aaMode, info.wInt, info.hInt);
        return false;
    }

    outSrcTex->GetDesc(&outDesc);
    if (outDesc.Width != info.wInt || outDesc.Height != info.hInt || outDesc.SampleDesc.Count != 1U) {
        log::Warn("PhotoModeCapture: surface mismatch (got %ux%u MSAA=%u, expected %ux%u MSAA=1, useResample=%u, aa=%d).",
                  outDesc.Width, outDesc.Height, outDesc.SampleDesc.Count,
                  info.wInt, info.hInt, static_cast<unsigned>(info.useResample), info.aaMode);
        outSrcTex->Release();
        outSrcTex = nullptr;
        return false;
    }

    return true;
}

uint32_t GetSupportedBytesPerPixel(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return 4U;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return 8U;
        default:
            return 0U;
    }
}

// Queries DXGI local VRAM budget/usage (IDXGIAdapter3::QueryVideoMemoryInfo with DXGI_ADAPTER_DESC fallback)
// to prevent Frostbite's Dx11Texture_create int3 crash on D3D11 CreateTexture2D E_OUTOFMEMORY / >16384px.
bool CheckVramBudgetForTarget(
    ID3D11DeviceContext* d3dCtx,
    uint32_t candW,
    uint32_t candH,
    uint32_t curW,
    uint32_t curH,
    uint64_t& outEstMb,
    uint64_t& outAvailMb,
    const char*& outReason) noexcept {
    outEstMb = 0;
    outAvailMb = 0;
    outReason = "";

    if (candW < kMinCaptureDim || candH < kMinCaptureDim ||
        candW > kMaxD3d11TextureDim || candH > kMaxD3d11TextureDim) {
        outReason = "exceeds D3D11 16384px texture limit";
        return false;
    }

    const uint64_t candPx = static_cast<uint64_t>(candW) * static_cast<uint64_t>(candH);
    const uint64_t curPx  = static_cast<uint64_t>(curW) * static_cast<uint64_t>(curH);
    // ~80 B/px covers ~25 Frostbite full/half-res render targets per view.
    const uint64_t estBytes = candPx * 80ULL;
    outEstMb = estBytes / (1024ULL * 1024ULL);

    if (candPx <= curPx) {
        return true;
    }

    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        outReason = "ID3D11Device unavailable";
        return false;
    }

    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* dxgiAdapter = nullptr;
    bool ok = false;

    if (SUCCEEDED(d3dDev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev) {
        if (SUCCEEDED(dxgiDev->GetAdapter(&dxgiAdapter)) && dxgiAdapter) {
            constexpr uint64_t kTransientSafetyMargin = 128ULL * 1024ULL * 1024ULL;

            IDXGIAdapter3* adapter3 = nullptr;
            if (SUCCEEDED(dxgiAdapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0U, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo)) &&
                    memInfo.Budget > 0ULL) {
                    const uint64_t headroom = (memInfo.Budget > memInfo.CurrentUsage)
                        ? (memInfo.Budget - memInfo.CurrentUsage)
                        : 0ULL;
                    outAvailMb = headroom / (1024ULL * 1024ULL);
                    if (headroom >= estBytes + kTransientSafetyMargin) {
                        ok = true;
                    } else {
                        outReason = "insufficient DXGI local VRAM headroom";
                    }
                }
                adapter3->Release();
            }

            if (!ok && outReason[0] == '\0') {
                DXGI_ADAPTER_DESC desc{};
                if (SUCCEEDED(dxgiAdapter->GetDesc(&desc)) && desc.DedicatedVideoMemory > 0) {
                    const uint64_t dedicated = static_cast<uint64_t>(desc.DedicatedVideoMemory);
                    const uint64_t conservativeCap = (dedicated * 60ULL) / 100ULL;
                    outAvailMb = dedicated / (1024ULL * 1024ULL);
                    if ((estBytes + 256ULL * 1024ULL * 1024ULL) <= dedicated && estBytes <= conservativeCap) {
                        ok = true;
                    } else {
                        outReason = "exceeds conservative DedicatedVideoMemory cap";
                    }
                } else {
                    outReason = "DXGI adapter VRAM query unavailable";
                }
            }

            dxgiAdapter->Release();
        } else {
            outReason = "IDXGIAdapter unavailable";
        }
        dxgiDev->Release();
    } else {
        outReason = "IDXGIDevice unavailable";
    }

    d3dDev->Release();
    return ok;
}

// Selects the highest safe temporary resolution scale <= requestedScale (stepping 2.0 -> 1.5 -> current scale on VRAM/dim limits).
float SelectSafeTemporaryScale(
    const DrawViewFrameInfo& info,
    float requestedScale,
    uint32_t vpW,
    uint32_t vpH,
    uint32_t& outTargetW,
    uint32_t& outTargetH) noexcept {
    outTargetW = info.wInt;
    outTargetH = info.hInt;

    if (!std::isfinite(requestedScale) || requestedScale <= 0.0f) {
        return 0.0f;
    }

    const float clampedReq = std::clamp(requestedScale, 0.50f, 2.00f);
    float candidates[2] = {clampedReq, 0.0f};
    size_t candCount = 1U;
    if (clampedReq > 1.501f) {
        candidates[1] = 1.50f;
        candCount = 2U;
    }

    for (size_t i = 0; i < candCount; ++i) {
        const float candScale = candidates[i];
        uint32_t candW = 0;
        uint32_t candH = 0;
        ComputeFrostbiteScaledDimensions(vpW, vpH, candScale, candW, candH);
        if (candW == info.wInt && candH == info.hInt) {
            // Already at this exact internal resolution — no resize required.
            return 0.0f;
        }

        uint64_t estMb = 0;
        uint64_t availMb = 0;
        const char* reason = "";
        if (CheckVramBudgetForTarget(info.d3dCtx, candW, candH, info.wInt, info.hInt, estMb, availMb, reason)) {
            if (i > 0U) {
                log::Warn("PhotoModeCapture: stepped down shutter capture scale to %.0f%% (%ux%u, est ~%llu MB / avail %llu MB).",
                          candScale * 100.0f, candW, candH,
                          static_cast<unsigned long long>(estMb),
                          static_cast<unsigned long long>(availMb));
            }
            outTargetW = candW;
            outTargetH = candH;
            return candScale;
        }

        log::Warn("PhotoModeCapture: rejected %.0f%% shutter scale (%ux%u, est ~%llu MB, avail %llu MB): %s.",
                  candScale * 100.0f, candW, candH,
                  static_cast<unsigned long long>(estMb),
                  static_cast<unsigned long long>(availMb),
                  reason);
    }

    log::Warn("PhotoModeCapture: falling back to current internal render resolution (%ux%u).", info.wInt, info.hInt);
    return 0.0f;
}

bool EnqueueReadbackJobOnRenderThread(
    const DrawViewFrameInfo& info,
    const CaptureRequest& req) noexcept {
    ID3D11Texture2D* srcTex = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    if (!AcquirePostAaSurface(info, srcTex, desc)) {
        return false;
    }

    const uint32_t bpp = GetSupportedBytesPerPixel(desc.Format);
    if (bpp == 0U) {
        log::Error("PhotoModeCapture: unsupported DXGI_FORMAT=%u for %ux%u capture.",
                   static_cast<unsigned>(desc.Format), desc.Width, desc.Height);
        srcTex->Release();
        return false;
    }

    ID3D11Device* d3dDev = nullptr;
    info.d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        srcTex->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width              = desc.Width;
    stagingDesc.Height             = desc.Height;
    stagingDesc.MipLevels          = 1U;
    stagingDesc.ArraySize          = 1U;
    stagingDesc.Format             = desc.Format;
    stagingDesc.SampleDesc.Count   = 1U;
    stagingDesc.SampleDesc.Quality = 0U;
    stagingDesc.Usage              = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags          = 0U;
    stagingDesc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags          = 0U;

    ID3D11Texture2D* stagingTex = nullptr;
    const HRESULT hrCreate = d3dDev->CreateTexture2D(&stagingDesc, nullptr, &stagingTex);
    d3dDev->Release();
    if (FAILED(hrCreate) || !stagingTex) {
        log::Error("PhotoModeCapture: CreateTexture2D(STAGING %ux%u fmt=%u) failed (hr=0x%08lX).",
                   desc.Width, desc.Height, static_cast<unsigned>(desc.Format),
                   static_cast<unsigned long>(hrCreate));
        srcTex->Release();
        return false;
    }

    if (desc.MipLevels == 1U && desc.ArraySize == 1U) {
        info.d3dCtx->CopyResource(stagingTex, srcTex);
    } else {
        info.d3dCtx->CopySubresourceRegion(stagingTex, 0U, 0U, 0U, 0U, srcTex, 0U, nullptr);
    }
    srcTex->Release();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hrMap = info.d3dCtx->Map(stagingTex, 0U, D3D11_MAP_READ, 0U, &mapped);
    if (FAILED(hrMap) || !mapped.pData) {
        log::Error("PhotoModeCapture: Map(STAGING) failed (hr=0x%08lX).", static_cast<unsigned long>(hrMap));
        stagingTex->Release();
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(desc.Width) * static_cast<size_t>(bpp);
    if (static_cast<size_t>(mapped.RowPitch) < rowBytes) {
        log::Error("PhotoModeCapture: mapped RowPitch (%u) < rowBytes (%zu).",
                   mapped.RowPitch, rowBytes);
        info.d3dCtx->Unmap(stagingTex, 0U);
        stagingTex->Release();
        return false;
    }
    const size_t totalBytes = rowBytes * static_cast<size_t>(desc.Height);

    bool ok = false;
    try {
        EncodeJob job{};
        job.rawPixels.resize(totalBytes);
        job.width      = desc.Width;
        job.height     = desc.Height;
        job.format     = desc.Format;
        job.cropAspect = req.cropAspect;
        job.onComplete = req.onComplete;

        const auto* srcBytes = static_cast<const uint8_t*>(mapped.pData);
        uint8_t* dstBytes    = job.rawPixels.data();
        for (uint32_t y = 0; y < desc.Height; ++y) {
            std::memcpy(
                dstBytes + static_cast<size_t>(y) * rowBytes,
                srcBytes + static_cast<size_t>(y) * static_cast<size_t>(mapped.RowPitch),
                rowBytes);
        }

        info.d3dCtx->Unmap(stagingTex, 0U);
        stagingTex->Release();
        stagingTex = nullptr;

        AcquireSRWLockExclusive(&g_queueLock);
        g_encodeQueue->push_back(std::move(job));
        g_pendingEncodeCount.fetch_add(1U, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_queueLock);

        if (g_workerWakeEvent) {
            SetEvent(g_workerWakeEvent);
        }
        ok = true;
    } catch (...) {
        if (stagingTex) {
            info.d3dCtx->Unmap(stagingTex, 0U);
            stagingTex->Release();
        }
        log::Error("PhotoModeCapture: out of host memory allocating %zu MB readback buffer.",
                   totalBytes / (1024U * 1024U));
        ok = false;
    }

    return ok;
}

float HalfToFloat(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000U) << 16U;
    uint32_t exp        = static_cast<uint32_t>((h >> 10U) & 0x1FU);
    uint32_t mant       = static_cast<uint32_t>(h & 0x03FFU);
    uint32_t bits       = 0U;

    if (exp == 0U) {
        if (mant == 0U) {
            bits = sign;
        } else {
            // Subnormal half-float
            exp = 127U - 14U;
            while ((mant & 0x0400U) == 0U) {
                mant <<= 1U;
                --exp;
            }
            mant &= 0x03FFU;
            bits = sign | (exp << 23U) | (mant << 13U);
        }
    } else if (exp == 31U) {
        bits = sign | 0x7F800000U | (mant << 13U);
    } else {
        bits = sign | ((exp + (127U - 15U)) << 23U) | (mant << 13U);
    }

    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint8_t LinearFloatToSrgb8(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) {
        return 0U;
    }
    if (v >= 1.0f) {
        return 255U;
    }
    const float srgb = (v <= 0.0031308f)
        ? (v * 12.92f)
        : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    const float scaled = std::clamp(srgb * 255.0f + 0.5f, 0.0f, 255.0f);
    return static_cast<uint8_t>(scaled);
}

void ComputeCenterCropRect(
    uint32_t srcW,
    uint32_t srcH,
    float cropAspect,
    uint32_t& outX,
    uint32_t& outY,
    uint32_t& outW,
    uint32_t& outH) noexcept {
    outX = 0U;
    outY = 0U;
    outW = srcW;
    outH = srcH;

    if (!std::isfinite(cropAspect) || cropAspect < 0.1f || cropAspect > 10.0f || srcW == 0U || srcH == 0U) {
        return;
    }

    const double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
    const double dstAspect = static_cast<double>(cropAspect);

    if (dstAspect < srcAspect - 1e-4) {
        const uint32_t cropW = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::llround(static_cast<double>(srcH) * dstAspect)),
            1U,
            srcW);
        outX = (srcW - cropW) / 2U;
        outW = cropW;
    } else if (dstAspect > srcAspect + 1e-4) {
        const uint32_t cropH = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::llround(static_cast<double>(srcW) / dstAspect)),
            1U,
            srcH);
        outY = (srcH - cropH) / 2U;
        outH = cropH;
    }
}

bool ConvertToOpaque24bppBgr(
    const EncodeJob& job,
    uint32_t cropX,
    uint32_t cropY,
    uint32_t cropW,
    uint32_t cropH,
    std::vector<uint8_t>& outBgr) {
    const uint32_t bpp = GetSupportedBytesPerPixel(job.format);
    if (bpp == 0U || cropW == 0U || cropH == 0U ||
        cropX + cropW > job.width || cropY + cropH > job.height) {
        return false;
    }

    const size_t dstStride = static_cast<size_t>(cropW) * 3U;
    const size_t srcStride = static_cast<size_t>(job.width) * static_cast<size_t>(bpp);
    outBgr.resize(dstStride * static_cast<size_t>(cropH));

    const uint8_t* srcBase = job.rawPixels.data();
    uint8_t* dstBase       = outBgr.data();

    switch (job.format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: {
            // Frostbite tonemapper outputs gamma-encoded sRGB directly with FXAA luma in .a:
            // strip alpha and swizzle R<->B into opaque 24bpp BGR without extra gamma.
            for (uint32_t y = 0; y < cropH; ++y) {
                const uint8_t* srcRow = srcBase + static_cast<size_t>(cropY + y) * srcStride +
                                        static_cast<size_t>(cropX) * 4U;
                uint8_t* dstRow       = dstBase + static_cast<size_t>(y) * dstStride;
                for (uint32_t x = 0; x < cropW; ++x) {
                    const uint8_t r = srcRow[x * 4U + 0U];
                    const uint8_t g = srcRow[x * 4U + 1U];
                    const uint8_t b = srcRow[x * 4U + 2U];
                    dstRow[x * 3U + 0U] = b;
                    dstRow[x * 3U + 1U] = g;
                    dstRow[x * 3U + 2U] = r;
                }
            }
            return true;
        }

        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS: {
            for (uint32_t y = 0; y < cropH; ++y) {
                const uint8_t* srcRow = srcBase + static_cast<size_t>(cropY + y) * srcStride +
                                        static_cast<size_t>(cropX) * 4U;
                uint8_t* dstRow       = dstBase + static_cast<size_t>(y) * dstStride;
                for (uint32_t x = 0; x < cropW; ++x) {
                    dstRow[x * 3U + 0U] = srcRow[x * 4U + 0U];
                    dstRow[x * 3U + 1U] = srcRow[x * 4U + 1U];
                    dstRow[x * 3U + 2U] = srcRow[x * 4U + 2U];
                }
            }
            return true;
        }

        case DXGI_FORMAT_R10G10B10A2_UNORM: {
            for (uint32_t y = 0; y < cropH; ++y) {
                const uint8_t* srcRow = srcBase + static_cast<size_t>(cropY + y) * srcStride +
                                        static_cast<size_t>(cropX) * 4U;
                uint8_t* dstRow       = dstBase + static_cast<size_t>(y) * dstStride;
                for (uint32_t x = 0; x < cropW; ++x) {
                    uint32_t p = 0U;
                    std::memcpy(&p, srcRow + static_cast<size_t>(x) * 4U, sizeof(p));
                    const uint8_t r = static_cast<uint8_t>(((p & 0x3FFU) * 255U + 511U) / 1023U);
                    const uint8_t g = static_cast<uint8_t>((((p >> 10U) & 0x3FFU) * 255U + 511U) / 1023U);
                    const uint8_t b = static_cast<uint8_t>((((p >> 20U) & 0x3FFU) * 255U + 511U) / 1023U);
                    dstRow[x * 3U + 0U] = b;
                    dstRow[x * 3U + 1U] = g;
                    dstRow[x * 3U + 2U] = r;
                }
            }
            return true;
        }

        case DXGI_FORMAT_R16G16B16A16_FLOAT: {
            for (uint32_t y = 0; y < cropH; ++y) {
                const uint8_t* srcRow = srcBase + static_cast<size_t>(cropY + y) * srcStride +
                                        static_cast<size_t>(cropX) * 8U;
                uint8_t* dstRow       = dstBase + static_cast<size_t>(y) * dstStride;
                for (uint32_t x = 0; x < cropW; ++x) {
                    uint16_t h[4]{};
                    std::memcpy(h, srcRow + static_cast<size_t>(x) * 8U, sizeof(h));
                    const uint8_t r = LinearFloatToSrgb8(HalfToFloat(h[0]));
                    const uint8_t g = LinearFloatToSrgb8(HalfToFloat(h[1]));
                    const uint8_t b = LinearFloatToSrgb8(HalfToFloat(h[2]));
                    dstRow[x * 3U + 0U] = b;
                    dstRow[x * 3U + 1U] = g;
                    dstRow[x * 3U + 2U] = r;
                }
            }
            return true;
        }

        default:
            return false;
    }
}

std::wstring ResolveScreenshotOutputDir() {
    std::wstring baseDir;
    PWSTR knownDocuments = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(kFolderIdDocuments, KF_FLAG_CREATE, nullptr, &knownDocuments)) &&
        knownDocuments != nullptr && knownDocuments[0] != L'\0') {
        baseDir.assign(knownDocuments);
    }
    if (knownDocuments) {
        CoTaskMemFree(knownDocuments);
    }

    if (baseDir.empty()) {
        wchar_t userProfile[MAX_PATH]{};
        const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", userProfile, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            baseDir.assign(userProfile, len);
            baseDir += L"\\Documents";
        } else {
            wchar_t curDir[MAX_PATH]{};
            const DWORD cLen = GetCurrentDirectoryW(MAX_PATH, curDir);
            if (cLen > 0 && cLen < MAX_PATH) {
                baseDir.assign(curDir, cLen);
            } else {
                baseDir = L".";
            }
        }
    }

    if (!baseDir.empty() && baseDir.back() != L'\\' && baseDir.back() != L'/') {
        baseDir.push_back(L'\\');
    }
    baseDir += L"Ghost Games\\Need for Speed(TM) Rivals\\Screenshots";

    SHCreateDirectoryExW(nullptr, baseDir.c_str(), nullptr);
    return baseDir;
}

std::wstring BuildUniquePngPath(uint32_t w, uint32_t h) {
    const std::wstring dir = ResolveScreenshotOutputDir();
    SYSTEMTIME st{};
    GetLocalTime(&st);

    wchar_t stem[128]{};
    std::swprintf(
        stem,
        std::size(stem),
        L"NFSR_%04u%02u%02u_%02u%02u%02u_%ux%u",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        w,
        h);

    std::wstring candidate = dir + L"\\" + stem + L".png";
    if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return candidate;
    }

    for (unsigned suffix = 1U; suffix <= 99U; ++suffix) {
        wchar_t suffixBuf[16]{};
        std::swprintf(suffixBuf, std::size(suffixBuf), L"_%02u.png", suffix);
        candidate = dir + L"\\" + stem + suffixBuf;
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }

    wchar_t tickBuf[32]{};
    std::swprintf(tickBuf, std::size(tickBuf), L"_%llu.png", static_cast<unsigned long long>(GetTickCount64()));
    return dir + L"\\" + stem + tickBuf;
}

bool WriteLosslessPngWic(
    const std::wstring& outPath,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& bgrData) noexcept {
    if (width == 0U || height == 0U || bgrData.empty()) {
        return false;
    }
    const uint64_t stride64 = static_cast<uint64_t>(width) * 3ULL;
    const uint64_t total64  = stride64 * static_cast<uint64_t>(height);
    if (stride64 > 0xFFFFFFFFULL || total64 > 0xFFFFFFFFULL || bgrData.size() < total64) {
        return false;
    }

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    bool ok = false;

    HRESULT hr = CoCreateInstance(
        kClsidWicImagingFactory1,
        nullptr,
        CLSCTX_INPROC_SERVER,
        __uuidof(IWICImagingFactory),
        reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        log::Error("PhotoModeCapture: CoCreateInstance(WICImagingFactory) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hr));
        return false;
    }

    hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr) && stream) {
        hr = stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE);
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateEncoder(kGuidContainerFormatPng, nullptr, &encoder);
    }
    if (SUCCEEDED(hr) && encoder) {
        hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->CreateNewFrame(&frame, nullptr);
    }
    if (SUCCEEDED(hr) && frame) {
        hr = frame->Initialize(nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = frame->SetSize(width, height);
    }
    if (SUCCEEDED(hr)) {
        WICPixelFormatGUID pixelFmt = kGuidWicPixelFormat24bppBGR;
        hr = frame->SetPixelFormat(&pixelFmt);
        if (SUCCEEDED(hr) && !IsEqualGUID(pixelFmt, kGuidWicPixelFormat24bppBGR)) {
            hr = E_FAIL;
        }
    }
    if (SUCCEEDED(hr)) {
        hr = frame->WritePixels(
            height,
            static_cast<UINT>(stride64),
            static_cast<UINT>(total64),
            bgrData.data());
    }
    if (SUCCEEDED(hr)) {
        hr = frame->Commit();
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Commit();
    }

    if (SUCCEEDED(hr)) {
        ok = true;
    } else {
        log::Error("PhotoModeCapture: WIC PNG encode failed (hr=0x%08lX) for %ux%u.",
                   static_cast<unsigned long>(hr), width, height);
    }

    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (!ok) {
        DeleteFileW(outPath.c_str());
    }
    return ok;
}

std::string WideToUtf8BestEffort(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

void ProcessEncodeJob(EncodeJob& job) noexcept {
    bool ok = false;
    std::wstring outPath;
    uint32_t outW = 0U;
    uint32_t outH = 0U;

    try {
        uint32_t cropX = 0U;
        uint32_t cropY = 0U;
        ComputeCenterCropRect(job.width, job.height, job.cropAspect, cropX, cropY, outW, outH);

        std::vector<uint8_t> bgrData;
        if (ConvertToOpaque24bppBgr(job, cropX, cropY, outW, outH, bgrData)) {
            // Free raw staging copy immediately before WIC deflate allocation.
            job.rawPixels.clear();
            job.rawPixels.shrink_to_fit();

            outPath = BuildUniquePngPath(outW, outH);
            ok = WriteLosslessPngWic(outPath, outW, outH, bgrData);
            if (ok && !g_shuttingDown.load(std::memory_order_acquire)) {
                const std::string utf8Path = WideToUtf8BestEffort(outPath);
                log::Info("PhotoModeCapture: saved lossless PNG (%ux%u) -> %s",
                          outW, outH, utf8Path.empty() ? "<path>" : utf8Path.c_str());
            }
        } else if (!g_shuttingDown.load(std::memory_order_acquire)) {
            log::Error("PhotoModeCapture: pixel format conversion failed (fmt=%u, %ux%u).",
                       static_cast<unsigned>(job.format), job.width, job.height);
        }
    } catch (...) {
        if (!g_shuttingDown.load(std::memory_order_acquire)) {
            log::Error("PhotoModeCapture: unexpected exception while encoding PNG.");
        }
        ok = false;
    }

    if (job.onComplete && !g_shuttingDown.load(std::memory_order_acquire)) {
        job.onComplete(ok, ok ? outPath.c_str() : L"", ok ? outW : 0U, ok ? outH : 0U);
    }
}

DWORD WINAPI CaptureWorkerThreadProc(LPVOID /*param*/) {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInited = SUCCEEDED(hrCom);

    for (;;) {
        EncodeJob job{};
        bool haveJob = false;

        AcquireSRWLockExclusive(&g_queueLock);
        if (!g_encodeQueue->empty()) {
            job = std::move(g_encodeQueue->front());
            g_encodeQueue->pop_front();
            haveJob = true;
        }
        ReleaseSRWLockExclusive(&g_queueLock);

        if (haveJob) {
            ProcessEncodeJob(job);
            g_pendingEncodeCount.fetch_sub(1U, std::memory_order_release);
            continue;
        }

        if (g_workerStop.load(std::memory_order_acquire)) {
            break;
        }

        if (g_workerWakeEvent) {
            WaitForSingleObject(g_workerWakeEvent, 250U);
        } else {
            Sleep(10U);
        }
    }

    if (comInited) {
        CoUninitialize();
    }
    return 0;
}

void MidHook_DrawViewPreResample(SafetyHookContext& ctx) {
    ActiveHookCallGuard activeGuard;
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    // Fast path: zero lock/D3D overhead when no shutter capture is in flight.
    if (g_phaseAtomic.load(std::memory_order_acquire) == static_cast<uint32_t>(CapturePhase::Idle)) {
        return;
    }

    DrawViewFrameInfo info{};
    if (!ReadDrawViewContextSeh(ctx.rsi, ctx.r15, ctx.r14, ctx.rbx, info)) {
        return;
    }

    bool shouldCaptureNow = false;
    bool shouldRestoreScale = false;
    float scaleToApply = 0.0f;
    CaptureRequest captureReq{};

    AcquireSRWLockExclusive(&g_stateLock);

    switch (g_phase) {
        case CapturePhase::Idle:
            break;

        case CapturePhase::Armed: {
            captureReq = g_activeReq;
            uint32_t vpW = info.wInt;
            uint32_t vpH = info.hInt;
            QueryOutputViewportDimensions(info, vpW, vpH);

            uint32_t targetW = info.wInt;
            uint32_t targetH = info.hInt;
            const float safeScale = SelectSafeTemporaryScale(info, g_activeReq.targetScale, vpW, vpH, targetW, targetH);

            if (safeScale > 0.0f && (targetW != info.wInt || targetH != info.hInt)) {
                scaleToApply = safeScale;
                g_targetW = targetW;
                g_targetH = targetH;
                g_scaleBumpApplied = true;
                g_phaseFramesElapsed = 0U;
                g_phase = CapturePhase::WaitingScaleBump;
                g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
            } else if (info.aaMode == 5) {
                // No resize + SMAA T2x: 1 stationary warmup frame so camera freeze takes effect -> capture Frame N+1.
                g_targetW = info.wInt;
                g_targetH = info.hInt;
                g_warmupStartFrameCount = info.frameCount;
                g_phaseFramesElapsed = 0U;
                g_phase = CapturePhase::WaitingT2xConverge;
                g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
            } else {
                // No resize + non-temporal AA: wait 1 full settled frame so Dx11Render sees
                // frozen camera, hidden HUD, shutter SFX, and DiaphragmDof 6-ring captureBoost.
                g_targetW = info.wInt;
                g_targetH = info.hInt;
                g_phaseFramesElapsed = 0U;
                g_phase = CapturePhase::WaitingSettle;
                g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::WaitingSettle), std::memory_order_release);
            }
            break;
        }

        case CapturePhase::WaitingSettle: {
            captureReq = g_activeReq;
            shouldCaptureNow = true;
            shouldRestoreScale = g_scaleBumpApplied;
            g_scaleBumpApplied = false;
            g_phase = CapturePhase::Idle;
            g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
            break;
        }

        case CapturePhase::WaitingScaleBump: {
            ++g_phaseFramesElapsed;
            const int dw = static_cast<int>(info.wInt) - static_cast<int>(g_targetW);
            const int dh = static_cast<int>(info.hInt) - static_cast<int>(g_targetH);
            const bool reachedTarget = (std::abs(dw) <= 4 && std::abs(dh) <= 4);
            const bool timedOut = (g_phaseFramesElapsed >= kMaxScaleBumpWaitFrames);

            if (reachedTarget || timedOut) {
                if (timedOut && !reachedTarget) {
                    log::Warn("PhotoModeCapture: scale bump wait timed out at %ux%u (expected %ux%u); capturing anyway.",
                              info.wInt, info.hInt, g_targetW, g_targetH);
                }
                if (info.aaMode == 5) {
                    // Frame K at bumped scale has isCameraCut=1 in SmaaT2xFix -> wait for Frame K+1 (full 0.50/0.50 RGSS merge).
                    g_targetW = info.wInt;
                    g_targetH = info.hInt;
                    g_warmupStartFrameCount = info.frameCount;
                    g_phaseFramesElapsed = 0U;
                    g_phase = CapturePhase::WaitingT2xConverge;
                    g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
                } else {
                    // Bumped scale + non-temporal AA: capture Frame K immediately, then restore scale.
                    captureReq = g_activeReq;
                    shouldCaptureNow = true;
                    shouldRestoreScale = g_scaleBumpApplied;
                    g_scaleBumpApplied = false;
                    g_phase = CapturePhase::Idle;
                    g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
                }
            }
            break;
        }

        case CapturePhase::WaitingT2xConverge: {
            ++g_phaseFramesElapsed;
            if (info.aaMode != 5) {
                captureReq = g_activeReq;
                shouldCaptureNow = true;
                shouldRestoreScale = g_scaleBumpApplied;
                g_scaleBumpApplied = false;
                g_phase = CapturePhase::Idle;
                g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
                break;
            }

            if (info.wInt != g_targetW || info.hInt != g_targetH) {
                g_targetW = info.wInt;
                g_targetH = info.hInt;
                g_warmupStartFrameCount = info.frameCount;
            }

            const ru::display::SmaaT2xViewStatus t2x = ru::display::GetSmaaT2xLastViewStatus(0U);
            const bool advancedFrame = (info.frameCount != g_warmupStartFrameCount);
            const bool t2xConverged =
                advancedFrame &&
                t2x.active &&
                t2x.width == info.wInt &&
                t2x.height == info.hInt &&
                t2x.frameCount == info.frameCount &&
                !t2x.wasCameraCut;
            const bool fallbackReady =
                (g_phaseFramesElapsed >= kMaxT2xConvergeFrames) ||
                (!t2x.active && g_phaseFramesElapsed >= 2U);

            if (t2xConverged || fallbackReady) {
                if (!t2xConverged) {
                    log::Debug("PhotoModeCapture: T2x convergence fallback after %u frames (active=%d, cut=%d, fc=%u/%u).",
                               g_phaseFramesElapsed,
                               t2x.active ? 1 : 0,
                               t2x.wasCameraCut ? 1 : 0,
                               t2x.frameCount,
                               info.frameCount);
                }
                captureReq = g_activeReq;
                shouldCaptureNow = true;
                shouldRestoreScale = g_scaleBumpApplied;
                g_scaleBumpApplied = false;
                g_phase = CapturePhase::Idle;
                g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
            }
            break;
        }
    }

    ReleaseSRWLockExclusive(&g_stateLock);

    if (scaleToApply > 0.0f) {
        ru::engine::SetTemporaryResolutionScaleOverride(scaleToApply);
    }

    if (shouldCaptureNow) {
        const bool enqueued = EnqueueReadbackJobOnRenderThread(info, captureReq);
        if (shouldRestoreScale) {
            ru::engine::SetTemporaryResolutionScaleOverride(0.0f);
        }
        if (!enqueued && captureReq.onComplete) {
            captureReq.onComplete(false, L"", 0U, 0U);
        }
    }
}

} // namespace

void InstallPhotoModeCapture() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    g_shuttingDown.store(false, std::memory_order_release);

    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    if (!VerifyPdataBoundsContaining(kAddrDrawViewPreResample, kAddrDrawViewStart, kAddrDrawViewMinEnd) ||
        !mem::IsMemoryReadable(kAddrDrawViewPreResample, sizeof(kSigDrawViewPreResample)) ||
        std::memcmp(
            reinterpret_cast<const void*>(kAddrDrawViewPreResample),
            kSigDrawViewPreResample,
            sizeof(kSigDrawViewPreResample)) != 0) {
        log::Warn("PhotoModeCapture: WorldRenderer::drawView .pdata or 23B signature mismatch at 0x%llX; skipping.",
                  static_cast<unsigned long long>(kAddrDrawViewPreResample));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_workerStop.store(false, std::memory_order_release);
    g_workerWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_workerWakeEvent) {
        log::Error("PhotoModeCapture: CreateEventW failed (err=%lu).", GetLastError());
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_workerThread = CreateThread(nullptr, 0, &CaptureWorkerThreadProc, nullptr, 0, nullptr);
    if (!g_workerThread) {
        log::Error("PhotoModeCapture: CreateThread failed (err=%lu).", GetLastError());
        CloseHandle(g_workerWakeEvent);
        g_workerWakeEvent = nullptr;
        g_installed.store(false, std::memory_order_release);
        return;
    }

    auto midRes = safetyhook::MidHook::create(
        reinterpret_cast<void*>(kAddrDrawViewPreResample),
        &MidHook_DrawViewPreResample);
    if (!midRes) {
        log::Error("PhotoModeCapture: failed to install mid-hook at 0x%llX.",
                   static_cast<unsigned long long>(kAddrDrawViewPreResample));
        g_workerStop.store(true, std::memory_order_release);
        SetEvent(g_workerWakeEvent);
        WaitForSingleObject(g_workerThread, 1000U);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
        CloseHandle(g_workerWakeEvent);
        g_workerWakeEvent = nullptr;
        g_installed.store(false, std::memory_order_release);
        return;
    }
    g_midHookDrawViewPreResample = std::move(*midRes);

    log::Info("PhotoModeCapture: armed WorldRenderer::drawView pre-resample mid-hook @ 0x%llX + WIC lossless PNG worker.",
              static_cast<unsigned long long>(kAddrDrawViewPreResample));
}

void ShutdownPhotoModeCapture() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);
    g_midHookDrawViewPreResample->reset();

    for (int i = 0; i < 100 && g_activeHookCalls.load(std::memory_order_acquire) != 0U; ++i) {
        Sleep(1U);
    }

    bool restoreScale = false;
    AcquireSRWLockExclusive(&g_stateLock);
    restoreScale = g_scaleBumpApplied;
    g_scaleBumpApplied = false;
    g_phase = CapturePhase::Idle;
    g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
    g_activeReq = CaptureRequest{};
    ReleaseSRWLockExclusive(&g_stateLock);

    if (restoreScale) {
        ru::engine::SetTemporaryResolutionScaleOverride(0.0f);
    }

    // Drop queued unstarted jobs immediately so shutdown only waits for the in-flight WIC job.
    AcquireSRWLockExclusive(&g_queueLock);
    const size_t droppedCount = g_encodeQueue->size();
    g_encodeQueue->clear();
    if (droppedCount > 0U) {
        g_pendingEncodeCount.fetch_sub(droppedCount, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_queueLock);

    g_workerStop.store(true, std::memory_order_release);
    if (g_workerWakeEvent) {
        SetEvent(g_workerWakeEvent);
    }

    bool threadExited = true;
    if (g_workerThread) {
        using FnRtlDllShutdownInProgress = BOOLEAN(NTAPI*)();
        bool processShuttingDown = false;
        if (HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll")) {
            if (auto fn = reinterpret_cast<FnRtlDllShutdownInProgress>(
                    GetProcAddress(hNtdll, "RtlDllShutdownInProgress"))) {
                processShuttingDown = (fn() != FALSE);
            }
        }
        // Wait up to 4000 ms for in-flight PNG encoding to finish without stalling under OS Loader Lock.
        const DWORD waitMs = processShuttingDown ? 0U : 4000U;
        threadExited = (WaitForSingleObject(g_workerThread, waitMs) == WAIT_OBJECT_0);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
    }
    if (g_workerWakeEvent && threadExited) {
        CloseHandle(g_workerWakeEvent);
        g_workerWakeEvent = nullptr;
    }

    if (threadExited) {
        AcquireSRWLockExclusive(&g_queueLock);
        g_encodeQueue->clear();
        g_pendingEncodeCount.store(0U, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_queueLock);
    }
}

bool RequestCapture(const CaptureRequest& req) noexcept {
    if (!g_installed.load(std::memory_order_acquire) ||
        g_shuttingDown.load(std::memory_order_acquire)) {
        return false;
    }

    if (g_pendingEncodeCount.load(std::memory_order_acquire) >= kMaxQueuedEncodeJobs) {
        log::Warn("PhotoModeCapture: encode queue full (%zu pending); ignoring shutter request.",
                  kMaxQueuedEncodeJobs);
        return false;
    }

    AcquireSRWLockExclusive(&g_stateLock);
    if (g_phase != CapturePhase::Idle) {
        ReleaseSRWLockExclusive(&g_stateLock);
        return false;
    }

    g_activeReq = req;
    g_targetW = 0U;
    g_targetH = 0U;
    g_phaseFramesElapsed = 0U;
    g_warmupStartFrameCount = 0U;
    g_scaleBumpApplied = false;
    g_phase = CapturePhase::Armed;
    g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Armed), std::memory_order_release);
    ReleaseSRWLockExclusive(&g_stateLock);
    return true;
}

bool IsCaptureBusy() noexcept {
    return g_phaseAtomic.load(std::memory_order_acquire) != static_cast<uint32_t>(CapturePhase::Idle);
}

void CancelCapture() noexcept {
    bool restoreScale = false;
    AcquireSRWLockExclusive(&g_stateLock);
    if (g_phase != CapturePhase::Idle) {
        restoreScale = g_scaleBumpApplied;
        g_scaleBumpApplied = false;
        g_targetW = 0U;
        g_targetH = 0U;
        g_phaseFramesElapsed = 0U;
        g_warmupStartFrameCount = 0U;
        g_phase = CapturePhase::Idle;
        g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
        g_activeReq = CaptureRequest{};
    }
    ReleaseSRWLockExclusive(&g_stateLock);

    if (restoreScale) {
        ru::engine::SetTemporaryResolutionScaleOverride(0.0f);
    }
}

} // namespace ru::photomode
