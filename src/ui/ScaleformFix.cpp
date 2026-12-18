// SPDX-License-Identifier: MIT
#include "ui/ScaleformFix.h"

#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "gameplay/LoadingFix.h"
#include "gameplay/SinglePlayerPauseFix.h"
#include "photomode/PhotoMode.h"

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

namespace ru::ui {
namespace {

// ============================================================================
// 1. Scaleform::GASMovieClipProto::BeginGradientFillImpl (0x140C43EB0..0x140C44910)
//    - 16-bit vs 32-bit stop-count heap overflow: 0x140C44781 passes
//      movzx r8d, word ptr [r13+0x70] to GFxGradientData::ctor (wrapping mod
//      65536), while the fill loop at 0x140C44879 runs up to full 32-bit
//      dword ptr [r13+0x70].
//    - Sparse AS2 array NULL dereference: 0x140C447D9 / 0x140C447F7 /
//      0x140C4483B pass colors/alphas/ratios Elements[i] directly to
//      GASValue::ToUInt32 / ToNumber without checking Elements[i] != NULL or
//      verifying alphas/ratios lengths against colors->Size.
// ============================================================================

constexpr uintptr_t kAddrBeginGradBegin         = 0x140C43EB0ULL;
constexpr uintptr_t kAddrBeginGradEnd           = 0x140C44910ULL;
constexpr uintptr_t kAddrBeginGradAllocSite     = 0x140C44786ULL;
constexpr uintptr_t kAddrBeginGradLoopSite      = 0x140C447ADULL;
constexpr uintptr_t kAddrBeginGradLoopDone      = 0x140C44888ULL;

constexpr uintptr_t kAddrGasValueToUInt32       = 0x140C71020ULL;
constexpr uintptr_t kAddrGasValueToNumber       = 0x140C70060ULL;

constexpr uint8_t kSigBeginGradAlloc[14] = {
    0x41, 0x8B, 0xD4, 0x48, 0x8B, 0xC8, 0xE8, 0xEF,
    0xC3, 0xF9, 0xFF, 0x4C, 0x8B, 0xF0,
};

constexpr uint8_t kSigBeginGradLoop[14] = {
    0x41, 0x83, 0x7D, 0x70, 0x00, 0x0F, 0x8E, 0xD0,
    0x00, 0x00, 0x00, 0x49, 0x8B, 0xF7,
};

constexpr uint8_t kSigGasValueToUInt32[17] = {
    0x48, 0x83, 0xEC, 0x48, 0x80, 0x39, 0x04, 0x75,
    0x08, 0x8B, 0x41, 0x08, 0x48, 0x83, 0xC4, 0x48,
    0xC3,
};

constexpr uint8_t kSigGasValueToNumber[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x48, 0x8D, 0x68, 0xA1,
    0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00, 0x48,
};

using GasValueToUInt32Fn = uint32_t(__fastcall*)(const void* gasValue, void* env);
using GasValueToNumberFn = double(__fastcall*)(const void* gasValue, void* env);

// ============================================================================
// 2. Scaleform::GASActionBuffer::ProcessDeclDict (0x140C6BAD0..0x140C6BCEB)
//    0x140C6BBC7 calls GASStringManager::CreateString (unbounded strlen) on
//    actionData + ebx + 3 BEFORE 0x140C6BC10 checks ebx < actionEnd (esi),
//    causing an OOB read past the action buffer on unterminated strings.
// ============================================================================

constexpr uintptr_t kAddrDeclDictBegin          = 0x140C6BAD0ULL;
constexpr uintptr_t kAddrDeclDictEnd            = 0x140C6BCEBULL;
constexpr uintptr_t kAddrDeclDictLoopSite       = 0x140C6BBB0ULL;
constexpr uintptr_t kAddrDeclDictTruncError     = 0x140C6BC3CULL;

constexpr uint8_t kSigDeclDictLoop[15] = {
    0x44, 0x8D, 0x6B, 0x03, 0x4C, 0x03, 0xEF, 0x4D,
    0x8B, 0xC5, 0x48, 0x8D, 0x54, 0x24, 0x38,
};

// ============================================================================
// 3. Context-Aware Scaleform GFxMovieRoot::Advance Pacing (CPU-07)
//    UISystemRender::renderScreens (0x1406691A0..0x14066937F) runs on Render
//    Thread Job1 inside Dx11RenderDevice::m_ownershipMutex and calls
//    GFxMovieRoot::Advance(dt, 2) at 0x1406692D1 on every visual frame.
//    At >65 FPS during active live driving (never in Hideout, Command Post,
//    Pause/Map/Settings menus, Main Menu, Loading, Fade, or Photo Mode),
//    accumulate dt per GFxMovieRoot* to 60 Hz while keeping vt+0x1B8 and
//    GFxMovieRoot::Display() (0x14066931F) running every visual frame.
// ============================================================================

constexpr uintptr_t kAddrUiRenderScreensBegin   = 0x1406691A0ULL;
constexpr uintptr_t kAddrUiRenderScreensEnd     = 0x14066937FULL;
constexpr uintptr_t kAddrUiRenderAdvanceCall    = 0x1406692D1ULL; // call qword ptr [rdx + 0x128]
constexpr uintptr_t kAddrUiRenderAdvanceSkip    = 0x1406692D7ULL; // mov rcx, qword ptr [rdi]

constexpr uint8_t kSigUiRenderAdvanceCall[9] = {
    0xFF, 0x92, 0x28, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x0F,
};

constexpr size_t kMaxTrackedMovies          = 32u;
constexpr float  kPaceActivateDtMaxSec      = 1.0f / 65.0f;
constexpr float  kTargetDrivingAdvanceSec   = 1.0f / 60.0f;
constexpr float  kMaxFlushedAdvanceDtSec    = 0.1f;
constexpr double kMovieStaleGapSec          = 0.25;

struct MovieAdvanceSlot {
    uintptr_t movie       = 0u;
    float     accumDt     = 0.0f;
    int64_t   lastSeenQpc = 0;
    uint64_t  lastUseSeq  = 0u;
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid> g_beginGradAllocHook{};
ru::NoDestruct<SafetyHookMid> g_beginGradLoopHook{};
ru::NoDestruct<SafetyHookMid> g_declDictHook{};
ru::NoDestruct<SafetyHookMid> g_uiRenderAdvanceHook{};

std::atomic<uint32_t> g_activeScaleformCalls{0u};
std::atomic<bool>     g_gasHelpersVerified{false};

// Render-thread-only tracking state (UISystemRender::renderScreens runs inside Dx11RenderDevice::m_ownershipMutex).
std::array<MovieAdvanceSlot, kMaxTrackedMovies> g_movieAdvanceSlots{};
uint64_t                                        g_movieUseSeq     = 0u;
int64_t                                         g_movieStaleTicks = 0;

void OnBeginGradientAllocMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    if (!ru::seh::IsPlausibleUserPtr(ctx.r13)) {
        return;
    }
    int32_t rawStops = 0;
    if (!ru::seh::SafeReadI32(ctx.r13 + 0x70ULL, rawStops)) {
        return;
    }
    if (rawStops <= 0) {
        ctx.r8 = 0ULL;
    } else if (rawStops > 0xFFFF) {
        ctx.r8 = 0xFFFFULL;
    }
}

uint8_t ClampFloatToU8(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) {
        return 0u;
    }
    if (v >= 255.0f) {
        return 255u;
    }
    return static_cast<uint8_t>(static_cast<int32_t>(v));
}

void OnBeginGradientLoopMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    if (!g_gasHelpersVerified.load(std::memory_order_acquire)) {
        return;
    }

