// SPDX-License-Identifier: MIT
#include "audio/GinsuAudioFix.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

#include <safetyhook.hpp>

#include <atomic>
#include <cmath>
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
constexpr uintptr_t kGlobalListenerOffsetUpdater    = 0x141D8C1E8ULL;
constexpr uintptr_t kVtableSlotListenerOffsetUpdate = 0x14153C9C0ULL; // ClientListenerOffsetEntityUpdater::vt[2]
constexpr uintptr_t kExpectedListenerOffsetUpdate   = 0x14080E4F0ULL;
constexpr size_t    kOffSimpleUpdaterUpdatePass     = 0x84ULL;
constexpr uintptr_t kAddrSoundManagerAddListenerOff = 0x140343640ULL; // 18-byte standalone leaf
constexpr uintptr_t kAddrSoundManagerUpdateChunk2   = 0x14034B662ULL;
constexpr uintptr_t kAddrSoundManagerUpdateChunk2End = 0x14034B741ULL;
constexpr uintptr_t kAddrSoundManagerWaitAudioCall  = 0x14034B68AULL; // 12B: call waitAudio; lea r8, ...
constexpr uintptr_t kAddrSoundManagerPostWaitAudio  = 0x14034B68FULL; // immediately after waitAudio returns; rsi == SoundManager*
constexpr size_t    kOffSoundManagerListenerOffset  = 0x110ULL;
constexpr uintptr_t kUpdatePassPostFrame            = 2ULL;

// Verified ClientVehicleAudioLogicEntity & 4-wheel transform override addresses in NFS14.exe v1.4.0.0 x64.
constexpr uintptr_t kAddrVehAudioLogicCtor          = 0x140808ED0ULL;
constexpr uintptr_t kAddrVehAudioLogicCtorEnd       = 0x1408090F7ULL;
constexpr uintptr_t kAddrVehAudioLogicUpdaterRegHook = 0x140808F8BULL; // 7B: mov qword ptr [rdi + 0x88], rax
constexpr uintptr_t kGlobalVehAudioLogicUpdater     = 0x141D8C128ULL;
constexpr uintptr_t kVtableSlotVehAudioUpdaterDtor  = 0x14153DAC0ULL;
constexpr uintptr_t kExpectedVehAudioUpdaterDtor    = 0x1407618E0ULL;
constexpr uintptr_t kVtableSlotVehAudioUpdaterUpdate = 0x14153DAD0ULL;
constexpr uintptr_t kExpectedVehAudioUpdaterUpdate  = 0x14080F390ULL;
constexpr uintptr_t kVtableSlotVehAudioEntityDtor   = 0x14153DA10ULL;
constexpr uintptr_t kExpectedVehAudioEntityDtor     = 0x140809BA0ULL;
constexpr uintptr_t kAddrSimpleUpdaterFlush         = 0x14024B430ULL;
constexpr uintptr_t kAddrCacheDataCallListeners     = 0x140150CB0ULL;
constexpr size_t    kOffSimpleUpdaterBegin          = 0x18ULL;
constexpr size_t    kOffSimpleUpdaterEnd            = 0x20ULL;
constexpr size_t    kOffVehAudioWheelOverrides[4]   = { 0x30ULL, 0x38ULL, 0x40ULL, 0x48ULL };
constexpr float     kWheelTeleportDistSqThreshold   = 400.0f;

constexpr uint8_t kExpectedVehAudioUpdaterRegBytes[7] = {
    0x48, 0x89, 0x87, 0x88, 0x00, 0x00, 0x00,
};

// Verified WallTrackerNode::update lerp scaling addresses in NFS14.exe v1.4.0.0 x64.
constexpr uintptr_t kAddrWallTrackerChunk2             = 0x140A05101ULL;
constexpr uintptr_t kAddrWallTrackerChunk2End          = 0x140A0556DULL;
constexpr uintptr_t kAddrWallTrackerOrientLerpHook     = 0x140A051F4ULL; // 8B: mov rax, qword ptr [rsp + 0x160]
constexpr uintptr_t kAddrWallTrackerLevelDelayLerpHook = 0x140A0542DULL; // 8B: mov r14, qword ptr [rsp + 0x160]
constexpr size_t    kOffWallTrackerStackAgCtx          = 0x168ULL;       // AudioGraphContext* saved at [rsp + 0x168]
constexpr size_t    kOffAudioGraphContextDt            = 0x40ULL;        // verified via AudioGraphContext::getDeltaTime

