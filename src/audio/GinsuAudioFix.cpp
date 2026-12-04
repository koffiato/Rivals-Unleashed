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
#include <cstring>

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

// Verified ClientListenerOffsetEntity & SoundManager listener-offset addresses in NFS14.exe v1.4.0.0 x64.
constexpr uintptr_t kExeImageBase                   = 0x140000000ULL;
constexpr uintptr_t kAddrListenerOffsetCtor         = 0x140808170ULL;
constexpr uintptr_t kAddrListenerOffsetCtorEnd      = 0x14080821AULL;
constexpr uintptr_t kAddrListenerOffsetPassCheck    = 0x1408081DCULL; // 9B: xor r8d, r8d; xor edx, edx; mov rcx, rax; call ...
constexpr uintptr_t kAddrListenerOffsetPassHook     = 0x1408081DFULL; // immediately after xor r8d, r8d
constexpr uintptr_t kVtableSlotListenerOffsetUpdate = 0x14153C9C0ULL; // ClientListenerOffsetEntityUpdater::vt[2]
constexpr uintptr_t kExpectedListenerOffsetUpdate   = 0x14080E4F0ULL;
constexpr uintptr_t kAddrSoundManagerAddListenerOff = 0x140343640ULL; // 18-byte standalone leaf
constexpr uintptr_t kAddrSoundManagerUpdateChunk2   = 0x14034B662ULL;
constexpr uintptr_t kAddrSoundManagerUpdateChunk2End = 0x14034B741ULL;
constexpr uintptr_t kAddrSoundManagerWaitAudioCall  = 0x14034B68AULL; // 12B: call waitAudio; lea r8, ...
constexpr uintptr_t kAddrSoundManagerPostWaitAudio  = 0x14034B68FULL; // immediately after waitAudio returns; rsi == SoundManager*
constexpr size_t    kOffSoundManagerListenerOffset  = 0x110ULL;
constexpr uintptr_t kUpdatePassPostFrame            = 2ULL;

constexpr uint8_t kExpectedListenerOffsetPassBytes[9] = {
    0x45, 0x33, 0xC0,
    0x33, 0xD2,
    0x48, 0x8B, 0xC8,
    0xE8,
};

constexpr uint8_t kExpectedAddListenerOffsetBytes[18] = {
    0x0F, 0x28, 0x02,
    0x0F, 0x58, 0x81, 0x10, 0x01, 0x00, 0x00,
    0x0F, 0x29, 0x81, 0x10, 0x01, 0x00, 0x00,
    0xC3,
};

constexpr uint8_t kExpectedWaitAudioCallBytes[12] = {
    0xE8, 0x71, 0x8E, 0xDE, 0xFF,
    0x4C, 0x8D, 0x05, 0xFA, 0x1A, 0x00, 0x00,
};

struct alignas(16) StagingSoundManager {
    uint8_t pad[kOffSoundManagerListenerOffset]{};
    alignas(16) float listenerOffset[4]{};
};
static_assert(offsetof(StagingSoundManager, listenerOffset) == kOffSoundManagerListenerOffset,
              "Wrong StagingSoundManager::listenerOffset offset!");

using FnListenerOffsetUpdaterUpdate = void(__fastcall*)(void* self, const void* updateInfo);

ru::NoDestruct<SafetyHookMid> g_slewTimeHook{};
ru::NoDestruct<SafetyHookMid> g_slewRemainingHook{};
ru::NoDestruct<SafetyHookMid> g_sampleClampR8Hook{};
ru::NoDestruct<SafetyHookMid> g_sampleClampRcxHook{};
ru::NoDestruct<SafetyHookMid> g_listenerOffsetPassHook{};
ru::NoDestruct<SafetyHookMid> g_soundMgrAddOffsetHook{};
ru::NoDestruct<SafetyHookMid> g_soundMgrCommitOffsetHook{};

