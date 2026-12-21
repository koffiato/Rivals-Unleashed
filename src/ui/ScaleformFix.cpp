// SPDX-License-Identifier: MIT
#include "ui/ScaleformFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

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
// 3. Context-Aware Scaleform GFxMovieRoot::Advance Pacing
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

// ============================================================================
// 4. RaceUI::drawFillBox (0x140867C60..0x140867DF1) & ThreatLocatorWidget::render
//    - Vertical hairline branch packs [y0, y0] via `unpcklps xmm2, xmm2` instead of [y0, y1]
//      using xmm9, yielding a zero-height quad. Fix lane 3 of xmm3 at 0x140867D0D.
//    - ThreatLocatorWidget::render_chunk2 overwrites scaled layout rect.y1 ([rsp+0x6C]) with
//      y0 + raw rear-view mirror RT pixel height (96px) at 0x1407AF6A3.
// ============================================================================

constexpr uintptr_t kAddrDrawFillBoxBegin       = 0x140867C60ULL;
constexpr uintptr_t kAddrDrawFillBoxEnd         = 0x140867DF1ULL;
constexpr uintptr_t kAddrDrawFillBoxVertSite    = 0x140867D0DULL;
constexpr uint8_t   kSigDrawFillBoxVert[7]      = {
    0x0F, 0x29, 0x5D, 0xD7, 0xFF, 0x50, 0x30, // movaps [rbp-0x29], xmm3; call qword ptr [rax+0x30]
};

constexpr uintptr_t kAddrThreatLocChunkBegin    = 0x1407AF618ULL;
constexpr uintptr_t kAddrThreatLocChunkEnd      = 0x1407AF891ULL;
constexpr uintptr_t kAddrThreatLocY1Store       = 0x1407AF6A3ULL;
constexpr uint8_t   kOrigThreatLocY1Store[6]    = { 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x6C }; // movss [rsp+0x6C], xmm0
constexpr uint8_t   kPatchThreatLocY1Nop[6]     = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };

// ============================================================================
// 5. BitmapSequence OOB crash & TruncatableTextField infinite loop
//    - ClientRaceUIElementBitmapSequenceEntity::render (0x1409119C0..0x140911AA8) reads
//      arr = [rsi+0x100], count = [arr-4], decrements count unconditionally (underflowing
//      to -1 when empty or NULL). Guard at 0x140911A10 and jump to stack-cookie epilogue 0x140911A86.
//    - ClientRaceUIElementTruncatableTextFieldEntity::syncTruncatedText (0x140915BC0..0x140915EF3)
//      loops stripping chars with '...' forever if box width < width('...'). Stop at 0x140915E9F
//      (after all temp string builders are freed) when iteration count >= 1023 or box width <= 0.
// ============================================================================

constexpr uintptr_t kAddrBitmapSeqBegin         = 0x1409119C0ULL;
constexpr uintptr_t kAddrBitmapSeqEnd           = 0x140911AA8ULL;
constexpr uintptr_t kAddrBitmapSeqReadSite      = 0x140911A10ULL;
constexpr uintptr_t kAddrBitmapSeqEpilogue      = 0x140911A86ULL;
constexpr uint8_t   kSigBitmapSeqRead[10]       = {
    0x48, 0x8B, 0x86, 0x00, 0x01, 0x00, 0x00, // mov rax, [rsi+0x100]
    0x8B, 0x58, 0xFC,                         // mov ebx, [rax-4]
};

constexpr uintptr_t kAddrTruncTextBegin         = 0x140915BC0ULL;
constexpr uintptr_t kAddrTruncTextEnd           = 0x140915EF3ULL;
constexpr uintptr_t kAddrTruncTextCmpSite       = 0x140915E9FULL;
constexpr uintptr_t kAddrTruncTextExit          = 0x140915EAFULL;
constexpr uint8_t   kSigTruncTextCmp[10]        = {
    0x0F, 0x2F, 0x30,                               // comiss xmm6, [rax]
    0x48, 0x8D, 0x1D, 0x71, 0x49, 0x14, 0x01,       // lea rbx, [rip+0x1144971]
};

// ============================================================================
// 6. UISystem::onViewportResize & UISystem::setSafeArea SmartRef UAF
//    Both functions release every SmartRef in the temporary fixed_vector<16>
//    returned by vt[+0x1D0] (getActiveScreenLayers) before invoking vt[0x20] /
//    vt[0x28] on element 0. Pin an owning ref to layer 0 across the call.
// ============================================================================

constexpr uintptr_t kAddrUiViewportResizeBegin  = 0x140355760ULL;
constexpr uintptr_t kAddrUiViewportResizeEnd    = 0x14035578EULL;
constexpr uint8_t   kSigUiViewportResize[16]    = {
    0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x57, 0x48, 0x81, 0xEC, 0xF8, 0x00, 0x00,
};

