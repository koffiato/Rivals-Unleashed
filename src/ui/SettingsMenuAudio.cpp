// SPDX-License-Identifier: MIT
#include "ui/SettingsMenuInternal.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::ui::detail {
namespace {

constexpr uintptr_t kAddrUpdateMasterPatchParams      = 0x14075C560ULL; // .pdata 0x14075C560..0x14075C5A6
constexpr uintptr_t kAddrMasterPatchSpeakerChunkBegin = 0x14075C5BAULL; // .pdata 0x14075C5BA..0x14075C65F
constexpr uintptr_t kAddrMasterPatchSpeakerChunkEnd   = 0x14075C65FULL;
constexpr uintptr_t kAddrMasterPatchSpeakerHook       = 0x14075C654ULL; // mov rcx, rbx; call [rax+0x18]; movaps xmm6, [rsp+0x30]
constexpr uintptr_t kAddrSpeakerCountToDacMode        = 0x141A464B8ULL; // uint32_t[9]: SpeakerCount -> Dac mode
constexpr uintptr_t kAddrSoundMasterPatchReady        = 0x141D85E89ULL; // uint8_t
constexpr uintptr_t kAddrSupportedDacModes            = 0x141DF2330ULL; // uint32_t[6]
constexpr uintptr_t kAddrSupportedDacModeCount        = 0x141DF2348ULL; // uint8_t
constexpr uintptr_t kAddrSoundSystemGlobal            = 0x141DF2BA8ULL; // SoundSystem*
constexpr uintptr_t kAddrAudioSettingsGlobal          = 0x141DF2BD0ULL; // fb::AudioSettings* (+0x6C = DacAmplitude)
constexpr uint32_t  kParam_MasterPatchSpeakerCount    = 0xDD343F5DU;    // MasterPatch "SpeakerCount"

constexpr uint8_t kPrologUpdateMasterPatchParams[16] = {
    0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x05, 0x9D,
    0xC9, 0x59, 0x01, 0x0F, 0x29, 0x7C, 0x24, 0x20,
};
constexpr uint8_t kExpectedMasterPatchSpeakerBytes[11] = {
    0x48, 0x8B, 0xCB,             // mov rcx, rbx
    0xFF, 0x50, 0x18,             // call qword ptr [rax + 0x18]
    0x0F, 0x28, 0x74, 0x24, 0x30, // movaps xmm6, [rsp + 0x30]
};

using FnSoundGetMasterPatch = void*(__fastcall*)(void*);
using FnPatchSetParamFloat  = void(__fastcall*)(void*, uint32_t, float);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

std::atomic<bool> g_headphonesSlotPatched{false};
ru::NoDestruct<SafetyHookInline> g_updateMasterPatchHook{};
ru::NoDestruct<SafetyHookMid>    g_masterPatchSpeakerHook{};

bool IsDacModeHardwareSupportedSeh(uint32_t targetDacMode) noexcept {
    uint8_t count = 0;
    if (!SafeReadU8(kAddrSupportedDacModeCount, count) || count == 0 || count > 6) {
        return true;
    }
    for (uint8_t i = 0; i < count; ++i) {
        uint32_t mode = 0;
        if (SafeReadU32(kAddrSupportedDacModes + static_cast<uintptr_t>(i) * sizeof(uint32_t), mode) &&
            mode == targetDacMode) {
            return true;
        }
    }
    return false;
}

float ResolveSpeakerCountFloatForMode(AudioSpeakersMode mode) noexcept {
    const bool headphonesSlotReady = EnsureHeadphonesDacSlotPatchedSeh();
    uint32_t targetDacMode = 1U;
    float speakerCount = 2.0f;
    switch (mode) {
    case AudioSpeakersMode::Stereo:
        targetDacMode = 1U;
        speakerCount = 2.0f;
        break;
    case AudioSpeakersMode::Headphones:
        if (headphonesSlotReady) {
            targetDacMode = 6U;
            speakerCount = 3.0f;
        }
        break;
    case AudioSpeakersMode::Surround51:
        targetDacMode = 3U;
        speakerCount = 6.0f;
        break;
    case AudioSpeakersMode::Surround71:
        targetDacMode = 4U;
        speakerCount = 8.0f;
        break;
    default:
        break;
    }

    if (targetDacMode != 1U && !IsDacModeHardwareSupportedSeh(targetDacMode)) {
        return 2.0f; // Fall back to Stereo (Dac mode 1) on 2ch-only audio drivers
    }
    return speakerCount;
}

void OnMasterPatchSetSpeakerCount(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    if (static_cast<uint32_t>(ctx.rdx) == kParam_MasterPatchSpeakerCount) {
        ctx.xmm2.f32[0] = ResolveSpeakerCountFloatForMode(Config::Get().speakers);
    }
}

void __fastcall Hooked_UpdateMasterPatchParams(float paramXmm0) {
    ru::hooks::ScopedActiveCall activeCall(g_activeHookCalls);
    g_updateMasterPatchHook->call<void>(paramXmm0);
    ApplyMasterVolumeLiveSeh(Config::Get().masterVolume);
}

} // namespace

