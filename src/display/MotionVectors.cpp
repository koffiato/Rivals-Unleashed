// SPDX-License-Identifier: MIT
#include "display/MotionVectors.h"
#include "display/D3d11Helpers.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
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
constexpr uintptr_t kGlobalLocalPlayerVehiclePtr    = 0x141D89B58ULL;
constexpr size_t    kOffVehicleEntityComponent      = 0x0618ULL;
constexpr size_t    kOffVehicleTransformCache       = 0x1360ULL;
constexpr size_t    kOffVehicleInterpolatedValue    = 0x13F0ULL;
constexpr uintptr_t kAddrRenderViewUpdateMatrices   = 0x1405B22C0ULL;

// Verified engine structure offsets.
constexpr size_t kOffWorldRendererSettings          = 0x00C8ULL;
constexpr size_t kOffWorldRendererDeltaTime         = 0x0204ULL;
constexpr size_t kOffWrsMotionBlurEnable            = 0x0106ULL;
constexpr size_t kOffWrsReadOnlyDepthEnable         = 0x0115ULL;
constexpr size_t kOffWrsAaMode                      = 0x0244ULL;

constexpr size_t kOffViewHdr0Tex                    = 0x0108ULL;
constexpr size_t kOffViewDepthTexReadOnly           = 0x00E8ULL;
constexpr size_t kOffViewGBuffer0Tex                = 0x0150ULL;
constexpr size_t kOffViewDepthTexFallback           = 0x0508ULL;
constexpr size_t kOffViewLinearDepthTex             = 0x0518ULL;
constexpr size_t kOffViewIndex                      = 0x0560ULL;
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
    float2 g_rcpFrame;
    float2 g_pad;
};

struct CamMvVsOut {
    float4 svPos    : SV_Position;
    float2 uv       : TEXCOORD0;
    float3 geomBase : TEXCOORD1;
    float3 skyBase  : TEXCOORD2;
};

CamMvVsOut VS_CameraMotionVectors(uint vid : SV_VertexID) {
    float2 uv = float2((vid << 1u) & 2u, vid & 2u);
    CamMvVsOut o;
    o.svPos    = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.uv       = uv;
    o.geomBase = uv.x * g_reprojX.xyz + uv.y * g_reprojY.xyz + g_reprojW.xyz;
    o.skyBase  = uv.x * g_reprojSkyX.xyz + uv.y * g_reprojSkyY.xyz + g_reprojSkyW.xyz;
    return o;
}

float2 PS_CameraMotionVectors(CamMvVsOut input) : SV_Target0 {
    float d = g_depthTex.Load(int3(int2(input.svPos.xy), 0));
    bool isSky = asuint(d) >= 0x3F7FFFEFu;
    float3 base = isSky ? input.skyBase : input.geomBase;
    float3 zTerm = isSky ? g_reprojSkyZ.xyz : g_reprojZ.xyz;
    float3 p = mad(d, zTerm, base);
    if (abs(p.z) < 1e-7f) {
        return float2(0.0f, 0.0f);
    }
    float2 prevUv = p.xy * rcp(p.z);
    return prevUv - input.uv;
}
)";

constexpr char kHlslReactive[] = R"(
Texture2D<float4> g_preTmIn  : register(t0);
Texture2D<float4> g_postHdr  : register(t1);
SamplerState      g_linClamp : register(s0);

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    float2 g_rPad;
};

struct ReactiveDiffSnapOut {
    float  reactive : SV_Target0;
    float4 postTm   : SV_Target1;
};

float3 SanitizeHdrColor(float3 c) {
    // D3D11 max(NaN, 0) yields 0; min(+Inf, 65504) preserves overflowed HDR peaks as max FP16.
    return min(max(c, float3(0.0f, 0.0f, 0.0f)), float3(65504.0f, 65504.0f, 65504.0f));
}

float4 PS_ReactiveSnapshot(float4 svPos : SV_Position) : SV_Target0 {
#if HALF_RES
    float2 uv = svPos.xy * (2.0f * g_rcpFullFrame);
    float3 hdr = SanitizeHdrColor(g_preTmIn.SampleLevel(g_linClamp, uv, 0.0f).rgb);
#else
    float3 hdr = SanitizeHdrColor(g_preTmIn.Load(int3(int2(svPos.xy), 0)).rgb);
#endif
    float peak = max(hdr.r, max(hdr.g, hdr.b));
    return float4(hdr * rcp(1.0f + peak), 0.0f);
}

float ComputeReactiveSample(float2 svPosXY, out float3 outPostTm) {
    int2 xy = int2(svPosXY);
    float3 preTm = g_preTmIn.Load(int3(xy, 0)).rgb;
#if HALF_RES
    float2 uv = svPosXY * (2.0f * g_rcpFullFrame);
    float3 post = SanitizeHdrColor(g_postHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb);
#else
    float3 post = SanitizeHdrColor(g_postHdr.Load(int3(xy, 0)).rgb);
#endif
    float peak = max(post.r, max(post.g, post.b));
    float3 postTm = post * rcp(1.0f + peak);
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

constexpr char kHlslEmitterStampPs[] = R"(
Texture2D<float> g_sceneDepth : register(t0);
#if HALF_RES
SamplerState     g_linClamp   : register(s0);

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    float2 g_rPad;
};
#endif

struct PSIn {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

float PS_EmitterReactiveStamp(PSIn input) : SV_Target0 {
    float zUnb = (abs(input.clipZW.y) > 1e-6f) ? (input.clipZW.x / input.clipZW.y) : 2.0f;
    float dz   = abs(ddx(zUnb)) + abs(ddy(zUnb));
#if HALF_RES
    float2 uv = (floor(input.svPos.xy) * 2.0f + 1.0f) * g_rcpFullFrame;
    float4 z4 = g_sceneDepth.GatherRed(g_linClamp, uv);
    float tol = clamp(max(4.0e-6f, dz), 4.0e-6f, 3.0e-4f);
    bool4 hit = (asuint(z4) < 0x3F7FFFEFu) && (abs(zUnb.xxxx - z4) <= tol.xxxx);
    if (!any(hit)) {
        discard;
    }
#else
    float zBuf = g_sceneDepth.Load(int3(int2(input.svPos.xy), 0));
    if (asuint(zBuf) >= 0x3F7FFFEFu) {
        discard;
    }
    float tol = clamp(max(4.0e-6f, 1.5f * dz), 4.0e-6f, 1.5e-4f);
    if (abs(zUnb - zBuf) > tol) {
        discard;
    }
#endif
    return 1.0f;
}
)";

constexpr char kHlslVelocityPs[] = R"(
#if DEPTH_SHELL
Texture2D<float> g_sceneDepth : register(t0);
#endif

struct PSIn {
    float4 svPos   : SV_Position;
    float3 currUvW : TEXCOORD0;
    float3 prevUvW : TEXCOORD1;
    float2 clipZW  : TEXCOORD2;
};

float2 PS_VelocityOut(PSIn input) : SV_Target0 {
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
    return prevUv - currUv;
}
)";

constexpr char kHlslStageBCommon[] = R"(
cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

struct VSOut {
    float4 svPos   : SV_Position;
    float3 currUvW : TEXCOORD0;
    float3 prevUvW : TEXCOORD1;
    float2 clipZW  : TEXCOORD2;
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
)";

constexpr char kHlslCompositeVs[] = R"(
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
#if HAS_PARTS
    float4 g_currPartMats[192 * 3];
    float4 g_prevPartMats[192 * 3];
#endif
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

bool TestBit192(uint idx, uint4 lo, uint2 hi) {
    uint wordIdx = idx >> 5u;
    uint bitIdx  = idx & 31u;
    uint word    = (wordIdx == 0u) ? lo.x :
                   (wordIdx == 1u) ? lo.y :
                   (wordIdx == 2u) ? lo.z :
                   (wordIdx == 3u) ? lo.w :
                   (wordIdx == 4u) ? hi.x : hi.y;
    return ((word >> bitIdx) & 1u) != 0u;
}

bool IsCompositePartVisible(uint partIdx) {
    if (g_partVisHi.z == 0u || partIdx >= 192u) {
        return true;
    }
    return TestBit192(partIdx, g_partVisLo, g_partVisHi.xy);
}

bool IsWheelPart(uint partIdx) {
    return (partIdx < 192u) && TestBit192(partIdx, g_wheelMaskLo, g_wheelMaskHi.xy);
}

VSOut VS_CompositeVelocity(VSIn input) {
#if HAS_PARTS
#if BONE_IDX_FLOAT
    uint partIndex = min((uint)(input.partIdx.x * g_deformOffset.w + 0.5f), 191u);
#else
    uint partIndex = min((uint)input.partIdx.x, 191u);
#endif
    if (g_wheelMaskHi.w == 0u && !IsCompositePartVisible(partIndex)) {
        VSOut hidden;
        hidden.svPos   = float4(0.0f, 0.0f, 0.0f, 0.0f);
        hidden.currUvW = float3(0.0f, 0.0f, 0.0f);
        hidden.prevUvW = float3(0.0f, 0.0f, 0.0f);
        hidden.clipZW  = float2(0.0f, 0.0f);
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
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
    o.clipZW   = o.svPos.zw;
    return o;
}
)";

constexpr char kHlslRigidVs[] = R"(
cbuffer RigidCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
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
    currWorldRel = currW - g_viewCurrCamPos.xyz;
    prevWorldRel = prevW - g_viewPrevCamPos.xyz;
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
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
    o.clipZW   = o.svPos.zw;
    return o;
}
)";

constexpr char kHlslSkinnedVs[] = R"(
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
#if HAS_BONES
    float4 g_currBoneMats[256 * 3];
    float4 g_prevBoneMats[256 * 3];
#endif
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
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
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
    float    rcpFrame[2]{};
    float    pad[2]{};
};

struct alignas(16) ReactiveCB {
    float    rcpFullFrame[2]{};
    float    diffGain      = 4.0f;
    float    diffThreshold = 0.02f;
    float    maxClamp      = 1.0f;
    uint32_t isHalfRes     = 0u;
    float    pad[2]{};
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
    float    currPartMats[kMaxCompositeParts * 3][4];
    float    prevPartMats[kMaxCompositeParts * 3][4];
};
static_assert(offsetof(CompositeCB, currPartMats) == 384u, "CompositeCB currPartMats offset mismatch");
static_assert(sizeof(CompositeCB) % 16 == 0, "CompositeCB must be 16-byte aligned in size");

struct alignas(16) RigidCB {
    float    currCrWorld[4][4]{};
    float    prevCrWorld[4][4]{};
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
    float    currBoneMats[kMaxSkinnedBones * 3][4];
    float    prevBoneMats[kMaxSkinnedBones * 3][4];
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
    uint64_t entityKey          = 0ULL;
    float    worldTransform[16]{};
    bool     hasWorldTransform  = false;
    bool     usePartTransforms  = false;
    uint32_t partCount          = 0u;
    uint64_t partVisMask[3]{};
    uint64_t wheelPartMask[3]{};
    std::vector<float> partTransforms;
    bool     deformEnable       = false;
    ID3D11ShaderResourceView* deformSrv1 = nullptr;
    float    deformScale[4]{};
    float    deformOffset[4]{};
    bool     hasChassis         = false;
    float    currChassis[16]{};
    uint32_t boneCount          = 0u;
    std::vector<float> currBones;
    bool     hasPrevBones       = false;
    std::vector<float> prevBones;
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
    float    deformScale[4]{};
    float    deformOffset[4]{};
    float    currChassis[16]{};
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

struct FrozenMbTransform {
    float              currWorld[16]{};
    float              prevWorld[16]{};
    std::vector<float> prevPackedMats;
    float              currChassis[16]{};
    float              prevChassis[16]{};
    float              prevOriginOffset[3]{};
    bool               hasChassis = false;
};

struct FrozenVehicleMotion {
    uint64_t entityKey      = 0u;
    float    currChassis[16]{};
    double   deltaWorld[3]{};
    bool     isLocalPlayer  = false;
};

struct PerViewResources {
    ID3D11Device*             dev             = nullptr;
    uint32_t                  width           = 0u;
    uint32_t                  height          = 0u;

    ID3D11Texture2D*          mvTex[2]{};
    ID3D11RenderTargetView*   mvRtv[2]{};
    ID3D11ShaderResourceView* mvSrv[2]{};
    uint32_t                  activeMvSlot     = 0u;
    uint32_t                  frozenLiveMvSlot = 0u;
    bool                      hasFrozenLiveMv  = false;
    uint32_t                  frozenMvWidth    = 0u;
    uint32_t                  frozenMvHeight   = 0u;

    ID3D11Texture2D*          pausedMbTex           = nullptr;
    ID3D11RenderTargetView*   pausedMbRtv           = nullptr;
    ID3D11ShaderResourceView* pausedMbSrv           = nullptr;
    ID3D11ShaderResourceView* activeMotionBlurMvSrv = nullptr;

    bool                      hasFrozenSnapshot       = false;
    double                    frozenPrevCamPos[3]{};
    double                    frozenCamDeltaWorld[3]{};
    float                     frozenCurrXf[16]{};
    float                     frozenPrevXf[16]{};
    float                     frozenCurrViewAtOrig[16]{};
    float                     frozenPrevViewAtOrig[16]{};
    float                     frozenCurrProjUnjit[16]{};
    float                     frozenPrevProjUnjit[16]{};
    double                    frozenPlayerDeltaWorld[3]{};
    bool                      hasFrozenPlayerDelta    = false;
    double                    lastPausedTrackDelta[3]{};
    bool                      hasLastPausedTrackDelta = false;
    std::vector<FrozenVehicleMotion> frozenVehicles;

    bool                      lastIsStaticCamera               = false;
    bool                      lastPausedMbActive               = false;
    bool                      lastPausedMbCameraMoved          = false;
    bool                      lastPausedStaticSuppressReactive = false;
    bool                      pausedReactiveCleared            = false;

    ID3D11Texture2D*          reactiveTex     = nullptr;
    ID3D11RenderTargetView*   reactiveRtv     = nullptr;
    ID3D11ShaderResourceView* reactiveSrv     = nullptr;
    uint32_t                  reactiveWidth   = 0u;
    uint32_t                  reactiveHeight  = 0u;
    bool                      reactiveHalfRes = false;

    ID3D11Texture2D*          preTmTex        = nullptr;
    ID3D11RenderTargetView*   preTmRtv        = nullptr;
    ID3D11ShaderResourceView* preTmSrv        = nullptr;

    ID3D11Texture2D*          preTm2Tex       = nullptr;
    ID3D11RenderTargetView*   preTm2Rtv       = nullptr;
    ID3D11ShaderResourceView* preTm2Srv       = nullptr;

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
    ID3D11ShaderResourceView* lastLinearDepthSrv    = nullptr;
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
    std::unordered_map<uint64_t, FrozenMbTransform>  frozenMbTransforms;
};

constexpr size_t kNumCompositeVsVariants    = 32u;
constexpr size_t kNumRigidVsVariants        = 4u;
constexpr size_t kNumSkinnedVsVariants      = 32u;
constexpr size_t kNumEmitterStampVsVariants = 3u;

struct ShaderAssets {
    bool                      compiled              = false;
    ID3D11Device*             dev                   = nullptr;

