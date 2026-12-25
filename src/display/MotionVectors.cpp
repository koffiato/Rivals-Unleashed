// SPDX-License-Identifier: MIT
#include "display/MotionVectors.h"
#include "display/D3d11Helpers.h"

#include "core/Callbacks.h"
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
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 addresses, .pdata bounds, and instruction bytes (ImageBase = 0x140000000).
constexpr uintptr_t kAddrWorldRendererDraw          = 0x1406D60A0ULL;
constexpr uintptr_t kAddrWorldRendererDrawEnd       = 0x1406D60D9ULL;
constexpr uint8_t   kBytesWorldRendererDraw[16]     = { 0x4C, 0x8B, 0xDC, 0x56, 0x41, 0x56, 0x48, 0x81, 0xEC, 0xA8, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05 };

constexpr uintptr_t kAddrShaderRendererBuildDisp    = 0x1406041F0ULL;
constexpr uintptr_t kAddrShaderRendererBuildDispEnd = 0x140604BABULL;
constexpr uint8_t   kBytesShaderRendererBuildDisp[16] = { 0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC };

constexpr uintptr_t kAddrShaderDrawListBegin        = 0x1405FF810ULL;
constexpr uintptr_t kAddrShaderDrawListBeginEnd     = 0x1405FF87FULL;
constexpr uint8_t   kBytesShaderDrawListBegin[16]   = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x33 };

constexpr uintptr_t kAddrShaderDrawListFinish       = 0x140603750ULL;
constexpr uintptr_t kAddrShaderDrawListFinishEnd    = 0x140603815ULL;
constexpr uint8_t   kBytesShaderDrawListFinish[16]  = { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x44, 0x8B, 0x41, 0x4C, 0x48, 0x8B, 0xF9, 0x45, 0x85, 0xC0 };

constexpr uintptr_t kAddrShaderDrawListAddDrawCall    = 0x140603220ULL;
constexpr uintptr_t kAddrShaderDrawListAddDrawCallEnd = 0x140603306ULL;
constexpr uint8_t   kBytesShaderDrawListAddDrawCall[16] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41 };

constexpr uintptr_t kAddrMeshBatcherFlushComposite  = 0x1405D0C70ULL;
constexpr uintptr_t kAddrMeshBatcherFlushCompEnd    = 0x1405D0CF1ULL;
constexpr uint8_t   kBytesMeshBatcherFlushComp[16]  = { 0x40, 0x53, 0x56, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x81, 0xEC, 0x20, 0x01, 0x00, 0x00 };

constexpr uintptr_t kAddrMeshBatcherFlushRigid      = 0x1405D19C0ULL;
constexpr uintptr_t kAddrMeshBatcherFlushRigidEnd   = 0x1405D1A25ULL;
constexpr uint8_t   kBytesMeshBatcherFlushRigid[16] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x56, 0x57, 0x41, 0x55, 0x41, 0x56, 0x48, 0x81, 0xEC, 0xC0 };

constexpr uintptr_t kAddrMeshBatcherFlushSkinned    = 0x1405D2280ULL;
constexpr uintptr_t kAddrMeshBatcherFlushSkinEnd    = 0x1405D22ECULL;
constexpr uint8_t   kBytesMeshBatcherFlushSkin[16]  = { 0x40, 0x53, 0x55, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00, 0x00 };

constexpr uintptr_t kAddrDrawCompositeMesh          = 0x1405C18E0ULL;
constexpr uintptr_t kAddrDrawCompositeMeshEnd       = 0x1405C1F8DULL;
constexpr uint8_t   kBytesDrawCompositeMesh[16]     = { 0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xE0 };

constexpr uintptr_t kAddrDrawMeshInstance           = 0x1405C97D0ULL;
constexpr uintptr_t kAddrDrawMeshInstanceEnd        = 0x1405C9B6DULL;
constexpr uint8_t   kBytesDrawMeshInstance[16]      = { 0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70 };

constexpr uintptr_t kAddrDrawRigidMesh              = 0x1405C9B70ULL;
constexpr uintptr_t kAddrDrawRigidMeshEnd           = 0x1405C9E56ULL;
constexpr uint8_t   kBytesDrawRigidMesh[16]         = { 0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC };

constexpr uintptr_t kAddrDrawSkinnedMesh            = 0x1405CAB00ULL;
constexpr uintptr_t kAddrDrawSkinnedMeshEnd         = 0x1405CAF8EULL;
constexpr uint8_t   kBytesDrawSkinnedMesh[16]       = { 0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70 };

constexpr uintptr_t kAddrProcAnimBindToDrawList     = 0x1405D8FB0ULL;
constexpr uintptr_t kAddrProcAnimBindToDrawListEnd  = 0x1405D91E8ULL;
constexpr uint8_t   kBytesProcAnimBindToDrawList[16]= { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x41, 0xFF, 0xC8, 0x4C, 0x8B, 0xD1, 0x41, 0x83, 0xF8, 0x0A, 0x77 };

constexpr uintptr_t kAddrAllocRenderPrimitive       = 0x1406A3390ULL;
constexpr uintptr_t kAddrAllocRenderPrimitiveEnd    = 0x1406A33E9ULL;
constexpr uint8_t   kBytesAllocRenderPrimitive[16]  = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57 };

constexpr uintptr_t kAddrVehicleSubmitMesh          = 0x1407BBD90ULL;
constexpr uintptr_t kAddrVehicleSubmitMeshEnd       = 0x1407BBDD2ULL;
constexpr uint8_t   kBytesVehicleSubmitMesh[16]     = { 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x80 };

constexpr uintptr_t kAddrVegBuildPrimitives         = 0x14066CC60ULL;
constexpr uintptr_t kAddrVegBuildPrimitivesEnd      = 0x14066CCA2ULL;
constexpr uint8_t   kBytesVegBuildPrimitives[16]    = { 0x40, 0x53, 0x48, 0x81, 0xEC, 0x40, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x05, 0x68, 0xE1, 0x6C, 0x01 };

constexpr uintptr_t kAddrVegSystemUpdate            = 0x14066F650ULL;
constexpr uintptr_t kAddrVegSystemUpdateEnd         = 0x14066F73EULL;
constexpr uint8_t   kBytesVegSystemUpdate[16]       = { 0x40, 0x55, 0x53, 0x41, 0x56, 0x48, 0x8D, 0xAC, 0x24, 0x60, 0xFF, 0xFF, 0xFF, 0x48, 0x81, 0xEC };

constexpr uintptr_t kAddrRigidMeshCullCallback      = 0x1406AEBC0ULL;
constexpr uintptr_t kAddrRigidMeshCullCallbackEnd   = 0x1406AEC38ULL;
constexpr uint8_t   kBytesRigidMeshCullCallback[16] = { 0x4C, 0x89, 0x44, 0x24, 0x18, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x56 };

constexpr uintptr_t kAddrDynamicModelCullEntities   = 0x140299190ULL;
constexpr uintptr_t kAddrDynamicModelCullEnd        = 0x1402991AFULL;
constexpr uint8_t   kBytesDynamicModelCull[16]      = { 0x85, 0xD2, 0x0F, 0x84, 0x93, 0x06, 0x00, 0x00, 0x48, 0x8B, 0xC4, 0x4C, 0x89, 0x40, 0x18, 0x89 };

constexpr uintptr_t kAddrDebrisWprBuild             = 0x1401CC0D0ULL;
constexpr uintptr_t kAddrDebrisWprBuildEnd          = 0x1401CC89CULL;
constexpr uint8_t   kBytesDebrisWprBuild[16]        = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56 };

constexpr uintptr_t kAddrVehicleWeaponProjBuild     = 0x140776100ULL;
constexpr uintptr_t kAddrVehicleWeaponProjBuildEnd  = 0x140776A38ULL;
constexpr uint8_t   kBytesVehicleWeaponProjBuild[16]= { 0x85, 0xD2, 0x0F, 0x84, 0x2E, 0x09, 0x00, 0x00, 0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55 };

constexpr uintptr_t kAddrBuildAnimBones             = 0x1406B39A0ULL;
constexpr uintptr_t kAddrBuildAnimBonesEnd          = 0x1406B39B3ULL;
constexpr uint8_t   kBytesBuildAnimBones[16]        = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x48, 0x89, 0x68, 0x20, 0x56, 0x57, 0x41, 0x56, 0x48 };

constexpr uintptr_t kAddrDrawRootViewBegin          = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrDrawRootViewEnd            = 0x1406E2B9CULL;
constexpr uintptr_t kAddrDrawRootViewStage15_5      = 0x1406E03EBULL;
constexpr uint8_t   kBytesStage15_5[10]             = { 0x4D, 0x8B, 0x44, 0x24, 0x48, 0x4D, 0x85, 0xC0, 0x74, 0x10 };
constexpr uintptr_t kAddrDrawRootViewStage22_23     = 0x1406E1A2AULL;
constexpr uint8_t   kBytesStage22_23[13]            = { 0x80, 0xBE, 0xA0, 0x27, 0x03, 0x00, 0x00, 0x0F, 0x84, 0xF0, 0x00, 0x00, 0x00 };
constexpr uintptr_t kAddrDrawRootViewStage24Pre     = 0x1406E1B32ULL;
constexpr uint8_t   kBytesStage24Pre[11]            = { 0x49, 0x83, 0xBC, 0x24, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x74, 0x39 };
constexpr uintptr_t kAddrDrawRootViewStage24Post    = 0x1406E1B76ULL;
constexpr uint8_t   kBytesStage24Post[12]           = { 0x49, 0x8B, 0x8F, 0xA8, 0x00, 0x00, 0x00, 0x48, 0x85, 0xC9, 0x74, 0x7C };
constexpr uintptr_t kAddrRenderViewUpdateMatrices   = 0x1405B22C0ULL;

// Verified engine structure offsets.
constexpr size_t kOffWorldRendererSettings          = 0x00C8ULL;
constexpr size_t kOffWorldRendererDeltaTime         = 0x0204ULL;
constexpr size_t kOffWrsReadOnlyDepthEnable         = 0x0115ULL;
constexpr size_t kOffWrsSpriteDofEnable             = 0x01FCULL;
constexpr size_t kOffWrsAaMode                      = 0x0244ULL;

constexpr size_t kOffViewHdr0Tex                    = 0x0108ULL;
constexpr size_t kOffViewDepthTexReadOnly           = 0x00E8ULL;
constexpr size_t kOffViewGBuffer0Tex                = 0x0150ULL;
constexpr size_t kOffViewDepthTexFallback           = 0x0508ULL;
constexpr size_t kOffViewLinearDepthTex             = 0x0518ULL;
constexpr size_t kOffViewIndex                      = 0x0560ULL;
constexpr size_t kOffDrawInfoFrameIndex             = 0x0208ULL;
constexpr size_t kOffViewCurrRenderView             = 0x05D0ULL;
constexpr size_t kOffViewPrevRenderView             = 0x0EF0ULL;
constexpr size_t kOffViewIsCameraCut                = 0x1810ULL;
constexpr size_t kOffViewMotionBlurEnabled          = 0x3279FULL;
constexpr size_t kOffViewSpriteDofEnabled           = 0x327A0ULL;
constexpr size_t kOffViewInternalWidth              = 0x329B0ULL;
constexpr size_t kOffViewInternalHeight             = 0x329B4ULL;

constexpr size_t kOffRenderViewTransform            = 0x0000ULL;
constexpr size_t kOffRenderViewJitterOffset         = 0x0040ULL;
constexpr size_t kOffRenderViewProjType             = 0x0060ULL;
constexpr size_t kOffRenderViewDirtyFlags           = 0x0090ULL;
constexpr size_t kOffRenderViewProjMatrix           = 0x02D0ULL;
constexpr size_t kOffRenderViewViewMatAtOrigin      = 0x0310ULL;

constexpr size_t kOffDx11CtxD3dCtx                  = 0x0018ULL;
constexpr size_t kOffDx11TextureD3dTex              = 0x0098ULL;
constexpr size_t kOffDx11TextureSrv                 = 0x00B0ULL;
constexpr size_t kOffDxRenderBufferD3dBuf           = 0x0010ULL;
constexpr size_t kOffDxRenderBufferIndexFmtFlag     = 0x0034ULL;

constexpr size_t kOffDrawViewOutMainTranspDispatch  = 0x0050ULL;
constexpr size_t kOffDrawViewOutStage24Dispatch     = 0x00F0ULL;
constexpr size_t kOffDrawViewOutHalfResDispatch     = 0x0100ULL;
constexpr size_t kOffDispatchListChunkCount         = 0x0128ULL;
constexpr size_t kOffDispatchListChunksPtr          = 0x0130ULL;
constexpr size_t kDispatchChunkStride               = 0x0080ULL;
constexpr size_t kOffDispatchChunkBlockCount        = 0x0010ULL;

// Mesh draw parameter offsets (MeshRigidDrawParams / MeshCompositeDrawParams / MeshSkinnedDrawParams).
constexpr size_t kOffMeshParamsMesh                 = 0x0000ULL;
constexpr size_t kOffMeshParamsMeshInstance         = 0x0008ULL;
constexpr size_t kOffMeshParamsArg7                 = 0x0028ULL;
constexpr size_t kOffMeshParamsLodIndex             = 0x003DULL;
constexpr size_t kOffMeshParamsCategoryMask         = 0x003EULL;
constexpr size_t kOffMeshParamsAnimIndex            = 0x003FULL;
constexpr size_t kOffMeshParamsWorldTransform       = 0x0050ULL;
constexpr size_t kOffMeshParamsPartTransforms       = 0x0058ULL;
constexpr size_t kOffMeshParamsPrevBoneMatrices     = 0x0068ULL;
constexpr size_t kOffMeshParamsBoneOrVisCount       = 0x0070ULL;
constexpr size_t kMeshBatcherRigidStride            = 0x0060ULL;
constexpr size_t kMeshBatcherSkinnedStride          = 0x0080ULL;
constexpr size_t kMeshBatcherCompositeStride        = 0x0090ULL;

constexpr uint8_t  kMeshSubsetCategoryOpaque        = 0x01u;
constexpr uint32_t kMaxViews                        = 2u;
constexpr uint32_t kMaxCompositeParts               = 192u;
constexpr uint32_t kMaxSkinnedBones                 = 256u;
constexpr uint32_t kAaModeSmaaT2x                   = 5u;
constexpr float    kTransformEpsilon                = 5e-5f;
constexpr float    kWindWrapPeriod                  = 10000.0f;
constexpr float    kMaxProcAnimMvDistSq             = 160.0f * 160.0f;

// VertexElementUsage enum values.
constexpr uint8_t kUsagePos                         = 1u;
constexpr uint8_t kUsageBoneIndices                 = 2u;
constexpr uint8_t kUsageBoneIndices2                = 3u;
constexpr uint8_t kUsageBoneWeights                 = 4u;
constexpr uint8_t kUsageBoneWeights2                = 5u;
constexpr uint8_t kUsageNormal                      = 6u;
constexpr uint8_t kUsageWorldTrans1                 = 10u;
constexpr uint8_t kUsageWorldTrans2                 = 11u;
constexpr uint8_t kUsageWorldTrans3                 = 12u;
constexpr uint8_t kUsageColor0                      = 30u;
constexpr uint8_t kUsageBranchInfo                  = 60u;
constexpr uint8_t kUsageEmitterPos                  = 150u;
constexpr uint8_t kUsageEmitterParams               = 151u;
constexpr uint8_t kUsageDeformationWeight           = 206u;
constexpr uint8_t kUsageDeformationPosition         = 207u;
constexpr uint8_t kUsageDelta                       = 208u;

// ShaderDrawList / ShaderState / SurfaceShader offsets.
constexpr size_t   kOffDrawListCurrentState         = 0x0800ULL;
constexpr size_t   kOffShaderStateSurfaceShader     = 0x0028ULL;
constexpr size_t   kOffShaderStateWorldTrans        = 0x0060ULL;
constexpr size_t   kOffSurfaceShaderType            = 0x0018ULL;
constexpr uint32_t kMaxOpaqueSurfaceType            = 2u; // 0=Opaque, 1=OpaqueAlphaTest, 2=OpaqueAlphaTestSimple

// IndexedDrawBlock offsets (passed to ShaderDrawList::addDrawCall).
constexpr size_t kOffDrawBlockStreamCount           = 0x0000ULL;
constexpr size_t kOffDrawBlockIb                    = 0x0008ULL;
constexpr size_t kOffDrawBlockVb0                   = 0x0010ULL;
constexpr size_t kOffDrawBlockVb1                   = 0x0018ULL;
constexpr size_t kOffDrawBlockVb0Offset             = 0x0030ULL;
constexpr size_t kOffDrawBlockVb1Offset             = 0x0034ULL;
constexpr size_t kOffDrawBlockGeom                  = 0x0048ULL;
constexpr size_t kOffDrawBlockPrimType              = 0x0050ULL;
constexpr size_t kOffDrawBlockPrimCount             = 0x0060ULL;
constexpr size_t kOffDrawBlockStartIndex            = 0x0064ULL;
constexpr size_t kOffDrawBlockInstanceCount         = 0x0068ULL;

// ShaderDispatchPassDesc layout (stride 0x90).
constexpr size_t kOffPassDescName                   = 0x0000ULL;
constexpr size_t kOffPassDescDrawListCount          = 0x0008ULL;
constexpr size_t kOffPassDescDrawLists              = 0x0010ULL;
constexpr size_t kOffPassDescTileIndex              = 0x0050ULL;
constexpr size_t kPassDescStride                    = 0x0090ULL;

// MeshBatcher offsets.
constexpr size_t kOffBatcherRigidEntries            = 0x0008ULL;
constexpr size_t kOffBatcherSkinnedEntries          = 0x0028ULL;
constexpr size_t kOffBatcherCompositeEntries        = 0x0048ULL;
constexpr size_t kOffBatcherRigidKeysBegin          = 0x0068ULL;
constexpr size_t kOffBatcherRigidKeysEnd            = 0x0070ULL;
constexpr size_t kOffBatcherSkinnedKeysBegin        = 0x0088ULL;
constexpr size_t kOffBatcherSkinnedKeysEnd          = 0x0090ULL;
constexpr size_t kOffBatcherCompositeKeysBegin      = 0x00A8ULL;
constexpr size_t kOffBatcherCompositeKeysEnd        = 0x00B0ULL;

using FnRenderViewUpdateMatrices = void(__fastcall*)(void* renderView);

ru::seh::FaultSite g_mvMemFault{"MotionVectors::MemoryAccess"};

// ---------------------------------------------------------------------------
// HLSL Shader Sources
// ---------------------------------------------------------------------------

constexpr char kHlslFullscreenVs[] = R"(
float4 VS_Fullscreen(uint vid : SV_VertexID) : SV_Position {
    float2 uv = float2((vid << 1u) & 2u, vid & 2u);
    return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}
)";

constexpr char kHlslCameraMv[] = R"(
Texture2D<float> g_depthTex : register(t0);

cbuffer CamMvCB : register(b0) {
    float4 g_reprojX;
    float4 g_reprojY;
    float4 g_reprojZ;
    float4 g_reprojW;
    float4 g_reprojSkyX;
    float4 g_reprojSkyY;
    float4 g_reprojSkyZ;
    float4 g_reprojSkyW;
    uint2  g_frameDims;
    float2 g_rcpFrame;
    uint   g_flags;
    float3 g_pad;
};

float2 PS_CameraMotionVectors(float4 svPos : SV_Position) : SV_Target0 {
    float d = g_depthTex.Load(int3(int2(svPos.xy), 0));
    float2 uv = svPos.xy * g_rcpFrame;
    float3 p;
    if (asuint(d) >= 0x3F7FFFEFu) {
        p = uv.x * g_reprojSkyX.xyz + uv.y * g_reprojSkyY.xyz + d * g_reprojSkyZ.xyz + g_reprojSkyW.xyz;
    } else {
        p = uv.x * g_reprojX.xyz + uv.y * g_reprojY.xyz + d * g_reprojZ.xyz + g_reprojW.xyz;
    }
    if (abs(p.z) < 1e-7f) {
        return float2(0.0f, 0.0f);
    }
    float2 prevUv = p.xy / p.z;
    return prevUv - uv;
}
)";

constexpr char kHlslReactiveSnapshot[] = R"(
Texture2D<float4> g_hdrIn    : register(t0);
SamplerState      g_linClamp : register(s0);

cbuffer ReactiveCB : register(b0) {
    uint2  g_rDims;
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
};

float3 SanitizeHdrColor(float3 c) {
    // D3D11 max(NaN, 0) yields 0; min(+Inf, 65504) preserves overflowed HDR peaks as max FP16.
    return min(max(c, float3(0.0f, 0.0f, 0.0f)), float3(65504.0f, 65504.0f, 65504.0f));
}

float4 PS_ReactiveSnapshot(float4 svPos : SV_Position) : SV_Target0 {
    float3 hdr;
    if (g_isHalfRes != 0u) {
        float2 uv = svPos.xy * (2.0f * g_rcpFullFrame);
        hdr = SanitizeHdrColor(g_hdrIn.SampleLevel(g_linClamp, uv, 0.0f).rgb);
    } else {
        hdr = SanitizeHdrColor(g_hdrIn.Load(int3(int2(svPos.xy), 0)).rgb);
    }
    float peak = max(hdr.r, max(hdr.g, hdr.b));
    float3 tm = hdr / (1.0f + peak);
    return float4(tm, 0.0f);
}
)";

constexpr char kHlslReactive[] = R"(
Texture2D<float4> g_preTmIn  : register(t0);
Texture2D<float4> g_postHdr  : register(t1);
SamplerState      g_linClamp : register(s0);

cbuffer ReactiveCB : register(b0) {
    uint2  g_rDims;
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
};

struct ReactiveDiffSnapOut {
    float  reactive : SV_Target0;
    float4 postTm   : SV_Target1;
};

float3 SanitizeHdrColor(float3 c) {
    // D3D11 max(NaN, 0) yields 0; min(+Inf, 65504) preserves overflowed HDR peaks as max FP16.
    return min(max(c, float3(0.0f, 0.0f, 0.0f)), float3(65504.0f, 65504.0f, 65504.0f));
}

float ComputeReactiveSample(float2 svPosXY, out float3 outPostTm) {
    int2 xy = int2(svPosXY);
    float3 preTm = g_preTmIn.Load(int3(xy, 0)).rgb;
    float3 post;
    if (g_isHalfRes != 0u) {
        float2 uv = svPosXY * (2.0f * g_rcpFullFrame);
        post = SanitizeHdrColor(g_postHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb);
    } else {
        post = SanitizeHdrColor(g_postHdr.Load(int3(xy, 0)).rgb);
    }
    float3 postTm = post / (1.0f + max(post.r, max(post.g, post.b)));
    outPostTm = postTm;
    float3 diff = abs(postTm - preTm);
    float mag = max(diff.r, max(diff.g, diff.b)) + dot(diff, float3(0.299f, 0.587f, 0.114f)) * 0.5f;
    float r = saturate((mag - g_diffThreshold) * g_diffGain);
    return min(r, g_maxClamp);
}

float PS_ReactiveDiff(float4 svPos : SV_Position) : SV_Target0 {
    float3 postTm;
    return ComputeReactiveSample(svPos.xy, postTm);
}

ReactiveDiffSnapOut PS_ReactiveDiffAndSnap(float4 svPos : SV_Position) {
    float3 postTm;
    ReactiveDiffSnapOut o;
    o.reactive = ComputeReactiveSample(svPos.xy, postTm);
    o.postTm   = float4(postTm, 0.0f);
    return o;
}

float PS_ReactiveAccum(float4 svPos : SV_Position) : SV_Target0 {
    float3 postTm;
    float curR = ComputeReactiveSample(svPos.xy, postTm);
    if (curR <= 0.0f) {
        discard;
    }
    return curR;
}
)";

constexpr char kHlslEmitterStampVs[] = R"(
cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

#if EMITTER_MODE != 0
cbuffer EmitterWorldCB : register(b1) {
    row_major float4x4 g_currCrWorld;
};
#endif

struct VSIn {
#if EMITTER_MODE == 0
    float4 pos        : POSITION;
    float4 quadParams : TEXCOORD0;
#else
    float3 pos        : POSITION;
#if EMITTER_MODE == 1
    float4 instWorld0 : TEXCOORD1;
    float4 instWorld1 : TEXCOORD2;
    float4 instWorld2 : TEXCOORD3;
#endif
#endif
};

struct VSOut {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

#if EMITTER_MODE == 1
float3 Transform3x4(float3 p, float4 r0, float4 r1, float4 r2) {
    float4 v = float4(p, 1.0f);
    return float3(dot(v, r0), dot(v, r1), dot(v, r2));
}
#endif

VSOut VS_EmitterReactiveStamp(VSIn input) {
#if EMITTER_MODE == 0
    if (input.quadParams.x == 0.0f) {
        VSOut dead;
        dead.svPos  = float4(0.0f, 0.0f, 0.0f, 0.0f);
        dead.clipZW = float2(0.0f, 0.0f);
        return dead;
    }
    precise float3 crPos = input.pos.xyz - g_viewCurrCamPos.xyz;
#elif EMITTER_MODE == 1
    float3 instW = Transform3x4(input.pos, input.instWorld0, input.instWorld1, input.instWorld2);
    precise float3 crPos = mul(float4(instW, 1.0f), g_currCrWorld).xyz;
#else
    precise float3 crPos = mul(float4(input.pos, 1.0f), g_currCrWorld).xyz;
#endif
    VSOut o;
    o.svPos  = mul(float4(crPos, 1.0f), g_currCrViewProjJit);
    o.clipZW = o.svPos.zw;
    return o;
}
)";

constexpr char kHlslEmitterStampPsHalfRes[] = R"(
Texture2D<float> g_sceneDepth : register(t0);
SamplerState     g_linClamp   : register(s0);

cbuffer ReactiveCB : register(b0) {
    uint2  g_rDims;
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
};

struct PSIn {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

float PS_EmitterReactiveStampHalfRes(PSIn input) : SV_Target0 {
    float2 uv = (floor(input.svPos.xy) * 2.0f + 1.0f) * g_rcpFullFrame;
    float4 z4 = g_sceneDepth.GatherRed(g_linClamp, uv);
    float zUnb = (abs(input.clipZW.y) > 1e-6f) ? (input.clipZW.x / input.clipZW.y) : 2.0f;
    float dz   = abs(ddx(zUnb)) + abs(ddy(zUnb));
    float tol  = clamp(max(4.0e-6f, dz), 4.0e-6f, 3.0e-4f);
    bool4 hit  = (asuint(z4) < 0x3F7FFFEFu) && (abs(zUnb.xxxx - z4) <= tol.xxxx);
    if (!any(hit)) {
        discard;
    }
    return 1.0f;
}
)";

constexpr char kHlslEmitterStampPsRtv[] = R"(
Texture2D<float> g_sceneDepth : register(t0);

struct PSIn {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

float PS_EmitterReactiveStampRtv(PSIn input) : SV_Target0 {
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
    return 1.0f;
}
)";

constexpr char kHlslVelocityPs[] = R"(
#if DEPTH_SHELL
Texture2D<float> g_sceneDepth : register(t0);
#endif

struct PSIn {
    float4 svPos    : SV_Position;
    float4 currClip : TEXCOORD0;
    float4 prevClip : TEXCOORD1;
    float2 clipZW   : TEXCOORD2;
};

struct PSOut {
    float2 mv : SV_Target0;
#if TAG_DEBUG
    float tag : SV_Target1;
#endif
};

PSOut PS_VelocityOut(PSIn input) {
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
    if (abs(input.currClip.w) < 1e-6f || abs(input.prevClip.w) < 1e-6f) {
        discard;
    }
    float2 currNdc = input.currClip.xy / input.currClip.w;
    float2 prevNdc = input.prevClip.xy / input.prevClip.w;
    float2 currUv = float2(currNdc.x * 0.5f + 0.5f, 0.5f - currNdc.y * 0.5f);
    float2 prevUv = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);
    PSOut o;
    o.mv = prevUv - currUv;
#if TAG_DEBUG
    o.tag = 1.0f;
#endif
    return o;
}
)";

constexpr char kHlslCompositeVs[] = R"(
cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

cbuffer CompositeCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    row_major float4x4 g_chassisDelta;
    float4 g_deformScale;
    float4 g_deformOffset;
    float4 g_prevDeformScale;
    float4 g_prevDeformOffset;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    uint4  g_partVisLo;
    uint4  g_partVisHi;
    uint4  g_wheelMaskLo;
    uint4  g_wheelMaskHi;
    float4 g_currPartMats[192 * 3];
    float4 g_prevPartMats[192 * 3];
};

#if HAS_DEFORM
Texture3D<float4> g_deformTex     : register(t0);
Texture3D<float4> g_prevDeformTex : register(t1);
SamplerState      g_deformSamp    : register(s0);
#endif

struct VSIn {
    float3 pos : POSITION;
#if HAS_DEFORM
    float3 deformDelta : TEXCOORD2;
#endif
#if HAS_PARTS
#if BONE_IDX_FLOAT
    float4 partIdx : BLENDINDICES0;
#else
    uint4  partIdx : BLENDINDICES0;
#endif
#endif
#if HAS_INSTANCED
    float4 instWorld0 : TEXCOORD3;
    float4 instWorld1 : TEXCOORD4;
    float4 instWorld2 : TEXCOORD5;
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

struct VSOut {
    float4 svPos    : SV_Position;
    float4 currClip : TEXCOORD0;
    float4 prevClip : TEXCOORD1;
    float2 clipZW   : TEXCOORD2;
};

float3 Transform3x4(float3 p, float4 r0, float4 r1, float4 r2) {
    float4 v = float4(p, 1.0f);
    return float3(dot(v, r0), dot(v, r1), dot(v, r2));
}

bool IsCompositePartVisible(uint partIdx) {
    if (g_partVisHi.z == 0u || partIdx >= 192u) {
        return true;
    }
    uint wordIdx = partIdx >> 5u;
    uint bitIdx  = partIdx & 31u;
    uint word    = (wordIdx == 0u) ? g_partVisLo.x :
                   (wordIdx == 1u) ? g_partVisLo.y :
                   (wordIdx == 2u) ? g_partVisLo.z :
                   (wordIdx == 3u) ? g_partVisLo.w :
                   (wordIdx == 4u) ? g_partVisHi.x : g_partVisHi.y;
    return ((word >> bitIdx) & 1u) != 0u;
}

bool IsWheelPart(uint partIdx) {
    if (partIdx >= 192u) {
        return false;
    }
    uint wordIdx = partIdx >> 5u;
    uint bitIdx  = partIdx & 31u;
    uint word    = (wordIdx == 0u) ? g_wheelMaskLo.x :
                   (wordIdx == 1u) ? g_wheelMaskLo.y :
                   (wordIdx == 2u) ? g_wheelMaskLo.z :
                   (wordIdx == 3u) ? g_wheelMaskLo.w :
                   (wordIdx == 4u) ? g_wheelMaskHi.x : g_wheelMaskHi.y;
    return ((word >> bitIdx) & 1u) != 0u;
}

#if HAS_PROC_ANIM
float3 EvalProcBending(float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    float  windLen    = length(windDirT.xyz);
    float  bendWeight = saturate(windLen * 0.1f + color0.z);
    float  bendFactor = (bendWeight + animP.x) * windLen * animP.w;
    float  t          = (windLen + localPos.y) * bendFactor + 1.0f;
    t = t * t;
    t = t * t - t;

    float3 bentPos  = float3(windDirT.x * t + localPos.x, localPos.y, windDirT.z * t + localPos.z);
    float  origLen  = length(localPos);
    float3 baseBent = (dot(bentPos, bentPos) > 1e-12f) ? (normalize(bentPos) * origLen) : localPos;

    float  leafZ    = color0.y * 2.0f - 1.0f;
    float  posSum   = dot(localPos, float3(1.0f, 1.0f, 1.0f));
    float  dotBase  = dot(baseBent, (leafZ + posSum).xxx);
    float4 wavesIn  = float4(dotBase, dotBase, posSum, posSum) + windDirT.w;

    float4 waves    = frac(wavesIn * float4(1.975f, 0.793f, 0.375f, 0.193f)) * 2.0f - 1.0f;
    float  freqT    = (windLen * animP.y) * 0.25f;
    float4 tri      = frac(waves * freqT + 0.5f) * 2.0f - 1.0f;
    float4 a        = abs(tri);
    float4 ss       = a * a * (3.0f - 2.0f * a);

    float3 waveSum     = ss.yyw + ss.xxz;
    float3 detailScale = float3(normal.x * animP.w, normal.z * animP.w, (windLen * (color0.z * animP.z)) * 0.5f);
    float3 detailOff   = waveSum * detailScale;

    float3 combined = baseBent + (color0.x + color0.y) * detailOff;
    float  maskSum  = color0.x + color0.y + color0.z;
    return localPos + maskSum * (combined - localPos);
}

float3 EvalProcWindCloth(float3 localPos, float3 color0, float4 animP, float4 windDirT) {
    float  d   = dot(localPos, float3(0.5f, 0.5f, 0.5f));
    float4 w   = animP.xxyy * 0.5f + d;
    w = frac(w * float4(0.775f, 0.393f, 0.775f, 0.493f)) * 2.0f - 1.0f;
    w = frac(w * 2.0f + 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float3 off = (ss.yww + ss.xzz) * windDirT.xyz * animP.z * 4.0f;
    return localPos + off * color0.x;
}

float3 EvalProcAnimLocal(uint mode, float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    if (mode == 1u) {
        return EvalProcBending(localPos, normal, color0, animP, windDirT);
    }
    if (mode == 2u) {
        return EvalProcWindCloth(localPos, color0, animP, windDirT);
    }
    return localPos;
}

float3 EvalProcWiggleWorldDelta(float3 worldAbsPos, float3 worldNormal, float3 color0, float4 animP) {
    float  x   = dot(worldAbsPos, float3(1.5f, 1.5f, 1.5f)) + color0.y;
    float4 w   = animP.xyxy * 0.8f + x;
    w = frac(w * float4(0.775f, 0.775f, 0.393f, 0.493f));
    w = frac(w * 2.0f - 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float4 r   = ss * animP.zzww;
    float3 s   = r.zww + r.xyy;
    float3 nXZ = float3(worldNormal.x, 0.0f, worldNormal.z);
    return (s * nXZ) * color0.x;
}
#endif

VSOut VS_CompositeVelocity(VSIn input) {
#if HAS_PARTS
#if BONE_IDX_FLOAT
    uint partIndex = min((uint)(input.partIdx.x * g_deformOffset.w + 0.5f), 191u);
#else
    uint partIndex = min((uint)input.partIdx.x, 191u);
#endif
    if (g_wheelMaskHi.w == 0u && !IsCompositePartVisible(partIndex)) {
        VSOut hidden;
        hidden.svPos    = float4(0.0f, 0.0f, 0.0f, 0.0f);
        hidden.currClip = float4(0.0f, 0.0f, 0.0f, 0.0f);
        hidden.prevClip = float4(0.0f, 0.0f, 0.0f, 0.0f);
        hidden.clipZW   = float2(0.0f, 0.0f);
        return hidden;
    }
#endif

    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;
#if HAS_DEFORM
    if (g_deformScale.w > 0.5f) {
        float3 currUvw = input.pos * g_deformScale.xyz + g_deformOffset.xyz;
        float  currW   = g_deformTex.SampleLevel(g_deformSamp, currUvw, 0.0f).x;
        currLocal = input.pos + input.deformDelta * currW;
    }
    if (g_prevDeformScale.w > 0.5f) {
        float3 prevUvw = input.pos * g_prevDeformScale.xyz + g_prevDeformOffset.xyz;
        float  prevW   = g_prevDeformTex.SampleLevel(g_deformSamp, prevUvw, 0.0f).x;
        prevLocal = input.pos + input.deformDelta * prevW;
    }
#endif
#if HAS_PROC_ANIM
    uint procMode = g_partVisHi.w;
    currLocal = EvalProcAnimLocal(procMode, currLocal, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(procMode, prevLocal, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel;
    float3 prevWorldRel;
#if HAS_PARTS
    if (g_wheelMaskHi.w != 0u) {
        uint clampedPart = min(partIndex, min(g_wheelMaskHi.w - 1u, 191u));
        uint idx = clampedPart * 3u;
        currWorldRel = Transform3x4(currLocal, g_currPartMats[idx], g_currPartMats[idx + 1u], g_currPartMats[idx + 2u]);
        if (g_wheelMaskHi.z != 0u || IsWheelPart(clampedPart)) {
            prevWorldRel = mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz;
        } else {
            prevWorldRel = Transform3x4(prevLocal, g_prevPartMats[idx], g_prevPartMats[idx + 1u], g_prevPartMats[idx + 2u]);
        }
    } else
#endif
    {
#if HAS_INSTANCED
        float3 baseCurr = Transform3x4(currLocal, input.instWorld0, input.instWorld1, input.instWorld2);
        float3 basePrev = Transform3x4(prevLocal, input.instWorld0, input.instWorld1, input.instWorld2);
        currWorldRel = mul(float4(baseCurr, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = (g_wheelMaskHi.z != 0u)
            ? mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz
            : mul(float4(basePrev, 1.0f), g_prevCrWorld).xyz;
#else
        currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = (g_wheelMaskHi.z != 0u)
            ? mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz
            : mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
#endif
    }

#if HAS_PROC_ANIM
    if (g_partVisHi.w == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif

    precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
    precise float3 gbCrPos    = gbWorldPos - g_viewCurrCamPos.xyz;
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currClip = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit);
    o.prevClip = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit);
    o.clipZW   = o.svPos.zw;
    return o;
}
)";

constexpr char kHlslRigidVs[] = R"(
cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

cbuffer RigidCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    float4 g_currCamPos;
    float4 g_prevCamPos;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    uint   g_procAnimMode;
    uint3  g_pad;
};

struct VSIn {
    float3 pos : POSITION;
#if HAS_INSTANCED
    float4 instWorld0 : TEXCOORD1;
    float4 instWorld1 : TEXCOORD2;
    float4 instWorld2 : TEXCOORD3;
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

struct VSOut {
    float4 svPos    : SV_Position;
    float4 currClip : TEXCOORD0;
    float4 prevClip : TEXCOORD1;
    float2 clipZW   : TEXCOORD2;
};

float3 Transform3x4(float3 p, float4 r0, float4 r1, float4 r2) {
    float4 v = float4(p, 1.0f);
    return float3(dot(v, r0), dot(v, r1), dot(v, r2));
}

#if HAS_PROC_ANIM
float3 EvalProcBending(float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    float  windLen    = length(windDirT.xyz);
    float  bendWeight = saturate(windLen * 0.1f + color0.z);
    float  bendFactor = (bendWeight + animP.x) * windLen * animP.w;
    float  t          = (windLen + localPos.y) * bendFactor + 1.0f;
    t = t * t;
    t = t * t - t;

    float3 bentPos  = float3(windDirT.x * t + localPos.x, localPos.y, windDirT.z * t + localPos.z);
    float  origLen  = length(localPos);
    float3 baseBent = (dot(bentPos, bentPos) > 1e-12f) ? (normalize(bentPos) * origLen) : localPos;

    float  leafZ    = color0.y * 2.0f - 1.0f;
    float  posSum   = dot(localPos, float3(1.0f, 1.0f, 1.0f));
    float  dotBase  = dot(baseBent, (leafZ + posSum).xxx);
    float4 wavesIn  = float4(dotBase, dotBase, posSum, posSum) + windDirT.w;

    float4 waves    = frac(wavesIn * float4(1.975f, 0.793f, 0.375f, 0.193f)) * 2.0f - 1.0f;
    float  freqT    = (windLen * animP.y) * 0.25f;
    float4 tri      = frac(waves * freqT + 0.5f) * 2.0f - 1.0f;
    float4 a        = abs(tri);
    float4 ss       = a * a * (3.0f - 2.0f * a);

    float3 waveSum     = ss.yyw + ss.xxz;
    float3 detailScale = float3(normal.x * animP.w, normal.z * animP.w, (windLen * (color0.z * animP.z)) * 0.5f);
    float3 detailOff   = waveSum * detailScale;

    float3 combined = baseBent + (color0.x + color0.y) * detailOff;
    float  maskSum  = color0.x + color0.y + color0.z;
    return localPos + maskSum * (combined - localPos);
}

float3 EvalProcWindCloth(float3 localPos, float3 color0, float4 animP, float4 windDirT) {
    float  d   = dot(localPos, float3(0.5f, 0.5f, 0.5f));
    float4 w   = animP.xxyy * 0.5f + d;
    w = frac(w * float4(0.775f, 0.393f, 0.775f, 0.493f)) * 2.0f - 1.0f;
    w = frac(w * 2.0f + 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float3 off = (ss.yww + ss.xzz) * windDirT.xyz * animP.z * 4.0f;
    return localPos + off * color0.x;
}

float3 EvalProcAnimLocal(uint mode, float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    if (mode == 1u) {
        return EvalProcBending(localPos, normal, color0, animP, windDirT);
    }
    if (mode == 2u) {
        return EvalProcWindCloth(localPos, color0, animP, windDirT);
    }
    return localPos;
}

float3 EvalProcWiggleWorldDelta(float3 worldAbsPos, float3 worldNormal, float3 color0, float4 animP) {
    float  x   = dot(worldAbsPos, float3(1.5f, 1.5f, 1.5f)) + color0.y;
    float4 w   = animP.xyxy * 0.8f + x;
    w = frac(w * float4(0.775f, 0.775f, 0.393f, 0.493f));
    w = frac(w * 2.0f - 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float4 r   = ss * animP.zzww;
    float3 s   = r.zww + r.xyy;
    float3 nXZ = float3(worldNormal.x, 0.0f, worldNormal.z);
    return (s * nXZ) * color0.x;
}
#endif

VSOut VS_RigidVelocity(VSIn input) {
    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;
#if HAS_PROC_ANIM
    currLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel;
    float3 prevWorldRel;
#if HAS_INSTANCED
    float3 currW = Transform3x4(currLocal, input.instWorld0, input.instWorld1, input.instWorld2);
    float3 prevW = Transform3x4(prevLocal, input.instWorld0, input.instWorld1, input.instWorld2);
    currWorldRel = currW - g_currCamPos.xyz;
    prevWorldRel = prevW - g_prevCamPos.xyz;
#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 instN = float3(dot(input.normal, input.instWorld0.xyz), dot(input.normal, input.instWorld1.xyz), dot(input.normal, input.instWorld2.xyz));
        currWorldRel += EvalProcWiggleWorldDelta(currW, instN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevW, instN, input.color0.xyz, g_animParamsPrev);
    }
#endif
#else
    currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
    prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif
#endif
    precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
    precise float3 gbCrPos    = gbWorldPos - g_viewCurrCamPos.xyz;
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currClip = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit);
    o.prevClip = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit);
    o.clipZW   = o.svPos.zw;
    return o;
}
)";

constexpr char kHlslSkinnedVs[] = R"(
cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

cbuffer SkinnedCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    float4 g_currSvCamPos;
    float4 g_prevSvCamPos;
    uint   g_boneCount;
    float  g_boneIdxScale;
    uint   g_procAnimMode;
    uint   g_pad;
    float4 g_currBoneMats[256 * 3];
    float4 g_prevBoneMats[256 * 3];
};

struct VSIn {
    float3 pos : POSITION;
#if HAS_BONES
#if BONE_IDX_FLOAT
    float4 boneIdx0 : BLENDINDICES0;
#else
    uint4  boneIdx0 : BLENDINDICES0;
#endif
#if !SINGLE_BONE
    float4 boneWeight0 : BLENDWEIGHT0;
#endif
#if HAS_BONES8
#if BONE_IDX_FLOAT
    float4 boneIdx1 : BLENDINDICES1;
#else
    uint4  boneIdx1 : BLENDINDICES1;
#endif
    float4 boneWeight1 : BLENDWEIGHT1;
#endif
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

struct VSOut {
    float4 svPos    : SV_Position;
    float4 currClip : TEXCOORD0;
    float4 prevClip : TEXCOORD1;
    float2 clipZW   : TEXCOORD2;
};

float3 Transform3x4(float3 p, float4 r0, float4 r1, float4 r2) {
    float4 v = float4(p, 1.0f);
    return float3(dot(v, r0), dot(v, r1), dot(v, r2));
}

#if HAS_PROC_ANIM
float3 EvalProcBending(float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    float  windLen    = length(windDirT.xyz);
    float  bendWeight = saturate(windLen * 0.1f + color0.z);
    float  bendFactor = (bendWeight + animP.x) * windLen * animP.w;
    float  t          = (windLen + localPos.y) * bendFactor + 1.0f;
    t = t * t;
    t = t * t - t;

    float3 bentPos  = float3(windDirT.x * t + localPos.x, localPos.y, windDirT.z * t + localPos.z);
    float  origLen  = length(localPos);
    float3 baseBent = (dot(bentPos, bentPos) > 1e-12f) ? (normalize(bentPos) * origLen) : localPos;

    float  leafZ    = color0.y * 2.0f - 1.0f;
    float  posSum   = dot(localPos, float3(1.0f, 1.0f, 1.0f));
    float  dotBase  = dot(baseBent, (leafZ + posSum).xxx);
    float4 wavesIn  = float4(dotBase, dotBase, posSum, posSum) + windDirT.w;

    float4 waves    = frac(wavesIn * float4(1.975f, 0.793f, 0.375f, 0.193f)) * 2.0f - 1.0f;
    float  freqT    = (windLen * animP.y) * 0.25f;
    float4 tri      = frac(waves * freqT + 0.5f) * 2.0f - 1.0f;
    float4 a        = abs(tri);
    float4 ss       = a * a * (3.0f - 2.0f * a);

    float3 waveSum     = ss.yyw + ss.xxz;
    float3 detailScale = float3(normal.x * animP.w, normal.z * animP.w, (windLen * (color0.z * animP.z)) * 0.5f);
    float3 detailOff   = waveSum * detailScale;

    float3 combined = baseBent + (color0.x + color0.y) * detailOff;
    float  maskSum  = color0.x + color0.y + color0.z;
    return localPos + maskSum * (combined - localPos);
}

float3 EvalProcWindCloth(float3 localPos, float3 color0, float4 animP, float4 windDirT) {
    float  d   = dot(localPos, float3(0.5f, 0.5f, 0.5f));
    float4 w   = animP.xxyy * 0.5f + d;
    w = frac(w * float4(0.775f, 0.393f, 0.775f, 0.493f)) * 2.0f - 1.0f;
    w = frac(w * 2.0f + 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float3 off = (ss.yww + ss.xzz) * windDirT.xyz * animP.z * 4.0f;
    return localPos + off * color0.x;
}

float3 EvalProcAnimLocal(uint mode, float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    if (mode == 1u) {
        return EvalProcBending(localPos, normal, color0, animP, windDirT);
    }
    if (mode == 2u) {
        return EvalProcWindCloth(localPos, color0, animP, windDirT);
    }
    return localPos;
}

float3 EvalProcWiggleWorldDelta(float3 worldAbsPos, float3 worldNormal, float3 color0, float4 animP) {
    float  x   = dot(worldAbsPos, float3(1.5f, 1.5f, 1.5f)) + color0.y;
    float4 w   = animP.xyxy * 0.8f + x;
    w = frac(w * float4(0.775f, 0.775f, 0.393f, 0.493f));
    w = frac(w * 2.0f - 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float4 r   = ss * animP.zzww;
    float3 s   = r.zww + r.xyy;
    float3 nXZ = float3(worldNormal.x, 0.0f, worldNormal.z);
    return (s * nXZ) * color0.x;
}
#endif

VSOut VS_SkinnedVelocity(VSIn input) {
    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;

#if HAS_PROC_ANIM
    currLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel = float3(0.0f, 0.0f, 0.0f);
    float3 prevWorldRel = float3(0.0f, 0.0f, 0.0f);
    bool   usedBones    = false;

#if HAS_BONES
    if (g_boneCount > 0u) {
        uint maxBoneIdx = g_boneCount - 1u;
#if SINGLE_BONE
#if BONE_IDX_FLOAT
        uint idx0 = min((uint)(input.boneIdx0.x * g_boneIdxScale + 0.5f), maxBoneIdx) * 3u;
#else
        uint idx0 = min((uint)input.boneIdx0.x, maxBoneIdx) * 3u;
#endif
        precise float3 currOrig = Transform3x4(currLocal, g_currBoneMats[idx0], g_currBoneMats[idx0 + 1u], g_currBoneMats[idx0 + 2u]);
        precise float3 prevOrig = Transform3x4(prevLocal, g_prevBoneMats[idx0], g_prevBoneMats[idx0 + 1u], g_prevBoneMats[idx0 + 2u]);
        precise float3 currCr   = currOrig - g_currSvCamPos.xyz;
        currWorldRel = currCr;
        prevWorldRel = prevOrig - g_prevSvCamPos.xyz;
        usedBones    = true;
#else
        // Match the native G-Buffer skinned vertex shader order (z, w, y, x) with mad()
        // accumulation and subtract the offset camera position afterward so bone matrices
        // stay in origin-relative space without world-space FP32 quantization.
        float wSum = dot(input.boneWeight0, float4(1.0f, 1.0f, 1.0f, 1.0f));
#if BONE_IDX_FLOAT
        uint4 bIdx0 = min((uint4)(input.boneIdx0.zwyx * g_boneIdxScale + 0.5f), maxBoneIdx.xxxx) * 3u;
#else
        uint4 bIdx0 = min((uint4)input.boneIdx0.zwyx, maxBoneIdx.xxxx) * 3u;
#endif
        float3 currOrig = input.boneWeight0.z * Transform3x4(currLocal, g_currBoneMats[bIdx0.x], g_currBoneMats[bIdx0.x + 1u], g_currBoneMats[bIdx0.x + 2u]);
        currOrig = mad(input.boneWeight0.w, Transform3x4(currLocal, g_currBoneMats[bIdx0.y], g_currBoneMats[bIdx0.y + 1u], g_currBoneMats[bIdx0.y + 2u]), currOrig);
        currOrig = mad(input.boneWeight0.y, Transform3x4(currLocal, g_currBoneMats[bIdx0.z], g_currBoneMats[bIdx0.z + 1u], g_currBoneMats[bIdx0.z + 2u]), currOrig);
        currOrig = mad(input.boneWeight0.x, Transform3x4(currLocal, g_currBoneMats[bIdx0.w], g_currBoneMats[bIdx0.w + 1u], g_currBoneMats[bIdx0.w + 2u]), currOrig);

        float3 prevOrig = input.boneWeight0.z * Transform3x4(prevLocal, g_prevBoneMats[bIdx0.x], g_prevBoneMats[bIdx0.x + 1u], g_prevBoneMats[bIdx0.x + 2u]);
        prevOrig = mad(input.boneWeight0.w, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.y], g_prevBoneMats[bIdx0.y + 1u], g_prevBoneMats[bIdx0.y + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight0.y, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.z], g_prevBoneMats[bIdx0.z + 1u], g_prevBoneMats[bIdx0.z + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight0.x, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.w], g_prevBoneMats[bIdx0.w + 1u], g_prevBoneMats[bIdx0.w + 2u]), prevOrig);
#if HAS_BONES8
        wSum += dot(input.boneWeight1, float4(1.0f, 1.0f, 1.0f, 1.0f));
#if BONE_IDX_FLOAT
        uint4 bIdx1 = min((uint4)(input.boneIdx1.zwyx * g_boneIdxScale + 0.5f), maxBoneIdx.xxxx) * 3u;
#else
        uint4 bIdx1 = min((uint4)input.boneIdx1.zwyx, maxBoneIdx.xxxx) * 3u;
#endif
        currOrig = mad(input.boneWeight1.z, Transform3x4(currLocal, g_currBoneMats[bIdx1.x], g_currBoneMats[bIdx1.x + 1u], g_currBoneMats[bIdx1.x + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.w, Transform3x4(currLocal, g_currBoneMats[bIdx1.y], g_currBoneMats[bIdx1.y + 1u], g_currBoneMats[bIdx1.y + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.y, Transform3x4(currLocal, g_currBoneMats[bIdx1.z], g_currBoneMats[bIdx1.z + 1u], g_currBoneMats[bIdx1.z + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.x, Transform3x4(currLocal, g_currBoneMats[bIdx1.w], g_currBoneMats[bIdx1.w + 1u], g_currBoneMats[bIdx1.w + 2u]), currOrig);

        prevOrig = mad(input.boneWeight1.z, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.x], g_prevBoneMats[bIdx1.x + 1u], g_prevBoneMats[bIdx1.x + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.w, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.y], g_prevBoneMats[bIdx1.y + 1u], g_prevBoneMats[bIdx1.y + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.y, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.z], g_prevBoneMats[bIdx1.z + 1u], g_prevBoneMats[bIdx1.z + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.x, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.w], g_prevBoneMats[bIdx1.w + 1u], g_prevBoneMats[bIdx1.w + 2u]), prevOrig);
#endif
        if (wSum >= 1e-4f) {
            precise float3 currCr = currOrig - g_currSvCamPos.xyz;
            currWorldRel = currCr;
            prevWorldRel = prevOrig - g_prevSvCamPos.xyz;
            usedBones    = true;
        } else {
            currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
            prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
        }
#endif
    } else
#endif
    {
        currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
    }

#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif

    precise float3 gbCrPos;
    if (usedBones) {
        gbCrPos = currWorldRel;
    } else {
        precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
        gbCrPos = gbWorldPos - g_viewCurrCamPos.xyz;
    }
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currClip = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit);
    o.prevClip = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit);
    o.clipZW   = o.svPos.zw;
    return o;
}
)";

// ---------------------------------------------------------------------------
// Constant Buffer Structures
// ---------------------------------------------------------------------------

struct alignas(16) CamMvCB {
    float    reprojX[4]{};
    float    reprojY[4]{};
    float    reprojZ[4]{};
    float    reprojW[4]{};
    float    reprojSkyX[4]{};
    float    reprojSkyY[4]{};
    float    reprojSkyZ[4]{};
    float    reprojSkyW[4]{};
    uint32_t frameDims[2]{};
    float    rcpFrame[2]{};
    uint32_t flags = 0u;
    float    pad[3]{};
};

struct alignas(16) ReactiveCB {
    uint32_t rDims[2]{};
    float    rcpFullFrame[2]{};
    float    diffGain      = 4.0f;
    float    diffThreshold = 0.02f;
    float    maxClamp      = 1.0f;
    uint32_t isHalfRes     = 0u;
};

struct alignas(16) EmitterWorldCB {
    float currCrWorld[4][4]{};
};

struct ViewCB {
    float currCrViewProjJit[4][4]{};
    float currCrViewProjUnjit[4][4]{};
    float prevCrViewProjUnjit[4][4]{};
    float currCamPos[4]{};
    float prevCamPos[4]{};
};
static_assert(sizeof(ViewCB) % 16 == 0, "ViewCB must be 16-byte aligned in size");

struct alignas(16) CompositeCB {
    float    currCrWorld[4][4]{};
    float    prevCrWorld[4][4]{};
    float    chassisDelta[4][4]{};
    float    deformScale[4]{};
    float    deformOffset[4]{};
    float    prevDeformScale[4]{};
    float    prevDeformOffset[4]{};
    float    windParamsCurr[4]{};
    float    windParamsPrev[4]{};
    float    animParamsCurr[4]{};
    float    animParamsPrev[4]{};
    uint32_t partVisMask[8]{};
    uint32_t wheelPartMask[6]{};
    uint32_t isWheelSubset      = 0u;
    uint32_t usePartTransforms  = 0u;
    float    currPartMats[kMaxCompositeParts * 3][4]{};
    float    prevPartMats[kMaxCompositeParts * 3][4]{};
};
static_assert(offsetof(CompositeCB, currPartMats) == 384u, "CompositeCB currPartMats offset mismatch");
static_assert(sizeof(CompositeCB) % 16 == 0, "CompositeCB must be 16-byte aligned in size");

struct alignas(16) RigidCB {
    float    currCrWorld[4][4]{};
    float    prevCrWorld[4][4]{};
    float    currCamPos[4]{};
    float    prevCamPos[4]{};
    float    windParamsCurr[4]{};
    float    windParamsPrev[4]{};
    float    animParamsCurr[4]{};
    float    animParamsPrev[4]{};
    uint32_t procAnimMode = 0u;
    uint32_t pad[3]{};
};

struct alignas(16) SkinnedCB {
    float    currCrWorld[4][4]{};
    float    prevCrWorld[4][4]{};
    float    windParamsCurr[4]{};
    float    windParamsPrev[4]{};
    float    animParamsCurr[4]{};
    float    animParamsPrev[4]{};
    float    currSvCamPos[4]{};
    float    prevSvCamPos[4]{};
    uint32_t boneCount     = 0u;
    float    boneIdxScale  = 1.0f;
    uint32_t procAnimMode  = 0u;
    uint32_t pad           = 0u;
    float    currBoneMats[kMaxSkinnedBones * 3][4]{};
    float    prevBoneMats[kMaxSkinnedBones * 3][4]{};
};
static_assert(offsetof(SkinnedCB, currBoneMats) == 240u, "SkinnedCB currBoneMats offset mismatch");
static_assert(sizeof(SkinnedCB) % 16 == 0, "SkinnedCB must be 16-byte aligned in size");

// ---------------------------------------------------------------------------
// GeometryDeclaration & DXGI Format Lookup
// ---------------------------------------------------------------------------

struct GeometryElementDesc {
    uint8_t usage;
    uint8_t format;
    uint8_t offset;
    uint8_t stream;
};

struct GeometryStreamDesc {
    uint8_t stride;
    uint8_t classification;
};

struct GeometryDeclarationDesc {
    GeometryElementDesc elements[16];
    GeometryStreamDesc  streams[4];
    uint8_t             elementCount;
    uint8_t             streamCount;
    uint8_t             pad[2];
};
static_assert(sizeof(GeometryDeclarationDesc) == 0x4C, "Unexpected GeometryDeclarationDesc size");

DXGI_FORMAT MapVertexElementFormatToDxgi(uint8_t fmt) noexcept {
    // Shipped mesh vertex declarations encode 3-component half/short attributes
    // (such as Half3 position packed ahead of Half binormal sign at +6) that D3D11
    // has no 3-component format for; precompiled surface layouts bind the 4-component
    // DXGI format and consume .xyz in the vertex shader.
    switch (fmt) {
    case 1:  return DXGI_FORMAT_R32_FLOAT;
    case 2:  return DXGI_FORMAT_R32G32_FLOAT;
    case 3:  return DXGI_FORMAT_R32G32B32_FLOAT;
    case 4:  return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 5:  return DXGI_FORMAT_R16_FLOAT;
    case 6:  return DXGI_FORMAT_R16G16_FLOAT;
    case 7:  return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 8:  return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 10: return DXGI_FORMAT_R8G8B8A8_SINT;
    case 11: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case 12: return DXGI_FORMAT_R8G8B8A8_UINT;
    case 13: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 14: return DXGI_FORMAT_R16_SINT;
    case 15: return DXGI_FORMAT_R16G16_SINT;
    case 16: return DXGI_FORMAT_R16G16B16A16_SINT;
    case 17: return DXGI_FORMAT_R16G16B16A16_SINT;
    case 18: return DXGI_FORMAT_R16_SNORM;
    case 19: return DXGI_FORMAT_R16G16_SNORM;
    case 20: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case 21: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case 22: return DXGI_FORMAT_R16G16_UINT;
    case 23: return DXGI_FORMAT_R16G16B16A16_UINT;
    case 24: return DXGI_FORMAT_R16G16_UNORM;
    case 25: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case 26: return DXGI_FORMAT_R32_SINT;
    case 27: return DXGI_FORMAT_R32G32_SINT;
    case 28: return DXGI_FORMAT_R32G32B32A32_SINT;
    case 32: return DXGI_FORMAT_R32_UINT;
    case 33: return DXGI_FORMAT_R32G32_UINT;
    case 34: return DXGI_FORMAT_R32G32B32A32_UINT;
    case 48: return DXGI_FORMAT_R10G10B10A2_UINT;
    case 49: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 50: return DXGI_FORMAT_R8_UNORM;
    case 51: return DXGI_FORMAT_R32G32B32_SINT;
    case 52: return DXGI_FORMAT_R32G32B32_UINT;
    default: return DXGI_FORMAT_R32_FLOAT;
    }
}

bool IsFloatOrUnormDxgiFormat(DXGI_FORMAT fmt, float& outUnormScale) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8_UNORM:
        outUnormScale = 255.0f;
        return true;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        outUnormScale = 65535.0f;
        return true;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16_FLOAT:
        outUnormScale = 1.0f;
        return true;
    default:
        outUnormScale = 1.0f;
        return false;
    }
}

D3D11_PRIMITIVE_TOPOLOGY MapPrimitiveTypeToTopology(uint8_t primType) noexcept {
    switch (primType) {
    case 0:  return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
    case 1:  return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
    case 2:  return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case 5:  return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    default: return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}

UINT ComputeIndexCountFromPrimitives(uint8_t primType, uint32_t primCount) noexcept {
    switch (primType) {
    case 0:  return primCount;
    case 1:  return primCount * 2u;
    case 2:  return primCount + 1u;
    case 5:  return primCount + 2u;
    default: return primCount * 3u;
    }
}

// ---------------------------------------------------------------------------
// Math Helpers
// ---------------------------------------------------------------------------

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

void MakeCameraRelative4x4(const float world[16], const double camPos[3], float outCr[4][4]) noexcept {
    for (int r = 0; r < 3; ++r) {
        outCr[r][0] = world[r * 4 + 0];
        outCr[r][1] = world[r * 4 + 1];
        outCr[r][2] = world[r * 4 + 2];
        outCr[r][3] = 0.0f;
    }
    outCr[3][0] = static_cast<float>(static_cast<double>(world[12]) - camPos[0]);
    outCr[3][1] = static_cast<float>(static_cast<double>(world[13]) - camPos[1]);
    outCr[3][2] = static_cast<float>(static_cast<double>(world[14]) - camPos[2]);
    outCr[3][3] = 1.0f;
}

bool Matrices4x4LinearNearlyEqual(const float a[16], const float b[16]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (std::fabs(a[r * 4 + c] - b[r * 4 + c]) > kTransformEpsilon) {
                return false;
            }
        }
    }
    return true;
}

void MakeCameraRelative3x4(
    const float* srcMatrices,
    uint32_t     count,
    const double camPos[3],
    float        dstMatrices[][4]) noexcept {
    for (uint32_t i = 0u; i < count; ++i) {
        const float* s = srcMatrices + i * 12u;
        float* d0 = dstMatrices[i * 3u + 0u];
        float* d1 = dstMatrices[i * 3u + 1u];
        float* d2 = dstMatrices[i * 3u + 2u];
        d0[0] = s[0]; d0[1] = s[1]; d0[2] = s[2]; d0[3] = static_cast<float>(static_cast<double>(s[3])  - camPos[0]);
        d1[0] = s[4]; d1[1] = s[5]; d1[2] = s[6]; d1[3] = static_cast<float>(static_cast<double>(s[7])  - camPos[1]);
        d2[0] = s[8]; d2[1] = s[9]; d2[2] = s[10];d2[3] = static_cast<float>(static_cast<double>(s[11]) - camPos[2]);
    }
}

bool MatricesNearlyEqual(const float* a, const float* b, size_t floatCount) noexcept {
    for (size_t i = 0u; i < floatCount; ++i) {
        if (std::fabs(a[i] - b[i]) > kTransformEpsilon) {
            return false;
        }
    }
    return true;
}

uint64_t HashCombine64(uint64_t h, uint64_t v) noexcept {
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h;
}

// ---------------------------------------------------------------------------
// Capture & Context Structures
// ---------------------------------------------------------------------------

enum class DrawTier : uint8_t {
    Rigid     = 0,
    Composite = 1,
    Skinned   = 2,
};

struct CapturedSubset {
    ID3D11Buffer* vb0            = nullptr;
    ID3D11Buffer* vb1            = nullptr;
    ID3D11Buffer* ib             = nullptr;
    DXGI_FORMAT   ibFormat       = DXGI_FORMAT_R16_UINT;
    uint32_t      vb0Offset      = 0u;
    uint32_t      vb1Offset      = 0u;
    uint32_t      primCount      = 0u;
    uint32_t      startIndex     = 0u;
    uint8_t       primType       = 3u;
    uint8_t       streamCount    = 1u;
    bool          isWheelSubset  = false;
    bool          isAlphaTested  = true;
    uint8_t       subsetBoneCnt  = 0u;
    std::vector<uint16_t> bonePalette;
    GeometryDeclarationDesc geomDecl{};
    uint64_t      declHash       = 0ULL;
};

struct CapturedDraw {
    DrawTier tier               = DrawTier::Rigid;
    uint8_t  keySource          = 0u; // 0=fallback, 1=vehEnt, 2=vehSnap, 3=veg, 4=debris, 5=cull, 6=skinnedPose
    uint64_t stableKey          = 0ULL;
    uintptr_t worldTransformPtr = 0u;
    uintptr_t partTransformsPtr = 0u;
    float    worldTransform[16]{};
    bool     hasWorldTransform  = false;
    bool     usePartTransforms  = false;
    uint32_t partCount          = 0u;
    uint64_t partVisMask[3]{};
    uint64_t wheelPartMask[3]{};
    std::vector<float> partTransforms;
    bool     deformEnable       = false;
    ID3D11ShaderResourceView* deformSrv1 = nullptr;
    ID3D11ShaderResourceView* deformSrv2 = nullptr;
    float    deformScale[4]{};
    float    deformOffset[4]{};
    bool     hasChassis         = false;
    float    currChassis[16]{};
    uint32_t boneCount          = 0u;
    std::vector<float> currBones;
    bool     hasPrevBones       = false;
    std::vector<float> prevBones;
    bool     hasOriginOffset    = false;
    float    originOffset[3]{};
    uint8_t  wiggleMode         = 0u;
    float    windParams[4]{};
    float    animParams[4]{};
    std::vector<CapturedSubset> subsets;
};

struct VehicleRenderContext {
    uint64_t stableKey       = 0ULL;
    bool     hasStableEntity = false;
    bool     deformEnable    = false;
    uintptr_t deformTex1     = 0u;
    uintptr_t deformTex2     = 0u;
    float    deformScale[4]{};
    float    deformOffset[4]{};
    float    currChassis[16]{};
};

struct CullKeyEntry {
    uint64_t stableKey = 0ULL;
};

struct CullVegInfo {
    uint64_t stableKey     = 0ULL;
    uint8_t  wiggleMode    = 0u;
    float    animParams[4]{};
    float    windParams[4]{};
};

struct SkinnedPoseContext {
    uint64_t stableKey       = 0ULL;
    bool     hasOriginOffset = false;
    float    originOffset[3]{};
};

struct CapturedEmitterDraw {
    ID3D11Buffer* vb0               = nullptr;
    ID3D11Buffer* vb1               = nullptr;
    ID3D11Buffer* ib                = nullptr;
    DXGI_FORMAT   ibFormat          = DXGI_FORMAT_R16_UINT;
    uint32_t      vb0Offset         = 0u;
    uint32_t      vb1Offset         = 0u;
    uint32_t      primCount         = 0u;
    uint32_t      startIndex        = 0u;
    uint16_t      instanceCount     = 1u;
    uint8_t       primType          = 3u;
    uint8_t       streamCount       = 1u;
    bool          isQuad            = false;
    bool          hasWorldTransform = false;
    float         worldTransform[16]{};
    GeometryDeclarationDesc geomDecl{};
    uint64_t      declHash          = 0ULL;
};

void ReleaseCapturedDrawResources(CapturedDraw& draw) noexcept;
void ReleaseCapturedEmitterDrawResources(CapturedEmitterDraw& draw) noexcept;

struct FinishedDrawListData {
    uint64_t                         epoch = 0ULL;
    std::atomic<bool>                consumed{false};
    std::vector<CapturedDraw>        draws;
    std::vector<CapturedEmitterDraw> emitterDraws;

    ~FinishedDrawListData() noexcept {
        for (CapturedDraw& d : draws) {
            ReleaseCapturedDrawResources(d);
        }
        for (CapturedEmitterDraw& e : emitterDraws) {
            ReleaseCapturedEmitterDrawResources(e);
        }
    }
};

// Lock-free epoch-tagged open-addressed prim -> entity lookup table (1 MiB static BSS).
struct PrimEntitySlot {
    std::atomic<uint64_t>  tagAndKey{0ULL};
    std::atomic<uintptr_t> entity{0u};
};
static_assert(sizeof(PrimEntitySlot) == 16, "PrimEntitySlot must be 16 bytes");

struct PrimEntityTable {
    static constexpr uint32_t kSize       = 65536u;
    static constexpr uint32_t kMask       = kSize - 1u;
    static constexpr uint32_t kMaxProbe   = 64u;
    static constexpr uint64_t kPtr48Mask  = 0x0000FFFFFFFFFFFFULL;
    static constexpr uint64_t kReserveKey = 1ULL;

    std::atomic<uint16_t> epoch{1u};
    PrimEntitySlot        slots[kSize]{};

    static uint32_t HashKey(uint64_t key) noexcept {
        return static_cast<uint32_t>(((key >> 4u) * 0x9E3779B97F4A7C15ULL) >> 48u) & kMask;
    }

    void Clear() noexcept {
        uint16_t next = static_cast<uint16_t>(epoch.load(std::memory_order_relaxed) + 1u);
        if (next == 0u) {
            for (uint32_t i = 0u; i < kSize; ++i) {
                slots[i].tagAndKey.store(0ULL, std::memory_order_relaxed);
                slots[i].entity.store(0u, std::memory_order_relaxed);
            }
            next = 1u;
        }
        epoch.store(next, std::memory_order_release);
    }

    void Insert(uintptr_t prim, uintptr_t entPtr) noexcept {
        const uint64_t key = static_cast<uint64_t>(prim) & kPtr48Mask;
        if (key <= kReserveKey || entPtr == 0u) {
            return;
        }
        const uint64_t ep       = static_cast<uint64_t>(epoch.load(std::memory_order_acquire));
        const uint64_t epPrefix = ep << 48u;
        const uint64_t desired  = epPrefix | key;
        const uint64_t reserved = epPrefix | kReserveKey;
        const uint32_t start    = HashKey(key);

        for (uint32_t p = 0u; p < kMaxProbe; ++p) {
            PrimEntitySlot& slot = slots[(start + p) & kMask];
            uint64_t cur = slot.tagAndKey.load(std::memory_order_acquire);
            if (cur == desired) {
                slot.entity.store(entPtr, std::memory_order_release);
                return;
            }
            if ((cur >> 48u) != ep) {
                if (slot.tagAndKey.compare_exchange_strong(
                        cur, reserved, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    slot.entity.store(entPtr, std::memory_order_release);
                    slot.tagAndKey.store(desired, std::memory_order_release);
                    return;
                }
                if (cur == desired) {
                    slot.entity.store(entPtr, std::memory_order_release);
                    return;
                }
            }
        }
    }

    uintptr_t Lookup(uintptr_t prim) const noexcept {
        const uint64_t key = static_cast<uint64_t>(prim) & kPtr48Mask;
        if (key <= kReserveKey) {
            return 0u;
        }
        const uint64_t ep      = static_cast<uint64_t>(epoch.load(std::memory_order_acquire));
        const uint64_t desired = (ep << 48u) | key;
        const uint32_t start   = HashKey(key);

        for (uint32_t p = 0u; p < kMaxProbe; ++p) {
            const PrimEntitySlot& slot = slots[(start + p) & kMask];
            const uint64_t cur = slot.tagAndKey.load(std::memory_order_acquire);
            if (cur == desired) {
                return slot.entity.load(std::memory_order_acquire);
            }
            if ((cur >> 48u) != ep) {
                return 0u;
            }
        }
        return 0u;
    }
};

// Priority-ordered epoch-cleared dynamic transform/part pointer table (512 KiB static BSS).
// Priority: 1 = Vehicle < 2 = SkinnedPose < 3 = Vegetation < 4 = Debris (partPtr only) < 5 = CullKey.
enum : uint8_t {
    kDynPtrKindNone    = 0u,
    kDynPtrKindVehicle = 1u,
    kDynPtrKindSkinned = 2u,
    kDynPtrKindVeg     = 3u,
    kDynPtrKindDebris  = 4u,
    kDynPtrKindCullKey = 5u,
};

struct DynamicPtrSlot {
    uintptr_t ptr        = 0u;
    uint32_t  epoch      = 0u;
    uint32_t  kindAndIdx = 0u;
};

struct DynamicPtrTable {
    static constexpr uint32_t kSize     = 32768u;
    static constexpr uint32_t kMask     = kSize - 1u;
    static constexpr uint32_t kMaxProbe = 64u;
    static constexpr uint32_t kIdxMask  = 0x1FFFFFFFu;

    SRWLOCK                           lock = SRWLOCK_INIT;
    uint32_t                          epoch = 1u;
    DynamicPtrSlot                    slots[kSize]{};
    std::vector<VehicleRenderContext> vehiclePool;
    std::vector<SkinnedPoseContext>   skinnedPool;
    std::vector<CullVegInfo>          vegPool;
    std::vector<uint64_t>             keyPool;

    static uint32_t HashPtr(uintptr_t ptr) noexcept {
        return static_cast<uint32_t>(((static_cast<uint64_t>(ptr) >> 4u) * 0x9E3779B97F4A7C15ULL) >> 49u) & kMask;
    }

    void ClearLocked() noexcept {
        ++epoch;
        if (epoch == 0u) {
            std::memset(slots, 0, sizeof(slots));
            epoch = 1u;
        }
        vehiclePool.clear();
        skinnedPool.clear();
        vegPool.clear();
        keyPool.clear();
    }

    void InsertIndexLocked(uintptr_t ptr, uint8_t kind, uint32_t payloadIdx) noexcept {
        if (ptr == 0u || kind == kDynPtrKindNone || payloadIdx > kIdxMask) {
            return;
        }
        const uint32_t start   = HashPtr(ptr);
        const uint32_t encoded = (static_cast<uint32_t>(kind) << 29u) | payloadIdx;
        for (uint32_t p = 0u; p < kMaxProbe; ++p) {
            DynamicPtrSlot& slot = slots[(start + p) & kMask];
            if (slot.epoch != epoch) {
                slot.ptr        = ptr;
                slot.epoch      = epoch;
                slot.kindAndIdx = encoded;
                return;
            }
            if (slot.ptr == ptr) {
                const uint8_t existingKind = static_cast<uint8_t>(slot.kindAndIdx >> 29u);
                if (kind <= existingKind) {
                    slot.kindAndIdx = encoded;
                }
                return;
            }
        }
    }

    bool FindLocked(uintptr_t ptr, uint8_t& outKind, uint32_t& outIdx) const noexcept {
        if (ptr == 0u) {
            return false;
        }
        const uint32_t start = HashPtr(ptr);
        for (uint32_t p = 0u; p < kMaxProbe; ++p) {
            const DynamicPtrSlot& slot = slots[(start + p) & kMask];
            if (slot.epoch != epoch) {
                return false;
            }
            if (slot.ptr == ptr) {
                outKind = static_cast<uint8_t>(slot.kindAndIdx >> 29u);
                outIdx  = slot.kindAndIdx & kIdxMask;
                return true;
            }
        }
        return false;
    }
};

struct TimestampedViewDrawLists {
    uint64_t               epoch = 0ULL;
    std::vector<uintptr_t> lists;
};

struct DrawCaptureRegistry {
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<uintptr_t, std::shared_ptr<FinishedDrawListData>> finishedDrawLists;
    std::unordered_map<uintptr_t, TimestampedViewDrawLists>              activeViewDrawLists;
};

struct ActiveProcAnim {
    uintptr_t drawListAddr = 0u;
    uint32_t  stackDepth   = 0u;
    uint8_t   mode         = 0u; // 0=none, 1=bending, 2=windcloth, 3=wiggleTree
    float     animParams[4]{};
    float     animDir[4]{};
};

struct OpenDrawListSlot {
    uintptr_t                        dlAddr      = 0u;
    bool                             active      = false;
    uint8_t                          emitterKind = 0u;
    std::vector<CapturedDraw>        draws;
    std::vector<CapturedEmitterDraw> emitterDraws;
};

struct ThreadCaptureState {
    static constexpr size_t kInlineOpenSlots = 8u;

    bool                          inMeshBatcherFlush = false;
    uint32_t                      openEmitterCount   = 0u;
    ActiveProcAnim                activeProcAnim{};
    OpenDrawListSlot              inlineSlots[kInlineOpenSlots]{};
    std::vector<OpenDrawListSlot> overflowSlots;

    OpenDrawListSlot* FindOpenSlot(uintptr_t dlAddr) noexcept {
        for (size_t i = 0u; i < kInlineOpenSlots; ++i) {
            if (inlineSlots[i].active && inlineSlots[i].dlAddr == dlAddr) {
                return &inlineSlots[i];
            }
        }
        for (OpenDrawListSlot& s : overflowSlots) {
            if (s.active && s.dlAddr == dlAddr) {
                return &s;
            }
        }
        return nullptr;
    }

    OpenDrawListSlot* FindOrAllocOpenSlot(uintptr_t dlAddr) noexcept {
        OpenDrawListSlot* freeSlot = nullptr;
        for (size_t i = 0u; i < kInlineOpenSlots; ++i) {
            if (inlineSlots[i].active) {
                if (inlineSlots[i].dlAddr == dlAddr) {
                    return &inlineSlots[i];
                }
            } else if (freeSlot == nullptr) {
                freeSlot = &inlineSlots[i];
            }
        }
        for (OpenDrawListSlot& s : overflowSlots) {
            if (s.active) {
                if (s.dlAddr == dlAddr) {
                    return &s;
                }
            } else if (freeSlot == nullptr) {
                freeSlot = &s;
            }
        }
        if (freeSlot != nullptr) {
            freeSlot->dlAddr = dlAddr;
            freeSlot->active = true;
            return freeSlot;
        }
        overflowSlots.emplace_back();
        OpenDrawListSlot& added = overflowSlots.back();
        added.dlAddr = dlAddr;
        added.active = true;
        return &added;
    }
};

struct PrevTransformEntry {
    uint32_t                  lastSeenFrame = 0u;
    float                     worldTransform[16]{};
    float                     chassisTransform[16]{};
    bool                      hasChassis = false;
    std::vector<float>        packedMats;
    ID3D11ShaderResourceView* prevDeformSrv = nullptr;
    float                     prevDeformScale[4]{};
    float                     prevDeformOffset[4]{};
    bool                      hasPrevDeform = false;
    float                     prevAnimParams[4]{};
    float                     prevWindParams[4]{};
    bool                      hasPrevWind = false;
    float                     prevOriginOffset[3]{};
};

// ---------------------------------------------------------------------------
// Per-View GPU Resources & Shader State
// ---------------------------------------------------------------------------

struct PerViewResources {
    ID3D11Device*             dev             = nullptr;
    uint32_t                  width           = 0u;
    uint32_t                  height          = 0u;

    ID3D11Texture2D*          mvTex           = nullptr;
    ID3D11RenderTargetView*   mvRtv           = nullptr;
    ID3D11ShaderResourceView* mvSrv           = nullptr;

    ID3D11Texture2D*          reactiveTex     = nullptr;
    ID3D11RenderTargetView*   reactiveRtv     = nullptr;
    ID3D11ShaderResourceView* reactiveSrv     = nullptr;
    uint32_t                  reactiveWidth   = 0u;
    uint32_t                  reactiveHeight  = 0u;
    bool                      reactiveHalfRes = false;

    ID3D11Texture2D*          preTmTex        = nullptr;
    ID3D11RenderTargetView*   preTmRtv        = nullptr;
    ID3D11ShaderResourceView* preTmSrv        = nullptr;
    DXGI_FORMAT               preTmFmt        = DXGI_FORMAT_UNKNOWN;

    ID3D11Texture2D*          preTm2Tex       = nullptr;
    ID3D11RenderTargetView*   preTm2Rtv       = nullptr;
    ID3D11ShaderResourceView* preTm2Srv       = nullptr;

    ID3D11Texture2D*          dynTagTex       = nullptr;
    ID3D11RenderTargetView*   dynTagRtv       = nullptr;
    ID3D11ShaderResourceView* dynTagSrv       = nullptr;

    ID3D11DepthStencilView*   roDepthDsv      = nullptr;
    ID3D11Resource*           roDepthSrcRes   = nullptr;
    DXGI_FORMAT               roDepthFmt      = DXGI_FORMAT_UNKNOWN;
    D3D11_DSV_DIMENSION       roDepthDim      = D3D11_DSV_DIMENSION_UNKNOWN;

    bool                      stage21Taken            = false;
    bool                      stage21SkippedEmpty     = false;
    bool                      stage22PostTmValid      = false;
    bool                      currFrameDofPassthrough = false;
    bool                      lastDofPassthrough      = false;
    bool                      stage24Taken            = false;
    ID3D11ShaderResourceView* stage24PreSrv           = nullptr;

    ID3D11ShaderResourceView* lastDepthSrv          = nullptr;
    uintptr_t                 lastDrawViewOut       = 0u;
    double                    lastCurrCamPos[3]{};
    ViewCB                    lastViewCb{};
    bool                      lastViewMatricesValid = false;

    bool                      historyReset    = true;
    bool                      valid           = false;

    DebugBufferSrvs           debugSrvs{};
    uint32_t                  frameCounter    = 0u;
    float                     prevWindTime    = 0.0f;
    bool                      hasPrevWindTime = false;
    std::unordered_map<uint64_t, PrevTransformEntry> prevTransforms;
};

constexpr size_t kNumCompositeVsVariants    = 32u;
constexpr size_t kNumRigidVsVariants        = 4u;
constexpr size_t kNumSkinnedVsVariants      = 32u;
constexpr size_t kNumEmitterStampVsVariants = 3u;

struct ShaderAssets {
    bool                      compiled              = false;
    ID3D11Device*             dev                   = nullptr;

    ID3D11VertexShader*       vsFullscreen          = nullptr;
    ID3D11PixelShader*        psCamMv               = nullptr;
    ID3D11PixelShader*        psReactiveSnap        = nullptr;
    ID3D11PixelShader*        psReactiveDiff        = nullptr;
    ID3D11PixelShader*        psReactiveDiffAndSnap = nullptr;
    ID3D11PixelShader*        psReactiveAccum       = nullptr;
    ID3D11PixelShader*        psVel[4]{};
    ID3D11PixelShader*        psEmitterStampHalfRes = nullptr;
    ID3D11PixelShader*        psEmitterStampRtv     = nullptr;

    struct VsBlobPair {
        ID3D11VertexShader* vs        = nullptr;
        ID3DBlob*           blob      = nullptr;
        bool                attempted = false;
    };
    VsBlobPair                vsComposite[kNumCompositeVsVariants]{};
    VsBlobPair                vsRigid[kNumRigidVsVariants]{};
    VsBlobPair                vsSkinned[kNumSkinnedVsVariants]{};
    VsBlobPair                vsEmitterStamp[kNumEmitterStampVsVariants]{};

    ID3D11Buffer*             cbCamMv           = nullptr;
    ID3D11Buffer*             cbReactive        = nullptr;
    ID3D11Buffer*             cbView            = nullptr;
    ID3D11Buffer*             cbComposite       = nullptr;
    ID3D11Buffer*             cbRigid           = nullptr;
    ID3D11Buffer*             cbSkinned         = nullptr;
    ID3D11Buffer*             cbEmitterWorld    = nullptr;

    ID3D11DepthStencilState*  dssDisabled       = nullptr;
    ID3D11DepthStencilState*  dssEqualZero      = nullptr;
    ID3D11BlendState*         bsOpaque          = nullptr;
    ID3D11BlendState*         bsMax             = nullptr;
    ID3D11RasterizerState*    rsCullNone        = nullptr;
    ID3D11SamplerState*       sampLinearClamp   = nullptr;

    std::unordered_map<uint64_t, ID3D11InputLayout*> inputLayouts;
};

// ---------------------------------------------------------------------------
// Globals & Hooks
// ---------------------------------------------------------------------------

struct ViewResourcePool {
    PerViewResources views[kMaxViews]{};
};

struct ThreadCaptureOverflow {
    std::unordered_map<uint32_t, ThreadCaptureState*> map;
};

static_assert(std::is_trivially_destructible_v<ru::hooks::StripedCallCounter>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<DynamicPtrTable>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<DrawCaptureRegistry>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<ViewResourcePool>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<ShaderAssets>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<ThreadCaptureOverflow>>);

std::atomic<bool>                    g_installed{false};
std::atomic<bool>                    g_shuttingDown{false};
ru::hooks::StripedCallCounter        g_activeHookCalls{};
std::atomic<uint32_t>                g_consumerMask{0u};
std::atomic<bool>                    g_dynamicTagDebugActive{false};
std::atomic<bool>                    g_debugSrvsCaptureActive{false};
std::atomic<MvGpuPassHook>           g_gpuPassHook{nullptr};

std::atomic<uint64_t>                g_drawEpoch{1ULL};
std::atomic<uint32_t>                g_openEmitterListCount{0u};
PrimEntityTable                      g_primTable{};
ru::NoDestruct<DynamicPtrTable>      g_dynPtrTable{};
ru::NoDestruct<DrawCaptureRegistry>  g_drawRegistry{};
SRWLOCK                              g_gpuLock = SRWLOCK_INIT;
ru::NoDestruct<ViewResourcePool>     g_viewPool{};
ru::NoDestruct<ShaderAssets>         g_shaders{};
std::atomic<bool>                    g_precompileStarted{false};
std::atomic<float>                   g_vegWindTime{0.0f};
std::atomic<bool>                    g_loggedFirstStageBDraw{false};
std::atomic<bool>                    g_loggedFirstSkinnedDraw{false};
std::atomic<bool>                    g_loggedFirstReactive{false};
std::atomic<bool>                    g_loggedStage24Reactive{false};
std::atomic<bool>                    g_loggedEmitterStamp{false};

// Per-thread capture state table keyed by Win32 thread ID (avoids PE .tls directory).
// Write-once 256-slot direct-mapped cache gives O(1) lock-free hits without torn pairs.
constexpr uint32_t                      kTidCacheSize            = 256u;
constexpr uint32_t                      kTidCacheMask            = kTidCacheSize - 1u;
constexpr uint32_t                      kMaxInlineCaptureThreads = 128u;
SRWLOCK                                 g_threadCaptureLock = SRWLOCK_INIT;
std::atomic<uint32_t>                   g_tidCacheTid[kTidCacheSize]{};
std::atomic<ThreadCaptureState*>        g_tidCacheState[kTidCacheSize]{};
std::atomic<uint32_t>                   g_threadCaptureCount{0u};
std::atomic<bool>                       g_threadCaptureHasOverflow{false};
std::atomic<uint32_t>                   g_threadCaptureTids[kMaxInlineCaptureThreads]{};
std::atomic<ThreadCaptureState*>        g_threadCaptureStates[kMaxInlineCaptureThreads]{};
ru::NoDestruct<ThreadCaptureOverflow>   g_threadCaptureOverflow{};

inline uint32_t HashTidCacheSlot(uint32_t tid) noexcept {
    return ((tid >> 2u) ^ (tid >> 10u)) & kTidCacheMask;
}

ThreadCaptureState* GetThreadCaptureState(bool createIfMissing) noexcept {
    const uint32_t tid = GetCurrentThreadId();
    const uint32_t cacheSlot = HashTidCacheSlot(tid);
    if (g_tidCacheTid[cacheSlot].load(std::memory_order_acquire) == tid) {
        return g_tidCacheState[cacheSlot].load(std::memory_order_relaxed);
    }

    const uint32_t cnt = g_threadCaptureCount.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (g_threadCaptureTids[i].load(std::memory_order_relaxed) == tid) {
            return g_threadCaptureStates[i].load(std::memory_order_acquire);
        }
    }

    if (!createIfMissing) {
        if (!g_threadCaptureHasOverflow.load(std::memory_order_acquire)) {
            return nullptr;
        }
        AcquireSRWLockShared(&g_threadCaptureLock);
        auto it = g_threadCaptureOverflow->map.find(tid);
        ThreadCaptureState* found = (it != g_threadCaptureOverflow->map.end()) ? it->second : nullptr;
        ReleaseSRWLockShared(&g_threadCaptureLock);
        return found;
    }

    AcquireSRWLockExclusive(&g_threadCaptureLock);
    const uint32_t curCnt = g_threadCaptureCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0u; i < curCnt; ++i) {
        if (g_threadCaptureTids[i].load(std::memory_order_relaxed) == tid) {
            ThreadCaptureState* existing = g_threadCaptureStates[i].load(std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&g_threadCaptureLock);
            return existing;
        }
    }
    auto it = g_threadCaptureOverflow->map.find(tid);
    if (it != g_threadCaptureOverflow->map.end()) {
        ThreadCaptureState* existing = it->second;
        ReleaseSRWLockExclusive(&g_threadCaptureLock);
        return existing;
    }

    auto* state = new ThreadCaptureState();
    if (curCnt < kMaxInlineCaptureThreads) {
        g_threadCaptureStates[curCnt].store(state, std::memory_order_release);
        g_threadCaptureTids[curCnt].store(tid, std::memory_order_relaxed);
        g_threadCaptureCount.store(curCnt + 1u, std::memory_order_release);
    } else {
        g_threadCaptureOverflow->map[tid] = state;
        g_threadCaptureHasOverflow.store(true, std::memory_order_release);
    }
    if (g_tidCacheTid[cacheSlot].load(std::memory_order_relaxed) == 0u) {
        g_tidCacheState[cacheSlot].store(state, std::memory_order_relaxed);
        g_tidCacheTid[cacheSlot].store(tid, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_threadCaptureLock);
    return state;
}

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline> g_hookWorldRendererDraw{};
ru::NoDestruct<SafetyHookInline> g_hookBuildDispatch{};
ru::NoDestruct<SafetyHookInline> g_hookDrawListBegin{};
ru::NoDestruct<SafetyHookInline> g_hookDrawListFinish{};
ru::NoDestruct<SafetyHookInline> g_hookDrawListAddDrawCall{};
ru::NoDestruct<SafetyHookInline> g_hookFlushComposite{};
ru::NoDestruct<SafetyHookInline> g_hookFlushRigid{};
ru::NoDestruct<SafetyHookInline> g_hookFlushSkinned{};
ru::NoDestruct<SafetyHookInline> g_hookDrawComposite{};
ru::NoDestruct<SafetyHookInline> g_hookDrawMeshInstance{};
ru::NoDestruct<SafetyHookInline> g_hookDrawRigid{};
ru::NoDestruct<SafetyHookInline> g_hookDrawSkinned{};
ru::NoDestruct<SafetyHookInline> g_hookProcAnimBind{};
ru::NoDestruct<SafetyHookInline> g_hookAllocPrimitive{};
ru::NoDestruct<SafetyHookInline> g_hookVehicleSubmit{};
ru::NoDestruct<SafetyHookInline> g_hookVegBuildPrimitives{};
ru::NoDestruct<SafetyHookInline> g_hookVegSystemUpdate{};
ru::NoDestruct<SafetyHookInline> g_hookRigidCull{};
ru::NoDestruct<SafetyHookInline> g_hookDynModelCull{};
ru::NoDestruct<SafetyHookInline> g_hookDebrisBuild{};
ru::NoDestruct<SafetyHookInline> g_hookProjBuild{};
ru::NoDestruct<SafetyHookInline> g_hookBuildAnimBones{};

ru::NoDestruct<SafetyHookMid>    g_hookStage15_5{};
ru::NoDestruct<SafetyHookMid>    g_hookStage22_23{};
ru::NoDestruct<SafetyHookMid>    g_hookStage24Pre{};
ru::NoDestruct<SafetyHookMid>    g_hookStage24Post{};

// ---------------------------------------------------------------------------
// Buffer Release & Target Lifecycle
// ---------------------------------------------------------------------------

void ReleaseCapturedDrawResources(CapturedDraw& draw) noexcept {
    SafeRelease(draw.deformSrv1);
    SafeRelease(draw.deformSrv2);
    for (CapturedSubset& sub : draw.subsets) {
        SafeRelease(sub.vb0);
        SafeRelease(sub.vb1);
        SafeRelease(sub.ib);
    }
}

void ReleaseCapturedEmitterDrawResources(CapturedEmitterDraw& draw) noexcept {
    SafeRelease(draw.vb0);
    SafeRelease(draw.vb1);
    SafeRelease(draw.ib);
}

void ClearDrawCaptureRegistry() noexcept {
    std::unordered_map<uintptr_t, std::shared_ptr<FinishedDrawListData>> toRelease;
    g_primTable.Clear();

    AcquireSRWLockExclusive(&g_dynPtrTable->lock);
    g_dynPtrTable->ClearLocked();
    ReleaseSRWLockExclusive(&g_dynPtrTable->lock);

    AcquireSRWLockExclusive(&g_drawRegistry->lock);
    toRelease.swap(g_drawRegistry->finishedDrawLists);
    g_drawRegistry->activeViewDrawLists.clear();
    ReleaseSRWLockExclusive(&g_drawRegistry->lock);
}

void ReleaseDebugSrvs(DebugBufferSrvs& s) noexcept {
    SafeRelease(s.linearDepthSrv);
    SafeRelease(s.rawDepthSrv);
    for (auto*& srv : s.gbufferSrvs) {
        SafeRelease(srv);
    }
    s.width  = 0u;
    s.height = 0u;
    s.valid  = false;
}

void ClearPrevTransformMap(std::unordered_map<uint64_t, PrevTransformEntry>& m) noexcept {
    for (auto& kv : m) {
        SafeRelease(kv.second.prevDeformSrv);
    }
    m.clear();
}

void EraseStalePrevTransforms(std::unordered_map<uint64_t, PrevTransformEntry>& m, uint32_t curF) noexcept {
    for (auto it = m.begin(); it != m.end();) {
        if (curF - it->second.lastSeenFrame > 2u) {
            SafeRelease(it->second.prevDeformSrv);
            it = m.erase(it);
        } else {
            ++it;
        }
    }
}

void ReleaseViewGpuResources(PerViewResources& v) noexcept {
    SafeRelease(v.mvSrv);
    SafeRelease(v.mvRtv);
    SafeRelease(v.mvTex);
    SafeRelease(v.reactiveSrv);
    SafeRelease(v.reactiveRtv);
    SafeRelease(v.reactiveTex);
    SafeRelease(v.preTmSrv);
    SafeRelease(v.preTmRtv);
    SafeRelease(v.preTmTex);
    SafeRelease(v.preTm2Srv);
    SafeRelease(v.preTm2Rtv);
    SafeRelease(v.preTm2Tex);
    SafeRelease(v.dynTagSrv);
    SafeRelease(v.dynTagRtv);
    SafeRelease(v.dynTagTex);
    SafeRelease(v.roDepthDsv);
    SafeRelease(v.roDepthSrcRes);
    SafeRelease(v.lastDepthSrv);
    v.lastDrawViewOut       = 0u;
    v.lastViewMatricesValid = false;
    v.roDepthFmt = DXGI_FORMAT_UNKNOWN;
    v.roDepthDim = D3D11_DSV_DIMENSION_UNKNOWN;
    SafeRelease(v.dev);
    v.reactiveWidth           = 0u;
    v.reactiveHeight          = 0u;
    v.reactiveHalfRes         = false;
    v.preTmFmt                = DXGI_FORMAT_UNKNOWN;
    v.stage21Taken            = false;
    v.stage21SkippedEmpty     = false;
    v.stage22PostTmValid      = false;
    v.currFrameDofPassthrough = false;
    v.lastDofPassthrough      = false;
    v.stage24Taken            = false;
    v.stage24PreSrv           = nullptr;
    v.width                   = 0u;
    v.height                  = 0u;
    v.valid                   = false;
    v.historyReset            = true;
    ReleaseDebugSrvs(v.debugSrvs);
    ClearPrevTransformMap(v.prevTransforms);
}

void ReleaseAllShaderAssets() noexcept {
    SafeRelease(g_shaders->vsFullscreen);
    SafeRelease(g_shaders->psCamMv);
    SafeRelease(g_shaders->psReactiveSnap);
    SafeRelease(g_shaders->psReactiveDiff);
    SafeRelease(g_shaders->psReactiveDiffAndSnap);
    SafeRelease(g_shaders->psReactiveAccum);
    for (auto*& ps : g_shaders->psVel) {
        SafeRelease(ps);
    }
    SafeRelease(g_shaders->psEmitterStampHalfRes);
    SafeRelease(g_shaders->psEmitterStampRtv);
    for (auto& p : g_shaders->vsComposite) {
        SafeRelease(p.vs);
        SafeRelease(p.blob);
        p.attempted = false;
    }
    for (auto& p : g_shaders->vsRigid) {
        SafeRelease(p.vs);
        SafeRelease(p.blob);
        p.attempted = false;
    }
    for (auto& p : g_shaders->vsSkinned) {
        SafeRelease(p.vs);
        SafeRelease(p.blob);
        p.attempted = false;
    }
    for (auto& p : g_shaders->vsEmitterStamp) {
        SafeRelease(p.vs);
        SafeRelease(p.blob);
        p.attempted = false;
    }
    SafeRelease(g_shaders->cbCamMv);
    SafeRelease(g_shaders->cbReactive);
    SafeRelease(g_shaders->cbView);
    SafeRelease(g_shaders->cbComposite);
    SafeRelease(g_shaders->cbRigid);
    SafeRelease(g_shaders->cbSkinned);
    SafeRelease(g_shaders->cbEmitterWorld);
    SafeRelease(g_shaders->dssDisabled);
    SafeRelease(g_shaders->dssEqualZero);
    SafeRelease(g_shaders->bsOpaque);
    SafeRelease(g_shaders->bsMax);
    SafeRelease(g_shaders->rsCullNone);
    SafeRelease(g_shaders->sampLinearClamp);
    for (auto& kv : g_shaders->inputLayouts) {
        SafeRelease(kv.second);
    }
    g_shaders->inputLayouts.clear();
    SafeRelease(g_shaders->dev);
    g_shaders->compiled = false;
}

void ReleaseInactiveResources() noexcept {
    ClearDrawCaptureRegistry();
    AcquireSRWLockExclusive(&g_gpuLock);
    for (uint32_t i = 0u; i < kMaxViews; ++i) {
        if (g_viewPool->views[i].dev != nullptr || g_viewPool->views[i].valid) {
            ReleaseViewGpuResources(g_viewPool->views[i]);
        }
    }
    if (g_shaders->dev != nullptr) {
        ReleaseAllShaderAssets();
    }
    ReleaseSRWLockExclusive(&g_gpuLock);
}

// ---------------------------------------------------------------------------
// Async Shader Precompilation & Creation (Uses D3d11Helpers Cache)
// ---------------------------------------------------------------------------

void StartAsyncShaderPrecompile() noexcept {
    bool expected = false;
    if (!g_precompileStarted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslFullscreenVs, sizeof(kHlslFullscreenVs) - 1u,
        "FullscreenVs.hlsl", "VS_Fullscreen", "vs_5_0", nullptr);
    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslCameraMv, sizeof(kHlslCameraMv) - 1u,
        "CamMvPs.hlsl", "PS_CameraMotionVectors", "ps_5_0", nullptr);
    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslReactiveSnapshot, sizeof(kHlslReactiveSnapshot) - 1u,
        "ReactiveSnapPs.hlsl", "PS_ReactiveSnapshot", "ps_5_0", nullptr);
    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslReactive, sizeof(kHlslReactive) - 1u,
        "ReactivePs.hlsl", "PS_ReactiveDiff", "ps_5_0", nullptr);
    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslReactive, sizeof(kHlslReactive) - 1u,
        "ReactivePs.hlsl", "PS_ReactiveDiffAndSnap", "ps_5_0", nullptr);
    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslReactive, sizeof(kHlslReactive) - 1u,
        "ReactivePs.hlsl", "PS_ReactiveAccum", "ps_5_0", nullptr);
    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslEmitterStampPsHalfRes, sizeof(kHlslEmitterStampPsHalfRes) - 1u,
        "EmitterStampPsHalfRes.hlsl", "PS_EmitterReactiveStampHalfRes", "ps_5_0", nullptr);
    PrecompileHlslShaderAsync(
        "MotionVectors", kHlslEmitterStampPsRtv, sizeof(kHlslEmitterStampPsRtv) - 1u,
        "EmitterStampPsRtv.hlsl", "PS_EmitterReactiveStampRtv", "ps_5_0", nullptr);
    for (uint32_t mode = 0u; mode < kNumEmitterStampVsVariants; ++mode) {
        const char* modeStr = (mode == 0u) ? "0" : ((mode == 1u) ? "1" : "2");
        const D3D_SHADER_MACRO m[] = {
            {"EMITTER_MODE", modeStr},
            {nullptr, nullptr},
        };
        PrecompileHlslShaderAsync(
            "MotionVectors", kHlslEmitterStampVs, sizeof(kHlslEmitterStampVs) - 1u,
            "EmitterStampVs.hlsl", "VS_EmitterReactiveStamp", "vs_5_0", m);
    }

    for (uint32_t t = 0u; t < 4u; ++t) {
        const D3D_SHADER_MACRO m[] = {
            {"TAG_DEBUG",   (t & 1u) ? "1" : "0"},
            {"DEPTH_SHELL", (t & 2u) ? "1" : "0"},
            {nullptr, nullptr},
        };
        PrecompileHlslShaderAsync(
            "MotionVectors", kHlslVelocityPs, sizeof(kHlslVelocityPs) - 1u,
            "VelocityPs.hlsl", "PS_VelocityOut", "ps_5_0", m);
    }

    for (uint32_t mask = 0u; mask < kNumCompositeVsVariants; ++mask) {
        const bool hasDeform   = (mask & 1u) != 0u;
        const bool hasProcAnim = (mask & 16u) != 0u;
        if (hasDeform && hasProcAnim) {
            continue;
        }
        const D3D_SHADER_MACRO m[] = {
            {"HAS_DEFORM",     hasDeform ? "1" : "0"},
            {"HAS_PARTS",      (mask & 2u) ? "1" : "0"},
            {"HAS_INSTANCED",  (mask & 4u) ? "1" : "0"},
            {"BONE_IDX_FLOAT", (mask & 8u) ? "1" : "0"},
            {"HAS_PROC_ANIM",  hasProcAnim ? "1" : "0"},
            {nullptr, nullptr},
        };
        PrecompileHlslShaderAsync(
            "MotionVectors", kHlslCompositeVs, sizeof(kHlslCompositeVs) - 1u,
            "CompositeVelocity.hlsl", "VS_CompositeVelocity", "vs_5_0", m);
    }

    for (uint32_t mask = 0u; mask < kNumRigidVsVariants; ++mask) {
        const D3D_SHADER_MACRO m[] = {
            {"HAS_INSTANCED", (mask & 1u) ? "1" : "0"},
            {"HAS_PROC_ANIM", (mask & 2u) ? "1" : "0"},
            {nullptr, nullptr},
        };
        PrecompileHlslShaderAsync(
            "MotionVectors", kHlslRigidVs, sizeof(kHlslRigidVs) - 1u,
            "RigidVelocity.hlsl", "VS_RigidVelocity", "vs_5_0", m);
    }

    for (uint32_t mask = 0u; mask < kNumSkinnedVsVariants; ++mask) {
        const bool hasBones   = (mask & 1u) != 0u;
        const bool hasBones8  = (mask & 2u) != 0u;
        const bool idxFloat   = (mask & 4u) != 0u;
        const bool singleBone = (mask & 16u) != 0u;
        if ((!hasBones && (hasBones8 || idxFloat || singleBone)) || (singleBone && hasBones8)) {
            continue;
        }
        const D3D_SHADER_MACRO m[] = {
            {"HAS_BONES",      hasBones ? "1" : "0"},
            {"HAS_BONES8",     hasBones8 ? "1" : "0"},
            {"BONE_IDX_FLOAT", idxFloat ? "1" : "0"},
            {"HAS_PROC_ANIM",  (mask & 8u) ? "1" : "0"},
            {"SINGLE_BONE",    singleBone ? "1" : "0"},
            {nullptr, nullptr},
        };
        PrecompileHlslShaderAsync(
            "MotionVectors", kHlslSkinnedVs, sizeof(kHlslSkinnedVs) - 1u,
            "SkinnedVelocity.hlsl", "VS_SkinnedVelocity", "vs_5_0", m);
    }
}

bool CreateConstantBuffer(ID3D11Device* dev, UINT byteWidth, ID3D11Buffer*& outBuf) noexcept {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth      = (byteWidth + 15u) & ~15u;
    desc.Usage          = D3D11_USAGE_DYNAMIC;
    desc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&desc, nullptr, &outBuf)) && outBuf != nullptr;
}

template <typename T>
bool UpdateConstantBuffer(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, const T& data, size_t copyBytes = sizeof(T)) noexcept {
    if (buf == nullptr) {
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || mapped.pData == nullptr) {
        return false;
    }
    std::memcpy(mapped.pData, &data, std::min(copyBytes, sizeof(T)));
    ctx->Unmap(buf, 0);
    return true;
}

const ShaderAssets::VsBlobPair* EnsureCompositeVs(ID3D11Device* dev, uint32_t mask) noexcept {
    if (mask >= kNumCompositeVsVariants) {
        return nullptr;
    }
    auto& p = g_shaders->vsComposite[mask];
    if (p.vs != nullptr) {
        return &p;
    }
    if (p.attempted || dev == nullptr) {
        return nullptr;
    }
    p.attempted = true;
    const bool hasDeform   = (mask & 1u) != 0u;
    const bool hasProcAnim = (mask & 16u) != 0u;
    if (hasDeform && hasProcAnim) {
        return nullptr;
    }
    const D3D_SHADER_MACRO m[] = {
        {"HAS_DEFORM",     hasDeform ? "1" : "0"},
        {"HAS_PARTS",      (mask & 2u) ? "1" : "0"},
        {"HAS_INSTANCED",  (mask & 4u) ? "1" : "0"},
        {"BONE_IDX_FLOAT", (mask & 8u) ? "1" : "0"},
        {"HAS_PROC_ANIM",  hasProcAnim ? "1" : "0"},
        {nullptr, nullptr},
    };
    if (CompileHlslShader("MotionVectors", kHlslCompositeVs, sizeof(kHlslCompositeVs) - 1u, "CompositeVelocity.hlsl", "VS_CompositeVelocity", "vs_5_0", p.blob, m)) {
        if (SUCCEEDED(dev->CreateVertexShader(p.blob->GetBufferPointer(), p.blob->GetBufferSize(), nullptr, &p.vs)) && p.vs != nullptr) {
            return &p;
        }
        SafeRelease(p.vs);
        SafeRelease(p.blob);
    }
    return nullptr;
}

const ShaderAssets::VsBlobPair* EnsureRigidVs(ID3D11Device* dev, uint32_t mask) noexcept {
    if (mask >= kNumRigidVsVariants) {
        return nullptr;
    }
    auto& p = g_shaders->vsRigid[mask];
    if (p.vs != nullptr) {
        return &p;
    }
    if (p.attempted || dev == nullptr) {
        return nullptr;
    }
    p.attempted = true;
    const D3D_SHADER_MACRO m[] = {
        {"HAS_INSTANCED", (mask & 1u) ? "1" : "0"},
        {"HAS_PROC_ANIM", (mask & 2u) ? "1" : "0"},
        {nullptr, nullptr},
    };
    if (CompileHlslShader("MotionVectors", kHlslRigidVs, sizeof(kHlslRigidVs) - 1u, "RigidVelocity.hlsl", "VS_RigidVelocity", "vs_5_0", p.blob, m)) {
        if (SUCCEEDED(dev->CreateVertexShader(p.blob->GetBufferPointer(), p.blob->GetBufferSize(), nullptr, &p.vs)) && p.vs != nullptr) {
            return &p;
        }
        SafeRelease(p.vs);
        SafeRelease(p.blob);
    }
    return nullptr;
}

const ShaderAssets::VsBlobPair* EnsureSkinnedVs(ID3D11Device* dev, uint32_t mask) noexcept {
    if (mask >= kNumSkinnedVsVariants) {
        return nullptr;
    }
    auto& p = g_shaders->vsSkinned[mask];
    if (p.vs != nullptr) {
        return &p;
    }
    if (p.attempted || dev == nullptr) {
        return nullptr;
    }
    p.attempted = true;
    const D3D_SHADER_MACRO m[] = {
        {"HAS_BONES",      (mask & 1u) ? "1" : "0"},
        {"HAS_BONES8",     (mask & 2u) ? "1" : "0"},
        {"BONE_IDX_FLOAT", (mask & 4u) ? "1" : "0"},
        {"HAS_PROC_ANIM",  (mask & 8u) ? "1" : "0"},
        {"SINGLE_BONE",    (mask & 16u) ? "1" : "0"},
        {nullptr, nullptr},
    };
    if (CompileHlslShader("MotionVectors", kHlslSkinnedVs, sizeof(kHlslSkinnedVs) - 1u, "SkinnedVelocity.hlsl", "VS_SkinnedVelocity", "vs_5_0", p.blob, m)) {
        if (SUCCEEDED(dev->CreateVertexShader(p.blob->GetBufferPointer(), p.blob->GetBufferSize(), nullptr, &p.vs)) && p.vs != nullptr) {
            return &p;
        }
        SafeRelease(p.vs);
        SafeRelease(p.blob);
    }
    return nullptr;
}

const ShaderAssets::VsBlobPair* EnsureEmitterStampVs(ID3D11Device* dev, uint32_t mode) noexcept {
    if (mode >= kNumEmitterStampVsVariants) {
        return nullptr;
    }
    auto& p = g_shaders->vsEmitterStamp[mode];
    if (p.vs != nullptr) {
        return &p;
    }
    if (p.attempted || dev == nullptr) {
        return nullptr;
    }
    p.attempted = true;
    const char* modeStr = (mode == 0u) ? "0" : ((mode == 1u) ? "1" : "2");
    const D3D_SHADER_MACRO m[] = {
        {"EMITTER_MODE", modeStr},
        {nullptr, nullptr},
    };
    if (CompileHlslShader("MotionVectors", kHlslEmitterStampVs, sizeof(kHlslEmitterStampVs) - 1u, "EmitterStampVs.hlsl", "VS_EmitterReactiveStamp", "vs_5_0", p.blob, m)) {
        if (SUCCEEDED(dev->CreateVertexShader(p.blob->GetBufferPointer(), p.blob->GetBufferSize(), nullptr, &p.vs)) && p.vs != nullptr) {
            return &p;
        }
        SafeRelease(p.vs);
        SafeRelease(p.blob);
    }
    return nullptr;
}

bool EnsureShadersReady(ID3D11Device* dev) noexcept {
    if (g_shaders->compiled && g_shaders->dev == dev) {
        return true;
    }
    if (g_shaders->dev != nullptr && g_shaders->dev != dev) {
        ReleaseAllShaderAssets();
    }

    bool ok = true;
    ID3DBlob* blob = nullptr;

    ok = ok && CompileHlslShader("MotionVectors", kHlslFullscreenVs, sizeof(kHlslFullscreenVs) - 1u, "FullscreenVs.hlsl", "VS_Fullscreen", "vs_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->vsFullscreen)); SafeRelease(blob); }

    ok = ok && CompileHlslShader("MotionVectors", kHlslCameraMv, sizeof(kHlslCameraMv) - 1u, "CamMvPs.hlsl", "PS_CameraMotionVectors", "ps_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psCamMv)); SafeRelease(blob); }

    ok = ok && CompileHlslShader("MotionVectors", kHlslReactiveSnapshot, sizeof(kHlslReactiveSnapshot) - 1u, "ReactiveSnapPs.hlsl", "PS_ReactiveSnapshot", "ps_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psReactiveSnap)); SafeRelease(blob); }

    ok = ok && CompileHlslShader("MotionVectors", kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiff", "ps_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psReactiveDiff)); SafeRelease(blob); }

    ok = ok && CompileHlslShader("MotionVectors", kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiffAndSnap", "ps_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psReactiveDiffAndSnap)); SafeRelease(blob); }

    ok = ok && CompileHlslShader("MotionVectors", kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveAccum", "ps_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psReactiveAccum)); SafeRelease(blob); }

    ok = ok && CompileHlslShader("MotionVectors", kHlslEmitterStampPsHalfRes, sizeof(kHlslEmitterStampPsHalfRes) - 1u, "EmitterStampPsHalfRes.hlsl", "PS_EmitterReactiveStampHalfRes", "ps_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psEmitterStampHalfRes)); SafeRelease(blob); }

    ok = ok && CompileHlslShader("MotionVectors", kHlslEmitterStampPsRtv, sizeof(kHlslEmitterStampPsRtv) - 1u, "EmitterStampPsRtv.hlsl", "PS_EmitterReactiveStampRtv", "ps_5_0", blob);
    if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psEmitterStampRtv)); SafeRelease(blob); }

    for (uint32_t t = 0u; t < 4u && ok; ++t) {
        const D3D_SHADER_MACRO m[] = {
            {"TAG_DEBUG",   (t & 1u) ? "1" : "0"},
            {"DEPTH_SHELL", (t & 2u) ? "1" : "0"},
            {nullptr, nullptr},
        };
        ok = CompileHlslShader("MotionVectors", kHlslVelocityPs, sizeof(kHlslVelocityPs) - 1u, "VelocityPs.hlsl", "PS_VelocityOut", "ps_5_0", blob, m);
        if (ok) { ok = SUCCEEDED(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_shaders->psVel[t])); SafeRelease(blob); }
    }

    ok = ok && CreateConstantBuffer(dev, sizeof(CamMvCB), g_shaders->cbCamMv);
    ok = ok && CreateConstantBuffer(dev, sizeof(ReactiveCB), g_shaders->cbReactive);
    ok = ok && CreateConstantBuffer(dev, sizeof(ViewCB), g_shaders->cbView);
    ok = ok && CreateConstantBuffer(dev, sizeof(CompositeCB), g_shaders->cbComposite);
    ok = ok && CreateConstantBuffer(dev, sizeof(RigidCB), g_shaders->cbRigid);
    ok = ok && CreateConstantBuffer(dev, sizeof(SkinnedCB), g_shaders->cbSkinned);
    ok = ok && CreateConstantBuffer(dev, sizeof(EmitterWorldCB), g_shaders->cbEmitterWorld);

    if (ok) {
        D3D11_DEPTH_STENCIL_DESC dssOffDesc{};
        dssOffDesc.DepthEnable    = FALSE;
        dssOffDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dssOffDesc.DepthFunc      = D3D11_COMPARISON_ALWAYS;
        dssOffDesc.StencilEnable  = FALSE;
        ok = SUCCEEDED(dev->CreateDepthStencilState(&dssOffDesc, &g_shaders->dssDisabled));
    }

    if (ok) {
        D3D11_DEPTH_STENCIL_DESC dssDesc{};
        dssDesc.DepthEnable    = TRUE;
        dssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dssDesc.DepthFunc      = D3D11_COMPARISON_LESS_EQUAL;
        dssDesc.StencilEnable  = FALSE;
        ok = SUCCEEDED(dev->CreateDepthStencilState(&dssDesc, &g_shaders->dssEqualZero));
    }

    if (ok) {
        D3D11_BLEND_DESC bsDesc{};
        bsDesc.RenderTarget[0].BlendEnable           = FALSE;
        bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        bsDesc.RenderTarget[1].BlendEnable           = FALSE;
        bsDesc.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok = SUCCEEDED(dev->CreateBlendState(&bsDesc, &g_shaders->bsOpaque));
    }

    if (ok) {
        D3D11_BLEND_DESC bsMaxDesc{};
        bsMaxDesc.RenderTarget[0].BlendEnable           = TRUE;
        bsMaxDesc.RenderTarget[0].SrcBlend              = D3D11_BLEND_ONE;
        bsMaxDesc.RenderTarget[0].DestBlend             = D3D11_BLEND_ONE;
        bsMaxDesc.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_MAX;
        bsMaxDesc.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
        bsMaxDesc.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ONE;
        bsMaxDesc.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_MAX;
        bsMaxDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok = SUCCEEDED(dev->CreateBlendState(&bsMaxDesc, &g_shaders->bsMax));
    }

    if (ok) {
        // Small negative depth bias absorbs FP32/FP64 rounding against the G-Buffer
        // depth pass without pulling geometry across occluders. Cull none preserves
        // two-sided foliage, damaged car panels, and emitter quads.
        D3D11_RASTERIZER_DESC rsDesc{};
        rsDesc.FillMode              = D3D11_FILL_SOLID;
        rsDesc.CullMode              = D3D11_CULL_NONE;
        rsDesc.FrontCounterClockwise = TRUE;
        rsDesc.DepthBias             = -32;
        rsDesc.DepthBiasClamp        = -2e-4f;
        rsDesc.SlopeScaledDepthBias  = -1.0f;
        rsDesc.DepthClipEnable       = TRUE;
        ok = SUCCEEDED(dev->CreateRasterizerState(&rsDesc, &g_shaders->rsCullNone));
    }

    if (ok) {
        D3D11_SAMPLER_DESC sampDesc{};
        sampDesc.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampDesc.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.MaxAnisotropy  = 1u;
        sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sampDesc.MaxLOD         = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(dev->CreateSamplerState(&sampDesc, &g_shaders->sampLinearClamp));
    }

    if (!ok) {
        ReleaseAllShaderAssets();
        return false;
    }

    dev->AddRef();
    g_shaders->dev      = dev;
    g_shaders->compiled = true;
    return true;
}

bool EnsurePerViewTargets(
    PerViewResources& v,
    ID3D11Device*     dev,
    uint32_t          width,
    uint32_t          height,
    bool              needDynTagTex) noexcept {
    if (v.dev != dev || v.width != width || v.height != height) {
        ReleaseViewGpuResources(v);
        dev->AddRef();
        v.dev    = dev;
        v.width  = width;
        v.height = height;
    }

    if (v.mvTex == nullptr) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = width;
        td.Height           = height;
        td.MipLevels        = 1u;
        td.ArraySize        = 1u;
        td.Format           = DXGI_FORMAT_R16G16_FLOAT;
        td.SampleDesc.Count = 1u;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &v.mvTex)) ||
            FAILED(dev->CreateRenderTargetView(v.mvTex, nullptr, &v.mvRtv)) ||
            FAILED(dev->CreateShaderResourceView(v.mvTex, nullptr, &v.mvSrv))) {
            ReleaseViewGpuResources(v);
            return false;
        }
    }

    if (v.reactiveTex == nullptr) {
        const bool useHalfRes = (width > 1920u) || (height > 1080u);
        const uint32_t rW = useHalfRes ? ((width + 1u) / 2u) : width;
        const uint32_t rH = useHalfRes ? ((height + 1u) / 2u) : height;
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = rW;
        td.Height           = rH;
        td.MipLevels        = 1u;
        td.ArraySize        = 1u;
        td.Format           = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &v.reactiveTex)) ||
            FAILED(dev->CreateRenderTargetView(v.reactiveTex, nullptr, &v.reactiveRtv)) ||
            FAILED(dev->CreateShaderResourceView(v.reactiveTex, nullptr, &v.reactiveSrv))) {
            ReleaseViewGpuResources(v);
            return false;
        }
        v.reactiveWidth   = rW;
        v.reactiveHeight  = rH;
        v.reactiveHalfRes = useHalfRes;
    }

    if (v.preTmTex == nullptr) {
        constexpr DXGI_FORMAT snapFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = v.reactiveWidth;
        td.Height           = v.reactiveHeight;
        td.MipLevels        = 1u;
        td.ArraySize        = 1u;
        td.Format           = snapFmt;
        td.SampleDesc.Count = 1u;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &v.preTmTex)) ||
            FAILED(dev->CreateRenderTargetView(v.preTmTex, nullptr, &v.preTmRtv)) ||
            FAILED(dev->CreateShaderResourceView(v.preTmTex, nullptr, &v.preTmSrv))) {
            ReleaseViewGpuResources(v);
            return false;
        }
        v.preTmFmt = snapFmt;
    }

    if (needDynTagTex) {
        if (v.dynTagTex == nullptr) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width            = width;
            td.Height           = height;
            td.MipLevels        = 1u;
            td.ArraySize        = 1u;
            td.Format           = DXGI_FORMAT_R8_UNORM;
            td.SampleDesc.Count = 1u;
            td.Usage            = D3D11_USAGE_DEFAULT;
            td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &v.dynTagTex)) ||
                FAILED(dev->CreateRenderTargetView(v.dynTagTex, nullptr, &v.dynTagRtv)) ||
                FAILED(dev->CreateShaderResourceView(v.dynTagTex, nullptr, &v.dynTagSrv))) {
                ReleaseViewGpuResources(v);
                return false;
            }
        }
    } else if (v.dynTagTex != nullptr) {
        SafeRelease(v.dynTagSrv);
        SafeRelease(v.dynTagRtv);
        SafeRelease(v.dynTagTex);
    }

    return true;
}

bool EnsurePreTm2Target(PerViewResources& v) noexcept {
    if (v.preTm2Tex != nullptr && v.preTm2Rtv != nullptr && v.preTm2Srv != nullptr) {
        return true;
    }
    if (v.dev == nullptr || v.reactiveWidth == 0u || v.reactiveHeight == 0u) {
        return false;
    }
    SafeRelease(v.preTm2Srv);
    SafeRelease(v.preTm2Rtv);
    SafeRelease(v.preTm2Tex);

    D3D11_TEXTURE2D_DESC td{};
    td.Width            = v.reactiveWidth;
    td.Height           = v.reactiveHeight;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = DXGI_FORMAT_R10G10B10A2_UNORM;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(v.dev->CreateTexture2D(&td, nullptr, &v.preTm2Tex)) ||
        FAILED(v.dev->CreateRenderTargetView(v.preTm2Tex, nullptr, &v.preTm2Rtv)) ||
        FAILED(v.dev->CreateShaderResourceView(v.preTm2Tex, nullptr, &v.preTm2Srv))) {
        SafeRelease(v.preTm2Srv);
        SafeRelease(v.preTm2Rtv);
        SafeRelease(v.preTm2Tex);
        return false;
    }
    return true;
}

ID3D11DepthStencilView* EnsureReadOnlyDsv(
    PerViewResources&       v,
    ID3D11Device*           dev,
    ID3D11DepthStencilView* srcDsv) noexcept {
    if (dev == nullptr || srcDsv == nullptr) {
        return nullptr;
    }
    ID3D11Resource* res = nullptr;
    srcDsv->GetResource(&res);
    if (res == nullptr) {
        return nullptr;
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
    srcDsv->GetDesc(&desc);
    if (v.roDepthDsv != nullptr && v.roDepthSrcRes == res &&
        v.roDepthFmt == desc.Format && v.roDepthDim == desc.ViewDimension) {
        res->Release();
        return v.roDepthDsv;
    }

    SafeRelease(v.roDepthDsv);
    SafeRelease(v.roDepthSrcRes);
    v.roDepthFmt = DXGI_FORMAT_UNKNOWN;
    v.roDepthDim = D3D11_DSV_DIMENSION_UNKNOWN;

    desc.Flags = D3D11_DSV_READ_ONLY_DEPTH;
    if (desc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
        desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
        desc.Flags |= D3D11_DSV_READ_ONLY_STENCIL;
    }

    ID3D11DepthStencilView* roDsv = nullptr;
    if (SUCCEEDED(dev->CreateDepthStencilView(res, &desc, &roDsv)) && roDsv != nullptr) {
        v.roDepthDsv    = roDsv;
        v.roDepthSrcRes = res;
        v.roDepthFmt    = desc.Format;
        v.roDepthDim    = desc.ViewDimension;
        return v.roDepthDsv;
    }
    res->Release();
    return nullptr;
}

// ---------------------------------------------------------------------------
// Pure-POD SEH Leaf Helpers (Zero C++ Destructors Allowed Inside __try)
// ---------------------------------------------------------------------------

struct RawSubsetPod {
    ID3D11Buffer* vb0            = nullptr;
    ID3D11Buffer* vb1            = nullptr;
    ID3D11Buffer* ib             = nullptr;
    DXGI_FORMAT   ibFormat       = DXGI_FORMAT_R16_UINT;
    uint32_t      vb0Offset      = 0u;
    uint32_t      vb1Offset      = 0u;
    uint32_t      primCount      = 0u;
    uint32_t      startIndex     = 0u;
    uint8_t       primType       = 3u;
    uint8_t       streamCount    = 1u;
    uint8_t       subsetBoneCnt  = 0u;
    uint16_t      bonePalette[256]{};
    GeometryDeclarationDesc geomDecl{};
    uint64_t      declHash       = 0ULL;
};

struct FastMeshFilterPod {
    uintptr_t worldTransformPtr = 0u;
    uintptr_t partTransformsPtr = 0u;
};

struct RawMeshParamsPod {
    uintptr_t meshSetRes        = 0u;
    uintptr_t matTable          = 0u;
    uintptr_t lodAddr           = 0u;
    uint8_t   lodIdx            = 0u;
    uint8_t   animIdx           = 0u;
    uintptr_t arg7Addr          = 0u;
    uint32_t  subsetCnt         = 0u;
    uintptr_t idxArr            = 0u;
    uintptr_t subBase           = 0u;
    uintptr_t partVisPtr        = 0u;
    uint64_t  paramVis[3]{};
    uintptr_t worldTransformPtr = 0u;
    uintptr_t partTransformsPtr = 0u;
    uintptr_t prevBonesPtr      = 0u;
    float     worldTransform[16]{};
    bool      hasWorldTransform = false;
    bool      usePartTransforms = false;
    uint32_t  partCount         = 0u;
    uint32_t  boneCount         = 0u;
};

void ReadSubsetMaterialFlagsSeh(
    uintptr_t subsetAddr,
    uintptr_t matTable,
    bool      checkWheelName,
    bool&     outIsWheel,
    bool&     outIsAlphaTested) noexcept {
    outIsWheel       = false;
    outIsAlphaTested = true;
    __try {
        if (ru::seh::IsPlausibleUserPtr(matTable)) {
            const uint32_t matIdx = *reinterpret_cast<const uint32_t*>(subsetAddr + 0x10ULL);
            if (matIdx < 1024u) {
                const uintptr_t surfShader = *reinterpret_cast<const uintptr_t*>(
                    matTable + static_cast<size_t>(matIdx) * 0x50ULL);
                if (ru::seh::IsPlausibleUserPtr(surfShader)) {
                    const uint32_t surfaceType = *reinterpret_cast<const uint32_t*>(surfShader + kOffSurfaceShaderType);
                    outIsAlphaTested = (surfaceType != 0u);
                }
            }
        }
        if (!checkWheelName) {
            return;
        }
        const uintptr_t namePtr = *reinterpret_cast<const uintptr_t*>(subsetAddr + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(namePtr)) {
            return;
        }
        const char* s = reinterpret_cast<const char*>(namePtr);
        char buf[128]{};
        size_t len = 0u;
        for (; len + 1u < sizeof(buf) && s[len] != '\0'; ++len) {
            buf[len] = s[len];
        }
        buf[len] = '\0';
        std::string_view sv(buf, len);
        if (sv.find("Caliper") == std::string_view::npos &&
            sv.find("caliper") == std::string_view::npos) {
            outIsWheel = (sv.find("M_Rim") != std::string_view::npos) ||
                         (sv.find("M_Tire") != std::string_view::npos) ||
                         (sv.find("M_Tyre") != std::string_view::npos) ||
                         (sv.find("Tire") != std::string_view::npos) ||
                         (sv.find("tire") != std::string_view::npos) ||
                         (sv.find("Tyre") != std::string_view::npos) ||
                         (sv.find("tyre") != std::string_view::npos) ||
                         (sv.find("Wheel") != std::string_view::npos) ||
                         (sv.find("wheel") != std::string_view::npos) ||
                         (sv.find("BrakeDisc") != std::string_view::npos) ||
                         (sv.find("brakedisc") != std::string_view::npos) ||
                         (sv.find("BrakeDisk") != std::string_view::npos) ||
                         (sv.find("brakedisk") != std::string_view::npos) ||
                         (sv.find("Brake_Disc") != std::string_view::npos) ||
                         (sv.find("brake_disc") != std::string_view::npos) ||
                         (sv.find("Rotor") != std::string_view::npos) ||
                         (sv.find("rotor") != std::string_view::npos);
        }
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {}
}

bool ReadSubsetDataSeh(
    uintptr_t     lodAddr,
    uintptr_t     subsetAddr,
    uint32_t      subsetIdx,
    uintptr_t     arg7Addr,
    uint8_t       animIdx,
    RawSubsetPod& outSub) noexcept {
    __try {
        const uintptr_t buffersObj = *reinterpret_cast<const uintptr_t*>(lodAddr + 0x90ULL);
        if (!ru::seh::IsPlausibleUserPtr(buffersObj)) {
            return false;
        }
        const uintptr_t vb0Obj = *reinterpret_cast<const uintptr_t*>(buffersObj + 0x08ULL);
        const uintptr_t ibObj  = *reinterpret_cast<const uintptr_t*>(buffersObj + 0x10ULL);
        if (!ru::seh::IsPlausibleUserPtr(ibObj)) {
            return false;
        }

        const uintptr_t shaderGeomArr = *reinterpret_cast<const uintptr_t*>(subsetAddr + 0x00ULL);
        if (!ru::seh::IsPlausibleUserPtr(shaderGeomArr)) {
            return false;
        }

        outSub.primCount  = *reinterpret_cast<const uint32_t*>(subsetAddr + 0x14ULL);
        outSub.startIndex = *reinterpret_cast<const uint32_t*>(subsetAddr + 0x18ULL);
        const uint32_t subsetVbOffset = *reinterpret_cast<const uint32_t*>(subsetAddr + 0x1CULL);
        outSub.primType   = *reinterpret_cast<const uint8_t*>(subsetAddr + 0x25ULL);

        if (outSub.primCount == 0u) {
            return false;
        }

        outSub.subsetBoneCnt = *reinterpret_cast<const uint8_t*>(subsetAddr + 0x27ULL);
        if (outSub.subsetBoneCnt > 0u) {
            const uintptr_t palAddr = *reinterpret_cast<const uintptr_t*>(subsetAddr + 0x28ULL);
            if (ru::seh::IsPlausibleUserPtr(palAddr)) {
                std::memcpy(outSub.bonePalette, reinterpret_cast<const void*>(palAddr), outSub.subsetBoneCnt * sizeof(uint16_t));
            } else {
                outSub.subsetBoneCnt = 0u;
            }
        }

        uintptr_t geomObj  = 0u;
        uintptr_t vb0DxObj = vb0Obj;
        uintptr_t vb1DxObj = 0u;
        outSub.streamCount = 1u;
        outSub.vb0Offset   = subsetVbOffset;
        outSub.vb1Offset   = 0u;

        if (ru::seh::IsPlausibleUserPtr(arg7Addr)) {
            uint32_t animOff = 0u;
            const uint8_t maxAnim = *reinterpret_cast<const uint8_t*>(arg7Addr + 0x18ULL);
            if (animIdx < maxAnim) {
                const uintptr_t animPtr = *reinterpret_cast<const uintptr_t*>(arg7Addr + 0x10ULL);
                if (ru::seh::IsPlausibleUserPtr(animPtr)) {
                    animOff = *reinterpret_cast<const uint32_t*>(animPtr + static_cast<size_t>(animIdx) * 4u);
                }
            }
            const uint32_t mode    = *reinterpret_cast<const uint32_t*>(arg7Addr + 0x20ULL);
            const uintptr_t secVbDx = *reinterpret_cast<const uintptr_t*>(arg7Addr + 0x00ULL);
            const uintptr_t subArr  = *reinterpret_cast<const uintptr_t*>(arg7Addr + 0x08ULL);
            const uint32_t baseOff  = *reinterpret_cast<const uint32_t*>(arg7Addr + 0x1CULL);
            uint32_t subOff = 0u;
            if (ru::seh::IsPlausibleUserPtr(subArr)) {
                subOff = *reinterpret_cast<const uint32_t*>(subArr + static_cast<size_t>(subsetIdx) * 4u);
            }
            const uint32_t secOffset = subOff + baseOff + animOff;

            if (mode == 1u && ru::seh::IsPlausibleUserPtr(secVbDx)) {
                geomObj = *reinterpret_cast<const uintptr_t*>(shaderGeomArr + 0x48ULL);
                outSub.streamCount = 2u;
                vb1DxObj = secVbDx;
                outSub.vb1Offset = secOffset;
            } else if (mode == 2u && ru::seh::IsPlausibleUserPtr(secVbDx)) {
                geomObj = *reinterpret_cast<const uintptr_t*>(shaderGeomArr + 0x00ULL);
                outSub.streamCount = 1u;
                vb0DxObj = secVbDx;
                outSub.vb0Offset = secOffset;
            } else {
                geomObj = *reinterpret_cast<const uintptr_t*>(shaderGeomArr + 0x00ULL);
            }
        } else {
            geomObj = *reinterpret_cast<const uintptr_t*>(shaderGeomArr + 0x00ULL);
        }

        if (!ru::seh::IsPlausibleUserPtr(geomObj) || !ru::seh::IsPlausibleUserPtr(vb0DxObj)) {
            return false;
        }

        std::memcpy(&outSub.geomDecl, reinterpret_cast<const void*>(geomObj + 0x15ULL), sizeof(GeometryDeclarationDesc));
        if (outSub.geomDecl.elementCount == 0u || outSub.geomDecl.elementCount > 16u ||
            outSub.geomDecl.streamCount == 0u || outSub.geomDecl.streamCount > 4u) {
            return false;
        }

        uint64_t h = 0xCBF29CE484222325ULL;
        const auto* rawBytes = reinterpret_cast<const uint8_t*>(&outSub.geomDecl);
        for (size_t k = 0u; k < sizeof(GeometryDeclarationDesc); ++k) {
            h ^= rawBytes[k];
            h *= 0x100000001B3ULL;
        }
        outSub.declHash = h;

        ID3D11Buffer* vb0Buf = *reinterpret_cast<ID3D11Buffer* const*>(vb0DxObj + kOffDxRenderBufferD3dBuf);
        ID3D11Buffer* ibBuf  = *reinterpret_cast<ID3D11Buffer* const*>(ibObj + kOffDxRenderBufferD3dBuf);
        if (vb0Buf == nullptr || ibBuf == nullptr) {
            return false;
        }
        ID3D11Buffer* vb1Buf = nullptr;
        if (outSub.streamCount == 2u) {
            vb1Buf = *reinterpret_cast<ID3D11Buffer* const*>(vb1DxObj + kOffDxRenderBufferD3dBuf);
            if (vb1Buf == nullptr) {
                return false;
            }
        }

        const uint32_t idxFlag = *reinterpret_cast<const uint32_t*>(ibObj + kOffDxRenderBufferIndexFmtFlag);
        outSub.ibFormat = (idxFlag == 0u) ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;

        vb0Buf->AddRef();
        ibBuf->AddRef();
        if (vb1Buf != nullptr) {
            vb1Buf->AddRef();
        }
        outSub.vb0 = vb0Buf;
        outSub.vb1 = vb1Buf;
        outSub.ib  = ibBuf;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        SafeRelease(outSub.vb0);
        SafeRelease(outSub.vb1);
        SafeRelease(outSub.ib);
        return false;
    }
}

bool ReadMeshFastFilterSeh(uintptr_t paramsAddr, DrawTier tier, FastMeshFilterPod& out) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(paramsAddr)) {
            return false;
        }
        const uint8_t catMask = *reinterpret_cast<const uint8_t*>(paramsAddr + kOffMeshParamsCategoryMask);
        if ((catMask & kMeshSubsetCategoryOpaque) == 0u) {
            return false;
        }
        out.worldTransformPtr = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsWorldTransform);
        if (tier != DrawTier::Rigid) {
            out.partTransformsPtr = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsPartTransforms);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadRawMeshParamsSeh(uintptr_t paramsAddr, DrawTier tier, RawMeshParamsPod& out) noexcept {
    __try {
        const uintptr_t meshObj = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsMesh);
        if (!ru::seh::IsPlausibleUserPtr(meshObj)) {
            return false;
        }
        out.meshSetRes = *reinterpret_cast<const uintptr_t*>(meshObj + 0x20ULL);
        if (!ru::seh::IsPlausibleUserPtr(out.meshSetRes)) {
            return false;
        }
        const uintptr_t meshInst = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsMeshInstance);
        if (ru::seh::IsPlausibleUserPtr(meshInst)) {
            out.matTable = *reinterpret_cast<const uintptr_t*>(meshInst + 0x10ULL);
        }
        out.lodIdx   = *reinterpret_cast<const uint8_t*>(paramsAddr + kOffMeshParamsLodIndex);
        out.animIdx  = *reinterpret_cast<const uint8_t*>(paramsAddr + kOffMeshParamsAnimIndex);
        out.arg7Addr = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsArg7);

        out.lodAddr = *reinterpret_cast<const uintptr_t*>(out.meshSetRes + 0x20ULL + static_cast<size_t>(out.lodIdx) * 8u);
        if (!ru::seh::IsPlausibleUserPtr(out.lodAddr)) {
            return false;
        }
        out.subsetCnt = *reinterpret_cast<const uint32_t*>(out.lodAddr + 0x14ULL);
        out.idxArr    = *reinterpret_cast<const uintptr_t*>(out.lodAddr + 0x18ULL);
        out.subBase   = *reinterpret_cast<const uintptr_t*>(out.lodAddr + 0x0CULL);
        if (out.subsetCnt == 0u || out.subsetCnt > 256u ||
            !ru::seh::IsPlausibleUserPtr(out.idxArr) ||
            !ru::seh::IsPlausibleUserPtr(out.subBase)) {
            return false;
        }

        out.worldTransformPtr = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsWorldTransform);
        if (ru::seh::IsPlausibleUserPtr(out.worldTransformPtr)) {
            std::memcpy(out.worldTransform, reinterpret_cast<const void*>(out.worldTransformPtr), sizeof(out.worldTransform));
            out.hasWorldTransform = true;
        }

        if (tier == DrawTier::Composite) {
            const uint16_t resFlags = *reinterpret_cast<const uint16_t*>(out.meshSetRes + 0x68ULL);
            out.usePartTransforms = ((resFlags >> 3u) & 1u) != 0u;
            const uint32_t rawParts = *reinterpret_cast<const uint32_t*>(out.lodAddr + 0x98ULL);
            out.partCount         = std::min(rawParts, kMaxCompositeParts);
            out.partTransformsPtr = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsPartTransforms);
            out.partVisPtr        = *reinterpret_cast<const uintptr_t*>(out.lodAddr + 0xACULL);
            std::memcpy(out.paramVis, reinterpret_cast<const void*>(paramsAddr + kOffMeshParamsBoneOrVisCount), sizeof(out.paramVis));
        } else if (tier == DrawTier::Skinned) {
            const uint32_t rawBones = *reinterpret_cast<const uint32_t*>(paramsAddr + kOffMeshParamsBoneOrVisCount);
            out.boneCount         = std::min(rawBones, kMaxSkinnedBones);
            out.partTransformsPtr = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsPartTransforms);
            out.prevBonesPtr      = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsPrevBoneMatrices);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadFloatArraySeh(uintptr_t srcAddr, float* dst, size_t floatCount) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(srcAddr) || dst == nullptr || floatCount == 0u) {
            return false;
        }
        std::memcpy(dst, reinterpret_cast<const void*>(srcAddr), floatCount * sizeof(float));
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadSubsetIndexAndVisibilitySeh(
    uintptr_t       idxArr,
    uint32_t        idx,
    DrawTier        tier,
    uintptr_t       partVisPtr,
    const uint64_t  paramVis[3],
    uint8_t&        outSubsetIdx,
    uint64_t        outSubPartMask[3]) noexcept {
    outSubPartMask[0] = 0ULL;
    outSubPartMask[1] = 0ULL;
    outSubPartMask[2] = 0ULL;
    __try {
        outSubsetIdx = *reinterpret_cast<const uint8_t*>(idxArr + idx);
        if (tier == DrawTier::Composite && ru::seh::IsPlausibleUserPtr(partVisPtr)) {
            const uint64_t* masks = reinterpret_cast<const uint64_t*>(partVisPtr + static_cast<size_t>(outSubsetIdx) * 24u);
            if (((masks[0] & paramVis[0]) | (masks[1] & paramVis[1]) | (masks[2] & paramVis[2])) == 0ULL) {
                return false;
            }
            outSubPartMask[0] = masks[0];
            outSubPartMask[1] = masks[1];
            outSubPartMask[2] = masks[2];
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void ReadDeformSrvsSeh(
    uintptr_t                  tex1Addr,
    uintptr_t                  tex2Addr,
    ID3D11ShaderResourceView*& outSrv1,
    ID3D11ShaderResourceView*& outSrv2) noexcept {
    __try {
        if (ru::seh::IsPlausibleUserPtr(tex1Addr)) {
            ID3D11ShaderResourceView* s1 = *reinterpret_cast<ID3D11ShaderResourceView* const*>(tex1Addr + kOffDx11TextureSrv);
            if (s1 != nullptr) {
                s1->AddRef();
                outSrv1 = s1;
            }
        }
        if (ru::seh::IsPlausibleUserPtr(tex2Addr)) {
            ID3D11ShaderResourceView* s2 = *reinterpret_cast<ID3D11ShaderResourceView* const*>(tex2Addr + kOffDx11TextureSrv);
            if (s2 != nullptr) {
                s2->AddRef();
                outSrv2 = s2;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {}
}

uint64_t HashStaticWorldTransformKey(uintptr_t meshSetRes, const float worldTransform[16]) noexcept {
    uint64_t h = HashCombine64(0x9E3779B97F4A7C15ULL, static_cast<uint64_t>(meshSetRes));
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 3; ++c) {
            float v = worldTransform[r * 4 + c];
            if (v == 0.0f) {
                v = 0.0f;
            }
            uint32_t bits = 0u;
            std::memcpy(&bits, &v, sizeof(bits));
            h = HashCombine64(h, static_cast<uint64_t>(bits));
        }
    }
    return h;
}

bool CaptureMeshDrawParams(
    uintptr_t             paramsAddr,
    DrawTier              tier,
    const ActiveProcAnim* procAnim,
    CapturedDraw&         outDraw) noexcept {
    FastMeshFilterPod filter{};
    if (!ReadMeshFastFilterSeh(paramsAddr, tier, filter)) {
        return false;
    }

    // Resolve a persistent entity key before chasing mesh/LOD pointers or copying
    // transforms so static world geometry exits after 1-2 flat probes.
    uint64_t  baseKey                = 0ULL;
    bool      resolvedDynamic        = false;
    bool      useProcStaticKey       = false;
    bool      hasVehicleDeform       = false;
    uintptr_t deformTex1             = 0u;
    uintptr_t deformTex2             = 0u;
    bool      hasSkinnedOriginOffset = false;
    float     skinnedOriginOffset[3]{};

    if (filter.worldTransformPtr != 0u || filter.partTransformsPtr != 0u) {
        uint8_t  bestKind = kDynPtrKindNone;
        uint32_t bestIdx  = 0u;
        AcquireSRWLockShared(&g_dynPtrTable->lock);
        if (filter.worldTransformPtr != 0u) {
            uint8_t  kW = kDynPtrKindNone;
            uint32_t iW = 0u;
            if (g_dynPtrTable->FindLocked(filter.worldTransformPtr, kW, iW) &&
                kW != kDynPtrKindDebris && kW != kDynPtrKindSkinned) {
                bestKind = kW;
                bestIdx  = iW;
            }
        }
        if (bestKind != kDynPtrKindVehicle &&
            filter.partTransformsPtr != 0u &&
            filter.partTransformsPtr != filter.worldTransformPtr) {
            uint8_t  kP = kDynPtrKindNone;
            uint32_t iP = 0u;
            if (g_dynPtrTable->FindLocked(filter.partTransformsPtr, kP, iP) &&
                (bestKind == kDynPtrKindNone || kP < bestKind)) {
                bestKind = kP;
                bestIdx  = iP;
            }
        }

        if (bestKind == kDynPtrKindVehicle && bestIdx < g_dynPtrTable->vehiclePool.size()) {
            const VehicleRenderContext& vc = g_dynPtrTable->vehiclePool[bestIdx];
            if (vc.hasStableEntity) {
                baseKey              = vc.stableKey;
                outDraw.keySource    = 1u;
                outDraw.hasChassis   = true;
                std::memcpy(outDraw.currChassis, vc.currChassis, sizeof(vc.currChassis));
                outDraw.deformEnable = vc.deformEnable;
                std::memcpy(outDraw.deformScale, vc.deformScale, sizeof(vc.deformScale));
                std::memcpy(outDraw.deformOffset, vc.deformOffset, sizeof(vc.deformOffset));
                if (vc.deformEnable) {
                    hasVehicleDeform = true;
                    deformTex1       = vc.deformTex1;
                    deformTex2       = vc.deformTex2;
                }
                resolvedDynamic = true;
            }
        } else if (bestKind == kDynPtrKindSkinned && bestIdx < g_dynPtrTable->skinnedPool.size()) {
            const SkinnedPoseContext& sc = g_dynPtrTable->skinnedPool[bestIdx];
            baseKey                = sc.stableKey;
            outDraw.keySource      = 6u;
            hasSkinnedOriginOffset = sc.hasOriginOffset;
            if (sc.hasOriginOffset) {
                skinnedOriginOffset[0] = sc.originOffset[0];
                skinnedOriginOffset[1] = sc.originOffset[1];
                skinnedOriginOffset[2] = sc.originOffset[2];
            }
            resolvedDynamic = true;
        } else if (bestKind == kDynPtrKindVeg && bestIdx < g_dynPtrTable->vegPool.size()) {
            const CullVegInfo& veg = g_dynPtrTable->vegPool[bestIdx];
            baseKey            = veg.stableKey;
            outDraw.keySource  = 3u;
            outDraw.wiggleMode = veg.wiggleMode;
            std::memcpy(outDraw.animParams, veg.animParams, sizeof(outDraw.animParams));
            std::memcpy(outDraw.windParams, veg.windParams, sizeof(outDraw.windParams));
            resolvedDynamic = true;
        } else if (bestKind == kDynPtrKindDebris && bestIdx < g_dynPtrTable->keyPool.size()) {
            baseKey           = g_dynPtrTable->keyPool[bestIdx];
            outDraw.keySource = 4u;
            resolvedDynamic   = true;
        } else if (bestKind == kDynPtrKindCullKey && bestIdx < g_dynPtrTable->keyPool.size()) {
            baseKey           = g_dynPtrTable->keyPool[bestIdx];
            outDraw.keySource = 5u;
            resolvedDynamic   = true;
        }
        ReleaseSRWLockShared(&g_dynPtrTable->lock);
    }

    if (!resolvedDynamic && filter.worldTransformPtr > 0x10ULL) {
        const uintptr_t entPtr = g_primTable.Lookup(filter.worldTransformPtr - 0x10ULL);
        if (entPtr != 0u) {
            baseKey           = static_cast<uint64_t>(entPtr);
            outDraw.keySource = 2u;
            resolvedDynamic   = true;
        }
    }

    if (!resolvedDynamic) {
        if (procAnim != nullptr && procAnim->mode != 0u) {
            outDraw.keySource = 3u;
            useProcStaticKey  = true;
            resolvedDynamic   = true;
        } else {
            return false;
        }
    }

    RawMeshParamsPod raw{};
    if (!ReadRawMeshParamsSeh(paramsAddr, tier, raw)) {
        return false;
    }

    if (useProcStaticKey) {
        if (!raw.hasWorldTransform) {
            return false;
        }
        outDraw.stableKey = HashStaticWorldTransformKey(raw.meshSetRes, raw.worldTransform);
    } else {
        outDraw.stableKey = HashCombine64(baseKey, raw.meshSetRes);
    }

    if (outDraw.wiggleMode == 0u && procAnim != nullptr && procAnim->mode != 0u) {
        outDraw.wiggleMode = procAnim->mode;
        std::memcpy(outDraw.animParams, procAnim->animParams, sizeof(outDraw.animParams));
        std::memcpy(outDraw.windParams, procAnim->animDir, sizeof(outDraw.windParams));
    }

    if (hasVehicleDeform) {
        ReadDeformSrvsSeh(deformTex1, deformTex2, outDraw.deformSrv1, outDraw.deformSrv2);
    }

    outDraw.tier              = tier;
    outDraw.worldTransformPtr = raw.worldTransformPtr;
    outDraw.partTransformsPtr = raw.partTransformsPtr;
    outDraw.hasWorldTransform = raw.hasWorldTransform;
    std::memcpy(outDraw.worldTransform, raw.worldTransform, sizeof(outDraw.worldTransform));
    outDraw.usePartTransforms = raw.usePartTransforms;
    outDraw.partCount         = raw.partCount;
    std::memcpy(outDraw.partVisMask, raw.paramVis, sizeof(outDraw.partVisMask));
    outDraw.boneCount         = 0u;

    if (tier == DrawTier::Composite) {
        if (raw.usePartTransforms && raw.partCount > 0u &&
            ru::seh::IsPlausibleUserPtr(raw.partTransformsPtr)) {
            outDraw.partTransforms.resize(static_cast<size_t>(raw.partCount) * 12u);
            if (!ReadFloatArraySeh(raw.partTransformsPtr, outDraw.partTransforms.data(), outDraw.partTransforms.size())) {
                outDraw.partTransforms.clear();
                outDraw.usePartTransforms = false;
            }
        } else {
            outDraw.usePartTransforms = false;
        }
    } else if (tier == DrawTier::Skinned && raw.boneCount > 0u &&
               ru::seh::IsPlausibleUserPtr(raw.partTransformsPtr)) {
        outDraw.currBones.resize(static_cast<size_t>(raw.boneCount) * 12u);
        if (!ReadFloatArraySeh(raw.partTransformsPtr, outDraw.currBones.data(), outDraw.currBones.size())) {
            outDraw.currBones.clear();
        } else {
            outDraw.boneCount       = raw.boneCount;
            outDraw.hasOriginOffset = hasSkinnedOriginOffset;
            if (hasSkinnedOriginOffset) {
                outDraw.originOffset[0] = skinnedOriginOffset[0];
                outDraw.originOffset[1] = skinnedOriginOffset[1];
                outDraw.originOffset[2] = skinnedOriginOffset[2];
            }
            if (ru::seh::IsPlausibleUserPtr(raw.prevBonesPtr)) {
                outDraw.prevBones.resize(static_cast<size_t>(raw.boneCount) * 12u);
                if (ReadFloatArraySeh(raw.prevBonesPtr, outDraw.prevBones.data(), outDraw.prevBones.size())) {
                    outDraw.hasPrevBones = true;
                } else {
                    outDraw.prevBones.clear();
                }
            }
        }
    }

    for (uint32_t i = 0u; i < raw.subsetCnt; ++i) {
        uint8_t  subsetIdx = 0u;
        uint64_t subPartMask[3]{};
        if (!ReadSubsetIndexAndVisibilitySeh(raw.idxArr, i, tier, raw.partVisPtr, raw.paramVis, subsetIdx, subPartMask)) {
            continue;
        }
        const uintptr_t subsetAddr = raw.subBase + static_cast<size_t>(subsetIdx) * 0xC0ULL;
        RawSubsetPod rsub{};
        if (!ReadSubsetDataSeh(raw.lodAddr, subsetAddr, subsetIdx, raw.arg7Addr, raw.animIdx, rsub)) {
            continue;
        }
        CapturedSubset sub{};
        sub.vb0           = rsub.vb0;
        sub.vb1           = rsub.vb1;
        sub.ib            = rsub.ib;
        sub.ibFormat      = rsub.ibFormat;
        sub.vb0Offset     = rsub.vb0Offset;
        sub.vb1Offset     = rsub.vb1Offset;
        sub.primCount     = rsub.primCount;
        sub.startIndex    = rsub.startIndex;
        sub.primType      = rsub.primType;
        sub.streamCount   = rsub.streamCount;
        bool isWheel       = false;
        bool isAlphaTested = true;
        ReadSubsetMaterialFlagsSeh(subsetAddr, raw.matTable, outDraw.hasChassis, isWheel, isAlphaTested);
        if (outDraw.hasChassis && isWheel) {
            outDraw.wheelPartMask[0] |= subPartMask[0];
            outDraw.wheelPartMask[1] |= subPartMask[1];
            outDraw.wheelPartMask[2] |= subPartMask[2];
        }
        sub.isWheelSubset = isWheel;
        sub.isAlphaTested = isAlphaTested;
        sub.subsetBoneCnt = rsub.subsetBoneCnt;
        if (rsub.subsetBoneCnt > 0u) {
            sub.bonePalette.assign(rsub.bonePalette, rsub.bonePalette + rsub.subsetBoneCnt);
        }
        sub.geomDecl      = rsub.geomDecl;
        sub.declHash      = rsub.declHash;
        outDraw.subsets.push_back(std::move(sub));
    }

    if (outDraw.subsets.empty()) {
        ReleaseCapturedDrawResources(outDraw);
        return false;
    }

    return true;
}

void EnqueueCapturedDraw(uintptr_t drawListAddr, CapturedDraw&& draw) noexcept {
    ThreadCaptureState* state = GetThreadCaptureState(true);
    if (state != nullptr) {
        OpenDrawListSlot* slot = state->FindOrAllocOpenSlot(drawListAddr);
        if (slot != nullptr) {
            slot->draws.push_back(std::move(draw));
            return;
        }
    }
    ReleaseCapturedDrawResources(draw);
}

// ---------------------------------------------------------------------------
// InputLayout Cache & Stage B Draw Dispatch
// ---------------------------------------------------------------------------

ID3D11InputLayout* GetOrCreateInputLayout(
    ID3D11Device*                  dev,
    uint64_t                       vsKey,
    ID3DBlob*                      vsBlob,
    const GeometryDeclarationDesc& decl,
    uint64_t                       declHash,
    const char* const*             usageSemanticNames,
    const uint8_t*                 usageSemanticIndices,
    const uint8_t*                 usageIds,
    size_t                         usageCount) noexcept {
    const uint64_t cacheKey = HashCombine64(vsKey, declHash);
    auto it = g_shaders->inputLayouts.find(cacheKey);
    if (it != g_shaders->inputLayouts.end()) {
        return it->second;
    }

    std::vector<D3D11_INPUT_ELEMENT_DESC> elems;
    elems.reserve(usageCount);
    for (size_t u = 0u; u < usageCount; ++u) {
        const uint8_t wantUsage = usageIds[u];
        for (uint8_t e = 0u; e < decl.elementCount; ++e) {
            if (decl.elements[e].usage == wantUsage) {
                const uint8_t stream = decl.elements[e].stream;
                if (stream >= decl.streamCount) {
                    continue;
                }
                const bool instanced = (decl.streams[stream].classification == 1u);
                D3D11_INPUT_ELEMENT_DESC desc{};
                desc.SemanticName         = usageSemanticNames[u];
                desc.SemanticIndex        = usageSemanticIndices[u];
                desc.Format               = MapVertexElementFormatToDxgi(decl.elements[e].format);
                desc.InputSlot            = stream;
                desc.AlignedByteOffset    = decl.elements[e].offset;
                desc.InputSlotClass       = instanced ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA;
                desc.InstanceDataStepRate = instanced ? 1u : 0u;
                elems.push_back(desc);
                break;
            }
        }
    }

    if (elems.empty() || vsBlob == nullptr) {
        return nullptr;
    }

    ID3D11InputLayout* il = nullptr;
    if (FAILED(dev->CreateInputLayout(
            elems.data(),
            static_cast<UINT>(elems.size()),
            vsBlob->GetBufferPointer(),
            vsBlob->GetBufferSize(),
            &il))) {
        return nullptr;
    }
    g_shaders->inputLayouts[cacheKey] = il;
    return il;
}

bool DeclHasUsage(const GeometryDeclarationDesc& decl, uint8_t usage, DXGI_FORMAT* outFmt = nullptr) noexcept {
    for (uint8_t e = 0u; e < decl.elementCount; ++e) {
        if (decl.elements[e].usage == usage) {
            if (outFmt != nullptr) {
                *outFmt = MapVertexElementFormatToDxgi(decl.elements[e].format);
            }
            return true;
        }
    }
    return false;
}

bool DeclHasUsageOnStream(
    const GeometryDeclarationDesc& decl,
    uint8_t                        usage,
    uint8_t                        activeStreams,
    DXGI_FORMAT*                   outFmt = nullptr) noexcept {
    for (uint8_t e = 0u; e < decl.elementCount; ++e) {
        if (decl.elements[e].usage == usage && decl.elements[e].stream < activeStreams) {
            if (outFmt != nullptr) {
                *outFmt = MapVertexElementFormatToDxgi(decl.elements[e].format);
            }
            return true;
        }
    }
    return false;
}

struct StageBPipeCache {
    ID3D11VertexShader*      vs   = nullptr;
    ID3D11InputLayout*       il   = nullptr;
    ID3D11PixelShader*       ps   = nullptr;
    ID3D11Buffer*            cb1  = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
};

void BindStageBCb1(ID3D11DeviceContext* ctx, StageBPipeCache& cache, ID3D11Buffer* cb1) noexcept {
    if (cache.cb1 != cb1) {
        ctx->VSSetConstantBuffers(1u, 1u, &cb1);
        cache.cb1 = cb1;
    }
}

void BindSubsetStreamsAndDraw(
    ID3D11DeviceContext*  ctx,
    StageBPipeCache&      cache,
    const CapturedSubset& sub,
    ID3D11VertexShader*   vs,
    ID3D11InputLayout*    il,
    ID3D11PixelShader*    ps) noexcept {
    if (vs == nullptr || il == nullptr || ps == nullptr) {
        return;
    }
    if (cache.il != il) {
        ctx->IASetInputLayout(il);
        cache.il = il;
    }
    if (cache.vs != vs) {
        ctx->VSSetShader(vs, nullptr, 0u);
        cache.vs = vs;
    }
    if (cache.ps != ps) {
        ctx->PSSetShader(ps, nullptr, 0u);
        cache.ps = ps;
    }
    const D3D11_PRIMITIVE_TOPOLOGY topo = MapPrimitiveTypeToTopology(sub.primType);
    if (cache.topo != topo) {
        ctx->IASetPrimitiveTopology(topo);
        cache.topo = topo;
    }

    ID3D11Buffer* bufs[2]   = { sub.vb0, sub.vb1 };
    UINT          strides[2]{ sub.geomDecl.streams[0].stride, (sub.streamCount > 1u && sub.geomDecl.streamCount > 1u) ? sub.geomDecl.streams[1].stride : 0u };
    UINT          offsets[2]{ sub.vb0Offset, sub.vb1Offset };
    ctx->IASetVertexBuffers(0u, sub.streamCount, bufs, strides, offsets);
    ctx->IASetIndexBuffer(sub.ib, sub.ibFormat, 0u);
    ctx->DrawIndexed(ComputeIndexCountFromPrimitives(sub.primType, sub.primCount), sub.startIndex, 0);
}

bool IsWithinProcAnimRange(const CapturedDraw& d, const double currCamPos[3]) noexcept {
    if (!d.hasWorldTransform) {
        return true;
    }
    const double dx = static_cast<double>(d.worldTransform[12]) - currCamPos[0];
    const double dy = static_cast<double>(d.worldTransform[13]) - currCamPos[1];
    const double dz = static_cast<double>(d.worldTransform[14]) - currCamPos[2];
    return (dx * dx + dy * dy + dz * dz) <= static_cast<double>(kMaxProcAnimMvDistSq);
}

bool IsProcAnimActive(uint8_t mode, const float animP[4], const float windP[4]) noexcept {
    if (mode == 1u) {
        const float wLenSq = windP[0] * windP[0] + windP[1] * windP[1] + windP[2] * windP[2];
        return wLenSq > 1e-10f && (std::fabs(animP[3]) > 1e-6f || std::fabs(animP[2]) > 1e-6f);
    }
    if (mode == 2u) {
        const float wLenSq = windP[0] * windP[0] + windP[1] * windP[1] + windP[2] * windP[2];
        return wLenSq > 1e-10f && std::fabs(animP[2]) > 1e-6f;
    }
    if (mode == 3u) {
        return std::fabs(animP[2]) > 1e-6f || std::fabs(animP[3]) > 1e-6f;
    }
    return false;
}

bool ProcAnimChanged(
    uint8_t     mode,
    const float currAnim[4],
    const float prevAnim[4],
    const float currWind[4],
    const float prevWind[4]) noexcept {
    if (mode == 0u) {
        return false;
    }
    constexpr float kAnimEps = 1e-6f;
    for (int i = 0; i < 4; ++i) {
        if (std::fabs(currAnim[i] - prevAnim[i]) > kAnimEps ||
            std::fabs(currWind[i] - prevWind[i]) > kAnimEps) {
            return true;
        }
    }
    return false;
}

void PrepareProcAnimWindow(
    const CapturedDraw&       d,
    const PrevTransformEntry& entry,
    bool                      firstSeen,
    float                     currWindTime,
    float                     prevWindTime,
    float                     outCurrWind[4],
    float                     outPrevWind[4],
    float                     outCurrAnim[4],
    float                     outPrevAnim[4],
    bool&                     outActive,
    bool&                     outChanged,
    bool&                     outUsedVegClock) noexcept {
    std::memcpy(outCurrWind, d.windParams, sizeof(d.windParams));
    std::memcpy(outCurrAnim, d.animParams, sizeof(d.animParams));
    outUsedVegClock = (d.wiggleMode != 0u && d.keySource == 3u && d.windParams[3] == 0.0f);
    if (outUsedVegClock) {
        outCurrWind[3] = currWindTime;
    }
    outActive = IsProcAnimActive(d.wiggleMode, outCurrAnim, outCurrWind);
    if (!outActive) {
        std::memcpy(outPrevWind, outCurrWind, sizeof(d.windParams));
        std::memcpy(outPrevAnim, outCurrAnim, sizeof(d.animParams));
        outChanged = false;
        return;
    }
    if (!firstSeen && entry.hasPrevWind) {
        std::memcpy(outPrevWind, entry.prevWindParams, sizeof(entry.prevWindParams));
        std::memcpy(outPrevAnim, entry.prevAnimParams, sizeof(entry.prevAnimParams));
        if (outUsedVegClock && outCurrWind[3] < outPrevWind[3] - (kWindWrapPeriod * 0.5f)) {
            outCurrWind[3] += kWindWrapPeriod;
        }
        outChanged = ProcAnimChanged(d.wiggleMode, outCurrAnim, outPrevAnim, outCurrWind, outPrevWind);
    } else {
        std::memcpy(outPrevWind, outCurrWind, sizeof(d.windParams));
        if (outUsedVegClock) {
            outPrevWind[3] = prevWindTime;
        }
        std::memcpy(outPrevAnim, outCurrAnim, sizeof(d.animParams));
        outChanged = outUsedVegClock && (std::fabs(outCurrWind[3] - outPrevWind[3]) > 1e-6f);
    }
}

void StorePrevProcAnimState(
    PrevTransformEntry& entry,
    bool                procActive,
    bool                usedVegClock,
    const float         currAnim[4],
    const float         currWind[4]) noexcept {
    if (procActive) {
        std::memcpy(entry.prevAnimParams, currAnim, sizeof(entry.prevAnimParams));
        std::memcpy(entry.prevWindParams, currWind, sizeof(entry.prevWindParams));
        if (usedVegClock) {
            entry.prevWindParams[3] = std::fmod(currWind[3], kWindWrapPeriod);
        }
        entry.hasPrevWind = true;
    } else {
        entry.hasPrevWind = false;
    }
}

void RenderStageBForView(
    ID3D11Device*        dev,
    ID3D11DeviceContext* ctx,
    PerViewResources&    v,
    uintptr_t            drawViewOutputAddr,
    const double         currCamPos[3],
    const double         prevCamPos[3],
    const ViewCB&        viewCb,
    float                currWindTime,
    float                prevWindTime,
    bool                 tagDebug,
    bool                 hasDepthShell) noexcept {
    const uint32_t frameId = v.frameCounter;

    if (tagDebug && v.dynTagRtv != nullptr) {
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        ctx->ClearRenderTargetView(v.dynTagRtv, zero);
    }

    std::vector<uintptr_t> listPtrs;
    AcquireSRWLockShared(&g_drawRegistry->lock);
    auto vit = g_drawRegistry->activeViewDrawLists.find(drawViewOutputAddr);
    if (vit != g_drawRegistry->activeViewDrawLists.end()) {
        listPtrs = vit->second.lists;
    }
    ReleaseSRWLockShared(&g_drawRegistry->lock);

    if (listPtrs.empty()) {
        return;
    }

    UpdateConstantBuffer(ctx, g_shaders->cbView, viewCb);
    ID3D11Buffer* viewBuf = g_shaders->cbView;
    ctx->VSSetConstantBuffers(0u, 1u, &viewBuf);

    ID3D11PixelShader* const psOpaque = g_shaders->psVel[tagDebug ? 1u : 0u];
    ID3D11PixelShader* const psShell  = g_shaders->psVel[(tagDebug ? 1u : 0u) | (hasDepthShell ? 2u : 0u)];
    ctx->OMSetDepthStencilState(g_shaders->dssEqualZero, 0u);
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(g_shaders->bsOpaque, blendFactor, 0xFFFFFFFFu);
    ctx->RSSetState(g_shaders->rsCullNone);
    StageBPipeCache pipeCache{};

    uint32_t matchedLists     = 0u;
    uint32_t submittedDraws   = 0u;
    uint32_t submittedSubsets = 0u;
    uint32_t rigidDraws       = 0u;
    uint32_t compDraws        = 0u;
    uint32_t skinDraws        = 0u;
    uint32_t skinSubsets      = 0u;
    uint32_t sampleSkinBones  = 0u;
    uint32_t sampleSkinKeySrc = 0u;
    float    sampleSkinDelta  = 0.0f;
    uint32_t sampleIdxFmt     = 0u;

    for (uintptr_t dlPtr : listPtrs) {
        std::shared_ptr<FinishedDrawListData> dlData;
        AcquireSRWLockShared(&g_drawRegistry->lock);
        auto dit = g_drawRegistry->finishedDrawLists.find(dlPtr);
        if (dit != g_drawRegistry->finishedDrawLists.end() && dit->second != nullptr) {
            dlData = dit->second;
            dlData->consumed.store(true, std::memory_order_release);
        }
        ReleaseSRWLockShared(&g_drawRegistry->lock);

        if (dlData == nullptr) {
            continue;
        }
        ++matchedLists;
        const std::vector<CapturedDraw>& draws = dlData->draws;

        for (const CapturedDraw& d : draws) {
            if (d.subsets.empty()) {
                continue;
            }

            auto& entry = v.prevTransforms[d.stableKey];
            const bool firstSeen = (entry.lastSeenFrame == 0u);
            entry.lastSeenFrame = frameId;

            float currWind[4]{};
            float prevWind[4]{};
            float currAnim[4]{};
            float prevAnim[4]{};
            bool  procActive   = false;
            bool  animChanged  = false;
            bool  usedVegClock = false;
            PrepareProcAnimWindow(
                d, entry, firstSeen, currWindTime, prevWindTime,
                currWind, prevWind, currAnim, prevAnim,
                procActive, animChanged, usedVegClock);

            if (d.tier == DrawTier::Rigid && !d.hasChassis && !d.deformEnable) {
                if (!d.hasWorldTransform) {
                    continue;
                }
                const bool transformChanged = !firstSeen && !Matrices4x4LinearNearlyEqual(d.worldTransform, entry.worldTransform);
                if (!transformChanged && animChanged && !IsWithinProcAnimRange(d, currCamPos)) {
                    animChanged = false;
                }
                if (!transformChanged && !animChanged) {
                    std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                    StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                    continue;
                }

                const float* prevWorldPtr = firstSeen ? d.worldTransform : entry.worldTransform;

                RigidCB rcb{};
                MakeCameraRelative4x4(d.worldTransform, currCamPos, rcb.currCrWorld);
                MakeCameraRelative4x4(prevWorldPtr, prevCamPos, rcb.prevCrWorld);
                rcb.currCamPos[0] = static_cast<float>(currCamPos[0]);
                rcb.currCamPos[1] = static_cast<float>(currCamPos[1]);
                rcb.currCamPos[2] = static_cast<float>(currCamPos[2]);
                rcb.prevCamPos[0] = static_cast<float>(prevCamPos[0]);
                rcb.prevCamPos[1] = static_cast<float>(prevCamPos[1]);
                rcb.prevCamPos[2] = static_cast<float>(prevCamPos[2]);
                std::memcpy(rcb.windParamsCurr, currWind, sizeof(rcb.windParamsCurr));
                std::memcpy(rcb.windParamsPrev, prevWind, sizeof(rcb.windParamsPrev));
                std::memcpy(rcb.animParamsCurr, currAnim, sizeof(rcb.animParamsCurr));
                std::memcpy(rcb.animParamsPrev, prevAnim, sizeof(rcb.animParamsPrev));
                rcb.procAnimMode = procActive ? static_cast<uint32_t>(d.wiggleMode) : 0u;

                std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);

                UpdateConstantBuffer(ctx, g_shaders->cbRigid, rcb);
                BindStageBCb1(ctx, pipeCache, g_shaders->cbRigid);

                uint32_t drawSubsets = 0u;
                for (const CapturedSubset& sub : d.subsets) {
                    const bool instanced   = DeclHasUsageOnStream(sub.geomDecl, kUsageWorldTrans1, sub.streamCount);
                    const bool hasColor0   = DeclHasUsage(sub.geomDecl, kUsageColor0);
                    const bool hasBrInfo   = DeclHasUsage(sub.geomDecl, kUsageBranchInfo);
                    const bool hasProcAnim = procActive && (hasColor0 || hasBrInfo);
                    if (!transformChanged && !hasProcAnim) {
                        continue;
                    }
                    const uint32_t vsIdx =
                        (instanced ? 1u : 0u) |
                        (hasProcAnim ? 2u : 0u);

                    std::array<const char*, 6> names{};
                    std::array<uint8_t, 6>     semIdx{};
                    std::array<uint8_t, 6>     usg{};
                    size_t cnt = 0u;
                    names[cnt] = "POSITION"; semIdx[cnt] = 0u; usg[cnt] = kUsagePos; ++cnt;
                    if (instanced) {
                        names[cnt] = "TEXCOORD"; semIdx[cnt] = 1u; usg[cnt] = kUsageWorldTrans1; ++cnt;
                        names[cnt] = "TEXCOORD"; semIdx[cnt] = 2u; usg[cnt] = kUsageWorldTrans2; ++cnt;
                        names[cnt] = "TEXCOORD"; semIdx[cnt] = 3u; usg[cnt] = kUsageWorldTrans3; ++cnt;
                    }
                    if (hasProcAnim) {
                        const uint8_t normUsage = DeclHasUsage(sub.geomDecl, kUsageNormal) ? kUsageNormal : kUsagePos;
                        names[cnt] = "NORMAL"; semIdx[cnt] = 0u; usg[cnt] = normUsage; ++cnt;
                        names[cnt] = "COLOR";  semIdx[cnt] = 0u; usg[cnt] = hasBrInfo ? kUsageBranchInfo : kUsageColor0; ++cnt;
                    }

                    const ShaderAssets::VsBlobPair* vsPair = EnsureRigidVs(dev, vsIdx);
                    if (vsPair == nullptr) {
                        continue;
                    }
                    ID3D11InputLayout* il = GetOrCreateInputLayout(
                        dev, 0x100ULL + vsIdx, vsPair->blob, sub.geomDecl, sub.declHash,
                        names.data(), semIdx.data(), usg.data(), cnt);
                    ID3D11PixelShader* const subPs = (d.wiggleMode != 0u && sub.isAlphaTested) ? psShell : psOpaque;
                    BindSubsetStreamsAndDraw(ctx, pipeCache, sub, vsPair->vs, il, subPs);
                    if (il != nullptr) {
                        ++submittedSubsets;
                        ++drawSubsets;
                    }
                }
                if (drawSubsets > 0u) {
                    ++rigidDraws;
                    ++submittedDraws;
                }
            } else if (d.tier == DrawTier::Composite || d.hasChassis || d.deformEnable) {
                const float* prevWorldPtr   = firstSeen ? d.worldTransform : entry.worldTransform;
                const float* prevPartPtr    = (firstSeen || entry.packedMats.size() != d.partTransforms.size())
                    ? d.partTransforms.data()
                    : entry.packedMats.data();
                const float* prevChassisPtr = (firstSeen || !entry.hasChassis) ? d.currChassis : entry.chassisTransform;

                bool anyTransformChanged = false;
                if (!firstSeen) {
                    if (d.hasWorldTransform && !Matrices4x4LinearNearlyEqual(d.worldTransform, prevWorldPtr)) {
                        anyTransformChanged = true;
                    }
                    if (d.usePartTransforms && !d.partTransforms.empty() &&
                        !MatricesNearlyEqual(d.partTransforms.data(), prevPartPtr, d.partTransforms.size())) {
                        anyTransformChanged = true;
                    }
                }
                if (!anyTransformChanged && animChanged && !IsWithinProcAnimRange(d, currCamPos)) {
                    animChanged = false;
                }
                if (!anyTransformChanged && !animChanged && !d.deformEnable && !entry.hasPrevDeform) {
                    std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                    entry.packedMats = d.partTransforms;
                    if (d.hasChassis) {
                        std::memcpy(entry.chassisTransform, d.currChassis, sizeof(d.currChassis));
                        entry.hasChassis = true;
                    }
                    StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                    continue;
                }

                CompositeCB ccb{};
                ccb.chassisDelta[0][0] = 1.0f;
                ccb.chassisDelta[1][1] = 1.0f;
                ccb.chassisDelta[2][2] = 1.0f;
                ccb.chassisDelta[3][3] = 1.0f;
                if (d.hasWorldTransform) {
                    MakeCameraRelative4x4(d.worldTransform, currCamPos, ccb.currCrWorld);
                    MakeCameraRelative4x4(prevWorldPtr, prevCamPos, ccb.prevCrWorld);
                }
                if (d.hasChassis) {
                    double currChRel[4][4]{}, prevChRel[4][4]{}, invCurrCh[4][4]{}, delta[4][4]{};
                    for (int r = 0; r < 4; ++r) {
                        for (int c = 0; c < 3; ++c) {
                            currChRel[r][c] = static_cast<double>(d.currChassis[r * 4 + c]);
                            prevChRel[r][c] = static_cast<double>(prevChassisPtr[r * 4 + c]);
                        }
                        currChRel[r][3] = (r == 3) ? 1.0 : 0.0;
                        prevChRel[r][3] = (r == 3) ? 1.0 : 0.0;
                    }
                    for (int c = 0; c < 3; ++c) {
                        currChRel[3][c] -= currCamPos[c];
                        prevChRel[3][c] -= prevCamPos[c];
                    }
                    if (InvertMat4d(currChRel, invCurrCh)) {
                        MulMat4d(invCurrCh, prevChRel, delta);
                        for (int r = 0; r < 4; ++r) {
                            for (int c = 0; c < 4; ++c) {
                                ccb.chassisDelta[r][c] = static_cast<float>(delta[r][c]);
                            }
                        }
                    }
                }
                const bool hasCurrDeform = d.deformEnable && (d.deformSrv1 != nullptr);
                ccb.usePartTransforms = (d.usePartTransforms && d.partCount > 0u) ? d.partCount : 0u;
                ccb.deformScale[0]    = d.deformScale[0];
                ccb.deformScale[1]    = d.deformScale[1];
                ccb.deformScale[2]    = d.deformScale[2];
                ccb.deformScale[3]    = hasCurrDeform ? 1.0f : 0.0f;
                ccb.deformOffset[0]   = d.deformOffset[0];
                ccb.deformOffset[1]   = d.deformOffset[1];
                ccb.deformOffset[2]   = d.deformOffset[2];
                ccb.deformOffset[3]   = 1.0f;
                std::memcpy(ccb.windParamsCurr, currWind, sizeof(ccb.windParamsCurr));
                std::memcpy(ccb.windParamsPrev, prevWind, sizeof(ccb.windParamsPrev));
                std::memcpy(ccb.animParamsCurr, currAnim, sizeof(ccb.animParamsCurr));
                std::memcpy(ccb.animParamsPrev, prevAnim, sizeof(ccb.animParamsPrev));

                ccb.partVisMask[0] = static_cast<uint32_t>(d.partVisMask[0] & 0xFFFFFFFFULL);
                ccb.partVisMask[1] = static_cast<uint32_t>(d.partVisMask[0] >> 32u);
                ccb.partVisMask[2] = static_cast<uint32_t>(d.partVisMask[1] & 0xFFFFFFFFULL);
                ccb.partVisMask[3] = static_cast<uint32_t>(d.partVisMask[1] >> 32u);
                ccb.partVisMask[4] = static_cast<uint32_t>(d.partVisMask[2] & 0xFFFFFFFFULL);
                ccb.partVisMask[5] = static_cast<uint32_t>(d.partVisMask[2] >> 32u);

                const bool hasWheelMask = d.hasChassis &&
                    ((d.wheelPartMask[0] | d.wheelPartMask[1] | d.wheelPartMask[2]) != 0ULL);
                if (hasWheelMask) {
                    ccb.wheelPartMask[0] = static_cast<uint32_t>(d.wheelPartMask[0] & 0xFFFFFFFFULL);
                    ccb.wheelPartMask[1] = static_cast<uint32_t>(d.wheelPartMask[0] >> 32u);
                    ccb.wheelPartMask[2] = static_cast<uint32_t>(d.wheelPartMask[1] & 0xFFFFFFFFULL);
                    ccb.wheelPartMask[3] = static_cast<uint32_t>(d.wheelPartMask[1] >> 32u);
                    ccb.wheelPartMask[4] = static_cast<uint32_t>(d.wheelPartMask[2] & 0xFFFFFFFFULL);
                    ccb.wheelPartMask[5] = static_cast<uint32_t>(d.wheelPartMask[2] >> 32u);
                }

                bool hasHiddenPart = false;
                if (!d.usePartTransforms && d.partCount > 0u) {
                    for (uint32_t p = 0u; p < d.partCount; ++p) {
                        if (((d.partVisMask[p >> 6u] >> (p & 63u)) & 1ULL) == 0ULL) {
                            hasHiddenPart = true;
                            break;
                        }
                    }
                }

                ID3D11ShaderResourceView* prevDeformBindSrv = nullptr;
                if (firstSeen && hasCurrDeform) {
                    std::memcpy(ccb.prevDeformScale, ccb.deformScale, sizeof(ccb.prevDeformScale));
                    std::memcpy(ccb.prevDeformOffset, ccb.deformOffset, sizeof(ccb.prevDeformOffset));
                    prevDeformBindSrv = d.deformSrv1;
                } else if (!firstSeen && entry.hasPrevDeform) {
                    std::memcpy(ccb.prevDeformScale, entry.prevDeformScale, sizeof(ccb.prevDeformScale));
                    std::memcpy(ccb.prevDeformOffset, entry.prevDeformOffset, sizeof(ccb.prevDeformOffset));
                    ccb.prevDeformScale[3] = 1.0f;
                    prevDeformBindSrv = (entry.prevDeformSrv != nullptr) ? entry.prevDeformSrv : d.deformSrv1;
                } else {
                    ccb.prevDeformScale[3] = 0.0f;
                    prevDeformBindSrv = d.deformSrv1;
                }

                if (d.usePartTransforms && d.partCount > 0u) {
                    MakeCameraRelative3x4(d.partTransforms.data(), d.partCount, currCamPos, ccb.currPartMats);
                    MakeCameraRelative3x4(prevPartPtr, d.partCount, prevCamPos, ccb.prevPartMats);
                }

                const size_t cbCopyBytes = (d.usePartTransforms && d.partCount > 0u)
                    ? (offsetof(CompositeCB, prevPartMats) + static_cast<size_t>(d.partCount) * 3u * 16u)
                    : offsetof(CompositeCB, currPartMats);
                bool     compCbUploaded = false;
                uint32_t lastWheelSub   = 0xFFFFFFFFu;
                float    lastUnormScale = -1.0f;
                uint32_t lastPartVis6   = 0xFFFFFFFFu;
                uint32_t lastPartVis7   = 0xFFFFFFFFu;
                uint32_t drawSubsets = 0u;
                for (const CapturedSubset& sub : d.subsets) {
                    const uint32_t isWheelSub =
                        (d.hasChassis && sub.isWheelSubset && !(d.usePartTransforms && hasWheelMask)) ? 1u : 0u;
                    DXGI_FORMAT idxFmt = DXGI_FORMAT_UNKNOWN;
                    float unormScale = 1.0f;
                    const bool hasParts = (d.usePartTransforms || hasHiddenPart) &&
                        DeclHasUsage(sub.geomDecl, kUsageBoneIndices, &idxFmt);
                    const bool idxFloat = hasParts && IsFloatOrUnormDxgiFormat(idxFmt, unormScale);
                    if (hasParts && sampleIdxFmt == 0u) {
                        sampleIdxFmt = static_cast<uint32_t>(idxFmt);
                    }
                    uint8_t deformDeltaUsage = 0u;
                    if (hasCurrDeform || ccb.prevDeformScale[3] > 0.5f) {
                        if (DeclHasUsage(sub.geomDecl, kUsageDeformationPosition)) {
                            deformDeltaUsage = kUsageDeformationPosition;
                        } else if (DeclHasUsage(sub.geomDecl, kUsageDelta)) {
                            deformDeltaUsage = kUsageDelta;
                        }
                    }
                    const bool hasDeform   = (deformDeltaUsage != 0u);
                    const bool hasColor0   = DeclHasUsage(sub.geomDecl, kUsageColor0);
                    const bool hasBrInfo   = DeclHasUsage(sub.geomDecl, kUsageBranchInfo);
                    const bool hasProcAnim = procActive && !hasDeform && (hasColor0 || hasBrInfo);
                    if (!anyTransformChanged && !hasDeform && !hasProcAnim) {
                        continue;
                    }
                    const bool instanced = !d.usePartTransforms && DeclHasUsageOnStream(sub.geomDecl, kUsageWorldTrans1, sub.streamCount);
                    const uint32_t partVis6 = (!d.usePartTransforms && hasHiddenPart && hasParts) ? 1u : 0u;
                    const uint32_t partVis7 = hasProcAnim ? static_cast<uint32_t>(d.wiggleMode) : 0u;

                    if (!compCbUploaded ||
                        isWheelSub != lastWheelSub ||
                        unormScale != lastUnormScale ||
                        partVis6 != lastPartVis6 ||
                        partVis7 != lastPartVis7) {
                        ccb.isWheelSubset  = isWheelSub;
                        ccb.deformOffset[3]= unormScale;
                        ccb.partVisMask[6] = partVis6;
                        ccb.partVisMask[7] = partVis7;
                        UpdateConstantBuffer(ctx, g_shaders->cbComposite, ccb, cbCopyBytes);
                        compCbUploaded = true;
                        lastWheelSub   = isWheelSub;
                        lastUnormScale = unormScale;
                        lastPartVis6   = partVis6;
                        lastPartVis7   = partVis7;
                    }
                    BindStageBCb1(ctx, pipeCache, g_shaders->cbComposite);
                    if (hasDeform) {
                        ID3D11ShaderResourceView* srvs[2] = { d.deformSrv1, prevDeformBindSrv };
                        ctx->VSSetShaderResources(0u, 2u, srvs);
                        ctx->VSSetSamplers(0u, 1u, &g_shaders->sampLinearClamp);
                    }

                    const uint32_t vsIdx =
                        (hasDeform ? 1u : 0u) |
                        (hasParts ? 2u : 0u) |
                        (instanced ? 4u : 0u) |
                        (idxFloat ? 8u : 0u) |
                        (hasProcAnim ? 16u : 0u);

                    std::array<const char*, 9> names{};
                    std::array<uint8_t, 9>     semIdx{};
                    std::array<uint8_t, 9>     usg{};
                    size_t cnt = 0u;
                    names[cnt] = "POSITION"; semIdx[cnt] = 0u; usg[cnt] = kUsagePos; ++cnt;
                    if (hasDeform) {
                        names[cnt] = "TEXCOORD"; semIdx[cnt] = 2u; usg[cnt] = deformDeltaUsage; ++cnt;
                    }
                    if (hasParts) {
                        names[cnt] = "BLENDINDICES"; semIdx[cnt] = 0u; usg[cnt] = kUsageBoneIndices; ++cnt;
                    }
                    if (instanced) {
                        names[cnt] = "TEXCOORD"; semIdx[cnt] = 3u; usg[cnt] = kUsageWorldTrans1; ++cnt;
                        names[cnt] = "TEXCOORD"; semIdx[cnt] = 4u; usg[cnt] = kUsageWorldTrans2; ++cnt;
                        names[cnt] = "TEXCOORD"; semIdx[cnt] = 5u; usg[cnt] = kUsageWorldTrans3; ++cnt;
                    }
                    if (hasProcAnim) {
                        const uint8_t normUsage = DeclHasUsage(sub.geomDecl, kUsageNormal) ? kUsageNormal : kUsagePos;
                        names[cnt] = "NORMAL"; semIdx[cnt] = 0u; usg[cnt] = normUsage; ++cnt;
                        names[cnt] = "COLOR";  semIdx[cnt] = 0u; usg[cnt] = hasBrInfo ? kUsageBranchInfo : kUsageColor0; ++cnt;
                    }

                    const ShaderAssets::VsBlobPair* vsPair = EnsureCompositeVs(dev, vsIdx);
                    if (vsPair == nullptr) {
                        continue;
                    }
                    ID3D11InputLayout* il = GetOrCreateInputLayout(
                        dev, 0x200ULL + vsIdx, vsPair->blob, sub.geomDecl, sub.declHash,
                        names.data(), semIdx.data(), usg.data(), cnt);
                    ID3D11PixelShader* const subPs = (d.wiggleMode != 0u && sub.isAlphaTested) ? psShell : psOpaque;
                    BindSubsetStreamsAndDraw(ctx, pipeCache, sub, vsPair->vs, il, subPs);
                    if (il != nullptr) {
                        ++submittedSubsets;
                        ++drawSubsets;
                    }
                }

                // Commit current-frame history after subset draws so prevDeformBindSrv
                // remains alive across VSSetShaderResources and DrawIndexed.
                std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                entry.packedMats = d.partTransforms;
                if (d.hasChassis) {
                    std::memcpy(entry.chassisTransform, d.currChassis, sizeof(d.currChassis));
                    entry.hasChassis = true;
                }
                StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                SafeRelease(entry.prevDeformSrv);
                if (hasCurrDeform) {
                    entry.prevDeformSrv = d.deformSrv1;
                    entry.prevDeformSrv->AddRef();
                    std::memcpy(entry.prevDeformScale, d.deformScale, sizeof(entry.prevDeformScale));
                    std::memcpy(entry.prevDeformOffset, d.deformOffset, sizeof(entry.prevDeformOffset));
                    entry.prevDeformScale[3] = 1.0f;
                    entry.hasPrevDeform = true;
                } else {
                    std::memset(entry.prevDeformScale, 0, sizeof(entry.prevDeformScale));
                    std::memset(entry.prevDeformOffset, 0, sizeof(entry.prevDeformOffset));
                    entry.hasPrevDeform = false;
                }

                if (drawSubsets > 0u) {
                    ++compDraws;
                    ++submittedDraws;
                }
            } else {
                const bool hasValidBones = (d.boneCount > 0u) &&
                    (d.currBones.size() >= static_cast<size_t>(d.boneCount) * 12u);
                const float* prevWorldPtr  = firstSeen ? d.worldTransform : entry.worldTransform;
                const bool   havePrevBones = hasValidBones && !firstSeen && (entry.packedMats.size() == d.currBones.size());
                const float* prevOriginPtr = havePrevBones ? entry.prevOriginOffset : d.originOffset;
                const float* prevBonesSrc  = nullptr;
                if (havePrevBones) {
                    prevBonesSrc = entry.packedMats.data();
                } else if (hasValidBones && d.hasPrevBones && d.prevBones.size() == d.currBones.size()) {
                    prevBonesSrc = d.prevBones.data();
                } else if (hasValidBones) {
                    prevBonesSrc = d.currBones.data();
                }

                const bool sameWorld = !d.hasWorldTransform || firstSeen || Matrices4x4LinearNearlyEqual(d.worldTransform, prevWorldPtr);
                const bool sameOriginOffset =
                    (std::fabs(d.originOffset[0] - prevOriginPtr[0]) <= kTransformEpsilon) &&
                    (std::fabs(d.originOffset[1] - prevOriginPtr[1]) <= kTransformEpsilon) &&
                    (std::fabs(d.originOffset[2] - prevOriginPtr[2]) <= kTransformEpsilon);
                const bool sameBones = !hasValidBones || (!d.hasPrevBones && firstSeen) ||
                    (sameOriginOffset && MatricesNearlyEqual(d.currBones.data(), prevBonesSrc, d.currBones.size()));
                if (sameWorld && sameBones && animChanged && !IsWithinProcAnimRange(d, currCamPos)) {
                    animChanged = false;
                }
                if (sameWorld && sameBones && !animChanged) {
                    std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                    entry.packedMats = d.currBones;
                    std::memcpy(entry.prevOriginOffset, d.originOffset, sizeof(entry.prevOriginOffset));
                    StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                    continue;
                }

                SkinnedCB scb{};
                if (d.hasWorldTransform) {
                    MakeCameraRelative4x4(d.worldTransform, currCamPos, scb.currCrWorld);
                    MakeCameraRelative4x4(prevWorldPtr, prevCamPos, scb.prevCrWorld);
                } else if (hasValidBones) {
                    const float* c0 = d.currBones.data();
                    const float* p0 = prevBonesSrc;
                    scb.currCrWorld[0][0] = c0[0]; scb.currCrWorld[0][1] = c0[4]; scb.currCrWorld[0][2] = c0[8];  scb.currCrWorld[0][3] = 0.0f;
                    scb.currCrWorld[1][0] = c0[1]; scb.currCrWorld[1][1] = c0[5]; scb.currCrWorld[1][2] = c0[9];  scb.currCrWorld[1][3] = 0.0f;
                    scb.currCrWorld[2][0] = c0[2]; scb.currCrWorld[2][1] = c0[6]; scb.currCrWorld[2][2] = c0[10]; scb.currCrWorld[2][3] = 0.0f;
                    scb.currCrWorld[3][0] = static_cast<float>(static_cast<double>(c0[3])  + static_cast<double>(d.originOffset[0]) - currCamPos[0]);
                    scb.currCrWorld[3][1] = static_cast<float>(static_cast<double>(c0[7])  + static_cast<double>(d.originOffset[1]) - currCamPos[1]);
                    scb.currCrWorld[3][2] = static_cast<float>(static_cast<double>(c0[11]) + static_cast<double>(d.originOffset[2]) - currCamPos[2]);
                    scb.currCrWorld[3][3] = 1.0f;

                    scb.prevCrWorld[0][0] = p0[0]; scb.prevCrWorld[0][1] = p0[4]; scb.prevCrWorld[0][2] = p0[8];  scb.prevCrWorld[0][3] = 0.0f;
                    scb.prevCrWorld[1][0] = p0[1]; scb.prevCrWorld[1][1] = p0[5]; scb.prevCrWorld[1][2] = p0[9];  scb.prevCrWorld[1][3] = 0.0f;
                    scb.prevCrWorld[2][0] = p0[2]; scb.prevCrWorld[2][1] = p0[6]; scb.prevCrWorld[2][2] = p0[10]; scb.prevCrWorld[2][3] = 0.0f;
                    scb.prevCrWorld[3][0] = static_cast<float>(static_cast<double>(p0[3])  + static_cast<double>(prevOriginPtr[0]) - prevCamPos[0]);
                    scb.prevCrWorld[3][1] = static_cast<float>(static_cast<double>(p0[7])  + static_cast<double>(prevOriginPtr[1]) - prevCamPos[1]);
                    scb.prevCrWorld[3][2] = static_cast<float>(static_cast<double>(p0[11]) + static_cast<double>(prevOriginPtr[2]) - prevCamPos[2]);
                    scb.prevCrWorld[3][3] = 1.0f;
                } else {
                    scb.currCrWorld[0][0] = 1.0f; scb.currCrWorld[1][1] = 1.0f;
                    scb.currCrWorld[2][2] = 1.0f; scb.currCrWorld[3][3] = 1.0f;
                    scb.prevCrWorld[0][0] = 1.0f; scb.prevCrWorld[1][1] = 1.0f;
                    scb.prevCrWorld[2][2] = 1.0f; scb.prevCrWorld[3][3] = 1.0f;
                }
                std::memcpy(scb.windParamsCurr, currWind, sizeof(scb.windParamsCurr));
                std::memcpy(scb.windParamsPrev, prevWind, sizeof(scb.windParamsPrev));
                std::memcpy(scb.animParamsCurr, currAnim, sizeof(scb.animParamsCurr));
                std::memcpy(scb.animParamsPrev, prevAnim, sizeof(scb.animParamsPrev));
                // Match RenderView::offsetOrigin's FP32 subps (camPos - originOffset) so bone matrices
                // stay in raw origin-relative space without world-space quantization.
                scb.currSvCamPos[0] = static_cast<float>(currCamPos[0]) - d.originOffset[0];
                scb.currSvCamPos[1] = static_cast<float>(currCamPos[1]) - d.originOffset[1];
                scb.currSvCamPos[2] = static_cast<float>(currCamPos[2]) - d.originOffset[2];
                scb.currSvCamPos[3] = 0.0f;
                scb.prevSvCamPos[0] = static_cast<float>(prevCamPos[0]) - prevOriginPtr[0];
                scb.prevSvCamPos[1] = static_cast<float>(prevCamPos[1]) - prevOriginPtr[1];
                scb.prevSvCamPos[2] = static_cast<float>(prevCamPos[2]) - prevOriginPtr[2];
                scb.prevSvCamPos[3] = 0.0f;
                scb.procAnimMode = procActive ? static_cast<uint32_t>(d.wiggleMode) : 0u;

                bool     skinCbUploaded      = false;
                bool     lastSkinUsedPalette = false;
                uint32_t lastSkinBoneCnt     = 0xFFFFFFFFu;
                float    lastSkinUnormScale  = -1.0f;
                uint32_t drawSubsets         = 0u;
                for (const CapturedSubset& sub : d.subsets) {
                    DXGI_FORMAT idxFmt = DXGI_FORMAT_UNKNOWN;
                    float unormScale = 1.0f;
                    const bool hasBones   = hasValidBones && DeclHasUsage(sub.geomDecl, kUsageBoneIndices, &idxFmt);
                    const bool hasWeights = hasBones && DeclHasUsage(sub.geomDecl, kUsageBoneWeights);
                    const bool singleBone = hasBones && !hasWeights;
                    const bool hasBones8  = hasWeights && DeclHasUsage(sub.geomDecl, kUsageBoneIndices2) &&
                        DeclHasUsage(sub.geomDecl, kUsageBoneWeights2);
                    const bool idxFloat = hasBones && IsFloatOrUnormDxgiFormat(idxFmt, unormScale);

                    const bool hasColor0   = DeclHasUsage(sub.geomDecl, kUsageColor0);
                    const bool hasBrInfo   = DeclHasUsage(sub.geomDecl, kUsageBranchInfo);
                    const bool hasProcAnim = procActive && (hasColor0 || hasBrInfo);
                    if (sameWorld && sameBones && !hasProcAnim) {
                        continue;
                    }

                    const bool usePalette = hasBones && (sub.subsetBoneCnt > 0u && !sub.bonePalette.empty());
                    const uint32_t subCnt = hasBones
                        ? (usePalette ? std::min<uint32_t>(sub.subsetBoneCnt, kMaxSkinnedBones) : d.boneCount)
                        : 0u;
                    const bool needUpload = !skinCbUploaded || usePalette || lastSkinUsedPalette ||
                        (subCnt != lastSkinBoneCnt) || (unormScale != lastSkinUnormScale);

                    if (needUpload) {
                        scb.boneIdxScale = unormScale;
                        scb.boneCount    = subCnt;
                        if (hasBones) {
                            if (usePalette) {
                                for (uint32_t b = 0u; b < subCnt; ++b) {
                                    const uint32_t srcIdx = std::min<uint32_t>(sub.bonePalette[b], d.boneCount - 1u);
                                    std::memcpy(scb.currBoneMats[b * 3u], d.currBones.data() + static_cast<size_t>(srcIdx) * 12u, 12u * sizeof(float));
                                    std::memcpy(scb.prevBoneMats[b * 3u], prevBonesSrc + static_cast<size_t>(srcIdx) * 12u, 12u * sizeof(float));
                                }
                            } else {
                                std::memcpy(scb.currBoneMats, d.currBones.data(), static_cast<size_t>(subCnt) * 12u * sizeof(float));
                                std::memcpy(scb.prevBoneMats, prevBonesSrc, static_cast<size_t>(subCnt) * 12u * sizeof(float));
                            }
                        }
                        const size_t scbCopyBytes = hasBones
                            ? (offsetof(SkinnedCB, prevBoneMats) + static_cast<size_t>(subCnt) * 3u * 16u)
                            : offsetof(SkinnedCB, currBoneMats);
                        UpdateConstantBuffer(ctx, g_shaders->cbSkinned, scb, scbCopyBytes);
                        skinCbUploaded      = true;
                        lastSkinUsedPalette = usePalette;
                        lastSkinBoneCnt     = subCnt;
                        lastSkinUnormScale  = unormScale;
                    }
                    BindStageBCb1(ctx, pipeCache, g_shaders->cbSkinned);

                    const uint32_t vsIdx =
                        (hasBones ? 1u : 0u) |
                        (hasBones8 ? 2u : 0u) |
                        (idxFloat ? 4u : 0u) |
                        (hasProcAnim ? 8u : 0u) |
                        (singleBone ? 16u : 0u);

                    std::array<const char*, 7> names{};
                    std::array<uint8_t, 7>     semIdx{};
                    std::array<uint8_t, 7>     usg{};
                    size_t cnt = 0u;
                    names[cnt] = "POSITION"; semIdx[cnt] = 0u; usg[cnt] = kUsagePos; ++cnt;
                    if (hasBones) {
                        names[cnt] = "BLENDINDICES"; semIdx[cnt] = 0u; usg[cnt] = kUsageBoneIndices; ++cnt;
                        if (hasWeights) {
                            names[cnt] = "BLENDWEIGHT"; semIdx[cnt] = 0u; usg[cnt] = kUsageBoneWeights; ++cnt;
                            if (hasBones8) {
                                names[cnt] = "BLENDINDICES"; semIdx[cnt] = 1u; usg[cnt] = kUsageBoneIndices2; ++cnt;
                                names[cnt] = "BLENDWEIGHT";  semIdx[cnt] = 1u; usg[cnt] = kUsageBoneWeights2; ++cnt;
                            }
                        }
                    }
                    if (hasProcAnim) {
                        const uint8_t normUsage = DeclHasUsage(sub.geomDecl, kUsageNormal) ? kUsageNormal : kUsagePos;
                        names[cnt] = "NORMAL"; semIdx[cnt] = 0u; usg[cnt] = normUsage; ++cnt;
                        names[cnt] = "COLOR";  semIdx[cnt] = 0u; usg[cnt] = hasBrInfo ? kUsageBranchInfo : kUsageColor0; ++cnt;
                    }

                    const ShaderAssets::VsBlobPair* vsPair = EnsureSkinnedVs(dev, vsIdx);
                    if (vsPair == nullptr) {
                        continue;
                    }
                    ID3D11InputLayout* il = GetOrCreateInputLayout(
                        dev, 0x300ULL + vsIdx, vsPair->blob, sub.geomDecl, sub.declHash,
                        names.data(), semIdx.data(), usg.data(), cnt);
                    ID3D11PixelShader* const subPs = (d.wiggleMode != 0u && sub.isAlphaTested) ? psShell : psOpaque;
                    BindSubsetStreamsAndDraw(ctx, pipeCache, sub, vsPair->vs, il, subPs);
                    if (il != nullptr) {
                        ++submittedSubsets;
                        ++drawSubsets;
                        ++skinSubsets;
                    }
                }
                if (drawSubsets > 0u) {
                    if (sampleSkinBones == 0u && hasValidBones) {
                        sampleSkinBones  = d.boneCount;
                        sampleSkinKeySrc = d.keySource;
                        float maxDelta = 0.0f;
                        const float oDx = d.originOffset[0] - prevOriginPtr[0];
                        const float oDy = d.originOffset[1] - prevOriginPtr[1];
                        const float oDz = d.originOffset[2] - prevOriginPtr[2];
                        for (uint32_t b = 0u; b < d.boneCount; ++b) {
                            const float dx = std::fabs((d.currBones[b * 12u + 3u]  - prevBonesSrc[b * 12u + 3u])  + oDx);
                            const float dy = std::fabs((d.currBones[b * 12u + 7u]  - prevBonesSrc[b * 12u + 7u])  + oDy);
                            const float dz = std::fabs((d.currBones[b * 12u + 11u] - prevBonesSrc[b * 12u + 11u]) + oDz);
                            maxDelta = std::max(maxDelta, std::max(dx, std::max(dy, dz)));
                        }
                        sampleSkinDelta = maxDelta;
                    }
                    ++skinDraws;
                    ++submittedDraws;
                }

                // Commit current-frame bones after subset draws because prevBonesSrc
                // aliases entry.packedMats.data() when reusing prior-frame history.
                std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                entry.packedMats = d.currBones;
                std::memcpy(entry.prevOriginOffset, d.originOffset, sizeof(entry.prevOriginOffset));
                StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
            }
        }
    }

    if (submittedSubsets > 0u && !g_loggedFirstStageBDraw.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "MotionVectors: Stage B active (lists=%u/%zu, draws=%u [rigid=%u comp=%u skin=%u], subsets=%u, idxFmt=%u).",
            matchedLists,
            listPtrs.size(),
            submittedDraws,
            rigidDraws,
            compDraws,
            skinDraws,
            submittedSubsets,
            sampleIdxFmt);
    }
    if (skinDraws > 0u && !g_loggedFirstSkinnedDraw.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "MotionVectors: Skinned Stage B active (draws=%u, subsets=%u, bones=%u, keySrc=%u, maxDelta=%.4f).",
            skinDraws,
            skinSubsets,
            sampleSkinBones,
            sampleSkinKeySrc,
            sampleSkinDelta);
    }
}

// ---------------------------------------------------------------------------
// D3D11 State Guards (Full Geometry + Lightweight Fullscreen PS)
// ---------------------------------------------------------------------------

struct SavedD3dState {
    ID3D11RenderTargetView*   rtvs[2]{};
    ID3D11DepthStencilView*   dsv        = nullptr;
    UINT                      numVps     = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT            vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    ID3D11InputLayout*        il         = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  topo       = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader*       vs         = nullptr;
    ID3D11PixelShader*        ps         = nullptr;
    ID3D11GeometryShader*     gs         = nullptr;
    ID3D11HullShader*         hs         = nullptr;
    ID3D11DomainShader*       ds         = nullptr;
    SavedConstantBuffers<2>   vsCbs{};
    SavedConstantBuffers<1>   psCbs{};
    ID3D11ShaderResourceView* vsSrvs[2]{};
    ID3D11ShaderResourceView* psSrvs[2]{};
    ID3D11SamplerState*       vsSamps[1]{};
    ID3D11SamplerState*       psSamps[1]{};
    ID3D11Buffer*             vbs[2]{};
    UINT                      vbStrides[2]{};
    UINT                      vbOffsets[2]{};
    ID3D11Buffer*             ib         = nullptr;
    DXGI_FORMAT               ibFmt      = DXGI_FORMAT_UNKNOWN;
    UINT                      ibOff      = 0u;
    ID3D11DepthStencilState*  dss        = nullptr;
    UINT                      stencilRef = 0u;
    ID3D11BlendState*         bs         = nullptr;
    float                     blendFac[4]{};
    UINT                      sampleMask = 0xFFFFFFFFu;
    ID3D11RasterizerState*    rs         = nullptr;
};

void SaveD3dState(ID3D11DeviceContext* ctx, SavedD3dState& s) noexcept {
    ctx->OMGetRenderTargets(2u, s.rtvs, &s.dsv);
    ctx->RSGetViewports(&s.numVps, s.vps);
    ctx->IAGetInputLayout(&s.il);
    ctx->IAGetPrimitiveTopology(&s.topo);
    ctx->VSGetShader(&s.vs, nullptr, nullptr);
    ctx->PSGetShader(&s.ps, nullptr, nullptr);
    ctx->GSGetShader(&s.gs, nullptr, nullptr);
    ctx->HSGetShader(&s.hs, nullptr, nullptr);
    ctx->DSGetShader(&s.ds, nullptr, nullptr);
    s.vsCbs.SaveVS(ctx, 0u);
    s.psCbs.SavePS(ctx, 0u);
    ctx->VSGetShaderResources(0u, 2u, s.vsSrvs);
    ctx->PSGetShaderResources(0u, 2u, s.psSrvs);
    ctx->VSGetSamplers(0u, 1u, s.vsSamps);
    ctx->PSGetSamplers(0u, 1u, s.psSamps);
    ctx->IAGetVertexBuffers(0u, 2u, s.vbs, s.vbStrides, s.vbOffsets);
    ctx->IAGetIndexBuffer(&s.ib, &s.ibFmt, &s.ibOff);
    ctx->OMGetDepthStencilState(&s.dss, &s.stencilRef);
    ctx->OMGetBlendState(&s.bs, s.blendFac, &s.sampleMask);
    ctx->RSGetState(&s.rs);
}

void RestoreD3dState(ID3D11DeviceContext* ctx, SavedD3dState& s) noexcept {
    ctx->OMSetRenderTargets(2u, s.rtvs, s.dsv);
    ctx->RSSetViewports(s.numVps, s.vps);
    ctx->IASetInputLayout(s.il);
    ctx->IASetPrimitiveTopology(s.topo);
    ctx->VSSetShader(s.vs, nullptr, 0u);
    ctx->PSSetShader(s.ps, nullptr, 0u);
    ctx->GSSetShader(s.gs, nullptr, 0u);
    ctx->HSSetShader(s.hs, nullptr, 0u);
    ctx->DSSetShader(s.ds, nullptr, 0u);
    s.vsCbs.RestoreVS(ctx, 0u);
    s.psCbs.RestorePS(ctx, 0u);
    ctx->VSSetShaderResources(0u, 2u, s.vsSrvs);
    ctx->PSSetShaderResources(0u, 2u, s.psSrvs);
    ctx->VSSetSamplers(0u, 1u, s.vsSamps);
    ctx->PSSetSamplers(0u, 1u, s.psSamps);
    ctx->IASetVertexBuffers(0u, 2u, s.vbs, s.vbStrides, s.vbOffsets);
    ctx->IASetIndexBuffer(s.ib, s.ibFmt, s.ibOff);
    ctx->OMSetDepthStencilState(s.dss, s.stencilRef);
    ctx->OMSetBlendState(s.bs, s.blendFac, s.sampleMask);
    ctx->RSSetState(s.rs);

    for (auto*& r : s.rtvs) SafeRelease(r);
    SafeRelease(s.dsv);
    SafeRelease(s.il);
    SafeRelease(s.vs);
    SafeRelease(s.ps);
    SafeRelease(s.gs);
    SafeRelease(s.hs);
    SafeRelease(s.ds);
    s.vsCbs.Release();
    s.psCbs.Release();
    for (auto*& srv : s.vsSrvs) SafeRelease(srv);
    for (auto*& srv : s.psSrvs) SafeRelease(srv);
    SafeRelease(s.vsSamps[0]);
    SafeRelease(s.psSamps[0]);
    for (auto*& vb : s.vbs) SafeRelease(vb);
    SafeRelease(s.ib);
    SafeRelease(s.dss);
    SafeRelease(s.bs);
    SafeRelease(s.rs);
}

struct SavedFullscreenPsState {
    ID3D11RenderTargetView*   rtvs[2]{};
    ID3D11DepthStencilView*   dsv        = nullptr;
    UINT                      numVps     = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT            vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    ID3D11InputLayout*        il         = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  topo       = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader*       vs         = nullptr;
    ID3D11PixelShader*        ps         = nullptr;
    ID3D11GeometryShader*     gs         = nullptr;
    ID3D11HullShader*         hs         = nullptr;
    ID3D11DomainShader*       ds         = nullptr;
    SavedConstantBuffers<1>   psCbs{};
    ID3D11ShaderResourceView* psSrvs[2]{};
    ID3D11SamplerState*       psSamps[1]{};
    ID3D11DepthStencilState*  dss        = nullptr;
    UINT                      stencilRef = 0u;
    ID3D11BlendState*         bs         = nullptr;
    float                     blendFac[4]{};
    UINT                      sampleMask = 0xFFFFFFFFu;
    ID3D11RasterizerState*    rs         = nullptr;
};

void SaveFullscreenPsState(ID3D11DeviceContext* ctx, SavedFullscreenPsState& s) noexcept {
    ctx->OMGetRenderTargets(2u, s.rtvs, &s.dsv);
    ctx->RSGetViewports(&s.numVps, s.vps);
    ctx->IAGetInputLayout(&s.il);
    ctx->IAGetPrimitiveTopology(&s.topo);
    ctx->VSGetShader(&s.vs, nullptr, nullptr);
    ctx->PSGetShader(&s.ps, nullptr, nullptr);
    ctx->GSGetShader(&s.gs, nullptr, nullptr);
    ctx->HSGetShader(&s.hs, nullptr, nullptr);
    ctx->DSGetShader(&s.ds, nullptr, nullptr);
    s.psCbs.SavePS(ctx, 0u);
    ctx->PSGetShaderResources(0u, 2u, s.psSrvs);
    ctx->PSGetSamplers(0u, 1u, s.psSamps);
    ctx->OMGetDepthStencilState(&s.dss, &s.stencilRef);
    ctx->OMGetBlendState(&s.bs, s.blendFac, &s.sampleMask);
    ctx->RSGetState(&s.rs);
}

void RestoreFullscreenPsState(ID3D11DeviceContext* ctx, SavedFullscreenPsState& s) noexcept {
    ctx->OMSetRenderTargets(2u, s.rtvs, s.dsv);
    ctx->RSSetViewports(s.numVps, s.vps);
    ctx->IASetInputLayout(s.il);
    ctx->IASetPrimitiveTopology(s.topo);
    ctx->VSSetShader(s.vs, nullptr, 0u);
    ctx->PSSetShader(s.ps, nullptr, 0u);
    ctx->GSSetShader(s.gs, nullptr, 0u);
    ctx->HSSetShader(s.hs, nullptr, 0u);
    ctx->DSSetShader(s.ds, nullptr, 0u);
    s.psCbs.RestorePS(ctx, 0u);
    ctx->PSSetShaderResources(0u, 2u, s.psSrvs);
    ctx->PSSetSamplers(0u, 1u, s.psSamps);
    ctx->OMSetDepthStencilState(s.dss, s.stencilRef);
    ctx->OMSetBlendState(s.bs, s.blendFac, s.sampleMask);
    ctx->RSSetState(s.rs);

    for (auto*& r : s.rtvs) SafeRelease(r);
    SafeRelease(s.dsv);
    SafeRelease(s.il);
    SafeRelease(s.vs);
    SafeRelease(s.ps);
    SafeRelease(s.gs);
    SafeRelease(s.hs);
    SafeRelease(s.ds);
    s.psCbs.Release();
    for (auto*& srv : s.psSrvs) SafeRelease(srv);
    SafeRelease(s.psSamps[0]);
    SafeRelease(s.dss);
    SafeRelease(s.bs);
    SafeRelease(s.rs);
}

// ---------------------------------------------------------------------------
// Reactive HDR Snapshot & Fullscreen PS Diff/Accum Helpers
// ---------------------------------------------------------------------------

bool ReadReactiveHdrSrvSeh(
    uintptr_t                  viewAddr,
    uint32_t                   activeHdrIdx,
    ID3D11ShaderResourceView*& outSrcSrv) noexcept {
    __try {
        const uintptr_t srcObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr0Tex + static_cast<size_t>(activeHdrIdx) * 8u);
        if (!ru::seh::IsPlausibleUserPtr(srcObj)) {
            return false;
        }
        outSrcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(srcObj + kOffDx11TextureSrv);
        return outSrcSrv != nullptr;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool DispatchReactiveSnapshot(
    ID3D11DeviceContext*      d3dCtx,
    PerViewResources&         v,
    ID3D11ShaderResourceView* hdrSrv) noexcept {
    if (hdrSrv == nullptr || v.preTmRtv == nullptr ||
        g_shaders->vsFullscreen == nullptr || g_shaders->psReactiveSnap == nullptr) {
        return false;
    }

    const MvGpuPassHook passHook = g_gpuPassHook.load(std::memory_order_acquire);
    if (passHook != nullptr) {
        passHook(d3dCtx, 2u, true);
    }

    SavedFullscreenPsState saved{};
    SaveFullscreenPsState(d3dCtx, saved);

    ReactiveCB rcb{};
    rcb.rDims[0]        = v.reactiveWidth;
    rcb.rDims[1]        = v.reactiveHeight;
    rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
    rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
    rcb.isHalfRes       = v.reactiveHalfRes ? 1u : 0u;
    UpdateConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(v.reactiveWidth);
    vp.Height   = static_cast<float>(v.reactiveHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    d3dCtx->OMSetRenderTargets(1u, &v.preTmRtv, nullptr);
    d3dCtx->RSSetViewports(1u, &vp);
    d3dCtx->RSSetState(g_shaders->rsCullNone);
    d3dCtx->OMSetDepthStencilState(g_shaders->dssDisabled, 0u);
    d3dCtx->OMSetBlendState(g_shaders->bsOpaque, blendFactor, 0xFFFFFFFFu);
    d3dCtx->IASetInputLayout(nullptr);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx->VSSetShader(g_shaders->vsFullscreen, nullptr, 0u);
    d3dCtx->PSSetShader(g_shaders->psReactiveSnap, nullptr, 0u);
    d3dCtx->GSSetShader(nullptr, nullptr, 0u);
    d3dCtx->HSSetShader(nullptr, nullptr, 0u);
    d3dCtx->DSSetShader(nullptr, nullptr, 0u);
    d3dCtx->PSSetConstantBuffers(0u, 1u, &g_shaders->cbReactive);
    d3dCtx->PSSetShaderResources(0u, 1u, &hdrSrv);
    d3dCtx->PSSetSamplers(0u, 1u, &g_shaders->sampLinearClamp);
    d3dCtx->Draw(3u, 0u);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);

    RestoreFullscreenPsState(d3dCtx, saved);

    if (passHook != nullptr) {
        passHook(d3dCtx, 2u, false);
    }
    return true;
}

void DrawReactiveFullscreenPs(
    ID3D11DeviceContext*      d3dCtx,
    PerViewResources&         v,
    ID3D11ShaderResourceView* preTmSrv,
    ID3D11ShaderResourceView* postSrv,
    bool                      isAccum,
    bool                      writePostTmSnap) noexcept {
    if (preTmSrv == nullptr || postSrv == nullptr || v.reactiveRtv == nullptr ||
        g_shaders->vsFullscreen == nullptr) {
        return;
    }
    const bool useMrtSnap = !isAccum && writePostTmSnap &&
        (v.preTm2Rtv != nullptr) && (g_shaders->psReactiveDiffAndSnap != nullptr);
    ID3D11PixelShader* ps = isAccum
        ? g_shaders->psReactiveAccum
        : (useMrtSnap ? g_shaders->psReactiveDiffAndSnap : g_shaders->psReactiveDiff);
    if (ps == nullptr) {
        return;
    }

    ReactiveCB rcb{};
    rcb.rDims[0]        = v.reactiveWidth;
    rcb.rDims[1]        = v.reactiveHeight;
    rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
    rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
    rcb.diffGain        = v.reactiveHalfRes ? 5.0f : 4.0f;
    rcb.diffThreshold   = v.reactiveHalfRes ? 0.015f : 0.02f;
    rcb.maxClamp        = 1.0f;
    rcb.isHalfRes       = v.reactiveHalfRes ? 1u : 0u;
    UpdateConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(v.reactiveWidth);
    vp.Height   = static_cast<float>(v.reactiveHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ID3D11ShaderResourceView* srvs[2] = { preTmSrv, postSrv };

    if (useMrtSnap) {
        ID3D11RenderTargetView* rtvs[2] = { v.reactiveRtv, v.preTm2Rtv };
        d3dCtx->OMSetRenderTargets(2u, rtvs, nullptr);
    } else {
        d3dCtx->OMSetRenderTargets(1u, &v.reactiveRtv, nullptr);
    }
    d3dCtx->RSSetViewports(1u, &vp);
    d3dCtx->RSSetState(g_shaders->rsCullNone);
    d3dCtx->OMSetDepthStencilState(g_shaders->dssDisabled, 0u);
    d3dCtx->OMSetBlendState(isAccum ? g_shaders->bsMax : g_shaders->bsOpaque, blendFactor, 0xFFFFFFFFu);
    d3dCtx->IASetInputLayout(nullptr);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx->VSSetShader(g_shaders->vsFullscreen, nullptr, 0u);
    d3dCtx->PSSetShader(ps, nullptr, 0u);
    d3dCtx->GSSetShader(nullptr, nullptr, 0u);
    d3dCtx->HSSetShader(nullptr, nullptr, 0u);
    d3dCtx->DSSetShader(nullptr, nullptr, 0u);
    d3dCtx->PSSetConstantBuffers(0u, 1u, &g_shaders->cbReactive);
    d3dCtx->PSSetShaderResources(0u, 2u, srvs);
    d3dCtx->PSSetSamplers(0u, 1u, &g_shaders->sampLinearClamp);
    d3dCtx->Draw(3u, 0u);

    ID3D11ShaderResourceView* nullSrvs[2]{};
    d3dCtx->PSSetShaderResources(0u, 2u, nullSrvs);
}

void DispatchReactivePass(
    ID3D11DeviceContext*      d3dCtx,
    PerViewResources&         v,
    ID3D11ShaderResourceView* preTmSrv,
    ID3D11ShaderResourceView* postSrv,
    bool                      isAccum,
    bool                      writePostTmSnap) noexcept {
    if (preTmSrv == nullptr || postSrv == nullptr || v.reactiveRtv == nullptr) {
        return;
    }

    const MvGpuPassHook passHook = g_gpuPassHook.load(std::memory_order_acquire);
    if (passHook != nullptr) {
        passHook(d3dCtx, 2u, true);
    }

    SavedFullscreenPsState saved{};
    SaveFullscreenPsState(d3dCtx, saved);

    DrawReactiveFullscreenPs(d3dCtx, v, preTmSrv, postSrv, isAccum, writePostTmSnap);

    RestoreFullscreenPsState(d3dCtx, saved);

    if (passHook != nullptr) {
        passHook(d3dCtx, 2u, false);
    }
}

void CollectEmitterDrawLists(
    const PerViewResources&                             v,
    std::vector<std::shared_ptr<FinishedDrawListData>>& outLists) noexcept {
    outLists.clear();
    if (v.dev == nullptr || v.lastDepthSrv == nullptr || v.reactiveRtv == nullptr ||
        !v.lastViewMatricesValid || v.lastDrawViewOut == 0u) {
        return;
    }
    if (v.reactiveHalfRes) {
        if (g_shaders->psEmitterStampHalfRes == nullptr) {
            return;
        }
    } else {
        if (g_shaders->psEmitterStampRtv == nullptr) {
            return;
        }
    }

    std::vector<uintptr_t> listPtrs;
    AcquireSRWLockShared(&g_drawRegistry->lock);
    auto vit = g_drawRegistry->activeViewDrawLists.find(v.lastDrawViewOut);
    if (vit != g_drawRegistry->activeViewDrawLists.end()) {
        listPtrs = vit->second.lists;
    }
    ReleaseSRWLockShared(&g_drawRegistry->lock);

    if (listPtrs.empty()) {
        return;
    }

    AcquireSRWLockShared(&g_drawRegistry->lock);
    for (uintptr_t dlPtr : listPtrs) {
        auto dit = g_drawRegistry->finishedDrawLists.find(dlPtr);
        if (dit != g_drawRegistry->finishedDrawLists.end() &&
            dit->second != nullptr &&
            !dit->second->emitterDraws.empty()) {
            dit->second->consumed.store(true, std::memory_order_release);
            outLists.push_back(dit->second);
        }
    }
    ReleaseSRWLockShared(&g_drawRegistry->lock);
}

void StampOpaqueEmittersIntoReactiveBody(
    ID3D11DeviceContext*                                      d3dCtx,
    PerViewResources&                                         v,
    const std::vector<std::shared_ptr<FinishedDrawListData>>& emitterLists) noexcept {
    UpdateConstantBuffer(d3dCtx, g_shaders->cbView, v.lastViewCb);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(v.reactiveWidth);
    vp.Height   = static_cast<float>(v.reactiveHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    if (v.reactiveHalfRes) {
        ReactiveCB rcb{};
        rcb.rDims[0]        = v.reactiveWidth;
        rcb.rDims[1]        = v.reactiveHeight;
        rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
        rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
        rcb.isHalfRes       = 1u;
        UpdateConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);

        d3dCtx->OMSetRenderTargets(1u, &v.reactiveRtv, nullptr);
        d3dCtx->OMSetDepthStencilState(g_shaders->dssDisabled, 0u);
        d3dCtx->PSSetShader(g_shaders->psEmitterStampHalfRes, nullptr, 0u);
        d3dCtx->PSSetConstantBuffers(0u, 1u, &g_shaders->cbReactive);
        d3dCtx->PSSetSamplers(0u, 1u, &g_shaders->sampLinearClamp);
    } else {
        d3dCtx->OMSetRenderTargets(1u, &v.reactiveRtv, v.roDepthDsv);
        d3dCtx->OMSetDepthStencilState(g_shaders->dssEqualZero, 0u);
        d3dCtx->PSSetShader(g_shaders->psEmitterStampRtv, nullptr, 0u);
    }

    d3dCtx->RSSetViewports(1u, &vp);
    d3dCtx->RSSetState(g_shaders->rsCullNone);
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    d3dCtx->OMSetBlendState(g_shaders->bsOpaque, blendFactor, 0xFFFFFFFFu);

    d3dCtx->GSSetShader(nullptr, nullptr, 0u);
    d3dCtx->HSSetShader(nullptr, nullptr, 0u);
    d3dCtx->DSSetShader(nullptr, nullptr, 0u);
    d3dCtx->VSSetConstantBuffers(0u, 1u, &g_shaders->cbView);
    d3dCtx->PSSetShaderResources(0u, 1u, &v.lastDepthSrv);

    constexpr float kIdentity4x4[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };

    ID3D11VertexShader*      curVs      = nullptr;
    ID3D11InputLayout*       curIl      = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY curTopo    = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool                     cb1Bound   = false;
    bool                     hasLastW   = false;
    float                    lastWorld[16]{};

    uint32_t stampedDraws     = 0u;
    uint32_t stampedMeshDraws = 0u;
    uint32_t stampedQuadDraws = 0u;
    uint32_t stampedInstances = 0u;

    for (const auto& dlData : emitterLists) {
        for (const CapturedEmitterDraw& d : dlData->emitterDraws) {
            if (d.vb0 == nullptr || d.ib == nullptr || d.primCount == 0u || d.instanceCount == 0u) {
                continue;
            }
            const UINT idxCount = ComputeIndexCountFromPrimitives(d.primType, d.primCount);
            if (idxCount == 0u) {
                continue;
            }

            uint32_t vsIdx = 0u;
            bool     bindInstStream = false;
            std::array<const char*, 4> names{};
            std::array<uint8_t, 4>     semIdx{};
            std::array<uint8_t, 4>     usg{};
            size_t elemCnt = 0u;

            if (d.isQuad) {
                if (!DeclHasUsage(d.geomDecl, kUsageEmitterPos) ||
                    !DeclHasUsage(d.geomDecl, kUsageEmitterParams)) {
                    continue;
                }
                vsIdx = 0u;
                names[elemCnt] = "POSITION"; semIdx[elemCnt] = 0u; usg[elemCnt] = kUsageEmitterPos;    ++elemCnt;
                names[elemCnt] = "TEXCOORD"; semIdx[elemCnt] = 0u; usg[elemCnt] = kUsageEmitterParams; ++elemCnt;
            } else {
                if (!DeclHasUsage(d.geomDecl, kUsagePos)) {
                    continue;
                }
                bindInstStream = (d.streamCount > 1u && d.vb1 != nullptr &&
                                  DeclHasUsageOnStream(d.geomDecl, kUsageWorldTrans1, d.streamCount) &&
                                  DeclHasUsageOnStream(d.geomDecl, kUsageWorldTrans2, d.streamCount) &&
                                  DeclHasUsageOnStream(d.geomDecl, kUsageWorldTrans3, d.streamCount));
                vsIdx = bindInstStream ? 1u : 2u;
                names[elemCnt] = "POSITION"; semIdx[elemCnt] = 0u; usg[elemCnt] = kUsagePos; ++elemCnt;
                if (bindInstStream) {
                    names[elemCnt] = "TEXCOORD"; semIdx[elemCnt] = 1u; usg[elemCnt] = kUsageWorldTrans1; ++elemCnt;
                    names[elemCnt] = "TEXCOORD"; semIdx[elemCnt] = 2u; usg[elemCnt] = kUsageWorldTrans2; ++elemCnt;
                    names[elemCnt] = "TEXCOORD"; semIdx[elemCnt] = 3u; usg[elemCnt] = kUsageWorldTrans3; ++elemCnt;
                }

                const float* worldSrc = d.hasWorldTransform ? d.worldTransform : kIdentity4x4;
                if (!hasLastW || !Matrices4x4LinearNearlyEqual(worldSrc, lastWorld)) {
                    EmitterWorldCB ewcb{};
                    MakeCameraRelative4x4(worldSrc, v.lastCurrCamPos, ewcb.currCrWorld);
                    UpdateConstantBuffer(d3dCtx, g_shaders->cbEmitterWorld, ewcb);
                    std::memcpy(lastWorld, worldSrc, sizeof(lastWorld));
                    hasLastW = true;
                }
                if (!cb1Bound) {
                    d3dCtx->VSSetConstantBuffers(1u, 1u, &g_shaders->cbEmitterWorld);
                    cb1Bound = true;
                }
            }

            const ShaderAssets::VsBlobPair* const vsPair = EnsureEmitterStampVs(v.dev, vsIdx);
            if (vsPair == nullptr) {
                continue;
            }
            ID3D11InputLayout* const il = GetOrCreateInputLayout(
                v.dev, 0x400ULL + vsIdx, vsPair->blob, d.geomDecl, d.declHash,
                names.data(), semIdx.data(), usg.data(), elemCnt);
            if (il == nullptr) {
                continue;
            }

            if (curIl != il) {
                d3dCtx->IASetInputLayout(il);
                curIl = il;
            }
            if (curVs != vsPair->vs) {
                d3dCtx->VSSetShader(vsPair->vs, nullptr, 0u);
                curVs = vsPair->vs;
            }
            const D3D11_PRIMITIVE_TOPOLOGY topo = MapPrimitiveTypeToTopology(d.primType);
            if (curTopo != topo) {
                d3dCtx->IASetPrimitiveTopology(topo);
                curTopo = topo;
            }

            ID3D11Buffer* bufs[2]   = { d.vb0, bindInstStream ? d.vb1 : nullptr };
            UINT          strides[2]{ d.geomDecl.streams[0].stride, (bindInstStream && d.geomDecl.streamCount > 1u) ? d.geomDecl.streams[1].stride : 0u };
            UINT          offsets[2]{ d.vb0Offset, bindInstStream ? d.vb1Offset : 0u };
            const UINT    numStreams = bindInstStream ? 2u : 1u;
            d3dCtx->IASetVertexBuffers(0u, numStreams, bufs, strides, offsets);
            d3dCtx->IASetIndexBuffer(d.ib, d.ibFormat, 0u);

            if (bindInstStream || d.instanceCount > 1u) {
                d3dCtx->DrawIndexedInstanced(idxCount, d.instanceCount, d.startIndex, 0, 0);
            } else {
                d3dCtx->DrawIndexed(idxCount, d.startIndex, 0);
            }

            ++stampedDraws;
            if (d.isQuad) {
                ++stampedQuadDraws;
            } else {
                ++stampedMeshDraws;
            }
            stampedInstances += d.instanceCount;
        }
    }

    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);

    if (stampedDraws > 0u && !g_loggedEmitterStamp.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "MotionVectors: Opaque emitter reactive stamp active (draws=%u, mesh=%u, quad=%u, instances=%u, roDsv=%u, half=%u).",
            stampedDraws,
            stampedMeshDraws,
            stampedQuadDraws,
            stampedInstances,
            (!v.reactiveHalfRes && v.roDepthDsv != nullptr) ? 1u : 0u,
            v.reactiveHalfRes ? 1u : 0u);
    }
}

// ---------------------------------------------------------------------------
// Detour & Mid-Hook POD SEH Readers & Entry Points
// ---------------------------------------------------------------------------

void SyncSmaaConsumerFromWorldRenderer(uintptr_t wrAddr) noexcept {
    uint32_t aaMode = 0u;
    __try {
        if (ru::seh::IsPlausibleUserPtr(wrAddr)) {
            const uintptr_t wrs = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
            if (ru::seh::IsPlausibleUserPtr(wrs)) {
                aaMode = *reinterpret_cast<const uint32_t*>(wrs + kOffWrsAaMode);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        aaMode = 0u;
    }
    SetMvConsumerActive(MvConsumer::SmaaT2x, aaMode == kAaModeSmaaT2x);
}

void __fastcall Hooked_WorldRendererDraw(void* wr, void* params) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        g_hookWorldRendererDraw->call<void>(wr, params);
        return;
    }
    SyncSmaaConsumerFromWorldRenderer(reinterpret_cast<uintptr_t>(wr));

    if (!IsMotionVectorsActive()) {
        ReleaseInactiveResources();
        g_hookWorldRendererDraw->call<void>(wr, params);
        return;
    }

    // Advance per-frame table epochs in O(1) before WorldRenderer::draw resets the
    // transient primitive arena so prior-frame addresses cannot collide with new draws.
    g_primTable.Clear();

    AcquireSRWLockExclusive(&g_dynPtrTable->lock);
    g_dynPtrTable->ClearLocked();
    ReleaseSRWLockExclusive(&g_dynPtrTable->lock);

    g_hookWorldRendererDraw->call<void>(wr, params);

    const uint64_t completedEpoch = g_drawEpoch.fetch_add(1ULL, std::memory_order_acq_rel);
    std::vector<std::shared_ptr<FinishedDrawListData>> expiredLists;
    AcquireSRWLockExclusive(&g_drawRegistry->lock);
    for (auto it = g_drawRegistry->activeViewDrawLists.begin(); it != g_drawRegistry->activeViewDrawLists.end();) {
        if (it->second.epoch + 2ULL <= completedEpoch) {
            it = g_drawRegistry->activeViewDrawLists.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_drawRegistry->finishedDrawLists.begin(); it != g_drawRegistry->finishedDrawLists.end();) {
        const auto& dl = it->second;
        if (dl == nullptr ||
            dl->consumed.load(std::memory_order_acquire) ||
            (dl->epoch + 2ULL <= completedEpoch)) {
            if (dl != nullptr) {
                expiredLists.push_back(std::move(it->second));
            }
            it = g_drawRegistry->finishedDrawLists.erase(it);
        } else {
            ++it;
        }
    }
    ReleaseSRWLockExclusive(&g_drawRegistry->lock);
    expiredLists.clear();

    AcquireSRWLockExclusive(&g_gpuLock);
    for (uint32_t i = 0u; i < kMaxViews; ++i) {
        PerViewResources& v = g_viewPool->views[i];
        EraseStalePrevTransforms(v.prevTransforms, v.frameCounter);
    }
    ReleaseSRWLockExclusive(&g_gpuLock);
}

bool ReadDispatchPassHeaderSeh(
    uintptr_t  pass,
    uintptr_t  outPtr,
    uintptr_t& outViewOut,
    uint32_t&  outDlCount,
    uintptr_t& outDlArr) noexcept {
    __try {
        const uintptr_t namePtr = *reinterpret_cast<const uintptr_t*>(pass + kOffPassDescName);
        if (!ru::seh::IsPlausibleUserPtr(namePtr) || !ru::seh::IsPlausibleUserPtr(outPtr)) {
            return false;
        }
        const char* passName = reinterpret_cast<const char*>(namePtr);
        const uint32_t tileIdx = *reinterpret_cast<const uint32_t*>(pass + kOffPassDescTileIndex);
        uintptr_t viewOut = 0u;
        if (std::strcmp(passName, "worldMainGeometryPass") == 0) {
            if (tileIdx < 16u) {
                viewOut = outPtr - 0x10ULL - static_cast<uintptr_t>(tileIdx) * 8ULL;
            }
        } else if (std::strcmp(passName, "worldMainGeometryPassSimple") == 0) {
            if (tileIdx < 16u) {
                viewOut = outPtr - 0x30ULL - static_cast<uintptr_t>(tileIdx) * 8ULL;
            }
        } else if (std::strcmp(passName, "worldFgGeometryPass") == 0) {
            if (tileIdx < 16u) {
                viewOut = outPtr - 0xD8ULL - static_cast<uintptr_t>(tileIdx) * 8ULL;
            }
        } else if (std::strcmp(passName, "worldMainOpaque") == 0 ||
                   std::strcmp(passName, "worldMainOpaqueUnlit") == 0) {
            viewOut = outPtr - 0x40ULL;
        }
        if (viewOut == 0u) {
            return false;
        }
        outViewOut = viewOut;
        outDlCount = *reinterpret_cast<const uint32_t*>(pass + kOffPassDescDrawListCount);
        outDlArr   = *reinterpret_cast<const uintptr_t*>(pass + kOffPassDescDrawLists);
        return (outDlCount > 0u) && ru::seh::IsPlausibleUserPtr(outDlArr);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadDispatchDrawListPtrSeh(uintptr_t dlArr, uint32_t k, uintptr_t& outDl) noexcept {
    __try {
        outDl = *reinterpret_cast<const uintptr_t*>(dlArr + static_cast<size_t>(k) * 8u);
        return outDl != 0u;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hooked_ShaderRendererBuildDispatch(
    void*    self,
    void*    outHandle,
    uint32_t count,
    void*    passes,
    void**   outDispatchHandles,
    bool     async) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (IsMotionVectorsActive() && count > 0u && passes != nullptr && outDispatchHandles != nullptr) {
        const uint64_t curEpoch = g_drawEpoch.load(std::memory_order_acquire);
        AcquireSRWLockExclusive(&g_drawRegistry->lock);
        const auto base = reinterpret_cast<uintptr_t>(passes);
        for (uint32_t i = 0u; i < count; ++i) {
            const uintptr_t pass   = base + static_cast<size_t>(i) * kPassDescStride;
            const uintptr_t outPtr = reinterpret_cast<uintptr_t>(outDispatchHandles[i]);
            uintptr_t viewOut = 0u;
            uint32_t dlCount  = 0u;
            uintptr_t dlArr   = 0u;
            if (!ReadDispatchPassHeaderSeh(pass, outPtr, viewOut, dlCount, dlArr)) {
                continue;
            }
            auto& entry = g_drawRegistry->activeViewDrawLists[viewOut];
            if (entry.epoch != curEpoch) {
                entry.epoch = curEpoch;
                entry.lists.clear();
            }
            auto& vec = entry.lists;
            for (uint32_t k = 0u; k < dlCount; ++k) {
                uintptr_t dl = 0u;
                if (ReadDispatchDrawListPtrSeh(dlArr, k, dl)) {
                    if (std::find(vec.begin(), vec.end(), dl) == vec.end()) {
                        vec.push_back(dl);
                    }
                }
            }
        }
        ReleaseSRWLockExclusive(&g_drawRegistry->lock);
    }

    g_hookBuildDispatch->call<void>(self, outHandle, count, passes, outDispatchHandles, async);
}

uint8_t ClassifyEmitterDrawListNameSeh(const char* name) noexcept {
    if (name == nullptr) {
        return 0u;
    }
    __try {
        if (std::strcmp(name, "emitterMeshFullRes") == 0) {
            return 1u;
        }
        if (std::strcmp(name, "emitterQuadMain") == 0 ||
            std::strcmp(name, "emitterQuadForeground") == 0) {
            return 2u;
        }
        return 0u;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return 0u;
    }
}

bool ReadEmitterDrawCallSeh(
    uintptr_t            drawListAddr,
    uintptr_t            drawBlockAddr,
    uint8_t              emitterKind,
    CapturedEmitterDraw& outDraw) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(drawListAddr) || !ru::seh::IsPlausibleUserPtr(drawBlockAddr)) {
            return false;
        }
        const uintptr_t curState = *reinterpret_cast<const uintptr_t*>(drawListAddr + kOffDrawListCurrentState);
        if (!ru::seh::IsPlausibleUserPtr(curState)) {
            return false;
        }
        const uintptr_t surfaceShader = *reinterpret_cast<const uintptr_t*>(curState + kOffShaderStateSurfaceShader);
        if (!ru::seh::IsPlausibleUserPtr(surfaceShader)) {
            return false;
        }
        const uint32_t surfaceType = *reinterpret_cast<const uint32_t*>(surfaceShader + kOffSurfaceShaderType);
        if (surfaceType > kMaxOpaqueSurfaceType) {
            return false;
        }

        const uint8_t  rawStreams = *reinterpret_cast<const uint8_t*>(drawBlockAddr + kOffDrawBlockStreamCount);
        const uintptr_t ibObj     = *reinterpret_cast<const uintptr_t*>(drawBlockAddr + kOffDrawBlockIb);
        const uintptr_t vb0Obj    = *reinterpret_cast<const uintptr_t*>(drawBlockAddr + kOffDrawBlockVb0);
        const uintptr_t geomObj   = *reinterpret_cast<const uintptr_t*>(drawBlockAddr + kOffDrawBlockGeom);
        const uint32_t  primType  = *reinterpret_cast<const uint32_t*>(drawBlockAddr + kOffDrawBlockPrimType);
        const uint32_t  primCount = *reinterpret_cast<const uint32_t*>(drawBlockAddr + kOffDrawBlockPrimCount);
        const uint32_t  startIdx  = *reinterpret_cast<const uint32_t*>(drawBlockAddr + kOffDrawBlockStartIndex);
        const uint16_t  instCount = *reinterpret_cast<const uint16_t*>(drawBlockAddr + kOffDrawBlockInstanceCount);

        if (rawStreams == 0u || primCount == 0u || instCount == 0u ||
            !ru::seh::IsPlausibleUserPtr(ibObj) ||
            !ru::seh::IsPlausibleUserPtr(vb0Obj) ||
            !ru::seh::IsPlausibleUserPtr(geomObj)) {
            return false;
        }

        std::memcpy(&outDraw.geomDecl, reinterpret_cast<const void*>(geomObj + 0x15ULL), sizeof(GeometryDeclarationDesc));
        if (outDraw.geomDecl.elementCount == 0u || outDraw.geomDecl.elementCount > 16u ||
            outDraw.geomDecl.streamCount == 0u || outDraw.geomDecl.streamCount > 4u) {
            return false;
        }

        uint64_t h = 0xCBF29CE484222325ULL;
        const auto* rawBytes = reinterpret_cast<const uint8_t*>(&outDraw.geomDecl);
        for (size_t k = 0u; k < sizeof(GeometryDeclarationDesc); ++k) {
            h ^= rawBytes[k];
            h *= 0x100000001B3ULL;
        }
        outDraw.declHash = h;

        ID3D11Buffer* vb0Buf = *reinterpret_cast<ID3D11Buffer* const*>(vb0Obj + kOffDxRenderBufferD3dBuf);
        ID3D11Buffer* ibBuf  = *reinterpret_cast<ID3D11Buffer* const*>(ibObj + kOffDxRenderBufferD3dBuf);
        if (vb0Buf == nullptr || ibBuf == nullptr) {
            return false;
        }

        const bool isQuad = (emitterKind == 2u);
        ID3D11Buffer* vb1Buf = nullptr;
        uint32_t vb1Offset   = 0u;
        uint8_t  streams     = 1u;
        if (!isQuad && rawStreams > 1u) {
            const uintptr_t vb1Obj = *reinterpret_cast<const uintptr_t*>(drawBlockAddr + kOffDrawBlockVb1);
            if (ru::seh::IsPlausibleUserPtr(vb1Obj)) {
                vb1Buf = *reinterpret_cast<ID3D11Buffer* const*>(vb1Obj + kOffDxRenderBufferD3dBuf);
                if (vb1Buf != nullptr) {
                    vb1Offset = *reinterpret_cast<const uint32_t*>(drawBlockAddr + kOffDrawBlockVb1Offset);
                    streams   = 2u;
                }
            }
        }

        if (!isQuad) {
            const uintptr_t worldXfPtr = *reinterpret_cast<const uintptr_t*>(curState + kOffShaderStateWorldTrans);
            if (ru::seh::IsPlausibleUserPtr(worldXfPtr)) {
                std::memcpy(outDraw.worldTransform, reinterpret_cast<const void*>(worldXfPtr), sizeof(outDraw.worldTransform));
                outDraw.hasWorldTransform = true;
            }
        }

        const uint32_t idxFlag = *reinterpret_cast<const uint32_t*>(ibObj + kOffDxRenderBufferIndexFmtFlag);
        outDraw.ibFormat      = (idxFlag == 0u) ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
        outDraw.vb0Offset     = *reinterpret_cast<const uint32_t*>(drawBlockAddr + kOffDrawBlockVb0Offset);
        outDraw.vb1Offset     = vb1Offset;
        outDraw.primCount     = primCount;
        outDraw.startIndex    = startIdx;
        outDraw.instanceCount = instCount;
        outDraw.primType      = static_cast<uint8_t>(primType);
        outDraw.streamCount   = streams;
        outDraw.isQuad        = isQuad;

        vb0Buf->AddRef();
        ibBuf->AddRef();
        if (vb1Buf != nullptr) {
            vb1Buf->AddRef();
        }
        outDraw.vb0 = vb0Buf;
        outDraw.vb1 = vb1Buf;
        outDraw.ib  = ibBuf;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        SafeRelease(outDraw.vb0);
        SafeRelease(outDraw.vb1);
        SafeRelease(outDraw.ib);
        return false;
    }
}

void __fastcall Hooked_ShaderDrawListBegin(void* self, const char* name) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (IsMotionVectorsActive() && self != nullptr) {
        const uint8_t emitterKind = ClassifyEmitterDrawListNameSeh(name);
        ThreadCaptureState* state = GetThreadCaptureState(emitterKind != 0u);
        if (state != nullptr) {
            const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(self);
            if (state->activeProcAnim.drawListAddr == dlAddr) {
                state->activeProcAnim.mode = 0u;
            }
            OpenDrawListSlot* existing = state->FindOpenSlot(dlAddr);
            if (existing != nullptr) {
                for (CapturedDraw& d : existing->draws) {
                    ReleaseCapturedDrawResources(d);
                }
                existing->draws.clear();
                for (CapturedEmitterDraw& e : existing->emitterDraws) {
                    ReleaseCapturedEmitterDrawResources(e);
                }
                existing->emitterDraws.clear();
                const uint8_t oldKind = existing->emitterKind;
                existing->emitterKind = emitterKind;
                if (oldKind != 0u && emitterKind == 0u) {
                    --state->openEmitterCount;
                    g_openEmitterListCount.fetch_sub(1u, std::memory_order_acq_rel);
                } else if (oldKind == 0u && emitterKind != 0u) {
                    ++state->openEmitterCount;
                    g_openEmitterListCount.fetch_add(1u, std::memory_order_acq_rel);
                }
                if (emitterKind == 0u) {
                    existing->active = false;
                    existing->dlAddr = 0u;
                }
            } else if (emitterKind != 0u) {
                OpenDrawListSlot* slot = state->FindOrAllocOpenSlot(dlAddr);
                if (slot != nullptr) {
                    slot->emitterKind = emitterKind;
                    ++state->openEmitterCount;
                    g_openEmitterListCount.fetch_add(1u, std::memory_order_acq_rel);
                }
            }
        }
    }
    g_hookDrawListBegin->call<void>(self, name);
}

void __fastcall Hooked_ShaderDrawListAddDrawCall(void* self, const void* drawBlock, const void* sortKey) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (g_openEmitterListCount.load(std::memory_order_relaxed) != 0u &&
        IsMotionVectorsActive() && self != nullptr && drawBlock != nullptr) {
        ThreadCaptureState* state = GetThreadCaptureState(false);
        if (state != nullptr && state->openEmitterCount != 0u) {
            const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(self);
            OpenDrawListSlot* slot = state->FindOpenSlot(dlAddr);
            if (slot != nullptr && slot->emitterKind != 0u) {
                CapturedEmitterDraw ed{};
                if (ReadEmitterDrawCallSeh(dlAddr, reinterpret_cast<uintptr_t>(drawBlock), slot->emitterKind, ed)) {
                    slot->emitterDraws.push_back(std::move(ed));
                }
            }
        }
    }
    g_hookDrawListAddDrawCall->call<void>(self, drawBlock, sortKey);
}

void* __fastcall Hooked_ShaderDrawListFinish(void* self) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    void* const out = g_hookDrawListFinish->call<void*>(self);
    if (self != nullptr) {
        ThreadCaptureState* state = GetThreadCaptureState(false);
        if (state != nullptr) {
            const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(self);
            if (state->activeProcAnim.drawListAddr == dlAddr) {
                state->activeProcAnim.mode = 0u;
            }
            OpenDrawListSlot* slot = state->FindOpenSlot(dlAddr);
            if (slot != nullptr) {
                if (slot->emitterKind != 0u) {
                    slot->emitterKind = 0u;
                    --state->openEmitterCount;
                    g_openEmitterListCount.fetch_sub(1u, std::memory_order_acq_rel);
                }
                const bool hasDraws   = !slot->draws.empty();
                const bool hasEmitter = !slot->emitterDraws.empty();
                if ((hasDraws || hasEmitter) && out != nullptr && IsMotionVectorsActive()) {
                    auto dlData = std::make_shared<FinishedDrawListData>();
                    dlData->epoch = g_drawEpoch.load(std::memory_order_acquire);
                    if (hasDraws) {
                        dlData->draws = std::move(slot->draws);
                        slot->draws.clear();
                    }
                    if (hasEmitter) {
                        dlData->emitterDraws = std::move(slot->emitterDraws);
                        slot->emitterDraws.clear();
                    }
                    std::shared_ptr<FinishedDrawListData> prevData;
                    AcquireSRWLockExclusive(&g_drawRegistry->lock);
                    auto& dst = g_drawRegistry->finishedDrawLists[reinterpret_cast<uintptr_t>(out)];
                    prevData = std::move(dst);
                    dst = std::move(dlData);
                    ReleaseSRWLockExclusive(&g_drawRegistry->lock);
                } else {
                    for (CapturedDraw& d : slot->draws) {
                        ReleaseCapturedDrawResources(d);
                    }
                    slot->draws.clear();
                    for (CapturedEmitterDraw& e : slot->emitterDraws) {
                        ReleaseCapturedEmitterDrawResources(e);
                    }
                    slot->emitterDraws.clear();
                }
                slot->active = false;
                slot->dlAddr = 0u;
            }
        }
    }
    return out;
}

bool ReadBatcherHeaderSeh(
    uintptr_t  batcher,
    size_t     entriesOff,
    size_t     keysBegOff,
    size_t     keysEndOff,
    uintptr_t& outEntriesBase,
    uintptr_t& outKeysBeg,
    size_t&    outKeyCount) noexcept {
    __try {
        outEntriesBase = *reinterpret_cast<const uintptr_t*>(batcher + entriesOff);
        outKeysBeg     = *reinterpret_cast<const uintptr_t*>(batcher + keysBegOff);
        const uintptr_t keysEnd = *reinterpret_cast<const uintptr_t*>(batcher + keysEndOff);
        if (!ru::seh::IsPlausibleUserPtr(outEntriesBase) ||
            !ru::seh::IsPlausibleUserPtr(outKeysBeg) ||
            keysEnd <= outKeysBeg) {
            return false;
        }
        outKeyCount = (keysEnd - outKeysBeg) / 12u;
        return outKeyCount > 0u;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadBatcherEntryIdxSeh(uintptr_t keysBeg, size_t i, uint32_t& outEntryIdx) noexcept {
    __try {
        outEntryIdx = *reinterpret_cast<const uint32_t*>(keysBeg + i * 12u + 4u);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void CaptureMeshBatcherEntries(
    void*     batcher,
    void*     drawList,
    DrawTier  tier,
    size_t    entriesOff,
    size_t    keysBegOff,
    size_t    keysEndOff,
    size_t    entryStride) noexcept {
    if (!IsMotionVectorsActive() || batcher == nullptr || drawList == nullptr) {
        return;
    }
    uintptr_t entriesBase = 0u;
    uintptr_t keysBeg     = 0u;
    size_t    keyCount    = 0u;
    if (!ReadBatcherHeaderSeh(
            reinterpret_cast<uintptr_t>(batcher),
            entriesOff, keysBegOff, keysEndOff,
            entriesBase, keysBeg, keyCount)) {
        return;
    }
    for (size_t i = 0u; i < keyCount; ++i) {
        uint32_t entryIdx = 0u;
        if (!ReadBatcherEntryIdxSeh(keysBeg, i, entryIdx)) {
            continue;
        }
        const uintptr_t paramsAddr = entriesBase + static_cast<size_t>(entryIdx) * entryStride;
        CapturedDraw cd{};
        if (CaptureMeshDrawParams(paramsAddr, tier, nullptr, cd)) {
            EnqueueCapturedDraw(reinterpret_cast<uintptr_t>(drawList), std::move(cd));
        }
    }
}

void __fastcall Hooked_MeshBatcherFlushComposite(void* self, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureMeshBatcherEntries(
        self, drawList, DrawTier::Composite,
        kOffBatcherCompositeEntries, kOffBatcherCompositeKeysBegin, kOffBatcherCompositeKeysEnd, kMeshBatcherCompositeStride);
    ThreadCaptureState* state = IsMotionVectorsActive() ? GetThreadCaptureState(true) : nullptr;
    if (state != nullptr) { state->inMeshBatcherFlush = true; }
    g_hookFlushComposite->call<void>(self, drawList);
    if (state != nullptr) { state->inMeshBatcherFlush = false; }
}

void __fastcall Hooked_MeshBatcherFlushRigid(void* self, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureMeshBatcherEntries(
        self, drawList, DrawTier::Rigid,
        kOffBatcherRigidEntries, kOffBatcherRigidKeysBegin, kOffBatcherRigidKeysEnd, kMeshBatcherRigidStride);
    ThreadCaptureState* state = IsMotionVectorsActive() ? GetThreadCaptureState(true) : nullptr;
    if (state != nullptr) { state->inMeshBatcherFlush = true; }
    g_hookFlushRigid->call<void>(self, drawList);
    if (state != nullptr) { state->inMeshBatcherFlush = false; }
}

void __fastcall Hooked_MeshBatcherFlushSkinned(void* self, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureMeshBatcherEntries(
        self, drawList, DrawTier::Skinned,
        kOffBatcherSkinnedEntries, kOffBatcherSkinnedKeysBegin, kOffBatcherSkinnedKeysEnd, kMeshBatcherSkinnedStride);
    ThreadCaptureState* state = IsMotionVectorsActive() ? GetThreadCaptureState(true) : nullptr;
    if (state != nullptr) { state->inMeshBatcherFlush = true; }
    g_hookFlushSkinned->call<void>(self, drawList);
    if (state != nullptr) { state->inMeshBatcherFlush = false; }
}

bool ReadDrawListStackDepthSeh(uintptr_t drawListAddr, uint32_t& outDepth) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(drawListAddr)) {
            return false;
        }
        outDepth = *reinterpret_cast<const uint32_t*>(drawListAddr + 0x78ULL);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadProcAnimBindInputsSeh(
    uintptr_t drawListAddr,
    uintptr_t params1Addr,
    uintptr_t dirAddr,
    uint32_t& outDepth,
    float     outParams[4],
    float     outDir[4]) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(drawListAddr) ||
            !ru::seh::IsPlausibleUserPtr(params1Addr) ||
            !ru::seh::IsPlausibleUserPtr(dirAddr)) {
            return false;
        }
        outDepth = *reinterpret_cast<const uint32_t*>(drawListAddr + 0x78ULL);
        std::memcpy(outParams, reinterpret_cast<const void*>(params1Addr), 16u);
        std::memcpy(outDir, reinterpret_cast<const void*>(dirAddr), 16u);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

uint8_t MapProcAnimTypeToMode(uint64_t animType) noexcept {
    switch (animType) {
    case 7u:
        return 1u; // Bending (trees and bushes).
    case 5u:
    case 6u:
        return 2u; // Wind cloth (flags and banners).
    case 2u:
    case 3u:
    case 4u:
        return 3u; // Wiggle tree world-space sway.
    default:
        return 0u;
    }
}

uint64_t __fastcall Hooked_ProcAnimBindToDrawList(
    void*       self,
    void*       drawList,
    uint64_t    animType,
    const void* animParams1,
    const void* animDir,
    const void* animParams2) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const uint64_t ret = g_hookProcAnimBind->call<uint64_t>(self, drawList, animType, animParams1, animDir, animParams2);
    if (IsMotionVectorsActive() && drawList != nullptr) {
        ThreadCaptureState* state = GetThreadCaptureState(true);
        if (state != nullptr) {
            const uint8_t mode = MapProcAnimTypeToMode(animType);
            if (mode != 0u) {
                uint32_t depth = 0u;
                float    p1[4]{};
                float    dir[4]{};
                if (ReadProcAnimBindInputsSeh(
                        reinterpret_cast<uintptr_t>(drawList),
                        reinterpret_cast<uintptr_t>(animParams1),
                        reinterpret_cast<uintptr_t>(animDir),
                        depth, p1, dir)) {
                    state->activeProcAnim.drawListAddr = reinterpret_cast<uintptr_t>(drawList);
                    state->activeProcAnim.stackDepth   = depth;
                    state->activeProcAnim.mode         = mode;
                    std::memcpy(state->activeProcAnim.animParams, p1, sizeof(p1));
                    std::memcpy(state->activeProcAnim.animDir, dir, sizeof(dir));
                } else {
                    state->activeProcAnim.mode = 0u;
                }
            } else {
                state->activeProcAnim.mode = 0u;
            }
        }
    }
    return ret;
}

const ActiveProcAnim* GetActiveProcAnimForDrawList(ThreadCaptureState* state, uintptr_t drawListAddr) noexcept {
    if (state == nullptr || state->activeProcAnim.mode == 0u || state->activeProcAnim.drawListAddr != drawListAddr) {
        return nullptr;
    }
    uint32_t curDepth = 0u;
    if (!ReadDrawListStackDepthSeh(drawListAddr, curDepth) || curDepth < state->activeProcAnim.stackDepth) {
        state->activeProcAnim.mode = 0u;
        return nullptr;
    }
    return &state->activeProcAnim;
}

void __fastcall Hooked_DrawCompositeMesh(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (IsMotionVectorsActive() && params != nullptr && drawList != nullptr) {
        ThreadCaptureState* state = GetThreadCaptureState(false);
        if (state == nullptr || !state->inMeshBatcherFlush) {
            const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawList);
            const ActiveProcAnim* procAnim = GetActiveProcAnimForDrawList(state, dlAddr);
            CapturedDraw cd{};
            if (CaptureMeshDrawParams(reinterpret_cast<uintptr_t>(params), DrawTier::Composite, procAnim, cd)) {
                EnqueueCapturedDraw(dlAddr, std::move(cd));
            }
        }
    }
    g_hookDrawComposite->call<void>(params, drawList);
}

void __fastcall Hooked_DrawMeshInstance(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (IsMotionVectorsActive() && params != nullptr && drawList != nullptr) {
        ThreadCaptureState* state = GetThreadCaptureState(false);
        if (state == nullptr || !state->inMeshBatcherFlush) {
            const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawList);
            const ActiveProcAnim* procAnim = GetActiveProcAnimForDrawList(state, dlAddr);
            CapturedDraw cd{};
            if (CaptureMeshDrawParams(reinterpret_cast<uintptr_t>(params), DrawTier::Rigid, procAnim, cd)) {
                EnqueueCapturedDraw(dlAddr, std::move(cd));
            }
        }
    }
    g_hookDrawMeshInstance->call<void>(params, drawList);
}

void __fastcall Hooked_DrawRigidMesh(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (IsMotionVectorsActive() && params != nullptr && drawList != nullptr) {
        ThreadCaptureState* state = GetThreadCaptureState(false);
        if (state == nullptr || !state->inMeshBatcherFlush) {
            const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawList);
            const ActiveProcAnim* procAnim = GetActiveProcAnimForDrawList(state, dlAddr);
            CapturedDraw cd{};
            if (CaptureMeshDrawParams(reinterpret_cast<uintptr_t>(params), DrawTier::Rigid, procAnim, cd)) {
                EnqueueCapturedDraw(dlAddr, std::move(cd));
            }
        }
    }
    g_hookDrawRigid->call<void>(params, drawList);
}

void __fastcall Hooked_DrawSkinnedMesh(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (IsMotionVectorsActive() && params != nullptr && drawList != nullptr) {
        ThreadCaptureState* state = GetThreadCaptureState(false);
        if (state == nullptr || !state->inMeshBatcherFlush) {
            const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawList);
            const ActiveProcAnim* procAnim = GetActiveProcAnimForDrawList(state, dlAddr);
            CapturedDraw cd{};
            if (CaptureMeshDrawParams(reinterpret_cast<uintptr_t>(params), DrawTier::Skinned, procAnim, cd)) {
                EnqueueCapturedDraw(dlAddr, std::move(cd));
            }
        }
    }
    g_hookDrawSkinned->call<void>(params, drawList);
}

bool ReadEntityFromCullInfoSeh(uintptr_t entityInfoAddr, uintptr_t& outEntityPtr) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(entityInfoAddr)) {
            return false;
        }
        outEntityPtr = *reinterpret_cast<const uintptr_t*>(entityInfoAddr);
        return ru::seh::IsPlausibleUserPtr(outEntityPtr);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void* __fastcall Hooked_AllocRenderPrimitive(
    void*       builder,
    const void* entityInfo,
    uint32_t    sizeBytes,
    uint32_t    flags) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    void* const prim = g_hookAllocPrimitive->call<void*>(builder, entityInfo, sizeBytes, flags);
    if (prim != nullptr && entityInfo != nullptr && IsMotionVectorsActive()) {
        uintptr_t entPtr = 0u;
        if (ReadEntityFromCullInfoSeh(reinterpret_cast<uintptr_t>(entityInfo), entPtr)) {
            g_primTable.Insert(reinterpret_cast<uintptr_t>(prim), entPtr);
        }
    }
    return prim;
}

uintptr_t LookupEntityForPrim(uintptr_t primAddr) noexcept {
    return g_primTable.Lookup(primAddr);
}

bool ReadVehicleSnapSeh(
    uintptr_t             snapAddr,
    uintptr_t             passViewAddr,
    VehicleRenderContext& outVc,
    int32_t&              outRenderMode,
    uintptr_t&            outXfPtr,
    uintptr_t&            outPtPtr) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(passViewAddr) || !ru::seh::IsPlausibleUserPtr(snapAddr)) {
            return false;
        }
        const uint32_t passType = *reinterpret_cast<const uint32_t*>(passViewAddr + 0x10ULL);
        if (passType != 0u) {
            return false;
        }

        outRenderMode = *reinterpret_cast<const int32_t*>(snapAddr + 0x08ULL);
        std::memcpy(outVc.currChassis, reinterpret_cast<const void*>(snapAddr + 0x10ULL), sizeof(outVc.currChassis));
        outVc.deformEnable = (*reinterpret_cast<const uint8_t*>(snapAddr + 0x1A8ULL) != 0u);
        if (outVc.deformEnable) {
            outVc.deformTex1 = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x1B0ULL);
            outVc.deformTex2 = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x1B8ULL);
            std::memcpy(outVc.deformScale, reinterpret_cast<const void*>(snapAddr + 0x1C0ULL), sizeof(outVc.deformScale));
            std::memcpy(outVc.deformOffset, reinterpret_cast<const void*>(snapAddr + 0x1D0ULL), sizeof(outVc.deformOffset));
        }
        if (outRenderMode == 0) {
            outXfPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0xB0ULL + kOffMeshParamsWorldTransform);
            outPtPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0xB0ULL + kOffMeshParamsPartTransforms);
        } else if (outRenderMode == 4 || outRenderMode == 5) {
            outXfPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x70ULL + kOffMeshParamsWorldTransform);
            outPtPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x70ULL + kOffMeshParamsPartTransforms);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void ReadVehiclePostLodPtrsSeh(uintptr_t snapAddr, uintptr_t& outXfPtr, uintptr_t& outPtPtr) noexcept {
    __try {
        outXfPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x70ULL + kOffMeshParamsWorldTransform);
        outPtPtr = *reinterpret_cast<const uintptr_t*>(snapAddr + 0x70ULL + kOffMeshParamsPartTransforms);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {}
}

void __fastcall Hooked_VehicleSubmitMesh(
    void* self,
    void* snap,
    void* arg3,
    void* passViewInfo,
    void* arg5,
    void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    VehicleRenderContext vc{};
    int32_t   renderMode = -1;
    uintptr_t xfPtr      = 0u;
    uintptr_t ptPtr      = 0u;
    bool      captured   = false;

    if (IsMotionVectorsActive() && self != nullptr && snap != nullptr) {
        const uintptr_t snapAddr = reinterpret_cast<uintptr_t>(snap);
        captured = ReadVehicleSnapSeh(
            snapAddr,
            reinterpret_cast<uintptr_t>(passViewInfo),
            vc, renderMode, xfPtr, ptPtr);
        if (captured) {
            const uintptr_t entPtr = LookupEntityForPrim(snapAddr);
            vc.hasStableEntity = (entPtr != 0u);
            vc.stableKey       = static_cast<uint64_t>(entPtr);

            if (vc.hasStableEntity && (renderMode == 0 || renderMode == 4 || renderMode == 5) && (xfPtr != 0u || ptPtr != 0u)) {
                AcquireSRWLockExclusive(&g_dynPtrTable->lock);
                const uint32_t idx = static_cast<uint32_t>(g_dynPtrTable->vehiclePool.size());
                g_dynPtrTable->vehiclePool.push_back(vc);
                if (xfPtr != 0u) g_dynPtrTable->InsertIndexLocked(xfPtr, kDynPtrKindVehicle, idx);
                if (ptPtr != 0u) g_dynPtrTable->InsertIndexLocked(ptPtr, kDynPtrKindVehicle, idx);
                ReleaseSRWLockExclusive(&g_dynPtrTable->lock);
            }
        }
    }

    g_hookVehicleSubmit->call<void>(self, snap, arg3, passViewInfo, arg5, drawList);

    if (captured && vc.hasStableEntity && (renderMode == 4 || renderMode == 5)) {
        const uintptr_t snapAddr = reinterpret_cast<uintptr_t>(snap);
        uintptr_t postXf = 0u;
        uintptr_t postPt = 0u;
        ReadVehiclePostLodPtrsSeh(snapAddr, postXf, postPt);
        if (postXf == 0u) postXf = xfPtr;
        if (postPt == 0u) postPt = ptPtr;
        if (postXf != 0u || postPt != 0u) {
            AcquireSRWLockExclusive(&g_dynPtrTable->lock);
            const uint32_t idx = static_cast<uint32_t>(g_dynPtrTable->vehiclePool.size());
            g_dynPtrTable->vehiclePool.push_back(vc);
            if (postXf != 0u) g_dynPtrTable->InsertIndexLocked(postXf, kDynPtrKindVehicle, idx);
            if (postPt != 0u) g_dynPtrTable->InsertIndexLocked(postPt, kDynPtrKindVehicle, idx);
            ReleaseSRWLockExclusive(&g_dynPtrTable->lock);
        }
    }
}

uint32_t ReadCullCountSeh(uintptr_t cullOutAddr) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(cullOutAddr)) {
            return 0u;
        }
        return *reinterpret_cast<const uint32_t*>(cullOutAddr + 0x34ULL);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return 0u;
    }
}

bool ReadCullChunksBaseSeh(uintptr_t cullOutAddr, uintptr_t& outChunksBase) noexcept {
    __try {
        outChunksBase = *reinterpret_cast<const uintptr_t*>(cullOutAddr + 0x38ULL);
        return ru::seh::IsPlausibleUserPtr(outChunksBase);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadVegPrimitivePodSeh(
    uintptr_t    chunksBase,
    uint32_t     idx,
    uintptr_t&   outPrimAddr,
    uintptr_t&   outXfPtr,
    uintptr_t&   outPtPtr,
    CullVegInfo& outVeg) noexcept {
    __try {
        const uintptr_t chunk = *reinterpret_cast<const uintptr_t*>(chunksBase + static_cast<size_t>(idx >> 10u) * 8u);
        if (!ru::seh::IsPlausibleUserPtr(chunk)) {
            return false;
        }
        const uintptr_t prim = *reinterpret_cast<const uintptr_t*>(chunk + static_cast<size_t>(idx & 0x3FFu) * 8u);
        if (!ru::seh::IsPlausibleUserPtr(prim)) {
            return false;
        }
        outPrimAddr = prim;
        outXfPtr    = *reinterpret_cast<const uintptr_t*>(prim + 0xE0ULL);
        outPtPtr    = *reinterpret_cast<const uintptr_t*>(prim + 0xE8ULL);
        outVeg.wiggleMode = static_cast<uint8_t>(*reinterpret_cast<const uint16_t*>(prim + 0x56ULL));
        std::memcpy(outVeg.animParams, reinterpret_cast<const void*>(prim + 0x80ULL), sizeof(outVeg.animParams));
        std::memcpy(outVeg.windParams, reinterpret_cast<const void*>(prim + 0x120ULL), sizeof(outVeg.windParams));
        return (outXfPtr != 0u) || (outPtPtr != 0u);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hooked_VegetationBuildPrimitives(
    void*    self,
    uint32_t entityCount,
    void*    entityInfos,
    void*    entityType,
    void*    builder) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const uintptr_t builderAddr = reinterpret_cast<uintptr_t>(builder);
    const uint32_t n0 = (IsMotionVectorsActive() && builder != nullptr)
        ? ReadCullCountSeh(builderAddr)
        : 0u;

    g_hookVegBuildPrimitives->call<void>(self, entityCount, entityInfos, entityType, builder);

    if (!IsMotionVectorsActive() || entityCount == 0u || !ru::seh::IsPlausibleUserPtr(builderAddr)) {
        return;
    }
    const uint32_t n1 = ReadCullCountSeh(builderAddr);
    if (n1 <= n0) {
        return;
    }
    uintptr_t chunksBase = 0u;
    if (!ReadCullChunksBaseSeh(builderAddr, chunksBase)) {
        return;
    }

    const uintptr_t proxyAddr = reinterpret_cast<uintptr_t>(self);
    AcquireSRWLockExclusive(&g_dynPtrTable->lock);
    for (uint32_t k = n0; k < n1; ++k) {
        uintptr_t primAddr = 0u;
        uintptr_t xfPtr    = 0u;
        uintptr_t ptPtr    = 0u;
        CullVegInfo veg{};
        if (ReadVegPrimitivePodSeh(chunksBase, k, primAddr, xfPtr, ptPtr, veg)) {
            const uintptr_t entPtr = LookupEntityForPrim(primAddr);
            if (entPtr != 0u) {
                veg.stableKey = HashCombine64(proxyAddr, entPtr);
                const uint32_t idx = static_cast<uint32_t>(g_dynPtrTable->vegPool.size());
                g_dynPtrTable->vegPool.push_back(veg);
                if (xfPtr != 0u) g_dynPtrTable->InsertIndexLocked(xfPtr, kDynPtrKindVeg, idx);
                if (ptPtr != 0u) g_dynPtrTable->InsertIndexLocked(ptPtr, kDynPtrKindVeg, idx);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_dynPtrTable->lock);
}

void ReadVegWindTimeSeh(uintptr_t sysAddr) noexcept {
    __try {
        if (ru::seh::IsPlausibleUserPtr(sysAddr)) {
            const float wt = *reinterpret_cast<const float*>(sysAddr + 0x420ULL);
            if (std::isfinite(wt)) {
                g_vegWindTime.store(wt, std::memory_order_release);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {}
}

void __fastcall Hooked_VegetationSystemUpdate(void* self, void* outJobHandle, float dt) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    g_hookVegSystemUpdate->call<void>(self, outJobHandle, dt);
    if (IsMotionVectorsActive() && self != nullptr) {
        ReadVegWindTimeSeh(reinterpret_cast<uintptr_t>(self));
    }
}

bool ReadCulledPrimitivePtrsSeh(
    uintptr_t  chunksBase,
    uint32_t   idx,
    size_t     xfPtrOffInPrim,
    size_t     partPtrOffInPrim,
    uintptr_t& outPrimAddr,
    uintptr_t& outXfPtr,
    uintptr_t& outPtPtr) noexcept {
    __try {
        const uintptr_t chunk = *reinterpret_cast<const uintptr_t*>(chunksBase + static_cast<size_t>(idx >> 10u) * 8u);
        if (!ru::seh::IsPlausibleUserPtr(chunk)) {
            return false;
        }
        const uintptr_t prim = *reinterpret_cast<const uintptr_t*>(chunk + static_cast<size_t>(idx & 0x3FFu) * 8u);
        if (!ru::seh::IsPlausibleUserPtr(prim)) {
            return false;
        }
        outPrimAddr = prim;
        outXfPtr    = *reinterpret_cast<const uintptr_t*>(prim + xfPtrOffInPrim);
        outPtPtr    = (partPtrOffInPrim != 0u) ? *reinterpret_cast<const uintptr_t*>(prim + partPtrOffInPrim) : 0u;
        return (outXfPtr != 0u) || (outPtPtr != 0u);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void RecordCulledRangeEntities(
    void*     proxy,
    uint32_t  count,
    uintptr_t cullOutAddr,
    uint32_t  n0,
    size_t    xfPtrOffInPrim,
    size_t    partPtrOffInPrim) noexcept {
    if (!IsMotionVectorsActive() || count == 0u || !ru::seh::IsPlausibleUserPtr(cullOutAddr)) {
        return;
    }
    const uint32_t n1 = ReadCullCountSeh(cullOutAddr);
    if (n1 <= n0) {
        return;
    }
    uintptr_t chunksBase = 0u;
    if (!ReadCullChunksBaseSeh(cullOutAddr, chunksBase)) {
        return;
    }

    const uintptr_t proxyAddr = reinterpret_cast<uintptr_t>(proxy);
    const uint32_t  emitted   = n1 - n0;
    AcquireSRWLockExclusive(&g_dynPtrTable->lock);
    for (uint32_t i = 0u; i < emitted; ++i) {
        uintptr_t primAddr = 0u;
        uintptr_t xfPtr    = 0u;
        uintptr_t ptPtr    = 0u;
        if (ReadCulledPrimitivePtrsSeh(chunksBase, n0 + i, xfPtrOffInPrim, partPtrOffInPrim, primAddr, xfPtr, ptPtr)) {
            const uintptr_t entPtr = LookupEntityForPrim(primAddr);
            if (entPtr != 0u) {
                const uint64_t stableKey = HashCombine64(proxyAddr, entPtr);
                const uint32_t idx = static_cast<uint32_t>(g_dynPtrTable->keyPool.size());
                g_dynPtrTable->keyPool.push_back(stableKey);
                if (xfPtr != 0u) g_dynPtrTable->InsertIndexLocked(xfPtr, kDynPtrKindCullKey, idx);
                if (ptPtr != 0u) g_dynPtrTable->InsertIndexLocked(ptPtr, kDynPtrKindCullKey, idx);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_dynPtrTable->lock);
}

void __fastcall Hooked_RigidMeshCullCallback(void* self, uint32_t count, void* entities, void* viewCullInfo, void* cullOut) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const uint32_t n0 = IsMotionVectorsActive() ? ReadCullCountSeh(reinterpret_cast<uintptr_t>(cullOut)) : 0u;
    g_hookRigidCull->call<void>(self, count, entities, viewCullInfo, cullOut);
    RecordCulledRangeEntities(self, count, reinterpret_cast<uintptr_t>(cullOut), n0, 0xB0ULL, 0u);
}

void __fastcall Hooked_DynamicModelCullEntities(void* self, uint32_t count, void* entities, void* viewCullInfo, void* cullOut) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const uint32_t n0 = IsMotionVectorsActive() ? ReadCullCountSeh(reinterpret_cast<uintptr_t>(cullOut)) : 0u;
    g_hookDynModelCull->call<void>(self, count, entities, viewCullInfo, cullOut);
    RecordCulledRangeEntities(self, count, reinterpret_cast<uintptr_t>(cullOut), n0, 0xF0ULL, 0xF8ULL);
}

void __fastcall Hooked_VehicleWeaponProjBuild(void* self, uint32_t count, void* entities, void* viewCullInfo, void* cullOut) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const uint32_t n0 = IsMotionVectorsActive() ? ReadCullCountSeh(reinterpret_cast<uintptr_t>(cullOut)) : 0u;
    g_hookProjBuild->call<void>(self, count, entities, viewCullInfo, cullOut);
    RecordCulledRangeEntities(self, count, reinterpret_cast<uintptr_t>(cullOut), n0, 0xE0ULL, 0u);
}

bool ReadDebrisHeaderSeh(uintptr_t outAddr, uintptr_t& outEntries, uint32_t& outCount) noexcept {
    __try {
        outEntries = *reinterpret_cast<const uintptr_t*>(outAddr + 0x08ULL);
        outCount   = *reinterpret_cast<const uint32_t*>(outAddr + 0x10ULL);
        return ru::seh::IsPlausibleUserPtr(outEntries) && outCount > 0u && outCount <= 4096u;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadDebrisPartPtrSeh(uintptr_t entries, uint32_t i, uintptr_t& outPtPtr) noexcept {
    __try {
        outPtPtr = *reinterpret_cast<const uintptr_t*>(entries + static_cast<size_t>(i) * 0x70ULL + 0x60ULL);
        return outPtPtr != 0u;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hooked_DebrisWprBuild(void* self, void* rootViewState) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    g_hookDebrisBuild->call<void>(self, rootViewState);
    if (!IsMotionVectorsActive() || rootViewState == nullptr) {
        return;
    }
    uintptr_t entries = 0u;
    uint32_t  count   = 0u;
    if (!ReadDebrisHeaderSeh(reinterpret_cast<uintptr_t>(rootViewState), entries, count)) {
        return;
    }
    AcquireSRWLockExclusive(&g_dynPtrTable->lock);
    for (uint32_t i = 0u; i < count; ++i) {
        uintptr_t ptPtr = 0u;
        if (ReadDebrisPartPtrSeh(entries, i, ptPtr)) {
            const uint32_t idx = static_cast<uint32_t>(g_dynPtrTable->keyPool.size());
            g_dynPtrTable->keyPool.push_back(HashCombine64(reinterpret_cast<uintptr_t>(self), i));
            g_dynPtrTable->InsertIndexLocked(ptPtr, kDynPtrKindDebris, idx);
        }
    }
    ReleaseSRWLockExclusive(&g_dynPtrTable->lock);
}

bool ReadBuildAnimBonesResultSeh(
    uintptr_t  paramsAddr,
    uintptr_t  originOffsetAddr,
    uintptr_t& outBonesPtr,
    bool&      outHasOriginOffset,
    float      outOriginOffset[3]) noexcept {
    outBonesPtr        = 0u;
    outHasOriginOffset = false;
    outOriginOffset[0] = 0.0f;
    outOriginOffset[1] = 0.0f;
    outOriginOffset[2] = 0.0f;
    __try {
        if (!ru::seh::IsPlausibleUserPtr(paramsAddr)) {
            return false;
        }
        const uint32_t boneCount = *reinterpret_cast<const uint32_t*>(paramsAddr + kOffMeshParamsBoneOrVisCount);
        outBonesPtr = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffMeshParamsPartTransforms);
        if (boneCount == 0u || !ru::seh::IsPlausibleUserPtr(outBonesPtr)) {
            return false;
        }
        if (ru::seh::IsPlausibleUserPtr(originOffsetAddr)) {
            const float* off = reinterpret_cast<const float*>(originOffsetAddr);
            if (std::isfinite(off[0]) && std::isfinite(off[1]) && std::isfinite(off[2]) &&
                std::fabs(off[0]) < 1e7f && std::fabs(off[1]) < 1e7f && std::fabs(off[2]) < 1e7f &&
                (off[0] != 0.0f || off[1] != 0.0f || off[2] != 0.0f)) {
                outOriginOffset[0] = off[0];
                outOriginOffset[1] = off[1];
                outOriginOffset[2] = off[2];
                outHasOriginOffset = true;
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void ZeroOriginOffsetSeh(uintptr_t originOffsetAddr) noexcept {
    __try {
        if (ru::seh::IsPlausibleUserPtr(originOffsetAddr)) {
            float* off = reinterpret_cast<float*>(originOffsetAddr);
            off[0] = 0.0f;
            off[1] = 0.0f;
            off[2] = 0.0f;
            off[3] = 0.0f;
        }
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {}
}

void __fastcall Hooked_BuildAnimatableBoneTransforms(
    void*    params,
    void*    builder,
    float*   worldTransform,
    void*    poseProvider,
    void*    bindPoseArr,
    uint32_t defaultBoneCnt,
    void*    outOriginOffset) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    // buildAnimatableBoneTransforms only writes outOriginOffset when poseProvider returns
    // a bone array; zero it beforehand so uninitialized arena memory is never read as an offset.
    if (outOriginOffset != nullptr && IsMotionVectorsActive()) {
        ZeroOriginOffsetSeh(reinterpret_cast<uintptr_t>(outOriginOffset));
    }
    g_hookBuildAnimBones->call<void>(
        params, builder, worldTransform, poseProvider, bindPoseArr, defaultBoneCnt, outOriginOffset);
    if (!IsMotionVectorsActive() || params == nullptr || poseProvider == nullptr) {
        return;
    }
    uintptr_t bonesPtr = 0u;
    SkinnedPoseContext ctx{};
    ctx.stableKey = reinterpret_cast<uintptr_t>(poseProvider);
    if (ReadBuildAnimBonesResultSeh(
            reinterpret_cast<uintptr_t>(params),
            reinterpret_cast<uintptr_t>(outOriginOffset),
            bonesPtr, ctx.hasOriginOffset, ctx.originOffset)) {
        AcquireSRWLockExclusive(&g_dynPtrTable->lock);
        const uint32_t idx = static_cast<uint32_t>(g_dynPtrTable->skinnedPool.size());
        g_dynPtrTable->skinnedPool.push_back(ctx);
        g_dynPtrTable->InsertIndexLocked(bonesPtr, kDynPtrKindSkinned, idx);
        ReleaseSRWLockExclusive(&g_dynPtrTable->lock);
    }
}

// ---------------------------------------------------------------------------
// Pipeline Stage Mid-Hooks (Stage 15.5, Stage 21, Stage 22->23, Stage 24)
// ---------------------------------------------------------------------------

struct Stage15_5InputsPod {
    uint32_t                  viewIdx       = 0u;
    uint32_t                  width         = 0u;
    uint32_t                  height        = 0u;
    uint32_t                  currProjType  = 0u;
    uint32_t                  prevProjType  = 0u;
    uint8_t                   nativeCut     = 0u;
    uint8_t                   readOnlyDepth = 0u;
    uint8_t                   spriteDof     = 0u;
    float                     dt            = 0.0f;
    float                     currXf[16]{};
    float                     prevXf[16]{};
    float                     currViewAtOrig[16]{};
    float                     prevViewAtOrig[16]{};
    float                     currJitter[2]{};
    float                     prevJitter[2]{};
    float                     currProjF[16]{};
    float                     prevProjF[16]{};
    ID3D11DeviceContext*      d3dCtx        = nullptr;
    ID3D11ShaderResourceView* depthSrv      = nullptr;
    DebugBufferSrvs           dbgSrvs{};
};

bool ReadStage15_5InputsSeh(
    uintptr_t           wrAddr,
    uintptr_t           viewAddr,
    uintptr_t           renderCtx,
    bool                captureDbg,
    Stage15_5InputsPod& out) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) ||
            !ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(renderCtx)) {
            return false;
        }
        const uintptr_t wrs = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrs)) {
            return false;
        }
        out.readOnlyDepth = *reinterpret_cast<const uint8_t*>(wrs + kOffWrsReadOnlyDepthEnable);
        out.spriteDof     = *reinterpret_cast<const uint8_t*>(wrs + kOffWrsSpriteDofEnable);
        out.dt            = *reinterpret_cast<const float*>(wrAddr + kOffWorldRendererDeltaTime);

        const uint32_t rawViewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.viewIdx   = (rawViewIdx < kMaxViews) ? rawViewIdx : 0u;
        out.width     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalWidth);
        out.height    = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalHeight);
        out.nativeCut = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut);
        if (out.width < 4u || out.height < 4u || out.width > 16384u || out.height > 16384u) {
            return false;
        }

        out.d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtx + kOffDx11CtxD3dCtx);
        if (out.d3dCtx == nullptr) {
            return false;
        }
        const uintptr_t depthTexAddr = *reinterpret_cast<const uintptr_t*>(
            viewAddr + (out.readOnlyDepth ? kOffViewDepthTexReadOnly : kOffViewDepthTexFallback));
        if (!ru::seh::IsPlausibleUserPtr(depthTexAddr)) {
            return false;
        }
        out.depthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(depthTexAddr + kOffDx11TextureSrv);
        if (out.depthSrv == nullptr) {
            return false;
        }

        const uintptr_t currRv = viewAddr + kOffViewCurrRenderView;
        const uintptr_t prevRv = viewAddr + kOffViewPrevRenderView;
        const auto fnUpdate = reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices);
        if ((*reinterpret_cast<const uint8_t*>(currRv + kOffRenderViewDirtyFlags) & 1u) != 0u) {
            fnUpdate(reinterpret_cast<void*>(currRv));
        }
        if ((*reinterpret_cast<const uint8_t*>(prevRv + kOffRenderViewDirtyFlags) & 1u) != 0u) {
            fnUpdate(reinterpret_cast<void*>(prevRv));
        }

        out.currProjType = *reinterpret_cast<const uint32_t*>(currRv + kOffRenderViewProjType);
        out.prevProjType = *reinterpret_cast<const uint32_t*>(prevRv + kOffRenderViewProjType);
        std::memcpy(out.currXf,         reinterpret_cast<const void*>(currRv + kOffRenderViewTransform),      sizeof(out.currXf));
        std::memcpy(out.prevXf,         reinterpret_cast<const void*>(prevRv + kOffRenderViewTransform),      sizeof(out.prevXf));
        std::memcpy(out.currViewAtOrig, reinterpret_cast<const void*>(currRv + kOffRenderViewViewMatAtOrigin), sizeof(out.currViewAtOrig));
        std::memcpy(out.prevViewAtOrig, reinterpret_cast<const void*>(prevRv + kOffRenderViewViewMatAtOrigin), sizeof(out.prevViewAtOrig));
        std::memcpy(out.currJitter,     reinterpret_cast<const void*>(currRv + kOffRenderViewJitterOffset),   sizeof(out.currJitter));
        std::memcpy(out.prevJitter,     reinterpret_cast<const void*>(prevRv + kOffRenderViewJitterOffset),   sizeof(out.prevJitter));
        std::memcpy(out.currProjF,      reinterpret_cast<const void*>(currRv + kOffRenderViewProjMatrix),     sizeof(out.currProjF));
        std::memcpy(out.prevProjF,      reinterpret_cast<const void*>(prevRv + kOffRenderViewProjMatrix),     sizeof(out.prevProjF));

        if (captureDbg) {
            const uintptr_t linDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewLinearDepthTex);
            if (ru::seh::IsPlausibleUserPtr(linDepthObj)) {
                ID3D11ShaderResourceView* s = *reinterpret_cast<ID3D11ShaderResourceView* const*>(linDepthObj + kOffDx11TextureSrv);
                if (s != nullptr) {
                    s->AddRef();
                    out.dbgSrvs.linearDepthSrv = s;
                }
            }
            if (out.depthSrv != nullptr) {
                out.depthSrv->AddRef();
                out.dbgSrvs.rawDepthSrv = out.depthSrv;
            }
            for (size_t g = 0u; g < 4u; ++g) {
                const uintptr_t gbObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewGBuffer0Tex + g * 8u);
                if (ru::seh::IsPlausibleUserPtr(gbObj)) {
                    ID3D11ShaderResourceView* s = *reinterpret_cast<ID3D11ShaderResourceView* const*>(gbObj + kOffDx11TextureSrv);
                    if (s != nullptr) {
                        s->AddRef();
                        out.dbgSrvs.gbufferSrvs[g] = s;
                    }
                }
            }
            out.dbgSrvs.width  = out.width;
            out.dbgSrvs.height = out.height;
            out.dbgSrvs.valid  = (out.dbgSrvs.linearDepthSrv != nullptr);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void OnStage15_5DrawRootViewMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const uintptr_t wrAddr      = static_cast<uintptr_t>(ctx.r15);
    const uintptr_t viewAddr    = static_cast<uintptr_t>(ctx.rsi);
    const uintptr_t renderCtx   = static_cast<uintptr_t>(ctx.r14);
    const uintptr_t drawViewOut = static_cast<uintptr_t>(ctx.r12);

    SyncSmaaConsumerFromWorldRenderer(wrAddr);
    if (!IsMotionVectorsActive()) {
        ReleaseInactiveResources();
        return;
    }

    Stage15_5InputsPod in{};
    if (!ReadStage15_5InputsSeh(
            wrAddr, viewAddr, renderCtx,
            g_debugSrvsCaptureActive.load(std::memory_order_acquire), in)) {
        ReleaseDebugSrvs(in.dbgSrvs);
        return;
    }

    ID3D11Device* dev = nullptr;
    in.d3dCtx->GetDevice(&dev);
    if (dev == nullptr) {
        ReleaseDebugSrvs(in.dbgSrvs);
        return;
    }

    const bool isOrtho = (in.currProjType != 0u) || (in.prevProjType != 0u);
    double currProjUnjit[4][4]{}, prevProjUnjit[4][4]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            currProjUnjit[r][c] = static_cast<double>(in.currProjF[r * 4 + c]);
            prevProjUnjit[r][c] = static_cast<double>(in.prevProjF[r * 4 + c]);
        }
    }
    if (!isOrtho) {
        currProjUnjit[2][0] -= 2.0 * static_cast<double>(in.currJitter[0]);
        currProjUnjit[2][1] -= 2.0 * static_cast<double>(in.currJitter[1]);
        prevProjUnjit[2][0] -= 2.0 * static_cast<double>(in.prevJitter[0]);
        prevProjUnjit[2][1] -= 2.0 * static_cast<double>(in.prevJitter[1]);
    }

    const double currCamPos[3] = { in.currXf[12], in.currXf[13], in.currXf[14] };
    const double prevCamPos[3] = { in.prevXf[12], in.prevXf[13], in.prevXf[14] };

    double currWorldRel[4][4] = {
        {in.currXf[0], in.currXf[1], in.currXf[2], 0.0},
        {in.currXf[4], in.currXf[5], in.currXf[6], 0.0},
        {in.currXf[8], in.currXf[9], in.currXf[10], 0.0},
        {0.0,          0.0,          0.0,           1.0},
    };
    double prevRot[4][4] = {
        {in.prevXf[0], in.prevXf[1], in.prevXf[2], 0.0},
        {in.prevXf[4], in.prevXf[5], in.prevXf[6], 0.0},
        {in.prevXf[8], in.prevXf[9], in.prevXf[10], 0.0},
        {0.0,          0.0,          0.0,           1.0},
    };
    double prevCamRel[4][4] = {
        {in.prevXf[0], in.prevXf[1], in.prevXf[2], 0.0},
        {in.prevXf[4], in.prevXf[5], in.prevXf[6], 0.0},
        {in.prevXf[8], in.prevXf[9], in.prevXf[10], 0.0},
        {prevCamPos[0] - currCamPos[0], prevCamPos[1] - currCamPos[1], prevCamPos[2] - currCamPos[2], 1.0},
    };

    double currSkyView[4][4]{}, prevSkyView[4][4]{}, invCurrSkyView[4][4]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            currSkyView[r][c] = static_cast<double>(in.currViewAtOrig[r * 4 + c]);
            prevSkyView[r][c] = static_cast<double>(in.prevViewAtOrig[r * 4 + c]);
        }
    }

    double currViewAtOrigin[4][4]{}, prevViewAtOrigin[4][4]{}, invCurrProj[4][4]{}, prevViewRel[4][4]{};
    double currToPrev[4][4]{};
    double currSkyToPrev[4][4]{};
    double maxIdentityDev = 1.0;
    bool mathOk = !isOrtho &&
        InvertMat4d(currWorldRel, currViewAtOrigin) &&
        InvertMat4d(prevRot, prevViewAtOrigin) &&
        InvertMat4d(currProjUnjit, invCurrProj) &&
        InvertMat4d(prevCamRel, prevViewRel);
    bool skyMathOk = mathOk && InvertMat4d(currSkyView, invCurrSkyView);

    ViewCB viewCb{};
    if (mathOk) {
        double tmp1[4][4]{}, tmp2[4][4]{};
        MulMat4d(invCurrProj, currWorldRel, tmp1);
        MulMat4d(tmp1, prevViewRel, tmp2);
        MulMat4d(tmp2, prevProjUnjit, currToPrev);
        if (skyMathOk) {
            MulMat4d(invCurrProj, invCurrSkyView, tmp1);
            MulMat4d(tmp1, prevSkyView, tmp2);
            MulMat4d(tmp2, prevProjUnjit, currSkyToPrev);
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) {
                    if (!std::isfinite(currSkyToPrev[r][c])) {
                        skyMathOk = false;
                    }
                }
            }
        }
        maxIdentityDev = 0.0;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                if (!std::isfinite(currToPrev[r][c])) {
                    mathOk = false;
                } else {
                    const double matDev = std::fabs(currToPrev[r][c] - ((r == c) ? 1.0 : 0.0));
                    if (matDev > maxIdentityDev) {
                        maxIdentityDev = matDev;
                    }
                }
            }
        }
        double vpUnjit[4][4]{}, vpPrev[4][4]{};
        const auto& currV = skyMathOk ? currSkyView : currViewAtOrigin;
        const auto& prevV = skyMathOk ? prevSkyView : prevViewAtOrigin;
        MulMat4d(currV, currProjUnjit, vpUnjit);
        MulMat4d(prevV, prevProjUnjit, vpPrev);
        // Populate column-major currCrViewProjJit in FP32 matching ShaderViewConst::fillTransformMatrices
        // so SV_Position dp4 depth matches the native G-Buffer pass bit-for-bit.
        float currVf[4][4]{};
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                currVf[r][c] = skyMathOk ? in.currViewAtOrig[r * 4 + c] : static_cast<float>(currViewAtOrigin[r][c]);
            }
        }
        for (int col = 0; col < 4; ++col) {
            const float p0 = in.currProjF[0 + col];
            const float p1 = in.currProjF[4 + col];
            const float p2 = in.currProjF[8 + col];
            const float p3 = in.currProjF[12 + col];
            for (int row = 0; row < 4; ++row) {
                const float s01  = (currVf[row][1] * p1) + (currVf[row][0] * p0);
                const float s012 = s01 + (currVf[row][2] * p2);
                viewCb.currCrViewProjJit[col][row] = s012 + (currVf[row][3] * p3);
            }
        }
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                viewCb.currCrViewProjUnjit[r][c] = static_cast<float>(vpUnjit[r][c]);
                viewCb.prevCrViewProjUnjit[r][c] = static_cast<float>(vpPrev[r][c]);
            }
        }
        viewCb.currCamPos[0] = static_cast<float>(currCamPos[0]);
        viewCb.currCamPos[1] = static_cast<float>(currCamPos[1]);
        viewCb.currCamPos[2] = static_cast<float>(currCamPos[2]);
        viewCb.currCamPos[3] = 0.0f;
        viewCb.prevCamPos[0] = static_cast<float>(prevCamPos[0]);
        viewCb.prevCamPos[1] = static_cast<float>(prevCamPos[1]);
        viewCb.prevCamPos[2] = static_cast<float>(prevCamPos[2]);
        viewCb.prevCamPos[3] = 0.0f;
    }

    const bool isCut = (in.nativeCut != 0u) || !mathOk;
    const bool isStaticCamera = (!isCut && maxIdentityDev < 1e-6);

    CamMvCB camCb{};
    camCb.frameDims[0] = in.width;
    camCb.frameDims[1] = in.height;
    camCb.rcpFrame[0]  = 1.0f / static_cast<float>(in.width);
    camCb.rcpFrame[1]  = 1.0f / static_cast<float>(in.height);
    camCb.flags        = (isCut ? 1u : 0u) | (isStaticCamera ? 2u : 0u);
    if (mathOk) {
        const double uvToNdc[4][4] = {
            { 2.0,  0.0, 0.0, 0.0},
            { 0.0, -2.0, 0.0, 0.0},
            { 0.0,  0.0, 1.0, 0.0},
            {-1.0,  1.0, 0.0, 1.0},
        };
        const double clipToUvW[4][4] = {
            {0.5,  0.0, 0.0, 0.0},
            {0.0, -0.5, 0.0, 0.0},
            {0.0,  0.0, 0.0, 0.0},
            {0.5,  0.5, 1.0, 1.0},
        };
        double t0[4][4]{}, mUv[4][4]{};
        MulMat4d(uvToNdc, currToPrev, t0);
        MulMat4d(t0, clipToUvW, mUv);
        for (int c = 0; c < 3; ++c) {
            camCb.reprojX[c] = static_cast<float>(mUv[0][c]);
            camCb.reprojY[c] = static_cast<float>(mUv[1][c]);
            camCb.reprojZ[c] = static_cast<float>(mUv[2][c]);
            camCb.reprojW[c] = static_cast<float>(mUv[3][c]);
        }
        if (skyMathOk) {
            MulMat4d(uvToNdc, currSkyToPrev, t0);
            MulMat4d(t0, clipToUvW, mUv);
            for (int c = 0; c < 3; ++c) {
                camCb.reprojSkyX[c] = static_cast<float>(mUv[0][c]);
                camCb.reprojSkyY[c] = static_cast<float>(mUv[1][c]);
                camCb.reprojSkyZ[c] = static_cast<float>(mUv[2][c]);
                camCb.reprojSkyW[c] = static_cast<float>(mUv[3][c]);
            }
        } else {
            for (int c = 0; c < 3; ++c) {
                camCb.reprojSkyX[c] = camCb.reprojX[c];
                camCb.reprojSkyY[c] = camCb.reprojY[c];
                camCb.reprojSkyZ[c] = camCb.reprojZ[c];
                camCb.reprojSkyW[c] = camCb.reprojW[c];
            }
        }
    } else {
        camCb.reprojX[0]    = 1.0f;
        camCb.reprojY[1]    = 1.0f;
        camCb.reprojW[2]    = 1.0f;
        camCb.reprojSkyX[0] = 1.0f;
        camCb.reprojSkyY[1] = 1.0f;
        camCb.reprojSkyW[2] = 1.0f;
    }

    const bool needDynTag    = g_dynamicTagDebugActive.load(std::memory_order_acquire);
    const MvGpuPassHook passHook = g_gpuPassHook.load(std::memory_order_acquire);

    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[in.viewIdx];
    ReleaseDebugSrvs(v.debugSrvs);
    v.debugSrvs = in.dbgSrvs;
    if (!EnsureShadersReady(dev) || !EnsurePerViewTargets(v, dev, in.width, in.height, needDynTag)) {
        ReleaseDebugSrvs(v.debugSrvs);
        ReleaseSRWLockExclusive(&g_gpuLock);
        SafeRelease(dev);
        return;
    }

    ++v.frameCounter;
    v.stage21Taken            = false;
    v.stage21SkippedEmpty     = false;
    v.stage22PostTmValid      = false;
    v.currFrameDofPassthrough = false;
    v.stage24Taken            = false;
    v.stage24PreSrv           = nullptr;
    v.lastDrawViewOut       = drawViewOut;
    v.lastCurrCamPos[0]     = currCamPos[0];
    v.lastCurrCamPos[1]     = currCamPos[1];
    v.lastCurrCamPos[2]     = currCamPos[2];
    v.lastViewCb            = viewCb;
    v.lastViewMatricesValid = mathOk;
    if (v.lastDepthSrv != in.depthSrv) {
        SafeRelease(v.lastDepthSrv);
        v.lastDepthSrv = in.depthSrv;
        if (v.lastDepthSrv != nullptr) {
            v.lastDepthSrv->AddRef();
        }
    }
    if (isCut) {
        ClearPrevTransformMap(v.prevTransforms);
        v.historyReset = true;
    } else {
        v.historyReset = false;
    }

    const float rawWindT = g_vegWindTime.load(std::memory_order_acquire);
    float prevWindT = v.hasPrevWindTime ? v.prevWindTime : rawWindT;
    float currWindT = rawWindT;
    if (currWindT < prevWindT - (kWindWrapPeriod * 0.5f)) {
        currWindT += kWindWrapPeriod;
    }
    v.prevWindTime    = rawWindT;
    v.hasPrevWindTime = true;

    SavedD3dState saved{};
    SaveD3dState(in.d3dCtx, saved);
    if (saved.dsv != nullptr) {
        EnsureReadOnlyDsv(v, dev, saved.dsv);
    }

    bool depthSrvBoundOnPs0 = false;
    if (passHook != nullptr) {
        passHook(in.d3dCtx, 0u, true);
    }
    if (isCut || isStaticCamera) {
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        in.d3dCtx->ClearRenderTargetView(v.mvRtv, zero);
    } else {
        UpdateConstantBuffer(in.d3dCtx, g_shaders->cbCamMv, camCb);
        const float blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width    = static_cast<float>(in.width);
        vp.Height   = static_cast<float>(in.height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        in.d3dCtx->OMSetRenderTargets(1u, &v.mvRtv, nullptr);
        in.d3dCtx->RSSetViewports(1u, &vp);
        in.d3dCtx->RSSetState(g_shaders->rsCullNone);
        in.d3dCtx->OMSetDepthStencilState(g_shaders->dssDisabled, 0u);
        in.d3dCtx->OMSetBlendState(g_shaders->bsOpaque, blendFactor, 0xFFFFFFFFu);
        in.d3dCtx->IASetInputLayout(nullptr);
        in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        in.d3dCtx->VSSetShader(g_shaders->vsFullscreen, nullptr, 0u);
        in.d3dCtx->PSSetShader(g_shaders->psCamMv, nullptr, 0u);
        in.d3dCtx->GSSetShader(nullptr, nullptr, 0u);
        in.d3dCtx->HSSetShader(nullptr, nullptr, 0u);
        in.d3dCtx->DSSetShader(nullptr, nullptr, 0u);
        in.d3dCtx->PSSetConstantBuffers(0u, 1u, &g_shaders->cbCamMv);
        in.d3dCtx->PSSetShaderResources(0u, 1u, &in.depthSrv);
        in.d3dCtx->Draw(3u, 0u);
        depthSrvBoundOnPs0 = true;
    }
    if (passHook != nullptr) {
        passHook(in.d3dCtx, 0u, false);
    }

    if (!isCut && mathOk && saved.dsv != nullptr) {
        if (passHook != nullptr) {
            passHook(in.d3dCtx, 1u, true);
        }
        ID3D11DepthStencilView* const roDsv = EnsureReadOnlyDsv(v, dev, saved.dsv);
        const bool hasDepthShell = (roDsv != nullptr && in.depthSrv != nullptr);
        if (!hasDepthShell && depthSrvBoundOnPs0) {
            ID3D11ShaderResourceView* nullPsSrv = nullptr;
            in.d3dCtx->PSSetShaderResources(0u, 1u, &nullPsSrv);
            depthSrvBoundOnPs0 = false;
        }
        ID3D11DepthStencilView* const stageBDsv = hasDepthShell ? roDsv : saved.dsv;
        ID3D11RenderTargetView* rtvs[2] = { v.mvRtv, needDynTag ? v.dynTagRtv : nullptr };
        const UINT rtvCount = (needDynTag && v.dynTagRtv != nullptr) ? 2u : 1u;
        in.d3dCtx->OMSetRenderTargets(rtvCount, rtvs, stageBDsv);
        if (hasDepthShell && !depthSrvBoundOnPs0) {
            in.d3dCtx->PSSetShaderResources(0u, 1u, &in.depthSrv);
            depthSrvBoundOnPs0 = true;
        }
        if (isStaticCamera) {
            in.d3dCtx->GSSetShader(nullptr, nullptr, 0u);
            in.d3dCtx->HSSetShader(nullptr, nullptr, 0u);
            in.d3dCtx->DSSetShader(nullptr, nullptr, 0u);
            D3D11_VIEWPORT vp{};
            vp.TopLeftX = 0.0f;
            vp.TopLeftY = 0.0f;
            vp.Width    = static_cast<float>(in.width);
            vp.Height   = static_cast<float>(in.height);
            vp.MinDepth = 0.0f;
            vp.MaxDepth = 1.0f;
            in.d3dCtx->RSSetViewports(1u, &vp);
        }

        RenderStageBForView(
            dev, in.d3dCtx, v, drawViewOut,
            currCamPos, prevCamPos, viewCb,
            currWindT, prevWindT,
            needDynTag && v.dynTagRtv != nullptr,
            hasDepthShell);

        if (passHook != nullptr) {
            passHook(in.d3dCtx, 1u, false);
        }
    }

    if (depthSrvBoundOnPs0) {
        ID3D11ShaderResourceView* nullPsSrv = nullptr;
        in.d3dCtx->PSSetShaderResources(0u, 1u, &nullPsSrv);
    }

    RestoreD3dState(in.d3dCtx, saved);
    v.valid = true;
    ReleaseSRWLockExclusive(&g_gpuLock);
    SafeRelease(dev);
}

bool ReadStage22_23InputsSeh(
    uintptr_t                  viewAddr,
    uintptr_t                  renderCtx,
    uint32_t&                  outViewIdx,
    bool&                      outSpriteDof,
    ID3D11DeviceContext*&      outCtx,
    ID3D11ShaderResourceView*& outPostHdrSrv) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtx)) {
            return false;
        }
        const uint32_t rawViewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        outViewIdx   = (rawViewIdx < kMaxViews) ? rawViewIdx : 0u;
        outSpriteDof = (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewSpriteDofEnabled) != 0u);
        outCtx       = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtx + kOffDx11CtxD3dCtx);
        const uint8_t mbEnabled = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewMotionBlurEnabled);
        const size_t activeIdx  = (mbEnabled != 0u) ? 1u : 0u;
        const uintptr_t hdrObj  = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr0Tex + activeIdx * 8u);
        if (ru::seh::IsPlausibleUserPtr(hdrObj)) {
            outPostHdrSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(hdrObj + kOffDx11TextureSrv);
        }
        return (outCtx != nullptr) && (outPostHdrSrv != nullptr);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

uint32_t CountDispatchListBlocksSeh(uintptr_t drawViewOut, size_t fieldOff) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(drawViewOut)) {
            return 0u;
        }
        const uintptr_t disp = *reinterpret_cast<const uintptr_t*>(drawViewOut + fieldOff);
        if (!ru::seh::IsPlausibleUserPtr(disp)) {
            return 0u;
        }
        const uint32_t chunkCount = *reinterpret_cast<const uint32_t*>(disp + kOffDispatchListChunkCount);
        if (chunkCount == 0u || chunkCount > 256u) {
            return 0u;
        }
        const uintptr_t chunksPtr = *reinterpret_cast<const uintptr_t*>(disp + kOffDispatchListChunksPtr);
        if (!ru::seh::IsPlausibleUserPtr(chunksPtr)) {
            return 0u;
        }
        uint32_t totalBlocks = 0u;
        for (uint32_t c = 0u; c < chunkCount; ++c) {
            totalBlocks += *reinterpret_cast<const uint32_t*>(
                chunksPtr + static_cast<size_t>(c) * kDispatchChunkStride + kOffDispatchChunkBlockCount);
        }
        return totalBlocks;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return 0u;
    }
}

void OnStage22_23Mid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!IsMotionVectorsActive()) {
        return;
    }
    uint32_t viewIdx   = 0u;
    bool     spriteDof = false;
    ID3D11DeviceContext*      d3dCtx     = nullptr;
    ID3D11ShaderResourceView* postHdrSrv = nullptr;
    if (!ReadStage22_23InputsSeh(
            static_cast<uintptr_t>(ctx.rsi),
            static_cast<uintptr_t>(ctx.r14),
            viewIdx, spriteDof, d3dCtx, postHdrSrv)) {
        return;
    }
    const uint32_t s24Blocks = CountDispatchListBlocksSeh(
        static_cast<uintptr_t>(ctx.r12), kOffDrawViewOutStage24Dispatch);

    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[viewIdx];
    if (v.valid) {
        const bool doClear = v.stage21SkippedEmpty && (v.reactiveRtv != nullptr);
        const bool doDiff  = !v.stage21SkippedEmpty && v.stage21Taken;
        v.stage21SkippedEmpty = false;
        v.stage21Taken        = false;
        v.stage22PostTmValid  = false;

        if (doClear || doDiff) {
            // When Stage 24 foreground transparents are present and DoF is off or expected to
            // passthrough, write the tonemapped post-Stage-21 HDR into preTm2Tex via MRT1 so
            // Stage 24 Pre skips a redundant full-frame HDR snapshot read.
            const bool wantPostTmSnap = doDiff && (s24Blocks != 0u) &&
                (!spriteDof || v.lastDofPassthrough) && EnsurePreTm2Target(v) &&
                (g_shaders->psReactiveDiffAndSnap != nullptr);
            std::vector<std::shared_ptr<FinishedDrawListData>> emitterLists;
            CollectEmitterDrawLists(v, emitterLists);

            if (emitterLists.empty()) {
                if (doClear) {
                    const MvGpuPassHook passHook = g_gpuPassHook.load(std::memory_order_acquire);
                    if (passHook != nullptr) {
                        passHook(d3dCtx, 2u, true);
                    }
                    const FLOAT zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    d3dCtx->ClearRenderTargetView(v.reactiveRtv, zero);
                    if (passHook != nullptr) {
                        passHook(d3dCtx, 2u, false);
                    }
                } else {
                    DispatchReactivePass(d3dCtx, v, v.preTmSrv, postHdrSrv, false, wantPostTmSnap);
                    v.stage22PostTmValid = wantPostTmSnap;
                }
            } else {
                const MvGpuPassHook passHook = g_gpuPassHook.load(std::memory_order_acquire);
                if (passHook != nullptr) {
                    passHook(d3dCtx, 2u, true);
                }
                SavedD3dState saved{};
                SaveD3dState(d3dCtx, saved);

                if (doClear) {
                    const FLOAT zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    d3dCtx->ClearRenderTargetView(v.reactiveRtv, zero);
                } else {
                    DrawReactiveFullscreenPs(d3dCtx, v, v.preTmSrv, postHdrSrv, false, wantPostTmSnap);
                    v.stage22PostTmValid = wantPostTmSnap;
                }
                StampOpaqueEmittersIntoReactiveBody(d3dCtx, v, emitterLists);

                RestoreD3dState(d3dCtx, saved);
                if (passHook != nullptr) {
                    passHook(d3dCtx, 2u, false);
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_gpuLock);
}

bool ReadStage24PreInputsSeh(
    uintptr_t             viewAddr,
    uintptr_t             renderCtx,
    uintptr_t             drawViewOut,
    uint32_t&             outViewIdx,
    uint32_t&             outActiveIdx,
    bool&                 outSpriteDof,
    uint32_t&             outBlockCount,
    ID3D11DeviceContext*& outCtx) noexcept {
    outBlockCount = CountDispatchListBlocksSeh(drawViewOut, kOffDrawViewOutStage24Dispatch);
    if (outBlockCount == 0u) {
        return false;
    }
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(renderCtx)) {
            return false;
        }
        const uint32_t rawViewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        outViewIdx   = (rawViewIdx < kMaxViews) ? rawViewIdx : 0u;
        outCtx       = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtx + kOffDx11CtxD3dCtx);
        const uint8_t mb  = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewMotionBlurEnabled);
        const uint8_t dof = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewSpriteDofEnabled);
        outSpriteDof = (dof != 0u);
        outActiveIdx = (mb != dof) ? 1u : 0u;
        return outCtx != nullptr;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void OnStage24PreMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!IsMotionVectorsActive()) {
        return;
    }
    const uintptr_t viewAddr = static_cast<uintptr_t>(ctx.rsi);
    uint32_t viewIdx    = 0u;
    uint32_t activeIdx  = 0u;
    bool     spriteDof  = false;
    uint32_t blockCount = 0u;
    ID3D11DeviceContext* d3dCtx = nullptr;
    if (!ReadStage24PreInputsSeh(
            viewAddr, static_cast<uintptr_t>(ctx.r14), static_cast<uintptr_t>(ctx.r12),
            viewIdx, activeIdx, spriteDof, blockCount, d3dCtx)) {
        return;
    }

    if (!g_loggedStage24Reactive.exchange(true, std::memory_order_acq_rel)) {
        log::Info("MotionVectors: Stage 24 reactive accum active (blocks=%u, spriteDof=%u).", blockCount, spriteDof ? 1u : 0u);
    }

    ID3D11ShaderResourceView* srcSrv = nullptr;
    ReadReactiveHdrSrvSeh(viewAddr, activeIdx, srcSrv);

    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[viewIdx];
    if (v.valid) {
        if (spriteDof) {
            v.lastDofPassthrough = v.currFrameDofPassthrough;
        }
        const bool canReuse = v.stage22PostTmValid && (v.preTm2Srv != nullptr) &&
            (!spriteDof || v.currFrameDofPassthrough);
        v.stage22PostTmValid = false;
        if (canReuse) {
            v.stage24Taken  = true;
            v.stage24PreSrv = v.preTm2Srv;
        } else if (srcSrv != nullptr) {
            v.stage24Taken  = DispatchReactiveSnapshot(d3dCtx, v, srcSrv);
            v.stage24PreSrv = v.stage24Taken ? v.preTmSrv : nullptr;
        } else {
            v.stage24Taken  = false;
            v.stage24PreSrv = nullptr;
        }
    }
    ReleaseSRWLockExclusive(&g_gpuLock);
}

bool ReadStage24PostInputsSeh(
    uintptr_t                  viewAddr,
    uintptr_t                  renderCtx,
    uint32_t&                  outViewIdx,
    ID3D11DeviceContext*&      outCtx,
    ID3D11ShaderResourceView*& outPostHdrSrv) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtx)) {
            return false;
        }
        const uint32_t rawViewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        outViewIdx = (rawViewIdx < kMaxViews) ? rawViewIdx : 0u;
        outCtx     = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtx + kOffDx11CtxD3dCtx);
        const uint8_t mb  = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewMotionBlurEnabled);
        const uint8_t dof = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewSpriteDofEnabled);
        const size_t activeIdx = (mb != dof) ? 1u : 0u;
        const uintptr_t hdrObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr0Tex + activeIdx * 8u);
        if (ru::seh::IsPlausibleUserPtr(hdrObj)) {
            outPostHdrSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(hdrObj + kOffDx11TextureSrv);
        }
        return (outCtx != nullptr) && (outPostHdrSrv != nullptr);
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

void OnStage24PostMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!IsMotionVectorsActive()) {
        return;
    }
    uint32_t viewIdx = 0u;
    ID3D11DeviceContext*      d3dCtx     = nullptr;
    ID3D11ShaderResourceView* postHdrSrv = nullptr;
    if (!ReadStage24PostInputsSeh(
            static_cast<uintptr_t>(ctx.rsi),
            static_cast<uintptr_t>(ctx.r14),
            viewIdx, d3dCtx, postHdrSrv)) {
        return;
    }

    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[viewIdx];
    if (v.valid && v.stage24Taken && v.stage24PreSrv != nullptr) {
        DispatchReactivePass(d3dCtx, v, v.stage24PreSrv, postHdrSrv, true, false);
    }
    v.stage24Taken  = false;
    v.stage24PreSrv = nullptr;
    ReleaseSRWLockExclusive(&g_gpuLock);
}

bool ReadPreMainTransparentInputsSeh(
    uintptr_t             wrAddr,
    uintptr_t             viewAddr,
    uintptr_t             ctxAddr,
    uint32_t&             outViewIdx,
    uint32_t&             outActiveIdx,
    bool&                 outSpriteDof,
    ID3D11DeviceContext*& outCtx) noexcept {
    __try {
        const uintptr_t wrs = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (ru::seh::IsPlausibleUserPtr(wrs)) {
            outSpriteDof = (*reinterpret_cast<const uint8_t*>(wrs + kOffWrsSpriteDofEnable) != 0u);
        }
        const uint32_t rawViewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        outViewIdx   = (rawViewIdx < kMaxViews) ? rawViewIdx : 0u;
        outActiveIdx = (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewMotionBlurEnabled) != 0u) ? 1u : 0u;
        outCtx       = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffDx11CtxD3dCtx);
        return outCtx != nullptr;
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        return false;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public Interface
// ---------------------------------------------------------------------------

void OnPreMainTransparent(void* worldRenderer, void* view, void* renderCtx, void* drawViewOutput) noexcept {
    if (!IsMotionVectorsActive() || worldRenderer == nullptr || view == nullptr || renderCtx == nullptr) {
        return;
    }
    const uintptr_t viewAddr = reinterpret_cast<uintptr_t>(view);
    uint32_t viewIdx   = 0u;
    uint32_t activeIdx = 0u;
    bool     spriteDof = false;
    ID3D11DeviceContext* d3dCtx = nullptr;
    if (!ReadPreMainTransparentInputsSeh(
            reinterpret_cast<uintptr_t>(worldRenderer), viewAddr, reinterpret_cast<uintptr_t>(renderCtx),
            viewIdx, activeIdx, spriteDof, d3dCtx)) {
        return;
    }

    const uintptr_t drawViewOut = reinterpret_cast<uintptr_t>(drawViewOutput);
    const uint32_t mainBlocks = (drawViewOut != 0u) ? CountDispatchListBlocksSeh(drawViewOut, kOffDrawViewOutMainTranspDispatch) : 1u;
    const uint32_t halfBlocks = (drawViewOut != 0u) ? CountDispatchListBlocksSeh(drawViewOut, kOffDrawViewOutHalfResDispatch) : 0u;
    const bool hasStage21Work = (mainBlocks != 0u) || (halfBlocks != 0u);
    if (!hasStage21Work) {
        AcquireSRWLockExclusive(&g_gpuLock);
        PerViewResources& v = g_viewPool->views[viewIdx];
        if (v.valid) {
            v.stage21Taken        = false;
            v.stage21SkippedEmpty = true;
        }
        ReleaseSRWLockExclusive(&g_gpuLock);
        return;
    }

    ID3D11ShaderResourceView* srcSrv = nullptr;
    if (!ReadReactiveHdrSrvSeh(viewAddr, activeIdx, srcSrv)) {
        return;
    }

    uint32_t logRW   = 0u;
    uint32_t logRH   = 0u;
    uint32_t logFmt  = 0u;
    bool     logHalf = false;
    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[viewIdx];
    if (v.valid) {
        v.stage21Taken        = DispatchReactiveSnapshot(d3dCtx, v, srcSrv);
        v.stage21SkippedEmpty = false;
        logRW   = v.reactiveWidth;
        logRH   = v.reactiveHeight;
        logFmt  = static_cast<uint32_t>(v.preTmFmt);
        logHalf = v.reactiveHalfRes;
    }
    ReleaseSRWLockExclusive(&g_gpuLock);

    if (logRW > 0u && !g_loggedFirstReactive.exchange(true, std::memory_order_acq_rel)) {
        const uint32_t s24Blocks = (drawViewOut != 0u) ? CountDispatchListBlocksSeh(drawViewOut, kOffDrawViewOutStage24Dispatch) : 0u;
        log::Info(
            "MotionVectors: Reactive active (%ux%u half=%u snapFmt=%u, s21Main=%u, s21Half=%u, s24=%u, spriteDof=%u).",
            logRW,
            logRH,
            logHalf ? 1u : 0u,
            logFmt,
            mainBlocks,
            halfBlocks,
            s24Blocks,
            spriteDof ? 1u : 0u);
    }
}

void SetMvConsumerActive(MvConsumer consumer, bool active) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    const uint32_t bit = static_cast<uint32_t>(consumer);
    if (active) {
        g_consumerMask.fetch_or(bit, std::memory_order_acq_rel);
        StartAsyncShaderPrecompile();
    } else {
        g_consumerMask.fetch_and(~bit, std::memory_order_acq_rel);
    }
}

bool IsMotionVectorsActive() noexcept {
    return !g_shuttingDown.load(std::memory_order_acquire) &&
           g_consumerMask.load(std::memory_order_acquire) != 0u;
}

void OnCleanExitMotionVectors() noexcept {
    g_shuttingDown.store(true, std::memory_order_release);
    ReleaseInactiveResources();
}

void SetDynamicTagDebugActive(bool active) noexcept {
    g_dynamicTagDebugActive.store(active, std::memory_order_release);
}

void SetDebugSrvsCaptureActive(bool active) noexcept {
    // Release of v.debugSrvs happens exclusively on the render thread (next Stage 15.5 or
    // ReleaseInactiveResources) so RenderBufferViewer never observes a COM pointer released off-thread.
    g_debugSrvsCaptureActive.store(active, std::memory_order_release);
}

void NotifyDofPassthrough(uint32_t viewIndex, bool passthrough) noexcept {
    if (viewIndex >= kMaxViews || g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[viewIndex];
    v.currFrameDofPassthrough = passthrough;
    v.lastDofPassthrough      = passthrough;
    ReleaseSRWLockExclusive(&g_gpuLock);
}

MotionVectorViewResources GetMotionVectorViewResources(uint32_t viewIndex) noexcept {
    MotionVectorViewResources out{};
    if (viewIndex >= kMaxViews || !IsMotionVectorsActive()) {
        return out;
    }
    AcquireSRWLockShared(&g_gpuLock);
    const PerViewResources& v = g_viewPool->views[viewIndex];
    if (v.valid) {
        out.mvSrv          = v.mvSrv;
        out.reactiveSrv    = v.reactiveSrv;
        out.dynamicTagSrv  = g_dynamicTagDebugActive.load(std::memory_order_acquire) ? v.dynTagSrv : nullptr;
        out.width          = v.width;
        out.height         = v.height;
        out.reactiveWidth  = v.reactiveWidth;
        out.reactiveHeight = v.reactiveHeight;
        out.historyReset   = v.historyReset;
        out.valid          = (out.mvSrv != nullptr);
    }
    ReleaseSRWLockShared(&g_gpuLock);
    return out;
}

DebugBufferSrvs GetViewDebugSrvs(uint32_t viewIndex) noexcept {
    DebugBufferSrvs out{};
    if (viewIndex >= kMaxViews || !IsMotionVectorsActive() ||
        !g_debugSrvsCaptureActive.load(std::memory_order_acquire)) {
        return out;
    }
    AcquireSRWLockShared(&g_gpuLock);
    out = g_viewPool->views[viewIndex].debugSrvs;
    ReleaseSRWLockShared(&g_gpuLock);
    return out;
}

void SetMvGpuPassHook(MvGpuPassHook hook) noexcept {
    g_gpuPassHook.store(hook, std::memory_order_release);
}

void InstallMotionVectors() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    StartAsyncShaderPrecompile();

    struct MidPdataSite {
        uintptr_t   addr;
        const char* label;
    };
    static constexpr MidPdataSite kMidPdataSites[4] = {
        { kAddrDrawRootViewStage15_5,  "WorldRenderer::drawRootViewStage15_5" },
        { kAddrDrawRootViewStage22_23, "WorldRenderer::drawRootViewStage22_23" },
        { kAddrDrawRootViewStage24Pre, "WorldRenderer::drawRootViewStage24Pre" },
        { kAddrDrawRootViewStage24Post,"WorldRenderer::drawRootViewStage24Post" },
    };
    for (const MidPdataSite& site : kMidPdataSites) {
        if (!ru::hooks::VerifyFunctionPdataContaining(
                site.addr, kAddrDrawRootViewBegin, kAddrDrawRootViewEnd, site.label, true)) {
            g_installed.store(false, std::memory_order_release);
            return;
        }
    }

    ru::hooks::HookTransaction tx{};
    tx.SetDrainCounter(&g_activeHookCalls);

    bool ok = true;
    ok = ok && tx.AddInlineVerified(g_hookWorldRendererDraw, kAddrWorldRendererDraw, kAddrWorldRendererDrawEnd, kBytesWorldRendererDraw, sizeof(kBytesWorldRendererDraw), reinterpret_cast<void*>(&Hooked_WorldRendererDraw), "WorldRenderer::draw", true);
    ok = ok && tx.AddInlineVerified(g_hookBuildDispatch, kAddrShaderRendererBuildDisp, kAddrShaderRendererBuildDispEnd, kBytesShaderRendererBuildDisp, sizeof(kBytesShaderRendererBuildDisp), reinterpret_cast<void*>(&Hooked_ShaderRendererBuildDispatch), "ShaderRenderer::buildDispatch", true);
    ok = ok && tx.AddInlineVerified(g_hookDrawListBegin, kAddrShaderDrawListBegin, kAddrShaderDrawListBeginEnd, kBytesShaderDrawListBegin, sizeof(kBytesShaderDrawListBegin), reinterpret_cast<void*>(&Hooked_ShaderDrawListBegin), "ShaderDrawList::begin", true);
    ok = ok && tx.AddInlineVerified(g_hookDrawListFinish, kAddrShaderDrawListFinish, kAddrShaderDrawListFinishEnd, kBytesShaderDrawListFinish, sizeof(kBytesShaderDrawListFinish), reinterpret_cast<void*>(&Hooked_ShaderDrawListFinish), "ShaderDrawList::finish", true);
    ok = ok && tx.AddInlineVerified(g_hookDrawListAddDrawCall, kAddrShaderDrawListAddDrawCall, kAddrShaderDrawListAddDrawCallEnd, kBytesShaderDrawListAddDrawCall, sizeof(kBytesShaderDrawListAddDrawCall), reinterpret_cast<void*>(&Hooked_ShaderDrawListAddDrawCall), "ShaderDrawList::addDrawCall", true);
    ok = ok && tx.AddInlineVerified(g_hookFlushComposite, kAddrMeshBatcherFlushComposite, kAddrMeshBatcherFlushCompEnd, kBytesMeshBatcherFlushComp, sizeof(kBytesMeshBatcherFlushComp), reinterpret_cast<void*>(&Hooked_MeshBatcherFlushComposite), "MeshBatcher::flushComposite", true);
    ok = ok && tx.AddInlineVerified(g_hookFlushRigid, kAddrMeshBatcherFlushRigid, kAddrMeshBatcherFlushRigidEnd, kBytesMeshBatcherFlushRigid, sizeof(kBytesMeshBatcherFlushRigid), reinterpret_cast<void*>(&Hooked_MeshBatcherFlushRigid), "MeshBatcher::flushRigid", true);
    ok = ok && tx.AddInlineVerified(g_hookFlushSkinned, kAddrMeshBatcherFlushSkinned, kAddrMeshBatcherFlushSkinEnd, kBytesMeshBatcherFlushSkin, sizeof(kBytesMeshBatcherFlushSkin), reinterpret_cast<void*>(&Hooked_MeshBatcherFlushSkinned), "MeshBatcher::flushSkinned", true);
    ok = ok && tx.AddInlineVerified(g_hookDrawComposite, kAddrDrawCompositeMesh, kAddrDrawCompositeMeshEnd, kBytesDrawCompositeMesh, sizeof(kBytesDrawCompositeMesh), reinterpret_cast<void*>(&Hooked_DrawCompositeMesh), "MeshRenderer::drawCompositeMesh", true);
    ok = ok && tx.AddInlineVerified(g_hookDrawMeshInstance, kAddrDrawMeshInstance, kAddrDrawMeshInstanceEnd, kBytesDrawMeshInstance, sizeof(kBytesDrawMeshInstance), reinterpret_cast<void*>(&Hooked_DrawMeshInstance), "MeshRenderer::drawMeshInstance", true);
    ok = ok && tx.AddInlineVerified(g_hookDrawRigid, kAddrDrawRigidMesh, kAddrDrawRigidMeshEnd, kBytesDrawRigidMesh, sizeof(kBytesDrawRigidMesh), reinterpret_cast<void*>(&Hooked_DrawRigidMesh), "MeshRenderer::drawRigidMesh", true);
    ok = ok && tx.AddInlineVerified(g_hookDrawSkinned, kAddrDrawSkinnedMesh, kAddrDrawSkinnedMeshEnd, kBytesDrawSkinnedMesh, sizeof(kBytesDrawSkinnedMesh), reinterpret_cast<void*>(&Hooked_DrawSkinnedMesh), "MeshRenderer::drawSkinnedMesh", true);
    ok = ok && tx.AddInlineVerified(g_hookProcAnimBind, kAddrProcAnimBindToDrawList, kAddrProcAnimBindToDrawListEnd, kBytesProcAnimBindToDrawList, sizeof(kBytesProcAnimBindToDrawList), reinterpret_cast<void*>(&Hooked_ProcAnimBindToDrawList), "ProceduralAnimationShaderTable::bindToDrawList", true);
    ok = ok && tx.AddInlineVerified(g_hookAllocPrimitive, kAddrAllocRenderPrimitive, kAddrAllocRenderPrimitiveEnd, kBytesAllocRenderPrimitive, sizeof(kBytesAllocRenderPrimitive), reinterpret_cast<void*>(&Hooked_AllocRenderPrimitive), "WorldPrimitiveBuilder::allocPrimitive", true);
    ok = ok && tx.AddInlineVerified(g_hookVehicleSubmit, kAddrVehicleSubmitMesh, kAddrVehicleSubmitMeshEnd, kBytesVehicleSubmitMesh, sizeof(kBytesVehicleSubmitMesh), reinterpret_cast<void*>(&Hooked_VehicleSubmitMesh), "VehicleRenderHandler::submitVehicleMesh", true);
    ok = ok && tx.AddInlineVerified(g_hookVegBuildPrimitives, kAddrVegBuildPrimitives, kAddrVegBuildPrimitivesEnd, kBytesVegBuildPrimitives, sizeof(kBytesVegBuildPrimitives), reinterpret_cast<void*>(&Hooked_VegetationBuildPrimitives), "VegetationRenderer::buildPrimitives", true);
    ok = ok && tx.AddInlineVerified(g_hookVegSystemUpdate, kAddrVegSystemUpdate, kAddrVegSystemUpdateEnd, kBytesVegSystemUpdate, sizeof(kBytesVegSystemUpdate), reinterpret_cast<void*>(&Hooked_VegetationSystemUpdate), "VegetationSystem::update", true);
    ok = ok && tx.AddInlineVerified(g_hookRigidCull, kAddrRigidMeshCullCallback, kAddrRigidMeshCullCallbackEnd, kBytesRigidMeshCullCallback, sizeof(kBytesRigidMeshCullCallback), reinterpret_cast<void*>(&Hooked_RigidMeshCullCallback), "RigidMeshProxy::cullCallback", true);
    ok = ok && tx.AddInlineVerified(g_hookDynModelCull, kAddrDynamicModelCullEntities, kAddrDynamicModelCullEnd, kBytesDynamicModelCull, sizeof(kBytesDynamicModelCull), reinterpret_cast<void*>(&Hooked_DynamicModelCullEntities), "DynamicModelProxy::cullEntities", true);
    ok = ok && tx.AddInlineVerified(g_hookDebrisBuild, kAddrDebrisWprBuild, kAddrDebrisWprBuildEnd, kBytesDebrisWprBuild, sizeof(kBytesDebrisWprBuild), reinterpret_cast<void*>(&Hooked_DebrisWprBuild), "DebrisWPR::build", true);
    ok = ok && tx.AddInlineVerified(g_hookProjBuild, kAddrVehicleWeaponProjBuild, kAddrVehicleWeaponProjBuildEnd, kBytesVehicleWeaponProjBuild, sizeof(kBytesVehicleWeaponProjBuild), reinterpret_cast<void*>(&Hooked_VehicleWeaponProjBuild), "VehicleWeaponProjectileEntityRenderer::buildPrimitives", true);
    ok = ok && tx.AddInlineVerified(g_hookBuildAnimBones, kAddrBuildAnimBones, kAddrBuildAnimBonesEnd, kBytesBuildAnimBones, sizeof(kBytesBuildAnimBones), reinterpret_cast<void*>(&Hooked_BuildAnimatableBoneTransforms), "MeshRenderer::buildAnimatableBoneTransforms", true);

    ok = ok && tx.AddMidVerified(g_hookStage15_5, kAddrDrawRootViewStage15_5, kBytesStage15_5, sizeof(kBytesStage15_5), &OnStage15_5DrawRootViewMid, "WorldRenderer::drawRootViewStage15_5");
    ok = ok && tx.AddMidVerified(g_hookStage22_23, kAddrDrawRootViewStage22_23, kBytesStage22_23, sizeof(kBytesStage22_23), &OnStage22_23Mid, "WorldRenderer::drawRootViewStage22_23");
    ok = ok && tx.AddMidVerified(g_hookStage24Pre, kAddrDrawRootViewStage24Pre, kBytesStage24Pre, sizeof(kBytesStage24Pre), &OnStage24PreMid, "WorldRenderer::drawRootViewStage24Pre");
    ok = ok && tx.AddMidVerified(g_hookStage24Post, kAddrDrawRootViewStage24Post, kBytesStage24Post, sizeof(kBytesStage24Post), &OnStage24PostMid, "WorldRenderer::drawRootViewStage24Post");

    if (!ok) {
        g_installed.store(false, std::memory_order_release);
        log::Error("MotionVectors: hook transaction failed.");
        return;
    }

    tx.Commit();
    ru::events::RegisterOnCleanExit(&OnCleanExitMotionVectors);
    log::Info("MotionVectors: Stage A, Stage B, and reactive mask hooks installed.");
}

} // namespace ru::display
