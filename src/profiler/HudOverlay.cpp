// SPDX-License-Identifier: MIT
#include "profiler/HudOverlay.h"
#include "profiler/GpuProfiler.h"
#include "profiler/ProfilerCore.h"

#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "display/D3d11Helpers.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <type_traits>
#include <vector>

namespace ru::profiler {
namespace {

using ru::mem::SafeRelease;

struct Color {
    float r, g, b, a;
};

constexpr Color Rgba(uint32_t hex, float a = 1.0f) noexcept {
    return Color{
        static_cast<float>((hex >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((hex >> 8) & 0xFFu) / 255.0f,
        static_cast<float>(hex & 0xFFu) / 255.0f,
        a,
    };
}

constexpr Color kColBg      = Rgba(0x0A0C10, 0.80f);
constexpr Color kColGraphBg = Rgba(0x06070A, 0.85f);
constexpr Color kColBorder  = Rgba(0xFFFFFF, 0.14f);
constexpr Color kColDivider = Rgba(0xFFFFFF, 0.08f);

constexpr Color kColText    = Rgba(0xEAECEF, 1.00f);
constexpr Color kColMuted   = Rgba(0x8C95A3, 1.00f);
constexpr Color kColDim     = Rgba(0x5E6775, 1.00f);

constexpr Color kColGood    = Rgba(0x4ADE80, 1.00f);
constexpr Color kColWarn    = Rgba(0xFBBF24, 1.00f);
constexpr Color kColBad     = Rgba(0xF87171, 1.00f);

constexpr char kHudShaderSource[] = R"(
struct VSIn {
    float2 pos    : POSITION;
    float2 uv     : TEXCOORD0;
    float4 col    : COLOR0;
    float2 params : TEXCOORD1;
};
struct PSIn {
    float4 pos    : SV_POSITION;
    float2 uv     : TEXCOORD0;
    float4 col    : COLOR0;
    float2 params : TEXCOORD1;
};
Texture2D<float> gFont : register(t0);
SamplerState gSamp : register(s0);

PSIn HudVS(VSIn v) {
    PSIn o;
    o.pos    = float4(v.pos, 0.0, 1.0);
    o.uv     = v.uv;
    o.col    = v.col;
    o.params = v.params;
    return o;
}

float4 HudPS(PSIn p) : SV_Target {
    if (p.params.y < 0.5) {
        return float4(p.col.rgb, p.col.a * gFont.Sample(gSamp, p.uv));
    }
    if (p.params.y < 1.5) {
        return p.col;
    }
    float cov = saturate(0.5 + p.params.x - abs(p.uv.y));
    return float4(p.col.rgb, p.col.a * cov);
}
)";

struct HudVertex {
    float x, y;
    float u, v;
    float r, g, b, a;
    float halfW, mode; // mode: 0=glyph, 1=solid, 2=AA line
};

constexpr size_t kMaxVerts   = 32768u;
constexpr int    kAtlasW     = 1024;
constexpr int    kAtlasH     = 256;
constexpr int    kFirstChar  = 32;
constexpr int    kLastChar   = 126;
constexpr int    kGlyphCount = kLastChar - kFirstChar + 1;

enum FontId : int {
    FontLarge = 0,
    FontLabel = 1,
    FontMono  = 2,
    FontCount
};

struct GlyphInfo {
    float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
    float w  = 0.0f, h  = 0.0f;
    float advance = 0.0f;
};

struct FontTier {
    GlyphInfo glyphs[kGlyphCount]{};
    float     lineHeight = 14.0f;
    float     ascent     = 11.0f;
    bool      valid      = false;
};

std::atomic<bool>         g_hudShuttingDown{false};
std::atomic<uint32_t>     g_hudActiveCalls{0};
SRWLOCK                   g_hudLock     = SRWLOCK_INIT;
ID3D11Device*             g_device      = nullptr;
ID3D11VertexShader*       g_vs          = nullptr;
ID3D11PixelShader*        g_ps          = nullptr;
ID3D11InputLayout*        g_layout      = nullptr;
ID3D11Buffer*             g_vb          = nullptr;
ID3D11ShaderResourceView* g_fontSrv     = nullptr;
ID3D11SamplerState*       g_sampler     = nullptr;
ID3D11BlendState*         g_blend       = nullptr;
ID3D11RasterizerState*    g_rast        = nullptr;
ID3D11DepthStencilState*  g_depth       = nullptr;
bool                      g_initFailed  = false;
int                       g_bakedScaleQ = -1;
FontTier                  g_fonts[FontCount]{};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<std::vector<HudVertex>>>);
ru::NoDestruct<std::vector<HudVertex>> g_verts{};

struct HudCallGuard {
    bool entered = false;