constexpr uint8_t kExpectedWallTrackerOrientLerpBytes[8] = {
    0x48, 0x8B, 0x84, 0x24, 0x60, 0x01, 0x00, 0x00,
};

constexpr uint8_t kExpectedWallTrackerLevelDelayLerpBytes[8] = {
    0x4C, 0x8B, 0xB4, 0x24, 0x60, 0x01, 0x00, 0x00,
};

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
using FnVehAudioUpdaterDtor         = void(__fastcall*)(void* self, bool deleting);
using FnVehAudioUpdaterUpdate       = void(__fastcall*)(void* self, const fb::UpdateInfo* updateInfo);
using FnVehAudioEntityDtor          = void*(__fastcall*)(void* self, uintptr_t flags);
using FnSimpleUpdaterFlush          = void(__fastcall*)(void* self);
using FnCacheDataCallListeners      = void(__fastcall*)(void* cacheData, uint8_t isFirstWrite);

struct alignas(16) WheelAudioInterpState {
    fb::Vec3 prevPos[4]{};
    fb::Vec3 currPos[4]{};
    fb::Quat prevRot[4]{};
    fb::Quat currRot[4]{};
    uint32_t tagW[4]{};
    bool valid[4]{};
};

ru::NoDestruct<SafetyHookMid> g_slewTimeHook{};
ru::NoDestruct<SafetyHookMid> g_slewRemainingHook{};
ru::NoDestruct<SafetyHookMid> g_sampleClampR8Hook{};
ru::NoDestruct<SafetyHookMid> g_sampleClampRcxHook{};
ru::NoDestruct<SafetyHookMid> g_listenerOffsetPassHook{};
ru::NoDestruct<SafetyHookMid> g_soundMgrAddOffsetHook{};
ru::NoDestruct<SafetyHookMid> g_soundMgrCommitOffsetHook{};
ru::NoDestruct<SafetyHookMid> g_vehAudioUpdaterRegHook{};
ru::NoDestruct<SafetyHookMid> g_wallTrackerOrientLerpHook{};
ru::NoDestruct<SafetyHookMid> g_wallTrackerLevelDelayLerpHook{};

alignas(16) StagingSoundManager   g_stagedListenerMgr{};
FnListenerOffsetUpdaterUpdate     g_origListenerOffsetUpdaterUpdate = nullptr;
std::atomic<bool>                 g_listenerOffsetStagingArmed{false};

ru::NoDestruct<ru::SideTable<void, WheelAudioInterpState>> g_wheelAudioStates{};
static_assert(std::is_trivially_destructible_v<decltype(g_wheelAudioStates)>);
std::atomic<void*>                         g_vehAudioPostFrameUpdater{nullptr};
FnVehAudioUpdaterDtor                      g_origVehAudioUpdaterDtor   = nullptr;
FnVehAudioUpdaterUpdate                    g_origVehAudioUpdaterUpdate = nullptr;
FnVehAudioEntityDtor                       g_origVehAudioEntityDtor    = nullptr;

std::atomic<bool>                 g_audioPatched{false};