constexpr uintptr_t kAddrUiSetSafeAreaBegin     = 0x140359340ULL;
constexpr uintptr_t kAddrUiSetSafeAreaEnd       = 0x140359435ULL;
constexpr uint8_t   kSigUiSetSafeArea[16]       = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55,
    0x56, 0x57, 0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00,
};

// ============================================================================
// 7. UIRenderBackend state dirty bits, RT batch flush/guards & depth underflow
//    - applyRenderState_chunk1 (0x14065F79B..0x14065FB1C):
//      0x14065F960 tests 0x28 instead of 0x60 for m_blendOpColor/m_blendOpAlpha.
//      0x14065F9BF tests 0x5F000 instead of 0x7F000 (missing m_stencilPassOp bit 17).
//    - UIRenderer::setRenderTarget / popRenderTarget flush pending batch first and
//      guard empty RT stack on pop.
//    - UIRender::endDepthTestedUI skips decrement when depth counter <= 0.
// ============================================================================

constexpr uintptr_t kAddrUiApplyStateBegin      = 0x14065F79BULL;
constexpr uintptr_t kAddrUiApplyStateEnd        = 0x14065FB1CULL;
constexpr uintptr_t kAddrUiBlendDirtySite       = 0x14065F960ULL;
constexpr uintptr_t kAddrUiStencilDirtySite     = 0x14065F9BFULL;
constexpr uint8_t   kOrigUiBlendDirty[4]        = {0x40, 0xF6, 0xC6, 0x28};
constexpr uint8_t   kPatchUiBlendDirty[4]       = {0x40, 0xF6, 0xC6, 0x60};
constexpr uint8_t   kOrigUiStencilDirty[6]      = {0xF7, 0xC6, 0x00, 0xF0, 0x05, 0x00};
constexpr uint8_t   kPatchUiStencilDirty[6]     = {0xF7, 0xC6, 0x00, 0xF0, 0x07, 0x00};

constexpr uintptr_t kAddrUiFlushBatchBegin      = 0x140392EC0ULL;
constexpr uintptr_t kAddrUiFlushBatchEnd        = 0x140392F6CULL;
constexpr uint8_t   kSigUiFlushBatch[16]        = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x44, 0x0F,
    0xB7, 0x89, 0x34, 0x08, 0x00, 0x00, 0x48, 0x8B,
};

constexpr uintptr_t kAddrUiSetRtBegin           = 0x140399F20ULL;
constexpr uintptr_t kAddrUiSetRtEnd             = 0x140399FBBULL;
constexpr uint8_t   kSigUiSetRt[16]             = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x54,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48,
};

constexpr uintptr_t kAddrUiPopRtBegin           = 0x140395C80ULL;
constexpr uintptr_t kAddrUiPopRtEnd             = 0x140395D04ULL;
constexpr uint8_t   kSigUiPopRt[16]             = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x83, 0x81, 0x50, 0x08, 0x00,
};

constexpr uintptr_t kAddrUiEndDepthBegin        = 0x140390D20ULL;
constexpr uintptr_t kAddrUiEndDepthEnd          = 0x140390D3AULL;
constexpr uintptr_t kAddrUiEndDepthSite         = 0x140390D24ULL;
constexpr uintptr_t kAddrUiEndDepthEpilogue     = 0x140390D82ULL;
constexpr uint8_t   kSigUiEndDepth[12]          = {
    0xFF, 0x89, 0xC4, 0x08, 0x00, 0x00, 0x75, 0x56,
    0x48, 0x8B, 0x15, 0x15,
};

// ============================================================================
// 8. UIRenderBackend::uploadRingBuffers incremental WRITE_NO_OVERWRITE
//    Avoids re-uploading already-copied VB/IB prefix bytes when called multiple
//    times within the same frame.
// ============================================================================

constexpr uintptr_t kAddrUiUploadRingBegin      = 0x140662AA0ULL;
constexpr uintptr_t kAddrUiUploadRingEnd        = 0x140662ACFULL;
constexpr uint8_t   kSigUiUploadRing[16]        = {
    0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74,
    0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x80,
};
constexpr uintptr_t kGlobalUiSystemRenderPtr    = 0x141D3AD48ULL;
constexpr uintptr_t kGlobalDx11RenderDevicePtr  = 0x141D37498ULL;

using UiFlushBatchFn = void(__fastcall*)(void* uiRender);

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
ru::NoDestruct<SafetyHookMid> g_drawFillBoxVertHook{};
ru::NoDestruct<SafetyHookMid>    g_bitmapSeqGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_truncTextLoopGuardHook{};
ru::NoDestruct<SafetyHookInline> g_uiViewportResizeHook{};
ru::NoDestruct<SafetyHookInline> g_uiSetSafeAreaHook{};
ru::NoDestruct<SafetyHookInline> g_uiSetRtHook{};
ru::NoDestruct<SafetyHookInline> g_uiPopRtHook{};
ru::NoDestruct<SafetyHookMid>    g_uiEndDepthGuardHook{};
ru::NoDestruct<SafetyHookInline> g_uiUploadRingBuffersHook{};

