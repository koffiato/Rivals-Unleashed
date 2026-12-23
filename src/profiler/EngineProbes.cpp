// SPDX-License-Identifier: MIT
#include "profiler/EngineProbes.h"
#include "profiler/ProfilerCommon.h"
#include "profiler/ProfilerCore.h"

#include "core/Callbacks.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ru::profiler {
namespace {

#define PROF_ZONE(name) ZoneNamedN(___tracy_prof_zone, name, tracy::IsProfilerStarted())

std::atomic<uint32_t> g_mainTid{0};
std::atomic<uint32_t> g_serverTid{0};
std::atomic<uint32_t> g_renderTid{0};

std::atomic<uint32_t> g_wakeupCount{0};
std::atomic<uint32_t> g_primaryIslands{0};
std::atomic<uint32_t> g_effectIslands{0};
std::atomic<uint32_t> g_toiQueueCount{0};

bool SafeReadU32(uintptr_t addr, uint32_t& out) noexcept {
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadPtr(uintptr_t addr, uintptr_t& out) noexcept {
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadCStr(uintptr_t addr, char* out, size_t cap) noexcept {
    if (addr < 0x10000ULL || out == nullptr || cap == 0) {
        return false;
    }
    __try {
        const char* src = reinterpret_cast<const char*>(addr);
        size_t i = 0;
        for (; i + 1 < cap; ++i) {
            const char c = src[i];
            out[i] = c;
            if (c == '\0') {
                return i > 0;
            }
        }
        out[cap - 1] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
        return false;
    }
}

void PublishHavokCounts() noexcept {
    SetHavokCounts(
        g_wakeupCount.load(std::memory_order_relaxed),
        g_primaryIslands.load(std::memory_order_relaxed),
        g_effectIslands.load(std::memory_order_relaxed),
        g_toiQueueCount.load(std::memory_order_relaxed));
}

// Hook slots.
ru::NoDestruct<SafetyHookInline> g_hMainUpdate{};
ru::NoDestruct<SafetyHookInline> g_hMainWaitServer{};
ru::NoDestruct<SafetyHookInline> g_hServerJob{};
ru::NoDestruct<SafetyHookInline> g_hGameTimeTick{};
ru::NoDestruct<SafetyHookInline> g_hClientUpdate{};
ru::NoDestruct<SafetyHookInline> g_hClientRender{};
ru::NoDestruct<SafetyHookInline> g_hJoinRenderJob{};
ru::NoDestruct<SafetyHookInline> g_hGameRendererRender{};
ru::NoDestruct<SafetyHookInline> g_hRenderDispatchJob{};
ru::NoDestruct<SafetyHookInline> g_hDxBeginFrame{};
ru::NoDestruct<SafetyHookInline> g_hDxPresentScreens{};
ru::NoDestruct<SafetyHookInline> g_hSetThreadName{};

ru::NoDestruct<SafetyHookInline> g_hHavokStep{};
ru::NoDestruct<SafetyHookInline> g_hHavokWakeup{};
ru::NoDestruct<SafetyHookInline> g_hHavokPrimary{};
ru::NoDestruct<SafetyHookInline> g_hHavokEffect{};
ru::NoDestruct<SafetyHookInline> g_hHavokAsync{};
ru::NoDestruct<SafetyHookInline> g_hHavokToi{};
ru::NoDestruct<SafetyHookInline> g_hHavokRecollide{};
ru::NoDestruct<SafetyHookInline> g_hDebrisUpdate{};

ru::NoDestruct<SafetyHookInline> g_hCasBundleUpdate{};
ru::NoDestruct<SafetyHookInline> g_hTerrainChunkUpdate{};
ru::NoDestruct<SafetyHookInline> g_hVisualTerrainJobs{};
ru::NoDestruct<SafetyHookInline> g_hTexPollUploads{};
ru::NoDestruct<SafetyHookInline> g_hDxTexUpload{};
ru::NoDestruct<SafetyHookInline> g_hMeshPollReads{};
ru::NoDestruct<SafetyHookInline> g_hMeshFlushReads{};
ru::NoDestruct<SafetyHookInline> g_hMeshCreateBuffers{};
ru::NoDestruct<SafetyHookInline> g_hShaderUpdateSolutions{};
ru::NoDestruct<SafetyHookInline> g_hAsyncIoService{};
ru::NoDestruct<SafetyHookInline> g_hDeferredCreate{};
ru::NoDestruct<SafetyHookInline> g_hDeferredDestroy{};
ru::NoDestruct<SafetyHookInline> g_hEnlightenUpdate{};
ru::NoDestruct<SafetyHookInline> g_hEnlightenSyncRadiosity{};
ru::NoDestruct<SafetyHookInline> g_hSoundUpdate{};
ru::NoDestruct<SafetyHookInline> g_hDacMixTick{};
ru::NoDestruct<SafetyHookInline> g_hSoundStreamPoolUpdate{};
ru::NoDestruct<SafetyHookInline> g_hAudioCoreLock{};
ru::NoDestruct<SafetyHookInline> g_hClientInstallPending{};
ru::NoDestruct<SafetyHookInline> g_hEntityWorldPreFrame{};
ru::NoDestruct<SafetyHookInline> g_hClientUpdateInput{};
ru::NoDestruct<SafetyHookInline> g_hClientStepSimTicks{};
ru::NoDestruct<SafetyHookInline> g_hClientLevelPostFrame{};
ru::NoDestruct<SafetyHookInline> g_hAcquireDxLock{};
ru::NoDestruct<SafetyHookInline> g_hGeneralAlloc{};

bool Hooked_MainUpdate(void* self) {
    const uint32_t tid = GetCurrentThreadId();
    uint32_t expected = 0;
    if (g_mainTid.compare_exchange_strong(expected, tid, std::memory_order_relaxed) && tracy::IsProfilerStarted()) {
        tracy::SetThreadName("Main");
    }
    const int64_t t0 = QueryQpcNow();
    bool r = true;
    {
        PROF_ZONE("Main::update");
        r = g_hMainUpdate->call<bool>(self);
    }
    AddSubsystemTicks(SubsystemId::Main, QueryQpcNow() - t0);
    return r;
}

void Hooked_MainWaitForServerJob(void* self) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("Main::waitForServerJob");
        g_hMainWaitServer->call<void>(self);
    }
    AddLockWaitTicks(QueryQpcNow() - t0);
}

void Hooked_ServerJobEntry(void* self, uint64_t a2, uint64_t a3, uint64_t a4) {
    const uint32_t tid = GetCurrentThreadId();
    uint32_t expected = 0;
    if (g_serverTid.compare_exchange_strong(expected, tid, std::memory_order_relaxed) && tracy::IsProfilerStarted()) {
        tracy::SetThreadName("ServerJob");
    }
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("Main::serverJobEntry");
        g_hServerJob->call<void>(self, a2, a3, a4);
    }
    AddSubsystemTicks(SubsystemId::ServerJob, QueryQpcNow() - t0);
}

