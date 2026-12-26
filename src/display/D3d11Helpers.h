// SPDX-License-Identifier: MIT
#pragma once

#include "core/Memory.h"

#include <d3d11_1.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {

constexpr uint32_t kD3dCompileOptLevel3 = (1U << 15); // D3DCOMPILE_OPTIMIZATION_LEVEL3

using ru::mem::SafeRelease;

using FnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

using FnD3DReflect = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    REFIID pInterface,
    void** ppReflector);

inline constexpr char kHlslFullscreenTriangleVs[] = R"(
float4 VS_FullscreenTriangle(uint vid : SV_VertexID) : SV_Position {
    float2 uv = float2((vid << 1u) & 2u, vid & 2u);
    return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}
)";

inline D3D11_VIEWPORT MakeViewport(uint32_t width, uint32_t height) noexcept {
    D3D11_VIEWPORT vp{};
    vp.Width    = static_cast<float>(width);
    vp.Height   = static_cast<float>(height);
    vp.MaxDepth = 1.0f;
    return vp;
}

// Double-precision 4x4 row-major matrix multiplication (C = A * B) and Gauss-Jordan inversion.
void MulMat4d(const double A[4][4], const double B[4][4], double C[4][4]) noexcept;
bool InvertMat4d(const double inM[4][4], double outInv[4][4]) noexcept;

// Shortest Euclidean distance from UV point (u, v) to axis-aligned box [uvMin, uvMax].
inline float UvDistToBox(float u, float v, const float uvMin[2], const float uvMax[2]) noexcept {
    const float du = (u < uvMin[0]) ? (uvMin[0] - u) : ((u > uvMax[0]) ? (u - uvMax[0]) : 0.0f);
    const float dv = (v < uvMin[1]) ? (uvMin[1] - v) : ((v > uvMax[1]) ? (v - uvMax[1]) : 0.0f);
    return std::sqrt(du * du + dv * dv);
}

// Dynamically resolves D3DCompile (and optionally D3DReflect) from d3dcompiler_47/46/43.dll.
// Keeps the resolved module pinned for process lifetime (never calls FreeLibrary on detach).
bool ResolveD3dCompilerProcs(
    FnD3DCompile& outCompile,
    FnD3DReflect& outReflect,
    const char* logTag = "D3d11Helpers") noexcept;

// Trivially destructible D3D11.1 constant-buffer slot snapshot that preserves dynamic
// ring-buffer sub-ranges (FirstConstant / NumConstants) bound via *SetConstantBuffers1.
// Deliberately has no destructor so it can be declared inside SEH (__try) functions;
// callers must invoke Release() after restoring.
template <UINT N>
struct SavedConstantBuffers {
    ID3D11Buffer* buffers[N]{};
    UINT          first[N]{};
    UINT          num[N]{};

    static bool IsSliced(ID3D11Buffer* buf, UINT firstConst, UINT numConsts) noexcept {
        return buf != nullptr &&
               numConsts >= 16u &&
               (numConsts & 15u) == 0u &&
               (firstConst & 15u) == 0u &&
               (firstConst != 0u || numConsts < 4096u);
    }

    bool HasAnySlice() const noexcept {
        for (UINT i = 0u; i < N; ++i) {
            if (IsSliced(buffers[i], first[i], num[i])) {
                return true;
            }
        }
        return false;
    }

    enum class Stage { VS, PS, CS };

