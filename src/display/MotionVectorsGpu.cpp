// SPDX-License-Identifier: MIT
#include "display/MotionVectorsInternal.h"
#include "display/MotionVectorsShaders.h"

namespace ru::display::mv_detail {

PrimEntityTable                      g_primTable{};
ru::NoDestruct<DynamicPtrTable>      g_dynPtrTable{};
ru::NoDestruct<DrawCaptureRegistry>  g_drawRegistry{};
SRWLOCK                              g_gpuLock = SRWLOCK_INIT;
ru::NoDestruct<ViewResourcePool>     g_viewPool{};
ru::NoDestruct<ShaderAssets>         g_shaders{};
std::atomic<bool>                    g_precompileStarted{false};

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
    SafeRelease(v.reactiveUav);
    SafeRelease(v.reactiveSrv);
    SafeRelease(v.reactiveRtv);
    SafeRelease(v.reactiveTex);
    SafeRelease(v.preTmUav);
    SafeRelease(v.preTmSrv);
    SafeRelease(v.preTmRtv);
    SafeRelease(v.preTmTex);
    SafeRelease(v.preTm2Uav);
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
    v.stage24DeferredValid    = false;
    v.stage24DeferredHalfRes  = false;
    v.stage24DeferredPreSrv   = nullptr;
    v.stage24DeferredHdrSrv   = nullptr;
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
        SafeRelease(g_shaders->csReactiveSnap[i]);
        SafeRelease(g_shaders->csReactiveDiff[i]);
        SafeRelease(g_shaders->csReactiveDiffAndSnap[i]);
        SafeRelease(g_shaders->csReactiveAccum[i]);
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
    g_shaders->typedR8UavLoadSupported = false;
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
    // Compute shader variants for reactive mask (optional fallback to PS on failure).
    auto cs = [&](const char* src, size_t len, const char* name, const char* ep,
                  ID3D11ComputeShader*& out, const D3D_SHADER_MACRO* defs) noexcept {
        return CompileAndCreateComputeShader(dev, "MotionVectors", src, len, name, ep, out, defs);
    };
    (void)cs(kHlslReactiveSnapCs, sizeof(kHlslReactiveSnapCs) - 1u, "ReactiveSnapCs.hlsl", "CS_ReactiveSnapshot", g_shaders->csReactiveSnap[0], mHalf0);
    (void)cs(kHlslReactiveSnapCs, sizeof(kHlslReactiveSnapCs) - 1u, "ReactiveSnapCs.hlsl", "CS_ReactiveSnapshot", g_shaders->csReactiveSnap[1], mHalf1);
    (void)cs(kHlslReactiveCs, sizeof(kHlslReactiveCs) - 1u, "ReactiveCs.hlsl", "CS_ReactiveDiff", g_shaders->csReactiveDiff[0], mHalf0);
    (void)cs(kHlslReactiveCs, sizeof(kHlslReactiveCs) - 1u, "ReactiveCs.hlsl", "CS_ReactiveDiff", g_shaders->csReactiveDiff[1], mHalf1);
    (void)cs(kHlslReactiveCs, sizeof(kHlslReactiveCs) - 1u, "ReactiveCs.hlsl", "CS_ReactiveDiffAndSnap", g_shaders->csReactiveDiffAndSnap[0], mHalf0);
    (void)cs(kHlslReactiveCs, sizeof(kHlslReactiveCs) - 1u, "ReactiveCs.hlsl", "CS_ReactiveDiffAndSnap", g_shaders->csReactiveDiffAndSnap[1], mHalf1);
    (void)cs(kHlslReactiveCs, sizeof(kHlslReactiveCs) - 1u, "ReactiveCs.hlsl", "CS_ReactiveAccum", g_shaders->csReactiveAccum[0], mHalf0);
    (void)cs(kHlslReactiveCs, sizeof(kHlslReactiveCs) - 1u, "ReactiveCs.hlsl", "CS_ReactiveAccum", g_shaders->csReactiveAccum[1], mHalf1);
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

    g_shaders->typedR8UavLoadSupported = false;
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 opts2{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &opts2, sizeof(opts2))) &&
        opts2.TypedUAVLoadAdditionalFormats != FALSE) {
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fmtSup2{};
        fmtSup2.InFormat = DXGI_FORMAT_R8_UNORM;
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fmtSup2, sizeof(fmtSup2))) &&
            (fmtSup2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0u) {
            g_shaders->typedR8UavLoadSupported = true;
        }
    }

    dev->AddRef();
    g_shaders->dev      = dev;
    g_shaders->compiled = true;
    return true;
}

