// SPDX-License-Identifier: MIT
#include "audio/EaAudioCoreFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace ru::audio {
namespace {

// ============================================================================
// 1. EAAudioCore Decoder Ring-Queue NULL Deref (4 codecs) & Esp0 Sign Extension
//    All four block decoders (Pcm32LE 0x14102CA50, Ealayer3/Xas 0x14102CCA0,
//    Esp0 0x14102CE40, Pcm32BE 0x14102D240) set the popped ring-entry pointer
//    to NULL when samples == 0 and jump directly to `cmp byte ptr [reg+0x2C]`,
//    crashing at 0x000000000000002C.
//    Additionally, Esp0Decoder::decodeBlock @ 0x14102CFAB reads the unsigned
//    1-byte Speex packet length with `movsx` (0F BE 1A) instead of `movzx`
//    (0F B6 1A), rewinding m_streamByteOffset backwards for packets >= 128 B.
// ============================================================================

constexpr uintptr_t kAddrEsp0MovsxBegin         = 0x14102CF2EULL;
constexpr uintptr_t kAddrEsp0MovsxEnd           = 0x14102D034ULL;
constexpr uintptr_t kAddrEsp0MovsxSite          = 0x14102CFABULL;
constexpr uint8_t   kExpectedEsp0Movsx[3]       = {0x0F, 0xBE, 0x1A}; // movsx ebx, byte ptr [rdx]
constexpr uint8_t   kPatchedEsp0Movzx[3]        = {0x0F, 0xB6, 0x1A}; // movzx ebx, byte ptr [rdx]

constexpr uintptr_t kAddrDec1Begin              = 0x14102CA5DULL;
constexpr uintptr_t kAddrDec1End                = 0x14102CB18ULL;
constexpr uintptr_t kAddrDec1NullSite           = 0x14102CAB1ULL;
constexpr uintptr_t kAddrDec1CleanRet           = 0x14102CC19ULL;
constexpr uint8_t   kSigDec1Null[14] = {
    0x44, 0x38, 0x79, 0x2C, 0x75, 0x0C, 0x4C, 0x89,
    0x7B, 0x58, 0x4C, 0x89, 0x7B, 0x60,
};

constexpr uintptr_t kAddrDec2Begin              = 0x14102CCA0ULL;
constexpr uintptr_t kAddrDec2End                = 0x14102CE32ULL;
constexpr uintptr_t kAddrDec2NullSite           = 0x14102CCF7ULL;
constexpr uintptr_t kAddrDec2CleanRet           = 0x14102CE23ULL;
constexpr uint8_t   kSigDec2Null[14] = {
    0x40, 0x38, 0x77, 0x2C, 0x75, 0x0C, 0x48, 0x8D,
    0x4B, 0x58, 0xE8, 0xAA, 0x81, 0xFF,
};

constexpr uintptr_t kAddrEsp0NullBegin          = 0x14102CE4FULL;
constexpr uintptr_t kAddrEsp0NullEnd            = 0x14102CF2EULL;
constexpr uintptr_t kAddrEsp0NullSite           = 0x14102CEABULL;
constexpr uintptr_t kAddrEsp0CleanRet           = 0x14102D034ULL;
constexpr uint8_t   kSigEsp0Null[14] = {
    0x44, 0x38, 0x71, 0x2C, 0x75, 0x21, 0x4C, 0x89,
    0x77, 0x58, 0x4C, 0x89, 0x77, 0x60,
};

constexpr uintptr_t kAddrDec4Begin              = 0x14102D253ULL;
constexpr uintptr_t kAddrDec4End                = 0x14102D30EULL;
constexpr uintptr_t kAddrDec4NullSite           = 0x14102D29AULL;
constexpr uintptr_t kAddrDec4CleanRet           = 0x14102D503ULL;
constexpr uint8_t   kSigDec4Null[14] = {
    0x40, 0x38, 0x69, 0x2C, 0x75, 0x0B, 0x48, 0x89,
    0x6B, 0x58, 0x48, 0x89, 0x6B, 0x60,
};

// ============================================================================
// 2. fb::SoundScopeManager::setScopeStrategy NULL Deref & update Data Race
//    - setScopeStrategy (0x1410861E1): explicitly null-checks rbp before
//      lock inc [rbp+8], then unconditionally reads [rbp+0x18].
//    - update (0x14108E2A5..0x14108E2B1): adds dt to m_elapsedSec (+0x68)
//      BEFORE acquiring ScopeCS (0x14108E2B6), racing with registerPatch and
//      empty-scope reset inside ScopeCS. NOPing the unlocked add and running it
//      at 0x14108E2BC (inside ScopeCS, using preserved rsi=this, xmm6=dt)
//      eliminates the race cleanly.
// ============================================================================

constexpr uintptr_t kAddrSetStrategyBegin       = 0x14108615AULL;
constexpr uintptr_t kAddrSetStrategyEnd         = 0x14108624BULL;
constexpr uintptr_t kAddrSetStrategySite        = 0x1410861E1ULL;
constexpr uintptr_t kAddrSetStrategyCleanRet    = 0x1410863DEULL;
constexpr uint8_t   kSigSetStrategy[17] = {
    0x66, 0x89, 0x5F, 0x48, 0xB8, 0xFE, 0xFF, 0x00,
    0x00, 0x4C, 0x8D, 0x4F, 0x28, 0x66, 0x21, 0x47,
    0x4A,
};

constexpr uintptr_t kAddrScopeUpdateBegin       = 0x14108E260ULL;
constexpr uintptr_t kAddrScopeUpdateEnd         = 0x14108EA87ULL;
constexpr uintptr_t kAddrScopeUpdateNopSite     = 0x14108E2A5ULL;
constexpr uintptr_t kAddrScopeUpdateCsSite      = 0x14108E2BCULL;

constexpr uint8_t kExpectedScopeUpdateUnlocked[13] = {
    0x0F, 0x28, 0xC1,                   // movaps xmm0, xmm1
    0xF3, 0x0F, 0x58, 0x41, 0x68,       // addss xmm0, dword ptr [rcx + 0x68]
    0xF3, 0x0F, 0x11, 0x41, 0x68,       // movss dword ptr [rcx + 0x68], xmm0
};
constexpr uint8_t kPatchedScopeUpdateNop13[13] = {
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90, 0x90,
};
constexpr uint8_t kSigScopeUpdateCsSite[14] = {
    0x45, 0x33, 0xF6, 0x41, 0x8B, 0xDE, 0x48, 0x8B,
    0x4E, 0x40, 0x48, 0x8D, 0x7E, 0x38,
};

// ============================================================================
// 3. HwStreamSpsReader::ctor NULL fileName Guard & FftConvolutionReverb OOM
//    - HwStreamSpsReader::ctor (0x141044701): lacks NULL check on
//      params->fileName (+0x30) when m_copyFileName (+0x71) is set (unlike
//      m_copyAllocName right below it), crashing in the inline strlen loop.
//    - FftConvolutionReverb::growSignalIRBuffer (0x1410173D5): passes NULL
//      allocation straight into memcpy on OOM instead of keeping old buffer.
// ============================================================================

constexpr uintptr_t kAddrSpsCtorBegin           = 0x141044670ULL;
constexpr uintptr_t kAddrSpsCtorEnd             = 0x1410447BAULL;
constexpr uintptr_t kAddrSpsCtorSite            = 0x141044701ULL;
constexpr uint8_t   kSigSpsCtor[14] = {
    0x4C, 0x89, 0x4E, 0x20, 0x48, 0x89, 0x4E, 0x50,
    0x89, 0x4E, 0x58, 0x38, 0x4E, 0x71,
};

constexpr uintptr_t kAddrFftGrowBegin           = 0x1410173C5ULL;
constexpr uintptr_t kAddrFftGrowEnd             = 0x141017498ULL;
constexpr uintptr_t kAddrFftGrowSite            = 0x1410173D5ULL;
constexpr uintptr_t kAddrFftGrowCleanRet        = 0x141017498ULL;
constexpr uint8_t   kSigFftGrow[14] = {
    0x8B, 0x53, 0x58, 0x4C, 0x8B, 0xF0, 0x85, 0xD2,
    0x7E, 0x1F, 0x44, 0x8B, 0x83, 0xA0,
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookMid> g_dec1NullHook{};
ru::NoDestruct<SafetyHookMid> g_dec2NullHook{};
ru::NoDestruct<SafetyHookMid> g_esp0NullHook{};
ru::NoDestruct<SafetyHookMid> g_dec4NullHook{};
ru::NoDestruct<SafetyHookMid> g_setStrategyHook{};
ru::NoDestruct<SafetyHookMid> g_scopeUpdateCsHook{};
ru::NoDestruct<SafetyHookMid> g_spsCtorHook{};
ru::NoDestruct<SafetyHookMid> g_fftGrowHook{};

std::atomic<uint32_t> g_activeAudioCoreCalls{0u};
std::atomic<bool>     g_esp0MovzxApplied{false};
std::atomic<bool>     g_scopeUpdateNopApplied{false};

void OnDec1NullMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    if (ctx.rcx != 0ULL) {
        return;
    }
    const uintptr_t rbx = ctx.rbx;
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rbx + 0x58ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rbx + 0x60ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(rbx + 0x68ULL, 0u);

    uintptr_t savedR13 = 0u;
    uintptr_t savedR14 = 0u;
    uintptr_t savedR15 = 0u;
    if (ru::seh::SafeReadPtr(ctx.rsp + 0x60ULL, savedR13) &&
        ru::seh::SafeReadPtr(ctx.rsp + 0x68ULL, savedR14) &&
        ru::seh::SafeReadPtr(ctx.rsp + 0x20ULL, savedR15)) {
        ctx.r13 = savedR13;
        ctx.r14 = savedR14;
        ctx.r15 = savedR15;
    }
    ctx.rax = 0ULL;
    ctx.rip = kAddrDec1CleanRet;
}

void OnDec2NullMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    if (ctx.rdi != 0ULL) {
        return;
    }
    const uintptr_t rbx = ctx.rbx;
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rbx + 0x990ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rbx + 0x998ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(rbx + 0x9A0ULL, 0u);