constexpr bool IsPlausibleUserAddr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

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
    if (IsPlausibleUserAddr(ctx.rsi)) {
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
    // Verify all 4 targets upfront before installing any hook so a mismatch cannot leave
    // Hook 1 active without race-free SoundManager staging.
    if (!VerifyPdataBounds(kAddrListenerOffsetPassHook, kAddrListenerOffsetCtor, kAddrListenerOffsetCtorEnd) ||
        !mem::IsMemoryReadable(kAddrListenerOffsetPassCheck, sizeof(kExpectedListenerOffsetPassBytes)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrListenerOffsetPassCheck),
                    kExpectedListenerOffsetPassBytes,
                    sizeof(kExpectedListenerOffsetPassBytes)) != 0) {
        log::Error("GinsuAudioFix: ClientListenerOffsetEntity::ctor bounds/bytes check failed at 0x%llX.",
                   static_cast<unsigned long long>(kAddrListenerOffsetPassHook));
        return;
    }

    if (!mem::IsMemoryReadable(kVtableSlotListenerOffsetUpdate, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotListenerOffsetUpdate) != kExpectedListenerOffsetUpdate) {
        log::Warn("GinsuAudioFix: ClientListenerOffsetEntityUpdater::vt[2] mismatch at 0x%llX; skipping PostFrame listener offset.",
                  static_cast<unsigned long long>(kVtableSlotListenerOffsetUpdate));
        return;
    }

    if (!mem::IsMemoryReadable(kAddrSoundManagerAddListenerOff, sizeof(kExpectedAddListenerOffsetBytes)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrSoundManagerAddListenerOff),
                    kExpectedAddListenerOffsetBytes,
                    sizeof(kExpectedAddListenerOffsetBytes)) != 0) {
        log::Warn("GinsuAudioFix: SoundManager::addListenerOffset bytes mismatch at 0x%llX; skipping PostFrame listener offset.",
                  static_cast<unsigned long long>(kAddrSoundManagerAddListenerOff));
        return;
    }

    if (!VerifyPdataBounds(kAddrSoundManagerPostWaitAudio,
                           kAddrSoundManagerUpdateChunk2,
                           kAddrSoundManagerUpdateChunk2End) ||
        !mem::IsMemoryReadable(kAddrSoundManagerWaitAudioCall, sizeof(kExpectedWaitAudioCallBytes)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrSoundManagerWaitAudioCall),
                    kExpectedWaitAudioCallBytes,
                    sizeof(kExpectedWaitAudioCallBytes)) != 0) {
        log::Warn("GinsuAudioFix: SoundManager::update waitAudio site mismatch at 0x%llX; skipping PostFrame listener offset.",
                  static_cast<unsigned long long>(kAddrSoundManagerWaitAudioCall));
        return;
    }

    auto passRes = SafetyHookMid::create(
        reinterpret_cast<void*>(kAddrListenerOffsetPassHook),
        &OnListenerOffsetUpdaterRegister);
    auto commitRes = SafetyHookMid::create(
        reinterpret_cast<void*>(kAddrSoundManagerPostWaitAudio),
        &OnSoundManagerCommitListenerOffset);
    auto addRes = SafetyHookMid::create(
        reinterpret_cast<void*>(kAddrSoundManagerAddListenerOff),
        &OnSoundManagerAddListenerOffset);
    if (!passRes || !commitRes || !addRes) {
        if (addRes) {
            addRes->reset();
        }
        if (commitRes) {
            commitRes->reset();
        }
        if (passRes) {
            passRes->reset();
        }
        log::Error("GinsuAudioFix: failed to install ListenerOffset PostFrame/staging hooks; rolled back.");
        return;
    }

    if (!mem::PatchVtableSlot(
            kVtableSlotListenerOffsetUpdate,
            reinterpret_cast<void*>(&Hook_ListenerOffsetUpdater_Update),
            reinterpret_cast<void**>(&g_origListenerOffsetUpdaterUpdate))) {
        addRes->reset();
        commitRes->reset();
        passRes->reset();
        log::Error("GinsuAudioFix: failed to patch ClientListenerOffsetEntityUpdater::vt[2] at 0x%llX; rolled back.",
                   static_cast<unsigned long long>(kVtableSlotListenerOffsetUpdate));
        return;
    }

    g_listenerOffsetPassHook   = std::move(*passRes);
    g_soundMgrCommitOffsetHook = std::move(*commitRes);
    g_soundMgrAddOffsetHook    = std::move(*addRes);
    g_listenerOffsetStagingArmed.store(true, std::memory_order_release);

    // Late-injection support: migrate an already-constructed updater from PreSim -> PostFrame.
    if (fb::g_updateManagers != nullptr &&
        mem::IsMemoryReadable(kGlobalListenerOffsetUpdater, sizeof(uintptr_t))) {
        auto* const existing = *reinterpret_cast<uint8_t* const*>(kGlobalListenerOffsetUpdater);
        const uintptr_t existingAddr = reinterpret_cast<uintptr_t>(existing);
        if (IsPlausibleUserAddr(existingAddr) &&
            mem::IsMemoryReadable(existingAddr + kOffSimpleUpdaterUpdatePass, sizeof(int32_t))) {
            auto* const passPtr = reinterpret_cast<int32_t*>(existing + kOffSimpleUpdaterUpdatePass);
            if (*passPtr == static_cast<int32_t>(fb::UpdatePass_PreSim)) {
                fb::g_updateManagers[0].manager[fb::UpdatePass_PreSim].removeUpdater(
                    reinterpret_cast<fb::Updater*>(existing));
                *passPtr = static_cast<int32_t>(kUpdatePassPostFrame);
                fb::g_updateManagers[0].manager[fb::UpdatePass_PostFrame].addUpdater(
                    reinterpret_cast<fb::Updater*>(existing));
            }
        }
    }

    log::Info("GinsuAudioFix: ClientListenerOffsetEntity moved to UpdatePass_PostFrame (staging=armed).");
}

