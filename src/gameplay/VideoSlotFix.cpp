// SPDX-License-Identifier: MIT
#include "gameplay/VideoSlotFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Singletons.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::gameplay {
namespace {

constexpr uintptr_t kAddrVideoSlotStopAndDone     = 0x1403597C0ULL;
constexpr uintptr_t kAddrVideoSlotStopAndDoneEnd  = 0x140359977ULL;
constexpr uintptr_t kAddrVideoSlotUpdate          = 0x14035A740ULL;
constexpr uintptr_t kAddrVideoSlotUpdateEnd       = 0x14035A7DCULL;
constexpr uintptr_t kAddrVideoSlotRender          = 0x1403531A0ULL;
constexpr uintptr_t kAddrVideoSlotRenderEnd       = 0x140353227ULL;
constexpr uintptr_t kAddrVideoSlotRenderToRect    = 0x140353230ULL;
constexpr uintptr_t kAddrVideoSlotRenderToRectEnd = 0x1403533DAULL;
constexpr uintptr_t kAddrVideoSlotQueuePlay       = 0x140356120ULL;
constexpr uintptr_t kAddrVideoSlotQueuePlayEnd    = 0x140356351ULL;

// VideoSlot::stopAndFireDone acquires/releases Dx11RenderDevice thread ownership around
// delete slot->moviePlayer even though MoviePlayer teardown performs no ID3D11DeviceContext
// calls. Once g_videoSlotMovieCs serializes all VideoSlot entrypoints, skipping both calls
// removes main-thread stalls against Render Job1 and prevents AB-BA lock inversion.
constexpr uintptr_t kAddrVideoSlotStopAcquireOwnership = 0x14035980CULL;
constexpr uintptr_t kAddrVideoSlotStopReleaseOwnership = 0x14035983EULL;
constexpr uint8_t   kExpectedVideoSlotStopAcquireOwnership[13] = {
    0x48, 0x8B, 0x0D, 0x85, 0xDC, 0x9D, 0x01, // mov rcx, [g_dx11RenderDevicePtr]
    0x48, 0x8B, 0x01,                         // mov rax, [rcx]
    0xFF, 0x50, 0x30,                         // call [rax + 0x30]
};
constexpr uint8_t   kExpectedVideoSlotStopReleaseOwnership[13] = {
    0x48, 0x8B, 0x0D, 0x53, 0xDC, 0x9D, 0x01, // mov rcx, [g_dx11RenderDevicePtr]
    0x48, 0x8B, 0x01,                         // mov rax, [rcx]
    0xFF, 0x50, 0x38,                         // call [rax + 0x38]
};
constexpr uint8_t   kNop13[13] = {
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, // nop8
    0x0F, 0x1F, 0x44, 0x00, 0x00,                   // nop5
};

// Video teardown shutdown UAF fix (Client::~Client 0x140277489 -> MovieSubsystem::~MovieSubsystem):
// MoviePlayer::stop (0x1404C9F10) always passes async=true to MoviePlayer2::stop (0x140B99420) and
// queues a MovieAsyncUnloader (freed via 0x1404C7730 after 3 pumped frames). During exit
// ([0x141A7A134] != 0), Main::update has already stopped pumping messages, so MovieSubsystem::dtor
// (0x1404C7FE0) and SoundManager teardown free MovieFbmFileSystem/AudioCore under the live decode thread.
constexpr uintptr_t kGlobalGameShutdownFlag       = 0x141A7A134ULL;
constexpr uintptr_t kAddrMoviePlayerStopStart     = 0x1404C9F10ULL;
constexpr uintptr_t kAddrMoviePlayerStopEnd       = 0x1404CA05CULL;
constexpr uintptr_t kAddrMoviePlayerStopAsyncSite = 0x1404C9FF2ULL;
constexpr uintptr_t kAddrMoviePlayerStopCallSite  = 0x1404C9FF8ULL;
constexpr uintptr_t kAddrMovieAsyncUnloaderFree   = 0x1404C7730ULL;
constexpr uintptr_t kAddrMovieAsyncUnloaderFreeEnd = 0x1404C7764ULL;
constexpr uintptr_t kAddrMovieSubsystemDtor       = 0x1404C7FE0ULL;
constexpr uintptr_t kAddrMovieSubsystemDtorEnd    = 0x1404C8084ULL;
constexpr uintptr_t kAddrMoviePlayer2Stop         = 0x140B99420ULL;
constexpr uintptr_t kAddrMoviePlayer2StopEnd      = 0x140B9947AULL;

// Verified NFS14.exe v1.4.0.0 x64 MoviePlayer2::selectCurrentFrame (.pdata 0x140B99910..0x140B99C31).
// At 0x140B999D4, EA's 30 FPS anti-stutter hack increments targetFrame whenever it matches
// m_lastTargetFrameIndex (`if (targetFrame == prev) targetFrame++`). Above 30 FPS, consecutive
// render frames fall in the same 33.3 ms video bucket and repeatedly trigger +1, causing 1-2-1-2
// frame cadence judder and 16.7-50 ms video lead ahead of audio. Changing `jne +9` (0x75) at
// 0x140B999D6 to `jmp +9` (0xEB) keeps frame selection strictly locked to the audio/QPC clock.
constexpr uintptr_t kAddrMovieSelectCurrentFrame    = 0x140B99910ULL;
constexpr uintptr_t kAddrMovieSelectCurrentFrameEnd = 0x140B99C31ULL;
constexpr uintptr_t kAddrMovieCadenceBumpSite       = 0x140B999D4ULL;
constexpr uintptr_t kAddrMovieCadenceBumpJcc        = 0x140B999D6ULL;
constexpr uint8_t kSigMovieSelectCurrentFrame[16] = {
    0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x40,
};
constexpr uint8_t kExpectedMovieCadenceBump[13] = {
    0x3B, 0xC8,                         // cmp ecx, eax
    0x75, 0x09,                         // jne 0x140B999E1
    0x8D, 0x41, 0x01,                   // lea eax, [rcx + 1]
    0x89, 0x87, 0x20, 0x04, 0x00, 0x00, // mov [rdi + 0x420], eax
};
constexpr uint8_t kExpectedMovieCadenceJne[1] = { 0x75 };
constexpr uint8_t kPatchedMovieCadenceJmp[1]  = { 0xEB };

constexpr size_t kOffSlotStopGuard          = 0x00; // volatile long (atomic once-guard @ 0x1403597F2)
constexpr size_t kOffSlotMoviePlayer        = 0x08; // MoviePlayer* (@ 0x140359801)
constexpr size_t kOffSlotIsPlaying          = 0x10; // bool (@ 0x140359819)
constexpr size_t kOffSlotAllowSkip          = 0x13; // bool (@ 0x140355F1A)
constexpr size_t kOffSlotVideoIdCstr        = 0x20; // EastlString::mpBegin (@ 0x140353EF0 / 0x140359857)
constexpr size_t kOffSlotHasQueuedStart     = 0x98; // bool (@ 0x14035A769)
constexpr size_t kOffSlotHasStartedPlayback = 0xF0; // bool (@ 0x140356B23 / 0x140353201)

constexpr uint8_t kSigVideoSlotStopAndDone[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x57,
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48,
};
constexpr uint8_t kSigVideoSlotUpdate[15] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
};
constexpr uint8_t kSigVideoSlotRender[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x0F, 0xB6, 0x81, 0xF0, 0x00, 0x00,
};
constexpr uint8_t kSigVideoSlotRenderToRect[16] = {
    0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x80,
};
constexpr uint8_t kSigVideoSlotQueuePlay[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x83, 0xEC, 0x60, 0x48, 0xC7, 0x44, 0x24,
};
constexpr uint8_t kSigMoviePlayerStopAsync[11] = {
    0xB2, 0x01,                               // mov dl, 1
    0x48, 0x8B, 0x49, 0x10,                   // mov rcx, qword ptr [rcx + 0x10]
    0xE8, 0x23, 0xF4, 0x6C, 0x00,             // call MoviePlayer2::stop
};
constexpr uint8_t kSigMovieAsyncUnloaderFree[16] = {
    0x48, 0x85, 0xD2, 0x74, 0x2D, 0x48, 0x89, 0x5C,
    0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigMovieSubsystemDtor[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};
constexpr uint8_t kSigMoviePlayer2Stop[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0x81, 0x58, 0x04, 0x00, 0x00,
};

constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);
using FnVideoSlotStopDone = void(__fastcall*)(void* videoSlot, bool clearQueued);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