std::atomic<uint32_t> g_activeScaleformCalls{0u};
std::atomic<bool>     g_gasHelpersVerified{false};
std::atomic<bool>     g_threatLocPatchApplied{false};
std::atomic<bool>     g_uiStateBlendPatchApplied{false};
std::atomic<bool>     g_uiStateStencilPatchApplied{false};
std::atomic<bool>     g_uiFlushBatchVerified{false};

// Render-thread-only tracking state (UISystemRender::renderScreens runs inside Dx11RenderDevice::m_ownershipMutex).
std::array<MovieAdvanceSlot, kMaxTrackedMovies> g_movieAdvanceSlots{};
uint64_t                                        g_movieUseSeq     = 0u;
int64_t                                         g_movieStaleTicks = 0;

// Render-thread-only ring-buffer upload tracker.
uintptr_t g_uiRingLastBackend  = 0u;
uint32_t  g_uiRingLastFrameIdx = 0xFFFFFFFFu;
uint32_t  g_uiRingUploadedVb   = 0u;
uint32_t  g_uiRingUploadedIb   = 0u;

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
        ru::state::IsGameplaySimActive() &&
        !ru::state::IsSimulationPaused() &&
        !ru::state::IsLoadingBurstWindowActive() &&
        ru::state::IsUiContextStateReady() &&
        !ru::state::IsInGarageOrHideout() &&
        !ru::state::IsDrivingMenuOpen() &&
        !ru::state::IsScreenFadeActiveCached() &&
        !ru::state::IsPhotoModeActive();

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

void OnDrawFillBoxVertMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    // xmm3 is [x0-3, y0, x1+4, y0] because 0x140867CF9 packed [y0, y0] instead of [y0, y1].
    ctx.xmm3.f32[3] = ctx.xmm9.f32[0];
}

void OnBitmapSeqReadGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    // Guard NULL array or count == 0 underflow before indexing bitmap sequence.
    uintptr_t arr = 0u;
    uint32_t count = 0u;
    if (!ru::seh::SafeReadPtr(ctx.rsi + 0x100ULL, arr) ||
        arr == 0u ||
        !ru::seh::SafeReadU32(arr - 4ULL, count) ||
        count == 0u) {
        ctx.rip = kAddrBitmapSeqEpilogue;
    }
}

void OnTruncTextLoopGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    // Break truncation loop safely after temp strings are destroyed when box cannot fit '...'.
    const uint32_t stripped = static_cast<uint32_t>(ctx.r14);
    const float maxWidth = ctx.xmm6.f32[0];
    if (stripped >= 1023u || !std::isfinite(maxWidth) || maxWidth <= 0.0f) {
        ctx.rip = kAddrTruncTextExit;
    }
}

struct ScopedPinnedUiScreen0 {
    uintptr_t pinned = 0u;

    explicit ScopedPinnedUiScreen0(void* uiSystem) noexcept {
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(uiSystem))) {
            return;
        }
        alignas(16) uint8_t vecBuf[0xA0]{};
        using GetLayersFn = void*(__fastcall*)(void*, void*);
        using ReleaseFn   = void(__fastcall*)(uintptr_t);
        __try {
            const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(uiSystem);
            if (!ru::seh::IsPlausibleUserPtr(vft)) {
                return;
            }
            const auto getLayers = *reinterpret_cast<const GetLayersFn*>(vft + 0x1D0ULL);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(getLayers))) {
                return;
            }
            getLayers(uiSystem, vecBuf);
            auto** begin = *reinterpret_cast<uintptr_t***>(vecBuf + 0x00ULL);
            auto** end   = *reinterpret_cast<uintptr_t***>(vecBuf + 0x08ULL);
            const uintptr_t inlineBase = reinterpret_cast<uintptr_t>(vecBuf + 0x20ULL);
            if (reinterpret_cast<uintptr_t>(begin) != inlineBase || end <= begin) {
                // Only handle inline <=16 layer vector to avoid leaking heap overflow storage.
                if (begin != nullptr && end > begin) {
                    const size_t count = static_cast<size_t>(end - begin);
                    if (count <= 64u) {
                        for (size_t i = 0u; i < count; ++i) {
                            const uintptr_t elem = reinterpret_cast<uintptr_t>(begin[i]);
                            if (ru::seh::IsPlausibleUserPtr(elem)) {
                                const uintptr_t evft = *reinterpret_cast<const uintptr_t*>(elem);
                                if (ru::seh::IsPlausibleUserPtr(evft)) {
                                    (*reinterpret_cast<const ReleaseFn*>(evft + 0x08ULL))(elem);
                                }
                            }
                        }
                    }
                }
                return;
            }
            const size_t count = static_cast<size_t>(end - begin);
            if (count > 16u) {
                return;
            }
            pinned = reinterpret_cast<uintptr_t>(begin[0]);
            for (size_t i = 1u; i < count; ++i) {
                const uintptr_t elem = reinterpret_cast<uintptr_t>(begin[i]);
                if (ru::seh::IsPlausibleUserPtr(elem)) {
                    const uintptr_t evft = *reinterpret_cast<const uintptr_t*>(elem);
                    if (ru::seh::IsPlausibleUserPtr(evft)) {
                        (*reinterpret_cast<const ReleaseFn*>(evft + 0x08ULL))(elem);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            pinned = 0u;
        }
    }

    ~ScopedPinnedUiScreen0() noexcept {
        if (pinned == 0u) {
            return;
        }
        using ReleaseFn = void(__fastcall*)(uintptr_t);
        __try {
            const uintptr_t evft = *reinterpret_cast<const uintptr_t*>(pinned);
            if (ru::seh::IsPlausibleUserPtr(evft)) {
                (*reinterpret_cast<const ReleaseFn*>(evft + 0x08ULL))(pinned);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
};

void __fastcall Hooked_UISystemOnViewportResize(void* self, int32_t x, int32_t y, int32_t w, int32_t h) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    ScopedPinnedUiScreen0 pin(self);
    if (*g_uiViewportResizeHook) {
        g_uiViewportResizeHook->call<void>(self, x, y, w, h);
    }
}

void __fastcall Hooked_UISystemSetSafeArea(void* self, float sx, float sy) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    ScopedPinnedUiScreen0 pin(self);
    if (*g_uiSetSafeAreaHook) {
        g_uiSetSafeAreaHook->call<void>(self, sx, sy);
    }
}

void __fastcall Hooked_UiSetRenderTarget(void* self, void* rt) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    if (self != nullptr && g_uiFlushBatchVerified.load(std::memory_order_acquire)) {
        reinterpret_cast<UiFlushBatchFn>(kAddrUiFlushBatchBegin)(self);
    }
    if (*g_uiSetRtHook) {
        g_uiSetRtHook->call<void>(self, rt);
    }
}