    ID3D11VertexShader*       vsFullscreen              = nullptr;
    ID3D11VertexShader*       vsCamMv                   = nullptr;
    ID3D11PixelShader*        psCamMv                   = nullptr;
    ID3D11PixelShader*        psReactiveSnap[2]{};
    ID3D11PixelShader*        psReactiveDiff[2]{};
    ID3D11PixelShader*        psReactiveDiffAndSnap[2]{};
    ID3D11PixelShader*        psReactiveAccum[2]{};
    ID3D11PixelShader*        psVel[2]{};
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
    ID3D11Buffer*             cbCompositeSmall  = nullptr;
    ID3D11Buffer*             cbRigid           = nullptr;
    ID3D11Buffer*             cbSkinned         = nullptr;
    ID3D11Buffer*             cbSkinnedSmall    = nullptr;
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
std::atomic<bool>                    g_debugSrvsCaptureActive{false};
std::atomic<StageBTagDebugHook>      g_stageBTagDebugHook{nullptr};
std::atomic<MvGpuPassHook>           g_gpuPassHook{nullptr};
SRWLOCK                              g_pausedTrackLock = SRWLOCK_INIT;
PausedMotionTrackParams              g_pausedTrackParams{};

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

bool IsMotionVectorsActive() noexcept {
    return !g_shuttingDown.load(std::memory_order_acquire) &&
           g_consumerMask.load(std::memory_order_acquire) != 0u;
}

bool IsReactiveMaskNeeded() noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    constexpr uint32_t kReactiveConsumers =
        static_cast<uint32_t>(MvConsumer::SmaaT2x) |
        static_cast<uint32_t>(MvConsumer::ProfilerViewer) |
        static_cast<uint32_t>(MvConsumer::Upscaler);
    return (g_consumerMask.load(std::memory_order_acquire) & kReactiveConsumers) != 0u;
}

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

void ReleaseViewGpuResources(PerViewResources& v, bool clearFrozenSnapshot = true) noexcept {
    for (size_t i = 0u; i < 2u; ++i) {
        SafeRelease(v.mvSrv[i]);
        SafeRelease(v.mvRtv[i]);
        SafeRelease(v.mvTex[i]);
    }
    SafeRelease(v.pausedMbSrv);
    SafeRelease(v.pausedMbRtv);
    SafeRelease(v.pausedMbTex);
    v.activeMvSlot          = 0u;
    v.frozenLiveMvSlot      = 0u;
    v.hasFrozenLiveMv       = false;
    v.frozenMvWidth         = 0u;
    v.frozenMvHeight        = 0u;
    v.activeMotionBlurMvSrv = nullptr;
    v.lastPausedMbActive    = false;
    v.lastPausedMbCameraMoved = false;
    v.hasLastPausedTrackDelta = false;
    v.lastPausedStaticSuppressReactive = false;
    v.pausedReactiveCleared = false;
    SafeRelease(v.reactiveSrv);
    SafeRelease(v.reactiveRtv);
    SafeRelease(v.reactiveTex);
    SafeRelease(v.preTmSrv);
    SafeRelease(v.preTmRtv);
    SafeRelease(v.preTmTex);
    SafeRelease(v.preTm2Srv);
    SafeRelease(v.preTm2Rtv);
    SafeRelease(v.preTm2Tex);
    SafeRelease(v.roDepthDsv);
    SafeRelease(v.roDepthSrcRes);
    SafeRelease(v.lastDepthSrv);
    SafeRelease(v.lastLinearDepthSrv);
    v.lastDrawViewOut       = 0u;
    v.lastViewMatricesValid = false;
    v.roDepthFmt = DXGI_FORMAT_UNKNOWN;
    v.roDepthDim = D3D11_DSV_DIMENSION_UNKNOWN;
    SafeRelease(v.dev);
    v.reactiveWidth           = 0u;
    v.reactiveHeight          = 0u;
    v.reactiveHalfRes         = false;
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
    if (clearFrozenSnapshot) {
        v.hasFrozenSnapshot    = false;
        v.hasFrozenPlayerDelta = false;
        v.frozenMbTransforms.clear();
        v.frozenVehicles.clear();
        ClearPrevTransformMap(v.prevTransforms);
    }
}

void ReleaseAllShaderAssets() noexcept {
    SafeRelease(g_shaders->vsFullscreen);
    SafeRelease(g_shaders->vsCamMv);
    SafeRelease(g_shaders->psCamMv);
    for (size_t i = 0u; i < 2u; ++i) {
        SafeRelease(g_shaders->psReactiveSnap[i]);
        SafeRelease(g_shaders->psReactiveDiff[i]);
        SafeRelease(g_shaders->psReactiveDiffAndSnap[i]);
        SafeRelease(g_shaders->psReactiveAccum[i]);
    }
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
    SafeRelease(g_shaders->cbCompositeSmall);
    SafeRelease(g_shaders->cbRigid);
    SafeRelease(g_shaders->cbSkinned);
    SafeRelease(g_shaders->cbSkinnedSmall);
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

void BuildCompositeMacros(uint32_t mask, D3D_SHADER_MACRO out[6]) noexcept {
    out[0] = { "HAS_DEFORM",     (mask & 1u)  ? "1" : "0" };
    out[1] = { "HAS_PARTS",      (mask & 2u)  ? "1" : "0" };
    out[2] = { "HAS_INSTANCED",  (mask & 4u)  ? "1" : "0" };
    out[3] = { "BONE_IDX_FLOAT", (mask & 8u)  ? "1" : "0" };
    out[4] = { "HAS_PROC_ANIM",  (mask & 16u) ? "1" : "0" };
    out[5] = { nullptr, nullptr };
}

void BuildRigidMacros(uint32_t mask, D3D_SHADER_MACRO out[3]) noexcept {
    out[0] = { "HAS_INSTANCED", (mask & 1u) ? "1" : "0" };
    out[1] = { "HAS_PROC_ANIM", (mask & 2u) ? "1" : "0" };
    out[2] = { nullptr, nullptr };
}

void BuildSkinnedMacros(uint32_t mask, D3D_SHADER_MACRO out[6]) noexcept {
    out[0] = { "HAS_BONES",      (mask & 1u)  ? "1" : "0" };
    out[1] = { "HAS_BONES8",     (mask & 2u)  ? "1" : "0" };
    out[2] = { "BONE_IDX_FLOAT", (mask & 4u)  ? "1" : "0" };
    out[3] = { "HAS_PROC_ANIM",  (mask & 8u)  ? "1" : "0" };
    out[4] = { "SINGLE_BONE",    (mask & 16u) ? "1" : "0" };
    out[5] = { nullptr, nullptr };
}

bool IsValidCompositeMask(uint32_t mask) noexcept {
    const bool hasDeform   = (mask & 1u) != 0u;
    const bool hasParts    = (mask & 2u) != 0u;
    const bool idxFloat    = (mask & 8u) != 0u;
    const bool hasProcAnim = (mask & 16u) != 0u;
    return !(hasDeform && hasProcAnim) && (hasParts || !idxFloat);
}

bool IsValidSkinnedMask(uint32_t mask) noexcept {
    const bool hasBones   = (mask & 1u) != 0u;
    const bool hasBones8  = (mask & 2u) != 0u;
    const bool idxFloat   = (mask & 4u) != 0u;
    const bool singleBone = (mask & 16u) != 0u;
    return !((!hasBones && (hasBones8 || idxFloat || singleBone)) || (singleBone && hasBones8));
}

void StartAsyncShaderPrecompile() noexcept {
    bool expected = false;
    if (!g_precompileStarted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    auto prePlain = [](const char* src, size_t len, const char* name, const char* ep,
                       const char* tgt, const D3D_SHADER_MACRO* defs = nullptr) noexcept {
        PrecompileHlslShaderAsync("MotionVectors", src, len, name, ep, tgt, defs);
    };
    auto preStageB = [](const char* src, size_t len, const char* name, const char* ep,
                        const D3D_SHADER_MACRO* defs) noexcept {
        PrecompileHlslShaderWithPrefixAsync(
            "MotionVectors", kHlslStageBCommon, sizeof(kHlslStageBCommon) - 1u,
            src, len, name, ep, "vs_5_0", defs);
    };

    prePlain(kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1u, "FullscreenVs.hlsl", "VS_FullscreenTriangle", "vs_5_0");
    prePlain(kHlslCameraMv, sizeof(kHlslCameraMv) - 1u, "CamMvVs.hlsl", "VS_CameraMotionVectors", "vs_5_0");
    prePlain(kHlslCameraMv, sizeof(kHlslCameraMv) - 1u, "CamMvPs.hlsl", "PS_CameraMotionVectors", "ps_5_0");
    for (uint32_t half = 0u; half < 2u; ++half) {
        const D3D_SHADER_MACRO m[] = { {"HALF_RES", half ? "1" : "0"}, {nullptr, nullptr} };
        prePlain(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveSnapshot", "ps_5_0", m);
        prePlain(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiff", "ps_5_0", m);
        prePlain(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiffAndSnap", "ps_5_0", m);
        prePlain(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveAccum", "ps_5_0", m);
    }

    for (uint32_t half = 0u; half < 2u; ++half) {
        const D3D_SHADER_MACRO m[] = { {"HALF_RES", half ? "1" : "0"}, {nullptr, nullptr} };
        prePlain(kHlslEmitterStampPs, sizeof(kHlslEmitterStampPs) - 1u, "EmitterStampPs.hlsl", "PS_EmitterReactiveStamp", "ps_5_0", m);
    }
    for (uint32_t mode = 0u; mode < kNumEmitterStampVsVariants; ++mode) {
        const char* modeStr = (mode == 0u) ? "0" : ((mode == 1u) ? "1" : "2");
        const D3D_SHADER_MACRO m[] = { {"EMITTER_MODE", modeStr}, {nullptr, nullptr} };
        prePlain(kHlslEmitterStampVs, sizeof(kHlslEmitterStampVs) - 1u, "EmitterStampVs.hlsl", "VS_EmitterReactiveStamp", "vs_5_0", m);
    }
    for (uint32_t t = 0u; t < 2u; ++t) {
        const D3D_SHADER_MACRO m[] = { {"DEPTH_SHELL", (t & 1u) ? "1" : "0"}, {nullptr, nullptr} };
        prePlain(kHlslVelocityPs, sizeof(kHlslVelocityPs) - 1u, "VelocityPs.hlsl", "PS_VelocityOut", "ps_5_0", m);
    }

    D3D_SHADER_MACRO m6[6]{};
    for (uint32_t mask = 0u; mask < kNumCompositeVsVariants; ++mask) {
        if (!IsValidCompositeMask(mask)) continue;
        BuildCompositeMacros(mask, m6);
        preStageB(kHlslCompositeVs, sizeof(kHlslCompositeVs) - 1u, "CompositeVelocity.hlsl", "VS_CompositeVelocity", m6);
    }
    D3D_SHADER_MACRO m3[3]{};
    for (uint32_t mask = 0u; mask < kNumRigidVsVariants; ++mask) {
        BuildRigidMacros(mask, m3);
        preStageB(kHlslRigidVs, sizeof(kHlslRigidVs) - 1u, "RigidVelocity.hlsl", "VS_RigidVelocity", m3);
    }
    for (uint32_t mask = 0u; mask < kNumSkinnedVsVariants; ++mask) {
        if (!IsValidSkinnedMask(mask)) continue;
        BuildSkinnedMacros(mask, m6);
        preStageB(kHlslSkinnedVs, sizeof(kHlslSkinnedVs) - 1u, "SkinnedVelocity.hlsl", "VS_SkinnedVelocity", m6);
    }
}

const ShaderAssets::VsBlobPair* EnsureVariantVs(
    ID3D11Device*             dev,
    ShaderAssets::VsBlobPair& p,
    const char*               prefix,
    size_t                    prefixLen,
    const char*               src,
    size_t                    len,
    const char*               name,
    const char*               entry,
    const D3D_SHADER_MACRO*   defs) noexcept {
    if (p.vs != nullptr) {
        return &p;
    }
    if (p.attempted || dev == nullptr) {
        return nullptr;
    }
    p.attempted = true;
    if (CompileAndCreateVertexShaderWithPrefix(
            dev, "MotionVectors", prefix, prefixLen, src, len, name, entry, p.vs, &p.blob, defs)) {
        return &p;
    }
    SafeRelease(p.vs);
    SafeRelease(p.blob);
    return nullptr;
}

const ShaderAssets::VsBlobPair* EnsureCompositeVs(ID3D11Device* dev, uint32_t mask) noexcept {
    if (mask >= kNumCompositeVsVariants || !IsValidCompositeMask(mask)) {
        return nullptr;
    }
    D3D_SHADER_MACRO m[6]{};
    BuildCompositeMacros(mask, m);
    return EnsureVariantVs(
        dev, g_shaders->vsComposite[mask],
        kHlslStageBCommon, sizeof(kHlslStageBCommon) - 1u,
        kHlslCompositeVs, sizeof(kHlslCompositeVs) - 1u,
        "CompositeVelocity.hlsl", "VS_CompositeVelocity", m);
}

const ShaderAssets::VsBlobPair* EnsureRigidVs(ID3D11Device* dev, uint32_t mask) noexcept {
    if (mask >= kNumRigidVsVariants) {
        return nullptr;
    }
    D3D_SHADER_MACRO m[3]{};
    BuildRigidMacros(mask, m);
    return EnsureVariantVs(
        dev, g_shaders->vsRigid[mask],
        kHlslStageBCommon, sizeof(kHlslStageBCommon) - 1u,
        kHlslRigidVs, sizeof(kHlslRigidVs) - 1u,
        "RigidVelocity.hlsl", "VS_RigidVelocity", m);
}

const ShaderAssets::VsBlobPair* EnsureSkinnedVs(ID3D11Device* dev, uint32_t mask) noexcept {
    if (mask >= kNumSkinnedVsVariants || !IsValidSkinnedMask(mask)) {
        return nullptr;
    }
    D3D_SHADER_MACRO m[6]{};
    BuildSkinnedMacros(mask, m);
    return EnsureVariantVs(
        dev, g_shaders->vsSkinned[mask],
        kHlslStageBCommon, sizeof(kHlslStageBCommon) - 1u,
        kHlslSkinnedVs, sizeof(kHlslSkinnedVs) - 1u,
        "SkinnedVelocity.hlsl", "VS_SkinnedVelocity", m);
}

const ShaderAssets::VsBlobPair* EnsureEmitterStampVs(ID3D11Device* dev, uint32_t mode) noexcept {
    if (mode >= kNumEmitterStampVsVariants) {
        return nullptr;
    }
    const char* modeStr = (mode == 0u) ? "0" : ((mode == 1u) ? "1" : "2");
    const D3D_SHADER_MACRO m[] = { {"EMITTER_MODE", modeStr}, {nullptr, nullptr} };
    return EnsureVariantVs(
        dev, g_shaders->vsEmitterStamp[mode],
        nullptr, 0u,
        kHlslEmitterStampVs, sizeof(kHlslEmitterStampVs) - 1u,
        "EmitterStampVs.hlsl", "VS_EmitterReactiveStamp", m);
}

bool EnsureShadersReady(ID3D11Device* dev) noexcept {
    if (g_shaders->compiled && g_shaders->dev == dev) {
        return true;
    }
    if (g_shaders->dev != nullptr && g_shaders->dev != dev) {
        ReleaseAllShaderAssets();
    }

    auto ps = [&](const char* src, size_t len, const char* name, const char* ep,
                  ID3D11PixelShader*& out, const D3D_SHADER_MACRO* defs = nullptr) noexcept {
        return CompileAndCreatePixelShader(dev, "MotionVectors", src, len, name, ep, out, defs);
    };

    const D3D_SHADER_MACRO mHalf0[]  = { {"HALF_RES", "0"}, {nullptr, nullptr} };
    const D3D_SHADER_MACRO mHalf1[]  = { {"HALF_RES", "1"}, {nullptr, nullptr} };
    const D3D_SHADER_MACRO mShell0[] = { {"DEPTH_SHELL", "0"}, {nullptr, nullptr} };
    const D3D_SHADER_MACRO mShell1[] = { {"DEPTH_SHELL", "1"}, {nullptr, nullptr} };

    bool ok = true;
    ok = ok && CompileAndCreateVertexShader(
        dev, "MotionVectors", kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1u,
        "FullscreenVs.hlsl", "VS_FullscreenTriangle", g_shaders->vsFullscreen);
    ok = ok && CompileAndCreateVertexShader(
        dev, "MotionVectors", kHlslCameraMv, sizeof(kHlslCameraMv) - 1u,
        "CamMvVs.hlsl", "VS_CameraMotionVectors", g_shaders->vsCamMv);
    ok = ok && ps(kHlslCameraMv, sizeof(kHlslCameraMv) - 1u, "CamMvPs.hlsl", "PS_CameraMotionVectors", g_shaders->psCamMv);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveSnapshot", g_shaders->psReactiveSnap[0], mHalf0);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveSnapshot", g_shaders->psReactiveSnap[1], mHalf1);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiff", g_shaders->psReactiveDiff[0], mHalf0);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiff", g_shaders->psReactiveDiff[1], mHalf1);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiffAndSnap", g_shaders->psReactiveDiffAndSnap[0], mHalf0);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveDiffAndSnap", g_shaders->psReactiveDiffAndSnap[1], mHalf1);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveAccum", g_shaders->psReactiveAccum[0], mHalf0);
    ok = ok && ps(kHlslReactive, sizeof(kHlslReactive) - 1u, "ReactivePs.hlsl", "PS_ReactiveAccum", g_shaders->psReactiveAccum[1], mHalf1);
    ok = ok && ps(kHlslEmitterStampPs, sizeof(kHlslEmitterStampPs) - 1u, "EmitterStampPs.hlsl", "PS_EmitterReactiveStamp", g_shaders->psEmitterStampHalfRes, mHalf1);
    ok = ok && ps(kHlslEmitterStampPs, sizeof(kHlslEmitterStampPs) - 1u, "EmitterStampPs.hlsl", "PS_EmitterReactiveStamp", g_shaders->psEmitterStampRtv, mHalf0);
    ok = ok && ps(kHlslVelocityPs, sizeof(kHlslVelocityPs) - 1u, "VelocityPs.hlsl", "PS_VelocityOut", g_shaders->psVel[0], mShell0);
    ok = ok && ps(kHlslVelocityPs, sizeof(kHlslVelocityPs) - 1u, "VelocityPs.hlsl", "PS_VelocityOut", g_shaders->psVel[1], mShell1);

    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(CamMvCB), g_shaders->cbCamMv);
    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(ReactiveCB), g_shaders->cbReactive);
    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(ViewCB), g_shaders->cbView);
    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(CompositeCB), g_shaders->cbComposite);
    ok = ok && CreateDynamicConstantBuffer(dev, offsetof(CompositeCB, currPartMats), g_shaders->cbCompositeSmall);
    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(RigidCB), g_shaders->cbRigid);
    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(SkinnedCB), g_shaders->cbSkinned);
    ok = ok && CreateDynamicConstantBuffer(dev, offsetof(SkinnedCB, currBoneMats), g_shaders->cbSkinnedSmall);
    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(EmitterWorldCB), g_shaders->cbEmitterWorld);

    ok = ok && CreateDepthStencilState(dev, false, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS, g_shaders->dssDisabled);
    ok = ok && CreateDepthStencilState(dev, true, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_LESS_EQUAL, g_shaders->dssEqualZero);
    ok = ok && CreateOpaqueBlendState(dev, g_shaders->bsOpaque, 2u);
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
    ok = ok && CreateClampSampler(dev, true, g_shaders->sampLinearClamp);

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
    bool              needReactiveTex,
    bool              allowPingPong) noexcept {
    if (v.dev != dev) {
        ReleaseViewGpuResources(v, true);
        dev->AddRef();
        v.dev    = dev;
        v.width  = width;
        v.height = height;
    } else if (v.width != width || v.height != height) {
        // Keep CPU-side frozen pre-pause snapshot and transform map intact across pause resizes / SSAA captures.
        ReleaseViewGpuResources(v, false);
        dev->AddRef();
        v.dev    = dev;
        v.width  = width;
        v.height = height;
    }

    const size_t slotCount = allowPingPong ? 2u : 1u;
    for (size_t i = 0u; i < slotCount; ++i) {
        if (v.mvTex[i] == nullptr &&
            !CreateTex2dRtSrv(dev, width, height, DXGI_FORMAT_R16G16_FLOAT, v.mvTex[i], v.mvRtv[i], v.mvSrv[i])) {
            ReleaseViewGpuResources(v, true);
            return false;
        }
    }

    if (needReactiveTex) {
        if (v.reactiveTex == nullptr) {
            const bool useHalfRes = (width > 1920u) || (height > 1080u);
            const uint32_t rW = useHalfRes ? ((width + 1u) / 2u) : width;
            const uint32_t rH = useHalfRes ? ((height + 1u) / 2u) : height;
            if (!CreateTex2dRtSrv(dev, rW, rH, DXGI_FORMAT_R8_UNORM, v.reactiveTex, v.reactiveRtv, v.reactiveSrv)) {
                ReleaseViewGpuResources(v);
                return false;
            }
            v.reactiveWidth   = rW;
            v.reactiveHeight  = rH;
            v.reactiveHalfRes = useHalfRes;
        }

        if (v.preTmTex == nullptr &&
            !CreateTex2dRtSrv(dev, v.reactiveWidth, v.reactiveHeight, DXGI_FORMAT_R10G10B10A2_UNORM,
                              v.preTmTex, v.preTmRtv, v.preTmSrv)) {
            ReleaseViewGpuResources(v);
            return false;
        }
    } else if (v.reactiveTex != nullptr || v.preTmTex != nullptr || v.preTm2Tex != nullptr) {
        SafeRelease(v.reactiveSrv);
        SafeRelease(v.reactiveRtv);
        SafeRelease(v.reactiveTex);
        SafeRelease(v.preTmSrv);
        SafeRelease(v.preTmRtv);
        SafeRelease(v.preTmTex);
        SafeRelease(v.preTm2Srv);
        SafeRelease(v.preTm2Rtv);
        SafeRelease(v.preTm2Tex);
        v.reactiveWidth       = 0u;
        v.reactiveHeight      = 0u;
        v.reactiveHalfRes     = false;
        v.stage21Taken        = false;
        v.stage21SkippedEmpty = false;
        v.stage22PostTmValid  = false;
        v.stage24Taken        = false;
        v.stage24PreSrv       = nullptr;
    }

    return true;
}