    void SaveStage(Stage stage, ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1) noexcept {
        Release();
        if (ctx == nullptr) {
            return;
        }
        ID3D11DeviceContext1* localCtx1  = nullptr;
        ID3D11DeviceContext1* activeCtx1 = ctx1;
        if (activeCtx1 == nullptr &&
            SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                          reinterpret_cast<void**>(&localCtx1)))) {
            activeCtx1 = localCtx1;
        }
        if (activeCtx1 != nullptr) {
            switch (stage) {
            case Stage::VS: activeCtx1->VSGetConstantBuffers1(startSlot, N, buffers, first, num); break;
            case Stage::PS: activeCtx1->PSGetConstantBuffers1(startSlot, N, buffers, first, num); break;
            case Stage::CS: activeCtx1->CSGetConstantBuffers1(startSlot, N, buffers, first, num); break;
            }
        } else {
            switch (stage) {
            case Stage::VS: ctx->VSGetConstantBuffers(startSlot, N, buffers); break;
            case Stage::PS: ctx->PSGetConstantBuffers(startSlot, N, buffers); break;
            case Stage::CS: ctx->CSGetConstantBuffers(startSlot, N, buffers); break;
            }
        }
        SafeRelease(localCtx1);
    }

    void RestoreStage(Stage stage, ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1) const noexcept {
        if (ctx == nullptr) {
            return;
        }
        auto setPlain = [&](UINT slot, UINT count, ID3D11Buffer* const* bufs) noexcept {
            switch (stage) {
            case Stage::VS: ctx->VSSetConstantBuffers(slot, count, bufs); break;
            case Stage::PS: ctx->PSSetConstantBuffers(slot, count, bufs); break;
            case Stage::CS: ctx->CSSetConstantBuffers(slot, count, bufs); break;
            }
        };
        if (!HasAnySlice()) {
            setPlain(startSlot, N, buffers);
            return;
        }
        ID3D11DeviceContext1* localCtx1  = nullptr;
        ID3D11DeviceContext1* activeCtx1 = ctx1;
        if (activeCtx1 == nullptr &&
            SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                          reinterpret_cast<void**>(&localCtx1)))) {
            activeCtx1 = localCtx1;
        }
        if (activeCtx1 != nullptr) {
            for (UINT i = 0u; i < N; ++i) {
                if (IsSliced(buffers[i], first[i], num[i])) {
                    switch (stage) {
                    case Stage::VS: activeCtx1->VSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]); break;
                    case Stage::PS: activeCtx1->PSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]); break;
                    case Stage::CS: activeCtx1->CSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]); break;
                    }
                } else {
                    setPlain(startSlot + i, 1u, &buffers[i]);
                }
            }
        } else {
            setPlain(startSlot, N, buffers);
        }
        SafeRelease(localCtx1);
    }

    void SaveVS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        SaveStage(Stage::VS, ctx, startSlot, ctx1);
    }

    void RestoreVS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        RestoreStage(Stage::VS, ctx, startSlot, ctx1);
    }

    void SavePS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        SaveStage(Stage::PS, ctx, startSlot, ctx1);
    }

    void RestorePS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        RestoreStage(Stage::PS, ctx, startSlot, ctx1);
    }

    void SaveCS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        SaveStage(Stage::CS, ctx, startSlot, ctx1);
    }

    void RestoreCS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        RestoreStage(Stage::CS, ctx, startSlot, ctx1);
    }

    void Release() noexcept {
        for (UINT i = 0u; i < N; ++i) {
            SafeRelease(buffers[i]);
            first[i] = 0u;
            num[i]   = 0u;
        }
    }
};