void __fastcall Hooked_UiPopRenderTarget(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    if (self == nullptr) {
        return;
    }
    if (g_uiFlushBatchVerified.load(std::memory_order_acquire)) {
        reinterpret_cast<UiFlushBatchFn>(kAddrUiFlushBatchBegin)(self);
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(self);
    uintptr_t begin = 0u;
    uintptr_t end   = 0u;
    if (!ru::seh::SafeReadPtr(addr + 0x848ULL, begin) ||
        !ru::seh::SafeReadPtr(addr + 0x850ULL, end) ||
        end <= begin) {
        return;
    }
    if (*g_uiPopRtHook) {
        g_uiPopRtHook->call<void>(self);
    }
}

void OnUiEndDepthTestedGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    uint32_t depth = 0u;
    if (!ru::seh::IsPlausibleUserPtr(ctx.rcx) ||
        !ru::seh::SafeReadU32(ctx.rcx + 0x8C4ULL, depth) ||
        static_cast<int32_t>(depth) <= 0) {
        ctx.rip = kAddrUiEndDepthEpilogue;
    }
}

void __fastcall Hooked_UiUploadRingBuffers(uintptr_t backend, uint32_t frameIdx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    if (!ru::seh::IsPlausibleUserPtr(backend)) {
        return;
    }

    uint8_t overflow = 0u;
    if (ru::seh::SafeReadU8(backend + 0xC63AULL, overflow) && overflow != 0u) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(backend + 0xC638ULL, 0u);
        return;
    }

    uintptr_t uiSys     = 0u;
    uintptr_t renderDev = 0u;
    uintptr_t devVtbl   = 0u;
    uintptr_t mapAddr   = 0u;
    uintptr_t unmapAddr = 0u;
    if (!ru::seh::SafeReadPtr(kGlobalUiSystemRenderPtr, uiSys) ||
        !ru::seh::IsPlausibleUserPtr(uiSys) ||
        !ru::seh::SafeReadPtr(kGlobalDx11RenderDevicePtr, renderDev) ||
        !ru::seh::IsPlausibleUserPtr(renderDev) ||
        !ru::seh::SafeReadPtr(renderDev, devVtbl) ||
        !ru::seh::IsPlausibleUserPtr(devVtbl) ||
        !ru::seh::SafeReadPtr(devVtbl + 0xB8ULL, mapAddr) ||
        !ru::seh::SafeReadPtr(devVtbl + 0xC0ULL, unmapAddr) ||
        !ru::seh::IsPlausibleUserPtr(mapAddr) ||
        !ru::seh::IsPlausibleUserPtr(unmapAddr)) {
        if (*g_uiUploadRingBuffersHook) {
            g_uiUploadRingBuffersHook->call<void>(backend, frameIdx);
        }
        return;
    }

    struct MappedSubresource {
        void*    pData;
        uint32_t rowPitch;
        uint32_t depthPitch;
    };
    using MapResourceFn   = void(__fastcall*)(uintptr_t dev, uintptr_t res, uint32_t subres, uint32_t mapType, MappedSubresource* outMapped);
    using UnmapResourceFn = void(__fastcall*)(uintptr_t dev, uintptr_t res, uint32_t subres);
    const auto mapFn      = reinterpret_cast<MapResourceFn>(mapAddr);
    const auto unmapFn    = reinterpret_cast<UnmapResourceFn>(unmapAddr);

    const bool     sameFrame = (backend == g_uiRingLastBackend && frameIdx == g_uiRingLastFrameIdx);
    const uint32_t slot      = frameIdx & 3u;

    auto uploadArena = [&](uintptr_t arenaPtr, uintptr_t gpuBuf, uint32_t& uploadedBytes) noexcept {
        if (!sameFrame) {
            uploadedBytes = 0u;
        }
        if (!ru::seh::IsPlausibleUserPtr(arenaPtr) || !ru::seh::IsPlausibleUserPtr(gpuBuf)) {
            return;
        }
        uintptr_t src      = 0u;
        uint32_t  capacity = 0u;
        uint32_t  used     = 0u;
        if (!ru::seh::SafeReadPtr(arenaPtr + 0x00ULL, src) ||
            !ru::seh::SafeReadU32(arenaPtr + 0x08ULL, capacity) ||
            !ru::seh::SafeReadU32(arenaPtr + 0x14ULL, used) ||
            capacity == 0u ||
            !ru::seh::IsPlausibleUserPtr(src)) {
            return;
        }
        const uint32_t clampedUsed = (std::min)(used, capacity);
        if (clampedUsed == 0u) {
            return;
        }
        if (clampedUsed < uploadedBytes) {
            uploadedBytes = 0u;
        }
        if (sameFrame && clampedUsed <= uploadedBytes) {
            return;
        }
        // VB/IB arenas use 1-byte and 2-byte alignment (0x140665E34/0x140665E80), so track
        // exact byte offsets rather than rounding uploadedBytes up to 16 bytes.
        const bool     useNoOverwrite = sameFrame && uploadedBytes > 0u && uploadedBytes < clampedUsed;
        const uint32_t mapType        = useNoOverwrite ? 5u : 4u; // WRITE_NO_OVERWRITE : WRITE_DISCARD
        const uint32_t offset         = useNoOverwrite ? uploadedBytes : 0u;
        const uint32_t copyBytes      = clampedUsed - offset;

        MappedSubresource mapped{};
        mapFn(renderDev, gpuBuf, 0u, mapType, &mapped);
        if (mapped.pData != nullptr) {
            std::memcpy(
                static_cast<uint8_t*>(mapped.pData) + offset,
                reinterpret_cast<const uint8_t*>(src) + offset,
                copyBytes);
            uploadedBytes = clampedUsed;
        }
        unmapFn(renderDev, gpuBuf, 0u);
    };

    uintptr_t vbArena = 0u;
    uintptr_t vbBuf   = 0u;
    uintptr_t ibArena = 0u;
    uintptr_t ibBuf   = 0u;
    (void)ru::seh::SafeReadPtr(uiSys + 0xB0ULL, vbArena);
    (void)ru::seh::SafeReadPtr(backend + static_cast<uintptr_t>(slot) * 8ULL + 0xC5F8ULL, vbBuf);
    uploadArena(vbArena, vbBuf, g_uiRingUploadedVb);

    (void)ru::seh::SafeReadPtr(uiSys + 0xB8ULL, ibArena);
    (void)ru::seh::SafeReadPtr(backend + static_cast<uintptr_t>(slot) * 8ULL + 0xC618ULL, ibBuf);
    uploadArena(ibArena, ibBuf, g_uiRingUploadedIb);

    g_uiRingLastBackend  = backend;
    g_uiRingLastFrameIdx = frameIdx;
    (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(backend + 0xC638ULL, 0u);
}