    HudCallGuard() noexcept {
        if (g_hudShuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        AcquireSRWLockShared(&g_hudLock);
        if (g_hudShuttingDown.load(std::memory_order_acquire)) {
            ReleaseSRWLockShared(&g_hudLock);
            return;
        }
        g_hudActiveCalls.fetch_add(1u, std::memory_order_acq_rel);
        entered = true;
    }

    ~HudCallGuard() noexcept {
        if (entered) {
            g_hudActiveCalls.fetch_sub(1u, std::memory_order_acq_rel);
            ReleaseSRWLockShared(&g_hudLock);
        }
    }

    HudCallGuard(const HudCallGuard&) = delete;
    HudCallGuard& operator=(const HudCallGuard&) = delete;
};

void ReleasePipelineResourcesLocked() noexcept {
    SafeRelease(g_depth);
    SafeRelease(g_rast);
    SafeRelease(g_blend);
    SafeRelease(g_sampler);
    SafeRelease(g_vb);
    SafeRelease(g_fontSrv);
    SafeRelease(g_layout);
    SafeRelease(g_ps);
    SafeRelease(g_vs);
    g_bakedScaleQ = -1;
}

void ReleaseHudResourcesLocked() noexcept {
    ReleasePipelineResourcesLocked();
    SafeRelease(g_device);
    g_initFailed = false;
}

// 500 ms sample-and-hold latch for numeric text (graph stays live every frame).
HudSnapshot  g_latchedSnap{};
MvGpuTimings g_latchedMv{};
bool         g_latchInit    = false;
int64_t      g_lastLatchQpc = 0;

SRWLOCK g_extraUiLock = SRWLOCK_INIT;
char    g_bufferBanner[160]{};
char    g_customToastText[160]{};
int64_t g_customToastExpireQpc = 0;

void GetExtraUiSnapshot(char (&outBanner)[160], char (&outToast)[160], bool& outHasToast) noexcept {
    outBanner[0] = '\0';
    outToast[0]  = '\0';
    outHasToast  = false;
    const int64_t now = QueryQpcNow();
    AcquireSRWLockShared(&g_extraUiLock);
    std::snprintf(outBanner, sizeof(outBanner), "%s", g_bufferBanner);
    if (g_customToastExpireQpc > 0 && now < g_customToastExpireQpc && g_customToastText[0] != '\0') {
        std::snprintf(outToast, sizeof(outToast), "%s", g_customToastText);
        outHasToast = true;
    }
    ReleaseSRWLockShared(&g_extraUiLock);
}

void UpdateLatchedSnapshot(const HudSnapshot& live, const MvGpuTimings& liveMv) noexcept {
    const int64_t now = QueryQpcNow();
    const bool uiChanged = !g_latchInit ||
                           live.overlayEnabled != g_latchedSnap.overlayEnabled ||
                           live.showToast != g_latchedSnap.showToast ||
                           liveMv.valid != g_latchedMv.valid;
    const double elapsedMs = (g_lastLatchQpc > 0 && now >= g_lastLatchQpc)
                                 ? (static_cast<double>(now - g_lastLatchQpc) * QueryQpcFrequencyInvMs())
                                 : 1000.0;
    if (uiChanged || elapsedMs >= 500.0) {
        g_latchedSnap  = live;
        g_latchedMv    = liveMv;
        g_lastLatchQpc = now;
        g_latchInit    = true;
    }
}

int CALLBACK FontEnumProc(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lParam) {
    *reinterpret_cast<bool*>(lParam) = true;
    return 0;
}

bool IsFontInstalled(HDC hdc, const wchar_t* faceName) noexcept {
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    std::wcsncpy(lf.lfFaceName, faceName, LF_FACESIZE - 1);
    bool found = false;
    EnumFontFamiliesExW(hdc, &lf, &FontEnumProc, reinterpret_cast<LPARAM>(&found), 0);
    return found;
}

bool BakeFontAtlas(ID3D11Device* dev, float uiScale) noexcept {
    const int scaleQ = static_cast<int>(std::lround(uiScale * 100.0f));
    if (g_fontSrv != nullptr && g_bakedScaleQ == scaleQ) {
        return true;
    }

    HDC hdc = CreateCompatibleDC(nullptr);
    if (hdc == nullptr) {
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = kAtlasW;
    bmi.bmiHeader.biHeight      = -kAtlasH;
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP bmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (bmp == nullptr || dibBits == nullptr) {
        if (bmp != nullptr) { DeleteObject(bmp); }
        DeleteDC(hdc);
        return false;
    }

    HGDIOBJ oldBmp = SelectObject(hdc, bmp);
    std::memset(dibBits, 0, static_cast<size_t>(kAtlasW) * static_cast<size_t>(kAtlasH) * 4u);
    SetBkMode(hdc, OPAQUE);
    SetBkColor(hdc, RGB(0, 0, 0));
    SetTextColor(hdc, RGB(255, 255, 255));

    const wchar_t* uiFace   = IsFontInstalled(hdc, L"Segoe UI") ? L"Segoe UI" : L"Arial";
    const wchar_t* monoFace = IsFontInstalled(hdc, L"Cascadia Mono") ? L"Cascadia Mono" : L"Consolas";

    struct FontSpec {
        const wchar_t* face;
        int            pxHeight;
        int            weight;
    };
    const FontSpec specs[FontCount] = {
        { monoFace, std::max(12, static_cast<int>(std::lround(18.0f * uiScale))), FW_SEMIBOLD },
        { uiFace,   std::max(10, static_cast<int>(std::lround(12.0f * uiScale))), FW_NORMAL   },
        { monoFace, std::max(10, static_cast<int>(std::lround(12.0f * uiScale))), FW_MEDIUM   },
    };

    int penX = 2;
    int penY = 2;
    int rowH = 0;

    for (int f = 0; f < FontCount; ++f) {
        FontTier& tier = g_fonts[f];
        tier = FontTier{};

        LOGFONTW lf{};
        lf.lfHeight       = -specs[f].pxHeight;
        lf.lfWeight       = specs[f].weight;
        lf.lfCharSet      = DEFAULT_CHARSET;
        lf.lfQuality      = ANTIALIASED_QUALITY;
        lf.lfOutPrecision = OUT_TT_PRECIS;
        std::wcsncpy(lf.lfFaceName, specs[f].face, LF_FACESIZE - 1);

        HFONT hf = CreateFontIndirectW(&lf);
        if (hf == nullptr) {
            continue;
        }
        HGDIOBJ oldFont = SelectObject(hdc, hf);
        TEXTMETRICW tm{};
        GetTextMetricsW(hdc, &tm);
        tier.lineHeight = static_cast<float>(tm.tmHeight);
        tier.ascent     = static_cast<float>(tm.tmAscent);

        for (int g = 0; g < kGlyphCount; ++g) {
            const wchar_t ch = static_cast<wchar_t>(kFirstChar + g);
            SIZE sz{};
            GetTextExtentPoint32W(hdc, &ch, 1, &sz);
            const int gw = std::max(1, static_cast<int>(sz.cx));
            const int gh = std::max(1, static_cast<int>(tm.tmHeight));

            if (penX + gw + 2 >= kAtlasW) {
                penX = 2;
                penY += rowH + 2;
                rowH = 0;
            }
            if (penY + gh + 2 >= kAtlasH) {
                break;
            }

            ExtTextOutW(hdc, penX, penY, ETO_OPAQUE, nullptr, &ch, 1, nullptr);

            GlyphInfo& gi = tier.glyphs[g];
            gi.u0      = static_cast<float>(penX) / static_cast<float>(kAtlasW);
            gi.v0      = static_cast<float>(penY) / static_cast<float>(kAtlasH);
            gi.u1      = static_cast<float>(penX + gw) / static_cast<float>(kAtlasW);
            gi.v1      = static_cast<float>(penY + gh) / static_cast<float>(kAtlasH);
            gi.w       = static_cast<float>(gw);
            gi.h       = static_cast<float>(gh);
            gi.advance = static_cast<float>(sz.cx);

            penX += gw + 2;
            rowH = std::max(rowH, gh);
        }

        tier.valid = true;
        SelectObject(hdc, oldFont);
        DeleteObject(hf);
    }

    std::vector<uint8_t> r8(static_cast<size_t>(kAtlasW) * static_cast<size_t>(kAtlasH));
    const auto* src = static_cast<const uint8_t*>(dibBits);
    for (size_t i = 0; i < r8.size(); ++i) {
        const float v = static_cast<float>(src[i * 4u + 1u]) / 255.0f;
        const float g = (v > 0.0f) ? std::pow(v, 0.85f) : 0.0f;
        r8[i] = static_cast<uint8_t>(std::clamp(g * 255.0f + 0.5f, 0.0f, 255.0f));
    }

    SelectObject(hdc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(hdc);

    D3D11_TEXTURE2D_DESC td{};
    td.Width            = kAtlasW;
    td.Height           = kAtlasH;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_IMMUTABLE;
    td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{ r8.data(), static_cast<UINT>(kAtlasW), 0 };

    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* newSrv = nullptr;
    HRESULT hr = dev->CreateTexture2D(&td, &initData, &tex);
    if (SUCCEEDED(hr) && tex != nullptr) {
        hr = dev->CreateShaderResourceView(tex, nullptr, &newSrv);
    }
    SafeRelease(tex);
    if (FAILED(hr) || newSrv == nullptr) {
        SafeRelease(newSrv);
        return false;
    }

    SafeRelease(g_fontSrv);
    g_fontSrv     = newSrv;
    g_bakedScaleQ = scaleQ;
    return true;
}

bool EnsureResources(ID3D11Device* dev, float uiScale) noexcept {
    if (g_device == dev && g_vs != nullptr) {
        return BakeFontAtlas(dev, uiScale);
    }
    if (g_device == dev && g_initFailed) {
        return false;
    }
    ReleaseHudResourcesLocked();
    g_device = dev;
    g_device->AddRef();

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    const size_t srcLen = sizeof(kHudShaderSource) - 1u;
    if (!ru::display::CompileHlslShader("ProfilerHud", kHudShaderSource, srcLen, "HudOverlay.hlsl", "HudVS", "vs_4_0", vsBlob) ||
        !ru::display::CompileHlslShader("ProfilerHud", kHudShaderSource, srcLen, "HudOverlay.hlsl", "HudPS", "ps_4_0", psBlob)) {
        SafeRelease(vsBlob);
        SafeRelease(psBlob);
        ReleasePipelineResourcesLocked();
        g_initFailed = true;
        return false;
    }

    HRESULT hr = dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_vs);
    if (SUCCEEDED(hr)) {
        hr = dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_ps);
    }
    if (SUCCEEDED(hr)) {
        const D3D11_INPUT_ELEMENT_DESC desc[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0,  8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT,       0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        hr = dev->CreateInputLayout(desc, 4, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &g_layout);
    }
    SafeRelease(vsBlob);
    SafeRelease(psBlob);
    if (FAILED(hr) || !BakeFontAtlas(dev, uiScale)) {
        ReleasePipelineResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth      = static_cast<UINT>(kMaxVerts * sizeof(HudVertex));
    bd.Usage          = D3D11_USAGE_DYNAMIC;
    bd.BindFlags      = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_vb))) {
        ReleasePipelineResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    if (FAILED(dev->CreateSamplerState(&sd, &g_sampler))) {
        ReleasePipelineResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].BlendEnable           = TRUE;
    blend.RenderTarget[0].SrcBlend              = D3D11_BLEND_SRC_ALPHA;
    blend.RenderTarget[0].DestBlend             = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&blend, &g_blend))) {
        ReleasePipelineResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode        = D3D11_FILL_SOLID;
    rd.CullMode        = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(dev->CreateRasterizerState(&rd, &g_rast))) {
        ReleasePipelineResourcesLocked();
        g_initFailed = true;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable    = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(dev->CreateDepthStencilState(&dsd, &g_depth))) {
        ReleasePipelineResourcesLocked();
        g_initFailed = true;
        return false;
    }