bool EnsurePausedMbTarget(
    PerViewResources& v,
    ID3D11Device*     dev,
    uint32_t          width,
    uint32_t          height) noexcept {
    if (v.pausedMbTex != nullptr && v.pausedMbRtv != nullptr && v.pausedMbSrv != nullptr) {
        return true;
    }
    SafeRelease(v.pausedMbSrv);
    SafeRelease(v.pausedMbRtv);
    SafeRelease(v.pausedMbTex);
    return CreateTex2dRtSrv(dev, width, height, DXGI_FORMAT_R16G16_FLOAT, v.pausedMbTex, v.pausedMbRtv, v.pausedMbSrv);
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
    return CreateTex2dRtSrv(v.dev, v.reactiveWidth, v.reactiveHeight, DXGI_FORMAT_R10G10B10A2_UNORM,
                            v.preTm2Tex, v.preTm2Rtv, v.preTm2Srv);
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
            const unsigned char c = static_cast<unsigned char>(s[len]);
            buf[len] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c);
        }
        buf[len] = '\0';
        std::string_view sv(buf, len);
        if (sv.find("caliper") == std::string_view::npos) {
            outIsWheel = (sv.find("m_rim") != std::string_view::npos) ||
                         (sv.find("tire") != std::string_view::npos) ||
                         (sv.find("tyre") != std::string_view::npos) ||
                         (sv.find("wheel") != std::string_view::npos) ||
                         (sv.find("brakedisc") != std::string_view::npos) ||
                         (sv.find("brakedisk") != std::string_view::npos) ||
                         (sv.find("brake_disc") != std::string_view::npos) ||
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

void ReadDeformSrv1Seh(uintptr_t tex1Addr, ID3D11ShaderResourceView*& outSrv1) noexcept {
    __try {
        if (ru::seh::IsPlausibleUserPtr(tex1Addr)) {
            ID3D11ShaderResourceView* s1 = *reinterpret_cast<ID3D11ShaderResourceView* const*>(tex1Addr + kOffDx11TextureSrv);
            if (s1 != nullptr) {
                s1->AddRef();
                outSrv1 = s1;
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
        outDraw.entityKey = baseKey;
        outDraw.stableKey = HashCombine64(baseKey, raw.meshSetRes);
    }

    if (outDraw.wiggleMode == 0u && procAnim != nullptr && procAnim->mode != 0u) {
        outDraw.wiggleMode = procAnim->mode;
        std::memcpy(outDraw.animParams, procAnim->animParams, sizeof(outDraw.animParams));
        std::memcpy(outDraw.windParams, procAnim->animDir, sizeof(outDraw.windParams));
    }

    if (hasVehicleDeform) {
        ReadDeformSrv1Seh(deformTex1, outDraw.deformSrv1);
    }

    outDraw.tier              = tier;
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
    ID3D11VertexShader*      vs        = nullptr;
    ID3D11InputLayout*       il        = nullptr;
    ID3D11PixelShader*       ps        = nullptr;
    ID3D11Buffer*            cb1       = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo      = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer*            vb0       = nullptr;
    UINT                     vb0Stride = 0u;
    UINT                     vb0Offset = 0u;
    ID3D11Buffer*            vb1       = nullptr;
    UINT                     vb1Stride = 0u;
    UINT                     vb1Offset = 0u;
    ID3D11Buffer*            ib        = nullptr;
    DXGI_FORMAT              ibFormat  = DXGI_FORMAT_UNKNOWN;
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

    const UINT s0Stride = sub.geomDecl.streams[0].stride;
    const UINT s1Stride = (sub.streamCount > 1u && sub.geomDecl.streamCount > 1u) ? sub.geomDecl.streams[1].stride : 0u;
    const bool needVb0  = (cache.vb0 != sub.vb0 || cache.vb0Stride != s0Stride || cache.vb0Offset != sub.vb0Offset);
    const bool needVb1  = (sub.streamCount > 1u) &&
        (cache.vb1 != sub.vb1 || cache.vb1Stride != s1Stride || cache.vb1Offset != sub.vb1Offset);
    if (needVb0 || needVb1) {
        ID3D11Buffer* bufs[2]   = { sub.vb0, sub.vb1 };
        UINT          strides[2]{ s0Stride, s1Stride };
        UINT          offsets[2]{ sub.vb0Offset, sub.vb1Offset };
        ctx->IASetVertexBuffers(0u, sub.streamCount, bufs, strides, offsets);
        cache.vb0       = sub.vb0;
        cache.vb0Stride = s0Stride;
        cache.vb0Offset = sub.vb0Offset;
        if (sub.streamCount > 1u) {
            cache.vb1       = sub.vb1;
            cache.vb1Stride = s1Stride;
            cache.vb1Offset = sub.vb1Offset;
        }
    }
    if (cache.ib != sub.ib || cache.ibFormat != sub.ibFormat) {
        ctx->IASetIndexBuffer(sub.ib, sub.ibFormat, 0u);
        cache.ib       = sub.ib;
        cache.ibFormat = sub.ibFormat;
    }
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

struct LocalPlayerVehInfo {
    uint64_t entityPtr = 0u;
    uint64_t compPtr   = 0u;
    bool     hasPos    = false;
    float    pos[3]{};
};

void RenderStageBForView(
    ID3D11Device*                 dev,
    ID3D11DeviceContext*          ctx,
    PerViewResources&             v,
    uintptr_t                     drawViewOutputAddr,
    const double                  currCamPos[3],
    const double                  prevCamPos[3],
    const ViewCB&                 viewCb,
    float                         currWindTime,
    float                         prevWindTime,
    const StageBTagDebugTargets&  tagDbg,
    bool                          hasDepthShell,
    bool                          recordFrozenMb = false,
    const LocalPlayerVehInfo*     localVeh = nullptr,
    bool                          frozenMbReadOnly = false) noexcept {
    if (recordFrozenMb) {
        v.frozenMbTransforms.clear();
        v.frozenVehicles.clear();
        v.hasFrozenPlayerDelta = false;
    }

    const uint32_t frameId = v.frameCounter;
    const bool useTagDbg = tagDbg.active && tagDbg.tagRtv != nullptr &&
                           tagDbg.psOpaque != nullptr && tagDbg.psShell != nullptr;

    if (useTagDbg) {
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        ctx->ClearRenderTargetView(tagDbg.tagRtv, zero);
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

    UpdateDynamicConstantBuffer(ctx, g_shaders->cbView, viewCb);
    ID3D11Buffer* viewBuf = g_shaders->cbView;
    ctx->VSSetConstantBuffers(0u, 1u, &viewBuf);

    ID3D11PixelShader* const psOpaque = useTagDbg ? tagDbg.psOpaque : g_shaders->psVel[0u];
    ID3D11PixelShader* const psShell  = useTagDbg
        ? (hasDepthShell ? tagDbg.psShell : tagDbg.psOpaque)
        : g_shaders->psVel[hasDepthShell ? 1u : 0u];
    ctx->OMSetDepthStencilState(g_shaders->dssEqualZero, 0u);
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(g_shaders->bsOpaque, blendFactor, 0xFFFFFFFFu);
    ctx->RSSetState(g_shaders->rsCullNone);
    StageBPipeCache pipeCache{};
    PrevTransformEntry dummyEntry{};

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
        const std::vector<CapturedDraw>& draws = dlData->draws;

        for (const CapturedDraw& d : draws) {
            if (d.subsets.empty()) {
                continue;
            }

            const FrozenMbTransform* frozenEntry = nullptr;
            if (frozenMbReadOnly) {
                auto fit = v.frozenMbTransforms.find(d.stableKey);
                if (fit == v.frozenMbTransforms.end()) {
                    continue;
                }
                frozenEntry = &fit->second;
            }

            PrevTransformEntry& entry = frozenMbReadOnly ? dummyEntry : v.prevTransforms[d.stableKey];
            const bool firstSeen = frozenMbReadOnly ? false : (entry.lastSeenFrame == 0u);
            if (!frozenMbReadOnly) {
                entry.lastSeenFrame = frameId;
            }

            float currWind[4]{};
            float prevWind[4]{};
            float currAnim[4]{};
            float prevAnim[4]{};
            bool  procActive   = false;
            bool  animChanged  = false;
            bool  usedVegClock = false;
            if (!frozenMbReadOnly) {
                PrepareProcAnimWindow(
                    d, entry, firstSeen, currWindTime, prevWindTime,
                    currWind, prevWind, currAnim, prevAnim,
                    procActive, animChanged, usedVegClock);
            }

            if (d.tier == DrawTier::Rigid && !d.hasChassis && !d.deformEnable) {
                if (!d.hasWorldTransform) {
                    continue;
                }
                float adjPrevWorld[16]{};
                const float* prevWorldPtr = frozenMbReadOnly
                    ? frozenEntry->prevWorld
                    : (firstSeen ? d.worldTransform : entry.worldTransform);
                if (frozenMbReadOnly) {
                    const float dx = d.worldTransform[12] - frozenEntry->currWorld[12];
                    const float dy = d.worldTransform[13] - frozenEntry->currWorld[13];
                    const float dz = d.worldTransform[14] - frozenEntry->currWorld[14];
                    if (std::fabs(dx) > 1e-5f || std::fabs(dy) > 1e-5f || std::fabs(dz) > 1e-5f) {
                        std::memcpy(adjPrevWorld, frozenEntry->prevWorld, sizeof(adjPrevWorld));
                        adjPrevWorld[12] += dx;
                        adjPrevWorld[13] += dy;
                        adjPrevWorld[14] += dz;
                        prevWorldPtr = adjPrevWorld;
                    }
                }
                const bool transformChanged = frozenMbReadOnly
                    ? !Matrices4x4LinearNearlyEqual(d.worldTransform, prevWorldPtr)
                    : (!firstSeen && !Matrices4x4LinearNearlyEqual(d.worldTransform, prevWorldPtr));
                if (!transformChanged && animChanged && !IsWithinProcAnimRange(d, currCamPos)) {
                    animChanged = false;
                }
                if (!transformChanged && !animChanged) {
                    if (!frozenMbReadOnly) {
                        std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                        StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                    }
                    continue;
                }

                if (!frozenMbReadOnly && recordFrozenMb && transformChanged) {
                    FrozenMbTransform ft{};
                    std::memcpy(ft.currWorld, d.worldTransform, sizeof(ft.currWorld));
                    std::memcpy(ft.prevWorld, prevWorldPtr, sizeof(ft.prevWorld));
                    v.frozenMbTransforms[d.stableKey] = std::move(ft);
                }

                RigidCB rcb{};
                MakeCameraRelative4x4(d.worldTransform, currCamPos, rcb.currCrWorld);
                MakeCameraRelative4x4(prevWorldPtr, prevCamPos, rcb.prevCrWorld);
                std::memcpy(rcb.windParamsCurr, currWind, sizeof(rcb.windParamsCurr));
                std::memcpy(rcb.windParamsPrev, prevWind, sizeof(rcb.windParamsPrev));
                std::memcpy(rcb.animParamsCurr, currAnim, sizeof(rcb.animParamsCurr));
                std::memcpy(rcb.animParamsPrev, prevAnim, sizeof(rcb.animParamsPrev));
                rcb.procAnimMode = procActive ? static_cast<uint32_t>(d.wiggleMode) : 0u;

                if (!frozenMbReadOnly) {
                    std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                    StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                }

                UpdateDynamicConstantBuffer(ctx, g_shaders->cbRigid, rcb);
                BindStageBCb1(ctx, pipeCache, g_shaders->cbRigid);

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
                }
            } else if (d.tier == DrawTier::Composite || d.hasChassis || d.deformEnable) {
                float adjPrevWorld[16]{};
                float adjPrevChassis[16]{};
                std::vector<float> adjPrevParts;
                const float* prevWorldPtr = frozenMbReadOnly
                    ? frozenEntry->prevWorld
                    : (firstSeen ? d.worldTransform : entry.worldTransform);
                const float* prevPartPtr = frozenMbReadOnly
                    ? ((frozenEntry->prevPackedMats.size() == d.partTransforms.size()) ? frozenEntry->prevPackedMats.data() : d.partTransforms.data())
                    : ((firstSeen || entry.packedMats.size() != d.partTransforms.size()) ? d.partTransforms.data() : entry.packedMats.data());
                const float* prevChassisPtr = frozenMbReadOnly
                    ? (frozenEntry->hasChassis ? frozenEntry->prevChassis : d.currChassis)
                    : ((firstSeen || !entry.hasChassis) ? d.currChassis : entry.chassisTransform);

                if (frozenMbReadOnly) {
                    float dx = 0.0f;
                    float dy = 0.0f;
                    float dz = 0.0f;
                    if (d.hasChassis && frozenEntry->hasChassis) {
                        dx = d.currChassis[12] - frozenEntry->currChassis[12];
                        dy = d.currChassis[13] - frozenEntry->currChassis[13];
                        dz = d.currChassis[14] - frozenEntry->currChassis[14];
                    } else if (d.hasWorldTransform) {
                        dx = d.worldTransform[12] - frozenEntry->currWorld[12];
                        dy = d.worldTransform[13] - frozenEntry->currWorld[13];
                        dz = d.worldTransform[14] - frozenEntry->currWorld[14];
                    }
                    if (std::fabs(dx) > 1e-5f || std::fabs(dy) > 1e-5f || std::fabs(dz) > 1e-5f) {
                        std::memcpy(adjPrevWorld, frozenEntry->prevWorld, sizeof(adjPrevWorld));
                        adjPrevWorld[12] += dx;
                        adjPrevWorld[13] += dy;
                        adjPrevWorld[14] += dz;
                        prevWorldPtr = adjPrevWorld;
                        if (frozenEntry->hasChassis) {
                            std::memcpy(adjPrevChassis, frozenEntry->prevChassis, sizeof(adjPrevChassis));
                            adjPrevChassis[12] += dx;
                            adjPrevChassis[13] += dy;
                            adjPrevChassis[14] += dz;
                            prevChassisPtr = adjPrevChassis;
                        }
                        if (d.usePartTransforms && !d.partTransforms.empty() &&
                            frozenEntry->prevPackedMats.size() == d.partTransforms.size()) {
                            adjPrevParts = frozenEntry->prevPackedMats;
                            const size_t matCount = adjPrevParts.size() / 12u;
                            for (size_t mi = 0u; mi < matCount; ++mi) {
                                adjPrevParts[mi * 12u + 3u]  += dx;
                                adjPrevParts[mi * 12u + 7u]  += dy;
                                adjPrevParts[mi * 12u + 11u] += dz;
                            }
                            prevPartPtr = adjPrevParts.data();
                        }
                    }
                }

                if (!frozenMbReadOnly && recordFrozenMb && d.hasChassis && d.entityKey != 0u) {
                    double dv[3] = { 0.0, 0.0, 0.0 };
                    if (!firstSeen && entry.hasChassis) {
                        const double dx = static_cast<double>(d.currChassis[12]) - static_cast<double>(prevChassisPtr[12]);
                        const double dy = static_cast<double>(d.currChassis[13]) - static_cast<double>(prevChassisPtr[13]);
                        const double dz = static_cast<double>(d.currChassis[14]) - static_cast<double>(prevChassisPtr[14]);
                        if (std::isfinite(dx) && std::isfinite(dy) && std::isfinite(dz)) {
                            dv[0] = dx;
                            dv[1] = dy;
                            dv[2] = dz;
                        }
                    }
                    bool isLocal = false;
                    if (localVeh != nullptr) {
                        if ((localVeh->entityPtr != 0u && d.entityKey == localVeh->entityPtr) ||
                            (localVeh->compPtr != 0u && d.entityKey == localVeh->compPtr)) {
                            isLocal = true;
                        } else if (localVeh->hasPos) {
                            const float px = d.currChassis[12] - localVeh->pos[0];
                            const float py = d.currChassis[13] - localVeh->pos[1];
                            const float pz = d.currChassis[14] - localVeh->pos[2];
                            if ((px * px + py * py + pz * pz) < 0.25f) {
                                isLocal = true;
                            }
                        }
                    }
                    const double newLenSq = dv[0] * dv[0] + dv[1] * dv[1] + dv[2] * dv[2];
                    bool foundVeh = false;
                    for (FrozenVehicleMotion& fvm : v.frozenVehicles) {
                        if (fvm.entityKey == d.entityKey) {
                            const double oldLenSq = fvm.deltaWorld[0] * fvm.deltaWorld[0] +
                                                    fvm.deltaWorld[1] * fvm.deltaWorld[1] +
                                                    fvm.deltaWorld[2] * fvm.deltaWorld[2];
                            if (newLenSq > oldLenSq) {
                                fvm.deltaWorld[0] = dv[0];
                                fvm.deltaWorld[1] = dv[1];
                                fvm.deltaWorld[2] = dv[2];
                                std::memcpy(fvm.currChassis, d.currChassis, sizeof(fvm.currChassis));
                            }
                            if (isLocal) {
                                fvm.isLocalPlayer = true;
                            }
                            foundVeh = true;
                            break;
                        }
                    }
                    if (!foundVeh) {
                        FrozenVehicleMotion fvm{};
                        fvm.entityKey = d.entityKey;
                        std::memcpy(fvm.currChassis, d.currChassis, sizeof(fvm.currChassis));
                        fvm.deltaWorld[0] = dv[0];
                        fvm.deltaWorld[1] = dv[1];
                        fvm.deltaWorld[2] = dv[2];
                        fvm.isLocalPlayer = isLocal;
                        v.frozenVehicles.push_back(fvm);
                    }
                    if (isLocal) {
                        v.frozenPlayerDeltaWorld[0] = dv[0];
                        v.frozenPlayerDeltaWorld[1] = dv[1];
                        v.frozenPlayerDeltaWorld[2] = dv[2];
                        v.hasFrozenPlayerDelta = true;
                    }
                }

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
                const bool hasAnyDeform = !frozenMbReadOnly && (d.deformEnable || entry.hasPrevDeform);
                if (!anyTransformChanged && !animChanged && !hasAnyDeform) {
                    if (!frozenMbReadOnly) {
                        std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                        entry.packedMats = d.partTransforms;
                        if (d.hasChassis) {
                            std::memcpy(entry.chassisTransform, d.currChassis, sizeof(d.currChassis));
                            entry.hasChassis = true;
                        }
                        StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                    }
                    continue;
                }

                if (!frozenMbReadOnly && recordFrozenMb && anyTransformChanged) {
                    FrozenMbTransform ft{};
                    std::memcpy(ft.currWorld, d.worldTransform, sizeof(ft.currWorld));
                    std::memcpy(ft.prevWorld, prevWorldPtr, sizeof(ft.prevWorld));
                    if (d.usePartTransforms && !d.partTransforms.empty() &&
                        prevPartPtr != d.partTransforms.data()) {
                        ft.prevPackedMats.assign(prevPartPtr, prevPartPtr + d.partTransforms.size());
                    } else if (d.usePartTransforms && !d.partTransforms.empty()) {
                        ft.prevPackedMats = d.partTransforms;
                    }
                    if (d.hasChassis) {
                        std::memcpy(ft.currChassis, d.currChassis, sizeof(ft.currChassis));
                        std::memcpy(ft.prevChassis, prevChassisPtr, sizeof(ft.prevChassis));
                        ft.hasChassis = true;
                    }
                    v.frozenMbTransforms[d.stableKey] = std::move(ft);
                }

                CompositeCB ccb;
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
                const bool hasCurrDeform = !frozenMbReadOnly && d.deformEnable && (d.deformSrv1 != nullptr);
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

                for (size_t i = 0u; i < 3u; ++i) {
                    ccb.partVisMask[i * 2u + 0u] = static_cast<uint32_t>(d.partVisMask[i] & 0xFFFFFFFFULL);
                    ccb.partVisMask[i * 2u + 1u] = static_cast<uint32_t>(d.partVisMask[i] >> 32u);
                }

                const bool hasWheelMask = d.hasChassis &&
                    ((d.wheelPartMask[0] | d.wheelPartMask[1] | d.wheelPartMask[2]) != 0ULL);
                if (hasWheelMask) {
                    for (size_t i = 0u; i < 3u; ++i) {
                        ccb.wheelPartMask[i * 2u + 0u] = static_cast<uint32_t>(d.wheelPartMask[i] & 0xFFFFFFFFULL);
                        ccb.wheelPartMask[i * 2u + 1u] = static_cast<uint32_t>(d.wheelPartMask[i] >> 32u);
                    }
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
                bool          compCbUploaded = false;
                ID3D11Buffer* lastCompCb     = nullptr;
                uint32_t      lastWheelSub   = 0xFFFFFFFFu;
                float         lastUnormScale = -1.0f;
                uint32_t      lastPartVis6   = 0xFFFFFFFFu;
                uint32_t      lastPartVis7   = 0xFFFFFFFFu;
                for (const CapturedSubset& sub : d.subsets) {
                    const uint32_t isWheelSub =
                        (d.hasChassis && sub.isWheelSubset && !(d.usePartTransforms && hasWheelMask)) ? 1u : 0u;
                    DXGI_FORMAT idxFmt = DXGI_FORMAT_UNKNOWN;
                    float unormScale = 1.0f;
                    const bool hasParts = (d.usePartTransforms || hasHiddenPart) &&
                        DeclHasUsage(sub.geomDecl, kUsageBoneIndices, &idxFmt);
                    const bool idxFloat = hasParts && IsFloatOrUnormDxgiFormat(idxFmt, unormScale);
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
                    ID3D11Buffer* const targetCompCb = hasParts ? g_shaders->cbComposite : g_shaders->cbCompositeSmall;
                    const size_t targetCompBytes = hasParts ? cbCopyBytes : offsetof(CompositeCB, currPartMats);

                    if (!compCbUploaded ||
                        targetCompCb != lastCompCb ||
                        isWheelSub != lastWheelSub ||
                        unormScale != lastUnormScale ||
                        partVis6 != lastPartVis6 ||
                        partVis7 != lastPartVis7) {
                        ccb.isWheelSubset  = isWheelSub;
                        ccb.deformOffset[3]= unormScale;
                        ccb.partVisMask[6] = partVis6;
                        ccb.partVisMask[7] = partVis7;
                        UpdateDynamicConstantBuffer(ctx, targetCompCb, ccb, targetCompBytes);
                        compCbUploaded = true;
                        lastCompCb     = targetCompCb;
                        lastWheelSub   = isWheelSub;
                        lastUnormScale = unormScale;
                        lastPartVis6   = partVis6;
                        lastPartVis7   = partVis7;
                    }
                    BindStageBCb1(ctx, pipeCache, targetCompCb);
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
                }

                // Commit current-frame history after subset draws so prevDeformBindSrv
                // remains alive across VSSetShaderResources and DrawIndexed.
                if (!frozenMbReadOnly) {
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
                }
            } else {
                const bool hasValidBones = (d.boneCount > 0u) &&
                    (d.currBones.size() >= static_cast<size_t>(d.boneCount) * 12u);
                float adjPrevWorld[16]{};
                const float* prevWorldPtr = frozenMbReadOnly
                    ? frozenEntry->prevWorld
                    : (firstSeen ? d.worldTransform : entry.worldTransform);
                if (frozenMbReadOnly && d.hasWorldTransform) {
                    const float dx = d.worldTransform[12] - frozenEntry->currWorld[12];
                    const float dy = d.worldTransform[13] - frozenEntry->currWorld[13];
                    const float dz = d.worldTransform[14] - frozenEntry->currWorld[14];
                    if (std::fabs(dx) > 1e-5f || std::fabs(dy) > 1e-5f || std::fabs(dz) > 1e-5f) {
                        std::memcpy(adjPrevWorld, frozenEntry->prevWorld, sizeof(adjPrevWorld));
                        adjPrevWorld[12] += dx;
                        adjPrevWorld[13] += dy;
                        adjPrevWorld[14] += dz;
                        prevWorldPtr = adjPrevWorld;
                    }
                }
                const bool havePrevBones = hasValidBones && (frozenMbReadOnly
                    ? (frozenEntry->prevPackedMats.size() == d.currBones.size())
                    : (!firstSeen && entry.packedMats.size() == d.currBones.size()));
                const float* prevOriginPtr = havePrevBones
                    ? (frozenMbReadOnly ? frozenEntry->prevOriginOffset : entry.prevOriginOffset)
                    : d.originOffset;
                const float* prevBonesSrc  = nullptr;
                if (havePrevBones) {
                    prevBonesSrc = frozenMbReadOnly ? frozenEntry->prevPackedMats.data() : entry.packedMats.data();
                } else if (hasValidBones && !frozenMbReadOnly && d.hasPrevBones && d.prevBones.size() == d.currBones.size()) {
                    prevBonesSrc = d.prevBones.data();
                } else if (hasValidBones) {
                    prevBonesSrc = d.currBones.data();
                }

                const bool sameWorld = !d.hasWorldTransform || firstSeen || Matrices4x4LinearNearlyEqual(d.worldTransform, prevWorldPtr);
                const bool sameOriginOffset =
                    (std::fabs(d.originOffset[0] - prevOriginPtr[0]) <= kTransformEpsilon) &&
                    (std::fabs(d.originOffset[1] - prevOriginPtr[1]) <= kTransformEpsilon) &&
                    (std::fabs(d.originOffset[2] - prevOriginPtr[2]) <= kTransformEpsilon);
                const bool sameBones = !hasValidBones || (!frozenMbReadOnly && !d.hasPrevBones && firstSeen) ||
                    (sameOriginOffset && MatricesNearlyEqual(d.currBones.data(), prevBonesSrc, d.currBones.size()));
                if (sameWorld && sameBones && animChanged && !IsWithinProcAnimRange(d, currCamPos)) {
                    animChanged = false;
                }
                if (sameWorld && sameBones && !animChanged) {
                    if (!frozenMbReadOnly) {
                        std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                        entry.packedMats = d.currBones;
                        std::memcpy(entry.prevOriginOffset, d.originOffset, sizeof(entry.prevOriginOffset));
                        StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                    }
                    continue;
                }

                if (!frozenMbReadOnly && recordFrozenMb && (!sameWorld || !sameBones)) {
                    FrozenMbTransform ft{};
                    std::memcpy(ft.currWorld, d.worldTransform, sizeof(ft.currWorld));
                    std::memcpy(ft.prevWorld, prevWorldPtr, sizeof(ft.prevWorld));
                    if (hasValidBones && prevBonesSrc != nullptr) {
                        ft.prevPackedMats.assign(prevBonesSrc, prevBonesSrc + d.currBones.size());
                    }
                    std::memcpy(ft.prevOriginOffset, prevOriginPtr, sizeof(ft.prevOriginOffset));
                    v.frozenMbTransforms[d.stableKey] = std::move(ft);
                }

                SkinnedCB scb;
                if (d.hasWorldTransform) {
                    MakeCameraRelative4x4(d.worldTransform, currCamPos, scb.currCrWorld);
                    MakeCameraRelative4x4(prevWorldPtr, prevCamPos, scb.prevCrWorld);
                } else if (hasValidBones) {
                    auto makeBone0World = [](const float* b0, const float originOff[3], const double camPos[3], float dst[4][4]) noexcept {
                        dst[0][0] = b0[0]; dst[0][1] = b0[4]; dst[0][2] = b0[8];  dst[0][3] = 0.0f;
                        dst[1][0] = b0[1]; dst[1][1] = b0[5]; dst[1][2] = b0[9];  dst[1][3] = 0.0f;
                        dst[2][0] = b0[2]; dst[2][1] = b0[6]; dst[2][2] = b0[10]; dst[2][3] = 0.0f;
                        dst[3][0] = static_cast<float>(static_cast<double>(b0[3])  + static_cast<double>(originOff[0]) - camPos[0]);
                        dst[3][1] = static_cast<float>(static_cast<double>(b0[7])  + static_cast<double>(originOff[1]) - camPos[1]);
                        dst[3][2] = static_cast<float>(static_cast<double>(b0[11]) + static_cast<double>(originOff[2]) - camPos[2]);
                        dst[3][3] = 1.0f;
                    };
                    makeBone0World(d.currBones.data(), d.originOffset, currCamPos, scb.currCrWorld);
                    makeBone0World(prevBonesSrc, prevOriginPtr, prevCamPos, scb.prevCrWorld);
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

                bool          skinCbUploaded      = false;
                ID3D11Buffer* lastSkinCb          = nullptr;
                bool          lastSkinUsedPalette = false;
                uint32_t      lastSkinBoneCnt     = 0xFFFFFFFFu;
                float         lastSkinUnormScale  = -1.0f;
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
                    ID3D11Buffer* const targetSkinCb = hasBones ? g_shaders->cbSkinned : g_shaders->cbSkinnedSmall;
                    const bool needUpload = !skinCbUploaded || (targetSkinCb != lastSkinCb) ||
                        usePalette || lastSkinUsedPalette ||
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
                        UpdateDynamicConstantBuffer(ctx, targetSkinCb, scb, scbCopyBytes);
                        skinCbUploaded      = true;
                        lastSkinCb          = targetSkinCb;
                        lastSkinUsedPalette = usePalette;
                        lastSkinBoneCnt     = subCnt;
                        lastSkinUnormScale  = unormScale;
                    }
                    BindStageBCb1(ctx, pipeCache, targetSkinCb);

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
                }

                // Commit current-frame bones after subset draws because prevBonesSrc
                // aliases entry.packedMats.data() when reusing prior-frame history.
                if (!frozenMbReadOnly) {
                    std::memcpy(entry.worldTransform, d.worldTransform, sizeof(d.worldTransform));
                    entry.packedMats = d.currBones;
                    std::memcpy(entry.prevOriginOffset, d.originOffset, sizeof(entry.prevOriginOffset));
                    StorePrevProcAnimState(entry, procActive, usedVegClock, currAnim, currWind);
                }
            }
        }
    }
}

using SavedD3dState = SavedGraphicsState<2u, 2u, 1u, 1u, 2u, 2u, 1u, true, true, true>;
using SavedFullscreenPsState = SavedGraphicsState<2u, 2u, 1u, 1u, 0u, 0u, 0u, false, true, true>;

void DrawFullscreenPsPass(
    ID3D11DeviceContext*            ctx,
    ID3D11RenderTargetView* const*  rtvs,
    UINT                            rtvCount,
    uint32_t                        width,
    uint32_t                        height,
    ID3D11PixelShader*              ps,
    ID3D11Buffer*                   cb,
    ID3D11ShaderResourceView* const* srvs,
    UINT                            srvCount,
    ID3D11SamplerState*             samp,
    ID3D11BlendState*               bs,
    ID3D11VertexShader*             vsOverride = nullptr) noexcept {
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const D3D11_VIEWPORT vp = MakeViewport(width, height);
    ctx->OMSetRenderTargets(rtvCount, rtvs, nullptr);
    ctx->RSSetViewports(1u, &vp);
    ctx->RSSetState(g_shaders->rsCullNone);
    ctx->OMSetDepthStencilState(g_shaders->dssDisabled, 0u);
    ctx->OMSetBlendState(bs, blendFactor, 0xFFFFFFFFu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vsOverride != nullptr ? vsOverride : g_shaders->vsFullscreen, nullptr, 0u);
    ctx->PSSetShader(ps, nullptr, 0u);
    ctx->GSSetShader(nullptr, nullptr, 0u);
    ctx->HSSetShader(nullptr, nullptr, 0u);
    ctx->DSSetShader(nullptr, nullptr, 0u);
    if (vsOverride != nullptr) {
        ctx->VSSetConstantBuffers(0u, 1u, &cb);
    }
    ctx->PSSetConstantBuffers(0u, 1u, &cb);
    ctx->PSSetShaderResources(0u, srvCount, srvs);
    if (samp != nullptr) {
        ctx->PSSetSamplers(0u, 1u, &samp);
    }
    ctx->Draw(3u, 0u);
}

void SetupStaticStageBViewport(ID3D11DeviceContext* ctx, uint32_t width, uint32_t height) noexcept {
    ctx->GSSetShader(nullptr, nullptr, 0u);
    ctx->HSSetShader(nullptr, nullptr, 0u);
    ctx->DSSetShader(nullptr, nullptr, 0u);
    const D3D11_VIEWPORT vp = MakeViewport(width, height);
    ctx->RSSetViewports(1u, &vp);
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
    const size_t halfIdx = v.reactiveHalfRes ? 1u : 0u;
    if (hdrSrv == nullptr || v.preTmRtv == nullptr ||
        g_shaders->vsFullscreen == nullptr || g_shaders->psReactiveSnap[halfIdx] == nullptr) {
        return false;
    }

    NotifyMvGpuPass(d3dCtx, 2u, true);

    SavedFullscreenPsState saved{};
    saved.Save(d3dCtx);

    ReactiveCB rcb{};
    rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
    rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
    rcb.isHalfRes       = v.reactiveHalfRes ? 1u : 0u;
    UpdateDynamicConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);
    DrawFullscreenPsPass(
        d3dCtx, &v.preTmRtv, 1u, v.reactiveWidth, v.reactiveHeight,
        g_shaders->psReactiveSnap[halfIdx], g_shaders->cbReactive, &hdrSrv, 1u,
        g_shaders->sampLinearClamp, g_shaders->bsOpaque);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);

    saved.Restore(d3dCtx);

    NotifyMvGpuPass(d3dCtx, 2u, false);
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
    const size_t halfIdx = v.reactiveHalfRes ? 1u : 0u;
    const bool useMrtSnap = !isAccum && writePostTmSnap &&
        (v.preTm2Rtv != nullptr) && (g_shaders->psReactiveDiffAndSnap[halfIdx] != nullptr);
    ID3D11PixelShader* ps = isAccum
        ? g_shaders->psReactiveAccum[halfIdx]
        : (useMrtSnap ? g_shaders->psReactiveDiffAndSnap[halfIdx] : g_shaders->psReactiveDiff[halfIdx]);
    if (ps == nullptr) {
        return;
    }

    ReactiveCB rcb{};
    rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
    rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
    rcb.diffGain        = v.reactiveHalfRes ? 5.0f : 4.0f;
    rcb.diffThreshold   = v.reactiveHalfRes ? 0.015f : 0.02f;
    rcb.maxClamp        = 1.0f;
    rcb.isHalfRes       = v.reactiveHalfRes ? 1u : 0u;
    UpdateDynamicConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);

    ID3D11RenderTargetView* rtvs[2] = { v.reactiveRtv, useMrtSnap ? v.preTm2Rtv : nullptr };
    ID3D11ShaderResourceView* srvs[2] = { preTmSrv, postSrv };
    DrawFullscreenPsPass(
        d3dCtx, rtvs, useMrtSnap ? 2u : 1u, v.reactiveWidth, v.reactiveHeight,
        ps, g_shaders->cbReactive, srvs, 2u,
        g_shaders->sampLinearClamp, isAccum ? g_shaders->bsMax : g_shaders->bsOpaque);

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

    NotifyMvGpuPass(d3dCtx, 2u, true);

    SavedFullscreenPsState saved{};
    saved.Save(d3dCtx);

    DrawReactiveFullscreenPs(d3dCtx, v, preTmSrv, postSrv, isAccum, writePostTmSnap);

    saved.Restore(d3dCtx);

    NotifyMvGpuPass(d3dCtx, 2u, false);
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
    UpdateDynamicConstantBuffer(d3dCtx, g_shaders->cbView, v.lastViewCb);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(v.reactiveWidth);
    vp.Height   = static_cast<float>(v.reactiveHeight);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    if (v.reactiveHalfRes) {
        ReactiveCB rcb{};
        rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
        rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
        rcb.isHalfRes       = 1u;
        UpdateDynamicConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);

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
                    UpdateDynamicConstantBuffer(d3dCtx, g_shaders->cbEmitterWorld, ewcb);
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
        }
    }

    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);
}