// Vanilla Frostbite VideoSlot::moviePlayer (+0x08) UAF race fix:
// VideoSlot::render (0x1403531A0, render thread) calls VideoSlot::stopAndFireDone (0x1403597C0),
// which runs RtlDeleteCriticalSection + free(moviePlayer) BEFORE nulling slot->moviePlayer (+0x08).
// Meanwhile VideoSlot::update (0x14035A740, main thread) reads slot->moviePlayer outside slot+0x30
// and enters moviePlayer->cs (+0x10), crashing at ntdll!RtlEnterCriticalSection (DebugInfo == NULL)
// at high FPS whenever any video finishes naturally (e.g. Rivals_Logo_Boot_Flow_G4 at t=9.5s).
// Serializing update / render / renderToRect / applyAspectViewport / stopAndFireDone / queuePlay
// with a re-entrant CRITICAL_SECTION fixes both render->stop vs main->update AND main->stop vs
// render->draw races. VideoSlot::stopAndFireDone's redundant Dx11RenderDevice ownership lock/unlock
// is patched out once this serializer is active, removing both main-thread stalls against the
// render thread and the AB-BA lock-order inversion between m_ownershipMutex and g_videoSlotMovieCs.
CRITICAL_SECTION                 g_videoSlotMovieCs{};
std::atomic<bool>                g_videoSlotMovieCsInit{false};
std::atomic<uint32_t>            g_activeVideoSlotCalls{0};
ru::NoDestruct<SafetyHookInline> g_videoSlotUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_videoSlotRenderHook{};
ru::NoDestruct<SafetyHookInline> g_videoSlotRenderToRectHook{};
constexpr uintptr_t kAddrVideoSlotApplyAspect    = 0x1403521C0ULL;
constexpr uintptr_t kAddrVideoSlotApplyAspectEnd = 0x14035231AULL;
constexpr uintptr_t kGlobalDx11RenderDevicePtr   = 0x141D37498ULL;
constexpr uint8_t   kSigVideoSlotApplyAspect[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x70, 0x0F, 0x29,
    0x74, 0x24, 0x60, 0x48, 0x8B, 0xD9, 0x48, 0x8B,
};