bool TryReadWheelOverrideTransform(const void* entity, size_t off, fb::LinearTransform& outT) noexcept {
    if (!IsPlausibleUserAddr(reinterpret_cast<uintptr_t>(entity))) {
        return false;
    }
    const auto propAddr = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<const uint8_t*>(entity) + off);
    if (!IsPlausibleUserAddr(propAddr) || (propAddr & 0x7ULL) != 0) {
        return false;
    }
    const uintptr_t rawWord = *reinterpret_cast<const uintptr_t*>(propAddr);
    if ((rawWord & 1ULL) == 0) {
        return false;
    }
    const uintptr_t dstAddr = rawWord & ~3ULL;
    if (!IsPlausibleUserAddr(dstAddr) || (dstAddr & 0xFULL) != 0) {
        return false;
    }
    outT = *reinterpret_cast<const fb::LinearTransform*>(dstAddr);
    return true;
}

void WriteWheelOverrideTransform(void* entity, size_t off, const fb::LinearTransform& val) {
    if (!IsPlausibleUserAddr(reinterpret_cast<uintptr_t>(entity))) {
        return;
    }
    const auto propAddr = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<const uint8_t*>(entity) + off);
    if (!IsPlausibleUserAddr(propAddr) || (propAddr & 0x7ULL) != 0) {
        return;
    }
    auto* const propHeader = reinterpret_cast<uintptr_t*>(propAddr);
    const uintptr_t rawWord = *propHeader;
    const uintptr_t dstAddr = rawWord & ~3ULL;
    if (!IsPlausibleUserAddr(dstAddr) || (dstAddr & 0xFULL) != 0) {
        return;
    }
    *propHeader = rawWord | 3ULL;
    *reinterpret_cast<fb::LinearTransform*>(dstAddr) = val;
    const uint8_t isFirst = static_cast<uint8_t>((~rawWord) & 1ULL);
    reinterpret_cast<FnCacheDataCallListeners>(kAddrCacheDataCallListeners)(propHeader, isFirst);
}

void PublishInterpolatedWheelTransforms(void* entity, const WheelAudioInterpState& st, float t) {
    for (size_t w = 0; w < 4; ++w) {
        if (!st.valid[w]) {
            continue;
        }
        const fb::Vec pos = fb::VecLerp(st.prevPos[w], st.currPos[w], t);
        const fb::Quat rot = fb::slerp(st.prevRot[w], st.currRot[w], t);
        fb::LinearTransform outT(rot, fb::Vec3(pos));
        outT.trans.simdValue.m128_u32[3] = st.tagW[w];
        WriteWheelOverrideTransform(entity, kOffVehAudioWheelOverrides[w], outT);
    }
}

void RegisterVehAudioUpdaterPostFrame(void* updater) {
    if (!IsPlausibleUserAddr(reinterpret_cast<uintptr_t>(updater)) || fb::g_updateManagers == nullptr) {
        return;
    }
    void* expected = nullptr;
    if (g_vehAudioPostFrameUpdater.compare_exchange_strong(expected, updater, std::memory_order_acq_rel)) {
        fb::g_updateManagers[0].manager[fb::UpdatePass_PostFrame].addUpdater(
            reinterpret_cast<fb::Updater*>(updater));
    }
}

void OnVehAudioUpdaterCreated(SafetyHookContext& ctx) {
    RegisterVehAudioUpdaterPostFrame(reinterpret_cast<void*>(ctx.rdi));
}

void __fastcall Hook_VehAudioUpdater_Dtor(void* self, bool deleting) {
    void* expected = self;
    if (g_vehAudioPostFrameUpdater.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel) &&
        fb::g_updateManagers != nullptr) {
        fb::g_updateManagers[0].manager[fb::UpdatePass_PostFrame].removeUpdater(
            reinterpret_cast<fb::Updater*>(self));
    }
    if (g_origVehAudioUpdaterDtor) {
        g_origVehAudioUpdaterDtor(self, deleting);
    }
}

bool ValidateSimpleUpdaterSpan(void** begin, void** end) noexcept {
    const uintptr_t beginAddr = reinterpret_cast<uintptr_t>(begin);
    const uintptr_t endAddr   = reinterpret_cast<uintptr_t>(end);
    if (!IsPlausibleUserAddr(beginAddr) || !IsPlausibleUserAddr(endAddr) ||
        (beginAddr & 7ULL) != 0 || (endAddr & 7ULL) != 0 || end < begin) {
        return false;
    }
    return static_cast<size_t>(reinterpret_cast<const uint8_t*>(end) -
                               reinterpret_cast<const uint8_t*>(begin)) <= 4096U;
}