void Hooked_GameTimeTick(void* self) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("GameTime::tick");
        g_hGameTimeTick->call<void>(self);
    }
    AddSubsystemTicks(SubsystemId::GameTime, QueryQpcNow() - t0);
}

void Hooked_ClientUpdate(void* self, uint64_t a2) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("Client::update");
        g_hClientUpdate->call<void>(self, a2);
    }
    AddSubsystemTicks(SubsystemId::Client, QueryQpcNow() - t0);
}

uint8_t Hooked_ClientRender(void* self, void* params) {
    uint8_t r = 0;
    {
        PROF_ZONE("Client::render");
        r = g_hClientRender->call<uint8_t>(self, params);
    }
    return r;
}

uint64_t Hooked_JoinRenderJob(void* self) {
    const int64_t t0 = QueryQpcNow();
    uint64_t r = 0;
    {
        PROF_ZONE("GameRenderer::joinUpdateJob");
        r = g_hJoinRenderJob->call<uint64_t>(self);
    }
    AddLockWaitTicks(QueryQpcNow() - t0);
    return r;
}

void Hooked_GameRendererRender(void* self) {
    const uint32_t tid = GetCurrentThreadId();
    uint32_t expected = 0;
    if (g_renderTid.compare_exchange_strong(expected, tid, std::memory_order_relaxed) && tracy::IsProfilerStarted()) {
        tracy::SetThreadName("RenderJob");
    }
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("GameRenderer::render");
        g_hGameRendererRender->call<void>(self);
    }
    AddSubsystemTicks(SubsystemId::RenderJob, QueryQpcNow() - t0);
}

