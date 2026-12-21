// SPDX-License-Identifier: MIT
#include "display/DynamicEnvmapOpt.h"
#include "display/D3d11Helpers.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <d3d11.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 Addresses, .pdata Ranges & Signatures
// ============================================================================

// WorldRenderer::buildDrawPasses (.pdata 0x1406ED890..0x1406F11C6):
// - DynamicEnvmap loop at 0x1406F0C50..0x1406F0DF1:
//     r15          = WorldRendererView*
//     r14d         = face (0..5)
//     [rsp + 0x78] = WorldRenderer*
//     [rsp + 0x70] = WorldDrawLists*
//     [rbp - 0x50] = viewLoopIdx (0 = primary camera view)
//   Jumping to 0x1406F0DE7 skips CPU culling & draw-list building for stale face r14d,
//   leaving drawLists[0x88 + face*8] == nullptr.
// - DynamicEnvmapShadow at 0x1406F0677..0x1406F081C:
//     r15          = WorldRendererView*
//     r14          = WorldDrawLists*
//     [rsp + 0x78] = WorldRenderer*
//     [rbp - 0x50] = viewLoopIdx
//   Jumping to 0x1406F081C skips CPU draw-list building for envmapShadow (drawLists+0xB8).
constexpr uintptr_t kAddrBuildDrawPassesBegin       = 0x1406ED890ULL;
constexpr uintptr_t kAddrBuildDrawPassesEnd         = 0x1406F11C6ULL;
constexpr uintptr_t kAddrBuildEnvFaceLoopMid        = 0x1406F0C50ULL;
constexpr uintptr_t kAddrBuildEnvFaceLoopSkip       = 0x1406F0DE7ULL;
constexpr uintptr_t kAddrBuildEnvShadowMid          = 0x1406F0677ULL;
constexpr uintptr_t kAddrBuildEnvShadowSkip         = 0x1406F081CULL;

constexpr uint8_t kSigBuildEnvFaceLoopMid[16]       = {
    0x48, 0xC7, 0x85, 0x48, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // mov qword ptr [rbp+0x248], 0
    0xC6, 0x85, 0x50, 0x02, 0x00,                                     // mov byte ptr [rbp+0x250], ...
};
constexpr uint8_t kSigBuildEnvShadowMid[16]         = {
    0x41, 0x80, 0xBF, 0xB4, 0x27, 0x03, 0x00, 0x00, // cmp byte ptr [r15 + 0x327b4], 0
    0x0F, 0x84, 0x97, 0x01, 0x00, 0x00,             // je 0x1406F081C
    0xC7, 0x85,                                     // mov dword ptr [rbp + ...], ...
};

// WorldRenderer::drawDynamicEnvmap:
//   loop body .pdata 0x1406D94D6..0x1406D9622 (edi = face 0..5, rbx = view, rbp = wr, r14 = renderCtx, r15 = drawLists)
//   post-loop .pdata 0x1406D9622..0x1406D963A (right after face loop, right before sub_140592260 GenerateMips)
constexpr uintptr_t kAddrDrawEnvLoopChunkBeg        = 0x1406D94D6ULL;
constexpr uintptr_t kAddrDrawEnvLoopChunkEnd        = 0x1406D9622ULL;
constexpr uintptr_t kAddrDrawEnvLoopHead            = 0x1406D94F0ULL;
constexpr uintptr_t kAddrDrawEnvLoopSkip            = 0x1406D95FCULL;

constexpr uintptr_t kAddrDrawEnvPostChunkBeg        = 0x1406D9622ULL;
constexpr uintptr_t kAddrDrawEnvPostChunkEnd        = 0x1406D963AULL;
constexpr uintptr_t kAddrDrawEnvPostLoop            = 0x1406D9622ULL;

constexpr uint8_t kSigDrawEnvLoopHead[16]           = {
    0x49, 0x8B, 0x06,                               // mov rax, [r14]
    0x8B, 0xF7,                                     // mov esi, edi
    0x49, 0x8B, 0xCE,                               // mov rcx, r14
    0x48, 0x8B, 0x94, 0xF3, 0x50, 0x02, 0x00, 0x00, // mov rdx, [rbx + rsi*8 + 0x250]
};
constexpr uint8_t kSigDrawEnvPostLoop[16]           = {
    0x48, 0x8B, 0x85, 0xC8, 0x00, 0x00, 0x00,       // mov rax, [rbp + 0xc8]
    0x48, 0x8B, 0xBC, 0x24, 0x18, 0x01, 0x00, 0x00, // mov rdi, [rsp + 0x118]
    0x44,                                           // cmp byte ptr [rax + 0x154], r12b
};

// WorldRenderer::drawDynamicEnvmapShadow (.pdata 0x1406D96D0..0x1406D9753):
//   void __fastcall drawDynamicEnvmapShadow(WorldRenderer* wr, WorldRendererView* view, WorldDrawLists* drawLists);
constexpr uintptr_t kAddrDrawEnvShadowEntry         = 0x1406D96D0ULL;
constexpr uintptr_t kAddrDrawEnvShadowEnd           = 0x1406D9753ULL;
constexpr uint8_t kSigDrawEnvShadowEntry[16]        = {
    0x48, 0x89, 0x5C, 0x24, 0x08,       // mov [rsp+8], rbx
    0x57,                               // push rdi
    0x48, 0x83, 0xEC, 0x30,             // sub rsp, 0x30
    0x48, 0x8B, 0x8A, 0xE0, 0x29, 0x03, // mov rcx, [rdx + 0x329e0]
};

// WorldRenderer::createDynamicEnvmapTargets (chunk 2 .pdata 0x1406C89C7..0x1406C8AE7):
//   Depth cubemap (view+0x240, bindFlags=0x40 DSV-only) was allocated with full mipchain
//   (log2(res)+1 mips, wasting 2-8 MiB VRAM) solely so Dx11RenderTarget::initFromTextures
//   could divide the shared subresourceIndex (colorCube->mipCount * face) by depthCube->mipCount.
//   We force depthCube mipCount = 1 at 0x1406C8A96 and decode the DSV FirstArraySlice from
//   colorTarget[0]->mipCount inside Dx11RenderTarget::initFromTextures (chunk 3 0x1405E8356..0x1405E84F7).
constexpr uintptr_t kAddrCreateEnvTargetsChunk2Beg  = 0x1406C89C7ULL;
constexpr uintptr_t kAddrCreateEnvTargetsChunk2End  = 0x1406C8AE7ULL;
constexpr uintptr_t kAddrCreateEnvDepthMipPatch     = 0x1406C8A96ULL;
constexpr uint8_t kExpectedCreateEnvDepthMip[11]    = {
    0xC7, 0x44, 0x24, 0x44, 0x01, 0x00, 0x00, 0x00, // mov dword ptr [rsp+0x44], 1
    0x44, 0x2B, 0xE1,                               // sub r12d, ecx
};
constexpr uint8_t kPatchedCreateEnvDepthMip[11]     = {
    0x41, 0xBC, 0x01, 0x00, 0x00, 0x00,             // mov r12d, 1
    0x44, 0x89, 0x64, 0x24, 0x44,                   // mov dword ptr [rsp+0x44], r12d
};

constexpr uintptr_t kAddrInitRtChunk3Beg            = 0x1405E8356ULL;
constexpr uintptr_t kAddrInitRtChunk3End            = 0x1405E84F7ULL;
constexpr uintptr_t kAddrInitRtDepthArraySliceMid   = 0x1405E84D2ULL;
constexpr uint8_t kSigInitRtDepthArraySliceMid[16]  = {
    0x89, 0x7D, 0x4C,                   // mov dword ptr [rbp+0x4c], edi (MipSlice)
    0x89, 0x75, 0x50,                   // mov dword ptr [rbp+0x50], esi (FirstArraySlice)
    0x83, 0xF8, 0x01,                   // cmp eax, 1
    0xB8, 0x06, 0x00, 0x00, 0x00,       // mov eax, 6
    0x44, 0x0F,                         // cmova r15d, eax
};

// Verified Frostbite struct offsets:
constexpr uintptr_t kOffWrSettings                  = 0x00C8ULL; // WorldRenderSettings*
constexpr uintptr_t kOffWrsDynEnvRes                = 0x00DCULL; // uint32 DynamicEnvmapResolution
constexpr uintptr_t kOffWrsDynEnvShadowRes          = 0x00E8ULL; // uint32 DynamicEnvmapShadowResolution

constexpr uintptr_t kOffViewEnvColorCube            = 0x0238ULL; // Dx11Texture* 6-slice FP16 cubemap
constexpr uintptr_t kOffViewEnvDepthCube            = 0x0240ULL; // Dx11Texture* 6-slice D24S8_TYPELESS cubemap
constexpr uintptr_t kOffViewEnvFaceRtsBase          = 0x0250ULL; // Dx11RenderTarget* [6] (+0x250..+0x278)
constexpr uintptr_t kOffViewIndex                   = 0x0560ULL; // uint32 viewIndex (0 = primary view)
constexpr uintptr_t kOffViewEnvFaceCount            = 0x28970ULL; // uint32 (6)
constexpr uintptr_t kOffViewEnvFace0AnchorPos       = 0x28B90ULL; // float3 (view+0x28B60 RenderView[0] + 0x30 trans)
constexpr uintptr_t kOffViewSunDir                  = 0x313F0ULL; // float3 unit sun direction (0x31430 is sun color)
constexpr uintptr_t kOffViewEnvShadowEnabled        = 0x327B4ULL; // uint8