// ---------------------------------------------------------------------------
// Detour & Mid-Hook POD SEH Readers & Entry Points
// ---------------------------------------------------------------------------

void SyncSmaaConsumerFromWorldRenderer(uintptr_t wrAddr) noexcept {
    uint32_t aaMode   = 0u;
    uint8_t  mbEnable = 0u;
    __try {
        if (ru::seh::IsPlausibleUserPtr(wrAddr)) {
            const uintptr_t wrs = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
            if (ru::seh::IsPlausibleUserPtr(wrs)) {
                aaMode   = *reinterpret_cast<const uint32_t*>(wrs + kOffWrsAaMode);
                mbEnable = *reinterpret_cast<const uint8_t*>(wrs + kOffWrsMotionBlurEnable);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {
        aaMode   = 0u;
        mbEnable = 0u;
    }
    SetMvConsumerActive(MvConsumer::SmaaT2x, aaMode == kAaModeSmaaT2x);
    SetMvConsumerActive(MvConsumer::MotionBlurV2, mbEnable != 0u);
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
        const uint8_t emitterKind = IsReactiveMaskNeeded() ? ClassifyEmitterDrawListNameSeh(name) : 0u;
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
        IsReactiveMaskNeeded() && self != nullptr && drawBlock != nullptr) {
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

void FlushMeshBatcherImpl(
    void* self, void* drawList, DrawTier tier,
    size_t entriesOff, size_t keysBeginOff, size_t keysEndOff, size_t stride,
    SafetyHookInline& hook) noexcept {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureMeshBatcherEntries(self, drawList, tier, entriesOff, keysBeginOff, keysEndOff, stride);
    ThreadCaptureState* state = IsMotionVectorsActive() ? GetThreadCaptureState(true) : nullptr;
    if (state != nullptr) { state->inMeshBatcherFlush = true; }
    hook.call<void>(self, drawList);
    if (state != nullptr) { state->inMeshBatcherFlush = false; }
}

void __fastcall Hooked_MeshBatcherFlushComposite(void* self, void* drawList) {
    FlushMeshBatcherImpl(
        self, drawList, DrawTier::Composite,
        kOffBatcherCompositeEntries, kOffBatcherCompositeKeysBegin, kOffBatcherCompositeKeysEnd, kMeshBatcherCompositeStride,
        *g_hookFlushComposite);
}

void __fastcall Hooked_MeshBatcherFlushRigid(void* self, void* drawList) {
    FlushMeshBatcherImpl(
        self, drawList, DrawTier::Rigid,
        kOffBatcherRigidEntries, kOffBatcherRigidKeysBegin, kOffBatcherRigidKeysEnd, kMeshBatcherRigidStride,
        *g_hookFlushRigid);
}

void __fastcall Hooked_MeshBatcherFlushSkinned(void* self, void* drawList) {
    FlushMeshBatcherImpl(
        self, drawList, DrawTier::Skinned,
        kOffBatcherSkinnedEntries, kOffBatcherSkinnedKeysBegin, kOffBatcherSkinnedKeysEnd, kMeshBatcherSkinnedStride,
        *g_hookFlushSkinned);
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

void CaptureDirectMeshDraw(void* params, void* drawList, DrawTier tier) noexcept {
    if (!IsMotionVectorsActive() || params == nullptr || drawList == nullptr) {
        return;
    }
    ThreadCaptureState* state = GetThreadCaptureState(false);
    if (state == nullptr || !state->inMeshBatcherFlush) {
        const uintptr_t dlAddr = reinterpret_cast<uintptr_t>(drawList);
        const ActiveProcAnim* procAnim = GetActiveProcAnimForDrawList(state, dlAddr);
        CapturedDraw cd{};
        if (CaptureMeshDrawParams(reinterpret_cast<uintptr_t>(params), tier, procAnim, cd)) {
            EnqueueCapturedDraw(dlAddr, std::move(cd));
        }
    }
}

void __fastcall Hooked_DrawCompositeMesh(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureDirectMeshDraw(params, drawList, DrawTier::Composite);
    g_hookDrawComposite->call<void>(params, drawList);
}

void __fastcall Hooked_DrawMeshInstance(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureDirectMeshDraw(params, drawList, DrawTier::Rigid);
    g_hookDrawMeshInstance->call<void>(params, drawList);
}

void __fastcall Hooked_DrawRigidMesh(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureDirectMeshDraw(params, drawList, DrawTier::Rigid);
    g_hookDrawRigid->call<void>(params, drawList);
}

void __fastcall Hooked_DrawSkinnedMesh(void* params, void* drawList) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    CaptureDirectMeshDraw(params, drawList, DrawTier::Skinned);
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

void InsertVehiclePoolEntry(const VehicleRenderContext& vc, uintptr_t xfPtr, uintptr_t ptPtr) noexcept {
    AcquireSRWLockExclusive(&g_dynPtrTable->lock);
    const uint32_t idx = static_cast<uint32_t>(g_dynPtrTable->vehiclePool.size());
    g_dynPtrTable->vehiclePool.push_back(vc);
    if (xfPtr != 0u) g_dynPtrTable->InsertIndexLocked(xfPtr, kDynPtrKindVehicle, idx);
    if (ptPtr != 0u) g_dynPtrTable->InsertIndexLocked(ptPtr, kDynPtrKindVehicle, idx);
    ReleaseSRWLockExclusive(&g_dynPtrTable->lock);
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
            const uintptr_t entPtr = g_primTable.Lookup(snapAddr);
            vc.hasStableEntity = (entPtr != 0u);
            vc.stableKey       = static_cast<uint64_t>(entPtr);

            if (vc.hasStableEntity && (renderMode == 0 || renderMode == 4 || renderMode == 5) && (xfPtr != 0u || ptPtr != 0u)) {
                InsertVehiclePoolEntry(vc, xfPtr, ptPtr);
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
        if ((postXf != 0u || postPt != 0u) && (postXf != xfPtr || postPt != ptPtr)) {
            InsertVehiclePoolEntry(vc, postXf, postPt);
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
            const uintptr_t entPtr = g_primTable.Lookup(primAddr);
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
            const uintptr_t entPtr = g_primTable.Lookup(primAddr);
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
    float                     dt            = 0.0f;
    float                     currXf[16]{};
    float                     prevXf[16]{};
    float                     currViewAtOrig[16]{};
    float                     prevViewAtOrig[16]{};
    float                     currJitter[2]{};
    float                     prevJitter[2]{};
    float                     currProjF[16]{};
    float                     prevProjF[16]{};
    ID3D11DeviceContext*      d3dCtx         = nullptr;
    ID3D11ShaderResourceView* depthSrv       = nullptr;
    ID3D11ShaderResourceView* linearDepthSrv = nullptr;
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

        const uintptr_t linDepthObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewLinearDepthTex);
        if (ru::seh::IsPlausibleUserPtr(linDepthObj)) {
            out.linearDepthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(linDepthObj + kOffDx11TextureSrv);
        }

        if (captureDbg) {
            if (out.linearDepthSrv != nullptr) {
                out.linearDepthSrv->AddRef();
                out.dbgSrvs.linearDepthSrv = out.linearDepthSrv;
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

LocalPlayerVehInfo ReadLocalPlayerVehicleInfoSeh() noexcept {
    LocalPlayerVehInfo out{};
    __try {
        const uintptr_t entityAddr = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
            return out;
        }
        out.entityPtr = static_cast<uint64_t>(entityAddr);
        const uintptr_t compAddr = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffVehicleEntityComponent);
        if (!ru::seh::IsPlausibleUserPtr(compAddr)) {
            return out;
        }
        out.compPtr = static_cast<uint64_t>(compAddr);
        float interpXf[16]{};
        std::memcpy(interpXf, reinterpret_cast<const void*>(compAddr + kOffVehicleInterpolatedValue), sizeof(interpXf));
        const float interpSq = interpXf[12] * interpXf[12] + interpXf[13] * interpXf[13] + interpXf[14] * interpXf[14];
        if (std::isfinite(interpXf[12]) && std::isfinite(interpXf[13]) && std::isfinite(interpXf[14]) && interpSq > 1e-6f) {
            out.pos[0] = interpXf[12];
            out.pos[1] = interpXf[13];
            out.pos[2] = interpXf[14];
            out.hasPos = true;
            return out;
        }
        float cacheXf[16]{};
        std::memcpy(cacheXf, reinterpret_cast<const void*>(compAddr + kOffVehicleTransformCache), sizeof(cacheXf));
        const float cacheSq = cacheXf[12] * cacheXf[12] + cacheXf[13] * cacheXf[13] + cacheXf[14] * cacheXf[14];
        if (std::isfinite(cacheXf[12]) && std::isfinite(cacheXf[13]) && std::isfinite(cacheXf[14]) && cacheSq > 1e-6f) {
            out.pos[0] = cacheXf[12];
            out.pos[1] = cacheXf[13];
            out.pos[2] = cacheXf[14];
            out.hasPos = true;
        }
    } __except (ru::seh::RecordFaultFilter(g_mvMemFault, GetExceptionCode())) {}
    return out;
}

struct FrozenVehicleObb {
    bool  hasFocus         = false;
    bool  hasBox           = false;
    bool  anyCornerInFront = false;
    float dist             = 0.0f;
    float planarZ          = 0.0f;
    float zMin             = 0.0f;
    float zMax             = 0.0f;
    float uvMin[2]{};
    float uvMax[2]{};
};

FrozenVehicleObb ProjectFrozenVehicleObb(
    const float  carXf[16],
    const float  camXf[16],
    const double camProj[4][4]) noexcept {
    FrozenVehicleObb res{};
    const float rSq = carXf[0] * carXf[0] + carXf[1] * carXf[1] + carXf[2] * carXf[2];
    const float uSq = carXf[4] * carXf[4] + carXf[5] * carXf[5] + carXf[6] * carXf[6];
    const float fSq = carXf[8] * carXf[8] + carXf[9] * carXf[9] + carXf[10] * carXf[10];
    const bool carBasisOk =
        std::isfinite(rSq) && std::isfinite(uSq) && std::isfinite(fSq) &&
        rSq > 0.5f && rSq < 2.0f && uSq > 0.5f && uSq < 2.0f && fSq > 0.5f && fSq < 2.0f;

    const float cx = carXf[12] + (carBasisOk ? (0.65f * carXf[4]) : 0.0f);
    const float cy = carXf[13] + (carBasisOk ? (0.65f * carXf[5]) : 0.65f);
    const float cz = carXf[14] + (carBasisOk ? (0.65f * carXf[6]) : 0.0f);
    const float dx = cx - camXf[12];
    const float dy = cy - camXf[13];
    const float dz = cz - camXf[14];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(dist) || dist >= 500.0f) {
        return res;
    }

    const float centerPlanarZ = -(dx * camXf[8] + dy * camXf[9] + dz * camXf[10]);
    res.hasFocus = true;
    res.dist     = dist;
    res.planarZ  = (std::isfinite(centerPlanarZ) && centerPlanarZ > 0.25f) ? centerPlanarZ : dist;
    if (!carBasisOk) {
        return res;
    }

    constexpr float kClipNearW = 0.25f;
    static constexpr float kLx[2] = { -1.05f, 1.05f };
    static constexpr float kLy[2] = {  0.12f, 1.48f };
    static constexpr float kLz[2] = { -2.45f, 2.45f };

    float cX[8]{}, cY[8]{}, cW[8]{};
    bool  cValid[8]{};
    int cornerIdx = 0;
    for (int ix = 0; ix < 2; ++ix) {
        for (int iy = 0; iy < 2; ++iy) {
            for (int iz = 0; iz < 2; ++iz) {
                const float wx = carXf[12] + carXf[0] * kLx[ix] + carXf[4] * kLy[iy] + carXf[8]  * kLz[iz];
                const float wy = carXf[13] + carXf[1] * kLx[ix] + carXf[5] * kLy[iy] + carXf[9]  * kLz[iz];
                const float wz = carXf[14] + carXf[2] * kLx[ix] + carXf[6] * kLy[iy] + carXf[10] * kLz[iz];
                const float px = wx - camXf[12];
                const float py = wy - camXf[13];
                const float pz = wz - camXf[14];
                const double vx = static_cast<double>(px * camXf[0] + py * camXf[1] + pz * camXf[2]);
                const double vy = static_cast<double>(px * camXf[4] + py * camXf[5] + pz * camXf[6]);
                const double vz = static_cast<double>(px * camXf[8] + py * camXf[9] + pz * camXf[10]);
                const float clipX = static_cast<float>(vx * camProj[0][0] + vy * camProj[1][0] + vz * camProj[2][0] + camProj[3][0]);
                const float clipY = static_cast<float>(vx * camProj[0][1] + vy * camProj[1][1] + vz * camProj[2][1] + camProj[3][1]);
                const float clipW = static_cast<float>(vx * camProj[0][3] + vy * camProj[1][3] + vz * camProj[2][3] + camProj[3][3]);
                cX[cornerIdx] = clipX;
                cY[cornerIdx] = clipY;
                cW[cornerIdx] = clipW;
                cValid[cornerIdx] = std::isfinite(clipX) && std::isfinite(clipY) && std::isfinite(clipW);
                if (cValid[cornerIdx] && clipW > kClipNearW) {
                    res.anyCornerInFront = true;
                }
                ++cornerIdx;
            }
        }
    }

    float uMin = 1.0f, vMin = 1.0f, uMax = 0.0f, vMax = 0.0f;
    float zMin = 1e6f, zMax = 0.0f;
    int projectedPoints = 0;
    auto acceptClipPoint = [&](float clipX, float clipY, float clipW) noexcept {
        if (!std::isfinite(clipW) || clipW < kClipNearW * 0.99f) {
            return;
        }
        const float invW = 1.0f / clipW;
        const float u = 0.5f + 0.5f * (clipX * invW);
        const float v = 0.5f - 0.5f * (clipY * invW);
        if (std::isfinite(u) && std::isfinite(v)) {
            uMin = (std::min)(uMin, u);
            vMin = (std::min)(vMin, v);
            uMax = (std::max)(uMax, u);
            vMax = (std::max)(vMax, v);
            zMin = (std::min)(zMin, clipW);
            zMax = (std::max)(zMax, clipW);
            ++projectedPoints;
        }
    };

    for (int i = 0; i < 8; ++i) {
        if (cValid[i] && cW[i] > kClipNearW) {
            acceptClipPoint(cX[i], cY[i], cW[i]);
        }
    }

    static constexpr int kObbEdges[12][2] = {
        {0, 1}, {2, 3}, {4, 5}, {6, 7},
        {0, 2}, {1, 3}, {4, 6}, {5, 7},
        {0, 4}, {1, 5}, {2, 6}, {3, 7},
    };
    for (const auto& e : kObbEdges) {
        const int a = e[0];
        const int b = e[1];
        if (!cValid[a] || !cValid[b]) {
            continue;
        }
        const bool aIn = (cW[a] > kClipNearW);
        const bool bIn = (cW[b] > kClipNearW);
        if (aIn != bIn) {
            const float denom = cW[b] - cW[a];
            if (std::fabs(denom) > 1e-6f) {
                const float t = (kClipNearW - cW[a]) / denom;
                acceptClipPoint(
                    cX[a] + t * (cX[b] - cX[a]),
                    cY[a] + t * (cY[b] - cY[a]),
                    kClipNearW);
            }
        }
    }

    if (projectedPoints >= 2) {
        const float cuMin = (std::clamp)(uMin, 0.02f, 0.98f);
        const float cvMin = (std::clamp)(vMin, 0.02f, 0.98f);
        const float cuMax = (std::clamp)(uMax, 0.02f, 0.98f);
        const float cvMax = (std::clamp)(vMax, 0.02f, 0.98f);
        if ((cuMax - cuMin) >= 0.012f && (cvMax - cvMin) >= 0.012f &&
            std::isfinite(zMin) && std::isfinite(zMax) && zMax >= zMin) {
            res.hasBox   = true;
            res.uvMin[0] = cuMin;
            res.uvMin[1] = cvMin;
            res.uvMax[0] = cuMax;
            res.uvMax[1] = cvMax;
            res.zMin     = zMin;
            res.zMax     = zMax;
        }
    }
    return res;
}

bool PointInVehicleObb(const float pt[3], const float carXf[16], float& outCenterDistSq) noexcept {
    const float rSq = carXf[0] * carXf[0] + carXf[1] * carXf[1] + carXf[2] * carXf[2];
    const float uSq = carXf[4] * carXf[4] + carXf[5] * carXf[5] + carXf[6] * carXf[6];
    const float fSq = carXf[8] * carXf[8] + carXf[9] * carXf[9] + carXf[10] * carXf[10];
    if (!std::isfinite(rSq) || !std::isfinite(uSq) || !std::isfinite(fSq) ||
        rSq <= 0.5f || rSq >= 2.0f || uSq <= 0.5f || uSq >= 2.0f || fSq <= 0.5f || fSq >= 2.0f) {
        return false;
    }
    const float dx = pt[0] - carXf[12];
    const float dy = pt[1] - carXf[13];
    const float dz = pt[2] - carXf[14];
    const float lx = (dx * carXf[0] + dy * carXf[1] + dz * carXf[2]) / rSq;
    const float ly = (dx * carXf[4] + dy * carXf[5] + dz * carXf[6]) / uSq;
    const float lz = (dx * carXf[8] + dy * carXf[9] + dz * carXf[10]) / fSq;
    if (std::fabs(lx) <= 1.45f && ly >= -0.35f && ly <= 2.20f && std::fabs(lz) <= 3.10f) {
        const float cy = ly - 0.70f;
        outCenterDistSq = lx * lx + cy * cy + lz * lz;
        return std::isfinite(outCenterDistSq);
    }
    return false;
}

void ResolvePhotoModeTrackDelta(
    const PerViewResources&        v,
    const PausedMotionTrackParams& tp,
    const float                    currXf[16],
    const double                   currProjUnjit[4][4],
    double                         outDelta[3]) noexcept {
    outDelta[0] = 0.0;
    outDelta[1] = 0.0;
    outDelta[2] = 0.0;

    auto copyPlayerDelta = [&]() noexcept {
        for (const FrozenVehicleMotion& fvm : v.frozenVehicles) {
            if (fvm.isLocalPlayer) {
                outDelta[0] = fvm.deltaWorld[0];
                outDelta[1] = fvm.deltaWorld[1];
                outDelta[2] = fvm.deltaWorld[2];
                return;
            }
        }
        if (v.hasFrozenPlayerDelta) {
            outDelta[0] = v.frozenPlayerDeltaWorld[0];
            outDelta[1] = v.frozenPlayerDeltaWorld[1];
            outDelta[2] = v.frozenPlayerDeltaWorld[2];
        }
    };

    if (tp.mode == PausedMotionTrackMode::TrackPlayerCar) {
        copyPlayerDelta();
        return;
    }

    if (tp.mode == PausedMotionTrackMode::TrackLockedPt) {
        if (tp.afLockIsInf) {
            return;
        }
        if (tp.afLockOnPlayer) {
            copyPlayerDelta();
            return;
        }
        const FrozenVehicleMotion* best = nullptr;
        float bestDistSq = 1e9f;
        for (const FrozenVehicleMotion& fvm : v.frozenVehicles) {
            float dSq = 0.0f;
            if (PointInVehicleObb(tp.lockedWorldPos, fvm.currChassis, dSq) && dSq < bestDistSq) {
                bestDistSq = dSq;
                best = &fvm;
            }
        }
        if (best != nullptr) {
            outDelta[0] = best->deltaWorld[0];
            outDelta[1] = best->deltaWorld[1];
            outDelta[2] = best->deltaWorld[2];
        }
        return;
    }

    if (tp.mode != PausedMotionTrackMode::TrackFocusPoint) {
        return;
    }

    if (!tp.manualMode) {
        for (const FrozenVehicleMotion& fvm : v.frozenVehicles) {
            if (!fvm.isLocalPlayer) {
                continue;
            }
            const FrozenVehicleObb localBox = ProjectFrozenVehicleObb(fvm.currChassis, currXf, currProjUnjit);
            if (localBox.hasBox || (localBox.anyCornerInFront && localBox.dist < 1.2f)) {
                outDelta[0] = fvm.deltaWorld[0];
                outDelta[1] = fvm.deltaWorld[1];
                outDelta[2] = fvm.deltaWorld[2];
                return;
            }
            break;
        }
        if (!std::isfinite(tp.focusDistMeters) || tp.focusDistMeters < 0.2f || tp.focusDistMeters >= 499.5f) {
            return;
        }
        const float margin = (std::max)(0.85f, 0.08f * tp.focusDistMeters);
        const FrozenVehicleMotion* best = nullptr;
        float bestUvDist = 1e9f;
        float bestZErr   = 1e9f;
        for (const FrozenVehicleMotion& fvm : v.frozenVehicles) {
            const FrozenVehicleObb box = ProjectFrozenVehicleObb(fvm.currChassis, currXf, currProjUnjit);
            if (!box.hasBox) {
                continue;
            }
            if (tp.focusDistMeters < (box.zMin - margin) || tp.focusDistMeters > (box.zMax + margin)) {
                continue;
            }
            const float uvDist = UvDistToBox(0.5f, 0.5f, box.uvMin, box.uvMax);
            if (uvDist > 0.12f) {
                continue;
            }
            const float zErr = std::fabs(box.planarZ - tp.focusDistMeters);
            if (uvDist < (bestUvDist - 1e-4f) || (std::fabs(uvDist - bestUvDist) <= 1e-4f && zErr < bestZErr)) {
                bestUvDist = uvDist;
                bestZErr   = zErr;
                best       = &fvm;
            }
        }
        if (best != nullptr) {
            outDelta[0] = best->deltaWorld[0];
            outDelta[1] = best->deltaWorld[1];
            outDelta[2] = best->deltaWorld[2];
        }
        return;
    }

    if (!std::isfinite(tp.focusDistMeters) || tp.focusDistMeters < 0.2f || tp.focusDistMeters >= 499.5f) {
        return;
    }
    const float margin = (std::max)(0.75f, 0.08f * tp.focusDistMeters);
    const FrozenVehicleMotion* bestP1 = nullptr;
    float bestP1ZErr = 1e9f;
    const FrozenVehicleMotion* bestP2 = nullptr;
    bool  bestP2Local = false;
    float bestP2ZErr = 1e9f;

    for (const FrozenVehicleMotion& fvm : v.frozenVehicles) {
        const FrozenVehicleObb box = ProjectFrozenVehicleObb(fvm.currChassis, currXf, currProjUnjit);
        if (!box.hasBox) {
            continue;
        }
        const float zErr = std::fabs(box.planarZ - tp.focusDistMeters);
        const float uvDist = UvDistToBox(0.5f, 0.5f, box.uvMin, box.uvMax);
        if (uvDist <= 0.14f &&
            tp.focusDistMeters >= (box.zMin - margin) &&
            tp.focusDistMeters <= (box.zMax + margin)) {
            if (zErr < bestP1ZErr) {
                bestP1ZErr = zErr;
                bestP1     = &fvm;
            }
        }
        if (tp.focusDistMeters >= (box.zMin - 0.50f) &&
            tp.focusDistMeters <= (box.zMax + 0.50f)) {
            if (bestP2 == nullptr ||
                (fvm.isLocalPlayer && !bestP2Local) ||
                (fvm.isLocalPlayer == bestP2Local && zErr < bestP2ZErr)) {
                bestP2Local = fvm.isLocalPlayer;
                bestP2ZErr  = zErr;
                bestP2      = &fvm;
            }
        }
    }
    const FrozenVehicleMotion* chosen = (bestP1 != nullptr) ? bestP1 : bestP2;
    if (chosen != nullptr) {
        outDelta[0] = chosen->deltaWorld[0];
        outDelta[1] = chosen->deltaWorld[1];
        outDelta[2] = chosen->deltaWorld[2];
    }
}

void ComputeReprojConstants(
    const float    currXf[16],
    const double   currCamPos[3],
    const float    prevXf[16],
    const double   prevCamPos[3],
    const float    currViewAtOrigF[16],
    const float    prevViewAtOrigF[16],
    const double   currProjUnjit[4][4],
    const double   prevProjUnjit[4][4],
    const float    currProjF[16],
    bool           isOrtho,
    uint32_t       width,
    uint32_t       height,
    bool           nativeCut,
    bool&          outMathOk,
    bool&          outIsCut,
    bool&          outIsStaticCamera,
    ViewCB&        outViewCb,
    CamMvCB&       outCamCb) noexcept {
    double currWorldRel[4][4] = {
        {currXf[0], currXf[1], currXf[2], 0.0},
        {currXf[4], currXf[5], currXf[6], 0.0},
        {currXf[8], currXf[9], currXf[10], 0.0},
        {0.0,       0.0,       0.0,        1.0},
    };
    double prevRot[4][4] = {
        {prevXf[0], prevXf[1], prevXf[2], 0.0},
        {prevXf[4], prevXf[5], prevXf[6], 0.0},
        {prevXf[8], prevXf[9], prevXf[10], 0.0},
        {0.0,       0.0,       0.0,        1.0},
    };
    double prevCamRel[4][4] = {
        {prevXf[0], prevXf[1], prevXf[2], 0.0},
        {prevXf[4], prevXf[5], prevXf[6], 0.0},
        {prevXf[8], prevXf[9], prevXf[10], 0.0},
        {prevCamPos[0] - currCamPos[0], prevCamPos[1] - currCamPos[1], prevCamPos[2] - currCamPos[2], 1.0},
    };

    double currSkyView[4][4]{}, prevSkyView[4][4]{}, invCurrSkyView[4][4]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            currSkyView[r][c] = static_cast<double>(currViewAtOrigF[r * 4 + c]);
            prevSkyView[r][c] = static_cast<double>(prevViewAtOrigF[r * 4 + c]);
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

    static constexpr double kClipToUvW[4][4] = {
        {0.5,  0.0, 0.0, 0.0},
        {0.0, -0.5, 0.0, 0.0},
        {0.0,  0.0, 0.0, 0.0},
        {0.5,  0.5, 1.0, 0.0},
    };

    outViewCb = ViewCB{};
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
        double vpUnjit[4][4]{}, vpPrev[4][4]{}, vpUnjitUv[4][4]{}, vpPrevUv[4][4]{};
        const auto& currV = skyMathOk ? currSkyView : currViewAtOrigin;
        const auto& prevV = skyMathOk ? prevSkyView : prevViewAtOrigin;
        MulMat4d(currV, currProjUnjit, vpUnjit);
        MulMat4d(prevV, prevProjUnjit, vpPrev);
        MulMat4d(vpUnjit, kClipToUvW, vpUnjitUv);
        MulMat4d(vpPrev, kClipToUvW, vpPrevUv);
        float currVf[4][4]{};
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                currVf[r][c] = skyMathOk ? currViewAtOrigF[r * 4 + c] : static_cast<float>(currViewAtOrigin[r][c]);
            }
        }
        for (int col = 0; col < 4; ++col) {
            const float p0 = currProjF[0 + col];
            const float p1 = currProjF[4 + col];
            const float p2 = currProjF[8 + col];
            const float p3 = currProjF[12 + col];
            for (int row = 0; row < 4; ++row) {
                const float s01  = (currVf[row][1] * p1) + (currVf[row][0] * p0);
                const float s012 = s01 + (currVf[row][2] * p2);
                outViewCb.currCrViewProjJit[col][row] = s012 + (currVf[row][3] * p3);
            }
        }
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                outViewCb.currCrViewProjUnjit[r][c] = static_cast<float>(vpUnjitUv[r][c]);
                outViewCb.prevCrViewProjUnjit[r][c] = static_cast<float>(vpPrevUv[r][c]);
            }
        }
        outViewCb.currCamPos[0] = static_cast<float>(currCamPos[0]);
        outViewCb.currCamPos[1] = static_cast<float>(currCamPos[1]);
        outViewCb.currCamPos[2] = static_cast<float>(currCamPos[2]);
        outViewCb.currCamPos[3] = 0.0f;
        outViewCb.prevCamPos[0] = static_cast<float>(prevCamPos[0]);
        outViewCb.prevCamPos[1] = static_cast<float>(prevCamPos[1]);
        outViewCb.prevCamPos[2] = static_cast<float>(prevCamPos[2]);
        outViewCb.prevCamPos[3] = 0.0f;
    }

    outMathOk         = mathOk;
    outIsCut          = nativeCut || !mathOk;
    outIsStaticCamera = (!outIsCut && maxIdentityDev < 1e-6);

    outCamCb = CamMvCB{};
    outCamCb.rcpFrame[0]  = 1.0f / static_cast<float>(width);
    outCamCb.rcpFrame[1]  = 1.0f / static_cast<float>(height);
    if (mathOk) {
        const double uvToNdc[4][4] = {
            { 2.0,  0.0, 0.0, 0.0},
            { 0.0, -2.0, 0.0, 0.0},
            { 0.0,  0.0, 1.0, 0.0},
            {-1.0,  1.0, 0.0, 1.0},
        };
        double t0[4][4]{}, mUv[4][4]{};
        MulMat4d(uvToNdc, currToPrev, t0);
        MulMat4d(t0, kClipToUvW, mUv);
        for (int c = 0; c < 3; ++c) {
            outCamCb.reprojX[c] = static_cast<float>(mUv[0][c]);
            outCamCb.reprojY[c] = static_cast<float>(mUv[1][c]);
            outCamCb.reprojZ[c] = static_cast<float>(mUv[2][c]);
            outCamCb.reprojW[c] = static_cast<float>(mUv[3][c]);
        }
        if (skyMathOk) {
            MulMat4d(uvToNdc, currSkyToPrev, t0);
            MulMat4d(t0, kClipToUvW, mUv);
            for (int c = 0; c < 3; ++c) {
                outCamCb.reprojSkyX[c] = static_cast<float>(mUv[0][c]);
                outCamCb.reprojSkyY[c] = static_cast<float>(mUv[1][c]);
                outCamCb.reprojSkyZ[c] = static_cast<float>(mUv[2][c]);
                outCamCb.reprojSkyW[c] = static_cast<float>(mUv[3][c]);
            }
        } else {
            for (int c = 0; c < 3; ++c) {
                outCamCb.reprojSkyX[c] = outCamCb.reprojX[c];
                outCamCb.reprojSkyY[c] = outCamCb.reprojY[c];
                outCamCb.reprojSkyZ[c] = outCamCb.reprojZ[c];
                outCamCb.reprojSkyW[c] = outCamCb.reprojW[c];
            }
        }
    } else {
        outCamCb.reprojX[0]    = 1.0f;
        outCamCb.reprojY[1]    = 1.0f;
        outCamCb.reprojW[2]    = 1.0f;
        outCamCb.reprojSkyX[0] = 1.0f;
        outCamCb.reprojSkyY[1] = 1.0f;
        outCamCb.reprojSkyW[2] = 1.0f;
    }
}

bool CameraMatchesFrozenSnapshot(
    const PerViewResources& v,
    const float             currXf[16],
    const double            currProjUnjit[4][4]) noexcept {
    if (!v.hasFrozenSnapshot) {
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(currXf[12 + i] - v.frozenCurrXf[12 + i]) >= 1e-3f) {
            return false;
        }
    }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (std::fabs(currXf[r * 4 + c] - v.frozenCurrXf[r * 4 + c]) >= 1e-4f) {
                return false;
            }
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (std::fabs(currProjUnjit[r][c] - static_cast<double>(v.frozenCurrProjUnjit[r * 4 + c])) >= 1e-4) {
                return false;
            }
        }
    }
    return true;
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

    // Use render-thread gameDeltaTime so pause transitions stay synchronized with matrices/draws.
    const bool simPaused = !std::isfinite(in.dt) || in.dt <= 1e-6f;
    const LocalPlayerVehInfo localVeh =
        (!simPaused && in.viewIdx == 0u) ? ReadLocalPlayerVehicleInfoSeh() : LocalPlayerVehInfo{};
    PausedMotionTrackParams trackParams{};
    if (simPaused && in.viewIdx == 0u) {
        AcquireSRWLockShared(&g_pausedTrackLock);
        trackParams = g_pausedTrackParams;
        ReleaseSRWLockShared(&g_pausedTrackLock);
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

    bool    mathOk         = false;
    bool    isCut          = true;
    bool    isStaticCamera = false;
    ViewCB  viewCb{};
    CamMvCB camCb{};
    ComputeReprojConstants(
        in.currXf, currCamPos,
        in.prevXf, prevCamPos,
        in.currViewAtOrig, in.prevViewAtOrig,
        currProjUnjit, prevProjUnjit,
        in.currProjF, isOrtho, in.width, in.height, (in.nativeCut != 0u),
        mathOk, isCut, isStaticCamera, viewCb, camCb);

    const bool needReactive = IsReactiveMaskNeeded();
    const bool needMb       = (g_consumerMask.load(std::memory_order_acquire) &
                               static_cast<uint32_t>(MvConsumer::MotionBlurV2)) != 0u;
    const MvGpuPassHook passHook = g_gpuPassHook.load(std::memory_order_acquire);
    const StageBTagDebugHook tagHook = g_stageBTagDebugHook.load(std::memory_order_acquire);

    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[in.viewIdx];
    ReleaseDebugSrvs(v.debugSrvs);
    v.debugSrvs = in.dbgSrvs;
    const bool allowPingPong = (in.viewIdx == 0u);
    if (!EnsureShadersReady(dev) ||
        !EnsurePerViewTargets(v, dev, in.width, in.height, needReactive, allowPingPong)) {
        ReleaseDebugSrvs(v.debugSrvs);
        ReleaseSRWLockExclusive(&g_gpuLock);
        SafeRelease(dev);
        return;
    }

    const uint32_t writeSlot = (allowPingPong && v.hasFrozenLiveMv &&
                                v.frozenMvWidth == in.width && v.frozenMvHeight == in.height)
        ? (v.frozenLiveMvSlot ^ 1u)
        : 0u;
    ID3D11RenderTargetView* const writeMvRtv = v.mvRtv[writeSlot];
    ID3D11ShaderResourceView* const writeMvSrv = v.mvSrv[writeSlot];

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
    v.lastIsStaticCamera    = isStaticCamera;
    const bool suppressReactive = (simPaused && isStaticCamera);
    if (!suppressReactive) {
        v.pausedReactiveCleared = false;
    }
    v.lastPausedStaticSuppressReactive = suppressReactive;

    if (v.lastDepthSrv != in.depthSrv) {
        SafeRelease(v.lastDepthSrv);
        v.lastDepthSrv = in.depthSrv;
        if (v.lastDepthSrv != nullptr) {
            v.lastDepthSrv->AddRef();
        }
    }
    if (v.lastLinearDepthSrv != in.linearDepthSrv) {
        SafeRelease(v.lastLinearDepthSrv);
        v.lastLinearDepthSrv = in.linearDepthSrv;
        if (v.lastLinearDepthSrv != nullptr) {
            v.lastLinearDepthSrv->AddRef();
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
    saved.Save(in.d3dCtx);
    ID3D11DepthStencilView* const roDsv = (saved.dsv != nullptr) ? EnsureReadOnlyDsv(v, dev, saved.dsv) : nullptr;

    bool depthSrvBoundOnPs0 = false;
    if (passHook != nullptr) {
        passHook(in.d3dCtx, 0u, true);
    }
    if (isCut || isStaticCamera) {
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        in.d3dCtx->ClearRenderTargetView(writeMvRtv, zero);
    } else {
        UpdateDynamicConstantBuffer(in.d3dCtx, g_shaders->cbCamMv, camCb);
        DrawFullscreenPsPass(
            in.d3dCtx, &writeMvRtv, 1u, in.width, in.height,
            g_shaders->psCamMv, g_shaders->cbCamMv, &in.depthSrv, 1u,
            nullptr, g_shaders->bsOpaque, g_shaders->vsCamMv);
        depthSrvBoundOnPs0 = true;
    }
    if (passHook != nullptr) {
        passHook(in.d3dCtx, 0u, false);
    }

    ID3D11DepthStencilView* stageBDsv = nullptr;
    bool hasDepthShell = false;
    if (!isCut && mathOk && saved.dsv != nullptr) {
        if (passHook != nullptr) {
            passHook(in.d3dCtx, 1u, true);
        }
        hasDepthShell = (roDsv != nullptr && in.depthSrv != nullptr);
        if (!hasDepthShell && depthSrvBoundOnPs0) {
            ID3D11ShaderResourceView* nullPsSrv = nullptr;
            in.d3dCtx->PSSetShaderResources(0u, 1u, &nullPsSrv);
            depthSrvBoundOnPs0 = false;
        }
        stageBDsv = hasDepthShell ? roDsv : saved.dsv;
        StageBTagDebugTargets tagDbg{};
        if (tagHook != nullptr) {
            tagDbg = tagHook(dev, in.width, in.height);
        }
        const bool useTagDbg = tagDbg.active && tagDbg.tagRtv != nullptr &&
                               tagDbg.psOpaque != nullptr && tagDbg.psShell != nullptr;
        ID3D11RenderTargetView* rtvs[2] = { writeMvRtv, useTagDbg ? tagDbg.tagRtv : nullptr };
        const UINT rtvCount = useTagDbg ? 2u : 1u;
        in.d3dCtx->OMSetRenderTargets(rtvCount, rtvs, stageBDsv);
        if (hasDepthShell && !depthSrvBoundOnPs0) {
            in.d3dCtx->PSSetShaderResources(0u, 1u, &in.depthSrv);
            depthSrvBoundOnPs0 = true;
        }
        if (isStaticCamera) {
            SetupStaticStageBViewport(in.d3dCtx, in.width, in.height);
        }

        const bool recordFrozen = (!simPaused && in.viewIdx == 0u);
        RenderStageBForView(
            dev, in.d3dCtx, v, drawViewOut,
            currCamPos, prevCamPos, viewCb,
            currWindT, prevWindT,
            tagDbg,
            hasDepthShell,
            recordFrozen,
            recordFrozen ? &localVeh : nullptr,
            false);

        SafeRelease(tagDbg.tagRtv);
        SafeRelease(tagDbg.psOpaque);
        SafeRelease(tagDbg.psShell);

        if (passHook != nullptr) {
            passHook(in.d3dCtx, 1u, false);
        }
    }

    // Publish live MV slot and manage frozen pre-pause Motion Blur velocity snapshot.
    v.activeMvSlot = writeSlot;
    bool notifyPausedTrackDirty = false;
    if (!simPaused) {
        v.activeMotionBlurMvSrv   = writeMvSrv;
        v.lastPausedMbActive      = false;
        v.lastPausedMbCameraMoved = false;
        v.hasLastPausedTrackDelta = false;
        if (in.viewIdx == 0u) {
            if (!isCut && mathOk) {
                v.frozenLiveMvSlot = writeSlot;
                v.hasFrozenLiveMv  = true;
                v.frozenMvWidth    = in.width;
                v.frozenMvHeight   = in.height;
                v.hasFrozenSnapshot = true;
                std::memcpy(v.frozenPrevCamPos, prevCamPos, sizeof(prevCamPos));
                v.frozenCamDeltaWorld[0] = currCamPos[0] - prevCamPos[0];
                v.frozenCamDeltaWorld[1] = currCamPos[1] - prevCamPos[1];
                v.frozenCamDeltaWorld[2] = currCamPos[2] - prevCamPos[2];
                std::memcpy(v.frozenCurrXf, in.currXf, sizeof(in.currXf));
                std::memcpy(v.frozenPrevXf, in.prevXf, sizeof(in.prevXf));
                std::memcpy(v.frozenCurrViewAtOrig, in.currViewAtOrig, sizeof(in.currViewAtOrig));
                std::memcpy(v.frozenPrevViewAtOrig, in.prevViewAtOrig, sizeof(in.prevViewAtOrig));
                for (int r = 0; r < 4; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        v.frozenCurrProjUnjit[r * 4 + c] = static_cast<float>(currProjUnjit[r][c]);
                        v.frozenPrevProjUnjit[r * 4 + c] = static_cast<float>(prevProjUnjit[r][c]);
                    }
                }
            } else if (isCut) {
                v.hasFrozenLiveMv      = false;
                v.hasFrozenSnapshot    = false;
                v.hasFrozenPlayerDelta = false;
                v.frozenMbTransforms.clear();
                v.frozenVehicles.clear();
            }
        }
    } else {
        v.activeMotionBlurMvSrv   = nullptr;
        v.lastPausedMbActive      = false;
        v.lastPausedMbCameraMoved = false;
        if (in.viewIdx == 0u && v.hasFrozenSnapshot && needMb && mathOk) {
            const bool isPhotoModeTrack    = (trackParams.mode != PausedMotionTrackMode::GameplayDefault);
            const bool cameraMatchesFrozen = CameraMatchesFrozenSnapshot(v, in.currXf, currProjUnjit);
            if (!isPhotoModeTrack && cameraMatchesFrozen && v.hasFrozenLiveMv &&
                v.frozenMvWidth == in.width && v.frozenMvHeight == in.height &&
                v.mvSrv[v.frozenLiveMvSlot] != nullptr) {
                v.activeMotionBlurMvSrv   = v.mvSrv[v.frozenLiveMvSlot];
                v.lastPausedMbActive      = true;
                v.lastPausedMbCameraMoved = false;
            } else if (EnsurePausedMbTarget(v, dev, in.width, in.height)) {
                float  mbPrevXf[16]{};
                float  mbPrevViewAtOrig[16]{};
                double mbPrevProjUnjit[4][4]{};
                double mbPrevCamPos[3]{};
                if (!isPhotoModeTrack && cameraMatchesFrozen) {
                    std::memcpy(mbPrevXf, v.frozenPrevXf, sizeof(mbPrevXf));
                    std::memcpy(mbPrevViewAtOrig, v.frozenPrevViewAtOrig, sizeof(mbPrevViewAtOrig));
                    std::memcpy(mbPrevCamPos, v.frozenPrevCamPos, sizeof(mbPrevCamPos));
                    for (int r = 0; r < 4; ++r) {
                        for (int c = 0; c < 4; ++c) {
                            mbPrevProjUnjit[r][c] = static_cast<double>(v.frozenPrevProjUnjit[r * 4 + c]);
                        }
                    }
                } else {
                    double trackDelta[3]{};
                    if (isPhotoModeTrack) {
                        ResolvePhotoModeTrackDelta(v, trackParams, in.currXf, currProjUnjit, trackDelta);
                        if (!v.hasLastPausedTrackDelta ||
                            std::fabs(trackDelta[0] - v.lastPausedTrackDelta[0]) > 1e-5 ||
                            std::fabs(trackDelta[1] - v.lastPausedTrackDelta[1]) > 1e-5 ||
                            std::fabs(trackDelta[2] - v.lastPausedTrackDelta[2]) > 1e-5) {
                            v.lastPausedTrackDelta[0] = trackDelta[0];
                            v.lastPausedTrackDelta[1] = trackDelta[1];
                            v.lastPausedTrackDelta[2] = trackDelta[2];
                            v.hasLastPausedTrackDelta = true;
                            notifyPausedTrackDirty    = true;
                        }
                    } else {
                        const double* srcDelta = v.hasFrozenPlayerDelta
                            ? v.frozenPlayerDeltaWorld
                            : v.frozenCamDeltaWorld;
                        trackDelta[0] = srcDelta[0];
                        trackDelta[1] = srcDelta[1];
                        trackDelta[2] = srcDelta[2];
                    }
                    // Translation-only virtual camera matching current orientation.
                    mbPrevCamPos[0] = currCamPos[0] - trackDelta[0];
                    mbPrevCamPos[1] = currCamPos[1] - trackDelta[1];
                    mbPrevCamPos[2] = currCamPos[2] - trackDelta[2];
                    std::memcpy(mbPrevXf, in.currXf, sizeof(mbPrevXf));
                    mbPrevXf[12] = static_cast<float>(mbPrevCamPos[0]);
                    mbPrevXf[13] = static_cast<float>(mbPrevCamPos[1]);
                    mbPrevXf[14] = static_cast<float>(mbPrevCamPos[2]);
                    std::memcpy(mbPrevViewAtOrig, in.currViewAtOrig, sizeof(mbPrevViewAtOrig));
                    std::memcpy(mbPrevProjUnjit, currProjUnjit, sizeof(mbPrevProjUnjit));
                }

                bool    mbMathOk = false;
                bool    mbIsCut  = true;
                bool    mbStatic = false;
                ViewCB  mbViewCb{};
                CamMvCB mbCamCb{};
                ComputeReprojConstants(
                    in.currXf, currCamPos,
                    mbPrevXf, mbPrevCamPos,
                    in.currViewAtOrig, mbPrevViewAtOrig,
                    currProjUnjit, mbPrevProjUnjit,
                    in.currProjF, isOrtho, in.width, in.height, false,
                    mbMathOk, mbIsCut, mbStatic, mbViewCb, mbCamCb);

                if (mbMathOk && !mbIsCut) {
                    if (mbStatic) {
                        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                        in.d3dCtx->ClearRenderTargetView(v.pausedMbRtv, zero);
                    } else {
                        UpdateDynamicConstantBuffer(in.d3dCtx, g_shaders->cbCamMv, mbCamCb);
                        DrawFullscreenPsPass(
                            in.d3dCtx, &v.pausedMbRtv, 1u, in.width, in.height,
                            g_shaders->psCamMv, g_shaders->cbCamMv, &in.depthSrv, 1u,
                            nullptr, g_shaders->bsOpaque, g_shaders->vsCamMv);
                        depthSrvBoundOnPs0 = true;
                    }

                    if (stageBDsv != nullptr && !v.frozenMbTransforms.empty()) {
                        in.d3dCtx->OMSetRenderTargets(1u, &v.pausedMbRtv, stageBDsv);
                        if (hasDepthShell && !depthSrvBoundOnPs0) {
                            in.d3dCtx->PSSetShaderResources(0u, 1u, &in.depthSrv);
                            depthSrvBoundOnPs0 = true;
                        }
                        if (mbStatic) {
                            SetupStaticStageBViewport(in.d3dCtx, in.width, in.height);
                        }
                        StageBTagDebugTargets noTagDbg{};
                        RenderStageBForView(
                            dev, in.d3dCtx, v, drawViewOut,
                            currCamPos, mbPrevCamPos, mbViewCb,
                            currWindT, prevWindT,
                            noTagDbg,
                            hasDepthShell,
                            false,
                            nullptr,
                            true);
                    }

                    v.activeMotionBlurMvSrv   = v.pausedMbSrv;
                    v.lastPausedMbActive      = true;
                    v.lastPausedMbCameraMoved = isPhotoModeTrack || !cameraMatchesFrozen;
                }
            }
        }
    }

    if (depthSrvBoundOnPs0) {
        ID3D11ShaderResourceView* nullPsSrv = nullptr;
        in.d3dCtx->PSSetShaderResources(0u, 1u, &nullPsSrv);
    }

    saved.Restore(in.d3dCtx);
    v.valid = true;
    ReleaseSRWLockExclusive(&g_gpuLock);
    SafeRelease(dev);
    if (notifyPausedTrackDirty) {
        ru::state::NotifyPausedSceneDirty();
    }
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
    if (!IsReactiveMaskNeeded()) {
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
        if (v.lastPausedStaticSuppressReactive) {
            if (!v.pausedReactiveCleared && v.reactiveRtv != nullptr) {
                const FLOAT zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                d3dCtx->ClearRenderTargetView(v.reactiveRtv, zero);
                v.pausedReactiveCleared = true;
            }
            v.stage21SkippedEmpty = false;
            v.stage21Taken        = false;
            v.stage22PostTmValid  = false;
            ReleaseSRWLockExclusive(&g_gpuLock);
            return;
        }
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
                (g_shaders->psReactiveDiffAndSnap[v.reactiveHalfRes ? 1u : 0u] != nullptr);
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
                saved.Save(d3dCtx);

                if (doClear) {
                    const FLOAT zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    d3dCtx->ClearRenderTargetView(v.reactiveRtv, zero);
                } else {
                    DrawReactiveFullscreenPs(d3dCtx, v, v.preTmSrv, postHdrSrv, false, wantPostTmSnap);
                    v.stage22PostTmValid = wantPostTmSnap;
                }
                StampOpaqueEmittersIntoReactiveBody(d3dCtx, v, emitterLists);

                saved.Restore(d3dCtx);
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
    if (!IsReactiveMaskNeeded()) {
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

    ID3D11ShaderResourceView* srcSrv = nullptr;
    ReadReactiveHdrSrvSeh(viewAddr, activeIdx, srcSrv);

    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[viewIdx];
    if (v.valid) {
        if (v.lastPausedStaticSuppressReactive) {
            v.stage22PostTmValid = false;
            v.stage24Taken       = false;
            v.stage24PreSrv      = nullptr;
            ReleaseSRWLockExclusive(&g_gpuLock);
            return;
        }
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
    if (!IsReactiveMaskNeeded()) {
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
    if (v.valid && !v.lastPausedStaticSuppressReactive && v.stage24Taken && v.stage24PreSrv != nullptr) {
        DispatchReactivePass(d3dCtx, v, v.stage24PreSrv, postHdrSrv, true, false);
    }
    v.stage24Taken  = false;
    v.stage24PreSrv = nullptr;
    ReleaseSRWLockExclusive(&g_gpuLock);
}

bool ReadPreMainTransparentInputsSeh(
    uintptr_t             viewAddr,
    uintptr_t             ctxAddr,
    uint32_t&             outViewIdx,
    uint32_t&             outActiveIdx,
    ID3D11DeviceContext*& outCtx) noexcept {
    __try {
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
    if (!IsReactiveMaskNeeded() || worldRenderer == nullptr || view == nullptr || renderCtx == nullptr) {
        return;
    }
    const uintptr_t viewAddr = reinterpret_cast<uintptr_t>(view);
    uint32_t viewIdx   = 0u;
    uint32_t activeIdx = 0u;
    ID3D11DeviceContext* d3dCtx = nullptr;
    if (!ReadPreMainTransparentInputsSeh(viewAddr, reinterpret_cast<uintptr_t>(renderCtx), viewIdx, activeIdx, d3dCtx)) {
        return;
    }

    const uintptr_t drawViewOut = reinterpret_cast<uintptr_t>(drawViewOutput);
    const uint32_t mainBlocks = (drawViewOut != 0u) ? CountDispatchListBlocksSeh(drawViewOut, kOffDrawViewOutMainTranspDispatch) : 1u;
    const uint32_t halfBlocks = (drawViewOut != 0u) ? CountDispatchListBlocksSeh(drawViewOut, kOffDrawViewOutHalfResDispatch) : 0u;
    const bool hasStage21Work = (mainBlocks != 0u) || (halfBlocks != 0u);

    ID3D11ShaderResourceView* srcSrv = nullptr;
    if (hasStage21Work && !ReadReactiveHdrSrvSeh(viewAddr, activeIdx, srcSrv)) {
        srcSrv = nullptr;
    }

    AcquireSRWLockExclusive(&g_gpuLock);
    PerViewResources& v = g_viewPool->views[viewIdx];
    if (v.valid) {
        if (v.lastPausedStaticSuppressReactive) {
            if (!v.pausedReactiveCleared && v.reactiveRtv != nullptr) {
                const FLOAT zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                d3dCtx->ClearRenderTargetView(v.reactiveRtv, zero);
                v.pausedReactiveCleared = true;
            }
            v.stage21Taken        = false;
            v.stage21SkippedEmpty = false;
        } else if (!hasStage21Work) {
            v.stage21Taken        = false;
            v.stage21SkippedEmpty = true;
        } else if (srcSrv != nullptr) {
            v.stage21Taken        = DispatchReactiveSnapshot(d3dCtx, v, srcSrv);
            v.stage21SkippedEmpty = false;
        }
    }
    ReleaseSRWLockExclusive(&g_gpuLock);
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

void OnCleanExitMotionVectors() noexcept {
    g_shuttingDown.store(true, std::memory_order_release);
    ReleaseInactiveResources();
}

void SetStageBTagDebugHook(StageBTagDebugHook hook) noexcept {
    g_stageBTagDebugHook.store(hook, std::memory_order_release);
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
        out.mvSrv               = v.mvSrv[v.activeMvSlot];
        out.motionBlurMvSrv     = v.activeMotionBlurMvSrv;
        out.linearDepthSrv      = v.lastLinearDepthSrv;
        out.rawDepthSrv         = v.lastDepthSrv;
        out.reactiveSrv         = v.reactiveSrv;
        out.width               = v.width;
        out.height              = v.height;
        out.historyReset        = v.historyReset;
        out.isStaticCamera      = v.lastIsStaticCamera;
        out.pausedMbActive      = v.lastPausedMbActive;
        out.pausedMbCameraMoved = v.lastPausedMbCameraMoved;
        out.valid               = (out.mvSrv != nullptr);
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

void SetPausedMotionTrackParams(const PausedMotionTrackParams& params) noexcept {
    AcquireSRWLockExclusive(&g_pausedTrackLock);
    g_pausedTrackParams = params;
    ReleaseSRWLockExclusive(&g_pausedTrackLock);
}

void NotifyMvGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    const MvGpuPassHook hook = g_gpuPassHook.load(std::memory_order_acquire);
    if (hook != nullptr) {
        hook(d3dCtx, passKind, begin);
    }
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