void* __fastcall Hook_VehAudioEntity_Dtor(void* self, uintptr_t flags) {
    g_wheelAudioStates->Erase(self);
    return g_origVehAudioEntityDtor ? g_origVehAudioEntityDtor(self, flags) : nullptr;
}

void __fastcall Hook_VehAudioUpdater_Update(void* self, const fb::UpdateInfo* info) {
    if (!info) {
        if (g_origVehAudioUpdaterUpdate) {
            g_origVehAudioUpdaterUpdate(self, info);
        }
        return;
    }

    if (info->updatePass == fb::UpdatePass_PostSim) {
        if (g_origVehAudioUpdaterUpdate) {
            g_origVehAudioUpdaterUpdate(self, info);
        }

        auto* const base = reinterpret_cast<uint8_t*>(self);
        auto** const begin = *reinterpret_cast<void***>(base + kOffSimpleUpdaterBegin);
        auto** const end   = *reinterpret_cast<void***>(base + kOffSimpleUpdaterEnd);
        if (!ValidateSimpleUpdaterSpan(begin, end)) {
            return;
        }
        const float t = fb::clamp(info->interpolationFactor, 0.0f, 1.0f);

        for (void** it = begin; it != end; ++it) {
            void* const entity = *it;
            if (!IsPlausibleUserAddr(reinterpret_cast<uintptr_t>(entity))) {
                continue;
            }
            WheelAudioInterpState& st = g_wheelAudioStates->GetOrCreate(entity);
            for (size_t w = 0; w < 4; ++w) {
                fb::LinearTransform rawT{};
                if (!TryReadWheelOverrideTransform(entity, kOffVehAudioWheelOverrides[w], rawT)) {
                    continue;
                }
                const fb::Vec3 pos = rawT.trans;
                const fb::Quat rot(rawT);
                const uint32_t tagW = rawT.trans.simdValue.m128_u32[3];
                if (!st.valid[w] || pos.distanceSq(st.currPos[w]) > kWheelTeleportDistSqThreshold) {
                    st.prevPos[w] = pos;
                    st.currPos[w] = pos;
                    st.prevRot[w] = rot;
                    st.currRot[w] = rot;
                    st.valid[w] = true;
                } else {
                    st.prevPos[w] = st.currPos[w];
                    st.currPos[w] = pos;
                    st.prevRot[w] = st.currRot[w];
                    st.currRot[w] = rot;
                }
                st.tagW[w] = tagW;
            }
            if (t < 1.0f - 1e-4f) {
                PublishInterpolatedWheelTransforms(entity, st, t);
            }
        }
        return;
    }

    if (info->updatePass == fb::UpdatePass_PostFrame) {
        reinterpret_cast<FnSimpleUpdaterFlush>(kAddrSimpleUpdaterFlush)(self);
        auto* const base = reinterpret_cast<uint8_t*>(self);
        auto** const begin = *reinterpret_cast<void***>(base + kOffSimpleUpdaterBegin);
        auto** const end   = *reinterpret_cast<void***>(base + kOffSimpleUpdaterEnd);
        if (!ValidateSimpleUpdaterSpan(begin, end)) {
            return;
        }
        const float t = fb::clamp(info->interpolationFactor, 0.0f, 1.0f);

        for (void** it = begin; it != end; ++it) {
            void* const entity = *it;
            if (!IsPlausibleUserAddr(reinterpret_cast<uintptr_t>(entity))) {
                continue;
            }
            if (const WheelAudioInterpState* st = g_wheelAudioStates->Find(entity)) {
                PublishInterpolatedWheelTransforms(entity, *st, t);
            }
        }
    }
}