// slot height and fall back to dynamic per-frame tessellation or thrash the single atlas texture.
constexpr uintptr_t kAddrScaleformInitLoaderStates    = 0x140660410ULL;
constexpr uintptr_t kAddrScaleformInitLoaderStatesEnd = 0x14066068EULL;
constexpr uintptr_t kAddrScaleformMaxRasterMovSite    = 0x140660637ULL; // C7 41 38 00 00 80 3F (1.0f)
constexpr uintptr_t kAddrScaleformMaxRasterImmSite    = 0x14066063AULL; // 00 00 80 3F -> 00 00 A0 3F (1.25f)
constexpr uintptr_t kAddrScaleformSetTexConfig        = 0x140BD6850ULL;
constexpr uintptr_t kAddrScaleformSetTexConfigEnd     = 0x140BD694DULL;

constexpr uint8_t kExpectedScaleformMaxRasterImm[4] = { 0x00, 0x00, 0x80, 0x3F }; // 1.0f
constexpr uint8_t kPatchedScaleformMaxRasterImm[4]  = { 0x00, 0x00, 0xA0, 0x3F }; // 1.25f

struct ScaleformFontTexConfig {
    uint32_t textureWidth;
    uint32_t textureHeight;
    uint32_t maxNumTextures;
    uint32_t maxSlotHeight;
    uint32_t slotPadding;
    uint32_t texUpdWidth;
    uint32_t texUpdHeight;
};
static_assert(sizeof(ScaleformFontTexConfig) == 28);