constexpr uintptr_t kOffDrawListsEnvFaceBase        = 0x0088ULL; // void* [6]
constexpr uintptr_t kOffDrawListsEnvShadow          = 0x00B8ULL; // void*

constexpr uintptr_t kOffDx11CtxD3dContext           = 0x0018ULL; // ID3D11DeviceContext* (verified at 0x1405F64B9)
constexpr uintptr_t kOffDx11TexMipCount             = 0x0040ULL; // uint32 mipmapCount (verified vt+0x70 @ 0x1405EF6A0)
constexpr uintptr_t kOffDx11TexType                 = 0x0044ULL; // uint32 textureType (verified vt+0x50 @ 0x14065CFC0)
constexpr uintptr_t kOffDx11TexD3dResource          = 0x0098ULL; // ID3D11Texture2D*
constexpr uintptr_t kOffDx11TexSrvPrimary           = 0x00B0ULL; // ID3D11ShaderResourceView*
constexpr uintptr_t kOffDx11RtsRtv0                 = 0x0028ULL; // ID3D11RenderTargetView*
constexpr uintptr_t kOffRtDescSubresource           = 0x0008ULL; // uint32 FbRenderTargetViewDesc::subresourceIndex
constexpr uintptr_t kOffRtDescColorTarget0          = 0x0010ULL; // Dx11Texture* colorTargets[0]

constexpr uint32_t  kCubeFaces                      = 6u;
constexpr uint32_t  kAllFacesMask                   = 0x3Fu;
constexpr uint32_t  kMinEnvRes                      = 64u;
constexpr uint32_t  kMaxEnvRes                      = 2048u;
constexpr uint32_t  kBuildRingSize                  = 16u;
// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
constexpr uintptr_t kSafetyHookMidRspShift          = sizeof(uintptr_t);

// Verified DynamicEnvmap perspective planes (sub_1406C4930 @ 0x141A03E34 / 0x141A03E38 & Capture 04 cb1):
//   Near = 0.1f, Far = 100.0f -> Kz = 100.0f / 99.9f, -Kw = 10.0f / 99.9f
constexpr float kEnvNearPlane                       = 0.1f;
constexpr float kEnvFarPlane                        = 100.0f;
constexpr float kEnvProjKz                          = kEnvFarPlane / (kEnvFarPlane - kEnvNearPlane);
constexpr float kEnvProjNegKw                       = (kEnvNearPlane * kEnvFarPlane) / (kEnvFarPlane - kEnvNearPlane);

// ============================================================================
// Embedded HLSL: CSP-Style 3-Step Depth-Guided Cubemap Parallax Reprojection
// ============================================================================

constexpr char kEnvReprojHlsl[] = R"HLSL(
cbuffer EnvReprojCB : register(b0) {
    float4 g_curPosAndFace; // xyz = current envmap anchor world pos, w = faceIndex (0..5)
    float4 g_projParams;    // x = Kz (far/(far-near)), y = -Kw (near*far/(far-near)), z = 0, w = 0
    float4 g_faceCapPos[6]; // xyz = capture world pos of cached face 0..5
};

TextureCube<float4> g_rawColorCube : register(t0);
TextureCube<float>  g_rawDepthCube : register(t1);
SamplerState        g_linearClamp  : register(s0);
SamplerState        g_pointClamp   : register(s1);

struct VSOut {
    float4 svPos : SV_Position;
    float2 uv    : TEXCOORD0;
};

VSOut VS_Fullscreen(uint vid : SV_VertexID) {
    VSOut o;
    o.uv    = float2((vid << 1) & 2, vid & 2);
    o.svPos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

// Matches Frostbite sub_1406C4930 + Capture 04 GPU viewMatrix & D3D11 TextureCube layout bit-for-bit.
float3 FaceUvToWorldDir(uint face, float2 uv) {
    float u = uv.x * 2.0 - 1.0;
    float v = 1.0 - uv.y * 2.0;
    if (face == 0u) return float3( 1.0,    v,   -u); // +X
    if (face == 1u) return float3(-1.0,    v,    u); // -X
    if (face == 2u) return float3(   u,  1.0,   -v); // +Y
    if (face == 3u) return float3(   u, -1.0,    v); // -Y
    if (face == 4u) return float3(   u,    v,  1.0); // +Z
    return float3(-u, v, -1.0);                      // -Z
}

uint DirToFaceIndex(float3 d) {
    float3 a = abs(d);
    if (a.x >= a.y && a.x >= a.z) return (d.x >= 0.0) ? 0u : 1u;
    if (a.y >= a.x && a.y >= a.z) return (d.y >= 0.0) ? 2u : 3u;
    return (d.z >= 0.0) ? 4u : 5u;
}

float4 PS_ReprojectEnvFace(VSOut inp) : SV_Target0 {
    uint   faceIdx = (uint)g_curPosAndFace.w;
    float3 curPos  = g_curPosAndFace.xyz;
    float3 rayDir  = normalize(FaceUvToWorldDir(faceIdx, inp.uv));

    // Fast path when the envmap anchor has not moved since this face was rasterized.
    float3 initDelta = curPos - g_faceCapPos[faceIdx].xyz;
    if (dot(initDelta, initDelta) < 1e-6) {
        return g_rawColorCube.SampleLevel(g_linearClamp, rayDir, 0.0);
    }

    // Distant sky / clouds / horizon have zero parallax shift; return crisp unshifted cubemap texel.
    float zInit = g_rawDepthCube.SampleLevel(g_pointClamp, rayDir, 0.0);
    if (zInit >= 0.99995) {
        return g_rawColorCube.SampleLevel(g_linearClamp, rayDir, 0.0);
    }

    // 3-step iterative depth-guided parallax search across continuous TextureCube faces.
    // Converts face-axis view Z to exact Euclidean ray distance (zView / maxAbs) so cube corners
    // stay continuous across seams, and queries each landed face's own capture origin g_faceCapPos[k].
    float3 dir       = rayDir;
    float  tCur      = 100.0;
    bool   hitFinite = false;

    [unroll] for (int iter = 0; iter < 3; ++iter) {
        uint   k      = DirToFaceIndex(dir);
        float3 capPos = g_faceCapPos[k].xyz;
        float  zNdc   = (iter == 0) ? zInit : g_rawDepthCube.SampleLevel(g_pointClamp, dir, 0.0);
        if (zNdc >= 0.99995) {
            break;
        }
        float  zView  = g_projParams.y * rcp(max(g_projParams.x - zNdc, 1e-5));
        float  maxAbs = max(abs(dir.x), max(abs(dir.y), abs(dir.z)));
        float  tCap   = zView * rcp(max(maxAbs, 1e-4));
        float3 hitW   = capPos + dir * tCap;
        tCur          = max(dot(hitW - curPos, rayDir), 0.35);

        float3 nextV  = (curPos - capPos) + rayDir * tCur;
        float  nextL  = max(length(nextV), 1e-4);
        dir           = nextV * rcp(nextL);
        hitFinite     = true;
    }

    // Disocclusion guard: if the converged ray hits a much closer foreground occluder than expected,
    // fall back to unshifted rayDir rather than smearing close poles/guardrails onto background pixels.
    if (hitFinite) {
        uint   kF      = DirToFaceIndex(dir);
        float3 capF    = g_faceCapPos[kF].xyz;
        float  zF      = g_rawDepthCube.SampleLevel(g_pointClamp, dir, 0.0);
        float  expectL = length((curPos - capF) + rayDir * tCur);
        if (zF < 0.99995) {
            float zViewF  = g_projParams.y * rcp(max(g_projParams.x - zF, 1e-5));
            float maxAbsF = max(abs(dir.x), max(abs(dir.y), abs(dir.z)));
            float tCapF   = zViewF * rcp(max(maxAbsF, 1e-4));
            if (tCapF + max(0.30 * expectL, 1.0) < expectL) {
                dir = rayDir;
            }
        }
    }

    return g_rawColorCube.SampleLevel(g_linearClamp, dir, 0.0);
}
)HLSL";

struct alignas(16) EnvReprojCB {
    float curPosAndFace[4];
    float projParams[4];
    float faceCapPos[6][4];
};
static_assert(sizeof(EnvReprojCB) == 128);

// ============================================================================
// D3D11 State Guard & Resource Cache
// ============================================================================

struct ScopedD3D11State {
    ID3D11DeviceContext*      ctx         = nullptr;
    ID3D11RenderTargetView*   rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView*   dsv         = nullptr;
    D3D11_VIEWPORT            vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT                      numVps      = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT                scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT                      numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11RasterizerState*    rs          = nullptr;
    ID3D11BlendState*         bs          = nullptr;
    FLOAT                     blendFactor[4]{};
    UINT                      sampleMask  = 0xFFFFFFFFu;
    ID3D11DepthStencilState*  dss         = nullptr;
    UINT                      stencilRef  = 0u;
    ID3D11InputLayout*        il          = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  topo        = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader*       vs          = nullptr;
    ID3D11PixelShader*        ps          = nullptr;
    ID3D11GeometryShader*     gs          = nullptr;
    ID3D11HullShader*         hs          = nullptr;
    ID3D11DomainShader*       ds          = nullptr;
    SavedConstantBuffers<1>   psCb0{};
    ID3D11ShaderResourceView* psSrvs[2]{};
    ID3D11SamplerState*       psSamps[2]{};