    g_verts->reserve(8192);
    return true;
}

inline float ToNdcX(float px, float sw) noexcept { return (px / sw) * 2.0f - 1.0f; }
inline float ToNdcY(float py, float sh) noexcept { return 1.0f - (py / sh) * 2.0f; }

void PushQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, Color c, float halfW, float mode, float sw, float sh) noexcept {
    if (g_verts->size() + 6u > kMaxVerts) {
        return;
    }
    const float nx0 = ToNdcX(x0, sw), ny0 = ToNdcY(y0, sh);
    const float nx1 = ToNdcX(x1, sw), ny1 = ToNdcY(y1, sh);
    g_verts->push_back({ nx0, ny0, u0, v0, c.r, c.g, c.b, c.a, halfW, mode });
    g_verts->push_back({ nx1, ny0, u1, v0, c.r, c.g, c.b, c.a, halfW, mode });
    g_verts->push_back({ nx1, ny1, u1, v1, c.r, c.g, c.b, c.a, halfW, mode });
    g_verts->push_back({ nx0, ny0, u0, v0, c.r, c.g, c.b, c.a, halfW, mode });
    g_verts->push_back({ nx1, ny1, u1, v1, c.r, c.g, c.b, c.a, halfW, mode });
    g_verts->push_back({ nx0, ny1, u0, v1, c.r, c.g, c.b, c.a, halfW, mode });
}