bool CreateSharedAwareTex2d(
    ID3D11Device*               dev,
    uint32_t                    width,
    uint32_t                    height,
    DXGI_FORMAT                 fmt,
    UINT                        bindFlags,
    bool                        tryShared,
    ID3D11Texture2D*&           outTex,
    ID3D11RenderTargetView**    outRtv,
    ID3D11ShaderResourceView**  outSrv,
    ID3D11UnorderedAccessView** outUav) noexcept {
    outTex = nullptr;
    if (outRtv != nullptr) *outRtv = nullptr;
    if (outSrv != nullptr) *outSrv = nullptr;
    if (outUav != nullptr) *outUav = nullptr;

    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = bindFlags;
    td.MiscFlags        = tryShared ? (D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED) : 0u;

    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) || outTex == nullptr) {
        if (tryShared) {
            td.MiscFlags = 0u;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) || outTex == nullptr) {
                return false;
            }
        } else {
            return false;
        }
    }

    bool ok = true;
    if (ok && outRtv != nullptr && (bindFlags & D3D11_BIND_RENDER_TARGET) != 0u) {
        ok = SUCCEEDED(dev->CreateRenderTargetView(outTex, nullptr, outRtv)) && (*outRtv != nullptr);
    }
    if (ok && outSrv != nullptr && (bindFlags & D3D11_BIND_SHADER_RESOURCE) != 0u) {
        ok = SUCCEEDED(dev->CreateShaderResourceView(outTex, nullptr, outSrv)) && (*outSrv != nullptr);
    }
    if (ok && outUav != nullptr && (bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0u) {
        ok = SUCCEEDED(dev->CreateUnorderedAccessView(outTex, nullptr, outUav)) && (*outUav != nullptr);
    }
    if (!ok) {
        if (outUav != nullptr) SafeRelease(*outUav);
        if (outSrv != nullptr) SafeRelease(*outSrv);
        if (outRtv != nullptr) SafeRelease(*outRtv);
        SafeRelease(outTex);
        return false;
    }
    return true;
}