    explicit ScopedD3D11State(ID3D11DeviceContext* c) noexcept : ctx(c) {
        if (!ctx) return;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ctx->RSGetViewports(&numVps, vps);
        ctx->RSGetScissorRects(&numScissors, scissors);
        ctx->RSGetState(&rs);
        ctx->OMGetBlendState(&bs, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&dss, &stencilRef);
        ctx->IAGetInputLayout(&il);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->HSGetShader(&hs, nullptr, nullptr);
        ctx->DSGetShader(&ds, nullptr, nullptr);
        psCb0.SavePS(ctx, 0u);
        ctx->PSGetShaderResources(0u, 2u, psSrvs);
        ctx->PSGetSamplers(0u, 2u, psSamps);
    }

    ~ScopedD3D11State() noexcept {
        if (!ctx) return;
        ID3D11ShaderResourceView* const nullSrvs[2] = {nullptr, nullptr};
        ctx->PSSetShaderResources(0u, 2u, nullSrvs);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        ctx->RSSetViewports(numVps, vps);
        ctx->RSSetScissorRects(numScissors, scissors);
        ctx->RSSetState(rs);
        ctx->OMSetBlendState(bs, blendFactor, sampleMask);
        ctx->OMSetDepthStencilState(dss, stencilRef);
        ctx->IASetInputLayout(il);
        ctx->IASetPrimitiveTopology(topo);
        ctx->VSSetShader(vs, nullptr, 0u);
        ctx->PSSetShader(ps, nullptr, 0u);
        ctx->GSSetShader(gs, nullptr, 0u);
        ctx->HSSetShader(hs, nullptr, 0u);
        ctx->DSSetShader(ds, nullptr, 0u);
        psCb0.RestorePS(ctx, 0u);
        ctx->PSSetShaderResources(0u, 2u, psSrvs);
        ctx->PSSetSamplers(0u, 2u, psSamps);

        for (auto& r : rtvs) SafeRelease(r);
        SafeRelease(dsv);
        SafeRelease(rs);
        SafeRelease(bs);
        SafeRelease(dss);
        SafeRelease(il);
        SafeRelease(vs);
        SafeRelease(ps);
        SafeRelease(gs);
        SafeRelease(hs);
        SafeRelease(ds);
        psCb0.Release();
        for (auto& s : psSrvs)  SafeRelease(s);
        for (auto& s : psSamps) SafeRelease(s);
    }

    ScopedD3D11State(const ScopedD3D11State&)            = delete;
    ScopedD3D11State& operator=(const ScopedD3D11State&) = delete;
};

struct EnvD3dResources {
    ID3D11Device*             device       = nullptr;
    ID3D11VertexShader*       vs           = nullptr;
    ID3D11PixelShader*        ps           = nullptr;
    ID3D11Buffer*             cb           = nullptr;
    ID3D11SamplerState*       linearClamp  = nullptr;
    ID3D11SamplerState*       pointClamp   = nullptr;
    ID3D11RasterizerState*    noCullRs     = nullptr;
    ID3D11BlendState*         noBlendBs    = nullptr;
    ID3D11DepthStencilState*  noDepthDs    = nullptr;

    uint32_t                  cubeRes        = 0u;
    DXGI_FORMAT               colorFormat    = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT               colorSrvFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT               depthFormat    = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT               depthSrvFormat = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D*          rawColorCube = nullptr;
    ID3D11ShaderResourceView* rawColorSrv  = nullptr;
    ID3D11Texture2D*          rawDepthCube = nullptr;
    ID3D11ShaderResourceView* rawDepthSrv  = nullptr;
};

struct EnvD3dSnapshot {
    ID3D11VertexShader*       vs           = nullptr;
    ID3D11PixelShader*        ps           = nullptr;
    ID3D11Buffer*             cb           = nullptr;
    ID3D11SamplerState*       linearClamp  = nullptr;
    ID3D11SamplerState*       pointClamp   = nullptr;
    ID3D11RasterizerState*    noCullRs     = nullptr;
    ID3D11BlendState*         noBlendBs    = nullptr;
    ID3D11DepthStencilState*  noDepthDs    = nullptr;
    ID3D11Texture2D*          rawColorCube = nullptr;
    ID3D11ShaderResourceView* rawColorSrv  = nullptr;
    ID3D11Texture2D*          rawDepthCube = nullptr;
    ID3D11ShaderResourceView* rawDepthSrv  = nullptr;

    void Release() noexcept {
        SafeRelease(rawDepthSrv);
        SafeRelease(rawDepthCube);
        SafeRelease(rawColorSrv);
        SafeRelease(rawColorCube);
        SafeRelease(noDepthDs);
        SafeRelease(noBlendBs);
        SafeRelease(noCullRs);
        SafeRelease(pointClamp);
        SafeRelease(linearClamp);
        SafeRelease(cb);
        SafeRelease(ps);
        SafeRelease(vs);
    }
};

struct EnvBuildEntry {
    uintptr_t drawListsAddr = 0u;
    uint32_t  freshMask     = kAllFacesMask;
    uint32_t  envRes        = 0u;
    float     curPos[3]     = {0.0f, 0.0f, 0.0f};
};

struct EnvShadowBuildEntry {
    uintptr_t drawListsAddr = 0u;
    bool      skipShadow    = false;
};

struct ActiveEnvDrawState {
    bool      active    = false;
    uint32_t  freshMask = kAllFacesMask;
    float     curPos[3] = {0.0f, 0.0f, 0.0f};
};

SRWLOCK                                           g_lock = SRWLOCK_INIT;
bool                                              g_compileFailed  = false;
const ID3D11Device*                               g_failedDevice   = nullptr;
EnvD3dResources                                   g_d3d{};

// Cubemap temporal cache state (protected by g_lock):
uint32_t                                          g_cachedFaceMask  = 0u;
bool                                              g_allFacesCached  = false;
uint32_t                                          g_cachedRes       = 0u;
uint32_t                                          g_faceStepCursor  = 0u;
float                                             g_faceCapPos[kCubeFaces][3]{};
float                                             g_facePresentedPos[kCubeFaces][3]{};
ID3D11Texture2D*                                  g_lastLiveColorTex = nullptr;
float                                             g_lastSchedulePos[3] = {0.0f, 0.0f, 0.0f};
bool                                              g_haveLastSchedulePos = false;
uintptr_t                                         g_currentBuildDrawLists = 0u;
uint32_t                                          g_currentBuildFreshMask = kAllFacesMask;
std::array<EnvBuildEntry, kBuildRingSize>         g_envBuildRing{};
uint32_t                                          g_envBuildRingCursor = 0u;

// Stationary-only envmapShadow cache state (protected by g_lock):
bool                                              g_envShadowValid = false;
uint32_t                                          g_envShadowRes   = 0u;
float                                             g_envShadowPos[3]    = {0.0f, 0.0f, 0.0f};
float                                             g_envShadowSunDir[3] = {0.0f, 0.0f, 0.0f};
std::array<EnvShadowBuildEntry, kBuildRingSize>   g_envShadowRing{};
uint32_t                                          g_envShadowRingCursor = 0u;

// Render-thread active drawDynamicEnvmap state (single-threaded DX11 immediate context):
ActiveEnvDrawState                                g_activeEnv{};

std::atomic<bool>                                 g_installed{false};
std::atomic<bool>                                 g_shuttingDown{false};
std::atomic<bool>                                 g_forceFlush{false};
std::atomic<int>                                  g_lastLoggedRes{0};
std::atomic<bool>                                 g_loggedPostFail{false};
std::atomic<bool>                                 g_loggedInitFail{false};
std::atomic<bool>                                 g_depthMipPatched{false};
std::atomic<uint32_t>                             g_activeCalls{0u};

ru::NoDestruct<SafetyHookMid>                     g_buildEnvFaceHook{};
ru::NoDestruct<SafetyHookMid>                     g_buildEnvShadowHook{};
ru::NoDestruct<SafetyHookMid>                     g_drawEnvLoopHook{};
ru::NoDestruct<SafetyHookMid>                     g_drawEnvPostHook{};
ru::NoDestruct<SafetyHookInline>                  g_drawEnvShadowHook{};
ru::NoDestruct<SafetyHookMid>                     g_initRtDepthSliceHook{};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::seh::FaultSite g_faultBuild{"DynamicEnvmapOpt::BuildDrawPasses"};
ru::seh::FaultSite g_faultDraw{"DynamicEnvmapOpt::DrawDynamicEnvmap"};
ru::seh::FaultSite g_faultShadow{"DynamicEnvmapOpt::DrawEnvmapShadow"};
ru::seh::FaultSite g_faultInitRt{"DynamicEnvmapOpt::InitRtDepthSlice"};

void ResetCubeCacheStateLocked() noexcept {
    g_cachedFaceMask   = 0u;
    g_allFacesCached   = false;
    g_cachedRes        = 0u;
    g_lastLiveColorTex = nullptr;
}

void ReleaseCubeTexturesLocked() noexcept {
    SafeRelease(g_d3d.rawDepthSrv);
    SafeRelease(g_d3d.rawDepthCube);
    SafeRelease(g_d3d.rawColorSrv);
    SafeRelease(g_d3d.rawColorCube);
    g_d3d.cubeRes        = 0u;
    g_d3d.colorFormat    = DXGI_FORMAT_UNKNOWN;
    g_d3d.colorSrvFormat = DXGI_FORMAT_UNKNOWN;
    g_d3d.depthFormat    = DXGI_FORMAT_UNKNOWN;
    g_d3d.depthSrvFormat = DXGI_FORMAT_UNKNOWN;
    ResetCubeCacheStateLocked();
}