    uintptr_t savedRbp = 0u;
    uintptr_t savedRsi = 0u;
    if (ru::seh::SafeReadPtr(ctx.rsp + 0x58ULL, savedRbp) &&
        ru::seh::SafeReadPtr(ctx.rsp + 0x60ULL, savedRsi)) {
        ctx.rbp = savedRbp;
        ctx.rsi = savedRsi;
    }
    ctx.rax = 0ULL;
    ctx.rip = kAddrDec2CleanRet;
}

void OnEsp0NullMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    if (ctx.rcx != 0ULL) {
        return;
    }
    const uintptr_t rdi = ctx.rdi;
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rdi + 0x58ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rdi + 0x60ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(rdi + 0x6CULL, 0u);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(rdi + 0x70ULL, 0u);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(rdi + 0x74ULL, 0u);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(rdi + 0x80ULL, 0u);

    ctx.rbp = 0ULL;
    ctx.r12 = 0ULL;
    ctx.r14 = 0ULL;
    ctx.rip = kAddrEsp0CleanRet;
}

void OnDec4NullMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    if (ctx.rcx != 0ULL) {
        return;
    }
    const uintptr_t rbx = ctx.rbx;
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rbx + 0x58ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rbx + 0x60ULL, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(rbx + 0x68ULL, 0u);

    uintptr_t savedRbp = 0u;
    uintptr_t savedR14 = 0u;
    if (ru::seh::SafeReadPtr(ctx.rsp + 0x40ULL, savedRbp) &&
        ru::seh::SafeReadPtr(ctx.rsp + 0x28ULL, savedR14)) {
        ctx.rbp = savedRbp;
        ctx.r14 = savedR14;
    }
    ctx.rax = 0ULL;
    ctx.rip = kAddrDec4CleanRet;
}

void OnSetScopeStrategyMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    if (ctx.rbp != 0ULL) {
        return;
    }
    const uintptr_t rdi = ctx.rdi;
    if (ru::seh::IsPlausibleUserPtr(rdi)) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint16_t>(rdi + 0x48ULL, 0u);
        uint8_t flagsLo = 0u;
        if (ru::seh::SafeReadU8(rdi + 0x4AULL, flagsLo)) {
            (void)ru::seh::SafeWriteU8(rdi + 0x4AULL, static_cast<uint8_t>(flagsLo & 0xFEu));
        }
        uintptr_t vecBegin = 0u;
        if (ru::seh::SafeReadPtr(rdi + 0x28ULL, vecBegin)) {
            (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(rdi + 0x30ULL, vecBegin);
        }
    }
    ctx.rip = kAddrSetStrategyCleanRet;
}

void OnScopeUpdateInsideCsMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    const uintptr_t rsi = ctx.rsi;
    if (!ru::seh::IsPlausibleUserPtr(rsi)) {
        return;
    }
    float elapsed = 0.0f;
    if (ru::seh::SafeReadF32(rsi + 0x68ULL, elapsed)) {
        const float dt = ctx.xmm6.f32[0];
        if (std::isfinite(dt)) {
            (void)ru::seh::WriteFieldSafeNoProtect<float>(rsi + 0x68ULL, elapsed + dt);
        }
    }
}

void OnHwStreamSpsCtorMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    const uintptr_t rsi = ctx.rsi;
    const uintptr_t r8  = ctx.r8;
    if (!ru::seh::IsPlausibleUserPtr(rsi) || !ru::seh::IsPlausibleUserPtr(r8)) {
        return;
    }
    uint8_t copyFileName = 0u;
    if (!ru::seh::SafeReadU8(rsi + 0x71ULL, copyFileName) || copyFileName == 0u) {
        return;
    }
    uintptr_t fileName = 0u;
    if (!ru::seh::SafeReadPtr(r8 + 0x30ULL, fileName) || fileName == 0u) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(rsi + 0x71ULL, 0u);
    }
}

void OnFftGrowAllocMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeAudioCoreCalls);
    if (ctx.rax != 0ULL) {
        return;
    }
    uintptr_t savedR14 = 0u;
    if (ru::seh::SafeReadPtr(ctx.rsp + 0x40ULL, savedR14)) {
        ctx.r14 = savedR14;
    }
    ctx.rip = kAddrFftGrowCleanRet;
}

} // namespace

void InstallEaAudioCoreFixes() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // 1. Esp0Decoder::decodeBlock unsigned packet length fix (movsx -> movzx)
    if (hooks::VerifyFunctionPdataContaining(kAddrEsp0MovsxSite, kAddrEsp0MovsxBegin, kAddrEsp0MovsxEnd, "Esp0Decoder::decodeBlock(movzx)", true) &&
        mem::PatchBytesVerified(kAddrEsp0MovsxSite, kExpectedEsp0Movsx, kPatchedEsp0Movzx, sizeof(kExpectedEsp0Movsx), "Esp0Decoder::decodeBlock(movzx)")) {
        g_esp0MovzxApplied.store(true, std::memory_order_release);
        log::Info("EaAudioCoreFix: patched Esp0Decoder::decodeBlock Speex packet length movsx -> movzx.");
    }

    // 2. All 4 EAAudioCore decoder ring-queue NULL guards
    {
        uint32_t decInstalled = 0u;
        auto tryInstall = [&](ru::NoDestruct<SafetyHookMid>& slot,
                              uintptr_t site, uintptr_t begin, uintptr_t end,
                              const uint8_t* sig, size_t sigLen,
                              safetyhook::MidHookFn fn, const char* label) {
            if (!hooks::VerifyFunctionPdataContaining(site, begin, end, label, true)) {
                return;
            }
            ru::hooks::HookTransaction tx;
            tx.SetDrainCounter(&g_activeAudioCoreCalls, 200);
            if (tx.AddMidVerified(slot, site, sig, sigLen, fn, label)) {
                tx.Commit();
                ++decInstalled;
            }
        };

        tryInstall(g_dec1NullHook, kAddrDec1NullSite, kAddrDec1Begin, kAddrDec1End, kSigDec1Null, sizeof(kSigDec1Null), &OnDec1NullMid, "EaAudioCore::Decoder1(NullRing)");
        tryInstall(g_dec2NullHook, kAddrDec2NullSite, kAddrDec2Begin, kAddrDec2End, kSigDec2Null, sizeof(kSigDec2Null), &OnDec2NullMid, "EaAudioCore::Decoder2(NullRing)");
        tryInstall(g_esp0NullHook, kAddrEsp0NullSite, kAddrEsp0NullBegin, kAddrEsp0NullEnd, kSigEsp0Null, sizeof(kSigEsp0Null), &OnEsp0NullMid, "EaAudioCore::Esp0Decoder(NullRing)");
        tryInstall(g_dec4NullHook, kAddrDec4NullSite, kAddrDec4Begin, kAddrDec4End, kSigDec4Null, sizeof(kSigDec4Null), &OnDec4NullMid, "EaAudioCore::Decoder4(NullRing)");

        if (decInstalled > 0u) {
            log::Info("EaAudioCoreFix: installed %u/4 EAAudioCore decoder empty-ring NULL guards.", decInstalled);
        }
    }

    // 3. SoundScopeManager::setScopeStrategy NULL strategy guard
    if (hooks::VerifyFunctionPdataContaining(kAddrSetStrategySite, kAddrSetStrategyBegin, kAddrSetStrategyEnd, "SoundScopeManager::setScopeStrategy", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeAudioCoreCalls, 200);
        if (tx.AddMidVerified(g_setStrategyHook, kAddrSetStrategySite, kSigSetStrategy, sizeof(kSigSetStrategy), &OnSetScopeStrategyMid, "SoundScopeManager::setScopeStrategy")) {
            tx.Commit();
            log::Info("EaAudioCoreFix: installed SoundScopeManager::setScopeStrategy NULL guard.");
        }
    }

    // 4. SoundScopeManager::update m_elapsedSec lock-ordering fix
    if (hooks::VerifyFunctionPdataContaining(kAddrScopeUpdateCsSite, kAddrScopeUpdateBegin, kAddrScopeUpdateEnd, "SoundScopeManager::update", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeAudioCoreCalls, 200);
        if (tx.AddMidVerified(g_scopeUpdateCsHook, kAddrScopeUpdateCsSite, kSigScopeUpdateCsSite, sizeof(kSigScopeUpdateCsSite), &OnScopeUpdateInsideCsMid, "SoundScopeManager::update(ScopeCS)")) {
            if (mem::PatchBytesVerified(kAddrScopeUpdateNopSite, kExpectedScopeUpdateUnlocked, kPatchedScopeUpdateNop13, sizeof(kExpectedScopeUpdateUnlocked), "SoundScopeManager::update(UnlockedAdd)")) {
                tx.Commit();
                g_scopeUpdateNopApplied.store(true, std::memory_order_release);
                log::Info("EaAudioCoreFix: moved SoundScopeManager::update m_elapsedSec increment inside ScopeCS.");
            }
        }
    }

    // 5. HwStreamSpsReader::ctor NULL fileName guard & FftConvolutionReverb::growSignalIRBuffer OOM guard
    if (hooks::VerifyFunctionPdataContaining(kAddrSpsCtorSite, kAddrSpsCtorBegin, kAddrSpsCtorEnd, "HwStreamSpsReader::ctor", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeAudioCoreCalls, 200);
        if (tx.AddMidVerified(g_spsCtorHook, kAddrSpsCtorSite, kSigSpsCtor, sizeof(kSigSpsCtor), &OnHwStreamSpsCtorMid, "HwStreamSpsReader::ctor")) {
            tx.Commit();
            log::Info("EaAudioCoreFix: installed HwStreamSpsReader::ctor NULL fileName guard.");
        }
    }

    if (hooks::VerifyFunctionPdataContaining(kAddrFftGrowSite, kAddrFftGrowBegin, kAddrFftGrowEnd, "FftConvolutionReverb::growSignalIRBuffer", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeAudioCoreCalls, 200);
        if (tx.AddMidVerified(g_fftGrowHook, kAddrFftGrowSite, kSigFftGrow, sizeof(kSigFftGrow), &OnFftGrowAllocMid, "FftConvolutionReverb::growSignalIRBuffer")) {
            tx.Commit();
            log::Info("EaAudioCoreFix: installed FftConvolutionReverb::growSignalIRBuffer OOM guard.");
        }
    }
}

void ShutdownEaAudioCoreFixes() {
    if (g_scopeUpdateNopApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytesVerified(
            kAddrScopeUpdateNopSite,
            kPatchedScopeUpdateNop13,
            kExpectedScopeUpdateUnlocked,
            sizeof(kExpectedScopeUpdateUnlocked),
            "SoundScopeManager::update(Restore)");
    }

    g_fftGrowHook->reset();
    g_spsCtorHook->reset();
    g_scopeUpdateCsHook->reset();
    g_setStrategyHook->reset();
    g_dec4NullHook->reset();
    g_esp0NullHook->reset();
    g_dec2NullHook->reset();
    g_dec1NullHook->reset();

    (void)hooks::DrainActiveCalls(g_activeAudioCoreCalls, 250);

    if (g_esp0MovzxApplied.exchange(false, std::memory_order_acq_rel)) {
        (void)mem::PatchBytesVerified(
            kAddrEsp0MovsxSite,
            kPatchedEsp0Movzx,
            kExpectedEsp0Movsx,
            sizeof(kExpectedEsp0Movsx),
            "Esp0Decoder::decodeBlock(Restore)");
    }
}

} // namespace ru::audio