alignas(16) StagingSoundManager   g_stagedListenerMgr{};
FnListenerOffsetUpdaterUpdate     g_origListenerOffsetUpdaterUpdate = nullptr;
std::atomic<bool>                 g_listenerOffsetStagingArmed{false};
std::atomic<bool>                 g_audioPatched{false};

bool VerifyPdataBounds(uintptr_t addr, uintptr_t expectedBegin, uintptr_t expectedEnd) noexcept {
    DWORD64 imageBase = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(static_cast<DWORD64>(addr), &imageBase, nullptr);
    if (!rf || imageBase != kExeImageBase) {
        return false;
    }
    return (imageBase + static_cast<uintptr_t>(rf->BeginAddress)) == expectedBegin &&
           (imageBase + static_cast<uintptr_t>(rf->EndAddress)) == expectedEnd;
}

void OnListenerOffsetUpdaterRegister(SafetyHookContext& ctx) {
    // Move ClientListenerOffsetEntity from UpdatePass_PreSim (0, 30 Hz) to UpdatePass_PostFrame (2, every render frame).
    ctx.r8 = kUpdatePassPostFrame;
}

void __fastcall Hook_ListenerOffsetUpdater_Update(void* self, const void* updateInfo) {
    for (float& v : g_stagedListenerMgr.listenerOffset) {
        v = 0.0f;
    }
    if (g_origListenerOffsetUpdaterUpdate) {
        g_origListenerOffsetUpdaterUpdate(self, updateInfo);
    }
}

void OnSoundManagerAddListenerOffset(SafetyHookContext& ctx) {
    if (g_listenerOffsetStagingArmed.load(std::memory_order_acquire)) {
        ctx.rcx = reinterpret_cast<uintptr_t>(&g_stagedListenerMgr);
    }
}

void OnSoundManagerCommitListenerOffset(SafetyHookContext& ctx) {
    if (!g_listenerOffsetStagingArmed.load(std::memory_order_acquire)) {
        return;
    }
    if (ctx.rsi >= 0x10000ULL && ctx.rsi <= 0x00007FFFFFFEFFFFULL) {
        auto* const dst = reinterpret_cast<float*>(ctx.rsi + kOffSoundManagerListenerOffset);
        dst[0] = g_stagedListenerMgr.listenerOffset[0];
        dst[1] = g_stagedListenerMgr.listenerOffset[1];
        dst[2] = g_stagedListenerMgr.listenerOffset[2];
        dst[3] = 0.0f;
    }
    for (float& v : g_stagedListenerMgr.listenerOffset) {
        v = 0.0f;
    }
}