void InstallVehicleAudioLogicWheelInterpFix() {
    if (!VerifyPdataBounds(kAddrVehAudioLogicUpdaterRegHook, kAddrVehAudioLogicCtor, kAddrVehAudioLogicCtorEnd) ||
        !mem::IsMemoryReadable(kAddrVehAudioLogicUpdaterRegHook, sizeof(kExpectedVehAudioUpdaterRegBytes)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrVehAudioLogicUpdaterRegHook),
                    kExpectedVehAudioUpdaterRegBytes,
                    sizeof(kExpectedVehAudioUpdaterRegBytes)) != 0) {
        log::Warn("GinsuAudioFix: ClientVehicleAudioLogicEntity::ctor verification failed at 0x%llX.",
                  static_cast<unsigned long long>(kAddrVehAudioLogicUpdaterRegHook));
        return;
    }

    if (!mem::IsMemoryReadable(kVtableSlotVehAudioUpdaterDtor, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotVehAudioUpdaterDtor) != kExpectedVehAudioUpdaterDtor ||
        !mem::IsMemoryReadable(kVtableSlotVehAudioUpdaterUpdate, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotVehAudioUpdaterUpdate) != kExpectedVehAudioUpdaterUpdate ||
        !mem::IsMemoryReadable(kVtableSlotVehAudioEntityDtor, sizeof(uintptr_t)) ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotVehAudioEntityDtor) != kExpectedVehAudioEntityDtor) {
        log::Warn("GinsuAudioFix: ClientVehicleAudioLogicEntity vtable slots mismatched expected addresses.");
        return;
    }

    auto regRes = SafetyHookMid::create(
        reinterpret_cast<void*>(kAddrVehAudioLogicUpdaterRegHook),
        &OnVehAudioUpdaterCreated);
    if (!regRes) {
        log::Warn("GinsuAudioFix: failed to install ClientVehicleAudioLogicEntity updater MidHook at 0x%llX.",
                  static_cast<unsigned long long>(kAddrVehAudioLogicUpdaterRegHook));
        return;
    }

    if (!mem::PatchVtableSlot(
            kVtableSlotVehAudioUpdaterDtor,
            reinterpret_cast<void*>(&Hook_VehAudioUpdater_Dtor),
            reinterpret_cast<void**>(&g_origVehAudioUpdaterDtor))) {
        regRes->reset();
        log::Warn("GinsuAudioFix: failed to patch ClientVehicleAudioLogicEntityUpdater::dtor vtable slot.");
        return;
    }

    if (!mem::PatchVtableSlot(
            kVtableSlotVehAudioUpdaterUpdate,
            reinterpret_cast<void*>(&Hook_VehAudioUpdater_Update),
            reinterpret_cast<void**>(&g_origVehAudioUpdaterUpdate))) {
        mem::PatchVtableSlot(kVtableSlotVehAudioUpdaterDtor,
                             reinterpret_cast<void*>(g_origVehAudioUpdaterDtor), nullptr);
        g_origVehAudioUpdaterDtor = nullptr;
        regRes->reset();
        log::Warn("GinsuAudioFix: failed to patch ClientVehicleAudioLogicEntityUpdater::update vtable slot; rolled back.");
        return;
    }

    if (!mem::PatchVtableSlot(
            kVtableSlotVehAudioEntityDtor,
            reinterpret_cast<void*>(&Hook_VehAudioEntity_Dtor),
            reinterpret_cast<void**>(&g_origVehAudioEntityDtor))) {
        mem::PatchVtableSlot(kVtableSlotVehAudioUpdaterUpdate,
                             reinterpret_cast<void*>(g_origVehAudioUpdaterUpdate), nullptr);
        mem::PatchVtableSlot(kVtableSlotVehAudioUpdaterDtor,
                             reinterpret_cast<void*>(g_origVehAudioUpdaterDtor), nullptr);
        g_origVehAudioUpdaterUpdate = nullptr;
        g_origVehAudioUpdaterDtor   = nullptr;
        regRes->reset();
        log::Warn("GinsuAudioFix: failed to patch ClientVehicleAudioLogicEntity::dtor vtable slot; rolled back.");
        return;
    }

    g_vehAudioUpdaterRegHook = std::move(*regRes);

    if (mem::IsMemoryReadable(kGlobalVehAudioLogicUpdater, sizeof(uintptr_t))) {
        void* const existing = *reinterpret_cast<void* const*>(kGlobalVehAudioLogicUpdater);
        if (IsPlausibleUserAddr(reinterpret_cast<uintptr_t>(existing))) {
            RegisterVehAudioUpdaterPostFrame(existing);
        }
    }

    log::Info("GinsuAudioFix: ClientVehicleAudioLogicEntity 4-wheel audio transform PostFrame interpolation installed.");
}

float ReadWallTrackerDt(uintptr_t rsp) noexcept {
    constexpr float kFallback30HzDt = 1.0f / 30.0f;
    if (!IsPlausibleUserAddr(rsp) || (rsp & 0x7ULL) != 0) {
        return kFallback30HzDt;
    }
    const uintptr_t agCtxPtr = *reinterpret_cast<const uintptr_t*>(rsp + kOffWallTrackerStackAgCtx);
    if (!IsPlausibleUserAddr(agCtxPtr) || (agCtxPtr & 0x7ULL) != 0) {
        return kFallback30HzDt;
    }
    const float dt = *reinterpret_cast<const float*>(agCtxPtr + kOffAudioGraphContextDt);
    if (!std::isfinite(dt) || dt <= 0.0f) {
        return kFallback30HzDt;
    }
    return fb::clamp(dt, 1.0f / 1000.0f, 1.0f / 15.0f);
}