    const uintptr_t colorsObj = ctx.r13;
    const uintptr_t gradData  = ctx.r14;
    const uintptr_t fnCall    = ctx.rdi;
    if (!ru::seh::IsPlausibleUserPtr(colorsObj) ||
        !ru::seh::IsPlausibleUserPtr(gradData) ||
        !ru::seh::IsPlausibleUserPtr(fnCall)) {
        return;
    }

    int32_t colorsSize = 0;
    if (!ru::seh::SafeReadI32(colorsObj + 0x70ULL, colorsSize) || colorsSize <= 0) {
        ctx.rip = kAddrBeginGradLoopDone;
        return;
    }

    // SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
    constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);
    const uintptr_t     origRsp                = ctx.rsp + kSafetyHookMidRspShift;

    uintptr_t alphasObj = 0u;
    uintptr_t ratiosObj = 0u;
    uintptr_t envPtr    = 0u;
    uintptr_t records   = 0u;
    uint8_t   recLo     = 0u;
    uint8_t   recHi     = 0u;
    if (!ctx.rsp ||
        !ru::seh::SafeReadPtr(origRsp + 0x58ULL, alphasObj) ||
        !ru::seh::SafeReadPtr(origRsp + 0x68ULL, ratiosObj) ||
        !ru::seh::SafeReadPtr(fnCall + 0x30ULL, envPtr) ||
        !ru::seh::SafeReadPtr(gradData + 0x18ULL, records) ||
        !ru::seh::SafeReadU8(gradData + 0x12ULL, recLo) ||
        !ru::seh::SafeReadU8(gradData + 0x13ULL, recHi)) {
        return;
    }

    const uint32_t allocRecords = static_cast<uint32_t>(recLo) | (static_cast<uint32_t>(recHi) << 8);
    if (allocRecords == 0u || !ru::seh::IsPlausibleUserPtr(records)) {
        ctx.rip = kAddrBeginGradLoopDone;
        return;
    }

    uintptr_t colorsElems = 0u;
    uintptr_t alphasElems = 0u;
    uintptr_t ratiosElems = 0u;
    int32_t   alphasSize  = 0;
    int32_t   ratiosSize  = 0;
    if (!ru::seh::SafeReadPtr(colorsObj + 0x68ULL, colorsElems) ||
        !ru::seh::IsPlausibleUserPtr(colorsElems)) {
        ctx.rip = kAddrBeginGradLoopDone;
        return;
    }
    if (ru::seh::IsPlausibleUserPtr(alphasObj)) {
        (void)ru::seh::SafeReadI32(alphasObj + 0x70ULL, alphasSize);
        (void)ru::seh::SafeReadPtr(alphasObj + 0x68ULL, alphasElems);
    }
    if (ru::seh::IsPlausibleUserPtr(ratiosObj)) {
        (void)ru::seh::SafeReadI32(ratiosObj + 0x70ULL, ratiosSize);
        (void)ru::seh::SafeReadPtr(ratiosObj + 0x68ULL, ratiosElems);
    }

    const uint32_t count = (std::min)(static_cast<uint32_t>(colorsSize), allocRecords);
    const auto fnToUInt32 = reinterpret_cast<GasValueToUInt32Fn>(kAddrGasValueToUInt32);
    const auto fnToNumber = reinterpret_cast<GasValueToNumberFn>(kAddrGasValueToNumber);
    void* const env = reinterpret_cast<void*>(envPtr);

    for (uint32_t i = 0u; i < count; ++i) {
        uintptr_t colorVal = 0u;
        uintptr_t alphaVal = 0u;
        uintptr_t ratioVal = 0u;

        (void)ru::seh::SafeReadPtr(colorsElems + static_cast<uintptr_t>(i) * 8ULL, colorVal);
        if (static_cast<int32_t>(i) < alphasSize && ru::seh::IsPlausibleUserPtr(alphasElems)) {
            (void)ru::seh::SafeReadPtr(alphasElems + static_cast<uintptr_t>(i) * 8ULL, alphaVal);
        }
        if (static_cast<int32_t>(i) < ratiosSize && ru::seh::IsPlausibleUserPtr(ratiosElems)) {
            (void)ru::seh::SafeReadPtr(ratiosElems + static_cast<uintptr_t>(i) * 8ULL, ratioVal);
        }

        const uint32_t rgb = ru::seh::IsPlausibleUserPtr(colorVal)
            ? fnToUInt32(reinterpret_cast<const void*>(colorVal), env)
            : 0u;
        const double alphaNum = ru::seh::IsPlausibleUserPtr(alphaVal)
            ? fnToNumber(reinterpret_cast<const void*>(alphaVal), env)
            : 0.0;
        const double ratioNum = ru::seh::IsPlausibleUserPtr(ratioVal)
            ? fnToNumber(reinterpret_cast<const void*>(ratioVal), env)
            : 0.0;

        const uint8_t alphaByte = ClampFloatToU8(static_cast<float>(alphaNum) * 255.0f * 0.01f);
        const uint8_t ratioByte = ClampFloatToU8(static_cast<float>(ratioNum));
        const uint32_t argb     = (rgb & 0x00FFFFFFu) | (static_cast<uint32_t>(alphaByte) << 24);

        const uintptr_t recAddr = records + static_cast<uintptr_t>(i) * 8ULL;
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(recAddr + 0x00ULL, ratioByte);
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(recAddr + 0x04ULL, argb);
    }

    ctx.rip = kAddrBeginGradLoopDone;
}

void OnProcessDeclDictLoopMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    const uintptr_t bufBase = ctx.rdi;
    const uint32_t  cursor  = static_cast<uint32_t>(ctx.rbx & 0xFFFFFFFFULL);
    const uint32_t  endIdx  = static_cast<uint32_t>(ctx.rsi & 0xFFFFFFFFULL);

    if (!ru::seh::IsPlausibleUserPtr(bufBase) || cursor > endIdx) {
        ctx.rip = kAddrDeclDictTruncError;
        return;
    }

    // Verify a NUL terminator exists within vanilla's accepted action payload
    // range [cursor .. endIdx] (offset +3) before CreateString runs strlen().
    bool foundNul = false;
    for (uint32_t pos = cursor; pos <= endIdx; ++pos) {
        uint8_t ch = 0u;
        if (!ru::seh::SafeReadU8(bufBase + static_cast<uintptr_t>(pos) + 3ULL, ch)) {
            break;
        }
        if (ch == 0u) {
            foundNul = true;
            break;
        }
        if (pos == endIdx) {
            break;
        }
    }

    if (!foundNul) {
        ctx.rip = kAddrDeclDictTruncError;
    }
}

MovieAdvanceSlot* FindMovieAdvanceSlot(uintptr_t movie, bool& outIsNew) noexcept {
    outIsNew = false;
    MovieAdvanceSlot* freeSlot = nullptr;
    MovieAdvanceSlot* lruSlot  = &g_movieAdvanceSlots[0];
    for (auto& slot : g_movieAdvanceSlots) {
        if (slot.movie == movie) {
            return &slot;
        }
        if (slot.movie == 0u && freeSlot == nullptr) {
            freeSlot = &slot;
        }
        if (slot.lastUseSeq < lruSlot->lastUseSeq) {
            lruSlot = &slot;
        }
    }
    outIsNew = true;
    MovieAdvanceSlot* target = freeSlot ? freeSlot : lruSlot;
    *target                  = MovieAdvanceSlot{};
    target->movie            = movie;
    return target;
}

void OnUiRenderAdvanceMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);

    const uintptr_t movie = ctx.rcx;
    const float     dt    = ctx.xmm1.f32[0];
    if (!ru::seh::IsPlausibleUserPtr(movie) || !std::isfinite(dt) || dt <= 0.0f) {
        return;
    }

    LARGE_INTEGER qpcNow{};
    QueryPerformanceCounter(&qpcNow);
    const int64_t nowQpc = qpcNow.QuadPart;

    bool              isNew = false;
    MovieAdvanceSlot* slot  = FindMovieAdvanceSlot(movie, isNew);
    const bool        isStale =
        isNew ||
        (g_movieStaleTicks > 0 &&
         (nowQpc < slot->lastSeenQpc || (nowQpc - slot->lastSeenQpc) > g_movieStaleTicks));

    const bool pacingAllowed =
        (dt < kPaceActivateDtMaxSec) &&
        engine::IsGameplaySimActive() &&
        !engine::IsSimulationPaused() &&
        !gameplay::IsLoadingBurstWindowActive() &&
        gameplay::IsUiContextStateReady() &&
        !gameplay::IsInGarageOrHideout() &&
        !gameplay::IsDrivingMenuOpen() &&
        !gameplay::IsScreenFadeActiveCached() &&
        !photomode::IsPhotoModeActive();

    slot->lastSeenQpc = nowQpc;
    slot->lastUseSeq  = ++g_movieUseSeq;

    if (!pacingAllowed) {
        // Menus, Hideout, Command Post, Pause, Photo Mode, Loading, Fade, or <= 65 FPS:
        // flush any buffered driving delta and execute Advance at full native frame rate.
        if (!isStale && slot->accumDt > 0.0f) {
            ctx.xmm1.f32[0] = (std::min)(slot->accumDt + dt, kMaxFlushedAdvanceDtSec);
        }
        slot->accumDt = 0.0f;
        return;
    }

    if (isStale) {
        // Newly spawned or recently reactivated movie: always run its initial Advance
        // immediately so frame-0 timeline initialization never blanks for a frame.
        slot->accumDt = 0.0f;
        return;
    }

    slot->accumDt += dt;
    if (slot->accumDt < kTargetDrivingAdvanceSec) {
        // Skip GFxMovieRoot::Advance; UISystemRender still runs vt+0x1B8 and Display().
        ctx.rip = kAddrUiRenderAdvanceSkip;
        return;
    }

    ctx.xmm1.f32[0] = (std::min)(slot->accumDt, kMaxFlushedAdvanceDtSec);
    slot->accumDt   = 0.0f;
}

} // namespace