void DrawRect(float x, float y, float w, float h, Color c, float sw, float sh) noexcept {
    PushQuad(std::floor(x), std::floor(y), std::floor(x + w), std::floor(y + h), 0.0f, 0.0f, 0.0f, 0.0f, c, 0.0f, 1.0f, sw, sh);
}

void DrawBorder(float x, float y, float w, float h, Color c, float sw, float sh) noexcept {
    const float x0 = std::floor(x), y0 = std::floor(y);
    const float w0 = std::floor(w), h0 = std::floor(h);
    DrawRect(x0, y0, w0, 1.0f, c, sw, sh);
    DrawRect(x0, y0 + h0 - 1.0f, w0, 1.0f, c, sw, sh);
    DrawRect(x0, y0 + 1.0f, 1.0f, h0 - 2.0f, c, sw, sh);
    DrawRect(x0 + w0 - 1.0f, y0 + 1.0f, 1.0f, h0 - 2.0f, c, sw, sh);
}

void DrawLineAA(float x0, float y0, float x1, float y1, float thickness, Color c, float sw, float sh) noexcept {
    if (g_verts->size() + 6u > kMaxVerts) {
        return;
    }
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.001f) {
        return;
    }
    const float halfW = thickness * 0.5f;
    const float pad = halfW + 1.0f;
    const float nx = -dy / len;
    const float ny = dx / len;
    const float ax = x0 + nx * pad, ay = y0 + ny * pad;
    const float bx = x1 + nx * pad, by = y1 + ny * pad;
    const float cx = x1 - nx * pad, cy = y1 - ny * pad;
    const float ex = x0 - nx * pad, ey = y0 - ny * pad;
    g_verts->push_back({ ToNdcX(ax, sw), ToNdcY(ay, sh), 0.0f,  pad, c.r, c.g, c.b, c.a, halfW, 2.0f });
    g_verts->push_back({ ToNdcX(bx, sw), ToNdcY(by, sh), len,   pad, c.r, c.g, c.b, c.a, halfW, 2.0f });
    g_verts->push_back({ ToNdcX(cx, sw), ToNdcY(cy, sh), len,  -pad, c.r, c.g, c.b, c.a, halfW, 2.0f });
    g_verts->push_back({ ToNdcX(ax, sw), ToNdcY(ay, sh), 0.0f,  pad, c.r, c.g, c.b, c.a, halfW, 2.0f });
    g_verts->push_back({ ToNdcX(cx, sw), ToNdcY(cy, sh), len,  -pad, c.r, c.g, c.b, c.a, halfW, 2.0f });
    g_verts->push_back({ ToNdcX(ex, sw), ToNdcY(ey, sh), 0.0f, -pad, c.r, c.g, c.b, c.a, halfW, 2.0f });
}