// Compiles an HLSL shader using dynamically resolved D3DCompile from d3dcompiler_47/46/43.dll.
// Zero static d3dcompiler import dependency; caches DXBC bytecode in memory and deduplicates
// in-flight background compilations.
bool CompileHlslShader(
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

bool CompileHlslShaderWithPrefix(
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

// Enqueues an HLSL shader for background precompilation into the in-memory DXBC cache.
void PrecompileHlslShaderAsync(
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3,
    bool highPriority = true) noexcept;

void PrecompileHlslShaderWithPrefixAsync(
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3,
    bool highPriority = true) noexcept;

// Shader compile + D3D11 create helpers.
bool CompileAndCreateVertexShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11VertexShader*& outVs,
    ID3DBlob** outBlob = nullptr,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

bool CompileAndCreateVertexShaderWithPrefix(
    ID3D11Device* dev,
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11VertexShader*& outVs,
    ID3DBlob** outBlob = nullptr,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

bool CompileAndCreatePixelShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11PixelShader*& outPs,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

bool CompileAndCreatePixelShaderWithPrefix(
    ID3D11Device* dev,
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11PixelShader*& outPs,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

bool CompileAndCreateComputeShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11ComputeShader*& outCs,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

bool CompileAndCreateComputeShaderWithPrefix(
    ID3D11Device* dev,
    const char* logTag,
    const char* prefix,
    size_t prefixLen,
    const char* body,
    size_t bodyLen,
    const char* sourceName,
    const char* entryPoint,
    ID3D11ComputeShader*& outCs,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

// Dynamic constant buffer creation & upload helpers.
bool CreateDynamicConstantBuffer(
    ID3D11Device* dev,
    uint32_t byteWidth,
    ID3D11Buffer*& outBuf) noexcept;

template <typename T>
inline bool UpdateDynamicConstantBuffer(
    ID3D11DeviceContext* ctx,
    ID3D11Buffer* buf,
    const T& data,
    size_t copyBytes = sizeof(T)) noexcept {
    if (ctx == nullptr || buf == nullptr) {
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(buf, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) || mapped.pData == nullptr) {
        return false;
    }
    std::memcpy(mapped.pData, &data, copyBytes);
    ctx->Unmap(buf, 0u);
    return true;
}

// Trivially destructible Texture2D + view bundle (explicit Release() required).
struct Texture2DWithViews {
    ID3D11Texture2D*          tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11RenderTargetView*   rtv = nullptr;

    void Release() noexcept {
        SafeRelease(rtv);
        SafeRelease(uav);
        SafeRelease(srv);
        SafeRelease(tex);
    }
};
static_assert(std::is_trivially_destructible_v<Texture2DWithViews>);

bool CreateTex2dRtSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11RenderTargetView*& outRtv,
    ID3D11ShaderResourceView*& outSrv,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* srvDesc = nullptr) noexcept;

bool CreateTex2dUavSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11UnorderedAccessView*& outUav,
    ID3D11ShaderResourceView*& outSrv,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* srvDesc = nullptr,
    const D3D11_UNORDERED_ACCESS_VIEW_DESC* uavDesc = nullptr) noexcept;

bool CreateTex2dSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11ShaderResourceView*& outSrv) noexcept;

bool QueryTexture2DDesc(ID3D11Resource* res, D3D11_TEXTURE2D_DESC& outDesc) noexcept;

// Common fixed-function state creators.
bool CreateClampSampler(
    ID3D11Device* dev,
    bool linear,
    ID3D11SamplerState*& outSamp) noexcept;

bool CreateDepthStencilState(
    ID3D11Device* dev,
    bool depthEnable,
    D3D11_DEPTH_WRITE_MASK writeMask,
    D3D11_COMPARISON_FUNC func,
    ID3D11DepthStencilState*& outDss) noexcept;

bool CreateOpaqueBlendState(
    ID3D11Device* dev,
    ID3D11BlendState*& outBs,
    uint32_t rtCount = 1u) noexcept;

bool CreateCullNoneRasterizerState(
    ID3D11Device* dev,
    bool depthClipEnable,
    ID3D11RasterizerState*& outRs,
    int depthBias = 0,
    float depthBiasClamp = 0.0f,
    float slopeScaledDepthBias = 0.0f) noexcept;

struct FullscreenPassStates {
    ID3D11RasterizerState*   rs  = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11BlendState*        bs  = nullptr;

    bool Create(ID3D11Device* dev, bool depthClipEnable = false) noexcept;
    void Release() noexcept;
};
static_assert(std::is_trivially_destructible_v<FullscreenPassStates>);

// Unbinds CS SRVs and UAVs to prevent D3D11 resource hazards.
inline void UnbindCsResources(ID3D11DeviceContext* ctx, UINT srvCount, UINT uavCount) noexcept {
    if (ctx == nullptr) {
        return;
    }
    if (uavCount > 0u) {
        ID3D11UnorderedAccessView* nullUavs[16]{};
        for (UINT start = 0u; start < uavCount; start += 16u) {
            const UINT batch = (uavCount - start > 16u) ? 16u : (uavCount - start);
            ctx->CSSetUnorderedAccessViews(start, batch, nullUavs, nullptr);
        }
    }
    if (srvCount > 0u) {
        ID3D11ShaderResourceView* nullSrvs[16]{};
        for (UINT start = 0u; start < srvCount; start += 16u) {
            const UINT batch = (srvCount - start > 16u) ? 16u : (srvCount - start);
            ctx->CSSetShaderResources(start, batch, nullSrvs);
        }
    }
}

namespace detail {

inline void ReleasePtrArray(auto& arr) noexcept {
    for (auto*& p : arr) {
        SafeRelease(p);
    }
}

} // namespace detail

// Trivially destructible CS pipeline snapshot (explicit Release() required).
template <UINT CsSrvs, UINT CsUavs, UINT CsSamps, UINT CsCbs>
struct SavedCsState {
    ID3D11ComputeShader*       cs = nullptr;
    ID3D11ShaderResourceView*  srvs[(CsSrvs > 0u) ? CsSrvs : 1u]{};
    ID3D11UnorderedAccessView* uavs[(CsUavs > 0u) ? CsUavs : 1u]{};
    ID3D11SamplerState*        samps[(CsSamps > 0u) ? CsSamps : 1u]{};
    SavedConstantBuffers<(CsCbs > 0u) ? CsCbs : 1u> cbs{};

    void Save(ID3D11DeviceContext* ctx, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        if (ctx == nullptr) {
            return;
        }
        ctx->CSGetShader(&cs, nullptr, nullptr);
        if constexpr (CsSrvs > 0u) ctx->CSGetShaderResources(0u, CsSrvs, srvs);
        if constexpr (CsUavs > 0u) ctx->CSGetUnorderedAccessViews(0u, CsUavs, uavs);
        if constexpr (CsSamps > 0u) ctx->CSGetSamplers(0u, CsSamps, samps);
        if constexpr (CsCbs > 0u) cbs.SaveCS(ctx, 0u, ctx1);
    }

    void Restore(ID3D11DeviceContext* ctx, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        if (ctx != nullptr) {
            UnbindCsResources(ctx, CsSrvs, CsUavs);
            ctx->CSSetShader(cs, nullptr, 0u);
            if constexpr (CsCbs > 0u) cbs.RestoreCS(ctx, 0u, ctx1);
            if constexpr (CsSamps > 0u) ctx->CSSetSamplers(0u, CsSamps, samps);
            if constexpr (CsSrvs > 0u) ctx->CSSetShaderResources(0u, CsSrvs, srvs);
            if constexpr (CsUavs > 0u) ctx->CSSetUnorderedAccessViews(0u, CsUavs, uavs, nullptr);
        }
        Release();
    }

    void Release() noexcept {
        SafeRelease(cs);
        if constexpr (CsSrvs > 0u) detail::ReleasePtrArray(srvs);
        if constexpr (CsUavs > 0u) detail::ReleasePtrArray(uavs);
        if constexpr (CsSamps > 0u) detail::ReleasePtrArray(samps);
        if constexpr (CsCbs > 0u) cbs.Release();
    }
};
static_assert(std::is_trivially_destructible_v<SavedCsState<8u, 4u, 2u, 2u>>);

// Trivially destructible graphics pipeline snapshot (single ctx1 QI, explicit Release() required).
template <
    UINT OmRts,
    UINT PsSrvs,
    UINT PsSamps,
    UINT PsCbs,
    UINT VsCbs      = 0u,
    UINT VsSrvs     = 0u,
    UINT VsSamps    = 0u,
    bool SaveIaBufs   = false,
    bool SaveOm       = true,
    bool SaveVp       = true,
    bool SaveScissors = false>
struct SavedGraphicsState {
    ID3D11RenderTargetView*  rtvs[(OmRts > 0u) ? OmRts : 1u]{};
    ID3D11DepthStencilView*  dsv        = nullptr;
    UINT                     numVps     = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT           vps[SaveVp ? D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE : 1u]{};
    UINT                     numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT               scissors[SaveScissors ? D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE : 1u]{};
    ID3D11InputLayout*       il         = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo       = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader*      vs         = nullptr;
    ID3D11PixelShader*       ps         = nullptr;
    ID3D11GeometryShader*    gs         = nullptr;
    ID3D11HullShader*        hs         = nullptr;
    ID3D11DomainShader*      ds         = nullptr;
    SavedConstantBuffers<(VsCbs > 0u) ? VsCbs : 1u> vsCbs{};
    SavedConstantBuffers<(PsCbs > 0u) ? PsCbs : 1u> psCbs{};
    ID3D11ShaderResourceView* vsSrvs[(VsSrvs > 0u) ? VsSrvs : 1u]{};
    ID3D11ShaderResourceView* psSrvs[(PsSrvs > 0u) ? PsSrvs : 1u]{};
    ID3D11SamplerState*       vsSamps[(VsSamps > 0u) ? VsSamps : 1u]{};
    ID3D11SamplerState*       psSamps[(PsSamps > 0u) ? PsSamps : 1u]{};
    ID3D11Buffer*             vbs[SaveIaBufs ? 2u : 1u]{};
    UINT                      vbStrides[SaveIaBufs ? 2u : 1u]{};
    UINT                      vbOffsets[SaveIaBufs ? 2u : 1u]{};
    ID3D11Buffer*             ib         = nullptr;
    DXGI_FORMAT               ibFmt      = DXGI_FORMAT_UNKNOWN;
    UINT                      ibOff      = 0u;
    ID3D11DepthStencilState*  dss        = nullptr;
    UINT                      stencilRef = 0u;
    ID3D11BlendState*         bs         = nullptr;
    float                     blendFac[4]{};
    UINT                      sampleMask = 0xFFFFFFFFu;
    ID3D11RasterizerState*    rs         = nullptr;

    void Save(ID3D11DeviceContext* ctx) noexcept {
        if (ctx == nullptr) {
            return;
        }
        ID3D11DeviceContext1* ctx1 = nullptr;
        if constexpr (VsCbs > 0u || PsCbs > 0u) {
            ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1));
        }
        if constexpr (SaveOm && OmRts > 0u) ctx->OMGetRenderTargets(OmRts, rtvs, &dsv);
        if constexpr (SaveVp) {
            numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            ctx->RSGetViewports(&numVps, vps);
        }
        if constexpr (SaveScissors) {
            numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            ctx->RSGetScissorRects(&numScissors, scissors);
        }
        ctx->IAGetInputLayout(&il);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        if constexpr (VsCbs > 0u) vsCbs.SaveVS(ctx, 0u, ctx1);
        if constexpr (PsCbs > 0u) psCbs.SavePS(ctx, 0u, ctx1);
        if constexpr (VsSrvs > 0u) ctx->VSGetShaderResources(0u, VsSrvs, vsSrvs);
        if constexpr (PsSrvs > 0u) ctx->PSGetShaderResources(0u, PsSrvs, psSrvs);
        if constexpr (VsSamps > 0u) ctx->VSGetSamplers(0u, VsSamps, vsSamps);
        if constexpr (PsSamps > 0u) ctx->PSGetSamplers(0u, PsSamps, psSamps);
        if constexpr (SaveIaBufs) {
            ctx->IAGetVertexBuffers(0u, 2u, vbs, vbStrides, vbOffsets);
            ctx->IAGetIndexBuffer(&ib, &ibFmt, &ibOff);
        }
        ctx->OMGetDepthStencilState(&dss, &stencilRef);
        ctx->OMGetBlendState(&bs, blendFac, &sampleMask);
        ctx->RSGetState(&rs);
        SafeRelease(ctx1);
    }

    void Restore(ID3D11DeviceContext* ctx) noexcept {
        if (ctx != nullptr) {
            if constexpr (SaveOm && OmRts > 0u) {
                if constexpr (PsSrvs > 0u) {
                    ID3D11ShaderResourceView* nullPs[PsSrvs]{};
                    ctx->PSSetShaderResources(0u, PsSrvs, nullPs);
                }
                if constexpr (VsSrvs > 0u) {
                    ID3D11ShaderResourceView* nullVs[VsSrvs]{};
                    ctx->VSSetShaderResources(0u, VsSrvs, nullVs);
                }
                ctx->OMSetRenderTargets(OmRts, rtvs, dsv);
            }
            ID3D11DeviceContext1* ctx1 = nullptr;
            if constexpr (VsCbs > 0u || PsCbs > 0u) {
                ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1));
            }
            if constexpr (SaveVp) {
                if (numVps > 0u) {
                    ctx->RSSetViewports(numVps, vps);
                }
            }
            if constexpr (SaveScissors) {
                if (numScissors > 0u) {
                    ctx->RSSetScissorRects(numScissors, scissors);
                }
            }
            ctx->IASetInputLayout(il);
            ctx->IASetPrimitiveTopology(topo);
            ctx->VSSetShader(vs, nullptr, 0u);
            ctx->PSSetShader(ps, nullptr, 0u);
            ctx->GSSetShader(gs, nullptr, 0u);
            ctx->HSSetShader(hs, nullptr, 0u);
            ctx->DSSetShader(ds, nullptr, 0u);
            if constexpr (VsCbs > 0u) vsCbs.RestoreVS(ctx, 0u, ctx1);
            if constexpr (PsCbs > 0u) psCbs.RestorePS(ctx, 0u, ctx1);
            if constexpr (VsSrvs > 0u) ctx->VSSetShaderResources(0u, VsSrvs, vsSrvs);
            if constexpr (PsSrvs > 0u) ctx->PSSetShaderResources(0u, PsSrvs, psSrvs);
            if constexpr (VsSamps > 0u) ctx->VSSetSamplers(0u, VsSamps, vsSamps);
            if constexpr (PsSamps > 0u) ctx->PSSetSamplers(0u, PsSamps, psSamps);
            if constexpr (SaveIaBufs) {
                ctx->IASetVertexBuffers(0u, 2u, vbs, vbStrides, vbOffsets);
                ctx->IASetIndexBuffer(ib, ibFmt, ibOff);
            }
            ctx->OMSetDepthStencilState(dss, stencilRef);
            ctx->OMSetBlendState(bs, blendFac, sampleMask);
            ctx->RSSetState(rs);
            SafeRelease(ctx1);
        }
        Release();
    }

    void Release() noexcept {
        if constexpr (SaveOm && OmRts > 0u) detail::ReleasePtrArray(rtvs);
        SafeRelease(dsv);
        SafeRelease(il);
        SafeRelease(vs);
        SafeRelease(ps);
        SafeRelease(gs);
        SafeRelease(hs);
        SafeRelease(ds);
        if constexpr (VsCbs > 0u) vsCbs.Release();
        if constexpr (PsCbs > 0u) psCbs.Release();
        if constexpr (VsSrvs > 0u) detail::ReleasePtrArray(vsSrvs);
        if constexpr (PsSrvs > 0u) detail::ReleasePtrArray(psSrvs);
        if constexpr (VsSamps > 0u) detail::ReleasePtrArray(vsSamps);
        if constexpr (PsSamps > 0u) detail::ReleasePtrArray(psSamps);
        if constexpr (SaveIaBufs) {
            detail::ReleasePtrArray(vbs);
            SafeRelease(ib);
        }
        SafeRelease(dss);
        SafeRelease(bs);
        SafeRelease(rs);
    }
};
static_assert(std::is_trivially_destructible_v<SavedGraphicsState<2u, 2u, 1u, 1u, 2u, 2u, 1u, true, true, true>>);