bool EnsureHeadphonesDacSlotPatchedSeh() noexcept {
    if (g_headphonesSlotPatched.load(std::memory_order_acquire)) {
        return true;
    }
    if (!mem::IsMemoryReadable(kAddrSpeakerCountToDacMode, 9 * sizeof(uint32_t))) {
        return false;
    }
    uint32_t slot2 = 0;
    uint32_t slot3 = 0;
    uint32_t slot6 = 0;
    uint32_t slot8 = 0;
    if (!SafeReadU32(kAddrSpeakerCountToDacMode + 2 * sizeof(uint32_t), slot2) ||
        !SafeReadU32(kAddrSpeakerCountToDacMode + 3 * sizeof(uint32_t), slot3) ||
        !SafeReadU32(kAddrSpeakerCountToDacMode + 6 * sizeof(uint32_t), slot6) ||
        !SafeReadU32(kAddrSpeakerCountToDacMode + 8 * sizeof(uint32_t), slot8)) {
        return false;
    }
    if (slot2 != 1U || slot6 != 3U || slot8 != 4U) {
        return false;
    }
    if (slot3 != 6U) {
        if (!ru::seh::WriteFieldSafeNoProtect<uint32_t>(
                kAddrSpeakerCountToDacMode + 3 * sizeof(uint32_t), 6U)) {
            return false;
        }
    }
    g_headphonesSlotPatched.store(true, std::memory_order_release);
    return true;
}

void ApplyMasterVolumeLiveSeh(int volPercent) noexcept {
    const float norm = static_cast<float>(std::clamp(volPercent, 0, 100)) / 100.0f;
    uintptr_t audioSettings = 0;
    if (SafeReadPtr(kAddrAudioSettingsGlobal, audioSettings) && IsPlausibleUserPtr(audioSettings)) {
        __try {
            *reinterpret_cast<float*>(audioSettings + 0x6C) = norm;
        } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        }
    }
    SetProfileFloatSeh(0, "Volume", norm);
}

void ApplyAudioSpeakersLiveSeh(AudioSpeakersMode mode) noexcept {
    const float speakerCountFloat = ResolveSpeakerCountFloatForMode(mode);
    uintptr_t soundSys = 0;
    uint8_t ready = 0;
    if (!SafeReadPtr(kAddrSoundSystemGlobal, soundSys) || !IsPlausibleUserPtr(soundSys) ||
        !SafeReadU8(kAddrSoundMasterPatchReady, ready) || ready == 0) {
        return;
    }

    __try {
        const uintptr_t sysVft = *reinterpret_cast<const uintptr_t*>(soundSys);
        if (!mem::IsRangeWithin(sysVft, 4 * sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            return;
        }
        const auto getPatchFn = *reinterpret_cast<FnSoundGetMasterPatch const*>(sysVft + 0x18);
        void* patch = getPatchFn ? getPatchFn(reinterpret_cast<void*>(soundSys)) : nullptr;
        const auto patchAddr = reinterpret_cast<uintptr_t>(patch);
        if (!IsPlausibleUserPtr(patchAddr)) {
            return;
        }
        const uintptr_t patchVft = *reinterpret_cast<const uintptr_t*>(patchAddr);
        if (!mem::IsRangeWithin(patchVft, 4 * sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            return;
        }
        const auto setParamFn = *reinterpret_cast<FnPatchSetParamFloat const*>(patchVft + 0x18);
        if (setParamFn) {
            setParamFn(patch, kParam_MasterPatchSpeakerCount, speakerCountFloat);
        }
    } __except (ru::seh::RecordFaultFilter(g_uiMemFault, GetExceptionCode())) {
        return;
    }
}

void ApplyAudioSettingsLive() noexcept {
    const Config cfg = Config::Get();
    ApplyMasterVolumeLiveSeh(cfg.masterVolume);
    ApplyAudioSpeakersLiveSeh(cfg.speakers);
}

size_t InstallAudioSettingsHooks() {
    const size_t inlineCount = ru::hooks::InstallInlineHookVerified(
        g_updateMasterPatchHook,
        kAddrUpdateMasterPatchParams,
        kAddrUpdateMasterPatchParams,
        kPrologUpdateMasterPatchParams,
        sizeof(kPrologUpdateMasterPatchParams),
        reinterpret_cast<void*>(&Hooked_UpdateMasterPatchParams),
        "RaceAudio::updateMasterPatchParams") ? 1u : 0u;

    bool speakerMidOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrMasterPatchSpeakerHook,
            kAddrMasterPatchSpeakerChunkBegin,
            kAddrMasterPatchSpeakerChunkEnd,
            "RaceAudio::updateMasterPatchParams(SpeakerCount)",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (tx.AddMidVerified(
                g_masterPatchSpeakerHook,
                kAddrMasterPatchSpeakerHook,
                kExpectedMasterPatchSpeakerBytes,
                sizeof(kExpectedMasterPatchSpeakerBytes),
                &OnMasterPatchSetSpeakerCount,
                "RaceAudio::updateMasterPatchParams(SpeakerCount)")) {
            tx.Commit();
            speakerMidOk = true;
        }
    }
    if (!speakerMidOk) {
        log::Warn("SettingsMenuMod: failed to install RaceAudio::updateMasterPatchParams(SpeakerCount) mid-hook.");
    }

    return inlineCount;
}

} // namespace ru::ui::detail