float MeasureText(FontId id, const char* text) noexcept {
    if (text == nullptr || !g_fonts[id].valid) {
        return 0.0f;
    }
    float w = 0.0f;
    for (const char* p = text; *p != '\0'; ++p) {
        int ch = static_cast<unsigned char>(*p);
        if (ch < kFirstChar || ch > kLastChar) { ch = '?'; }
        w += g_fonts[id].glyphs[ch - kFirstChar].advance;
    }
    return w;
}

void DrawText(FontId id, float x, float y, const char* text, Color c, float sw, float sh) noexcept {
    if (text == nullptr || !g_fonts[id].valid) {
        return;
    }
    float cx = std::floor(x);
    const float cy = std::floor(y);
    const FontTier& tier = g_fonts[id];
    for (const char* p = text; *p != '\0'; ++p) {
        int ch = static_cast<unsigned char>(*p);
        if (ch < kFirstChar || ch > kLastChar) { ch = '?'; }
        const GlyphInfo& gi = tier.glyphs[ch - kFirstChar];
        if (ch != ' ') {
            PushQuad(cx, cy, cx + gi.w, cy + gi.h, gi.u0, gi.v0, gi.u1, gi.v1, c, 0.0f, 0.0f, sw, sh);
        }
        cx += gi.advance;
    }
}

void DrawTextRight(FontId id, float xRight, float y, const char* text, Color c, float sw, float sh) noexcept {
    DrawText(id, xRight - MeasureText(id, text), y, text, c, sw, sh);
}

Color FrameColor(double ms) noexcept {
    if (ms >= 16.667) { return kColBad; }
    if (ms >= 8.333)  { return kColWarn; }
    return kColGood;
}

void DrawGraph(float x, float y, float w, float h, const HudSnapshot& live, float s, float sw, float sh) noexcept {
    DrawRect(x, y, w, h, kColGraphBg, sw, sh);
    DrawBorder(x, y, w, h, kColDivider, sw, sh);

    float maxSeen = 0.0f;
    for (size_t i = 0; i < live.sparklineCount; ++i) {
        maxSeen = std::max(maxSeen, static_cast<float>(live.sparklineMs[i]));
    }
    const float maxMs = (maxSeen > 30.0f) ? 50.0f : ((maxSeen > 15.0f) ? 33.333f : 16.667f);

    const float gx = x + 2.0f;
    const float gy = y + 2.0f;
    const float gw = w - 4.0f;
    const float gh = h - 4.0f;

    auto drawRef = [&](float ms) {
        if (ms >= maxMs * 0.96f) { return; }
        const float ly = gy + gh * (1.0f - ms / maxMs);
        DrawRect(gx, ly, gw, 1.0f, kColDivider, sw, sh);
    };
    drawRef(8.333f);
    drawRef(16.667f);

    if (live.sparklineCount < 2u) {
        return;
    }
    const size_t n = live.sparklineCount;
    const float stepX = gw / 179.0f;
    const size_t startIdx = 180u - n;

    for (size_t i = 0; i + 1u < n; ++i) {
        const float ms0 = static_cast<float>(live.sparklineMs[i]);
        const float ms1 = static_cast<float>(live.sparklineMs[i + 1u]);
        const float x0 = gx + static_cast<float>(startIdx + i) * stepX;
        const float x1 = gx + static_cast<float>(startIdx + i + 1u) * stepX;
        const float y0 = gy + gh * (1.0f - std::clamp(ms0 / maxMs, 0.0f, 1.0f));
        const float y1 = gy + gh * (1.0f - std::clamp(ms1 / maxMs, 0.0f, 1.0f));
        DrawLineAA(x0, y0, x1, y1, 1.25f * s, FrameColor(std::max(ms0, ms1)), sw, sh);
        if (live.sparklineHitch[i] != 0u) {
            DrawRect(x0, gy, 1.0f, 3.0f * s, kColBad, sw, sh);
        }
    }
}

void DrawGridCell(float x, float y, float w, const char* lbl, double ms, float sw, float sh) noexcept {
    DrawText(FontLabel, x, y, lbl, kColMuted, sw, sh);
    char val[24]{};
    std::snprintf(val, sizeof(val), "%.2f", ms);
    DrawTextRight(FontMono, x + w, y, val, (ms >= 8.333) ? kColWarn : kColText, sw, sh);
}

