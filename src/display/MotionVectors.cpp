// SPDX-License-Identifier: MIT
#include "display/MotionVectors.h"
#include "display/MotionVectorsInternal.h"

namespace ru::display::mv_detail {

ru::seh::FaultSite                   g_mvMemFault{"MotionVectors::MemoryAccess"};
std::atomic<bool>                    g_installed{false};
std::atomic<bool>                    g_shuttingDown{false};
ru::hooks::StripedCallCounter        g_activeHookCalls{};
std::atomic<uint32_t>                g_consumerMask{0u};
std::atomic<bool>                    g_debugSrvsCaptureActive{false};
std::atomic<StageBTagDebugHook>      g_stageBTagDebugHook{nullptr};
std::atomic<MvGpuPassHook>           g_gpuPassHook{nullptr};
SRWLOCK                              g_pausedTrackLock = SRWLOCK_INIT;
PausedMotionTrackParams              g_pausedTrackParams{};

ru::NoDestruct<SafetyHookMid>        g_hookStage15_5{};
ru::NoDestruct<SafetyHookMid>        g_hookStage22_23{};
ru::NoDestruct<SafetyHookMid>        g_hookStage24Pre{};
ru::NoDestruct<SafetyHookMid>        g_hookStage24Post{};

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
    v.stage24DeferredValid    = false;
    v.stage24DeferredHalfRes  = false;
    v.stage24DeferredPreSrv   = nullptr;
    v.stage24DeferredHdrSrv   = nullptr;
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

bool ShouldDeferStage24ToFsr() noexcept {
    const uint32_t mask = g_consumerMask.load(std::memory_order_acquire);
    constexpr uint32_t kUpscalerBit = static_cast<uint32_t>(MvConsumer::Upscaler);
    constexpr uint32_t kStandaloneMask =
        static_cast<uint32_t>(MvConsumer::SmaaT2x) |
        static_cast<uint32_t>(MvConsumer::ProfilerViewer);
    return ((mask & kUpscalerBit) != 0u) &&
           ((mask & kStandaloneMask) == 0u) &&
           !g_debugSrvsCaptureActive.load(std::memory_order_acquire);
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
    v.stage24DeferredValid   = false;
    v.stage24DeferredHalfRes = false;
    v.stage24DeferredPreSrv  = nullptr;
    v.stage24DeferredHdrSrv  = nullptr;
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
                ((v.preTm2Uav != nullptr && g_shaders->csReactiveDiffAndSnap[v.reactiveHalfRes ? 1u : 0u] != nullptr) ||
                 (v.preTm2Rtv != nullptr && g_shaders->psReactiveDiffAndSnap[v.reactiveHalfRes ? 1u : 0u] != nullptr));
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
                const size_t halfIdx = v.reactiveHalfRes ? 1u : 0u;
                const bool useCsBeforeEmitters = doDiff &&
                    (v.reactiveUav != nullptr) &&
                    (!wantPostTmSnap || v.preTm2Uav != nullptr) &&
                    (wantPostTmSnap ? g_shaders->csReactiveDiffAndSnap[halfIdx] : g_shaders->csReactiveDiff[halfIdx]) != nullptr;
                if (useCsBeforeEmitters) {
                    DispatchReactivePass(d3dCtx, v, v.preTmSrv, postHdrSrv, false, wantPostTmSnap);
                    v.stage22PostTmValid = wantPostTmSnap;
                    if (passHook != nullptr) {
                        passHook(d3dCtx, 2u, true);
                    }
                    SavedD3dState saved{};
                    saved.Save(d3dCtx);
                    StampOpaqueEmittersIntoReactiveBody(d3dCtx, v, emitterLists);
                    saved.Restore(d3dCtx);
                    if (passHook != nullptr) {
                        passHook(d3dCtx, 2u, false);
                    }
                } else {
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
    v.stage24DeferredValid   = false;
    v.stage24DeferredHalfRes = false;
    v.stage24DeferredPreSrv  = nullptr;
    v.stage24DeferredHdrSrv  = nullptr;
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
    v.stage24DeferredValid   = false;
    v.stage24DeferredHalfRes = false;
    v.stage24DeferredPreSrv  = nullptr;
    v.stage24DeferredHdrSrv  = nullptr;
    if (v.valid && !v.lastPausedStaticSuppressReactive && v.stage24Taken && v.stage24PreSrv != nullptr) {
        if (ShouldDeferStage24ToFsr()) {
            v.stage24DeferredValid   = true;
            v.stage24DeferredHalfRes = v.reactiveHalfRes;
            v.stage24DeferredPreSrv  = v.stage24PreSrv;
            v.stage24DeferredHdrSrv  = postHdrSrv;
        } else {
            DispatchReactivePass(d3dCtx, v, v.stage24PreSrv, postHdrSrv, true, false);
        }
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

} // namespace ru::display::mv_detail

namespace ru::display {
using namespace ru::display::mv_detail;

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
    v.stage24DeferredValid   = false;
    v.stage24DeferredHalfRes = false;
    v.stage24DeferredPreSrv  = nullptr;
    v.stage24DeferredHdrSrv  = nullptr;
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
        out.reactiveSrv           = v.reactiveSrv;
        if (v.stage24DeferredValid) {
            out.stage24PreTmSrv       = v.stage24DeferredPreSrv;
            out.stage24ExpectedHdrSrv = v.stage24DeferredHdrSrv;
            out.stage24HalfRes        = v.stage24DeferredHalfRes;
        }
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
    ok = ok && AddMotionVectorsCaptureHooks(tx);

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
