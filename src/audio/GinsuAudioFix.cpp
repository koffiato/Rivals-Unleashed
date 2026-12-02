// SPDX-License-Identifier: MIT
#include "audio/GinsuAudioFix.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "frostbite/Types.h"

#include <safetyhook.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru::audio {
namespace {

// EA::Audio::Core::GinsuPlayer layout in NFS14.exe x64.
struct EaAudioParam {
    uint64_t raw;
};
static_assert(sizeof(EaAudioParam) == 0x8, "Wrong EaAudioParam size!");

struct GinsuSynthData {
    static constexpr unsigned int kSizeOfOldDataBlock = 152;

    unsigned char mOldDataBlock[kSizeOfOldDataBlock];
    int mOldDataBlockIndex;
    int mTempStoreBlockIndex;
    unsigned char* mpTempStore;
    unsigned int muTempStoreSize;
    bool mbOldDataBlockValid;
    float mLastInputSample;
    int mCycleCount;
    float mMinFrequency;
    float mMaxFrequency;
    int mSegCount;
    int mSampleCount;
    int mSampleRate;
    uintptr_t mFreqOffset;
    uintptr_t mCycleOffset;
    unsigned char* mSampleData;
    float mMinPeriod;
    int mCurrentBlock;
    bool mbPcm;
    float mSample[32];
};
static_assert(sizeof(GinsuSynthData) == 0x178, "Wrong GinsuSynthData size!");

struct GinsuPlayer {
    static constexpr size_t kAttributeCount = 6;

    void** __vftable;
    char gap8[0x10];
    void* mpSystemUseGetSystemAccessor;
    char gap20[0x32];
    char field52;
    char gap53[5];
    EaAudioParam mAttribute[kAttributeCount];
    bool mPlaying;
    int mOutputSamplesRequested;
    GinsuSynthData mSynthData;
    void* pGinFile;
    float mSampleRate;
    float mPrevSampleRate;
    float mfSlewSamplesRemaining;
    float mfPreviousFrequency;
    float mfTargetFrequency;
    float mfCurrentFrequency;
    int mPlaybackPos;
    unsigned int mRandomSeed;
    double mCurrentMixTime;
    double mNextJumpTime;
};
static_assert(sizeof(GinsuPlayer) == 0x240, "Wrong GinsuPlayer size!");
static_assert(offsetof(GinsuPlayer, mAttribute) == 0x58, "Wrong GinsuPlayer::mAttribute offset!");
static_assert(offsetof(GinsuPlayer, mOutputSamplesRequested) == 0x8C, "Wrong GinsuPlayer::mOutputSamplesRequested offset!");
static_assert(offsetof(GinsuPlayer, mSampleRate) == 0x210, "Wrong GinsuPlayer::mSampleRate offset!");
static_assert(offsetof(GinsuPlayer, mfSlewSamplesRemaining) == 0x218, "Wrong GinsuPlayer::mfSlewSamplesRemaining offset!");

// Verified GinsuPlayer synthesis patch addresses in NFS14.exe v1.4.0.0 x64.
constexpr uintptr_t kAddrGinsuSlewMul          = 0x14103152FULL; // 8-byte `mulss xmm3, [rip+disp32]` (1/30s)
constexpr uintptr_t kAddrGinsuSlewRemaining    = 0x141031552ULL;
constexpr uintptr_t kAddrGinsuSlewStoreReg     = 0x14103155BULL; // ModRM byte swapping xmm3 -> xmm1
constexpr uintptr_t kAddrGinsuFreqAddNop       = 0x141031643ULL;
constexpr uintptr_t kAddrGinsuFreqStepAdd      = 0x14103169BULL;
constexpr uintptr_t kAddrGinsuFreqCopy         = 0x14103169FULL;
constexpr uintptr_t kAddrGinsuFreqJump         = 0x1410316A2ULL;
constexpr uintptr_t kAddrGinsuSampleClampR8    = 0x1410317FBULL;
constexpr uintptr_t kAddrGinsuSampleClampRcx   = 0x1410319E4ULL;

constexpr uintptr_t kMaxSafeGinsuSamples = 223;

ru::NoDestruct<SafetyHookMid> g_slewTimeHook{};
ru::NoDestruct<SafetyHookMid> g_slewRemainingHook{};
ru::NoDestruct<SafetyHookMid> g_sampleClampR8Hook{};
ru::NoDestruct<SafetyHookMid> g_sampleClampRcxHook{};
std::atomic<bool> g_audioPatched{false};

void OnGinsuComputeSlewSamples(SafetyHookContext& ctx) {
    // Standalone C++ replacement for Frosty's PlayerCar_EnginePatch_NiD FrameRateNodeData:
    // xmm3 holds mSampleRate on entry; scale it by the EMA-smoothed render frame delta
    // clamped to [1/240s, 1/30s] so every car's engine/NOS synth works with zero crackling.
    const float slewSec = fb::clamp(engine::GetSmoothedFrameDelta(), 1.0f / 240.0f, 1.0f / 30.0f);
    ctx.xmm3.f32[0] *= slewSec;
}

void OnGinsuClampSlewRemaining(SafetyHookContext& ctx) {
    const auto* ginsuPlayer = reinterpret_cast<const GinsuPlayer*>(ctx.rbx);
    if (!ginsuPlayer) {
        return;
    }

    float slewSamplesRemaining = ctx.xmm3.f32[0] - static_cast<float>(ginsuPlayer->mOutputSamplesRequested);
    if (slewSamplesRemaining < 0.0f) {
        slewSamplesRemaining = 0.0f;
    }
    ctx.xmm1.f32[0] = slewSamplesRemaining;
}

void OnGinsuClampSamplesR8(SafetyHookContext& ctx) {
    if (ctx.r8 > kMaxSafeGinsuSamples) {
        ctx.r8 = kMaxSafeGinsuSamples;
    }
}

void OnGinsuClampSamplesRcx(SafetyHookContext& ctx) {
    if (ctx.rcx > kMaxSafeGinsuSamples) {
        ctx.rcx = kMaxSafeGinsuSamples;
    }
}

} // namespace