void BuildOverlayGeometry(
    const HudSnapshot& live,
    const MvGpuTimings& liveMv,
    const char* banner,
    const char* customToast,
    bool hasCustomToast,
    float s,
    float sw,
    float sh) noexcept {
    g_verts->clear();
    UpdateLatchedSnapshot(live, liveMv);
    const HudSnapshot& num  = g_latchedSnap;
    const MvGpuTimings& mv  = g_latchedMv;

    const float margin = 12.0f * s;
    const float pad    = 10.0f * s;
    const float panelW = 336.0f * s;
    const float innerW = panelW - pad * 2.0f;
    const float largeH = g_fonts[FontLarge].lineHeight;
    const float labelH = g_fonts[FontLabel].lineHeight;
    const float monoH  = g_fonts[FontMono].lineHeight;
    const float graphH = 40.0f * s;
    const float extraRowH = mv.valid ? (monoH + 3.0f * s) : 0.0f;
    const float panelH = pad * 2.0f + largeH + 2.0f * s + monoH + 6.0f * s + graphH + 7.0f * s + monoH * 2.0f + 3.0f * s + extraRowH;

    const float originX = sw - margin - panelW;
    const float originY = margin;

    if (live.overlayEnabled) {
        DrawRect(originX, originY, panelW, panelH, kColBg, sw, sh);
        DrawBorder(originX, originY, panelW, panelH, kColBorder, sw, sh);

        float cy = originY + pad;
        char buf[64]{};

        // Row 1: fixed tabular columns so 2-digit <-> 3-digit FPS never shifts anything.
        const float baseDy = g_fonts[FontLarge].ascent - g_fonts[FontLabel].ascent;
        const float monoDy = g_fonts[FontLarge].ascent - g_fonts[FontMono].ascent;

        std::snprintf(buf, sizeof(buf), "%5.1f", num.instantFps);
        DrawTextRight(FontLarge, originX + pad + 56.0f * s, cy, buf, FrameColor(num.frameMs), sw, sh);
        DrawText(FontLabel, originX + pad + 60.0f * s, cy + baseDy, "FPS", kColMuted, sw, sh);

        std::snprintf(buf, sizeof(buf), "%5.2f", num.frameMs);
        DrawTextRight(FontMono, originX + pad + 132.0f * s, cy + monoDy, buf, kColText, sw, sh);
        DrawText(FontLabel, originX + pad + 136.0f * s, cy + baseDy, "ms", kColMuted, sw, sh);

        std::snprintf(buf, sizeof(buf), "H:%u", num.hitchCount);
        DrawTextRight(FontMono, originX + panelW - pad, cy + baseDy, buf, (num.hitchCount > 0) ? kColBad : kColDim, sw, sh);
        if (live.tracyConnected) {
            DrawTextRight(FontLabel, originX + panelW - pad - 48.0f * s, cy + baseDy, "TRACY", kColGood, sw, sh);
        }
        cy += largeH + 2.0f * s;

        // Row 2: fixed columns for AVG / 1% / 0.1%.
        DrawText(FontLabel, originX + pad, cy, "AVG", kColMuted, sw, sh);
        std::snprintf(buf, sizeof(buf), "%5.1f", num.avgFps);
        DrawTextRight(FontMono, originX + pad + 66.0f * s, cy, buf, kColMuted, sw, sh);

        DrawText(FontLabel, originX + pad + 84.0f * s, cy, "1%", kColMuted, sw, sh);
        std::snprintf(buf, sizeof(buf), "%5.1f", num.low1Fps);
        DrawTextRight(FontMono, originX + pad + 140.0f * s, cy, buf, kColMuted, sw, sh);

        DrawText(FontLabel, originX + pad + 158.0f * s, cy, "0.1%", kColMuted, sw, sh);
        std::snprintf(buf, sizeof(buf), "%5.1f", num.low01Fps);
        DrawTextRight(FontMono, originX + pad + 226.0f * s, cy, buf, kColMuted, sw, sh);
        cy += monoH + 6.0f * s;

        // Live frametime graph.
        DrawGraph(originX + pad, cy, innerW, graphH, live, s, sw, sh);
        cy += graphH + 7.0f * s;

        // 2x4 (or 3x4 when MV GPU timings are active) fixed grid.
        const float gap = 12.0f * s;
        const float cw  = (innerW - gap * 3.0f) * 0.25f;
        const float gx  = originX + pad;
        DrawGridCell(gx,                 cy, cw, "MAIN", num.mainMs,      sw, sh);
        DrawGridCell(gx + (cw + gap),    cy, cw, "RND",  num.renderJobMs, sw, sh);
        DrawGridCell(gx + (cw + gap)*2,  cy, cw, "GPU",  num.gpuMs,       sw, sh);
        DrawGridCell(gx + (cw + gap)*3,  cy, cw, "HVK",  num.havokMs,     sw, sh);
        cy += monoH + 3.0f * s;
        DrawGridCell(gx,                 cy, cw, "STRM", num.streamingMs, sw, sh);
        DrawGridCell(gx + (cw + gap),    cy, cw, "UI",   num.uiMs,        sw, sh);
        DrawGridCell(gx + (cw + gap)*2,  cy, cw, "RU",   num.ruMidHookMs, sw, sh);
        DrawGridCell(gx + (cw + gap)*3,  cy, cw, "WAIT", num.lockWaitMs,  sw, sh);
        if (mv.valid) {
            cy += monoH + 3.0f * s;
            const double mvTot = mv.mvCameraMs + mv.mvDynamicMs + mv.reactiveMaskMs;
            DrawGridCell(gx,                cy, cw, "MVC", mv.mvCameraMs,     sw, sh);
            DrawGridCell(gx + (cw + gap),   cy, cw, "MVD", mv.mvDynamicMs,    sw, sh);
            DrawGridCell(gx + (cw + gap)*2, cy, cw, "RCT", mv.reactiveMaskMs, sw, sh);
            DrawGridCell(gx + (cw + gap)*3, cy, cw, "MVT", mvTot,             sw, sh);
        }
    }

    if (banner != nullptr && banner[0] != '\0') {
        const float bannerH = labelH + 10.0f * s;
        const float bw = std::min(sw - margin * 2.0f, MeasureText(FontLabel, banner) + 16.0f * s);
        DrawRect(margin, margin, bw, bannerH, kColBg, sw, sh);
        DrawBorder(margin, margin, bw, bannerH, kColWarn, sw, sh);
        DrawText(FontLabel, margin + 8.0f * s, margin + 5.0f * s, banner, kColText, sw, sh);
    }

    float nextToastY = live.overlayEnabled ? (originY + panelH + 6.0f * s) : margin;
    const float toastH = labelH + 10.0f * s;
    if (live.showToast) {
        const float tw = std::min(sw - margin * 2.0f, MeasureText(FontLabel, live.toastText) + 16.0f * s);
        const float tx = sw - margin - tw;
        DrawRect(tx, nextToastY, tw, toastH, kColBg, sw, sh);
        DrawBorder(tx, nextToastY, tw, toastH, kColGood, sw, sh);
        DrawText(FontLabel, tx + 8.0f * s, nextToastY + 5.0f * s, live.toastText, kColGood, sw, sh);
        nextToastY += toastH + 4.0f * s;
    }
    if (hasCustomToast && customToast != nullptr && customToast[0] != '\0') {
        const float tw = std::min(sw - margin * 2.0f, MeasureText(FontLabel, customToast) + 16.0f * s);
        const float tx = sw - margin - tw;
        DrawRect(tx, nextToastY, tw, toastH, kColBg, sw, sh);
        DrawBorder(tx, nextToastY, tw, toastH, kColGood, sw, sh);
        DrawText(FontLabel, tx + 8.0f * s, nextToastY + 5.0f * s, customToast, kColGood, sw, sh);
    }
}