// Trivially destructible combined graphics + compute snapshot (single ctx1 QI, explicit Release() required).
template <
    UINT OmRts,
    UINT PsSrvs,
    UINT PsSamps,
    UINT PsCbs,
    UINT CsSrvs,
    UINT CsUavs,
    UINT CsSamps,
    UINT CsCbs,
    UINT VsCbs        = 0u,
    UINT VsSrvs       = 0u,
    bool SaveScissors = false,
    bool SaveOmUavs   = false>
struct SavedCombinedD3dState {
    ID3D11RenderTargetView*    rtvs[(OmRts > 0u) ? OmRts : 1u]{};
    ID3D11DepthStencilView*    dsv        = nullptr;
    ID3D11UnorderedAccessView* omUavs[SaveOmUavs ? D3D11_PS_CS_UAV_REGISTER_COUNT : 1u]{};
    bool                       hasOmUav   = false;
    UINT                       numVps     = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT             vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT                       numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT                 scissors[SaveScissors ? D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE : 1u]{};
    ID3D11InputLayout*         il         = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY   topo       = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader*        vs         = nullptr;
    ID3D11PixelShader*         ps         = nullptr;
    ID3D11ComputeShader*       cs         = nullptr;
    ID3D11GeometryShader*      gs         = nullptr;
    ID3D11HullShader*          hs         = nullptr;
    ID3D11DomainShader*        ds         = nullptr;
    SavedConstantBuffers<(VsCbs > 0u) ? VsCbs : 1u> vsCbs{};
    SavedConstantBuffers<(PsCbs > 0u) ? PsCbs : 1u> psCbs{};
    SavedConstantBuffers<(CsCbs > 0u) ? CsCbs : 1u> csCbs{};
    ID3D11ShaderResourceView*  vsSrvs[(VsSrvs > 0u) ? VsSrvs : 1u]{};
    ID3D11ShaderResourceView*  psSrvs[(PsSrvs > 0u) ? PsSrvs : 1u]{};
    ID3D11ShaderResourceView*  csSrvs[(CsSrvs > 0u) ? CsSrvs : 1u]{};
    ID3D11UnorderedAccessView* csUavs[(CsUavs > 0u) ? CsUavs : 1u]{};
    ID3D11SamplerState*        psSamps[(PsSamps > 0u) ? PsSamps : 1u]{};
    ID3D11SamplerState*        csSamps[(CsSamps > 0u) ? CsSamps : 1u]{};
    ID3D11DepthStencilState*   dss        = nullptr;
    UINT                       stencilRef = 0u;
    ID3D11BlendState*          bs         = nullptr;
    float                      blendFac[4]{};
    UINT                       sampleMask = 0xFFFFFFFFu;
    ID3D11RasterizerState*     rs         = nullptr;