void Hooked_RenderDispatchJob() {
    const uint32_t tid = GetCurrentThreadId();
    uint32_t expected = 0;
    if (g_renderTid.compare_exchange_strong(expected, tid, std::memory_order_relaxed) && tracy::IsProfilerStarted()) {
        tracy::SetThreadName("RenderJob");
    }
    PROF_ZONE("GameRenderer::renderDispatchJobEntry");
    g_hRenderDispatchJob->call<void>();
}

void Hooked_DxBeginFrame(void* self, uint32_t frameParam) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("Dx11RenderDevice::beginFrameAndWaitGpuFence");
        g_hDxBeginFrame->call<void>(self, frameParam);
    }
    AddLockWaitTicks(QueryQpcNow() - t0);
}

void Hooked_DxPresentScreens(void* self, uint64_t a2) {
    PROF_ZONE("Dx11RenderDevice::presentScreens");
    g_hDxPresentScreens->call<void>(self, a2);
}

void Hooked_SetThreadName(void* threadObj, const char* name) {
    g_hSetThreadName->call<void>(threadObj, name);
    if (threadObj == nullptr || name == nullptr) {
        return;
    }
    uintptr_t dataPtr = 0;
    uint32_t tid = 0;
    char buf[64]{};
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(threadObj), dataPtr) &&
        dataPtr != 0 &&
        SafeReadU32(dataPtr + 0x8u, tid) &&
        SafeReadCStr(reinterpret_cast<uintptr_t>(name), buf, sizeof(buf))) {
        if (tid == GetCurrentThreadId() && tracy::IsProfilerStarted()) {
            tracy::SetThreadName(buf);
        }
    }
}

void Hooked_HavokStep(void* self, float* dtPtr, uint64_t a3, uint64_t a4) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("HavokPhysicsManager::step");
        g_hHavokStep->call<void>(self, dtPtr, a3, a4);
    }
    AddSubsystemTicks(SubsystemId::Havok, QueryQpcNow() - t0);
}

void Hooked_HavokWakeup(void* self) {
    const auto base = reinterpret_cast<uintptr_t>(self);
    uint32_t q1 = 0, q2 = 0;
    SafeReadU32(base + 0x1E0u, q1);
    SafeReadU32(base + 0x200u, q2);
    g_wakeupCount.store(q1 + q2, std::memory_order_relaxed);
    PublishHavokCounts();
    PROF_ZONE("Havok::processDelayedWakeup");
    g_hHavokWakeup->call<void>(self);
}

uint64_t Hooked_HavokPrimary(void* innerMgr, float dt) {
    uintptr_t world = 0;
    uint32_t islands = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(innerMgr) + 0x38u, world) && world != 0) {
        SafeReadU32(world + 0x48u, islands);
        g_primaryIslands.store(islands, std::memory_order_relaxed);
        PublishHavokCounts();
    }
    const int64_t t0 = QueryQpcNow();
    uint64_t r = 0;
    {
        PROF_ZONE("Havok::stepPrimaryWorld");
        r = g_hHavokPrimary->call<uint64_t>(innerMgr, dt);
    }
    AddSubsystemTicks(SubsystemId::HavokPrimary, QueryQpcNow() - t0);
    return r;
}

void Hooked_HavokEffect(void* physMgr, float dt) {
    uintptr_t innerMgr = 0, wrapper = 0, world = 0;
    uint32_t islands = 0;
    if (SafeReadPtr(reinterpret_cast<uintptr_t>(physMgr) + 0x50u, innerMgr) && innerMgr != 0 &&
        SafeReadPtr(innerMgr + 0xC8u, wrapper) && wrapper != 0 &&
        SafeReadPtr(wrapper, world) && world != 0) {
        SafeReadU32(world + 0x48u, islands);
        g_effectIslands.store(islands, std::memory_order_relaxed);
        PublishHavokCounts();
    }
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("Havok::stepEffectWorld");
        g_hHavokEffect->call<void>(physMgr, dt);
    }
    AddSubsystemTicks(SubsystemId::HavokEffect, QueryQpcNow() - t0);
}

void Hooked_HavokAsync(void* self, float dt) {
    PROF_ZONE("HavokJobRunner::stepMultithreaded");
    g_hHavokAsync->call<void>(self, dt);
}