void ReleaseAllD3dResourcesLocked() noexcept {
    ReleaseCubeTexturesLocked();
    SafeRelease(g_d3d.noDepthDs);
    SafeRelease(g_d3d.noBlendBs);
    SafeRelease(g_d3d.noCullRs);
    SafeRelease(g_d3d.pointClamp);
    SafeRelease(g_d3d.linearClamp);
    SafeRelease(g_d3d.cb);
    SafeRelease(g_d3d.ps);
    SafeRelease(g_d3d.vs);
    SafeRelease(g_d3d.device);
}

bool InitShadersLocked(ID3D11Device* dev) noexcept {
    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    if (!CompileHlslShader(
            "DynamicEnvmapOpt",
            kEnvReprojHlsl,
            sizeof(kEnvReprojHlsl) - 1u,
            "DynamicEnvmapReproj.hlsl",
            "VS_Fullscreen",
            "vs_5_0",
            vsBlob) ||
        !CompileHlslShader(
            "DynamicEnvmapOpt",
            kEnvReprojHlsl,
            sizeof(kEnvReprojHlsl) - 1u,
            "DynamicEnvmapReproj.hlsl",
            "PS_ReprojectEnvFace",
            "ps_5_0",
            psBlob)) {
        SafeRelease(psBlob);
        SafeRelease(vsBlob);
        return false;
    }

    const bool okShaders =
        SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_d3d.vs)) &&
        SUCCEEDED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_d3d.ps));
    SafeRelease(psBlob);
    SafeRelease(vsBlob);
    if (!okShaders) {
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth      = sizeof(EnvReprojCB);
    cbd.Usage          = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &g_d3d.cb))) {
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    if (FAILED(dev->CreateSamplerState(&sd, &g_d3d.linearClamp))) {
        return false;
    }

    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(dev->CreateSamplerState(&sd, &g_d3d.pointClamp))) {
        return false;
    }

    D3D11_RASTERIZER_DESC rsd{};
    rsd.FillMode        = D3D11_FILL_SOLID;
    rsd.CullMode        = D3D11_CULL_NONE;
    rsd.DepthClipEnable = FALSE;
    if (FAILED(dev->CreateRasterizerState(&rsd, &g_d3d.noCullRs))) {
        return false;
    }

    D3D11_BLEND_DESC bsd{};
    bsd.RenderTarget[0].BlendEnable           = FALSE;
    bsd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bsd, &g_d3d.noBlendBs))) {
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable    = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.StencilEnable  = FALSE;
    if (FAILED(dev->CreateDepthStencilState(&dsd, &g_d3d.noDepthDs))) {
        return false;
    }
    return true;
}

DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT texFmt) noexcept {
    switch (texFmt) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool EnsureCubeTexturesLocked(
    ID3D11Device* dev,
    uint32_t res,
    DXGI_FORMAT colorFmt,
    DXGI_FORMAT colorSrvFmtIn,
    DXGI_FORMAT depthFmt,
    DXGI_FORMAT depthSrvFmtIn) noexcept {
    if (res < kMinEnvRes || res > kMaxEnvRes) {
        return false;
    }
    const DXGI_FORMAT colorSrvFmt = (colorSrvFmtIn != DXGI_FORMAT_UNKNOWN) ? colorSrvFmtIn : colorFmt;
    const DXGI_FORMAT depthSrvFmt = (depthSrvFmtIn != DXGI_FORMAT_UNKNOWN)
        ? depthSrvFmtIn
        : ResolveDepthSrvFormat(depthFmt);
    if (depthSrvFmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }

    if (g_d3d.rawColorCube != nullptr && g_d3d.rawDepthCube != nullptr &&
        g_d3d.cubeRes == res &&
        g_d3d.colorFormat == colorFmt && g_d3d.colorSrvFormat == colorSrvFmt &&
        g_d3d.depthFormat == depthFmt && g_d3d.depthSrvFormat == depthSrvFmt) {
        return true;
    }

    ReleaseCubeTexturesLocked();

    D3D11_TEXTURE2D_DESC ctd{};
    ctd.Width              = res;
    ctd.Height             = res;
    ctd.MipLevels          = 1u;
    ctd.ArraySize          = kCubeFaces;
    ctd.Format             = colorFmt;
    ctd.SampleDesc.Count   = 1u;
    ctd.Usage              = D3D11_USAGE_DEFAULT;
    ctd.BindFlags          = D3D11_BIND_SHADER_RESOURCE;
    ctd.MiscFlags          = D3D11_RESOURCE_MISC_TEXTURECUBE;
    if (FAILED(dev->CreateTexture2D(&ctd, nullptr, &g_d3d.rawColorCube)) || !g_d3d.rawColorCube) {
        ReleaseCubeTexturesLocked();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC csd{};
    csd.Format                      = colorSrvFmt;
    csd.ViewDimension               = D3D11_SRV_DIMENSION_TEXTURECUBE;
    csd.TextureCube.MostDetailedMip = 0u;
    csd.TextureCube.MipLevels       = 1u;
    if (FAILED(dev->CreateShaderResourceView(g_d3d.rawColorCube, &csd, &g_d3d.rawColorSrv)) || !g_d3d.rawColorSrv) {
        ReleaseCubeTexturesLocked();
        return false;
    }

    D3D11_TEXTURE2D_DESC dtd{};
    dtd.Width              = res;
    dtd.Height             = res;
    dtd.MipLevels          = 1u;
    dtd.ArraySize          = kCubeFaces;
    dtd.Format             = depthFmt;
    dtd.SampleDesc.Count   = 1u;
    dtd.Usage              = D3D11_USAGE_DEFAULT;
    dtd.BindFlags          = D3D11_BIND_SHADER_RESOURCE;
    dtd.MiscFlags          = D3D11_RESOURCE_MISC_TEXTURECUBE;
    if (FAILED(dev->CreateTexture2D(&dtd, nullptr, &g_d3d.rawDepthCube)) || !g_d3d.rawDepthCube) {
        ReleaseCubeTexturesLocked();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC dsd{};
    dsd.Format                      = depthSrvFmt;
    dsd.ViewDimension               = D3D11_SRV_DIMENSION_TEXTURECUBE;
    dsd.TextureCube.MostDetailedMip = 0u;
    dsd.TextureCube.MipLevels       = 1u;
    if (FAILED(dev->CreateShaderResourceView(g_d3d.rawDepthCube, &dsd, &g_d3d.rawDepthSrv)) || !g_d3d.rawDepthSrv) {
        ReleaseCubeTexturesLocked();
        return false;
    }

    g_d3d.cubeRes        = res;
    g_d3d.colorFormat    = colorFmt;
    g_d3d.colorSrvFormat = colorSrvFmt;
    g_d3d.depthFormat    = depthFmt;
    g_d3d.depthSrvFormat = depthSrvFmt;
    return true;
}

bool AcquireEnvD3dSnapshot(
    ID3D11Device* dev,
    uint32_t res,
    DXGI_FORMAT colorFmt,
    DXGI_FORMAT colorSrvFmt,
    DXGI_FORMAT depthFmt,
    DXGI_FORMAT depthSrvFmt,
    EnvD3dSnapshot& out) noexcept {
    if (!dev) {
        return false;
    }
    AcquireSRWLockExclusive(&g_lock);
    bool ready = (g_d3d.device == dev && g_d3d.vs != nullptr && g_d3d.ps != nullptr);
    if (!ready) {
        if ((g_d3d.device != nullptr && g_d3d.device != dev) ||
            (g_failedDevice != nullptr && g_failedDevice != dev)) {
            ReleaseAllD3dResourcesLocked();
            g_compileFailed = false;
            g_failedDevice  = nullptr;
        }
        if (!g_compileFailed) {
            if (InitShadersLocked(dev)) {
                dev->AddRef();
                g_d3d.device   = dev;
                g_failedDevice = nullptr;
                ready = true;
            } else {
                ReleaseAllD3dResourcesLocked();
                g_compileFailed = true;
                g_failedDevice  = dev;
            }
        }
    }
    if (ready) {
        ready = EnsureCubeTexturesLocked(dev, res, colorFmt, colorSrvFmt, depthFmt, depthSrvFmt);
    }
    if (ready) {
        out.vs           = g_d3d.vs;           out.vs->AddRef();
        out.ps           = g_d3d.ps;           out.ps->AddRef();
        out.cb           = g_d3d.cb;           out.cb->AddRef();
        out.linearClamp  = g_d3d.linearClamp;  out.linearClamp->AddRef();
        out.pointClamp   = g_d3d.pointClamp;   out.pointClamp->AddRef();
        out.noCullRs     = g_d3d.noCullRs;     out.noCullRs->AddRef();
        out.noBlendBs    = g_d3d.noBlendBs;    out.noBlendBs->AddRef();
        out.noDepthDs    = g_d3d.noDepthDs;    out.noDepthDs->AddRef();
        out.rawColorCube = g_d3d.rawColorCube; out.rawColorCube->AddRef();
        out.rawColorSrv  = g_d3d.rawColorSrv;  out.rawColorSrv->AddRef();
        out.rawDepthCube = g_d3d.rawDepthCube; out.rawDepthCube->AddRef();
        out.rawDepthSrv  = g_d3d.rawDepthSrv;  out.rawDepthSrv->AddRef();
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ready;
}

// ============================================================================
// Phase 1: WorldRenderer::buildDrawPasses Face & Shadow Scheduling
// ============================================================================

struct BuildEnvFaceContext {
    uint32_t  face          = 0u;
    uint32_t  faceCount     = 0u;
    uint32_t  viewIdx       = 0u;
    uint32_t  envRes        = 0u;
    uintptr_t drawListsAddr = 0u;
    float     curPos[3]     = {0.0f, 0.0f, 0.0f};
};

bool ExtractBuildEnvFaceContextSeh(const SafetyHookContext& ctx, BuildEnvFaceContext& out) noexcept {
    __try {
        const uintptr_t viewAddr = static_cast<uintptr_t>(ctx.r15);
        const uintptr_t origRsp  = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(origRsp)) {
            return false;
        }
        const uintptr_t wrAddr        = *reinterpret_cast<const uintptr_t*>(origRsp + 0x78ULL);
        const uintptr_t drawListsAddr = *reinterpret_cast<const uintptr_t*>(origRsp + 0x70ULL);
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) || !ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        out.face          = static_cast<uint32_t>(ctx.r14 & 0xFFFFFFFFULL);
        out.faceCount     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewEnvFaceCount);
        out.viewIdx       = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.envRes        = *reinterpret_cast<const uint32_t*>(wrsAddr + kOffWrsDynEnvRes);
        out.drawListsAddr = drawListsAddr;

        const auto* posPtr = reinterpret_cast<const float*>(viewAddr + kOffViewEnvFace0AnchorPos);
        out.curPos[0] = posPtr[0];
        out.curPos[1] = posPtr[1];
        out.curPos[2] = posPtr[2];
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultBuild, GetExceptionCode())) {
        return false;
    }
}

void OnBuildEnvFaceLoopMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    BuildEnvFaceContext bc{};
    if (!ExtractBuildEnvFaceContextSeh(ctx, bc)) {
        return;
    }
    if (bc.viewIdx != 0u || bc.faceCount != kCubeFaces || bc.face >= kCubeFaces) {
        return;
    }

    uint32_t freshMask = kAllFacesMask;
    AcquireSRWLockExclusive(&g_lock);
    if (g_forceFlush.exchange(false, std::memory_order_acq_rel)) {
        ResetCubeCacheStateLocked();
        g_envShadowValid = false;
    }

    if (bc.face == 0u || g_currentBuildDrawLists != bc.drawListsAddr) {
        const bool photoMode = ru::state::IsPhotoModeActive();
        bool needFullFlush = photoMode || !g_allFacesCached || (g_cachedRes != bc.envRes);

        if (!needFullFlush && g_haveLastSchedulePos) {
            const float dx = bc.curPos[0] - g_lastSchedulePos[0];
            const float dy = bc.curPos[1] - g_lastSchedulePos[1];
            const float dz = bc.curPos[2] - g_lastSchedulePos[2];
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (!std::isfinite(distSq) || distSq > (20.0f * 20.0f)) {
                needFullFlush = true;
            }
        }

        if (needFullFlush) {
            freshMask = kAllFacesMask;
        } else {
            // Render 3 faces/frame ({+X,-X,+Y} then {+Z,-Z,-Y}) for a 2-frame full cubemap cycle
            // across all resolutions (50% draw reduction vs stock 6 faces/frame; half-FPS refresh
            // per face = 30 Hz @ 60 FPS, 60 Hz @ 120 FPS, max 1-frame staleness for parallax
            // reprojection, and balanced 2-horizontal + 1-vertical cost every frame).
            static constexpr uint32_t kFaceTriplets[2] = {
                (1u << 0u) | (1u << 1u) | (1u << 2u), // +X, -X, +Y
                (1u << 4u) | (1u << 5u) | (1u << 3u), // +Z, -Z, -Y
            };
            freshMask = kFaceTriplets[g_faceStepCursor & 1u];
            ++g_faceStepCursor;
        }

        g_lastSchedulePos[0]    = bc.curPos[0];
        g_lastSchedulePos[1]    = bc.curPos[1];
        g_lastSchedulePos[2]    = bc.curPos[2];
        g_haveLastSchedulePos   = true;
        g_currentBuildDrawLists = bc.drawListsAddr;
        g_currentBuildFreshMask = freshMask;
        g_envBuildRing[g_envBuildRingCursor % kBuildRingSize] = EnvBuildEntry{
            bc.drawListsAddr,
            freshMask,
            bc.envRes,
            {bc.curPos[0], bc.curPos[1], bc.curPos[2]},
        };
        ++g_envBuildRingCursor;
    } else {
        freshMask = g_currentBuildFreshMask;
    }
    ReleaseSRWLockExclusive(&g_lock);

    if ((freshMask & (1u << bc.face)) == 0u) {
        ctx.rip = kAddrBuildEnvFaceLoopSkip;
    }
}

struct BuildEnvShadowContext {
    uint32_t  viewIdx       = 0u;
    uint32_t  shadowRes     = 0u;
    uintptr_t drawListsAddr = 0u;
    float     curPos[3]     = {0.0f, 0.0f, 0.0f};
    float     sunDir[3]     = {0.0f, 0.0f, 0.0f};
};

bool ExtractBuildEnvShadowContextSeh(const SafetyHookContext& ctx, BuildEnvShadowContext& out) noexcept {
    __try {
        const uintptr_t viewAddr = static_cast<uintptr_t>(ctx.r15);
        const uintptr_t origRsp  = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(origRsp)) {
            return false;
        }
        if (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewEnvShadowEnabled) == 0u) {
            return false;
        }
        const uintptr_t wrAddr        = *reinterpret_cast<const uintptr_t*>(origRsp + 0x78ULL);
        const uintptr_t drawListsAddr = *reinterpret_cast<const uintptr_t*>(origRsp + 0x70ULL);
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) || !ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWrSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        out.viewIdx       = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.shadowRes     = *reinterpret_cast<const uint32_t*>(wrsAddr + kOffWrsDynEnvShadowRes);
        out.drawListsAddr = drawListsAddr;

        const auto* posPtr = reinterpret_cast<const float*>(viewAddr + kOffViewEnvFace0AnchorPos);
        const auto* sunPtr = reinterpret_cast<const float*>(viewAddr + kOffViewSunDir);
        out.curPos[0] = posPtr[0];
        out.curPos[1] = posPtr[1];
        out.curPos[2] = posPtr[2];
        out.sunDir[0] = sunPtr[0];
        out.sunDir[1] = sunPtr[1];
        out.sunDir[2] = sunPtr[2];
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultShadow, GetExceptionCode())) {
        return false;
    }
}

void OnBuildEnvShadowMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    BuildEnvShadowContext sc{};
    if (!ExtractBuildEnvShadowContextSeh(ctx, sc) || sc.viewIdx != 0u) {
        return;
    }

    const bool photoMode = ru::state::IsPhotoModeActive();
    bool skipShadow = false;

    AcquireSRWLockExclusive(&g_lock);
    if (!photoMode && g_envShadowValid && g_envShadowRes == sc.shadowRes) {
        const float dx = sc.curPos[0] - g_envShadowPos[0];
        const float dy = sc.curPos[1] - g_envShadowPos[1];
        const float dz = sc.curPos[2] - g_envShadowPos[2];
        const float distSq = dx * dx + dy * dy + dz * dz;

        const float lenA = std::sqrt(sc.sunDir[0] * sc.sunDir[0] + sc.sunDir[1] * sc.sunDir[1] + sc.sunDir[2] * sc.sunDir[2]);
        const float lenB = std::sqrt(g_envShadowSunDir[0] * g_envShadowSunDir[0] + g_envShadowSunDir[1] * g_envShadowSunDir[1] + g_envShadowSunDir[2] * g_envShadowSunDir[2]);
        float cosAng = 0.0f;
        if (lenA > 1e-4f && lenB > 1e-4f) {
            cosAng = (sc.sunDir[0] * g_envShadowSunDir[0] +
                      sc.sunDir[1] * g_envShadowSunDir[1] +
                      sc.sunDir[2] * g_envShadowSunDir[2]) / (lenA * lenB);
        } else if (lenA <= 1e-4f && lenB <= 1e-4f) {
            // Indoors / Garage where outdoor sun direction is zero on both frames.
            cosAng = 1.0f;
        }

        // Only skip envmapShadow when completely stationary (< 0.15m) & sun fixed so moving
        // reflections never suffer misaligned shadow matrices.
        if (std::isfinite(distSq) && distSq < (0.15f * 0.15f) && cosAng >= 0.99998f) {
            skipShadow = true;
        }
    }
    if (!skipShadow) {
        g_envShadowRes       = sc.shadowRes;
        g_envShadowPos[0]    = sc.curPos[0];
        g_envShadowPos[1]    = sc.curPos[1];
        g_envShadowPos[2]    = sc.curPos[2];
        g_envShadowSunDir[0] = sc.sunDir[0];
        g_envShadowSunDir[1] = sc.sunDir[1];
        g_envShadowSunDir[2] = sc.sunDir[2];
    }
    g_envShadowRing[g_envShadowRingCursor % kBuildRingSize] = EnvShadowBuildEntry{
        sc.drawListsAddr,
        skipShadow,
    };
    ++g_envShadowRingCursor;
    ReleaseSRWLockExclusive(&g_lock);

    if (skipShadow) {
        ctx.rip = kAddrBuildEnvShadowSkip;
    }
}