ru::NoDestruct<SafetyHookInline> g_videoSlotStopDoneHook{};
ru::NoDestruct<SafetyHookInline> g_videoSlotQueuePlayHook{};
ru::NoDestruct<SafetyHookInline> g_videoSlotApplyAspectHook{};
ru::NoDestruct<SafetyHookMid>    g_moviePlayerStopAsyncHook{};
ru::NoDestruct<SafetyHookInline> g_movieAsyncUnloaderFreeHook{};
ru::NoDestruct<SafetyHookInline> g_movieSubsystemDtorHook{};
std::atomic<bool>                g_movieCadencePatchApplied{false};
std::atomic<bool>                g_moviePlayer2StopVerified{false};

constexpr size_t kMaxTrackedMovieUnloaders = 16u;
SRWLOCK   g_pendingUnloadersLock = SRWLOCK_INIT;
uintptr_t g_pendingMovieUnloaders[kMaxTrackedMovieUnloaders]{};

void TrackPendingMovieUnloader(uintptr_t unloader) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(unloader)) {
        return;
    }
    AcquireSRWLockExclusive(&g_pendingUnloadersLock);
    size_t emptySlot = kMaxTrackedMovieUnloaders;
    for (size_t i = 0u; i < kMaxTrackedMovieUnloaders; ++i) {
        if (g_pendingMovieUnloaders[i] == unloader) {
            ReleaseSRWLockExclusive(&g_pendingUnloadersLock);
            return;
        }
        if (g_pendingMovieUnloaders[i] == 0ULL && emptySlot == kMaxTrackedMovieUnloaders) {
            emptySlot = i;
        }
    }
    if (emptySlot < kMaxTrackedMovieUnloaders) {
        g_pendingMovieUnloaders[emptySlot] = unloader;
    }
    ReleaseSRWLockExclusive(&g_pendingUnloadersLock);
}