ru::NoDestruct<SafetyHookInline> g_scaleformSetTexConfigHook{};
bool g_scaleformGlyphCacheHooked = false;
std::atomic<bool> g_scaleformMaxRasterPatchApplied{false};

void __fastcall Hooked_ScaleformSetTextureConfig(void* self, const ScaleformFontTexConfig* cfg) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeScaleformCalls);
    if (!*g_scaleformSetTexConfigHook) {
        return;
    }

    if (self && cfg &&
        cfg->textureWidth == 1024u &&
        cfg->textureHeight == 2048u &&
        cfg->maxNumTextures == 1u &&
        cfg->maxSlotHeight == 92u) {
        ScaleformFontTexConfig upgraded = *cfg;
        upgraded.textureWidth   = 2048u;
        upgraded.textureHeight  = 2048u;
        upgraded.maxNumTextures = 3u;
        upgraded.maxSlotHeight  = 184u;
        upgraded.texUpdWidth    = 512u;
        upgraded.texUpdHeight   = 512u;

        // Upgrade GFxFontCacheManager::MaxVectorCacheSize (+0x40, vanilla 512) before SetTextureConfig
        // mirrors it into impl+0xD68 at 0x140BD68C8.
        uint32_t curVecCache = 0u;
        const uintptr_t vecCacheAddr = reinterpret_cast<uintptr_t>(self) + 0x40ULL;
        if (ru::seh::SafeReadU32(vecCacheAddr, curVecCache) && curVecCache < 1024u) {
            (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(vecCacheAddr, 1024u);
        }

        ru::log::Info(
            "ScaleformFix: Upgraded Scaleform glyph cache 1024x2048x1 (slotH=92, upd=%ux%u) -> 2048x2048x3 (slotH=184, upd=512x512, vecCache=1024).",
            cfg->texUpdWidth,
            cfg->texUpdHeight);
        g_scaleformSetTexConfigHook->call<void>(self, &upgraded);
        return;
    }

    g_scaleformSetTexConfigHook->call<void>(self, cfg);
}

} // namespace