bool IsEnvShadowDrawListNullSeh(void* drawListsPtr) noexcept {
    __try {
        const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawListsPtr);
        if (!ru::seh::IsPlausibleUserPtr(dlAddr)) {
            return false;
        }
        return *reinterpret_cast<const uintptr_t*>(dlAddr + kOffDrawListsEnvShadow) == 0u;
    } __except (ru::seh::RecordFaultFilter(g_faultShadow, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hooked_DrawDynamicEnvmapShadow(void* wr, void* view, void* drawLists) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        g_drawEnvShadowHook->call<void>(wr, view, drawLists);
        return;
    }

    const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawLists);
    bool scheduledSkip = false;
    AcquireSRWLockShared(&g_lock);
    for (uint32_t i = 0u; i < kBuildRingSize; ++i) {
        const uint32_t idx = (g_envShadowRingCursor - 1u - i) % kBuildRingSize;
        if (g_envShadowRing[idx].drawListsAddr == dlAddr) {
            scheduledSkip = g_envShadowRing[idx].skipShadow;
            break;
        }
    }
    const bool valid = g_envShadowValid;
    ReleaseSRWLockShared(&g_lock);

    if (scheduledSkip && valid && IsEnvShadowDrawListNullSeh(drawLists)) {
        return;
    }

    g_drawEnvShadowHook->call<void>(wr, view, drawLists);

    AcquireSRWLockExclusive(&g_lock);
    g_envShadowValid = true;
    ReleaseSRWLockExclusive(&g_lock);
}

// ============================================================================
// Phase 2: WorldRenderer::drawDynamicEnvmap Skip + Cache + Parallax Reproject
// ============================================================================

struct DrawEnvLoopHeader {
    uint32_t faceCount     = 0u;
    uintptr_t drawListsAddr = 0u;
    uint32_t nonNullDlMask = 0u;
    float    curPos[3]     = {0.0f, 0.0f, 0.0f};
};

bool ExtractDrawEnvLoopHeaderSeh(uintptr_t viewAddr, uintptr_t drawListsAddr, DrawEnvLoopHeader& out) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(drawListsAddr)) {
            return false;
        }
        out.faceCount     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewEnvFaceCount);
        out.drawListsAddr = drawListsAddr;
        const auto* posPtr = reinterpret_cast<const float*>(viewAddr + kOffViewEnvFace0AnchorPos);
        out.curPos[0] = posPtr[0];
        out.curPos[1] = posPtr[1];
        out.curPos[2] = posPtr[2];

        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            const uintptr_t dl = *reinterpret_cast<const uintptr_t*>(
                drawListsAddr + kOffDrawListsEnvFaceBase + static_cast<uintptr_t>(f) * 8ULL);
            if (dl != 0u) {
                out.nonNullDlMask |= (1u << f);
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

void OnDrawEnvLoopHeadMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const uint32_t face = static_cast<uint32_t>(ctx.rdi & 0xFFFFFFFFULL);
    if (face >= kCubeFaces) {
        return;
    }

    if (face == 0u) {
        g_activeEnv.active    = false;
        g_activeEnv.freshMask = kAllFacesMask;

        DrawEnvLoopHeader hdr{};
        if (ExtractDrawEnvLoopHeaderSeh(static_cast<uintptr_t>(ctx.rbx), static_cast<uintptr_t>(ctx.r15), hdr) &&
            hdr.faceCount == kCubeFaces) {
            uint32_t scheduledMask = kAllFacesMask;
            AcquireSRWLockShared(&g_lock);
            for (uint32_t i = 0u; i < kBuildRingSize; ++i) {
                const uint32_t idx = (g_envBuildRingCursor - 1u - i) % kBuildRingSize;
                if (g_envBuildRing[idx].drawListsAddr == hdr.drawListsAddr) {
                    scheduledMask = g_envBuildRing[idx].freshMask;
                    break;
                }
            }
            const bool canSkipStale = g_allFacesCached;
            ReleaseSRWLockShared(&g_lock);

            // Never skip a face whose draw list was actually populated by buildDrawPasses,
            // and never skip until all 6 faces have been cached at least once.
            uint32_t effFresh = scheduledMask | hdr.nonNullDlMask;
            if (!canSkipStale) {
                effFresh = kAllFacesMask;
            }

            g_activeEnv.freshMask = effFresh & kAllFacesMask;
            g_activeEnv.curPos[0] = hdr.curPos[0];
            g_activeEnv.curPos[1] = hdr.curPos[1];
            g_activeEnv.curPos[2] = hdr.curPos[2];
            g_activeEnv.active    = true;
        }
    }

    if (g_activeEnv.active && ((g_activeEnv.freshMask & (1u << face)) == 0u)) {
        ctx.rip = kAddrDrawEnvLoopSkip;
    }
}

struct PostEnvResources {
    ID3D11DeviceContext*    d3dCtx         = nullptr;
    ID3D11Texture2D*        liveColorTex   = nullptr;
    ID3D11Texture2D*        liveDepthTex   = nullptr;
    ID3D11RenderTargetView* faceRtvs[kCubeFaces]{};
    D3D11_TEXTURE2D_DESC    colorDesc{};
    D3D11_TEXTURE2D_DESC    depthDesc{};
    DXGI_FORMAT             colorSrvFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT             depthSrvFormat = DXGI_FORMAT_UNKNOWN;
};

bool ExtractPostEnvResourcesSeh(uintptr_t viewAddr, uintptr_t renderCtxAddr, PostEnvResources& out, const char** outFailTag = nullptr) noexcept {
    auto fail = [&](const char* tag) noexcept -> bool {
        if (outFailTag) *outFailTag = tag;
        return false;
    };
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            return fail("bad_view_or_rc");
        }
        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!d3dCtx || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return fail("null_d3dctx");
        }

        const uintptr_t fbColorObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewEnvColorCube);
        const uintptr_t fbDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewEnvDepthCube);
        if (!ru::seh::IsPlausibleUserPtr(fbColorObj) || !ru::seh::IsPlausibleUserPtr(fbDepthObj)) {
            return fail("null_fb_cube_obj");
        }

        auto* colorTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbColorObj + kOffDx11TexD3dResource);
        auto* depthTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbDepthObj + kOffDx11TexD3dResource);
        if (!colorTex || !depthTex ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(colorTex)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(depthTex))) {
            return fail("null_d3d_cube_tex");
        }

        colorTex->GetDesc(&out.colorDesc);
        depthTex->GetDesc(&out.depthDesc);
        if (out.colorDesc.ArraySize != kCubeFaces || out.depthDesc.ArraySize != kCubeFaces ||
            out.colorDesc.Width != out.colorDesc.Height ||
            out.depthDesc.Width != out.colorDesc.Width ||
            out.depthDesc.Height != out.colorDesc.Height ||
            out.colorDesc.MipLevels == 0u || out.depthDesc.MipLevels == 0u) {
            return fail("desc_mismatch");
        }

        auto* liveColorSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbColorObj + kOffDx11TexSrvPrimary);
        if (liveColorSrv && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveColorSrv))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC csd{};
            liveColorSrv->GetDesc(&csd);
            out.colorSrvFormat = csd.Format;
        } else {
            out.colorSrvFormat = out.colorDesc.Format;
        }

        auto* liveDepthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbDepthObj + kOffDx11TexSrvPrimary);
        if (liveDepthSrv && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(liveDepthSrv))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC dsd{};
            liveDepthSrv->GetDesc(&dsd);
            out.depthSrvFormat = dsd.Format;
        } else {
            out.depthSrvFormat = ResolveDepthSrvFormat(out.depthDesc.Format);
        }

        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            const uintptr_t rtsObj = *reinterpret_cast<const uintptr_t*>(
                viewAddr + kOffViewEnvFaceRtsBase + static_cast<uintptr_t>(f) * 8ULL);
            if (!ru::seh::IsPlausibleUserPtr(rtsObj)) {
                return fail("null_face_rts");
            }
            auto* rtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(rtsObj + kOffDx11RtsRtv0);
            if (!rtv || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rtv))) {
                return fail("null_face_rtv");
            }
            out.faceRtvs[f] = rtv;
        }

        out.d3dCtx       = d3dCtx;
        out.liveColorTex = colorTex;
        out.liveDepthTex = depthTex;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return fail("seh_exception");
    }
}

bool CopyFreshEnvFacesSeh(
    const PostEnvResources& res,
    const EnvD3dSnapshot& snap,
    uint32_t freshMask) noexcept {
    __try {
        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((freshMask & (1u << f)) == 0u) {
                continue;
            }
            const UINT srcColorSub = D3D11CalcSubresource(0u, f, res.colorDesc.MipLevels);
            const UINT srcDepthSub = D3D11CalcSubresource(0u, f, res.depthDesc.MipLevels);
            res.d3dCtx->CopySubresourceRegion(snap.rawColorCube, f, 0u, 0u, 0u, res.liveColorTex, srcColorSub, nullptr);
            res.d3dCtx->CopySubresourceRegion(snap.rawDepthCube, f, 0u, 0u, 0u, res.liveDepthTex, srcDepthSub, nullptr);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        return false;
    }
}