void UntrackPendingMovieUnloader(uintptr_t unloader) noexcept {
    if (unloader == 0ULL) {
        return;
    }
    AcquireSRWLockExclusive(&g_pendingUnloadersLock);
    for (size_t i = 0u; i < kMaxTrackedMovieUnloaders; ++i) {
        if (g_pendingMovieUnloaders[i] == unloader) {
            g_pendingMovieUnloaders[i] = 0ULL;
        }
    }
    ReleaseSRWLockExclusive(&g_pendingUnloadersLock);
}


bool IsGameShuttingDownFlagSet() noexcept {
    return ru::frostbite::IsGameShuttingDownSeh();
}

struct ScopedCsLock {
    CRITICAL_SECTION* cs;
    explicit ScopedCsLock(CRITICAL_SECTION* c) noexcept : cs(c) {
        if (cs) {
            EnterCriticalSection(cs);
        }
    }
    ~ScopedCsLock() noexcept {
        if (cs) {
            LeaveCriticalSection(cs);
        }
    }
    ScopedCsLock(const ScopedCsLock&) = delete;
    ScopedCsLock& operator=(const ScopedCsLock&) = delete;
};

void __fastcall Hooked_VideoSlotUpdate(void* videoSlot) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (*g_videoSlotUpdateHook) {
        g_videoSlotUpdateHook->call<void>(videoSlot);
    }
}

void __fastcall Hooked_VideoSlotRender(void* videoSlot, void* renderCtx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (*g_videoSlotRenderHook) {
        g_videoSlotRenderHook->call<void>(videoSlot, renderCtx);
    }
}

void __fastcall Hooked_VideoSlotRenderToRect(
    void* videoSlot, void* renderCtx, void* uiRenderer, void* rect, const void* color) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (*g_videoSlotRenderToRectHook) {
        g_videoSlotRenderToRectHook->call<void>(videoSlot, renderCtx, uiRenderer, rect, color);
    }
}

bool IsScreenRectValidForAspectViewportSeh() noexcept {
    using GetScreenInfoFn = uintptr_t(__fastcall*)(uintptr_t, uint32_t);
    __try {
        const uintptr_t dev = *reinterpret_cast<const uintptr_t*>(kGlobalDx11RenderDevicePtr);
        if (!ru::seh::IsPlausibleUserPtr(dev)) {
            return false;
        }
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(dev);
        if (!ru::seh::IsPlausibleUserPtr(vft)) {
            return false;
        }
        const auto getScreenInfo = *reinterpret_cast<const GetScreenInfoFn*>(vft + 0x50ULL);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(getScreenInfo))) {
            return false;
        }
        const uintptr_t screenInfo = getScreenInfo(dev, 0u);
        if (!ru::seh::IsPlausibleUserPtr(screenInfo)) {
            return false;
        }
        const uint16_t width  = *reinterpret_cast<const uint16_t*>(screenInfo + 0x24ULL);
        const uint16_t height = *reinterpret_cast<const uint16_t*>(screenInfo + 0x26ULL);
        return width != 0u && height != 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall Hooked_VideoSlotApplyAspectViewport(void* videoSlot) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (videoSlot == nullptr) {
        return;
    }
    uintptr_t mpPtr = 0ULL;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(videoSlot) + kOffSlotMoviePlayer, mpPtr) ||
        mpPtr == 0ULL) {
        return;
    }
    // Avoid float division by zero when display height is 0 (e.g. minimized window).
    if (!IsScreenRectValidForAspectViewportSeh()) {
        return;
    }
    if (*g_videoSlotApplyAspectHook) {
        g_videoSlotApplyAspectHook->call<void>(videoSlot);
    }
}

void __fastcall Hooked_VideoSlotStopAndDone(void* videoSlot, bool clearQueued) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (*g_videoSlotStopDoneHook) {
        g_videoSlotStopDoneHook->call<void>(videoSlot, clearQueued);
    }
}