void InstallScaleformFix() {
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

    // 3. Context-aware 60 Hz driving HUD GFxMovieRoot::Advance pacing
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

    // 4. RaceUI::drawFillBox vertical hairline & ThreatLocatorWidget mirror height
    bool fillBoxOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrDrawFillBoxVertSite, kAddrDrawFillBoxBegin, kAddrDrawFillBoxEnd, "RaceUI::drawFillBox", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddMidVerified(
                g_drawFillBoxVertHook,
                kAddrDrawFillBoxVertSite,
                kSigDrawFillBoxVert,
                sizeof(kSigDrawFillBoxVert),
                &OnDrawFillBoxVertMid,
                "RaceUI::drawFillBox(VertHairline)")) {
            tx.Commit();
            fillBoxOk = true;
        }
    }

    bool threatLocOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrThreatLocY1Store, kAddrThreatLocChunkBegin, kAddrThreatLocChunkEnd, "ClientUIThreatLocatorWidget::render_chunk2", true)) {
        if (mem::PatchBytesVerified(
                kAddrThreatLocY1Store, kOrigThreatLocY1Store, kPatchThreatLocY1Nop, sizeof(kOrigThreatLocY1Store),
                "ThreatLocatorWidget rect.y1 nop")) {
            g_threatLocPatchApplied.store(true, std::memory_order_release);
            threatLocOk = true;
        }
    }
    log::Info("ScaleformFix: RaceUI layout fixes installed (drawFillBoxVert=%d, threatLocatorHeight=%d).", fillBoxOk ? 1 : 0, threatLocOk ? 1 : 0);

    // 5. BitmapSequence OOB crash & TruncatableTextField infinite loop
    bool bitmapSeqOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrBitmapSeqReadSite, kAddrBitmapSeqBegin, kAddrBitmapSeqEnd, "ClientRaceUIElementBitmapSequenceEntity::render", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddMidVerified(
                g_bitmapSeqGuardHook,
                kAddrBitmapSeqReadSite,
                kSigBitmapSeqRead,
                sizeof(kSigBitmapSeqRead),
                &OnBitmapSeqReadGuardMid,
                "BitmapSequence::render(EmptyGuard)")) {
            tx.Commit();
            bitmapSeqOk = true;
        }
    }

    bool truncTextOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrTruncTextCmpSite, kAddrTruncTextBegin, kAddrTruncTextEnd, "ClientRaceUIElementTruncatableTextFieldEntity::syncTruncatedText", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddMidVerified(
                g_truncTextLoopGuardHook,
                kAddrTruncTextCmpSite,
                kSigTruncTextCmp,
                sizeof(kSigTruncTextCmp),
                &OnTruncTextLoopGuardMid,
                "TruncatableTextField::syncTruncatedText(LoopCap)")) {
            tx.Commit();
            truncTextOk = true;
        }
    }
    log::Info("ScaleformFix: BitmapSequence/TruncatableTextField guards installed (bitmapSeq=%d, truncText=%d).", bitmapSeqOk ? 1 : 0, truncTextOk ? 1 : 0);

    // 6. UISystem::onViewportResize & setSafeArea SmartRef UAF
    bool resizeOk = false;
    if (hooks::VerifyFunctionPdataAndPrologue(
            kAddrUiViewportResizeBegin, kAddrUiViewportResizeEnd, kSigUiViewportResize, sizeof(kSigUiViewportResize),
            "UISystem::onViewportResize")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddInlineVerified(
                g_uiViewportResizeHook,
                kAddrUiViewportResizeBegin,
                kAddrUiViewportResizeEnd,
                kSigUiViewportResize,
                sizeof(kSigUiViewportResize),
                reinterpret_cast<void*>(&Hooked_UISystemOnViewportResize),
                "UISystem::onViewportResize(PinLayer0)",
                true)) {
            tx.Commit();
            resizeOk = true;
        }
    }

    bool safeAreaOk = false;
    if (hooks::VerifyFunctionPdataAndPrologue(
            kAddrUiSetSafeAreaBegin, kAddrUiSetSafeAreaEnd, kSigUiSetSafeArea, sizeof(kSigUiSetSafeArea),
            "UISystem::setSafeArea")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddInlineVerified(
                g_uiSetSafeAreaHook,
                kAddrUiSetSafeAreaBegin,
                kAddrUiSetSafeAreaEnd,
                kSigUiSetSafeArea,
                sizeof(kSigUiSetSafeArea),
                reinterpret_cast<void*>(&Hooked_UISystemSetSafeArea),
                "UISystem::setSafeArea(PinLayer0)",
                true)) {
            tx.Commit();
            safeAreaOk = true;
        }
    }
    log::Info("ScaleformFix: viewport/safe-area SmartRef guards installed (onViewportResize=%d, setSafeArea=%d).", resizeOk ? 1 : 0, safeAreaOk ? 1 : 0);

    // 7. UIRenderBackend state dirty bits, RT batch flush/guards & depth underflow
    bool uiBlendOk = false;
    bool uiStencilOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrUiBlendDirtySite, kAddrUiApplyStateBegin, kAddrUiApplyStateEnd, "UIRenderBackend::applyRenderState_chunk1", true)) {
        if (mem::PatchBytesVerified(
                kAddrUiBlendDirtySite, kOrigUiBlendDirty, kPatchUiBlendDirty, sizeof(kOrigUiBlendDirty),
                "UIRenderBackend blendOp dirty bits")) {
            g_uiStateBlendPatchApplied.store(true, std::memory_order_release);
            uiBlendOk = true;
        }
    }
    if (hooks::VerifyFunctionPdataContaining(
            kAddrUiStencilDirtySite, kAddrUiApplyStateBegin, kAddrUiApplyStateEnd, "UIRenderBackend::applyRenderState_chunk1", true)) {
        if (mem::PatchBytesVerified(
                kAddrUiStencilDirtySite, kOrigUiStencilDirty, kPatchUiStencilDirty, sizeof(kOrigUiStencilDirty),
                "UIRenderBackend stencilPassOp dirty bit")) {
            g_uiStateStencilPatchApplied.store(true, std::memory_order_release);
            uiStencilOk = true;
        }
    }

    const bool flushVerified = hooks::VerifyFunctionPdataAndPrologue(
        kAddrUiFlushBatchBegin, kAddrUiFlushBatchEnd, kSigUiFlushBatch, sizeof(kSigUiFlushBatch),
        "UIRender::flushBatch");
    g_uiFlushBatchVerified.store(flushVerified, std::memory_order_release);

    bool setRtOk = false;
    if (flushVerified &&
        hooks::VerifyFunctionPdataAndPrologue(
            kAddrUiSetRtBegin, kAddrUiSetRtEnd, kSigUiSetRt, sizeof(kSigUiSetRt),
            "UIRenderer::setRenderTarget")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddInlineVerified(
                g_uiSetRtHook, kAddrUiSetRtBegin, kAddrUiSetRtEnd, kSigUiSetRt, sizeof(kSigUiSetRt),
                reinterpret_cast<void*>(&Hooked_UiSetRenderTarget), "UIRenderer::setRenderTarget(Flush)", true)) {
            tx.Commit();
            setRtOk = true;
        }
    }

    bool popRtOk = false;
    if (hooks::VerifyFunctionPdataAndPrologue(
            kAddrUiPopRtBegin, kAddrUiPopRtEnd, kSigUiPopRt, sizeof(kSigUiPopRt),
            "UIRenderer::popRenderTarget")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddInlineVerified(
                g_uiPopRtHook, kAddrUiPopRtBegin, kAddrUiPopRtEnd, kSigUiPopRt, sizeof(kSigUiPopRt),
                reinterpret_cast<void*>(&Hooked_UiPopRenderTarget), "UIRenderer::popRenderTarget(Flush+Guard)", true)) {
            tx.Commit();
            popRtOk = true;
        }
    }

    bool endDepthOk = false;
    if (hooks::VerifyFunctionPdataContaining(
            kAddrUiEndDepthSite, kAddrUiEndDepthBegin, kAddrUiEndDepthEnd, "UIRender::endDepthTestedUI", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddMidVerified(
                g_uiEndDepthGuardHook, kAddrUiEndDepthSite, kSigUiEndDepth, sizeof(kSigUiEndDepth),
                &OnUiEndDepthTestedGuardMid, "UIRender::endDepthTestedUI(UnderflowGuard)")) {
            tx.Commit();
            endDepthOk = true;
        }
    }

    // 8. UIRenderBackend::uploadRingBuffers incremental WRITE_NO_OVERWRITE
    bool ringUploadOk = false;
    if (hooks::VerifyFunctionPdataAndPrologue(
            kAddrUiUploadRingBegin, kAddrUiUploadRingEnd, kSigUiUploadRing, sizeof(kSigUiUploadRing),
            "UIRenderBackend::uploadRingBuffers")) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddInlineVerified(
                g_uiUploadRingBuffersHook, kAddrUiUploadRingBegin, kAddrUiUploadRingEnd,
                kSigUiUploadRing, sizeof(kSigUiUploadRing),
                reinterpret_cast<void*>(&Hooked_UiUploadRingBuffers),
                "UIRenderBackend::uploadRingBuffers(Incremental)", true)) {
            tx.Commit();
            ringUploadOk = true;
        }
    }
    log::Info("ScaleformFix: UIRenderBackend fixes installed (blendBits=%d, stencilBit=%d, setRt=%d, popRt=%d, endDepth=%d, ringUpload=%d).",
              uiBlendOk ? 1 : 0, uiStencilOk ? 1 : 0, setRtOk ? 1 : 0, popRtOk ? 1 : 0,
              endDepthOk ? 1 : 0, ringUploadOk ? 1 : 0);

    // Upgrade Scaleform GFxFontCacheManager atlas & raster scale for 4K UI (2048x2048x3,
    // MaxSlotHeight=184, TexUpd=512x512, MaxVectorCacheSize=1024, MaxRasterScale=1.25f).
    if (!g_scaleformGlyphCacheHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigScaleformSetTexConfig[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
            0xEC, 0x50, 0x8B, 0x02, 0x48, 0x8B, 0xF9, 0x0F,
        };
        static constexpr uint8_t kSigScaleformInitLoaderStates[16] = {
            0x40, 0x53, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC,
            0x68, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF,
        };
        static constexpr uint8_t kSigScaleformMaxRasterMov[7] = {
            0xC7, 0x41, 0x38, 0x00, 0x00, 0x80, 0x3F, // mov dword ptr [rcx + 0x38], 0x3f800000 (1.0f)
        };

        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeScaleformCalls, 200);
        if (tx.AddInlineVerified(
                g_scaleformSetTexConfigHook,
                kAddrScaleformSetTexConfig,
                kAddrScaleformSetTexConfigEnd,
                kSigScaleformSetTexConfig,
                sizeof(kSigScaleformSetTexConfig),
                reinterpret_cast<void*>(&Hooked_ScaleformSetTextureConfig),
                "Scaleform::GFxFontCacheManager::SetTextureConfig",
                true)) {
            bool patchedRasterScale = false;
            if (ru::hooks::VerifyFunctionPdataAndPrologue(
                    kAddrScaleformInitLoaderStates,
                    kAddrScaleformInitLoaderStatesEnd,
                    kSigScaleformInitLoaderStates,
                    sizeof(kSigScaleformInitLoaderStates),
                    "UIScaleformRenderer::initLoaderStates",
                    true) &&
                ru::hooks::VerifyPrologueBytes(
                    kAddrScaleformMaxRasterMovSite,
                    kSigScaleformMaxRasterMov,
                    sizeof(kSigScaleformMaxRasterMov),
                    "UIScaleformRenderer::initLoaderStates MaxRasterScale")) {
                patchedRasterScale = tx.AddBytePatchVerified(
                    kAddrScaleformMaxRasterImmSite,
                    kExpectedScaleformMaxRasterImm,
                    kPatchedScaleformMaxRasterImm,
                    sizeof(kPatchedScaleformMaxRasterImm),
                    "Scaleform MaxRasterScale 1.0f -> 1.25f");
            }
            tx.Commit();
            g_scaleformGlyphCacheHooked = true;
            g_scaleformMaxRasterPatchApplied.store(patchedRasterScale, std::memory_order_release);
            ru::log::Info(
                "ScaleformFix: Installed Scaleform 4K glyph cache upgrade (SetTextureConfig=1, MaxRasterScale125=%d).",
                patchedRasterScale ? 1 : 0);
        } else {
            tx.Rollback();
            ru::log::Warn("ScaleformFix: Failed to hook Scaleform::GFxFontCacheManager::SetTextureConfig.");
        }
    }
}

} // namespace ru::ui
