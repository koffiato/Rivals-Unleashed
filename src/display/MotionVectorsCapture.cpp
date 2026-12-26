// SPDX-License-Identifier: MIT
#include "display/MotionVectorsInternal.h"

namespace ru::display::mv_detail {

std::atomic<uint64_t>                g_drawEpoch{1ULL};
std::atomic<uint32_t>                g_openEmitterListCount{0u};
std::atomic<float>                   g_vegWindTime{0.0f};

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


bool AddMotionVectorsCaptureHooks(ru::hooks::HookTransaction& tx) noexcept {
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
    return ok;
}

} // namespace ru::display::mv_detail