void __fastcall Hooked_VideoSlotQueuePlay(void* videoSlot, const void* msg) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    ScopedCsLock lock(g_videoSlotMovieCsInit.load(std::memory_order_acquire) ? &g_videoSlotMovieCs : nullptr);
    if (videoSlot != nullptr && msg != nullptr) {
        const auto slotAddr = reinterpret_cast<uintptr_t>(videoSlot);
        const auto msgAddr  = reinterpret_cast<uintptr_t>(msg);
        uint8_t isPlaying   = 0u;
        uint8_t togglePause = 0u;
        uintptr_t mpPtr     = 0ULL;
        if (ru::seh::SafeReadU8(slotAddr + kOffSlotIsPlaying, isPlaying) &&
            ru::seh::SafeReadU8(msgAddr + 0x8CULL, togglePause) &&
            isPlaying != 0u && togglePause != 0u &&
            (!ru::seh::SafeReadPtr(slotAddr + kOffSlotMoviePlayer, mpPtr) || mpPtr == 0ULL)) {
            return;
        }
    }
    if (*g_videoSlotQueuePlayHook) {
        g_videoSlotQueuePlayHook->call<void>(videoSlot, msg);
    }
}

void OnMoviePlayerStopAsyncMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    if (ctx.rbx != 0ULL) {
        TrackPendingMovieUnloader(ctx.rbx);
    }
    if (IsGameShuttingDownFlagSet()) {
        // Force synchronous blocking MoviePlayer2::stop(mp2, false) during shutdown so
        // MoviePlayer2 Decode Thread joins before MovieSubsystem and AudioCore tear down.
        // SafetyHook steals all 6 bytes at 0x1404C9FF2..0x1404C9FF7 (`mov dl, 1` +
        // `mov rcx, [rcx+0x10]`), so emulate the rcx load here and resume at 0x1404C9FF8
        // (`call MoviePlayer2::stop`), strictly past the overwritten E9 jump.
        uintptr_t mp2 = 0ULL;
        if (ctx.rcx != 0ULL && ru::seh::SafeReadPtr(ctx.rcx + 0x10ULL, mp2)) {
            ctx.rcx = mp2;
            ctx.rdx = 0ULL;
            ctx.rip = kAddrMoviePlayerStopCallSite;
        }
    }
}

void __fastcall Hooked_MovieAsyncUnloaderFinishAndFree(void* arena, void* unloader) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);
    UntrackPendingMovieUnloader(reinterpret_cast<uintptr_t>(unloader));
    if (*g_movieAsyncUnloaderFreeHook) {
        g_movieAsyncUnloaderFreeHook->call<void>(arena, unloader);
    }
}

void __fastcall Hooked_MovieSubsystemDtor(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVideoSlotCalls);

    uintptr_t pending[kMaxTrackedMovieUnloaders]{};
    size_t pendingCount = 0u;
    AcquireSRWLockExclusive(&g_pendingUnloadersLock);
    for (size_t i = 0u; i < kMaxTrackedMovieUnloaders; ++i) {
        if (g_pendingMovieUnloaders[i] != 0ULL) {
            pending[pendingCount++] = g_pendingMovieUnloaders[i];
            g_pendingMovieUnloaders[i] = 0ULL;
        }
    }
    ReleaseSRWLockExclusive(&g_pendingUnloadersLock);

    using FnMoviePlayer2Stop = uint8_t(__fastcall*)(void* mp2, uint8_t asyncFlag);
    const bool canCallMp2Stop = g_moviePlayer2StopVerified.load(std::memory_order_acquire);
    uint32_t drained = 0u;
    for (size_t i = 0u; i < pendingCount; ++i) {
        const uintptr_t unloader = pending[i];
        uintptr_t arena = 0ULL;
        uintptr_t movieDecoder = 0ULL;
        if (!ru::seh::SafeReadPtr(unloader + 0x08ULL, arena) ||
            !ru::seh::SafeReadPtr(unloader + 0x10ULL, movieDecoder)) {
            continue;
        }
        if (canCallMp2Stop && ru::seh::IsPlausibleUserPtr(movieDecoder)) {
            uintptr_t wrapper = 0ULL;
            uintptr_t mp2 = 0ULL;
            if (ru::seh::SafeReadPtr(movieDecoder + 0x08ULL, wrapper) &&
                ru::seh::IsPlausibleUserPtr(wrapper) &&
                ru::seh::SafeReadPtr(wrapper + 0x10ULL, mp2) &&
                ru::seh::IsPlausibleUserPtr(mp2)) {
                reinterpret_cast<FnMoviePlayer2Stop>(kAddrMoviePlayer2Stop)(
                    reinterpret_cast<void*>(mp2), 0u);
            }
        }
        if (ru::seh::IsPlausibleUserPtr(arena) && *g_movieAsyncUnloaderFreeHook) {
            g_movieAsyncUnloaderFreeHook->call<void>(
                reinterpret_cast<void*>(arena),
                reinterpret_cast<void*>(unloader));
            ++drained;
        }
    }
    if (drained > 0u) {
        log::Info("VideoSlotFix: synchronously drained %u pending MovieAsyncUnloader(s) before MovieSubsystem teardown.",
                  drained);
    }

    if (*g_movieSubsystemDtorHook) {
        g_movieSubsystemDtorHook->call<void>(self);
    }
}


} // namespace