uint32_t Hooked_HavokToi(void* sim, float dt) {
    uint32_t toiCount = 0;
    SafeReadU32(reinterpret_cast<uintptr_t>(sim) + 0x48u, toiCount);
    g_toiQueueCount.store(toiCount, std::memory_order_relaxed);
    PublishHavokCounts();
    const int64_t t0 = QueryQpcNow();
    uint32_t r = 0;
    {
        PROF_ZONE("Havok::advanceToiEvents");
        r = g_hHavokToi->call<uint32_t>(sim, dt);
    }
    AddSubsystemTicks(SubsystemId::HavokToi, QueryQpcNow() - t0);
    return r;
}

void Hooked_HavokRecollide(void* sim, uint64_t a2, uint64_t a3) {
    PROF_ZONE("Havok::recollideAfterToi");
    g_hHavokRecollide->call<void>(sim, a2, a3);
}

bool Hooked_DebrisUpdate(void* self, float dt) {
    PROF_ZONE("DebrisManager::update");
    return g_hDebrisUpdate->call<bool>(self, dt);
}

uint64_t Hooked_CasBundleUpdate(void* self) {
    const int64_t t0 = QueryQpcNow();
    uint64_t r = 0;
    {
        PROF_ZONE("CasBundleReadManager::update");
        r = g_hCasBundleUpdate->call<uint64_t>(self);
    }
    AddSubsystemTicks(SubsystemId::Streaming, QueryQpcNow() - t0);
    return r;
}

uint64_t Hooked_TerrainChunkUpdate() {
    const int64_t t0 = QueryQpcNow();
    uint64_t r = 0;
    {
        PROF_ZONE("TerrainChunkStreamer::update");
        r = g_hTerrainChunkUpdate->call<uint64_t>();
    }
    AddSubsystemTicks(SubsystemId::TerrainChunk, QueryQpcNow() - t0);
    return r;
}

void* Hooked_VisualTerrainJobs(void* self, void* outHandle, uint32_t count, void* params, void* views) {
    const int64_t t0 = QueryQpcNow();
    void* r = nullptr;
    {
        PROF_ZONE("VisualTerrain::createUpdateJobs");
        r = g_hVisualTerrainJobs->call<void*>(self, outHandle, count, params, views);
    }
    AddSubsystemTicks(SubsystemId::VisualTerrain, QueryQpcNow() - t0);
    return r;
}

void Hooked_TexPollUploads(void* self) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("TextureStreaming::pollCompletedUploads");
        g_hTexPollUploads->call<void>(self);
    }
    AddSubsystemTicks(SubsystemId::TexUpload, QueryQpcNow() - t0);
}

void Hooked_DxTexUpload(void* self) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("DxTextureUploader::processPendingUploads");
        g_hDxTexUpload->call<void>(self);
    }
    AddSubsystemTicks(SubsystemId::TexUpload, QueryQpcNow() - t0);
}

void Hooked_MeshPollReads(void* self) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("MeshStreaming::pollCompletedReads");
        g_hMeshPollReads->call<void>(self);
    }
    AddSubsystemTicks(SubsystemId::MeshRead, QueryQpcNow() - t0);
}

uint8_t Hooked_MeshFlushReads(void* self) {
    const int64_t t0 = QueryQpcNow();
    uint8_t r = 0;
    {
        PROF_ZONE("MeshStreaming::flushPendingMeshReads");
        r = g_hMeshFlushReads->call<uint8_t>(self);
    }
    AddSubsystemTicks(SubsystemId::MeshRead, QueryQpcNow() - t0);
    return r;
}

void Hooked_ShaderUpdateSolutions(void* self, uint64_t a2) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("ShaderSystem::updateSurfaceSolutions");
        g_hShaderUpdateSolutions->call<void>(self, a2);
    }
    AddSubsystemTicks(SubsystemId::Streaming, QueryQpcNow() - t0);
}

void Hooked_MeshCreateBuffers(void* self, void* alloc, uint64_t a3, uint64_t a4) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("MeshLod::createBuffers");
        g_hMeshCreateBuffers->call<void>(self, alloc, a3, a4);
    }
    AddSubsystemTicks(SubsystemId::MeshRead, QueryQpcNow() - t0);
}