void ApplyGinsuAudioFixes() {
    if (!Config::Get().fixEngineAudio) {
        return;
    }
    if (g_audioPatched.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!mem::IsMemoryReadable(kAddrGinsuSlewMul, 0x500)) {
        log::Error("GinsuAudioFix: GinsuPlayer code region at 0x%llX is not readable.",
                   static_cast<unsigned long long>(kAddrGinsuSlewMul));
        return;
    }

    // Verify expected `mulss xmm3, dword ptr [rip+disp32]` (F3 0F 59 1D ...) before replacing with 8 NOPs + MidHook.
    const auto* slewMulBytes = reinterpret_cast<const uint8_t*>(kAddrGinsuSlewMul);
    if (slewMulBytes[0] != 0xF3 || slewMulBytes[1] != 0x0F || slewMulBytes[2] != 0x59) {
        log::Warn("GinsuAudioFix: unexpected opcode %02X %02X %02X at 0x%llX; aborting audio patch.",
                  slewMulBytes[0], slewMulBytes[1], slewMulBytes[2],
                  static_cast<unsigned long long>(kAddrGinsuSlewMul));
        return;
    }

    static constexpr uint8_t kNop8[8] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    if (!mem::PatchBytes(kAddrGinsuSlewMul, kNop8, sizeof(kNop8))) {
        log::Error("GinsuAudioFix: failed to NOP hardcoded 33ms mulss at 0x%llX.",
                   static_cast<unsigned long long>(kAddrGinsuSlewMul));
        return;
    }

    if (auto res = SafetyHookMid::create(reinterpret_cast<void*>(kAddrGinsuSlewMul), &OnGinsuComputeSlewSamples)) {
        g_slewTimeHook = std::move(*res);
    } else {
        log::Error("GinsuAudioFix: failed to install dynamic slew MidHook at 0x%llX.",
                   static_cast<unsigned long long>(kAddrGinsuSlewMul));
        return;
    }

    // Companion Ginsu synth frequency accumulation fixes for >30 FPS stability.
    static constexpr uint8_t kNop4[4]     = { 0x90, 0x90, 0x90, 0x90 }; // addss xmm1, xmm6 -> nop 4
    static constexpr uint8_t kAddXmm4[4]  = { 0xF3, 0x0F, 0x58, 0xE2 }; // subss xmm4, xmm1 -> addss xmm4, xmm2
    static constexpr uint8_t kMovXmm7[3]  = { 0x0F, 0x28, 0xFC };       // comiss xmm4, xmm5 -> movaps xmm7, xmm4
    static constexpr uint8_t kJmpShort[2] = { 0xEB, 0x2D };             // ja 0x1410316B7 -> jmp 0x1410316D1

    mem::PatchBytes(kAddrGinsuFreqAddNop, kNop4, sizeof(kNop4));
    mem::PatchBytes(kAddrGinsuFreqStepAdd, kAddXmm4, sizeof(kAddXmm4));
    mem::PatchBytes(kAddrGinsuFreqCopy, kMovXmm7, sizeof(kMovXmm7));
    mem::PatchBytes(kAddrGinsuFreqJump, kJmpShort, sizeof(kJmpShort));

    // Swap `movss [rbx+0x218], xmm3` (0x9B) -> `xmm1` (0x8B) BEFORE installing SafetyHookMid at
    // 0x141031552 so neither instruction relocation into a trampoline nor 14-byte FF 25 fallback
    // can ever miss the register swap or overwrite a jump address!
    static constexpr uint8_t kExpectedModRmXmm3[1] = { 0x9B };
    static constexpr uint8_t kPatchedModRmXmm1[1]  = { 0x8B };
    if (mem::PatchBytesVerified(
            kAddrGinsuSlewStoreReg,
            kExpectedModRmXmm3,
            kPatchedModRmXmm1,
            sizeof(kPatchedModRmXmm1),
            "GinsuPlayer::mfSlewSamplesRemaining(xmm3->xmm1)")) {
        if (auto res = SafetyHookMid::create(reinterpret_cast<void*>(kAddrGinsuSlewRemaining), &OnGinsuClampSlewRemaining)) {
            g_slewRemainingHook = std::move(*res);
        } else {
            // Roll back ModRM swap if MidHook failed so original xmm3 store stays intact.
            mem::PatchBytes(kAddrGinsuSlewStoreReg, kExpectedModRmXmm3, sizeof(kExpectedModRmXmm3));
            log::Error("GinsuAudioFix: failed to install slew-remaining MidHook at 0x%llX.",
                       static_cast<unsigned long long>(kAddrGinsuSlewRemaining));
        }
    }

    // Prevent Ginsu synthesis buffer overruns (>223 samples).
    if (auto res = SafetyHookMid::create(reinterpret_cast<void*>(kAddrGinsuSampleClampR8), &OnGinsuClampSamplesR8)) {
        g_sampleClampR8Hook = std::move(*res);
    } else {
        log::Warn("GinsuAudioFix: failed to install sample clamp MidHook at 0x%llX.",
                  static_cast<unsigned long long>(kAddrGinsuSampleClampR8));
    }

    if (auto res = SafetyHookMid::create(reinterpret_cast<void*>(kAddrGinsuSampleClampRcx), &OnGinsuClampSamplesRcx)) {
        g_sampleClampRcxHook = std::move(*res);
    } else {
        log::Warn("GinsuAudioFix: failed to install sample clamp MidHook at 0x%llX.",
                  static_cast<unsigned long long>(kAddrGinsuSampleClampRcx));
    }

    log::Info("GinsuAudioFix: standalone GinsuPlayer dynamic slew and sample clamp hooks installed.");
}

} // namespace ru::audio