void InstallVideoSlotFix() {
    // 6. Install VideoSlot moviePlayer lifetime serializer (fixes high-FPS UAF crash in VideoSlot::update)
    if (!g_videoSlotMovieCsInit.load(std::memory_order_acquire)) {
        if (InitializeCriticalSectionEx(&g_videoSlotMovieCs, 4000u, 0u)) {
            g_videoSlotMovieCsInit.store(true, std::memory_order_release);
        }
    }
    bool videoSlotRaceFixed = false;
    if (g_videoSlotMovieCsInit.load(std::memory_order_acquire)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeVideoSlotCalls, 200);
        if (tx.AddInlineVerified(
                g_videoSlotUpdateHook,
                kAddrVideoSlotUpdate,
                kAddrVideoSlotUpdateEnd,
                kSigVideoSlotUpdate,
                sizeof(kSigVideoSlotUpdate),
                reinterpret_cast<void*>(&Hooked_VideoSlotUpdate),
                "VideoSlot::update",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotRenderHook,
                kAddrVideoSlotRender,
                kAddrVideoSlotRenderEnd,
                kSigVideoSlotRender,
                sizeof(kSigVideoSlotRender),
                reinterpret_cast<void*>(&Hooked_VideoSlotRender),
                "VideoSlot::render",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotRenderToRectHook,
                kAddrVideoSlotRenderToRect,
                kAddrVideoSlotRenderToRectEnd,
                kSigVideoSlotRenderToRect,
                sizeof(kSigVideoSlotRenderToRect),
                reinterpret_cast<void*>(&Hooked_VideoSlotRenderToRect),
                "VideoSlot::renderToRect",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotStopDoneHook,
                kAddrVideoSlotStopAndDone,
                kAddrVideoSlotStopAndDoneEnd,
                kSigVideoSlotStopAndDone,
                sizeof(kSigVideoSlotStopAndDone),
                reinterpret_cast<void*>(&Hooked_VideoSlotStopAndDone),
                "VideoSlot::stopAndFireDone",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotApplyAspectHook,
                kAddrVideoSlotApplyAspect,
                kAddrVideoSlotApplyAspectEnd,
                kSigVideoSlotApplyAspect,
                sizeof(kSigVideoSlotApplyAspect),
                reinterpret_cast<void*>(&Hooked_VideoSlotApplyAspectViewport),
                "VideoSlot::applyAspectViewport",
                true) &&
            tx.AddInlineVerified(
                g_videoSlotQueuePlayHook,
                kAddrVideoSlotQueuePlay,
                kAddrVideoSlotQueuePlayEnd,
                kSigVideoSlotQueuePlay,
                sizeof(kSigVideoSlotQueuePlay),
                reinterpret_cast<void*>(&Hooked_VideoSlotQueuePlay),
                "VideoSlot::queuePlay",
                true)) {
            tx.Commit();
            videoSlotRaceFixed = true;
        }
    }

    bool videoStopLockSkipped = false;
    if (videoSlotRaceFixed) {
        ru::hooks::HookTransaction lockTx;
        if (lockTx.AddBytePatchVerified(
                kAddrVideoSlotStopAcquireOwnership,
                kExpectedVideoSlotStopAcquireOwnership,
                kNop13,
                sizeof(kNop13),
                "VideoSlot::stopAndFireDone skip acquireThreadOwnership") &&
            lockTx.AddBytePatchVerified(
                kAddrVideoSlotStopReleaseOwnership,
                kExpectedVideoSlotStopReleaseOwnership,
                kNop13,
                sizeof(kNop13),
                "VideoSlot::stopAndFireDone skip releaseThreadOwnership")) {
            lockTx.Commit();
            videoStopLockSkipped = true;
        }
    }

    bool movieShutdownFixed = false;
    {
        const bool mp2StopOk = ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrMoviePlayer2Stop,
            kAddrMoviePlayer2StopEnd,
            kSigMoviePlayer2Stop,
            sizeof(kSigMoviePlayer2Stop),
            "MoviePlayer2::stop",
            true);
        g_moviePlayer2StopVerified.store(mp2StopOk, std::memory_order_release);

        if (ru::hooks::VerifyFunctionPdataContaining(
                kAddrMoviePlayerStopAsyncSite,
                kAddrMoviePlayerStopStart,
                kAddrMoviePlayerStopEnd,
                "MoviePlayer::stop",
                true)) {
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeVideoSlotCalls, 200);
            if (tx.AddMidVerified(
                    g_moviePlayerStopAsyncHook,
                    kAddrMoviePlayerStopAsyncSite,
                    kSigMoviePlayerStopAsync,
                    sizeof(kSigMoviePlayerStopAsync),
                    &OnMoviePlayerStopAsyncMid,
                    "MoviePlayer::stop sync-on-shutdown") &&
                tx.AddInlineVerified(
                    g_movieAsyncUnloaderFreeHook,
                    kAddrMovieAsyncUnloaderFree,
                    kAddrMovieAsyncUnloaderFreeEnd,
                    kSigMovieAsyncUnloaderFree,
                    sizeof(kSigMovieAsyncUnloaderFree),
                    reinterpret_cast<void*>(&Hooked_MovieAsyncUnloaderFinishAndFree),
                    "MovieAsyncUnloader::finishAndFree",
                    true) &&
                tx.AddInlineVerified(
                    g_movieSubsystemDtorHook,
                    kAddrMovieSubsystemDtor,
                    kAddrMovieSubsystemDtorEnd,
                    kSigMovieSubsystemDtor,
                    sizeof(kSigMovieSubsystemDtor),
                    reinterpret_cast<void*>(&Hooked_MovieSubsystemDtor),
                    "MovieSubsystem::~MovieSubsystem",
                    true)) {
                tx.Commit();
                movieShutdownFixed = true;
            }
        }
    }

    bool movieCadenceFixed = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrMovieSelectCurrentFrame,
            kAddrMovieSelectCurrentFrameEnd,
            kSigMovieSelectCurrentFrame,
            sizeof(kSigMovieSelectCurrentFrame),
            "MoviePlayer2::selectCurrentFrame",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrMovieCadenceBumpSite,
            kExpectedMovieCadenceBump,
            sizeof(kExpectedMovieCadenceBump),
            "MoviePlayer2::selectCurrentFrame cadence bump")) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrMovieCadenceBumpJcc,
                kExpectedMovieCadenceJne,
                kPatchedMovieCadenceJmp,
                sizeof(kPatchedMovieCadenceJmp),
                "MoviePlayer2::selectCurrentFrame high-FPS cadence fix")) {
            tx.Commit();
            g_movieCadencePatchApplied.store(true, std::memory_order_release);
            movieCadenceFixed = true;
        }
    }
    log::Info("VideoSlotFix: Installed video lifetime and cadence hooks (VideoSlotUafFix=%d, VideoStopLockFix=%d, MovieShutdownFix=%d, MovieCadenceFix=%d).",
              videoSlotRaceFixed ? 1 : 0,
              videoStopLockSkipped ? 1 : 0,
              movieShutdownFixed ? 1 : 0,
              movieCadenceFixed ? 1 : 0);
}

} // namespace ru::gameplay