bool CreatePreTmTarget(
    ID3D11Device*               dev,
    uint32_t                    width,
    uint32_t                    height,
    ID3D11Texture2D*&           outTex,
    ID3D11RenderTargetView*&    outRtv,
    ID3D11ShaderResourceView*&  outSrv,
    ID3D11UnorderedAccessView*& outUav) noexcept {
    if (CreateSharedAwareTex2d(
            dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET,
            false, outTex, &outRtv, &outSrv, &outUav)) {
        return true;
    }
    return CreateTex2dRtSrv(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM, outTex, outRtv, outSrv);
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
            !CreateSharedAwareTex2d(
                dev, width, height, DXGI_FORMAT_R16G16_FLOAT,
                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                true, v.mvTex[i], &v.mvRtv[i], &v.mvSrv[i], nullptr)) {
            ReleaseViewGpuResources(v, true);
            return false;
        }
    }

    if (needReactiveTex) {
        if (v.reactiveTex == nullptr) {
            const bool useHalfRes = (width > 1920u) || (height > 1080u);
            const uint32_t rW = useHalfRes ? ((width + 1u) / 2u) : width;
            const uint32_t rH = useHalfRes ? ((height + 1u) / 2u) : height;
            const bool reactOk =
                CreateSharedAwareTex2d(
                    dev, rW, rH, DXGI_FORMAT_R8_UNORM,
                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                    true, v.reactiveTex, &v.reactiveRtv, &v.reactiveSrv, &v.reactiveUav) ||
                CreateTex2dRtSrv(dev, rW, rH, DXGI_FORMAT_R8_UNORM, v.reactiveTex, v.reactiveRtv, v.reactiveSrv);
            if (!reactOk) {
                ReleaseViewGpuResources(v);
                return false;
            }
            v.reactiveWidth   = rW;
            v.reactiveHeight  = rH;
            v.reactiveHalfRes = useHalfRes;
        }

        if (v.preTmTex == nullptr &&
            !CreatePreTmTarget(dev, v.reactiveWidth, v.reactiveHeight, v.preTmTex, v.preTmRtv, v.preTmSrv, v.preTmUav)) {
            ReleaseViewGpuResources(v);
            return false;
        }
    } else if (v.reactiveTex != nullptr || v.preTmTex != nullptr || v.preTm2Tex != nullptr) {
        SafeRelease(v.reactiveUav);
        SafeRelease(v.reactiveSrv);
        SafeRelease(v.reactiveRtv);
        SafeRelease(v.reactiveTex);
        SafeRelease(v.preTmUav);
        SafeRelease(v.preTmSrv);
        SafeRelease(v.preTmRtv);
        SafeRelease(v.preTmTex);
        SafeRelease(v.preTm2Uav);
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
        v.stage24DeferredValid   = false;
        v.stage24DeferredHalfRes = false;
        v.stage24DeferredPreSrv  = nullptr;
        v.stage24DeferredHdrSrv  = nullptr;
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
    if (v.preTm2Tex != nullptr && v.preTm2Srv != nullptr && (v.preTm2Uav != nullptr || v.preTm2Rtv != nullptr)) {
        return true;
    }
    if (v.dev == nullptr || v.reactiveWidth == 0u || v.reactiveHeight == 0u) {
        return false;
    }
    SafeRelease(v.preTm2Uav);
    SafeRelease(v.preTm2Srv);
    SafeRelease(v.preTm2Rtv);
    SafeRelease(v.preTm2Tex);
    return CreatePreTmTarget(v.dev, v.reactiveWidth, v.reactiveHeight, v.preTm2Tex, v.preTm2Rtv, v.preTm2Srv, v.preTm2Uav);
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
    bool                          recordFrozenMb,
    const LocalPlayerVehInfo*     localVeh,
    bool                          frozenMbReadOnly) noexcept {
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
    ID3D11VertexShader*             vsOverride) noexcept {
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

// Minimal CS state guard for reactive passes: saves OM RTV/DSV because binding
// Frostbite's HDR texture as CS SRV can auto-unbind it from OM.
struct SavedReactiveCsState {
    ID3D11RenderTargetView*    omRtv = nullptr;
    ID3D11DepthStencilView*    omDsv = nullptr;
    ID3D11ComputeShader*       cs    = nullptr;
    SavedConstantBuffers<1u>   csCb0{};
    ID3D11ShaderResourceView*  csSrvs[2]{};
    ID3D11UnorderedAccessView* csUavs[2]{};
    ID3D11SamplerState*        csSamp0 = nullptr;

    void Save(ID3D11DeviceContext* ctx) noexcept {
        ctx->OMGetRenderTargets(1u, &omRtv, &omDsv);
        ctx->CSGetShader(&cs, nullptr, nullptr);
        csCb0.SaveCS(ctx, 0u);
        ctx->CSGetShaderResources(0u, 2u, csSrvs);
        ctx->CSGetUnorderedAccessViews(0u, 2u, csUavs);
        ctx->CSGetSamplers(0u, 1u, &csSamp0);
    }

    void Restore(ID3D11DeviceContext* ctx) noexcept {
        ID3D11UnorderedAccessView* const nullUavs[2] = {nullptr, nullptr};
        ID3D11ShaderResourceView* const  nullSrvs[2] = {nullptr, nullptr};
        const UINT keepCounts[2] = {~0u, ~0u};
        ctx->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
        ctx->CSSetShaderResources(0u, 2u, nullSrvs);
        ctx->OMSetRenderTargets(1u, &omRtv, omDsv);
        ctx->CSSetShaderResources(0u, 2u, csSrvs);
        ctx->CSSetUnorderedAccessViews(0u, 2u, csUavs, keepCounts);
        csCb0.RestoreCS(ctx, 0u);
        ctx->CSSetSamplers(0u, 1u, &csSamp0);
        ctx->CSSetShader(cs, nullptr, 0u);

        SafeRelease(csSamp0);
        SafeRelease(csUavs[0]);
        SafeRelease(csUavs[1]);
        SafeRelease(csSrvs[0]);
        SafeRelease(csSrvs[1]);
        csCb0.Release();
        SafeRelease(cs);
        SafeRelease(omDsv);
        SafeRelease(omRtv);
    }
};

bool DispatchReactiveSnapshot(
    ID3D11DeviceContext*      d3dCtx,
    PerViewResources&         v,
    ID3D11ShaderResourceView* hdrSrv) noexcept {
    const size_t halfIdx = v.reactiveHalfRes ? 1u : 0u;
    if (hdrSrv == nullptr) {
        return false;
    }

    const bool useCs = (v.preTmUav != nullptr) && (g_shaders->csReactiveSnap[halfIdx] != nullptr);
    if (!useCs && (v.preTmRtv == nullptr || g_shaders->vsFullscreen == nullptr || g_shaders->psReactiveSnap[halfIdx] == nullptr)) {
        return false;
    }

    NotifyMvGpuPass(d3dCtx, 2u, true);

    ReactiveCB rcb{};
    rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
    rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
    rcb.isHalfRes       = v.reactiveHalfRes ? 1u : 0u;
    rcb.reactiveDims[0] = v.reactiveWidth;
    rcb.reactiveDims[1] = v.reactiveHeight;
    UpdateDynamicConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);

    if (useCs) {
        SavedReactiveCsState saved{};
        saved.Save(d3dCtx);
        ID3D11RenderTargetView* nullRtv = nullptr;
        d3dCtx->OMSetRenderTargets(1u, &nullRtv, nullptr);
        d3dCtx->CSSetShader(g_shaders->csReactiveSnap[halfIdx], nullptr, 0u);
        d3dCtx->CSSetConstantBuffers(0u, 1u, &g_shaders->cbReactive);
        d3dCtx->CSSetSamplers(0u, 1u, &g_shaders->sampLinearClamp);
        d3dCtx->CSSetShaderResources(0u, 1u, &hdrSrv);
        d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &v.preTmUav, nullptr);
        d3dCtx->Dispatch((v.reactiveWidth + 7u) / 8u, (v.reactiveHeight + 7u) / 8u, 1u);
        saved.Restore(d3dCtx);
    } else {
        SavedFullscreenPsState saved{};
        saved.Save(d3dCtx);
        DrawFullscreenPsPass(
            d3dCtx, &v.preTmRtv, 1u, v.reactiveWidth, v.reactiveHeight,
            g_shaders->psReactiveSnap[halfIdx], g_shaders->cbReactive, &hdrSrv, 1u,
            g_shaders->sampLinearClamp, g_shaders->bsOpaque);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);
        saved.Restore(d3dCtx);
    }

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
    rcb.reactiveDims[0] = v.reactiveWidth;
    rcb.reactiveDims[1] = v.reactiveHeight;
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
    if (preTmSrv == nullptr || postSrv == nullptr || v.reactiveTex == nullptr) {
        return;
    }

    const size_t halfIdx = v.reactiveHalfRes ? 1u : 0u;
    const bool useMrtSnap = !isAccum && writePostTmSnap && (v.preTm2Uav != nullptr) &&
        (g_shaders->csReactiveDiffAndSnap[halfIdx] != nullptr);
    ID3D11ComputeShader* cs = isAccum
        ? (g_shaders->typedR8UavLoadSupported ? g_shaders->csReactiveAccum[halfIdx] : nullptr)
        : (useMrtSnap ? g_shaders->csReactiveDiffAndSnap[halfIdx] : g_shaders->csReactiveDiff[halfIdx]);
    const bool useCs = (v.reactiveUav != nullptr) && (cs != nullptr);

    NotifyMvGpuPass(d3dCtx, 2u, true);

    if (useCs) {
        SavedReactiveCsState saved{};
        saved.Save(d3dCtx);

        ReactiveCB rcb{};
        rcb.rcpFullFrame[0] = (v.width > 0u) ? (1.0f / static_cast<float>(v.width)) : 0.0f;
        rcb.rcpFullFrame[1] = (v.height > 0u) ? (1.0f / static_cast<float>(v.height)) : 0.0f;
        rcb.diffGain        = v.reactiveHalfRes ? 5.0f : 4.0f;
        rcb.diffThreshold   = v.reactiveHalfRes ? 0.015f : 0.02f;
        rcb.maxClamp        = 1.0f;
        rcb.isHalfRes       = v.reactiveHalfRes ? 1u : 0u;
        rcb.reactiveDims[0] = v.reactiveWidth;
        rcb.reactiveDims[1] = v.reactiveHeight;
        UpdateDynamicConstantBuffer(d3dCtx, g_shaders->cbReactive, rcb);

        ID3D11RenderTargetView* nullRtv = nullptr;
        d3dCtx->OMSetRenderTargets(1u, &nullRtv, nullptr);
        ID3D11ShaderResourceView* srvs[2] = { preTmSrv, postSrv };
        ID3D11UnorderedAccessView* uavs[2] = { v.reactiveUav, useMrtSnap ? v.preTm2Uav : nullptr };
        d3dCtx->CSSetShader(cs, nullptr, 0u);
        d3dCtx->CSSetConstantBuffers(0u, 1u, &g_shaders->cbReactive);
        d3dCtx->CSSetSamplers(0u, 1u, &g_shaders->sampLinearClamp);
        d3dCtx->CSSetShaderResources(0u, 2u, srvs);
        d3dCtx->CSSetUnorderedAccessViews(0u, useMrtSnap ? 2u : 1u, uavs, nullptr);
        d3dCtx->Dispatch((v.reactiveWidth + 7u) / 8u, (v.reactiveHeight + 7u) / 8u, 1u);

        saved.Restore(d3dCtx);
    } else {
        SavedFullscreenPsState saved{};
        saved.Save(d3dCtx);

        DrawReactiveFullscreenPs(d3dCtx, v, preTmSrv, postSrv, isAccum, writePostTmSnap);

        saved.Restore(d3dCtx);
    }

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


} // namespace ru::display::mv_detail