    void Save(ID3D11DeviceContext* ctx) noexcept {
        if (ctx == nullptr) {
            return;
        }
        ID3D11DeviceContext1* ctx1 = nullptr;
        if constexpr (VsCbs > 0u || PsCbs > 0u || CsCbs > 0u) {
            ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1));
        }

        if constexpr (OmRts > 0u && SaveOmUavs) {
            hasOmUav = false;
            ctx->OMGetRenderTargetsAndUnorderedAccessViews(
                OmRts, rtvs, &dsv,
                0u, D3D11_PS_CS_UAV_REGISTER_COUNT, omUavs);
            for (auto* u : omUavs) {
                if (u != nullptr) {
                    hasOmUav = true;
                    break;
                }
            }
        } else if constexpr (OmRts > 0u) {
            ctx->OMGetRenderTargets(OmRts, rtvs, &dsv);
        }
        numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx->RSGetViewports(&numVps, vps);
        if constexpr (SaveScissors) {
            numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            ctx->RSGetScissorRects(&numScissors, scissors);
        }
        ctx->IAGetInputLayout(&il);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        if constexpr (VsCbs > 0u) vsCbs.SaveVS(ctx, 0u, ctx1);
        if constexpr (PsCbs > 0u) psCbs.SavePS(ctx, 0u, ctx1);
        if constexpr (CsCbs > 0u) csCbs.SaveCS(ctx, 0u, ctx1);
        if constexpr (VsSrvs > 0u) ctx->VSGetShaderResources(0u, VsSrvs, vsSrvs);
        if constexpr (PsSrvs > 0u) ctx->PSGetShaderResources(0u, PsSrvs, psSrvs);
        if constexpr (CsSrvs > 0u) ctx->CSGetShaderResources(0u, CsSrvs, csSrvs);
        if constexpr (CsUavs > 0u) ctx->CSGetUnorderedAccessViews(0u, CsUavs, csUavs);
        if constexpr (PsSamps > 0u) ctx->PSGetSamplers(0u, PsSamps, psSamps);
        if constexpr (CsSamps > 0u) ctx->CSGetSamplers(0u, CsSamps, csSamps);
        ctx->OMGetDepthStencilState(&dss, &stencilRef);
        ctx->OMGetBlendState(&bs, blendFac, &sampleMask);
        ctx->RSGetState(&rs);

        SafeRelease(ctx1);
    }

    void Restore(ID3D11DeviceContext* ctx) noexcept {
        if (ctx != nullptr) {
            UnbindCsResources(ctx, CsSrvs, CsUavs);
            if constexpr (PsSrvs > 0u) {
                ID3D11ShaderResourceView* nullPs[PsSrvs]{};
                ctx->PSSetShaderResources(0u, PsSrvs, nullPs);
            }
            if constexpr (VsSrvs > 0u) {
                ID3D11ShaderResourceView* nullVs[VsSrvs]{};
                ctx->VSSetShaderResources(0u, VsSrvs, nullVs);
            }

            ID3D11DeviceContext1* ctx1 = nullptr;
            if constexpr (VsCbs > 0u || PsCbs > 0u || CsCbs > 0u) {
                ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&ctx1));
            }

            if constexpr (OmRts > 0u && SaveOmUavs) {
                if (hasOmUav) {
                    UINT firstUav = D3D11_PS_CS_UAV_REGISTER_COUNT;
                    for (UINT i = 0u; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i) {
                        if (omUavs[i] != nullptr) {
                            firstUav = i;
                            break;
                        }
                    }
                    const UINT numRtvs = (firstUav < OmRts) ? firstUav : OmRts;
                    const UINT numUavs = D3D11_PS_CS_UAV_REGISTER_COUNT - firstUav;
                    UINT keepCounts[D3D11_PS_CS_UAV_REGISTER_COUNT];
                    for (UINT& kc : keepCounts) kc = static_cast<UINT>(-1);
                    ctx->OMSetRenderTargetsAndUnorderedAccessViews(
                        numRtvs, numRtvs > 0u ? rtvs : nullptr, dsv,
                        firstUav, numUavs, omUavs + firstUav, keepCounts);
                } else {
                    ctx->OMSetRenderTargets(OmRts, rtvs, dsv);
                }
            } else if constexpr (OmRts > 0u) {
                ctx->OMSetRenderTargets(OmRts, rtvs, dsv);
            }
            if (numVps > 0u) {
                ctx->RSSetViewports(numVps, vps);
            }
            if constexpr (SaveScissors) {
                if (numScissors > 0u) {
                    ctx->RSSetScissorRects(numScissors, scissors);
                }
            }
            ctx->IASetInputLayout(il);
            ctx->IASetPrimitiveTopology(topo);
            ctx->VSSetShader(vs, nullptr, 0u);
            ctx->PSSetShader(ps, nullptr, 0u);
            ctx->CSSetShader(cs, nullptr, 0u);
            ctx->GSSetShader(gs, nullptr, 0u);
            ctx->HSSetShader(hs, nullptr, 0u);
            ctx->DSSetShader(ds, nullptr, 0u);
            if constexpr (VsCbs > 0u) vsCbs.RestoreVS(ctx, 0u, ctx1);
            if constexpr (PsCbs > 0u) psCbs.RestorePS(ctx, 0u, ctx1);
            if constexpr (CsCbs > 0u) csCbs.RestoreCS(ctx, 0u, ctx1);
            if constexpr (VsSrvs > 0u) ctx->VSSetShaderResources(0u, VsSrvs, vsSrvs);
            if constexpr (PsSrvs > 0u) ctx->PSSetShaderResources(0u, PsSrvs, psSrvs);
            if constexpr (CsSrvs > 0u) ctx->CSSetShaderResources(0u, CsSrvs, csSrvs);
            if constexpr (CsUavs > 0u) ctx->CSSetUnorderedAccessViews(0u, CsUavs, csUavs, nullptr);
            if constexpr (PsSamps > 0u) ctx->PSSetSamplers(0u, PsSamps, psSamps);
            if constexpr (CsSamps > 0u) ctx->CSSetSamplers(0u, CsSamps, csSamps);
            ctx->OMSetDepthStencilState(dss, stencilRef);
            ctx->OMSetBlendState(bs, blendFac, sampleMask);
            ctx->RSSetState(rs);

            SafeRelease(ctx1);
        }
        Release();
    }

    void Release() noexcept {
        if constexpr (OmRts > 0u) detail::ReleasePtrArray(rtvs);
        SafeRelease(dsv);
        if constexpr (SaveOmUavs) detail::ReleasePtrArray(omUavs);
        hasOmUav = false;
        SafeRelease(il);
        SafeRelease(vs);
        SafeRelease(ps);
        SafeRelease(cs);
        SafeRelease(gs);
        SafeRelease(hs);
        SafeRelease(ds);
        if constexpr (VsCbs > 0u) vsCbs.Release();
        if constexpr (PsCbs > 0u) psCbs.Release();
        if constexpr (CsCbs > 0u) csCbs.Release();
        if constexpr (VsSrvs > 0u) detail::ReleasePtrArray(vsSrvs);
        if constexpr (PsSrvs > 0u) detail::ReleasePtrArray(psSrvs);
        if constexpr (CsSrvs > 0u) detail::ReleasePtrArray(csSrvs);
        if constexpr (CsUavs > 0u) detail::ReleasePtrArray(csUavs);
        if constexpr (PsSamps > 0u) detail::ReleasePtrArray(psSamps);
        if constexpr (CsSamps > 0u) detail::ReleasePtrArray(csSamps);
        SafeRelease(dss);
        SafeRelease(bs);
        SafeRelease(rs);
    }
};
static_assert(std::is_trivially_destructible_v<SavedCombinedD3dState<2u, 8u, 2u, 2u, 8u, 4u, 2u, 2u, 2u, 4u, true, true>>);

// Non-SEH RAII guard around any Saved*State snapshot type.
template <typename StateT>
struct ScopedD3dState {
    ID3D11DeviceContext* ctx = nullptr;
    StateT               state{};

    explicit ScopedD3dState(ID3D11DeviceContext* c) noexcept : ctx(c) {
        state.Save(ctx);
    }
    ~ScopedD3dState() noexcept {
        state.Restore(ctx);
    }
    ScopedD3dState(const ScopedD3dState&) = delete;
    ScopedD3dState& operator=(const ScopedD3dState&) = delete;
};

} // namespace ru::display