void Hooked_AsyncIoService(void* self, uint64_t a2, uint64_t a3, uint64_t a4) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("AsyncIoManager::serviceChannel");
        g_hAsyncIoService->call<void>(self, a2, a3, a4);
    }
    AddSubsystemTicks(SubsystemId::AsyncIo, QueryQpcNow() - t0);
}

void Hooked_DeferredCreate(void* self, const void* info) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("DeferredMemberCreator::update");
        g_hDeferredCreate->call<void>(self, info);
    }
    AddSubsystemTicks(SubsystemId::DeferredCreate, QueryQpcNow() - t0);
}

uint64_t Hooked_DeferredDestroy(void* self, const void* info) {
    const int64_t t0 = QueryQpcNow();
    uint64_t r = 0;
    {
        PROF_ZONE("DeferredMemberDestroyer::update");
        r = g_hDeferredDestroy->call<uint64_t>(self, info);
    }
    AddSubsystemTicks(SubsystemId::DeferredDestroy, QueryQpcNow() - t0);
    return r;
}

void Hooked_EnlightenUpdate(void* self, void* renderCtx, uint32_t frameIdx) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("EnlightenRenderer::drawUpdate");
        g_hEnlightenUpdate->call<void>(self, renderCtx, frameIdx);
    }
    AddSubsystemTicks(SubsystemId::Enlighten, QueryQpcNow() - t0);
}

void Hooked_EnlightenSyncRadiosity(void* self, int8_t skyDirty) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("EnlightenRuntime::syncRadiosityModifiers");
        g_hEnlightenSyncRadiosity->call<void>(self, skyDirty);
    }
    AddSubsystemTicks(SubsystemId::Enlighten, QueryQpcNow() - t0);
}

void Hooked_SoundUpdate(void* self, float dt, uint32_t a3, void* a4) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("SoundManager::update");
        g_hSoundUpdate->call<void>(self, dt, a3, a4);
    }
    AddSubsystemTicks(SubsystemId::Audio, QueryQpcNow() - t0);
}

void Hooked_DacMixTick(void* a1) {
    PROF_ZONE("Dac::mixTick");
    g_hDacMixTick->call<void>(a1);
}

uint64_t Hooked_SoundStreamPoolUpdate(void* self) {
    PROF_ZONE("SoundStreamPoolManager::update");
    return g_hSoundStreamPoolUpdate->call<uint64_t>(self);
}

void Hooked_AudioCoreLock(void* self) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("AudioCore::System::lock");
        g_hAudioCoreLock->call<void>(self);
    }
    const int64_t dt = QueryQpcNow() - t0;
    if (static_cast<double>(dt) * QueryQpcFrequencyInvMs() > 0.05) {
        AddLockWaitTicks(dt);
    }
}

void Hooked_ClientInstallPending(void* self) {
    PROF_ZONE("Client::installPendingLevel");
    g_hClientInstallPending->call<void>(self);
}

void Hooked_EntityWorldPreFrame(void* self, void* arg2) {
    PROF_ZONE("EntityWorld::preFrameUpdate");
    g_hEntityWorldPreFrame->call<void>(self, arg2);
}

uint64_t Hooked_ClientUpdateInput(void* self, float dt, uint64_t lowLatency) {
    PROF_ZONE("Client::updateInput");
    return g_hClientUpdateInput->call<uint64_t>(self, dt, lowLatency);
}

uint64_t Hooked_ClientStepSimTicks(void* self, void* a2, void* a3, uint64_t a4, uint64_t a5) {
    PROF_ZONE("Client::stepSimulationTicks");
    return g_hClientStepSimTicks->call<uint64_t>(self, a2, a3, a4, a5);
}

uint64_t Hooked_ClientLevelPostFrame(void* self, void* updateInfo) {
    PROF_ZONE("ClientLevel::postFrameUpdate");
    return g_hClientLevelPostFrame->call<uint64_t>(self, updateInfo);
}

void WrapAntiLagWait(void (*fn)(void*), void* ctx) noexcept {
    PROF_ZONE("AntiLag2::wait");
    if (fn != nullptr) {
        fn(ctx);
    }
}