void InstallListenerOffsetPostFrameFix() {
    // Hook 1: Re-register ClientListenerOffsetEntityUpdater from UpdatePass_PreSim (0) -> UpdatePass_PostFrame (2).
    if (!VerifyPdataBounds(kAddrListenerOffsetPassHook, kAddrListenerOffsetCtor, kAddrListenerOffsetCtorEnd) ||
        !mem::IsMemoryReadable(kAddrListenerOffsetPassCheck, sizeof(kExpectedListenerOffsetPassBytes))) {
        log::Error("GinsuAudioFix: ClientListenerOffsetEntity::ctor bounds/readability check failed at 0x%llX.",
                   static_cast<unsigned long long>(kAddrListenerOffsetPassHook));
        return;
    }
    if (std::memcmp(reinterpret_cast<const void*>(kAddrListenerOffsetPassCheck),
                    kExpectedListenerOffsetPassBytes,
                    sizeof(kExpectedListenerOffsetPassBytes)) != 0) {
        log::Error("GinsuAudioFix: prologue/site bytes mismatch at ClientListenerOffsetEntity::ctor (0x%llX).",
                   static_cast<unsigned long long>(kAddrListenerOffsetPassCheck));
        return;
    }

    if (auto res = SafetyHookMid::create(
            reinterpret_cast<void*>(kAddrListenerOffsetPassHook),
            &OnListenerOffsetUpdaterRegister)) {
        g_listenerOffsetPassHook = std::move(*res);
    } else {
        log::Error("GinsuAudioFix: failed to install ListenerOffset UpdatePass MidHook at 0x%llX.",
                   static_cast<unsigned long long>(kAddrListenerOffsetPassHook));
        return;
    }

    // Hooks 2-4: Race-free main-thread staging so SoundManager's async audioUpdate job from frame N-1
    // cannot zero/read [SoundManager + 0x110] concurrently with UpdatePass_PostFrame on frame N.
    bool stagingOk = false;
    if (!mem::IsMemoryReadable(kVtableSlotListenerOffsetUpdate, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotListenerOffsetUpdate) != kExpectedListenerOffsetUpdate) {
        log::Warn("GinsuAudioFix: ClientListenerOffsetEntityUpdater::vt[2] mismatch at 0x%llX; running without staging.",
                  static_cast<unsigned long long>(kVtableSlotListenerOffsetUpdate));
    } else if (!mem::IsMemoryReadable(kAddrSoundManagerAddListenerOff, sizeof(kExpectedAddListenerOffsetBytes)) ||
               std::memcmp(reinterpret_cast<const void*>(kAddrSoundManagerAddListenerOff),
                           kExpectedAddListenerOffsetBytes,
                           sizeof(kExpectedAddListenerOffsetBytes)) != 0) {
        log::Warn("GinsuAudioFix: SoundManager::addListenerOffset bytes mismatch at 0x%llX; running without staging.",
                  static_cast<unsigned long long>(kAddrSoundManagerAddListenerOff));
    } else if (!VerifyPdataBounds(kAddrSoundManagerPostWaitAudio,
                                  kAddrSoundManagerUpdateChunk2,
                                  kAddrSoundManagerUpdateChunk2End) ||
               !mem::IsMemoryReadable(kAddrSoundManagerWaitAudioCall, sizeof(kExpectedWaitAudioCallBytes)) ||
               std::memcmp(reinterpret_cast<const void*>(kAddrSoundManagerWaitAudioCall),
                           kExpectedWaitAudioCallBytes,
                           sizeof(kExpectedWaitAudioCallBytes)) != 0) {
        log::Warn("GinsuAudioFix: SoundManager::update waitAudio site mismatch at 0x%llX; running without staging.",
                  static_cast<unsigned long long>(kAddrSoundManagerWaitAudioCall));
    } else {
        auto commitRes = SafetyHookMid::create(
            reinterpret_cast<void*>(kAddrSoundManagerPostWaitAudio),
            &OnSoundManagerCommitListenerOffset);
        auto addRes = SafetyHookMid::create(
            reinterpret_cast<void*>(kAddrSoundManagerAddListenerOff),
            &OnSoundManagerAddListenerOffset);
        if (commitRes && addRes) {
            g_soundMgrCommitOffsetHook = std::move(*commitRes);
            g_soundMgrAddOffsetHook    = std::move(*addRes);
            if (mem::PatchVtableSlot(
                    kVtableSlotListenerOffsetUpdate,
                    reinterpret_cast<void*>(&Hook_ListenerOffsetUpdater_Update),
                    reinterpret_cast<void**>(&g_origListenerOffsetUpdaterUpdate))) {
                g_listenerOffsetStagingArmed.store(true, std::memory_order_release);
                stagingOk = true;
            } else {
                log::Warn("GinsuAudioFix: failed to patch ClientListenerOffsetEntityUpdater::vt[2] at 0x%llX; running without staging.",
                          static_cast<unsigned long long>(kVtableSlotListenerOffsetUpdate));
            }
        } else {
            log::Warn("GinsuAudioFix: failed to create SoundManager listener-offset staging hooks; running without staging.");
        }
    }

    log::Info("GinsuAudioFix: ClientListenerOffsetEntity moved to UpdatePass_PostFrame (staging=%s).",
              stagingOk ? "armed" : "off");
}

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

    InstallListenerOffsetPostFrameFix();
}

} // namespace ru::audio