void InstallScaleformFixes() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // 1. Scaleform::GASMovieClipProto::BeginGradientFillImpl overflow + sparse NULL fix
    const bool helpersOk =
        mem::IsMemoryReadable(kAddrGasValueToUInt32, sizeof(kSigGasValueToUInt32)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrGasValueToUInt32), kSigGasValueToUInt32, sizeof(kSigGasValueToUInt32)) == 0 &&
        mem::IsMemoryReadable(kAddrGasValueToNumber, sizeof(kSigGasValueToNumber)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrGasValueToNumber), kSigGasValueToNumber, sizeof(kSigGasValueToNumber)) == 0;

    if (helpersOk &&
        hooks::VerifyFunctionPdataContaining(kAddrBeginGradAllocSite, kAddrBeginGradBegin, kAddrBeginGradEnd, "Scaleform::BeginGradientFillImpl", true)) {
        g_gasHelpersVerified.store(true, std::memory_order_release);
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddMidVerified(g_beginGradAllocHook, kAddrBeginGradAllocSite, kSigBeginGradAlloc, sizeof(kSigBeginGradAlloc), &OnBeginGradientAllocMid, "Scaleform::BeginGradientFillImpl(AllocCap)") &&
            tx.AddMidVerified(g_beginGradLoopHook, kAddrBeginGradLoopSite, kSigBeginGradLoop, sizeof(kSigBeginGradLoop), &OnBeginGradientLoopMid, "Scaleform::BeginGradientFillImpl(SafeLoop)")) {
            tx.Commit();
            log::Info("ScaleformFix: installed BeginGradientFillImpl stop-count overflow and sparse-array NULL guards.");
        }
    }

    // 2. Scaleform::GASActionBuffer::ProcessDeclDict pre-CreateString bounds check
    if (hooks::VerifyFunctionPdataContaining(kAddrDeclDictLoopSite, kAddrDeclDictBegin, kAddrDeclDictEnd, "Scaleform::ProcessDeclDict", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddMidVerified(g_declDictHook, kAddrDeclDictLoopSite, kSigDeclDictLoop, sizeof(kSigDeclDictLoop), &OnProcessDeclDictLoopMid, "Scaleform::ProcessDeclDict(NulBounds)")) {
            tx.Commit();
            log::Info("ScaleformFix: installed GASActionBuffer::ProcessDeclDict pre-CreateString NUL/bounds guard.");
        }
    }

    // 3. Context-aware 60 Hz driving HUD GFxMovieRoot::Advance pacing (CPU-07)
    LARGE_INTEGER qpcFreq{};
    if (QueryPerformanceFrequency(&qpcFreq) && qpcFreq.QuadPart > 0) {
        g_movieStaleTicks = static_cast<int64_t>(static_cast<double>(qpcFreq.QuadPart) * kMovieStaleGapSec);
    } else {
        g_movieStaleTicks = 0;
    }
    g_movieAdvanceSlots.fill(MovieAdvanceSlot{});
    g_movieUseSeq = 0u;

    if (hooks::VerifyFunctionPdataContaining(
            kAddrUiRenderAdvanceCall, kAddrUiRenderScreensBegin, kAddrUiRenderScreensEnd, "UISystemRender::renderScreens", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddMidVerified(
                g_uiRenderAdvanceHook,
                kAddrUiRenderAdvanceCall,
                kSigUiRenderAdvanceCall,
                sizeof(kSigUiRenderAdvanceCall),
                &OnUiRenderAdvanceMid,
                "UISystemRender::renderScreens(AdvancePace)")) {
            tx.Commit();
            log::Info("ScaleformFix: installed context-aware 60 Hz driving HUD GFxMovieRoot::Advance pacing (menus stay native FPS).");
        }
    }
}

void ShutdownScaleformFixes() {
    if (*g_uiRenderAdvanceHook) (void)g_uiRenderAdvanceHook->disable();
    if (*g_declDictHook)        (void)g_declDictHook->disable();
    if (*g_beginGradLoopHook)   (void)g_beginGradLoopHook->disable();
    if (*g_beginGradAllocHook)  (void)g_beginGradAllocHook->disable();

    if (hooks::DrainActiveCalls(g_activeScaleformCalls, 250)) {
        if (*g_uiRenderAdvanceHook) g_uiRenderAdvanceHook->reset();
        if (*g_declDictHook)        g_declDictHook->reset();
        if (*g_beginGradLoopHook)   g_beginGradLoopHook->reset();
        if (*g_beginGradAllocHook)  g_beginGradAllocHook->reset();
        g_gasHelpersVerified.store(false, std::memory_order_release);
        g_movieAdvanceSlots.fill(MovieAdvanceSlot{});
        g_movieUseSeq = 0u;
    } else {
        log::Warn("ScaleformFix: shutdown drain timed out; retaining disabled trampolines.");
    }
}

} // namespace ru::ui