struct SavedD3dState {
    ID3D11RasterizerState*    rast       = nullptr;
    ID3D11BlendState*         blend      = nullptr;
    FLOAT                     blendFac[4]{};
    UINT                      sampleMask = 0;
    ID3D11DepthStencilState*  depth      = nullptr;
    UINT                      stencilRef = 0;
    UINT                      vpCount    = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT            vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    ID3D11RenderTargetView*   rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView*   dsv        = nullptr;
    ID3D11InputLayout*        layout     = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  topo       = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer*             vb         = nullptr;
    UINT                      vbStride   = 0;
    UINT                      vbOffset   = 0;
    ID3D11VertexShader*       vs         = nullptr;
    ID3D11PixelShader*        ps         = nullptr;
    ID3D11GeometryShader*     gs         = nullptr;
    ID3D11HullShader*         hs         = nullptr;
    ID3D11DomainShader*       ds         = nullptr;
    ID3D11ShaderResourceView* psSrv      = nullptr;
    ID3D11SamplerState*       psSamp     = nullptr;

    void Save(ID3D11DeviceContext* ctx) noexcept {
        ctx->RSGetState(&rast);
        ctx->OMGetBlendState(&blend, blendFac, &sampleMask);
        ctx->OMGetDepthStencilState(&depth, &stencilRef);
        ctx->RSGetViewports(&vpCount, vps);
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ctx->IAGetInputLayout(&layout);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->IAGetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        ctx->PSGetShaderResources(0, 1, &psSrv);
        ctx->PSGetSamplers(0, 1, &psSamp);
    }

    void Restore(ID3D11DeviceContext* ctx) noexcept {
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        ctx->RSSetViewports(vpCount, vps);
        ctx->RSSetState(rast);
        ctx->OMSetBlendState(blend, blendFac, sampleMask);
        ctx->OMSetDepthStencilState(depth, stencilRef);
        ctx->IASetInputLayout(layout);
        ctx->IASetPrimitiveTopology(topo);
        ctx->IASetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        ctx->HSSetShader(hs, nullptr, 0);
        ctx->DSSetShader(ds, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &psSrv);
        ctx->PSSetSamplers(0, 1, &psSamp);

        for (auto*& rtv : rtvs) { SafeRelease(rtv); }
        SafeRelease(dsv);
        SafeRelease(rast);
        SafeRelease(blend);
        SafeRelease(depth);
        SafeRelease(layout);
        SafeRelease(vb);
        SafeRelease(vs);
        SafeRelease(ps);
        SafeRelease(gs);
        SafeRelease(hs);
        SafeRelease(ds);
        SafeRelease(psSrv);
        SafeRelease(psSamp);
    }
};

} // namespace

void SetHudBufferBanner(const char* text) noexcept {
    AcquireSRWLockExclusive(&g_extraUiLock);
    std::snprintf(g_bufferBanner, sizeof(g_bufferBanner), "%s", text ? text : "");
    ReleaseSRWLockExclusive(&g_extraUiLock);
}