float ScalePerFrameLerpForDt(float alpha30Hz, float dt) noexcept {
    if (!std::isfinite(alpha30Hz) || alpha30Hz <= 0.0f || alpha30Hz >= 1.0f) {
        return alpha30Hz;
    }
    return 1.0f - std::pow(1.0f - alpha30Hz, dt * 30.0f);
}

void OnWallTrackerOrientLerp(SafetyHookContext& ctx) {
    const float dt = ReadWallTrackerDt(ctx.rsp);
    ctx.xmm14.f32[0] = ScalePerFrameLerpForDt(ctx.xmm14.f32[0], dt);
}

void OnWallTrackerLevelDelayLerp(SafetyHookContext& ctx) {
    const float dt = ReadWallTrackerDt(ctx.rsp);
    ctx.xmm0.f32[0] = ScalePerFrameLerpForDt(ctx.xmm0.f32[0], dt);
    ctx.xmm1.f32[0] = ScalePerFrameLerpForDt(ctx.xmm1.f32[0], dt);
}

void InstallWallTrackerLerpDtFix() {
    if (!VerifyPdataBounds(kAddrWallTrackerOrientLerpHook, kAddrWallTrackerChunk2, kAddrWallTrackerChunk2End) ||
        !VerifyPdataBounds(kAddrWallTrackerLevelDelayLerpHook, kAddrWallTrackerChunk2, kAddrWallTrackerChunk2End) ||
        !mem::IsMemoryReadable(kAddrWallTrackerOrientLerpHook, sizeof(kExpectedWallTrackerOrientLerpBytes)) ||
        !mem::IsMemoryReadable(kAddrWallTrackerLevelDelayLerpHook, sizeof(kExpectedWallTrackerLevelDelayLerpBytes)) ||
        std::memcmp(reinterpret_cast<const void*>(kAddrWallTrackerOrientLerpHook),
                    kExpectedWallTrackerOrientLerpBytes,
                    sizeof(kExpectedWallTrackerOrientLerpBytes)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(kAddrWallTrackerLevelDelayLerpHook),
                    kExpectedWallTrackerLevelDelayLerpBytes,
                    sizeof(kExpectedWallTrackerLevelDelayLerpBytes)) != 0) {
        log::Warn("GinsuAudioFix: WallTrackerNode::update verification failed; skipping lerp dt scaling.");
        return;
    }

    auto orientRes = SafetyHookMid::create(
        reinterpret_cast<void*>(kAddrWallTrackerOrientLerpHook),
        &OnWallTrackerOrientLerp);
    if (!orientRes) {
        log::Warn("GinsuAudioFix: failed to install WallTrackerNode OrientationLerp MidHook at 0x%llX.",
                  static_cast<unsigned long long>(kAddrWallTrackerOrientLerpHook));
        return;
    }

    auto levelDelayRes = SafetyHookMid::create(
        reinterpret_cast<void*>(kAddrWallTrackerLevelDelayLerpHook),
        &OnWallTrackerLevelDelayLerp);
    if (!levelDelayRes) {
        orientRes->reset();
        log::Warn("GinsuAudioFix: failed to install WallTrackerNode MainLevel/DelayLerp MidHook at 0x%llX.",
                  static_cast<unsigned long long>(kAddrWallTrackerLevelDelayLerpHook));
        return;
    }

    g_wallTrackerOrientLerpHook     = std::move(*orientRes);
    g_wallTrackerLevelDelayLerpHook = std::move(*levelDelayRes);

    log::Info("GinsuAudioFix: WallTrackerNode per-frame lerps scaled for high-FPS AudioGraph delta time.");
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
        g_audioPatched.store(false, std::memory_order_release);
        return;
    }

    // Verify expected `mulss xmm3, dword ptr [rip+disp32]` (F3 0F 59 1D ...) before replacing with 8 NOPs + MidHook.
    static constexpr uint8_t kExpectedSlewMul[8] = { 0xF3, 0x0F, 0x59, 0x1D, 0x6D, 0xE6, 0x3B, 0x00 };
    static constexpr uint8_t kNop8[8]            = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    if (!mem::PatchBytesVerified(kAddrGinsuSlewMul, kExpectedSlewMul, kNop8, sizeof(kNop8), "GinsuPlayer::slewMul")) {
        g_audioPatched.store(false, std::memory_order_release);
        return;
    }

    if (auto res = SafetyHookMid::create(reinterpret_cast<void*>(kAddrGinsuSlewMul), &OnGinsuComputeSlewSamples)) {
        g_slewTimeHook = std::move(*res);
    } else {
        mem::PatchBytes(kAddrGinsuSlewMul, kExpectedSlewMul, sizeof(kExpectedSlewMul));
        log::Error("GinsuAudioFix: failed to install dynamic slew MidHook at 0x%llX.",
                   static_cast<unsigned long long>(kAddrGinsuSlewMul));
        g_audioPatched.store(false, std::memory_order_release);
        return;
    }

    // Companion Ginsu synth frequency accumulation fixes for >30 FPS stability.
    static constexpr uint8_t kExpFreqAddNop[4]  = { 0xF3, 0x0F, 0x58, 0xCE }; // addss xmm1, xmm6
    static constexpr uint8_t kNop4[4]           = { 0x90, 0x90, 0x90, 0x90 }; // nop 4
    static constexpr uint8_t kExpFreqStepAdd[4] = { 0xF3, 0x0F, 0x5C, 0xE1 }; // subss xmm4, xmm1
    static constexpr uint8_t kAddXmm4[4]        = { 0xF3, 0x0F, 0x58, 0xE2 }; // addss xmm4, xmm2
    static constexpr uint8_t kExpFreqCopy[3]    = { 0x0F, 0x2F, 0xE5 };       // comiss xmm4, xmm5
    static constexpr uint8_t kMovXmm7[3]        = { 0x0F, 0x28, 0xFC };       // movaps xmm7, xmm4
    static constexpr uint8_t kExpFreqJump[2]    = { 0x77, 0x13 };             // ja 0x1410316B7
    static constexpr uint8_t kJmpShort[2]       = { 0xEB, 0x2D };             // jmp 0x1410316D1

    mem::PatchBytesVerified(kAddrGinsuFreqAddNop, kExpFreqAddNop, kNop4, sizeof(kNop4), "GinsuPlayer::freqAdd");
    mem::PatchBytesVerified(kAddrGinsuFreqStepAdd, kExpFreqStepAdd, kAddXmm4, sizeof(kAddXmm4), "GinsuPlayer::freqStepAdd");
    mem::PatchBytesVerified(kAddrGinsuFreqCopy, kExpFreqCopy, kMovXmm7, sizeof(kMovXmm7), "GinsuPlayer::freqCopy");
    mem::PatchBytesVerified(kAddrGinsuFreqJump, kExpFreqJump, kJmpShort, sizeof(kJmpShort), "GinsuPlayer::freqJump");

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
    InstallVehicleAudioLogicWheelInterpFix();
    InstallWallTrackerLerpDtFix();
}