void ReprojectStaleFacesDrawSeh(
    const PostEnvResources& res,
    const EnvD3dSnapshot& snap,
    uint32_t staleMask,
    const float curPos[3],
    const float faceCapPos[kCubeFaces][3]) noexcept {
    __try {
        const float dim = static_cast<float>(res.colorDesc.Width);
        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width    = dim;
        vp.Height   = dim;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        res.d3dCtx->RSSetViewports(1u, &vp);
        res.d3dCtx->RSSetScissorRects(0u, nullptr);
        res.d3dCtx->RSSetState(snap.noCullRs);
        const FLOAT zeroBlend[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        res.d3dCtx->OMSetBlendState(snap.noBlendBs, zeroBlend, 0xFFFFFFFFu);
        res.d3dCtx->OMSetDepthStencilState(snap.noDepthDs, 0u);
        res.d3dCtx->IASetInputLayout(nullptr);
        res.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        res.d3dCtx->VSSetShader(snap.vs, nullptr, 0u);
        res.d3dCtx->PSSetShader(snap.ps, nullptr, 0u);
        res.d3dCtx->GSSetShader(nullptr, nullptr, 0u);
        res.d3dCtx->HSSetShader(nullptr, nullptr, 0u);
        res.d3dCtx->DSSetShader(nullptr, nullptr, 0u);
        res.d3dCtx->PSSetConstantBuffers(0u, 1u, &snap.cb);

        ID3D11ShaderResourceView* srvs[2] = {snap.rawColorSrv, snap.rawDepthSrv};
        res.d3dCtx->PSSetShaderResources(0u, 2u, srvs);
        ID3D11SamplerState* samps[2] = {snap.linearClamp, snap.pointClamp};
        res.d3dCtx->PSSetSamplers(0u, 2u, samps);

        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((staleMask & (1u << f)) == 0u) {
                continue;
            }

            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(res.d3dCtx->Map(snap.cb, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) || !mapped.pData) {
                continue;
            }
            EnvReprojCB cb{};
            cb.curPosAndFace[0] = curPos[0];
            cb.curPosAndFace[1] = curPos[1];
            cb.curPosAndFace[2] = curPos[2];
            cb.curPosAndFace[3] = static_cast<float>(f);
            cb.projParams[0]    = kEnvProjKz;
            cb.projParams[1]    = kEnvProjNegKw;
            cb.projParams[2]    = 0.0f;
            cb.projParams[3]    = 0.0f;
            for (uint32_t k = 0u; k < kCubeFaces; ++k) {
                cb.faceCapPos[k][0] = faceCapPos[k][0];
                cb.faceCapPos[k][1] = faceCapPos[k][1];
                cb.faceCapPos[k][2] = faceCapPos[k][2];
                cb.faceCapPos[k][3] = 0.0f;
            }
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            res.d3dCtx->Unmap(snap.cb, 0u);

            ID3D11RenderTargetView* rtv = res.faceRtvs[f];
            res.d3dCtx->OMSetRenderTargets(1u, &rtv, nullptr);
            res.d3dCtx->Draw(3u, 0u);
        }
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
    }
}

void OnDrawEnvPostLoopMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    if (!g_activeEnv.active) {
        return;
    }

    const ActiveEnvDrawState env = g_activeEnv;
    g_activeEnv.active = false;

    PostEnvResources res{};
    const char* failTag = nullptr;
    if (!ExtractPostEnvResourcesSeh(static_cast<uintptr_t>(ctx.rbx), static_cast<uintptr_t>(ctx.r14), res, &failTag)) {
        if (!g_loggedPostFail.exchange(true, std::memory_order_acq_rel)) {
            log::Warn(
                "DynamicEnvmapOpt: ExtractPostEnvResourcesSeh failed (%s, color=%ux%u arr=%u mips=%u fmt=%u, depth=%ux%u arr=%u mips=%u fmt=%u).",
                failTag ? failTag : "unknown",
                res.colorDesc.Width, res.colorDesc.Height, res.colorDesc.ArraySize, res.colorDesc.MipLevels,
                static_cast<unsigned>(res.colorDesc.Format),
                res.depthDesc.Width, res.depthDesc.Height, res.depthDesc.ArraySize, res.depthDesc.MipLevels,
                static_cast<unsigned>(res.depthDesc.Format));
        }
        return;
    }

    ID3D11Device* dev = nullptr;
    res.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return;
    }

    EnvD3dSnapshot snap{};
    const bool ready = AcquireEnvD3dSnapshot(
        dev, res.colorDesc.Width, res.colorDesc.Format, res.colorSrvFormat,
        res.depthDesc.Format, res.depthSrvFormat, snap);
    dev->Release();
    if (!ready) {
        if (!g_loggedInitFail.exchange(true, std::memory_order_acq_rel)) {
            log::Warn(
                "DynamicEnvmapOpt: AcquireEnvD3dSnapshot failed (res=%u, colorFmt=%u srvFmt=%u, depthFmt=%u srvFmt=%u).",
                res.colorDesc.Width,
                static_cast<unsigned>(res.colorDesc.Format),
                static_cast<unsigned>(res.colorSrvFormat),
                static_cast<unsigned>(res.depthDesc.Format),
                static_cast<unsigned>(res.depthSrvFormat));
        }
        return;
    }

    // 1. Snapshot freshly rasterized mip-0 color + depth faces into persistent raw cubes.
    const bool copied = CopyFreshEnvFacesSeh(res, snap, env.freshMask);

    float    localFaceCapPos[kCubeFaces][3]{};
    uint32_t reprojMask   = 0u;
    bool     allCachedNow = false;
    AcquireSRWLockExclusive(&g_lock);
    if (copied) {
        if (g_cachedRes != res.colorDesc.Width || g_lastLiveColorTex != res.liveColorTex) {
            g_cachedRes        = res.colorDesc.Width;
            g_lastLiveColorTex = res.liveColorTex;
            g_cachedFaceMask   = 0u;
            g_allFacesCached   = false;
        }
        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((env.freshMask & (1u << f)) != 0u) {
                g_faceCapPos[f][0]       = env.curPos[0];
                g_faceCapPos[f][1]       = env.curPos[1];
                g_faceCapPos[f][2]       = env.curPos[2];
                g_facePresentedPos[f][0] = env.curPos[0];
                g_facePresentedPos[f][1] = env.curPos[1];
                g_facePresentedPos[f][2] = env.curPos[2];
                g_cachedFaceMask |= (1u << f);
            }
        }
        if (g_cachedFaceMask == kAllFacesMask) {
            g_allFacesCached = true;
        }
    }
    allCachedNow = g_allFacesCached;
    std::memcpy(localFaceCapPos, g_faceCapPos, sizeof(localFaceCapPos));

    // Only reproject stale faces whose currently stored mip-0 anchor differs from env.curPos
    // (> 1 cm). Skipped faces are never cleared in view+0x238, so stationary frames need zero
    // reprojection draws.
    const uint32_t staleMask = (~env.freshMask) & kAllFacesMask;
    if (staleMask != 0u && allCachedNow) {
        for (uint32_t f = 0u; f < kCubeFaces; ++f) {
            if ((staleMask & (1u << f)) == 0u) {
                continue;
            }
            const float dx = env.curPos[0] - g_facePresentedPos[f][0];
            const float dy = env.curPos[1] - g_facePresentedPos[f][1];
            const float dz = env.curPos[2] - g_facePresentedPos[f][2];
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (!std::isfinite(distSq) || distSq > (0.01f * 0.01f)) {
                reprojMask |= (1u << f);
                g_facePresentedPos[f][0] = env.curPos[0];
                g_facePresentedPos[f][1] = env.curPos[1];
                g_facePresentedPos[f][2] = env.curPos[2];
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);

    // 2. Depth-guided parallax reprojection for moved stale faces directly into Frostbite's per-face
    //    RTVs immediately before Frostbite executes sub_140592260 (GenerateMips) at 0x1406D96A3.
    if (reprojMask != 0u) {
        ScopedD3D11State stateGuard(res.d3dCtx);
        ReprojectStaleFacesDrawSeh(res, snap, reprojMask, env.curPos, localFaceCapPos);
    }

    snap.Release();

    const int curResInt = static_cast<int>(res.colorDesc.Width);
    if (allCachedNow && g_lastLoggedRes.exchange(curResInt, std::memory_order_acq_rel) != curResInt) {
        log::Info(
            "DynamicEnvmapOpt: active cubemap amortization + 3-step depth parallax reprojection (%ux%u, fmt=%u, depthFmt=%u).",
            res.colorDesc.Width,
            res.colorDesc.Height,
            static_cast<unsigned>(res.colorDesc.Format),
            static_cast<unsigned>(res.depthDesc.Format));
    }
}

bool ResolveMismatchedDepthArraySliceSeh(
    uintptr_t depthTexAddr,
    uintptr_t rtDescAddr,
    uint32_t& outFirstArraySlice,
    uint32_t& outMipSlice) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(depthTexAddr) || !ru::seh::IsPlausibleUserPtr(rtDescAddr)) {
            return false;
        }
        const uint32_t depthMips = *reinterpret_cast<const uint32_t*>(depthTexAddr + kOffDx11TexMipCount);
        const uint32_t depthType = *reinterpret_cast<const uint32_t*>(depthTexAddr + kOffDx11TexType);
        if (depthMips != 1u || (depthType != 1u && depthType != 3u)) {
            return false;
        }
        const uintptr_t colorTex0Addr = *reinterpret_cast<const uintptr_t*>(rtDescAddr + kOffRtDescColorTarget0);
        if (!ru::seh::IsPlausibleUserPtr(colorTex0Addr)) {
            return false;
        }
        const uint32_t colorType = *reinterpret_cast<const uint32_t*>(colorTex0Addr + kOffDx11TexType);
        const uint32_t colorMips = *reinterpret_cast<const uint32_t*>(colorTex0Addr + kOffDx11TexMipCount);
        if (colorType != depthType || colorMips <= 1u) {
            return false;
        }
        const uint32_t subresource = *reinterpret_cast<const uint32_t*>(rtDescAddr + kOffRtDescSubresource);
        if ((subresource % colorMips) != 0u) {
            return false;
        }
        const uint32_t slice = subresource / colorMips;
        if (depthType == 1u && slice >= kCubeFaces) {
            return false;
        }
        outFirstArraySlice = slice;
        outMipSlice        = 0u;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultInitRt, GetExceptionCode())) {
        return false;
    }
}

void OnInitRtDepthArraySliceMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    uint32_t slice = 0u;
    uint32_t mip   = 0u;
    if (ResolveMismatchedDepthArraySliceSeh(
            static_cast<uintptr_t>(ctx.rbx),
            static_cast<uintptr_t>(ctx.r13),
            slice,
            mip)) {
        ctx.rsi = slice;
        ctx.rdi = mip;
    }
}

} // namespace

void InvalidateDynamicEnvmapCache() noexcept {
    g_forceFlush.store(true, std::memory_order_release);
}

void InstallDynamicEnvmapOpt() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnWorldRenderSettingsSync([](const ru::events::WorldRenderSyncEvent& evt) {
        if (evt.envmapTargetsChanged) {
            InvalidateDynamicEnvmapCache();
        }
    });
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool pdataOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrBuildEnvFaceLoopMid,
            kAddrBuildDrawPassesBegin,
            kAddrBuildDrawPassesEnd,
            "WorldRenderer::buildDrawPasses (DynamicEnvmap)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawEnvLoopHead,
            kAddrDrawEnvLoopChunkBeg,
            kAddrDrawEnvLoopChunkEnd,
            "WorldRenderer::drawDynamicEnvmap (loop)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawEnvPostLoop,
            kAddrDrawEnvPostChunkBeg,
            kAddrDrawEnvPostChunkEnd,
            "WorldRenderer::drawDynamicEnvmap (post-loop)",
            true) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawEnvShadowEntry,
            kAddrDrawEnvShadowEnd,
            kSigDrawEnvShadowEntry,
            sizeof(kSigDrawEnvShadowEntry),
            "WorldRenderer::drawDynamicEnvmapShadow",
            true);

    if (!pdataOk) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);
    g_forceFlush.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200u);
    const bool hooksOk =
        tx.AddMidVerified(
            g_buildEnvFaceHook,
            kAddrBuildEnvFaceLoopMid,
            kSigBuildEnvFaceLoopMid,
            sizeof(kSigBuildEnvFaceLoopMid),
            &OnBuildEnvFaceLoopMid,
            "WorldRenderer::buildDrawPasses DynamicEnvmap face skip") &&
        tx.AddMidVerified(
            g_buildEnvShadowHook,
            kAddrBuildEnvShadowMid,
            kSigBuildEnvShadowMid,
            sizeof(kSigBuildEnvShadowMid),
            &OnBuildEnvShadowMid,
            "WorldRenderer::buildDrawPasses DynamicEnvmapShadow skip") &&
        tx.AddMidVerified(
            g_drawEnvLoopHook,
            kAddrDrawEnvLoopHead,
            kSigDrawEnvLoopHead,
            sizeof(kSigDrawEnvLoopHead),
            &OnDrawEnvLoopHeadMid,
            "WorldRenderer::drawDynamicEnvmap loop skip") &&
        tx.AddMidVerified(
            g_drawEnvPostHook,
            kAddrDrawEnvPostLoop,
            kSigDrawEnvPostLoop,
            sizeof(kSigDrawEnvPostLoop),
            &OnDrawEnvPostLoopMid,
            "WorldRenderer::drawDynamicEnvmap parallax reproject") &&
        tx.AddInline(
            g_drawEnvShadowHook,
            kAddrDrawEnvShadowEntry,
            reinterpret_cast<void*>(&Hooked_DrawDynamicEnvmapShadow),
            "WorldRenderer::drawDynamicEnvmapShadow");

    if (!hooksOk) {
        log::Error("DynamicEnvmapOpt: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrCreateEnvDepthMipPatch,
            kAddrCreateEnvTargetsChunk2Beg,
            kAddrCreateEnvTargetsChunk2End,
            "WorldRenderer::createDynamicEnvmapTargets (depth mipCount=1)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrInitRtDepthArraySliceMid,
            kAddrInitRtChunk3Beg,
            kAddrInitRtChunk3End,
            "Dx11RenderTarget::initFromTextures (depth array slice)",
            true)) {
        ru::hooks::HookTransaction depthMipTx;
        depthMipTx.SetDrainCounter(&g_activeCalls, 200u);
        // Install DSV slice decoder before forcing depthCube mipCount = 1 so no concurrent
        // createRenderTarget call can observe mipCount = 1 without the matching array-slice fix.
        const bool depthMipOk =
            depthMipTx.AddMidVerified(
                g_initRtDepthSliceHook,
                kAddrInitRtDepthArraySliceMid,
                kSigInitRtDepthArraySliceMid,
                sizeof(kSigInitRtDepthArraySliceMid),
                &OnInitRtDepthArraySliceMid,
                "Dx11RenderTarget::initFromTextures depth array slice") &&
            depthMipTx.AddBytePatchVerified(
                kAddrCreateEnvDepthMipPatch,
                kExpectedCreateEnvDepthMip,
                kPatchedCreateEnvDepthMip,
                sizeof(kPatchedCreateEnvDepthMip),
                "WorldRenderer::createDynamicEnvmapTargets depth mipCount=1");
        if (depthMipOk) {
            depthMipTx.Commit();
            g_depthMipPatched.store(true, std::memory_order_release);
            log::Info("DynamicEnvmapOpt: set DynamicEnvmap depth cubemap mipCount = 1 (with DSV slice decoder).");
        } else {
            depthMipTx.Rollback();
            log::Warn("DynamicEnvmapOpt: depth cubemap mipCount=1 verification failed; rolled back.");
        }
    }

    PrecompileHlslShaderAsync("DynamicEnvmapOpt", kEnvReprojHlsl, sizeof(kEnvReprojHlsl) - 1u,
                              "DynamicEnvmapReproj.hlsl", "VS_Fullscreen", "vs_5_0");
    PrecompileHlslShaderAsync("DynamicEnvmapOpt", kEnvReprojHlsl, sizeof(kEnvReprojHlsl) - 1u,
                              "DynamicEnvmapReproj.hlsl", "PS_ReprojectEnvFace", "ps_5_0");

    log::Info("DynamicEnvmapOpt: armed 3 sides/frame (half-rate) amortization + depth-guided cubemap parallax reprojection.");
}

void ShutdownDynamicEnvmapOpt() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_shuttingDown.store(true, std::memory_order_release);

    // Revert depthCube mipCount=1 patch BEFORE disabling the DSV slice decoder mid-hook.
    if (g_depthMipPatched.exchange(false, std::memory_order_acq_rel)) {
        (void)ru::mem::PatchBytes(
            kAddrCreateEnvDepthMipPatch,
            kExpectedCreateEnvDepthMip,
            sizeof(kExpectedCreateEnvDepthMip));
    }

    if (*g_buildEnvFaceHook)      (void)g_buildEnvFaceHook->disable();
    if (*g_buildEnvShadowHook)    (void)g_buildEnvShadowHook->disable();
    if (*g_drawEnvLoopHook)       (void)g_drawEnvLoopHook->disable();
    if (*g_drawEnvPostHook)       (void)g_drawEnvPostHook->disable();
    if (*g_drawEnvShadowHook)     (void)g_drawEnvShadowHook->disable();
    if (*g_initRtDepthSliceHook)  (void)g_initRtDepthSliceHook->disable();

    if (ru::hooks::DrainActiveCalls(g_activeCalls, 1000u)) {
        if (*g_buildEnvFaceHook)      g_buildEnvFaceHook->reset();
        if (*g_buildEnvShadowHook)    g_buildEnvShadowHook->reset();
        if (*g_drawEnvLoopHook)       g_drawEnvLoopHook->reset();
        if (*g_drawEnvPostHook)       g_drawEnvPostHook->reset();
        if (*g_drawEnvShadowHook)     g_drawEnvShadowHook->reset();
        if (*g_initRtDepthSliceHook)  g_initRtDepthSliceHook->reset();
    } else {
        log::Warn("DynamicEnvmapOpt: shutdown drain timed out; retaining disabled trampolines.");
    }

    AcquireSRWLockExclusive(&g_lock);
    ReleaseAllD3dResourcesLocked();
    g_compileFailed         = false;
    g_failedDevice          = nullptr;
    g_envShadowValid        = false;
    g_haveLastSchedulePos   = false;
    g_currentBuildDrawLists = 0u;
    g_currentBuildFreshMask = kAllFacesMask;
    g_envBuildRing.fill({});
    g_envShadowRing.fill({});
    ReleaseSRWLockExclusive(&g_lock);

    g_lastLoggedRes.store(0, std::memory_order_release);
}

} // namespace ru::display