void ShowHudToast(const char* text, double durationSec) noexcept {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const int64_t expire = (durationSec > 0.0)
        ? (QueryQpcNow() + static_cast<int64_t>(durationSec * static_cast<double>(freq.QuadPart)))
        : 0;
    AcquireSRWLockExclusive(&g_extraUiLock);
    std::snprintf(g_customToastText, sizeof(g_customToastText), "%s", text ? text : "");
    g_customToastExpireQpc = expire;
    ReleaseSRWLockExclusive(&g_extraUiLock);
}

void RenderHudOverlay(void* swapChainPtr) noexcept {
    HudCallGuard guard;
    if (!guard.entered || swapChainPtr == nullptr || ru::state::IsPhotoModeActive()) {
        return;
    }
    HudSnapshot snap{};
    GetHudSnapshot(snap);
    char banner[160]{};
    char customToast[160]{};
    bool hasCustomToast = false;
    GetExtraUiSnapshot(banner, customToast, hasCustomToast);
    if (!snap.overlayEnabled && !snap.showToast && banner[0] == '\0' && !hasCustomToast) {
        return;
    }

    auto* swapChain = static_cast<IDXGISwapChain*>(swapChainPtr);
    ID3D11Device* dev = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
        return;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (ctx == nullptr) {
        SafeRelease(dev);
        return;
    }

    ID3D11Texture2D* backbuf = nullptr;
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))) || backbuf == nullptr) {
        SafeRelease(ctx);
        SafeRelease(dev);
        return;
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    backbuf->GetDesc(&bbDesc);
    if (bbDesc.Width == 0u || bbDesc.Height == 0u) {
        SafeRelease(backbuf);
        SafeRelease(ctx);
        SafeRelease(dev);
        return;
    }
    const float sw = static_cast<float>(bbDesc.Width);
    const float sh = static_cast<float>(bbDesc.Height);
    const float uiScale = std::clamp(sh / 1080.0f, 0.85f, 1.85f);

    if (!EnsureResources(dev, uiScale)) {
        SafeRelease(backbuf);
        SafeRelease(ctx);
        SafeRelease(dev);
        return;
    }

    ID3D11RenderTargetView* rtv = nullptr;
    const HRESULT rtvHr = dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
    SafeRelease(backbuf);
    if (FAILED(rtvHr) || rtv == nullptr) {
        SafeRelease(ctx);
        SafeRelease(dev);
        return;
    }

    const MvGpuTimings liveMv = GetMvGpuTimings();
    BuildOverlayGeometry(snap, liveMv, banner, customToast, hasCustomToast, uiScale, sw, sh);

    if (!g_verts->empty()) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(g_vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, g_verts->data(), g_verts->size() * sizeof(HudVertex));
            ctx->Unmap(g_vb, 0);

            SavedD3dState saved{};
            saved.Save(ctx);

            D3D11_VIEWPORT vp{ 0.0f, 0.0f, sw, sh, 0.0f, 1.0f };
            ctx->RSSetViewports(1, &vp);
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            ctx->RSSetState(g_rast);
            const FLOAT zeroFactor[4]{ 0, 0, 0, 0 };
            ctx->OMSetBlendState(g_blend, zeroFactor, 0xFFFFFFFFu);
            ctx->OMSetDepthStencilState(g_depth, 0);
            ctx->IASetInputLayout(g_layout);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            const UINT stride = sizeof(HudVertex);
            const UINT offset = 0;
            ctx->IASetVertexBuffers(0, 1, &g_vb, &stride, &offset);
            ctx->VSSetShader(g_vs, nullptr, 0);
            ctx->PSSetShader(g_ps, nullptr, 0);
            ctx->GSSetShader(nullptr, nullptr, 0);
            ctx->HSSetShader(nullptr, nullptr, 0);
            ctx->DSSetShader(nullptr, nullptr, 0);
            ctx->PSSetShaderResources(0, 1, &g_fontSrv);
            ctx->PSSetSamplers(0, 1, &g_sampler);
            ctx->Draw(static_cast<UINT>(g_verts->size()), 0);

            saved.Restore(ctx);
        }
    }

    SafeRelease(rtv);
    SafeRelease(ctx);
    SafeRelease(dev);
}

void ShutdownHudOverlay() noexcept {
    g_hudShuttingDown.store(true, std::memory_order_seq_cst);
    AcquireSRWLockExclusive(&g_hudLock);
    while (g_hudActiveCalls.load(std::memory_order_acquire) != 0u) {
        ReleaseSRWLockExclusive(&g_hudLock);
        SwitchToThread();
        AcquireSRWLockExclusive(&g_hudLock);
    }
    ReleaseHudResourcesLocked();
    ReleaseSRWLockExclusive(&g_hudLock);
    AcquireSRWLockExclusive(&g_extraUiLock);
    g_bufferBanner[0]      = '\0';
    g_customToastText[0]   = '\0';
    g_customToastExpireQpc = 0;
    ReleaseSRWLockExclusive(&g_extraUiLock);
}

} // namespace ru::profiler
