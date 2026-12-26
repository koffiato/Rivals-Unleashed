// SPDX-License-Identifier: MIT
#pragma once

#include "display/MotionVectors.h"
#include "display/D3d11Helpers.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/Singletons.h"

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

namespace ru::display::mv_detail {

using ru::mem::SafeRelease;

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
constexpr uintptr_t kGlobalLocalPlayerVehiclePtr    = ru::frostbite::kGlobalLocalPlayerVehicle;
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
    float    diffGain        = 4.0f;
    float    diffThreshold   = 0.02f;
    float    maxClamp        = 1.0f;
    uint32_t isHalfRes       = 0u;
    uint32_t reactiveDims[2]{};
};
static_assert(sizeof(ReactiveCB) == 32, "ReactiveCB size mismatch");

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

inline DXGI_FORMAT MapVertexElementFormatToDxgi(uint8_t fmt) noexcept {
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

inline bool IsFloatOrUnormDxgiFormat(DXGI_FORMAT fmt, float& outUnormScale) noexcept {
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

inline D3D11_PRIMITIVE_TOPOLOGY MapPrimitiveTypeToTopology(uint8_t primType) noexcept {
    switch (primType) {
    case 0:  return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
    case 1:  return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
    case 2:  return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case 5:  return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    default: return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}

inline UINT ComputeIndexCountFromPrimitives(uint8_t primType, uint32_t primCount) noexcept {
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

inline void MakeCameraRelative4x4(const float world[16], const double camPos[3], float outCr[4][4]) noexcept {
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

inline bool Matrices4x4LinearNearlyEqual(const float a[16], const float b[16]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (std::fabs(a[r * 4 + c] - b[r * 4 + c]) > kTransformEpsilon) {
                return false;
            }
        }
    }
    return true;
}

inline void MakeCameraRelative3x4(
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

inline bool MatricesNearlyEqual(const float* a, const float* b, size_t floatCount) noexcept {
    for (size_t i = 0u; i < floatCount; ++i) {
        if (std::fabs(a[i] - b[i]) > kTransformEpsilon) {
            return false;
        }
    }
    return true;
}

inline uint64_t HashCombine64(uint64_t h, uint64_t v) noexcept {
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

    ID3D11Texture2D*           reactiveTex     = nullptr;
    ID3D11RenderTargetView*    reactiveRtv     = nullptr;
    ID3D11ShaderResourceView*  reactiveSrv     = nullptr;
    ID3D11UnorderedAccessView* reactiveUav     = nullptr;
    uint32_t                   reactiveWidth   = 0u;
    uint32_t                   reactiveHeight  = 0u;
    bool                       reactiveHalfRes = false;

    ID3D11Texture2D*           preTmTex        = nullptr;
    ID3D11RenderTargetView*    preTmRtv        = nullptr;
    ID3D11ShaderResourceView*  preTmSrv        = nullptr;
    ID3D11UnorderedAccessView* preTmUav        = nullptr;

    ID3D11Texture2D*           preTm2Tex       = nullptr;
    ID3D11RenderTargetView*    preTm2Rtv       = nullptr;
    ID3D11ShaderResourceView*  preTm2Srv       = nullptr;
    ID3D11UnorderedAccessView* preTm2Uav       = nullptr;

    ID3D11DepthStencilView*    roDepthDsv      = nullptr;
    ID3D11Resource*            roDepthSrcRes   = nullptr;
    DXGI_FORMAT                roDepthFmt      = DXGI_FORMAT_UNKNOWN;
    D3D11_DSV_DIMENSION        roDepthDim      = D3D11_DSV_DIMENSION_UNKNOWN;

    bool                       stage21Taken            = false;
    bool                       stage21SkippedEmpty     = false;
    bool                       stage22PostTmValid      = false;
    bool                       currFrameDofPassthrough = false;
    bool                       lastDofPassthrough      = false;
    bool                       stage24Taken            = false;
    ID3D11ShaderResourceView*  stage24PreSrv           = nullptr;
    bool                       stage24DeferredValid    = false;
    bool                       stage24DeferredHalfRes  = false;
    ID3D11ShaderResourceView*  stage24DeferredPreSrv   = nullptr;
    ID3D11ShaderResourceView*  stage24DeferredHdrSrv   = nullptr;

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
    bool                      compiled                = false;
    bool                      typedR8UavLoadSupported = false;
    ID3D11Device*             dev                     = nullptr;

    ID3D11VertexShader*       vsFullscreen              = nullptr;
    ID3D11VertexShader*       vsCamMv                   = nullptr;
    ID3D11PixelShader*        psCamMv                   = nullptr;
    ID3D11PixelShader*        psReactiveSnap[2]{};
    ID3D11PixelShader*        psReactiveDiff[2]{};
    ID3D11PixelShader*        psReactiveDiffAndSnap[2]{};
    ID3D11PixelShader*        psReactiveAccum[2]{};
    ID3D11ComputeShader*      csReactiveSnap[2]{};
    ID3D11ComputeShader*      csReactiveDiff[2]{};
    ID3D11ComputeShader*      csReactiveDiffAndSnap[2]{};
    ID3D11ComputeShader*      csReactiveAccum[2]{};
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
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

// Shared fault site and lifecycle/control globals (defined in MotionVectors.cpp).
extern ru::seh::FaultSite               g_mvMemFault;
extern std::atomic<bool>                g_installed;
extern std::atomic<bool>                g_shuttingDown;
extern ru::hooks::StripedCallCounter    g_activeHookCalls;
extern std::atomic<uint32_t>            g_consumerMask;
extern std::atomic<bool>                g_debugSrvsCaptureActive;
extern std::atomic<StageBTagDebugHook>  g_stageBTagDebugHook;
extern std::atomic<MvGpuPassHook>       g_gpuPassHook;
extern SRWLOCK                          g_pausedTrackLock;
extern PausedMotionTrackParams          g_pausedTrackParams;

// Shared GPU/registry globals (defined in MotionVectorsGpu.cpp).
extern PrimEntityTable                      g_primTable;
extern ru::NoDestruct<DynamicPtrTable>      g_dynPtrTable;
extern ru::NoDestruct<DrawCaptureRegistry>  g_drawRegistry;
extern SRWLOCK                              g_gpuLock;
extern ru::NoDestruct<ViewResourcePool>     g_viewPool;
extern ru::NoDestruct<ShaderAssets>         g_shaders;
extern std::atomic<bool>                    g_precompileStarted;

// Shared capture-tracking globals (defined in MotionVectorsCapture.cpp).
extern std::atomic<uint64_t>            g_drawEpoch;
extern std::atomic<uint32_t>            g_openEmitterListCount;
extern std::atomic<float>               g_vegWindTime;

// Active-state predicates (defined in MotionVectorsGpu.cpp).
bool IsMotionVectorsActive() noexcept;
bool IsReactiveMaskNeeded() noexcept;

// Cross-TU types shared between MotionVectorsGpu.cpp and MotionVectors.cpp.
struct LocalPlayerVehInfo {
    uint64_t entityPtr = 0u;
    uint64_t compPtr   = 0u;
    bool     hasPos    = false;
    float    pos[3]{};
};

using SavedD3dState = SavedGraphicsState<2u, 2u, 1u, 1u, 2u, 2u, 1u, true, true, true>;

// Cross-TU functions defined in MotionVectorsGpu.cpp.
void ReleaseCapturedDrawResources(CapturedDraw& draw) noexcept;
void ReleaseCapturedEmitterDrawResources(CapturedEmitterDraw& draw) noexcept;
void ReleaseDebugSrvs(DebugBufferSrvs& s) noexcept;
void ClearPrevTransformMap(std::unordered_map<uint64_t, PrevTransformEntry>& m) noexcept;
void EraseStalePrevTransforms(std::unordered_map<uint64_t, PrevTransformEntry>& m, uint32_t curF) noexcept;
void ReleaseInactiveResources() noexcept;
void StartAsyncShaderPrecompile() noexcept;
bool EnsureShadersReady(ID3D11Device* dev) noexcept;
bool EnsurePerViewTargets(PerViewResources& v, ID3D11Device* dev, uint32_t width, uint32_t height, bool needReactiveTex, bool allowPingPong) noexcept;
bool EnsurePausedMbTarget(PerViewResources& v, ID3D11Device* dev, uint32_t width, uint32_t height) noexcept;
bool EnsurePreTm2Target(PerViewResources& v) noexcept;
ID3D11DepthStencilView* EnsureReadOnlyDsv(PerViewResources& v, ID3D11Device* dev, ID3D11DepthStencilView* srcDsv) noexcept;
bool CaptureMeshDrawParams(uintptr_t paramsAddr, DrawTier tier, const ActiveProcAnim* procAnim, CapturedDraw& outDraw) noexcept;
void EnqueueCapturedDraw(uintptr_t drawListAddr, CapturedDraw&& draw) noexcept;
void RenderStageBForView(ID3D11Device* dev, ID3D11DeviceContext* ctx, PerViewResources& v, uintptr_t drawViewOutputAddr, const double currCamPos[3], const double prevCamPos[3], const ViewCB& viewCb, float currWindTime, float prevWindTime, const StageBTagDebugTargets& tagDbg, bool hasDepthShell, bool recordFrozenMb = false, const LocalPlayerVehInfo* localVeh = nullptr, bool frozenMbReadOnly = false) noexcept;
void DrawFullscreenPsPass(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* const* rtvs, UINT rtvCount, uint32_t width, uint32_t height, ID3D11PixelShader* ps, ID3D11Buffer* cb, ID3D11ShaderResourceView* const* srvs, UINT srvCount, ID3D11SamplerState* samp, ID3D11BlendState* bs, ID3D11VertexShader* vsOverride = nullptr) noexcept;
void SetupStaticStageBViewport(ID3D11DeviceContext* ctx, uint32_t width, uint32_t height) noexcept;
bool ReadReactiveHdrSrvSeh(uintptr_t viewAddr, uint32_t activeHdrIdx, ID3D11ShaderResourceView*& outSrcSrv) noexcept;
bool DispatchReactiveSnapshot(ID3D11DeviceContext* d3dCtx, PerViewResources& v, ID3D11ShaderResourceView* hdrSrv) noexcept;
void DrawReactiveFullscreenPs(ID3D11DeviceContext* d3dCtx, PerViewResources& v, ID3D11ShaderResourceView* preTmSrv, ID3D11ShaderResourceView* postSrv, bool isAccum, bool writePostTmSnap) noexcept;
void DispatchReactivePass(ID3D11DeviceContext* d3dCtx, PerViewResources& v, ID3D11ShaderResourceView* preTmSrv, ID3D11ShaderResourceView* postSrv, bool isAccum, bool writePostTmSnap) noexcept;
void CollectEmitterDrawLists(const PerViewResources& v, std::vector<std::shared_ptr<FinishedDrawListData>>& outLists) noexcept;
void StampOpaqueEmittersIntoReactiveBody(ID3D11DeviceContext* d3dCtx, PerViewResources& v, const std::vector<std::shared_ptr<FinishedDrawListData>>& emitterLists) noexcept;

// Cross-TU functions defined in MotionVectorsCapture.cpp.
ThreadCaptureState* GetThreadCaptureState(bool createIfMissing) noexcept;
void SyncSmaaConsumerFromWorldRenderer(uintptr_t wrAddr) noexcept;
bool AddMotionVectorsCaptureHooks(ru::hooks::HookTransaction& tx) noexcept;

} // namespace ru::display::mv_detail