void ShutdownGinsuAudioFixes() {
    g_listenerOffsetStagingArmed.store(false, std::memory_order_release);

    g_wallTrackerLevelDelayLerpHook->reset();
    g_wallTrackerOrientLerpHook->reset();
    g_vehAudioUpdaterRegHook->reset();
    g_soundMgrAddOffsetHook->reset();
    g_soundMgrCommitOffsetHook->reset();
    g_listenerOffsetPassHook->reset();
    g_sampleClampRcxHook->reset();
    g_sampleClampR8Hook->reset();
    g_slewRemainingHook->reset();
    g_slewTimeHook->reset();

    if (g_origListenerOffsetUpdaterUpdate) {
        mem::PatchVtableSlot(kVtableSlotListenerOffsetUpdate,
                             reinterpret_cast<void*>(g_origListenerOffsetUpdaterUpdate), nullptr);
    }
    if (g_origVehAudioEntityDtor) {
        mem::PatchVtableSlot(kVtableSlotVehAudioEntityDtor,
                             reinterpret_cast<void*>(g_origVehAudioEntityDtor), nullptr);
    }
    if (g_origVehAudioUpdaterUpdate) {
        mem::PatchVtableSlot(kVtableSlotVehAudioUpdaterUpdate,
                             reinterpret_cast<void*>(g_origVehAudioUpdaterUpdate), nullptr);
    }
    if (g_origVehAudioUpdaterDtor) {
        mem::PatchVtableSlot(kVtableSlotVehAudioUpdaterDtor,
                             reinterpret_cast<void*>(g_origVehAudioUpdaterDtor), nullptr);
    }

    g_vehAudioPostFrameUpdater.store(nullptr, std::memory_order_release);
    g_audioPatched.store(false, std::memory_order_release);
}

} // namespace ru::audio