bool InstallLeafInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label,
    const uint8_t* expectedBytes,
    size_t expectedSize) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    const size_t checkLen = (expectedSize > 16u) ? expectedSize : 16u;
    if (!ru::mem::IsMemoryReadable(target, checkLen)) {
        ru::log::Warn("Profiler: leaf target unreadable for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    if (expectedBytes != nullptr && expectedSize > 0u) {
        if (IsJmpStub(target)) {
            if (!IsRuHookedTarget(target)) {
                ru::log::Warn("Profiler: unexpected jump stub at leaf %s @ 0x%llX; skipping.",
                              label ? label : "<unnamed>",
                              static_cast<unsigned long long>(target));
                return false;
            }
        } else if (std::memcmp(reinterpret_cast<const void*>(target), expectedBytes, expectedSize) != 0) {
            ru::log::Warn("Profiler: prologue mismatch for leaf %s @ 0x%llX; skipping.",
                          label ? label : "<unnamed>",
                          static_cast<unsigned long long>(target));
            return false;
        }
    }
    auto res = safetyhook::InlineHook::create(
        reinterpret_cast<void*>(target), detour, safetyhook::InlineHook::StartDisabled);
    if (!res) {
        ru::log::Warn("Profiler: leaf InlineHook create failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    slot = std::move(*res);
    if (const auto enableRes = slot->enable(); !enableRes) {
        slot->reset();
        ru::log::Warn("Profiler: leaf InlineHook enable failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    return true;
}

void Hooked_AcquireDxLock(void* self) {
    const int64_t t0 = QueryQpcNow();
    {
        PROF_ZONE("Dx11RenderDevice::acquireThreadOwnership");
        g_hAcquireDxLock->call<void>(self);
    }
    const int64_t dt = QueryQpcNow() - t0;
    if (static_cast<double>(dt) * QueryQpcFrequencyInvMs() > 0.05) {
        AddLockWaitTicks(dt);
    }
}

void* Hooked_GeneralAlloc(void* self, uint64_t size, uint64_t a3, uint64_t a4, uint32_t a5) {
    AddAllocStat(size);
    return g_hGeneralAlloc->call<void*>(self, size, a3, a4, a5);
}

} // namespace

void InstallEngineProbes() noexcept {
    int ok = 0;
    auto add = [&](ru::NoDestruct<SafetyHookInline>& slot, uintptr_t s, uintptr_t e, void* fn, const char* lbl, bool exact = true) {
        if (InstallChainedInlineHook(slot, s, e, fn, lbl, exact)) {
            ++ok;
        }
    };

    // Frame and thread orchestration.
    add(g_hMainUpdate,         0x14000C380ULL, 0x14000CAB1ULL, reinterpret_cast<void*>(&Hooked_MainUpdate),         "Main::update");
    add(g_hMainWaitServer,     0x14000CB70ULL, 0x14000CBD4ULL, reinterpret_cast<void*>(&Hooked_MainWaitForServerJob), "Main::waitForServerJob");
    add(g_hServerJob,          0x14000E520ULL, 0x14000E5AAULL, reinterpret_cast<void*>(&Hooked_ServerJobEntry),     "Main::serverJobEntry");
    add(g_hGameTimeTick,       0x1403B7230ULL, 0x1403B78B5ULL, reinterpret_cast<void*>(&Hooked_GameTimeTick),       "GameTime::tick");
    add(g_hClientUpdate,       0x140281470ULL, 0x140281D07ULL, reinterpret_cast<void*>(&Hooked_ClientUpdate),       "Client::update");
    add(g_hClientRender,       0x140282380ULL, 0x140282C70ULL, reinterpret_cast<void*>(&Hooked_ClientRender),       "Client::render");
    add(g_hJoinRenderJob,      0x1402A2C40ULL, 0x1402A2C4DULL, reinterpret_cast<void*>(&Hooked_JoinRenderJob),      "GameRenderer::joinUpdateJob");
    add(g_hGameRendererRender, 0x1402A6B70ULL, 0x1402A72BEULL, reinterpret_cast<void*>(&Hooked_GameRendererRender), "GameRenderer::render");
    add(g_hRenderDispatchJob,  0x1402A72C0ULL, 0x1402A72F5ULL, reinterpret_cast<void*>(&Hooked_RenderDispatchJob),  "GameRenderer::renderDispatchJobEntry");
    add(g_hDxBeginFrame,       0x1405E5360ULL, 0x1405E53A1ULL, reinterpret_cast<void*>(&Hooked_DxBeginFrame),       "Dx11RenderDevice::beginFrameAndWaitGpuFence");
    add(g_hDxPresentScreens,   0x1405EC9D0ULL, 0x1405ECFA2ULL, reinterpret_cast<void*>(&Hooked_DxPresentScreens),   "Dx11RenderDevice::presentScreens");
    add(g_hSetThreadName,      0x1401B3CD0ULL, 0x1401B3D44ULL, reinterpret_cast<void*>(&Hooked_SetThreadName),      "SetThreadName");

    // Havok physics.
    add(g_hHavokStep,          0x1405308B0ULL, 0x140530BB7ULL, reinterpret_cast<void*>(&Hooked_HavokStep),          "HavokPhysicsManager::step");
    add(g_hHavokWakeup,        0x14052D750ULL, 0x14052D7B0ULL, reinterpret_cast<void*>(&Hooked_HavokWakeup),        "Havok::processDelayedWakeup");
    add(g_hHavokPrimary,       0x140531E50ULL, 0x140531EE3ULL, reinterpret_cast<void*>(&Hooked_HavokPrimary),       "Havok::stepPrimaryWorld");
    add(g_hHavokEffect,        0x140531A90ULL, 0x140531B0EULL, reinterpret_cast<void*>(&Hooked_HavokEffect),        "Havok::stepEffectWorld");
    add(g_hHavokAsync,         0x140530BC0ULL, 0x140530E94ULL, reinterpret_cast<void*>(&Hooked_HavokAsync),         "HavokJobRunner::stepMultithreaded");
    add(g_hHavokToi,           0x140E04A90ULL, 0x140E04E1CULL, reinterpret_cast<void*>(&Hooked_HavokToi),           "Havok::advanceToiEvents");
    add(g_hHavokRecollide,     0x140DFD660ULL, 0x140DFD67CULL, reinterpret_cast<void*>(&Hooked_HavokRecollide),     "Havok::recollideAfterToi", false);
    add(g_hDebrisUpdate,       0x1401D1FD0ULL, 0x1401D207EULL, reinterpret_cast<void*>(&Hooked_DebrisUpdate),       "DebrisManager::update");

    // Streaming, world, audio, locks, allocator.
    add(g_hCasBundleUpdate,    0x14017E920ULL, 0x14017E9E7ULL, reinterpret_cast<void*>(&Hooked_CasBundleUpdate),    "CasBundleReadManager::update");
    add(g_hTerrainChunkUpdate, 0x14060F000ULL, 0x14060F4D9ULL, reinterpret_cast<void*>(&Hooked_TerrainChunkUpdate), "TerrainChunkStreamer::update");
    add(g_hVisualTerrainJobs,  0x140628600ULL, 0x140628FA7ULL, reinterpret_cast<void*>(&Hooked_VisualTerrainJobs),  "VisualTerrain::createUpdateJobs");
    add(g_hTexPollUploads,     0x1405B2050ULL, 0x1405B22B3ULL, reinterpret_cast<void*>(&Hooked_TexPollUploads),     "TextureStreaming::pollCompletedUploads");
    add(g_hDxTexUpload,        0x1405F7D40ULL, 0x1405F8124ULL, reinterpret_cast<void*>(&Hooked_DxTexUpload),        "DxTextureUploader::processPendingUploads");
    add(g_hMeshPollReads,         0x1405DB360ULL, 0x1405DB37CULL, reinterpret_cast<void*>(&Hooked_MeshPollReads),         "MeshStreaming::pollCompletedReads");
    add(g_hMeshFlushReads,        0x1405BD1B0ULL, 0x1405BD4D3ULL, reinterpret_cast<void*>(&Hooked_MeshFlushReads),        "MeshStreaming::flushPendingMeshReads");
    add(g_hMeshCreateBuffers,     0x1405D5120ULL, 0x1405D528FULL, reinterpret_cast<void*>(&Hooked_MeshCreateBuffers),     "MeshLod::createBuffers");
    add(g_hShaderUpdateSolutions, 0x14060B010ULL, 0x14060B0B5ULL, reinterpret_cast<void*>(&Hooked_ShaderUpdateSolutions), "ShaderSystem::updateSurfaceSolutions");
    add(g_hAsyncIoService,        0x140124150ULL, 0x140124183ULL, reinterpret_cast<void*>(&Hooked_AsyncIoService),        "AsyncIoManager::serviceChannel");
    add(g_hDeferredCreate,        0x140271930ULL, 0x140271A27ULL, reinterpret_cast<void*>(&Hooked_DeferredCreate),        "DeferredMemberCreator::update");
    add(g_hDeferredDestroy,       0x140271A30ULL, 0x140271A4CULL, reinterpret_cast<void*>(&Hooked_DeferredDestroy),       "DeferredMemberDestroyer::update");
    add(g_hEnlightenUpdate,       0x14068E3A0ULL, 0x14068EF04ULL, reinterpret_cast<void*>(&Hooked_EnlightenUpdate),       "EnlightenRenderer::drawUpdate");
    add(g_hEnlightenSyncRadiosity,0x140696840ULL, 0x14069686BULL, reinterpret_cast<void*>(&Hooked_EnlightenSyncRadiosity),"EnlightenRuntime::syncRadiosityModifiers");
    add(g_hSoundUpdate,        0x14034B630ULL, 0x14034B662ULL, reinterpret_cast<void*>(&Hooked_SoundUpdate),        "SoundManager::update", false);
    add(g_hDacMixTick,         0x14101A450ULL, 0x14101A47FULL, reinterpret_cast<void*>(&Hooked_DacMixTick),         "Dac::mixTick");
    add(g_hSoundStreamPoolUpdate, 0x14108EA90ULL, 0x14108EAE2ULL, reinterpret_cast<void*>(&Hooked_SoundStreamPoolUpdate), "SoundStreamPoolManager::update");
    constexpr uint8_t kSigAudioCoreLock[16] = {
        0x48, 0x8B, 0x81, 0x00, 0x01, 0x00, 0x00, 0x48,
        0x85, 0xC0, 0x75, 0x0E, 0x48, 0x8B, 0x89, 0x18,
    };
    if (InstallLeafInlineHook(
            g_hAudioCoreLock,
            0x140FF3380ULL,
            reinterpret_cast<void*>(&Hooked_AudioCoreLock),
            "AudioCore::System::lock",
            kSigAudioCoreLock,
            sizeof(kSigAudioCoreLock))) {
        ++ok;
    }
    add(g_hClientInstallPending, 0x140282200ULL, 0x140282280ULL, reinterpret_cast<void*>(&Hooked_ClientInstallPending), "Client::installPendingLevel");
    add(g_hEntityWorldPreFrame,  0x1403AE810ULL, 0x1403AE868ULL, reinterpret_cast<void*>(&Hooked_EntityWorldPreFrame),  "EntityWorld::preFrameUpdate");
    add(g_hClientUpdateInput,    0x14027C3B0ULL, 0x14027C49CULL, reinterpret_cast<void*>(&Hooked_ClientUpdateInput),    "Client::updateInput");
    add(g_hClientStepSimTicks,   0x140282C70ULL, 0x140282DA2ULL, reinterpret_cast<void*>(&Hooked_ClientStepSimTicks),   "Client::stepSimulationTicks");
    add(g_hClientLevelPostFrame, 0x14027EB90ULL, 0x14027EC69ULL, reinterpret_cast<void*>(&Hooked_ClientLevelPostFrame), "ClientLevel::postFrameUpdate");
    add(g_hAcquireDxLock,      0x1405E4A40ULL, 0x1405E4A6DULL, reinterpret_cast<void*>(&Hooked_AcquireDxLock),      "Dx11RenderDevice::acquireThreadOwnership");
    add(g_hGeneralAlloc,       0x14074B4B0ULL, 0x14074B559ULL, reinterpret_cast<void*>(&Hooked_GeneralAlloc),       "GeneralAllocator::alloc");

    ru::events::SetAntiLagWaitWrapCallback(&WrapAntiLagWait);

    ru::log::Info("Profiler: installed %d engine probe hook(s).", ok);
}

uint32_t GetRenderThreadId() noexcept { return g_renderTid.load(std::memory_order_relaxed); }
uint32_t GetMainThreadId() noexcept { return g_mainTid.load(std::memory_order_relaxed); }
uint32_t GetServerJobThreadId() noexcept { return g_serverTid.load(std::memory_order_relaxed); }

} // namespace ru::profiler
