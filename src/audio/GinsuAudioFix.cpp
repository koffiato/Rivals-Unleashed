// SPDX-License-Identifier: MIT
#include "audio/GinsuAudioFix.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/SideTable.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/Types.h"

#include <windows.h>

#include <safetyhook.hpp>

#include <algorithm>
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
constexpr uintptr_t kAddrGinsuSlewMul          = 0x14103152FULL; // 8-byte `mulss xmm3, [rip+disp32]` (33.0f ms before unpatched 0x14103154C `* 0.001f`)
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

// Verified AudioCoreManager::updateVoiceBudget (.pdata 0x1410729B0..0x141072C7D).
// Called once per render frame by AudioCoreManager::update (0x1410744B4). Pushes the active
// SoundGraph DSP load into a 10-frame circular median buffer (+0x13C0[10]) with no dt scaling,
// shrinking the intended 333 ms smoothing window to 60-83 ms at 120-165 FPS and accelerating
// post-cull cascade checks. Gating invocations to <= 30 Hz restores the vanilla 333 ms window.
constexpr uintptr_t kAddrAudioCoreUpdateVoiceBudget    = 0x1410729B0ULL;
constexpr uintptr_t kAddrAudioCoreUpdateVoiceBudgetEnd = 0x141072C7DULL;
constexpr uint8_t kSigAudioCoreUpdateVoiceBudget[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C,
    0x24, 0x20, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83,
};

// Verified WallTrackerNode::update and Race AudioGraph dt scaling addresses in NFS14.exe v1.4.0.0 x64.
// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - sizeof(uintptr_t).
constexpr size_t    kSafetyHookMidRspShift             = sizeof(uintptr_t);
constexpr uintptr_t kAddrWallTrackerChunk2             = 0x140A05101ULL;
constexpr uintptr_t kAddrWallTrackerChunk2End          = 0x140A0556DULL;
constexpr uintptr_t kAddrWallTrackerOrientLerpHook     = 0x140A051F4ULL; // 8B: mov rax, qword ptr [rsp + 0x160]
constexpr uintptr_t kAddrWallTrackerLevelDelayLerpHook = 0x140A0542DULL; // 8B: mov r14, qword ptr [rsp + 0x160]
constexpr size_t    kOffWallTrackerStackAgCtx          = 0x168ULL;       // AudioGraphContext* saved at [orig_rsp + 0x168]
constexpr size_t    kOffAudioGraphContextDt            = 0x40ULL;        // verified via AudioGraphContext::getDeltaTime

constexpr uint8_t kExpectedWallTrackerOrientLerpBytes[8] = {
    0x48, 0x8B, 0x84, 0x24, 0x60, 0x01, 0x00, 0x00,
};

constexpr uint8_t kExpectedWallTrackerLevelDelayLerpBytes[8] = {
    0x4C, 0x8B, 0xB4, 0x24, 0x60, 0x01, 0x00, 0x00,
};

constexpr uintptr_t kAddrDynamicsGainBegin          = 0x140A0269EULL;
constexpr uintptr_t kAddrDynamicsGainEnd            = 0x140A02800ULL;
constexpr uintptr_t kAddrDynamicsGainLerpHook       = 0x140A027A1ULL; // movss xmm1, [rsi]; movss xmm2, xmm8; movss xmm0, xmm6
constexpr uint8_t kExpectedDynamicsGainLerpBytes[13] = {
    0xF3, 0x0F, 0x10, 0x0E,
    0xF3, 0x41, 0x0F, 0x10, 0xD0,
    0xF3, 0x0F, 0x10, 0xC6,
};

constexpr uintptr_t kAddrAutoNormBegin              = 0x140A03BF0ULL;
constexpr uintptr_t kAddrAutoNormEnd                = 0x140A03DF6ULL;
constexpr uintptr_t kAddrAutoNormBipolarDecayHook   = 0x140A03CCCULL; // mulss xmm3, [rbx]; comiss xmm2, xmm3
constexpr uintptr_t kAddrAutoNormMinWeightHook      = 0x140A03D32ULL; // movaps xmm4, xmm2; subss xmm4, xmm0; mulss xmm0, [rbx+4]
constexpr uintptr_t kAddrAutoNormMaxWeightHook      = 0x140A03D58ULL; // subss xmm2, xmm0; mulss xmm0, [rbx]; mulss xmm2, xmm1
constexpr uint8_t kExpectedAutoNormBipolarDecayBytes[7] = {
    0xF3, 0x0F, 0x59, 0x1B,
    0x0F, 0x2F, 0xD3,
};
constexpr uint8_t kExpectedAutoNormMinWeightBytes[12] = {
    0x0F, 0x28, 0xE2,
    0xF3, 0x0F, 0x5C, 0xE0,
    0xF3, 0x0F, 0x59, 0x43, 0x04,
};
constexpr uint8_t kExpectedAutoNormMaxWeightBytes[12] = {
    0xF3, 0x0F, 0x5C, 0xD0,
    0xF3, 0x0F, 0x59, 0x03,
    0xF3, 0x0F, 0x59, 0xD1,
};

constexpr uintptr_t kAddrSpikeFilterBegin           = 0x140A03EB0ULL;
constexpr uintptr_t kAddrSpikeFilterEnd             = 0x140A04155ULL;
constexpr uintptr_t kAddrSpikeFilterWeightHook      = 0x140A0401AULL; // mulss xmm3, xmm9; movss xmm9, [rip+0xc98f58]
constexpr uint8_t kExpectedSpikeFilterWeightBytes[14] = {
    0xF3, 0x41, 0x0F, 0x59, 0xD9,
    0xF3, 0x44, 0x0F, 0x10, 0x0D, 0x58, 0x8F, 0xC9, 0x00,
};

// ParameterFilterLpNode::update (0x14109DB20..0x14109DC05) and LfoNode::update (0x1410A44F0..0x1410A4703):
// Both clamp 1.0f / dt to [10.0f, 100.0f] Hz, causing 1.2x-2.4x faster filter convergence and LFO
// modulation above 100 FPS. Raise upper ceiling to 1000.0f Hz using unclamped 1/dt still in xmm0.
constexpr uintptr_t kAddrParamFilterLpBegin         = 0x14109DB20ULL;
constexpr uintptr_t kAddrParamFilterLpEnd           = 0x14109DC05ULL;
constexpr uintptr_t kAddrParamFilterLpHook          = 0x14109DBAFULL; // mov rdx, [rdx+0x30]; divss xmm4, xmm1
constexpr uint8_t kExpectedParamFilterLpBytes[8] = {
    0x48, 0x8B, 0x52, 0x30,
    0xF3, 0x0F, 0x5E, 0xE1,
};

constexpr uintptr_t kAddrLfoNodeBegin               = 0x1410A44F0ULL;
constexpr uintptr_t kAddrLfoNodeEnd                 = 0x1410A4703ULL;
constexpr uintptr_t kAddrLfoNodeHook                = 0x1410A4593ULL; // lea rdx, [rsi+0x18]; mov rcx, rdi
constexpr uint8_t kExpectedLfoNodeBytes[7] = {
    0x48, 0x8D, 0x56, 0x18,
    0x48, 0x8B, 0xCF,
};

// EventDelayNode::update (0x140815A93..0x140815BC7):
// Shifts its 64-bit delay register right by 1 bit every render frame (no dt usage -> FPS/30x too fast).
// Accumulate dt * 30.0f per slot so bit shifts execute at true 30 Hz cadence while clearing bit 0 after fire.
constexpr uintptr_t kAddrEventDelayChunkBegin       = 0x140815A93ULL;
constexpr uintptr_t kAddrEventDelayChunkEnd         = 0x140815BC7ULL;
constexpr uintptr_t kAddrEventDelayShiftHook        = 0x140815B45ULL;
constexpr uintptr_t kAddrEventDelayShiftResume      = 0x140815B58ULL;
constexpr uint8_t kExpectedEventDelayShiftBytes[15] = {
    0x48, 0x8B, 0x0E,                   // mov rcx, qword ptr [rsi]
    0x48, 0x8B, 0x04, 0xD9,             // mov rax, qword ptr [rcx + rbx*8]
    0x48, 0x85, 0xC0,                   // test rax, rax
    0x74, 0x07,                         // je 0x140815b58
    0x48, 0xD1, 0xE8,                   // shr rax, 1
};

// DeltaNode::update (.pdata chunk 2 0x1410A41F6..0x1410A428E inside 0x1410A41C0):
// Computes per-render-frame `inVal - prevVal` with no dt awareness. For 30 Hz stepped inputs
// (ForcedInduction_Patch_Master boost/spool, Overrun, RevLimiter, Drivetrain), (FPS/30 - 1) of
// every FPS/30 render frames see Delta == 0.0, strobing ConditionGroup(Delta < 0.0) at 30 Hz
// (breaking hood-view turbo blowoff/spool audio) and shrinking continuous deltas by 30/FPS.
constexpr uintptr_t kAddrDeltaNodeChunkBegin = 0x1410A41F6ULL;
constexpr uintptr_t kAddrDeltaNodeChunkEnd   = 0x1410A428EULL;
constexpr uintptr_t kAddrDeltaNodeWriteHook  = 0x1410A424EULL; // mov rdx, rbp; mov rcx, r15; call 0x1410A09E0
constexpr uint8_t kExpectedDeltaNodeWriteBytes[11] = {
    0x48, 0x8B, 0xD5,                   // mov rdx, rbp
    0x49, 0x8B, 0xCF,                   // mov rcx, r15
    0xE8, 0x87, 0xC7, 0xFF, 0xFF,       // call 0x1410a09e0
};

// Sound::updateDoppler (.pdata chunk 2 0x141086723..0x1410868C9, sole caller
// SoundPatchRuntime::updateVirtualization 0x14108CB30 @ 0x14108CE36):
// Smooths Doppler pitch with AudioSettings::SoundDopplerSmoothFactor (+0x60, 0.8f) per render frame
// without dt scaling: (1 - s) * target + s * prev. Scale s -> pow(s, dt * 30.0f) using caller's
// saved xmm6 (float dt) spilled at [orig_rsp + 0xC0] (movaps [rax - 0x28], xmm6 @ 0x1410866A5).
constexpr uintptr_t kAddrSoundDopplerChunkBegin      = 0x141086723ULL;
constexpr uintptr_t kAddrSoundDopplerChunkEnd        = 0x1410868C9ULL;
constexpr uintptr_t kAddrSoundDopplerSmoothHook      = 0x14108676FULL; // 17B clear before loop head 0x141086780
constexpr size_t    kOffSoundDopplerStackDt          = 0xC0ULL;        // saved caller xmm6 (float dt)
constexpr uint8_t kExpectedSoundDopplerSmoothBytes[17] = {
    0x45, 0x0F, 0x28, 0xE1,                         // movaps xmm12, xmm9
    0xF3, 0x45, 0x0F, 0x5C, 0xE5,                   // subss xmm12, xmm13
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, // nop dword ptr [rax + rax]
};

// SamplerNode::update Position chunk (0x141075466..0x1410754A2 inside SamplerNode::update 0x1410749F0):
// AudioCore::DacMixThread (0x14101B710) advances mix position on a 10 ms (100 Hz) tick. At >100 FPS,
// consecutive render frames observe Delta(Position) == 0 < 0.0001, causing PassbyPatch to re-enable EventGate.
constexpr uintptr_t kAddrSamplerPosChunkBegin   = 0x141075466ULL;
constexpr uintptr_t kAddrSamplerPosChunkEnd     = 0x1410754A2ULL;
constexpr uintptr_t kAddrSamplerPosHook         = 0x14107547BULL; // lea rdx, [rbx+0x88]; mov rcx, rsi; cvtsd2ss xmm2, xmm7
constexpr size_t    kOffSamplerStackPlayingFade = 0x140ULL;       // bStackX_8 at orig_rsp + 0x140
constexpr size_t    kOffSamplerStackPlayingMain = 0x150ULL;       // cStackX_18 at orig_rsp + 0x150
constexpr uint8_t kExpectedSamplerPosBytes[14] = {
    0x48, 0x8D, 0x93, 0x88, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0xCE,
    0xF2, 0x0F, 0x5A, 0xD7,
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
using FnVehAudioUpdaterDtor         = void*(__fastcall*)(void* self, uintptr_t flags);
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
ru::NoDestruct<SafetyHookMid> g_dynamicsGainLerpHook{};
ru::NoDestruct<SafetyHookMid> g_autoNormBipolarDecayHook{};
ru::NoDestruct<SafetyHookMid> g_autoNormMinWeightHook{};
ru::NoDestruct<SafetyHookMid> g_autoNormMaxWeightHook{};
ru::NoDestruct<SafetyHookMid> g_spikeFilterWeightHook{};
ru::NoDestruct<SafetyHookMid> g_paramFilterLpRateHook{};
ru::NoDestruct<SafetyHookMid> g_lfoNodeRateHook{};
ru::NoDestruct<SafetyHookMid> g_eventDelayShiftHook{};
ru::NoDestruct<SafetyHookMid> g_deltaNodeWriteHook{};
ru::NoDestruct<SafetyHookMid> g_dopplerSmoothHook{};
ru::NoDestruct<SafetyHookMid> g_samplerPosHook{};
ru::NoDestruct<SafetyHookMid> g_soundDataMgrPostUpdateHook{};
ru::NoDestruct<SafetyHookMid> g_waveCacheLruMinHook{};
ru::NoDestruct<SafetyHookMid> g_waveCacheBudgetHook{};
ru::NoDestruct<SafetyHookMid> g_vehEffectPush0Hook{};
ru::NoDestruct<SafetyHookMid> g_vehEffectPush1Hook{};
ru::NoDestruct<SafetyHookMid> g_vehEffectPush2Hook{};
ru::NoDestruct<SafetyHookMid> g_vehEffectPush3Hook{};
ru::NoDestruct<SafetyHookInline> g_vehAutoClearHook{};
ru::NoDestruct<SafetyHookInline> g_vehAutoDtorHook{};

// Per-entity deduplication for VehicleEffectEntity::onPropertyChanged (0x140814D00) float vectors
// (+0x180/+0x1A0/+0x1C0/+0x1E0) on ClientRaceVehicleAutomationComponent: PostFrame SequenceEntityData
// curves (Audio/Prefabs/EngineStart, gearshift boltons) push FPS/30 copies before 30 Hz PostSim
// evaluation (0x14081E700 -> 0x140A57F10 sum / 0x140A57F80 mul) and vfunc_44 clear (0x1408223C0).
constexpr uintptr_t kAddrVehEffectChunkBegin = 0x140814D2AULL;
constexpr uintptr_t kAddrVehEffectChunkEnd   = 0x140814EA6ULL;
constexpr uintptr_t kAddrVehEffectPush0      = 0x140814DA4ULL;
constexpr uintptr_t kAddrVehEffectPush1      = 0x140814DD6ULL;
constexpr uintptr_t kAddrVehEffectPush2      = 0x140814E0BULL;
constexpr uintptr_t kAddrVehEffectPush3      = 0x140814E3DULL;
constexpr uintptr_t kAddrVehEffectEpilogue   = 0x140814E9EULL;
constexpr uintptr_t kAddrVehAutoClear        = 0x1408223C0ULL;
constexpr uintptr_t kAddrVehAutoClearEnd     = 0x1408223FEULL;
constexpr uintptr_t kAddrVehAutoDtor         = 0x14081AAC0ULL;
constexpr uintptr_t kAddrVehAutoDtorEnd      = 0x14081AAEFULL;

constexpr uint8_t kExpectedVehEffectPush0[10] = { 0xE8, 0x97, 0x63, 0x00, 0x00, 0xE9, 0xF0, 0x00, 0x00, 0x00 };
constexpr uint8_t kExpectedVehEffectPush1[10] = { 0xE8, 0xE5, 0x62, 0x00, 0x00, 0xE9, 0xBE, 0x00, 0x00, 0x00 };
constexpr uint8_t kExpectedVehEffectPush2[10] = { 0xE8, 0x50, 0x62, 0x00, 0x00, 0xE9, 0x89, 0x00, 0x00, 0x00 };
constexpr uint8_t kExpectedVehEffectPush3[7]  = { 0xE8, 0xBE, 0x60, 0x00, 0x00, 0xEB, 0x5A };
constexpr uint8_t kExpectedVehAutoClear[16]   = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0x48, 0x81, 0xC1, 0x80, 0x01, 0x00, 0x00,
};
constexpr uint8_t kExpectedVehAutoDtor[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0xE8,
};

struct VehEffectDedupEntry {
    uintptr_t comp;
    uintptr_t entity;
    uint16_t  vecOff;
    uint16_t  vecIdx;
    uint32_t  lastSeq;
};
constexpr size_t kVehEffectDedupCapacity = 64u;
SRWLOCK g_vehEffectDedupLock = SRWLOCK_INIT;
VehEffectDedupEntry g_vehEffectDedupSlots[kVehEffectDedupCapacity]{};
uint32_t g_vehEffectDedupSeq = 0u;

struct EventDelaySlotEntry {
    uintptr_t slotAddr;
    uint64_t  lastSeq;
    float     fracTicks;
};
constexpr size_t kEventDelayCacheSets = 64;
constexpr size_t kEventDelayCacheWays = 4;
SRWLOCK g_eventDelayLock = SRWLOCK_INIT;
EventDelaySlotEntry g_eventDelayCache[kEventDelayCacheSets * kEventDelayCacheWays]{};
uint64_t g_eventDelaySeq = 0;
std::atomic<uint64_t> g_eventDelayActiveSetMask{0ULL};

struct DeltaNodeSlotEntry {
    uintptr_t slotAddr;
    uint64_t  lastSeq;
    float     lastIn;
    float     windowStartIn;
    float     publishedDelta;
    float     accumSec;
    uint8_t   flatFrames;
    uint8_t   initialized;
};
constexpr size_t kDeltaNodeCacheSets = 64;
constexpr size_t kDeltaNodeCacheWays = 4;
SRWLOCK g_deltaNodeLock = SRWLOCK_INIT;
DeltaNodeSlotEntry g_deltaNodeCache[kDeltaNodeCacheSets * kDeltaNodeCacheWays]{};
uint64_t g_deltaNodeSeq = 0;

struct SamplerPosCacheEntry {
    uintptr_t instancePtr;
    uint64_t  lastSeq;
    double    lastRawPos;
    double    lastPublished;
    double    subTickAccum;
};
constexpr size_t kSamplerCacheSets = 64;
constexpr size_t kSamplerCacheWays = 4;
SRWLOCK g_samplerPosLock = SRWLOCK_INIT;
SamplerPosCacheEntry g_samplerPosCache[kSamplerCacheSets * kSamplerCacheWays]{};
uint64_t g_samplerPosSeq = 0;
std::atomic<uint64_t> g_samplerActiveSetMask{0ULL};

alignas(16) StagingSoundManager              g_stagedListenerMgr{};
std::atomic<FnListenerOffsetUpdaterUpdate> g_origListenerOffsetUpdaterUpdate{nullptr};
std::atomic<bool>                          g_listenerOffsetStagingArmed{false};
ru::hooks::StripedCallCounter              g_activeHookCalls{};

ru::NoDestruct<ru::SideTable<void, WheelAudioInterpState>> g_wheelAudioStates{};
static_assert(std::is_trivially_destructible_v<decltype(g_wheelAudioStates)>);
std::atomic<void*>                         g_vehAudioPostFrameUpdater{nullptr};
std::atomic<FnVehAudioUpdaterDtor>         g_origVehAudioUpdaterDtor{nullptr};
std::atomic<FnVehAudioUpdaterUpdate>       g_origVehAudioUpdaterUpdate{nullptr};
std::atomic<FnVehAudioEntityDtor>          g_origVehAudioEntityDtor{nullptr};

std::atomic<bool>                 g_audioPatched{false};
std::atomic<bool>                 g_primeChunkVerified{false};
std::atomic<bool>                 g_pendingUiWavePrime{false};

// Verified SoundDataManager & SoundWaveAsset ABI for UI_Playback Priority-7 async pre-priming (NFS14.exe v1.4.0.0 x64):
// - UI waves (audio/ui/fe/ui_wave_*) use SoundDataPolicy '_CompatWave_' (RequestBehavior=Explicit,
//   ReleaseBehavior=Bundle), so Frostbite skips pre-loading them on HP2 mount and starves Priority-2
//   SamplerNode requests behind world/texture/mesh CAS I/O for the first 4-5 seconds in Hideout.
// - Must use Priority 7 (NOT 8): Priority 8 sets Bit 0 (0x01) on chunkEntry+0x28, which blocks
//   SoundDataManager bundle-mount barrier (0x141089360 case 2 @ 0x1410898FC) against ResourceManager
//   Shard 0 State 18 (0x140171BE0) and triggers mode=2 superbundle probing (0x14017DE50) if *0x141CC2BE0 != 0.
//   Priority 7 still gets promoted to ResourceManager Shard 1's high-priority queue (+0x1A8) via 0x1401793E0
//   and receives the burst bypass at 0x14108D762 without joining the synchronous bundle barrier.
constexpr uint32_t  kUiWavePrimePriority             = 7u;
constexpr uintptr_t kGlobalSoundDataManagerPtr       = 0x141DF3EB8ULL;
constexpr uintptr_t kGlobalResourceMgrSuppressPtr    = 0x141CBCDBCULL; // uint32_t read by 0x140179140
constexpr uintptr_t kAddrSoundDataMgrPrimeChunk      = 0x141088400ULL; // .pdata 0x141088400..0x141088585
constexpr uintptr_t kAddrSoundDataMgrPrimeChunkEnd   = 0x141088585ULL;
constexpr uintptr_t kAddrSoundDataMgrUpdateBegin     = 0x14108CEB0ULL; // .pdata 0x14108CEB0..0x14108D907
constexpr uintptr_t kAddrSoundDataMgrUpdateEnd       = 0x14108D907ULL;
constexpr uintptr_t kAddrSoundDataMgrPostUpdateHook  = 0x14108D8CDULL; // post-unlock `mov rcx,[rbp+0x98]; xor rcx,rsp`
// Verified SoundDataManager::update WaveCache LRU & budget sites (NFS-MED-05, .pdata 0x14108CEB0..0x14108D907):
// - 0x14108D35D (27B clear to 0x14108D378): unsigned 8-bit min(r12b, wave->lruGen) inverts LRU into LIFO after 255 epoch wraps.
// - 0x14108D5E2 (29B clear to 0x14108D5FF): unsigned `budget - used` underflows to 0xFFFFxxxx when used > budget, skipping eviction.
constexpr uintptr_t kAddrWaveCacheLruMinSite         = 0x14108D35DULL;
constexpr uintptr_t kAddrWaveCacheLruMinResume       = 0x14108D372ULL;
constexpr uintptr_t kAddrWaveCacheBudgetSite         = 0x14108D5E2ULL;
constexpr uintptr_t kAddrWaveCacheBudgetNoEvict      = 0x14108D5F2ULL;
constexpr uintptr_t kAddrWaveCacheBudgetEvict        = 0x14108D5FFULL;
constexpr uint8_t kExpectedWaveCacheLruMin[21] = {
    0x41, 0x0F, 0xB6, 0x55, 0x26, // movzx edx, byte ptr [r13 + 0x26]
    0x8B, 0xCA,                   // mov ecx, edx
    0x41, 0x0F, 0xB6, 0xC4,       // movzx eax, r12b
    0x44, 0x3A, 0xE2,             // cmp r12b, dl
    0x0F, 0x42, 0xC8,             // cmovb ecx, eax
    0x44, 0x0F, 0xB6, 0xE1,       // movzx r12d, cl
};
constexpr uint8_t kExpectedWaveCacheBudget[16] = {
    0x8B, 0x8E, 0x50, 0x03, 0x00, 0x00, // mov ecx, dword ptr [rsi + 0x350]
    0x2B, 0x8E, 0x58, 0x03, 0x00, 0x00, // sub ecx, dword ptr [rsi + 0x358]
    0x3B, 0xCF,                         // cmp ecx, edi
    0x72, 0x0D,                         // jb 0x14108d5ff
};
constexpr uintptr_t kVtableSoundEntityData           = 0x14176CBD0ULL;
constexpr uintptr_t kVtableSoundPatchConfigAsset     = 0x141777840ULL;
constexpr uintptr_t kVtableAudioGraphAssetParamCfg   = 0x141776350ULL;
constexpr uintptr_t kVtableSoundWaveAsset            = 0x1417776C8ULL;

constexpr size_t    kOffPrefabBlueprintObjects       = 0x40ULL;  // PrefabBlueprint::Objects
constexpr size_t    kOffSoundEntitySound             = 0x18ULL;  // SoundEntityData::Sound
constexpr size_t    kOffSoundPatchCfgParamConfigs    = 0x48ULL;  // SoundPatchConfigurationAsset::ParameterConfigs
constexpr size_t    kOffAudioGraphAssetParamAsset    = 0x18ULL;  // AudioGraphAssetParameterConfigData::Asset
constexpr size_t    kOffAssetName                    = 0x10ULL;  // Asset::Name
constexpr size_t    kOffSoundDataAssetChunks         = 0x18ULL;  // SoundDataAsset::Chunks
constexpr size_t    kSoundDataChunkStride            = 0x14ULL;  // 16B Guid + uint32_t ChunkSize
constexpr size_t    kOffSoundDataChunkSize           = 0x10ULL;
constexpr size_t    kOffSoundDataMgrAssetBuckets     = 0x68ULL;  // SoundDataManager + 0x60 hash table buckets ptr
constexpr size_t    kOffSoundDataMgrAssetBucketCnt   = 0x70ULL;  // SoundDataManager + 0x60 bucket count (uint32_t)
constexpr size_t    kOffSoundDataMgrAssetNodeWave    = 0x10ULL;  // Bucket node SoundWaveAsset*
constexpr size_t    kOffSoundDataMgrAssetNodeNext    = 0x48ULL;  // Bucket chain next node* (0x1410894C1)
constexpr size_t    kOffSoundDataMgrSuppressCnt      = 0x36CULL; // SoundDataManager::m_suppressPrimeCount

constexpr uint8_t kExpectedSoundDataMgrPrimeChunk[16] = {
    0x40, 0x57, 0x41, 0x54, 0x41, 0x57, 0x48, 0x83,
    0xEC, 0x40, 0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE,
};
constexpr uint8_t kExpectedSoundDataMgrPostUpdate[10] = {
    0x48, 0x8B, 0x8D, 0x98, 0x00, 0x00, 0x00, 0x48,
    0x33, 0xCC,
};

using FnSoundDataMgrPrimeChunk = uint8_t(__fastcall*)(
    void* soundDataMgr,
    const void* soundDataAsset,
    const void* soundDataChunk,
    uint32_t chunkSize,
    int32_t priority,
    int32_t target,
    int8_t allowEvict,
    uint8_t flag8);

// Expected/replacement GinsuPlayer code bytes (shared across Apply & Shutdown).
constexpr uintptr_t kAddrGinsuSlewOuterBegin = 0x14103143CULL;
constexpr uintptr_t kAddrGinsuSlewOuterEnd   = 0x14103153CULL;
constexpr uintptr_t kAddrGinsuSynthBegin     = 0x14103153CULL;
constexpr uintptr_t kAddrGinsuSynthEnd       = 0x141031BB2ULL;

constexpr uint8_t kExpectedSlewMul[8]       = { 0xF3, 0x0F, 0x59, 0x1D, 0x6D, 0xE6, 0x3B, 0x00 };
constexpr uint8_t kNop8[8]                  = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
constexpr uint8_t kExpectedFreqAddNop[4]    = { 0xF3, 0x0F, 0x58, 0xCE };
constexpr uint8_t kNop4[4]                  = { 0x90, 0x90, 0x90, 0x90 };
constexpr uint8_t kExpectedFreqStepAdd[4]   = { 0xF3, 0x0F, 0x5C, 0xE1 };
constexpr uint8_t kAddXmm4[4]               = { 0xF3, 0x0F, 0x58, 0xE2 };
constexpr uint8_t kExpectedFreqCopy[3]      = { 0x0F, 0x2F, 0xE5 };
constexpr uint8_t kMovXmm7[3]               = { 0x0F, 0x28, 0xFC };
constexpr uint8_t kExpectedFreqJump[2]      = { 0x77, 0x13 };
constexpr uint8_t kJmpShort[2]              = { 0xEB, 0x2D };
constexpr uint8_t kExpectedModRmXmm3[1]     = { 0x9B };
constexpr uint8_t kPatchedModRmXmm1[1]      = { 0x8B };
constexpr uint8_t kExpectedSlewRemaining[8] = { 0x8B, 0x83, 0x24, 0x02, 0x00, 0x00, 0xF3, 0x0F };
constexpr uint8_t kExpectedSampleClampR8[8] = { 0xE8, 0x60, 0x20, 0x00, 0x00, 0x4D, 0x8B, 0xC6 };
constexpr uint8_t kExpectedSampleClampRcx[8]= { 0x89, 0x8C, 0x24, 0xF0, 0x00, 0x00, 0x00, 0x44 };

constexpr bool IsPlausibleUserAddr(uintptr_t addr) noexcept {
    return ru::seh::IsPlausibleUserPtr(addr);
}

void OnListenerOffsetUpdaterRegister(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    // Move ClientListenerOffsetEntity from UpdatePass_PreSim (0, 30 Hz) to UpdatePass_PostFrame (2, every render frame).
    ctx.r8 = kUpdatePassPostFrame;
}

void __fastcall Hook_ListenerOffsetUpdater_Update(void* self, const void* updateInfo) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    for (float& v : g_stagedListenerMgr.listenerOffset) {
        v = 0.0f;
    }
    if (const FnListenerOffsetUpdaterUpdate orig = g_origListenerOffsetUpdaterUpdate.load(std::memory_order_acquire)) {
        orig(self, updateInfo);
    }
}

void OnSoundManagerAddListenerOffset(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (g_listenerOffsetStagingArmed.load(std::memory_order_acquire)) {
        ctx.rcx = reinterpret_cast<uintptr_t>(&g_stagedListenerMgr);
    }
}

void OnSoundManagerCommitListenerOffset(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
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
    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrListenerOffsetPassHook, kAddrListenerOffsetCtor, kAddrListenerOffsetCtorEnd, "GinsuAudioFix", true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrListenerOffsetPassCheck, kExpectedListenerOffsetPassBytes, sizeof(kExpectedListenerOffsetPassBytes), "GinsuAudioFix::ListenerPass")) {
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

    if (!ru::hooks::VerifyPrologueBytes(
            kAddrSoundManagerAddListenerOff, kExpectedAddListenerOffsetBytes, sizeof(kExpectedAddListenerOffsetBytes), "GinsuAudioFix::AddListenerOffset")) {
        return;
    }

    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrSoundManagerPostWaitAudio,
                                                  kAddrSoundManagerUpdateChunk2,
                                                  kAddrSoundManagerUpdateChunk2End,
                                                  "GinsuAudioFix",
                                                  true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrSoundManagerWaitAudioCall, kExpectedWaitAudioCallBytes, sizeof(kExpectedWaitAudioCallBytes), "GinsuAudioFix::WaitAudio")) {
        return;
    }

    void* origListenerUpdate = *reinterpret_cast<void* const*>(kVtableSlotListenerOffsetUpdate);
    g_origListenerOffsetUpdaterUpdate.store(
        reinterpret_cast<FnListenerOffsetUpdaterUpdate>(origListenerUpdate),
        std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMid(g_listenerOffsetPassHook, kAddrListenerOffsetPassHook, &OnListenerOffsetUpdaterRegister, "ListenerOffsetPassHook") ||
        !tx.AddMid(g_soundMgrCommitOffsetHook, kAddrSoundManagerPostWaitAudio, &OnSoundManagerCommitListenerOffset, "SoundManagerPostWaitAudio") ||
        !tx.AddMid(g_soundMgrAddOffsetHook, kAddrSoundManagerAddListenerOff, &OnSoundManagerAddListenerOffset, "SoundManagerAddListenerOffset") ||
        !tx.AddVtablePatch(kVtableSlotListenerOffsetUpdate,
                           reinterpret_cast<void*>(&Hook_ListenerOffsetUpdater_Update),
                           &origListenerUpdate,
                           "ClientListenerOffsetEntityUpdater::vt[2]")) {
        tx.Rollback();
        g_origListenerOffsetUpdaterUpdate.store(nullptr, std::memory_order_release);
        log::Error("GinsuAudioFix: failed to install ListenerOffset PostFrame/staging hooks; rolled back.");
        return;
    }
    tx.Commit();
    g_origListenerOffsetUpdaterUpdate.store(
        reinterpret_cast<FnListenerOffsetUpdaterUpdate>(origListenerUpdate),
        std::memory_order_release);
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
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    RegisterVehAudioUpdaterPostFrame(reinterpret_cast<void*>(ctx.rdi));
}

void* __fastcall Hook_VehAudioUpdater_Dtor(void* self, uintptr_t flags) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    void* expected = self;
    if (g_vehAudioPostFrameUpdater.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel) &&
        fb::g_updateManagers != nullptr) {
        fb::g_updateManagers[0].manager[fb::UpdatePass_PostFrame].removeUpdater(
            reinterpret_cast<fb::Updater*>(self));
    }
    void* result = self;
    if (const FnVehAudioUpdaterDtor orig = g_origVehAudioUpdaterDtor.load(std::memory_order_acquire)) {
        result = orig(self, flags);
    }
    return result;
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
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    g_wheelAudioStates->Erase(self);
    const FnVehAudioEntityDtor orig = g_origVehAudioEntityDtor.load(std::memory_order_acquire);
    return orig ? orig(self, flags) : nullptr;
}

void __fastcall Hook_VehAudioUpdater_Update(void* self, const fb::UpdateInfo* info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!info) {
        if (const FnVehAudioUpdaterUpdate orig = g_origVehAudioUpdaterUpdate.load(std::memory_order_acquire)) {
            orig(self, info);
        }
        return;
    }

    if (info->updatePass == fb::UpdatePass_PostSim) {
        if (const FnVehAudioUpdaterUpdate orig = g_origVehAudioUpdaterUpdate.load(std::memory_order_acquire)) {
            orig(self, info);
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
            auto st = g_wheelAudioStates->GetOrCreateShared(entity);
            for (size_t w = 0; w < 4; ++w) {
                fb::LinearTransform rawT{};
                if (!TryReadWheelOverrideTransform(entity, kOffVehAudioWheelOverrides[w], rawT)) {
                    continue;
                }
                const fb::Vec3 pos = rawT.trans;
                const fb::Quat rot(rawT);
                const uint32_t tagW = rawT.trans.simdValue.m128_u32[3];
                if (!st->valid[w] || pos.distanceSq(st->currPos[w]) > kWheelTeleportDistSqThreshold) {
                    st->prevPos[w] = pos;
                    st->currPos[w] = pos;
                    st->prevRot[w] = rot;
                    st->currRot[w] = rot;
                    st->valid[w] = true;
                } else {
                    st->prevPos[w] = st->currPos[w];
                    st->currPos[w] = pos;
                    st->prevRot[w] = st->currRot[w];
                    st->currRot[w] = rot;
                }
                st->tagW[w] = tagW;
            }
            if (t < 1.0f - 1e-4f) {
                PublishInterpolatedWheelTransforms(entity, *st, t);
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
            if (auto st = g_wheelAudioStates->FindShared(entity)) {
                PublishInterpolatedWheelTransforms(entity, *st, t);
            }
        }
    }
}

void InstallVehicleAudioLogicWheelInterpFix() {
    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrVehAudioLogicUpdaterRegHook, kAddrVehAudioLogicCtor, kAddrVehAudioLogicCtorEnd, "GinsuAudioFix", true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrVehAudioLogicUpdaterRegHook, kExpectedVehAudioUpdaterRegBytes, sizeof(kExpectedVehAudioUpdaterRegBytes), "GinsuAudioFix::VehAudioCtor")) {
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

    void* origUpdaterDtor   = *reinterpret_cast<void* const*>(kVtableSlotVehAudioUpdaterDtor);
    void* origUpdaterUpdate = *reinterpret_cast<void* const*>(kVtableSlotVehAudioUpdaterUpdate);
    void* origEntityDtor    = *reinterpret_cast<void* const*>(kVtableSlotVehAudioEntityDtor);
    g_origVehAudioUpdaterDtor.store(reinterpret_cast<FnVehAudioUpdaterDtor>(origUpdaterDtor), std::memory_order_release);
    g_origVehAudioUpdaterUpdate.store(reinterpret_cast<FnVehAudioUpdaterUpdate>(origUpdaterUpdate), std::memory_order_release);
    g_origVehAudioEntityDtor.store(reinterpret_cast<FnVehAudioEntityDtor>(origEntityDtor), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMid(g_vehAudioUpdaterRegHook, kAddrVehAudioLogicUpdaterRegHook, &OnVehAudioUpdaterCreated, "VehAudioLogicUpdaterReg") ||
        !tx.AddVtablePatch(kVtableSlotVehAudioUpdaterDtor,
                           reinterpret_cast<void*>(&Hook_VehAudioUpdater_Dtor),
                           &origUpdaterDtor,
                           "VehAudioUpdater::dtor") ||
        !tx.AddVtablePatch(kVtableSlotVehAudioUpdaterUpdate,
                           reinterpret_cast<void*>(&Hook_VehAudioUpdater_Update),
                           &origUpdaterUpdate,
                           "VehAudioUpdater::update") ||
        !tx.AddVtablePatch(kVtableSlotVehAudioEntityDtor,
                           reinterpret_cast<void*>(&Hook_VehAudioEntity_Dtor),
                           &origEntityDtor,
                           "VehAudioEntity::dtor")) {
        tx.Rollback();
        g_origVehAudioEntityDtor.store(nullptr, std::memory_order_release);
        g_origVehAudioUpdaterUpdate.store(nullptr, std::memory_order_release);
        g_origVehAudioUpdaterDtor.store(nullptr, std::memory_order_release);
        log::Warn("GinsuAudioFix: failed to install ClientVehicleAudioLogicEntity wheel interp hooks; rolled back.");
        return;
    }
    tx.Commit();
    g_origVehAudioUpdaterDtor.store(reinterpret_cast<FnVehAudioUpdaterDtor>(origUpdaterDtor), std::memory_order_release);
    g_origVehAudioUpdaterUpdate.store(reinterpret_cast<FnVehAudioUpdaterUpdate>(origUpdaterUpdate), std::memory_order_release);
    g_origVehAudioEntityDtor.store(reinterpret_cast<FnVehAudioEntityDtor>(origEntityDtor), std::memory_order_release);

    if (mem::IsMemoryReadable(kGlobalVehAudioLogicUpdater, sizeof(uintptr_t))) {
        void* const existing = *reinterpret_cast<void* const*>(kGlobalVehAudioLogicUpdater);
        if (IsPlausibleUserAddr(reinterpret_cast<uintptr_t>(existing))) {
            RegisterVehAudioUpdaterPostFrame(existing);
        }
    }

    log::Info("GinsuAudioFix: ClientVehicleAudioLogicEntity 4-wheel audio transform PostFrame interpolation installed.");
}

float ReadAudioGraphContextDt(uintptr_t agCtxPtr) noexcept {
    constexpr float kFallback30HzDt = 1.0f / 30.0f;
    float dt = 0.0f;
    if (!ru::seh::SafeReadF32(agCtxPtr + kOffAudioGraphContextDt, dt) ||
        !std::isfinite(dt) || dt <= 0.0f) {
        return kFallback30HzDt;
    }
    return fb::clamp(dt, 1.0f / 1000.0f, 1.0f / 15.0f);
}

float ReadWallTrackerDt(uintptr_t rsp) noexcept {
    constexpr float kFallback30HzDt = 1.0f / 30.0f;
    uintptr_t agCtxPtr = 0;
    if (!rsp || !ru::seh::SafeReadPtr(rsp + kSafetyHookMidRspShift + kOffWallTrackerStackAgCtx, agCtxPtr)) {
        return kFallback30HzDt;
    }
    return ReadAudioGraphContextDt(agCtxPtr);
}

float ScalePerFrameLerpForDt(float alpha30Hz, float dt) noexcept {
    if (!std::isfinite(alpha30Hz) || alpha30Hz <= 0.0f || alpha30Hz >= 1.0f) {
        return alpha30Hz;
    }
    return 1.0f - std::pow(1.0f - alpha30Hz, dt * 30.0f);
}

float ScalePerFrameDecayForDt(float weight30Hz, float dt) noexcept {
    if (!std::isfinite(weight30Hz) || weight30Hz <= 0.0f || weight30Hz >= 1.0f) {
        return weight30Hz;
    }
    return std::pow(weight30Hz, dt * 30.0f);
}

void OnWallTrackerOrientLerp(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float dt = ReadWallTrackerDt(ctx.rsp);
    ctx.xmm14.f32[0] = ScalePerFrameLerpForDt(ctx.xmm14.f32[0], dt);
}

void OnWallTrackerLevelDelayLerp(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float dt = ReadWallTrackerDt(ctx.rsp);
    ctx.xmm0.f32[0] = ScalePerFrameLerpForDt(ctx.xmm0.f32[0], dt);
    ctx.xmm1.f32[0] = ScalePerFrameLerpForDt(ctx.xmm1.f32[0], dt);
}

void OnDynamicsGainLerp(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float dt = ReadAudioGraphContextDt(ctx.rdi);
    ctx.xmm6.f32[0] = ScalePerFrameLerpForDt(ctx.xmm6.f32[0], dt);
}

void OnAutoNormBipolarDecay(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float dt = ReadAudioGraphContextDt(ctx.rsi);
    ctx.xmm3.f32[0] = ScalePerFrameDecayForDt(ctx.xmm3.f32[0], dt);
}

void OnAutoNormMinWeight(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float dt = ReadAudioGraphContextDt(ctx.rsi);
    ctx.xmm0.f32[0] = ScalePerFrameDecayForDt(ctx.xmm0.f32[0], dt);
}

void OnAutoNormMaxWeight(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float dt = ReadAudioGraphContextDt(ctx.rsi);
    ctx.xmm0.f32[0] = ScalePerFrameDecayForDt(ctx.xmm0.f32[0], dt);
}

void OnSpikeFilterWeightAndMaxDelta(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float dt = ReadAudioGraphContextDt(ctx.rbp);
    ctx.xmm9.f32[0] = ScalePerFrameDecayForDt(ctx.xmm9.f32[0], dt);
    if (std::isfinite(ctx.xmm10.f32[0]) && ctx.xmm10.f32[0] > 0.0f && ctx.xmm10.f32[0] < 1e20f) {
        ctx.xmm10.f32[0] *= (dt * 30.0f);
    }
}

void OnSoundDopplerSmoothFactor(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    constexpr float kFallback30HzDt = 1.0f / 30.0f;
    float dt = kFallback30HzDt;
    if (ctx.rsp != 0ULL) {
        float readDt = 0.0f;
        if (seh::SafeReadF32(ctx.rsp + kSafetyHookMidRspShift + kOffSoundDopplerStackDt, readDt) &&
            std::isfinite(readDt) && readDt > 0.0f) {
            dt = fb::clamp(readDt, 1.0f / 1000.0f, 1.0f / 15.0f);
        }
    }
    ctx.xmm13.f32[0] = ScalePerFrameDecayForDt(ctx.xmm13.f32[0], dt);
}

void OnParamFilterLpSampleRate(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float rawHz = ctx.xmm0.f32[0];
    if (std::isfinite(rawHz)) {
        ctx.xmm1.f32[0] = fb::clamp(rawHz, 10.0f, 1000.0f);
    }
}

void OnLfoNodeSampleRate(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const float rawHz = ctx.xmm0.f32[0];
    if (std::isfinite(rawHz)) {
        ctx.xmm9.f32[0] = fb::clamp(rawHz, 10.0f, 1000.0f);
    }
}

void OnEventDelayShiftRegister(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uintptr_t regArray = 0ULL;
    if (!seh::SafeReadPtr(ctx.rsi, regArray) || !IsPlausibleUserAddr(regArray)) {
        return;
    }
    const uint64_t idx = ctx.rbx & 0xFFFFFFFFULL;
    const uintptr_t slotAddr = regArray + (idx * sizeof(uint64_t));
    uint64_t reg = 0ULL;
    if (!seh::SafeReadPtr(slotAddr, reg)) {
        return;
    }

    const size_t setIdx = ((slotAddr >> 3) ^ (slotAddr >> 11)) & (kEventDelayCacheSets - 1u);
    const size_t base   = setIdx * kEventDelayCacheWays;
    const uint64_t setBit = 1ULL << setIdx;
    if (reg == 0ULL) {
        if ((g_eventDelayActiveSetMask.load(std::memory_order_acquire) & setBit) != 0ULL) {
            AcquireSRWLockExclusive(&g_eventDelayLock);
            bool anyNonZeroInSet = false;
            for (size_t w = 0; w < kEventDelayCacheWays; ++w) {
                EventDelaySlotEntry& e = g_eventDelayCache[base + w];
                if (e.slotAddr == slotAddr) {
                    e.fracTicks = 0.0f;
                } else if (e.slotAddr != 0ULL && e.fracTicks > 0.0f) {
                    anyNonZeroInSet = true;
                }
            }
            if (!anyNonZeroInSet) {
                g_eventDelayActiveSetMask.fetch_and(~setBit, std::memory_order_release);
            }
            ReleaseSRWLockExclusive(&g_eventDelayLock);
        }
        ctx.rip = kAddrEventDelayShiftResume;
        return;
    }

    const float dt = ReadAudioGraphContextDt(ctx.rdi);
    int steps = 1;
    AcquireSRWLockExclusive(&g_eventDelayLock);
    EventDelaySlotEntry* found  = nullptr;
    EventDelaySlotEntry* empty  = nullptr;
    EventDelaySlotEntry* oldest = &g_eventDelayCache[base];
    for (size_t w = 0; w < kEventDelayCacheWays; ++w) {
        EventDelaySlotEntry& e = g_eventDelayCache[base + w];
        if (e.slotAddr == slotAddr) {
            found = &e;
            break;
        }
        if (e.slotAddr == 0 && empty == nullptr) {
            empty = &e;
        }
        if (e.lastSeq < oldest->lastSeq) {
            oldest = &e;
        }
    }
    EventDelaySlotEntry* slot = found ? found : (empty ? empty : oldest);
    if (!found) {
        slot->slotAddr  = slotAddr;
        slot->fracTicks = 0.0f;
    }
    slot->lastSeq = ++g_eventDelaySeq;
    slot->fracTicks += dt * 30.0f;
    steps = static_cast<int>(std::floor(slot->fracTicks));
    if (steps > 0) {
        slot->fracTicks -= static_cast<float>(steps);
    }
    if (slot->fracTicks < 0.0f || !std::isfinite(slot->fracTicks)) {
        slot->fracTicks = 0.0f;
    }
    if (slot->fracTicks > 0.0f) {
        g_eventDelayActiveSetMask.fetch_or(setBit, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_eventDelayLock);

    uint64_t nextReg = reg;
    if (steps <= 0) {
        // Bit 0 already fired above at 0x140815AFB..0x140815B27; clear it so it cannot re-fire
        // while bits 1..63 hold until the next 30 Hz tick boundary.
        nextReg &= ~1ULL;
    } else if (steps == 1) {
        nextReg >>= 1u;
    } else {
        const uint64_t skippedMask = (steps >= 64) ? (~1ULL) : (((1ULL << steps) - 1ULL) & ~1ULL);
        const bool hadSkippedEvent = (reg & skippedMask) != 0ULL;
        nextReg = (steps >= 64) ? 0ULL : (reg >> static_cast<unsigned>(steps));
        if (hadSkippedEvent) {
            nextReg |= 1ULL;
        }
    }

    (void)seh::WriteFieldSafeNoProtect<uint64_t>(slotAddr, nextReg);
    ctx.rip = kAddrEventDelayShiftResume;
}

void OnDeltaNodeWriteOutput(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uintptr_t prevArray = 0ULL;
    uint8_t isFirst = 0u;
    if (!seh::SafeReadPtr(ctx.rsi, prevArray) ||
        !IsPlausibleUserAddr(prevArray) ||
        !seh::SafeReadU8(ctx.rsi + 8ULL, isFirst)) {
        return;
    }

    const float inVal    = ctx.xmm6.f32[0];
    const float rawDelta = ctx.xmm2.f32[0];
    if (!std::isfinite(inVal) || !std::isfinite(rawDelta)) {
        return;
    }

    const uint64_t idx       = ctx.rbx & 0xFFFFFFFFULL;
    const uintptr_t slotAddr = prevArray + (idx * sizeof(float));
    const float dt           = ReadAudioGraphContextDt(ctx.r15);

    constexpr float kSimPeriodSec   = 1.0f / 30.0f;
    constexpr float kHoldTimeoutSec = kSimPeriodSec * 1.25f;
    constexpr float kChangeEps      = 1e-7f;

    const size_t base = (((slotAddr >> 2) ^ (slotAddr >> 10)) & (kDeltaNodeCacheSets - 1u)) * kDeltaNodeCacheWays;
    float outDelta = rawDelta;

    AcquireSRWLockExclusive(&g_deltaNodeLock);
    DeltaNodeSlotEntry* found  = nullptr;
    DeltaNodeSlotEntry* empty  = nullptr;
    DeltaNodeSlotEntry* oldest = &g_deltaNodeCache[base];
    for (size_t w = 0; w < kDeltaNodeCacheWays; ++w) {
        DeltaNodeSlotEntry& e = g_deltaNodeCache[base + w];
        if (e.slotAddr == slotAddr) {
            found = &e;
            break;
        }
        if (e.slotAddr == 0ULL && empty == nullptr) {
            empty = &e;
        }
        if (e.lastSeq < oldest->lastSeq) {
            oldest = &e;
        }
    }
    DeltaNodeSlotEntry* slot = found ? found : (empty ? empty : oldest);
    slot->slotAddr = slotAddr;
    slot->lastSeq  = ++g_deltaNodeSeq;

    if (isFirst != 0u || !found || slot->initialized == 0u || dt >= kSimPeriodSec) {
        slot->lastIn         = inVal;
        slot->windowStartIn  = inVal;
        slot->publishedDelta = (isFirst != 0u) ? 0.0f : rawDelta;
        slot->accumSec       = 0.0f;
        slot->flatFrames     = 0u;
        slot->initialized    = 1u;
        outDelta             = slot->publishedDelta;
    } else {
        const float frameStep = inVal - slot->lastIn;
        const bool changed    = std::fabs(frameStep) > kChangeEps;
        slot->accumSec += dt;

        if (changed && slot->flatFrames >= 1u) {
            // 30 Hz stepped input just advanced on a sim tick: publish exact 1-tick delta immediately.
            slot->publishedDelta = inVal - slot->windowStartIn;
            slot->windowStartIn  = inVal;
            slot->lastIn         = inVal;
            slot->accumSec       = 0.0f;
            slot->flatFrames     = 0u;
        } else if (!changed) {
            // Hold previous 30 Hz delta across idle sub-sim frames so ConditionGroup(Delta < 0)
            // never strobes to 0.0; clear to 0.0 once >1.25 sim ticks elapse with no input change.
            if (slot->flatFrames < 255u) {
                ++slot->flatFrames;
            }
            if (slot->accumSec >= kHoldTimeoutSec) {
                slot->publishedDelta = 0.0f;
                slot->windowStartIn  = inVal;
                slot->accumSec       = 0.0f;
            }
        } else {
            // Continuous render-rate input: accumulate a full 30 Hz window delta.
            slot->lastIn = inVal;
            if (slot->accumSec >= kSimPeriodSec) {
                slot->publishedDelta = inVal - slot->windowStartIn;
                slot->windowStartIn  = inVal;
                slot->accumSec       = (std::min)(slot->accumSec - kSimPeriodSec, kSimPeriodSec);
            } else if (std::fabs(slot->publishedDelta) <= kChangeEps) {
                slot->publishedDelta = inVal - slot->windowStartIn;
            }
        }
        outDelta = slot->publishedDelta;
    }
    ReleaseSRWLockExclusive(&g_deltaNodeLock);

    if (std::isfinite(outDelta)) {
        ctx.xmm2.f32[0] = outDelta;
    }
}

void InstallWallTrackerLerpDtFix() {
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrWallTrackerOrientLerpHook, kAddrWallTrackerChunk2, kAddrWallTrackerChunk2End, "GinsuAudioFix", true) ||
        !ru::hooks::VerifyFunctionPdataContaining(kAddrWallTrackerLevelDelayLerpHook, kAddrWallTrackerChunk2, kAddrWallTrackerChunk2End, "GinsuAudioFix", true) ||
        !tx.AddMidVerified(g_wallTrackerOrientLerpHook,
                           kAddrWallTrackerOrientLerpHook,
                           kExpectedWallTrackerOrientLerpBytes,
                           sizeof(kExpectedWallTrackerOrientLerpBytes),
                           &OnWallTrackerOrientLerp,
                           "WallTrackerNode::OrientationLerp") ||
        !tx.AddMidVerified(g_wallTrackerLevelDelayLerpHook,
                           kAddrWallTrackerLevelDelayLerpHook,
                           kExpectedWallTrackerLevelDelayLerpBytes,
                           sizeof(kExpectedWallTrackerLevelDelayLerpBytes),
                           &OnWallTrackerLevelDelayLerp,
                           "WallTrackerNode::MainLevelDelayLerp")) {
        log::Warn("GinsuAudioFix: WallTrackerNode::update verification/hook failed; skipping lerp dt scaling.");
        return;
    }
    tx.Commit();

    log::Info("GinsuAudioFix: WallTrackerNode per-frame lerps scaled for high-FPS AudioGraph delta time.");
}

void InstallRaceAudioGraphDtFixes() {
    bool dynamicsOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrDynamicsGainLerpHook, kAddrDynamicsGainBegin, kAddrDynamicsGainEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_dynamicsGainLerpHook,
                              kAddrDynamicsGainLerpHook,
                              kExpectedDynamicsGainLerpBytes,
                              sizeof(kExpectedDynamicsGainLerpBytes),
                              &OnDynamicsGainLerp,
                              "DynamicsGainNode::Lerp")) {
            tx.Commit();
            dynamicsOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: DynamicsGainNode::update verification/hook failed; skipping.");
        }
    }

    bool autoNormOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrAutoNormBipolarDecayHook, kAddrAutoNormBegin, kAddrAutoNormEnd, "GinsuAudioFix", true) &&
            ru::hooks::VerifyFunctionPdataContaining(kAddrAutoNormMinWeightHook, kAddrAutoNormBegin, kAddrAutoNormEnd, "GinsuAudioFix", true) &&
            ru::hooks::VerifyFunctionPdataContaining(kAddrAutoNormMaxWeightHook, kAddrAutoNormBegin, kAddrAutoNormEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_autoNormBipolarDecayHook,
                              kAddrAutoNormBipolarDecayHook,
                              kExpectedAutoNormBipolarDecayBytes,
                              sizeof(kExpectedAutoNormBipolarDecayBytes),
                              &OnAutoNormBipolarDecay,
                              "ParameterAutoNormalizeNode::BipolarDecay") &&
            tx.AddMidVerified(g_autoNormMinWeightHook,
                              kAddrAutoNormMinWeightHook,
                              kExpectedAutoNormMinWeightBytes,
                              sizeof(kExpectedAutoNormMinWeightBytes),
                              &OnAutoNormMinWeight,
                              "ParameterAutoNormalizeNode::WeightMin") &&
            tx.AddMidVerified(g_autoNormMaxWeightHook,
                              kAddrAutoNormMaxWeightHook,
                              kExpectedAutoNormMaxWeightBytes,
                              sizeof(kExpectedAutoNormMaxWeightBytes),
                              &OnAutoNormMaxWeight,
                              "ParameterAutoNormalizeNode::WeightMax")) {
            tx.Commit();
            autoNormOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: ParameterAutoNormalizeNode::update verification/hook failed; skipping.");
        }
    }

    bool spikeFilterOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrSpikeFilterWeightHook, kAddrSpikeFilterBegin, kAddrSpikeFilterEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_spikeFilterWeightHook,
                              kAddrSpikeFilterWeightHook,
                              kExpectedSpikeFilterWeightBytes,
                              sizeof(kExpectedSpikeFilterWeightBytes),
                              &OnSpikeFilterWeightAndMaxDelta,
                              "ParameterSpikeFilterNode::WeightAndMaxDelta")) {
            tx.Commit();
            spikeFilterOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: ParameterSpikeFilterNode::update verification/hook failed; skipping.");
        }
    }

    bool paramFilterLpOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrParamFilterLpHook, kAddrParamFilterLpBegin, kAddrParamFilterLpEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_paramFilterLpRateHook,
                              kAddrParamFilterLpHook,
                              kExpectedParamFilterLpBytes,
                              sizeof(kExpectedParamFilterLpBytes),
                              &OnParamFilterLpSampleRate,
                              "ParameterFilterLpNode::SampleRateCap")) {
            tx.Commit();
            paramFilterLpOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: ParameterFilterLpNode::update verification/hook failed; skipping.");
        }
    }

    bool lfoNodeOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrLfoNodeHook, kAddrLfoNodeBegin, kAddrLfoNodeEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_lfoNodeRateHook,
                              kAddrLfoNodeHook,
                              kExpectedLfoNodeBytes,
                              sizeof(kExpectedLfoNodeBytes),
                              &OnLfoNodeSampleRate,
                              "LfoNode::SampleRateCap")) {
            tx.Commit();
            lfoNodeOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: LfoNode::update verification/hook failed; skipping.");
        }
    }

    bool eventDelayOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrEventDelayShiftHook, kAddrEventDelayChunkBegin, kAddrEventDelayChunkEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_eventDelayShiftHook,
                              kAddrEventDelayShiftHook,
                              kExpectedEventDelayShiftBytes,
                              sizeof(kExpectedEventDelayShiftBytes),
                              &OnEventDelayShiftRegister,
                              "EventDelayNode::ShiftRegister30Hz")) {
            tx.Commit();
            eventDelayOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: EventDelayNode::update verification/hook failed; skipping.");
        }
    }

    bool deltaNodeOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrDeltaNodeWriteHook, kAddrDeltaNodeChunkBegin, kAddrDeltaNodeChunkEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_deltaNodeWriteHook,
                              kAddrDeltaNodeWriteHook,
                              kExpectedDeltaNodeWriteBytes,
                              sizeof(kExpectedDeltaNodeWriteBytes),
                              &OnDeltaNodeWriteOutput,
                              "DeltaNode::Hold30Hz")) {
            tx.Commit();
            deltaNodeOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: DeltaNode::update verification/hook failed; skipping.");
        }
    }

    bool dopplerOk = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (ru::hooks::VerifyFunctionPdataContaining(kAddrSoundDopplerSmoothHook, kAddrSoundDopplerChunkBegin, kAddrSoundDopplerChunkEnd, "GinsuAudioFix", true) &&
            tx.AddMidVerified(g_dopplerSmoothHook,
                              kAddrSoundDopplerSmoothHook,
                              kExpectedSoundDopplerSmoothBytes,
                              sizeof(kExpectedSoundDopplerSmoothBytes),
                              &OnSoundDopplerSmoothFactor,
                              "Sound::updateDopplerSmooth")) {
            tx.Commit();
            dopplerOk = true;
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: Sound::updateDoppler verification/hook failed; skipping.");
        }
    }

    log::Info("GinsuAudioFix: Race AudioGraph dt scaling (dynamics=%d autoNorm=%d spikeFilter=%d paramLp=%d lfo=%d eventDelay=%d deltaNode=%d doppler=%d).",
              dynamicsOk ? 1 : 0, autoNormOk ? 1 : 0, spikeFilterOk ? 1 : 0,
              paramFilterLpOk ? 1 : 0, lfoNodeOk ? 1 : 0, eventDelayOk ? 1 : 0,
              deltaNodeOk ? 1 : 0, dopplerOk ? 1 : 0);
}

void OnSamplerNodeWritePosition(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!IsPlausibleUserAddr(ctx.rdi) || !IsPlausibleUserAddr(ctx.rsi) || !IsPlausibleUserAddr(ctx.rsp)) {
        return;
    }

    const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
    uint8_t isPlayingMain = 0;
    uint8_t isPlayingFade = 0;
    float dt = 0.0f;
    if (!seh::SafeReadU8(origRsp + kOffSamplerStackPlayingMain, isPlayingMain) ||
        !seh::SafeReadU8(origRsp + kOffSamplerStackPlayingFade, isPlayingFade) ||
        !seh::SafeReadF32(ctx.rsi + kOffAudioGraphContextDt, dt)) {
        return;
    }

    const double rawPos = ctx.xmm7.f64[0];
    const size_t setIdx = ((ctx.rdi >> 6) ^ (ctx.rdi >> 14)) & (kSamplerCacheSets - 1u);
    const size_t base   = setIdx * kSamplerCacheWays;
    const uint64_t setBit = 1ULL << setIdx;
    const bool isPlaying = (isPlayingMain != 0 || isPlayingFade != 0);
    const bool validStep = (dt > 0.0f && dt < 0.25f) && !engine::IsSimulationPaused();

    if ((!isPlaying || !std::isfinite(rawPos)) &&
        (g_samplerActiveSetMask.load(std::memory_order_acquire) & setBit) == 0ULL) {
        return;
    }

    AcquireSRWLockExclusive(&g_samplerPosLock);
    SamplerPosCacheEntry* found = nullptr;
    SamplerPosCacheEntry* emptySlot = nullptr;
    SamplerPosCacheEntry* oldestSlot = &g_samplerPosCache[base];
    for (size_t w = 0; w < kSamplerCacheWays; ++w) {
        SamplerPosCacheEntry& e = g_samplerPosCache[base + w];
        if (e.instancePtr == ctx.rdi) {
            found = &e;
            break;
        }
        if (e.instancePtr == 0 && emptySlot == nullptr) {
            emptySlot = &e;
        }
        if (e.lastSeq < oldestSlot->lastSeq) {
            oldestSlot = &e;
        }
    }

    if (!isPlaying || !std::isfinite(rawPos)) {
        if (found != nullptr) {
            found->instancePtr = 0;
            bool anyActiveInSet = false;
            for (size_t w = 0; w < kSamplerCacheWays; ++w) {
                if (g_samplerPosCache[base + w].instancePtr != 0ULL) {
                    anyActiveInSet = true;
                    break;
                }
            }
            if (!anyActiveInSet) {
                g_samplerActiveSetMask.fetch_and(~setBit, std::memory_order_release);
            }
        }
        ReleaseSRWLockExclusive(&g_samplerPosLock);
        return;
    }

    if (!validStep) {
        // SP Pause (dt == 0) or frame hitch (dt >= 0.25 s) while still playing:
        // preserve continuity state without adding synthetic lead, and hold monotonic
        // published position so resume does not snap backward into PassbyPatch.
        if (found != nullptr) {
            found->lastSeq = ++g_samplerPosSeq;
            if (rawPos < found->lastRawPos - 0.001) {
                found->lastRawPos    = rawPos;
                found->lastPublished = rawPos;
                found->subTickAccum  = 0.0;
            } else {
                if (rawPos > found->lastRawPos + 1e-6) {
                    found->lastRawPos   = rawPos;
                    found->subTickAccum = 0.0;
                }
                const double published = (std::max)(rawPos, found->lastPublished);
                found->lastPublished   = published;
                ctx.xmm7.f64[0]        = published;
            }
        }
        ReleaseSRWLockExclusive(&g_samplerPosLock);
        return;
    }

    if (found == nullptr) {
        SamplerPosCacheEntry* dst = (emptySlot != nullptr) ? emptySlot : oldestSlot;
        dst->instancePtr   = ctx.rdi;
        dst->lastSeq       = ++g_samplerPosSeq;
        dst->lastRawPos    = rawPos;
        dst->lastPublished = rawPos;
        dst->subTickAccum  = 0.0;
        g_samplerActiveSetMask.fetch_or(setBit, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_samplerPosLock);
        return;
    }

    found->lastSeq = ++g_samplerPosSeq;
    if (rawPos < found->lastRawPos - 0.001) {
        // Loop wrap or sample restart: reset continuity state cleanly.
        found->lastRawPos    = rawPos;
        found->lastPublished = rawPos;
        found->subTickAccum  = 0.0;
        ReleaseSRWLockExclusive(&g_samplerPosLock);
        return;
    }

    constexpr double kMinForwardStep      = 0.00025; // >2.5x PassbyPatch ConditionGroup threshold (0.0001)
    constexpr double kMaxExtrapolationSec = 0.020;   // <=2 DAC mix ticks; freezes cleanly if a voice stalls
    if (rawPos > found->lastRawPos + 1e-6) {
        found->lastRawPos   = rawPos;
        found->subTickAccum = 0.0;
        const double maxAllowed = rawPos + kMaxExtrapolationSec;
        double published = rawPos;
        if (published <= found->lastPublished + kMinForwardStep &&
            found->lastPublished + kMinForwardStep <= maxAllowed) {
            published = found->lastPublished + kMinForwardStep;
        }
        found->lastPublished = published;
        ctx.xmm7.f64[0] = published;
    } else {
        found->subTickAccum = (std::min)(found->subTickAccum + static_cast<double>(dt), kMaxExtrapolationSec);
        const double maxAllowed = rawPos + kMaxExtrapolationSec;
        double published = (std::min)(rawPos + found->subTickAccum, maxAllowed);
        if (published <= found->lastPublished + kMinForwardStep &&
            found->lastPublished + kMinForwardStep <= maxAllowed) {
            published = found->lastPublished + kMinForwardStep;
        }
        found->lastPublished = published;
        ctx.xmm7.f64[0] = published;
    }
    ReleaseSRWLockExclusive(&g_samplerPosLock);
}

void InstallSamplerNodePositionFix() {
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrSamplerPosHook, kAddrSamplerPosChunkBegin, kAddrSamplerPosChunkEnd, "GinsuAudioFix", true) ||
        !tx.AddMidVerified(g_samplerPosHook,
                           kAddrSamplerPosHook,
                           kExpectedSamplerPosBytes,
                           sizeof(kExpectedSamplerPosBytes),
                           &OnSamplerNodeWritePosition,
                           "SamplerNode::PositionContinuity")) {
        tx.Rollback();
        log::Warn("GinsuAudioFix: SamplerNode::update Position continuity verification/hook failed; skipping.");
        return;
    }
    tx.Commit();
    log::Info("GinsuAudioFix: SamplerNode Position sub-10ms continuity fix installed for >100 FPS passby stability.");
}

void OnGinsuComputeSlewSamples(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    // SharedRaceVehicleAudio feeds 30 Hz NormalisedRPM (not HUD InterpolatedRpm) into GinsuPlayer.
    // Shrinking slewSec to render frame delta collapses totalSlewSamples below one 10 ms (480-sample)
    // DAC mix block above 100 FPS, causing OnGinsuClampSlewRemaining to zero mfSlewSamplesRemaining
    // and hard-step pitch at 30 Hz during fast rev sweeps such as ignition. Keep slewSec matched to
    // the 30 Hz RPM update interval (33.33 ms) so pitch slews smoothly across all 3-4 mix blocks.
    constexpr float kRpmCadenceSlewSec = 1.0f / 30.0f;
    const float sampleRate = ctx.xmm3.f32[0];
    ctx.xmm3.f32[0] = sampleRate * (kRpmCadenceSlewSec * 1000.0f);

    const float totalSlewSamples = sampleRate * kRpmCadenceSlewSec;
    if (std::isfinite(totalSlewSamples) && totalSlewSamples > 0.0f && IsPlausibleUserAddr(ctx.rbx)) {
        auto* ginsuPlayer = reinterpret_cast<GinsuPlayer*>(ctx.rbx);
        if (ginsuPlayer->mfSlewSamplesRemaining > totalSlewSamples) {
            ginsuPlayer->mfSlewSamplesRemaining = totalSlewSamples;
        }
    }
}

void ClearVehEffectDedupForComp(uintptr_t comp) noexcept {
    AcquireSRWLockExclusive(&g_vehEffectDedupLock);
    for (VehEffectDedupEntry& slot : g_vehEffectDedupSlots) {
        if (slot.comp == comp) {
            slot = VehEffectDedupEntry{};
        }
    }
    ReleaseSRWLockExclusive(&g_vehEffectDedupLock);
}

template <uint16_t VecOff>
void OnVehicleEffectPush(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const uintptr_t comp   = ctx.rbx;
    const uintptr_t entity = ctx.rdi;
    const float     val    = ctx.xmm1.f32[0];
    if (!IsPlausibleUserAddr(comp) || !IsPlausibleUserAddr(entity) || !std::isfinite(val)) {
        return;
    }

    uintptr_t vecBegin = 0ULL;
    uintptr_t vecEnd   = 0ULL;
    if (!ru::seh::SafeReadPtr(comp + VecOff, vecBegin) ||
        !ru::seh::SafeReadPtr(comp + VecOff + 8ULL, vecEnd)) {
        return;
    }

    size_t vecCount = 0u;
    if (vecBegin != 0ULL && vecEnd >= vecBegin) {
        const size_t byteLen = static_cast<size_t>(vecEnd - vecBegin);
        if ((byteLen % sizeof(float)) == 0u && (byteLen / sizeof(float)) <= 1024u) {
            vecCount = byteLen / sizeof(float);
        }
    }

    AcquireSRWLockExclusive(&g_vehEffectDedupLock);
    VehEffectDedupEntry* matchSlot  = nullptr;
    VehEffectDedupEntry* emptySlot  = nullptr;
    VehEffectDedupEntry* oldestSlot = &g_vehEffectDedupSlots[0];
    for (VehEffectDedupEntry& slot : g_vehEffectDedupSlots) {
        if (slot.comp == comp && slot.entity == entity && slot.vecOff == VecOff) {
            matchSlot = &slot;
            break;
        }
        if (slot.comp == 0ULL && emptySlot == nullptr) {
            emptySlot = &slot;
        }
        if (slot.lastSeq < oldestSlot->lastSeq) {
            oldestSlot = &slot;
        }
    }

    if (matchSlot != nullptr &&
        static_cast<size_t>(matchSlot->vecIdx) < vecCount &&
        IsPlausibleUserAddr(vecBegin)) {
        const uintptr_t elemAddr = vecBegin + static_cast<uintptr_t>(matchSlot->vecIdx) * sizeof(float);
        matchSlot->lastSeq = ++g_vehEffectDedupSeq;
        ReleaseSRWLockExclusive(&g_vehEffectDedupLock);
        (void)ru::seh::WriteFieldSafeNoProtect<float>(elemAddr, val);
        ctx.rip = kAddrVehEffectEpilogue;
        return;
    }

    if (vecCount <= 0xFFFFu) {
        VehEffectDedupEntry* dst = (matchSlot != nullptr) ? matchSlot : ((emptySlot != nullptr) ? emptySlot : oldestSlot);
        dst->comp    = comp;
        dst->entity  = entity;
        dst->vecOff  = VecOff;
        dst->vecIdx  = static_cast<uint16_t>(vecCount);
        dst->lastSeq = ++g_vehEffectDedupSeq;
    }
    ReleaseSRWLockExclusive(&g_vehEffectDedupLock);
}

void __fastcall Hook_VehAutoClear(void* self) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (*g_vehAutoClearHook) {
        g_vehAutoClearHook->call<void>(self);
    }
    if (self != nullptr) {
        ClearVehEffectDedupForComp(reinterpret_cast<uintptr_t>(self));
    }
}

void* __fastcall Hook_VehAutoDtor(void* self, uint32_t flags) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (self != nullptr) {
        ClearVehEffectDedupForComp(reinterpret_cast<uintptr_t>(self));
    }
    return *g_vehAutoDtorHook ? g_vehAutoDtorHook->call<void*>(self, flags) : self;
}

void InstallVehicleEffectDedupFix() {
    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrVehEffectPush0, kAddrVehEffectChunkBegin, kAddrVehEffectChunkEnd, "GinsuAudioFix::VehEffectPush0", true) ||
        !ru::hooks::VerifyFunctionPdataContaining(kAddrVehEffectPush1, kAddrVehEffectChunkBegin, kAddrVehEffectChunkEnd, "GinsuAudioFix::VehEffectPush1", true) ||
        !ru::hooks::VerifyFunctionPdataContaining(kAddrVehEffectPush2, kAddrVehEffectChunkBegin, kAddrVehEffectChunkEnd, "GinsuAudioFix::VehEffectPush2", true) ||
        !ru::hooks::VerifyFunctionPdataContaining(kAddrVehEffectPush3, kAddrVehEffectChunkBegin, kAddrVehEffectChunkEnd, "GinsuAudioFix::VehEffectPush3", true)) {
        log::Warn("GinsuAudioFix: VehicleEffectEntity::onPropertyChanged .pdata mismatch; skipping effect dedup.");
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMidVerified(g_vehEffectPush0Hook, kAddrVehEffectPush0, kExpectedVehEffectPush0, sizeof(kExpectedVehEffectPush0), &OnVehicleEffectPush<0x180u>, "VehicleEffectEntity::push0") ||
        !tx.AddMidVerified(g_vehEffectPush1Hook, kAddrVehEffectPush1, kExpectedVehEffectPush1, sizeof(kExpectedVehEffectPush1), &OnVehicleEffectPush<0x1A0u>, "VehicleEffectEntity::push1(RPM)") ||
        !tx.AddMidVerified(g_vehEffectPush2Hook, kAddrVehEffectPush2, kExpectedVehEffectPush2, sizeof(kExpectedVehEffectPush2), &OnVehicleEffectPush<0x1C0u>, "VehicleEffectEntity::push2(Load)") ||
        !tx.AddMidVerified(g_vehEffectPush3Hook, kAddrVehEffectPush3, kExpectedVehEffectPush3, sizeof(kExpectedVehEffectPush3), &OnVehicleEffectPush<0x1E0u>, "VehicleEffectEntity::push3(ForceLoad)") ||
        !tx.AddInlineVerified(g_vehAutoClearHook, kAddrVehAutoClear, kAddrVehAutoClearEnd, kExpectedVehAutoClear, sizeof(kExpectedVehAutoClear), reinterpret_cast<void*>(&Hook_VehAutoClear), "ClientRaceVehicleAutomationComponent::vfunc_44", true) ||
        !tx.AddInlineVerified(g_vehAutoDtorHook, kAddrVehAutoDtor, kAddrVehAutoDtorEnd, kExpectedVehAutoDtor, sizeof(kExpectedVehAutoDtor), reinterpret_cast<void*>(&Hook_VehAutoDtor), "ClientRaceVehicleAutomationComponent::dtor", true)) {
        tx.Rollback();
        log::Warn("GinsuAudioFix: VehicleEffectEntity dedup hook verification failed; rolled back.");
        return;
    }
    tx.Commit();
    log::Info("GinsuAudioFix: VehicleEffectEntity PostFrame->PostSim deduplication installed (fixes high-FPS ignition/shift RPM stacking).");
}

void OnGinsuClampSlewRemaining(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!IsPlausibleUserAddr(ctx.rbx)) {
        return;
    }
    const auto* ginsuPlayer = reinterpret_cast<const GinsuPlayer*>(ctx.rbx);

    float slewSamplesRemaining = ctx.xmm3.f32[0] - static_cast<float>(ginsuPlayer->mOutputSamplesRequested);
    if (slewSamplesRemaining < 0.0f) {
        slewSamplesRemaining = 0.0f;
    }
    ctx.xmm1.f32[0] = slewSamplesRemaining;
}

void OnGinsuClampSamplesR8(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const int32_t samples = static_cast<int32_t>(ctx.r8);
    const int32_t clamped = fb::clamp(samples, 0, static_cast<int32_t>(kMaxSafeGinsuSamples));
    ctx.r8 = static_cast<uintptr_t>(clamped);
}

void OnGinsuClampSamplesRcx(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const int32_t samples = static_cast<int32_t>(ctx.rcx);
    const int32_t clamped = fb::clamp(samples, 0, static_cast<int32_t>(kMaxSafeGinsuSamples));
    ctx.rcx = static_cast<uintptr_t>(clamped);
}

struct UiWavePrimeList {
    uintptr_t waves[128]{};
    uint32_t  waveCount = 0;

    void AddUnique(uintptr_t waveAddr) noexcept {
        if (!IsPlausibleUserAddr(waveAddr)) {
            return;
        }
        for (uint32_t i = 0; i < waveCount; ++i) {
            if (waves[i] == waveAddr) {
                return;
            }
        }
        if (waveCount < 128u) {
            waves[waveCount++] = waveAddr;
        }
    }
};

void CollectUiPlaybackWavesSeh(uintptr_t bpAddr, UiWavePrimeList& outList) noexcept {
    if (!IsPlausibleUserAddr(bpAddr)) {
        return;
    }
    __try {
        const uintptr_t objectsArr = *reinterpret_cast<const uintptr_t*>(bpAddr + kOffPrefabBlueprintObjects);
        if (!IsPlausibleUserAddr(objectsArr)) {
            return;
        }
        const int32_t objCount = *reinterpret_cast<const int32_t*>(objectsArr - sizeof(int32_t));
        if (objCount <= 0 || objCount > 512) {
            return;
        }
        const auto* objects = reinterpret_cast<const uintptr_t*>(objectsArr);
        for (int32_t i = 0; i < objCount; ++i) {
            const uintptr_t obj = objects[i];
            if (!IsPlausibleUserAddr(obj)) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(obj) != kVtableSoundEntityData) {
                continue;
            }
            const uintptr_t soundAsset = *reinterpret_cast<const uintptr_t*>(obj + kOffSoundEntitySound);
            if (!IsPlausibleUserAddr(soundAsset)) {
                continue;
            }
            const uintptr_t soundVft = *reinterpret_cast<const uintptr_t*>(soundAsset);
            if (soundVft == kVtableSoundWaveAsset) {
                outList.AddUnique(soundAsset);
                continue;
            }
            if (soundVft != kVtableSoundPatchConfigAsset) {
                continue;
            }
            const uintptr_t paramCfgsArr =
                *reinterpret_cast<const uintptr_t*>(soundAsset + kOffSoundPatchCfgParamConfigs);
            if (!IsPlausibleUserAddr(paramCfgsArr)) {
                continue;
            }
            const int32_t cfgCount = *reinterpret_cast<const int32_t*>(paramCfgsArr - sizeof(int32_t));
            if (cfgCount <= 0 || cfgCount > 64) {
                continue;
            }
            const auto* cfgs = reinterpret_cast<const uintptr_t*>(paramCfgsArr);
            for (int32_t j = 0; j < cfgCount; ++j) {
                const uintptr_t cfg = cfgs[j];
                if (!IsPlausibleUserAddr(cfg) ||
                    *reinterpret_cast<const uintptr_t*>(cfg) != kVtableAudioGraphAssetParamCfg) {
                    continue;
                }
                const uintptr_t wave = *reinterpret_cast<const uintptr_t*>(cfg + kOffAudioGraphAssetParamAsset);
                if (IsPlausibleUserAddr(wave) &&
                    *reinterpret_cast<const uintptr_t*>(wave) == kVtableSoundWaveAsset) {
                    outList.AddUnique(wave);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void PrimeWaveChunksSeh(
    void* soundDataMgr,
    uintptr_t waveAddr,
    uint32_t& ioPrimedChunks,
    uint32_t& ioSkippedChunks,
    bool& outPrimedWave) noexcept {
    outPrimedWave = false;
    if (!soundDataMgr || !IsPlausibleUserAddr(waveAddr)) {
        return;
    }
    auto primeChunk = reinterpret_cast<FnSoundDataMgrPrimeChunk>(kAddrSoundDataMgrPrimeChunk);
    __try {
        if (*reinterpret_cast<const uintptr_t*>(waveAddr) != kVtableSoundWaveAsset) {
            return;
        }
        const uintptr_t chunksArr = *reinterpret_cast<const uintptr_t*>(waveAddr + kOffSoundDataAssetChunks);
        if (!IsPlausibleUserAddr(chunksArr)) {
            return;
        }
        const int32_t chunkCount = *reinterpret_cast<const int32_t*>(chunksArr - sizeof(int32_t));
        if (chunkCount <= 0 || chunkCount > 16) {
            return;
        }
        for (int32_t c = 0; c < chunkCount; ++c) {
            const uintptr_t chunkPtr = chunksArr + static_cast<size_t>(c) * kSoundDataChunkStride;
            const uint32_t chunkSize = *reinterpret_cast<const uint32_t*>(chunkPtr + kOffSoundDataChunkSize);
            if (chunkSize == 0u || chunkSize > (16u * 1024u * 1024u)) {
                continue;
            }
            const uint8_t accepted = primeChunk(
                soundDataMgr,
                reinterpret_cast<const void*>(waveAddr),
                reinterpret_cast<const void*>(chunkPtr),
                chunkSize,
                static_cast<int32_t>(kUiWavePrimePriority),
                1,
                0,
                0);
            if (accepted != 0u) {
                ++ioPrimedChunks;
                outPrimedWave = true;
            } else {
                ++ioSkippedChunks;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void CollectMountedUiWavesSeh(uintptr_t soundDataMgrAddr, UiWavePrimeList& outList) noexcept {
    if (!IsPlausibleUserAddr(soundDataMgrAddr)) {
        return;
    }
    __try {
        const uintptr_t bucketsArr =
            *reinterpret_cast<const uintptr_t*>(soundDataMgrAddr + kOffSoundDataMgrAssetBuckets);
        const uint32_t bucketCount =
            *reinterpret_cast<const uint32_t*>(soundDataMgrAddr + kOffSoundDataMgrAssetBucketCnt);
        if (!IsPlausibleUserAddr(bucketsArr) || bucketCount == 0u || bucketCount > 4096u) {
            return;
        }
        const auto* buckets = reinterpret_cast<const uintptr_t*>(bucketsArr);
        for (uint32_t bi = 0; bi < bucketCount; ++bi) {
            uintptr_t node = buckets[bi];
            for (uint32_t guard = 0; IsPlausibleUserAddr(node) && guard < 64u; ++guard) {
                const uintptr_t wave = *reinterpret_cast<const uintptr_t*>(node + kOffSoundDataMgrAssetNodeWave);
                if (IsPlausibleUserAddr(wave) &&
                    *reinterpret_cast<const uintptr_t*>(wave) == kVtableSoundWaveAsset) {
                    const uintptr_t nameAddr = *reinterpret_cast<const uintptr_t*>(wave + kOffAssetName);
                    if (IsPlausibleUserAddr(nameAddr)) {
                        const auto* namePtr = reinterpret_cast<const char*>(nameAddr);
                        if (_strnicmp(namePtr, "Audio/UI/", 9) == 0) {
                            outList.AddUnique(wave);
                        }
                    }
                }
                node = *reinterpret_cast<const uintptr_t*>(node + kOffSoundDataMgrAssetNodeNext);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool ReadSoundDataMgrIdleForPrimeSeh(uintptr_t soundDataMgrAddr) noexcept {
    if (!IsPlausibleUserAddr(soundDataMgrAddr)) {
        return false;
    }
    __try {
        const uint32_t sdmSuppress =
            *reinterpret_cast<const uint32_t*>(soundDataMgrAddr + kOffSoundDataMgrSuppressCnt);
        const uint32_t rmSuppress = *reinterpret_cast<const uint32_t*>(kGlobalResourceMgrSuppressPtr);
        return (sdmSuppress == 0u) && (rmSuppress == 0u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnSoundDataMgrPostUpdate(SafetyHookContext& ctx) {
    if (!g_pendingUiWavePrime.load(std::memory_order_relaxed)) {
        return;
    }
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    if (!g_audioPatched.load(std::memory_order_acquire) ||
        !g_primeChunkVerified.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t soundDataMgrAddr = ctx.rsi;
    if (!IsPlausibleUserAddr(soundDataMgrAddr) || !ReadSoundDataMgrIdleForPrimeSeh(soundDataMgrAddr)) {
        return;
    }
    if (!g_pendingUiWavePrime.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    UiWavePrimeList waveList{};
    CollectMountedUiWavesSeh(soundDataMgrAddr, waveList);
    if (waveList.waveCount == 0u) {
        return;
    }

    uint32_t primedChunks  = 0;
    uint32_t skippedChunks = 0;
    uint32_t primedWaves   = 0;
    for (uint32_t i = 0; i < waveList.waveCount; ++i) {
        bool waveOk = false;
        PrimeWaveChunksSeh(
            reinterpret_cast<void*>(soundDataMgrAddr),
            waveList.waves[i],
            primedChunks,
            skippedChunks,
            waveOk);
        if (waveOk) {
            ++primedWaves;
        }
    }

    if (primedChunks > 0u) {
        static std::atomic<bool> loggedDeferredPrime{false};
        auto emitPrime = !loggedDeferredPrime.exchange(true, std::memory_order_acq_rel) ? &log::Info : &log::Debug;
        if (skippedChunks > 0u) {
            emitPrime(
                "GinsuAudioFix: deferred-primed %u UI SoundWave chunk(s) across %u wave(s) at Priority %u (skipped=%u).",
                primedChunks,
                primedWaves,
                kUiWavePrimePriority,
                skippedChunks);
        } else {
            emitPrime(
                "GinsuAudioFix: deferred-primed %u UI SoundWave chunk(s) across %u wave(s) at Priority %u.",
                primedChunks,
                primedWaves,
                kUiWavePrimePriority);
        }
    }
}

void OnPreInstantiateUiAudioBlueprint(void* dataBusPtr, const char* rawAssetName) {
    if (!dataBusPtr || !rawAssetName ||
        !g_audioPatched.load(std::memory_order_acquire) ||
        !g_primeChunkVerified.load(std::memory_order_acquire)) {
        return;
    }
    if (_stricmp(rawAssetName, "Audio/UI/UI_Playback") != 0) {
        return;
    }

    uintptr_t soundDataMgrAddr = 0;
    if (!seh::SafeReadPtr(kGlobalSoundDataManagerPtr, soundDataMgrAddr) ||
        !IsPlausibleUserAddr(soundDataMgrAddr)) {
        return;
    }

    UiWavePrimeList waveList{};
    CollectUiPlaybackWavesSeh(reinterpret_cast<uintptr_t>(dataBusPtr), waveList);
    if (waveList.waveCount == 0u) {
        return;
    }

    uint32_t primedChunks  = 0;
    uint32_t skippedChunks = 0;
    uint32_t primedWaves   = 0;
    for (uint32_t i = 0; i < waveList.waveCount; ++i) {
        bool waveOk = false;
        PrimeWaveChunksSeh(
            reinterpret_cast<void*>(soundDataMgrAddr),
            waveList.waves[i],
            primedChunks,
            skippedChunks,
            waveOk);
        if (waveOk) {
            ++primedWaves;
        }
    }

    if (skippedChunks > 0u) {
        g_pendingUiWavePrime.store(true, std::memory_order_release);
    }

    if (primedChunks > 0u) {
        static std::atomic<bool> loggedPrePrime{false};
        auto emitPrime = !loggedPrePrime.exchange(true, std::memory_order_acq_rel) ? &log::Info : &log::Debug;
        if (skippedChunks > 0u) {
            emitPrime(
                "GinsuAudioFix: pre-primed %u UI SoundWave chunk(s) across %u wave(s) from '%s' at Priority %u (skipped=%u).",
                primedChunks,
                primedWaves,
                rawAssetName,
                kUiWavePrimePriority,
                skippedChunks);
        } else {
            emitPrime(
                "GinsuAudioFix: pre-primed %u UI SoundWave chunk(s) across %u wave(s) from '%s' at Priority %u.",
                primedChunks,
                primedWaves,
                rawAssetName,
                kUiWavePrimePriority);
        }
    } else if (skippedChunks > 0u) {
        log::Debug(
            "GinsuAudioFix: skipped %u UI SoundWave chunk(s) from '%s' at Priority %u (bundle load barrier active; deferred post-update prime armed).",
            skippedChunks,
            rawAssetName,
            kUiWavePrimePriority);
    }
}

ru::NoDestruct<SafetyHookInline> g_audioCoreVoiceBudgetHook{};
static_assert(std::is_trivially_destructible_v<decltype(g_audioCoreVoiceBudgetHook)>);
SRWLOCK g_voiceBudgetLock = SRWLOCK_INIT;
int64_t g_voiceBudgetQpcFreq = 0;
int64_t g_voiceBudgetLastQpc = 0;
double  g_voiceBudgetAccumSec = 0.0;
void*   g_voiceBudgetLastSelf = nullptr;

void __fastcall Hooked_AudioCoreUpdateVoiceBudget(
    void* self,
    void* activeGraphsVec,
    uint32_t totalCpuLoad,
    int32_t culledCount) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);

    bool runNow = true;
    constexpr double kVanillaIntervalSec = 1.0 / 30.0;

    AcquireSRWLockExclusive(&g_voiceBudgetLock);
    if (g_voiceBudgetQpcFreq <= 0) {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            g_voiceBudgetQpcFreq = freq.QuadPart;
        }
    }
    if (g_voiceBudgetQpcFreq > 0) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (g_voiceBudgetLastQpc == 0 || g_voiceBudgetLastSelf != self) {
            g_voiceBudgetLastQpc  = now.QuadPart;
            g_voiceBudgetLastSelf = self;
            g_voiceBudgetAccumSec = 0.0;
            runNow = true;
        } else {
            const int64_t deltaTicks = now.QuadPart - g_voiceBudgetLastQpc;
            g_voiceBudgetLastQpc = now.QuadPart;
            if (deltaTicks > 0) {
                const double dtSec = std::clamp(
                    static_cast<double>(deltaTicks) / static_cast<double>(g_voiceBudgetQpcFreq),
                    0.0,
                    0.25);
                g_voiceBudgetAccumSec += dtSec;
            }
            if (g_voiceBudgetAccumSec >= kVanillaIntervalSec) {
                g_voiceBudgetAccumSec = std::min(g_voiceBudgetAccumSec - kVanillaIntervalSec, kVanillaIntervalSec);
                runNow = true;
            } else {
                runNow = false;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_voiceBudgetLock);

    if (runNow && *g_audioCoreVoiceBudgetHook) {
        g_audioCoreVoiceBudgetHook->call<void>(self, activeGraphsVec, totalCpuLoad, culledCount);
    }
}

void InstallVoiceBudgetCadenceFix() {
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (tx.AddInlineVerified(
            g_audioCoreVoiceBudgetHook,
            kAddrAudioCoreUpdateVoiceBudget,
            kAddrAudioCoreUpdateVoiceBudgetEnd,
            kSigAudioCoreUpdateVoiceBudget,
            sizeof(kSigAudioCoreUpdateVoiceBudget),
            reinterpret_cast<void*>(&Hooked_AudioCoreUpdateVoiceBudget),
            "AudioCoreManager::updateVoiceBudget",
            true)) {
        tx.Commit();
        log::Info("GinsuAudioFix: AudioCoreManager::updateVoiceBudget 30 Hz median window cadence fix installed.");
    } else {
        tx.Rollback();
        log::Warn("GinsuAudioFix: AudioCoreManager::updateVoiceBudget verification failed; skipping voice-budget cadence fix.");
    }
}

// ============================================================================
// Audio Shutdown Hang Fixes (MusicManager::~MusicManager & AudioCore::System::shutdown)
// ============================================================================
// - MusicManager::~MusicManager (.pdata 0x14105C750..0x14105C969) spins indefinitely at 0x14105C850
//   waiting on pending track-load requests ([rbp+0xC0]) even though ResourceManager::update no
//   longer pumps during shutdown. Cap wait to 3000 ms (polling every 100 ms) and resume cleanly at
//   0x14105C86A (which frees the remaining list nodes).
// - EA::Audio::Core::System::shutdown (.pdata 0x140FF39A0..0x140FF3C6A) spins indefinitely at
//   0x140FF3AE0 waiting for mix-thread m_state == 2 (e.g. if a USB/BT audio endpoint disconnects
//   at exit). When process shutdown ([0x141A7A134] != 0) exceeds 3000 ms, jump to epilogue
//   0x140FF3C57 (nulling g_audioCoreSystem and leaking internal mixer buffers to OS teardown
//   rather than freeing them under a stalled mix thread).
constexpr uintptr_t kGlobalAudioShutdownFlag        = 0x141A7A134ULL;
constexpr uintptr_t kAddrMusicManagerDtorStart      = 0x14105C750ULL;
constexpr uintptr_t kAddrMusicManagerDtorEnd        = 0x14105C969ULL;
constexpr uintptr_t kAddrMusicManagerWaitSite       = 0x14105C850ULL;
constexpr uintptr_t kAddrMusicManagerWaitCall       = 0x14105C855ULL;
constexpr uintptr_t kAddrMusicManagerWaitBreak      = 0x14105C86AULL;

constexpr uintptr_t kAddrAudioCoreShutdownStart     = 0x140FF39A0ULL;
constexpr uintptr_t kAddrAudioCoreShutdownEnd       = 0x140FF3C6AULL;
constexpr uintptr_t kAddrAudioCoreShutdownWaitSite  = 0x140FF3AE0ULL;
constexpr uintptr_t kAddrAudioCoreShutdownEpilogue  = 0x140FF3C57ULL;

constexpr ULONGLONG kAudioShutdownWaitTimeoutMs     = 3000ULL;

ru::NoDestruct<SafetyHookMid> g_musicManagerDtorWaitHook{};
ru::NoDestruct<SafetyHookMid> g_audioCoreShutdownWaitHook{};
SRWLOCK   g_audioShutdownWaitLock = SRWLOCK_INIT;
uintptr_t g_musicDtorWaitSelf     = 0ULL;
ULONGLONG g_musicDtorWaitStartMs  = 0ULL;
ULONGLONG g_musicDtorWaitLastMs   = 0ULL;
uintptr_t g_audioShutWaitSelf     = 0ULL;
ULONGLONG g_audioShutWaitStartMs  = 0ULL;
ULONGLONG g_audioShutWaitLastMs   = 0ULL;

void OnMusicManagerDtorWaitMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    const ULONGLONG nowMs = GetTickCount64();
    bool timedOut = false;

    AcquireSRWLockExclusive(&g_audioShutdownWaitLock);
    if (g_musicDtorWaitSelf != ctx.rbp ||
        g_musicDtorWaitStartMs == 0ULL ||
        (nowMs > g_musicDtorWaitLastMs && (nowMs - g_musicDtorWaitLastMs) > 5000ULL)) {
        g_musicDtorWaitSelf    = ctx.rbp;
        g_musicDtorWaitStartMs = nowMs;
    }
    g_musicDtorWaitLastMs = nowMs;
    if (nowMs >= g_musicDtorWaitStartMs &&
        (nowMs - g_musicDtorWaitStartMs) >= kAudioShutdownWaitTimeoutMs) {
        timedOut = true;
        g_musicDtorWaitSelf    = 0ULL;
        g_musicDtorWaitStartMs = 0ULL;
        g_musicDtorWaitLastMs  = 0ULL;
    }
    ReleaseSRWLockExclusive(&g_audioShutdownWaitLock);

    if (timedOut) {
        log::Warn("GinsuAudioFix: MusicManager::~MusicManager pending track-load wait exceeded %llu ms; breaking cleanly.",
                  static_cast<unsigned long long>(kAudioShutdownWaitTimeoutMs));
        ctx.rip = kAddrMusicManagerWaitBreak;
        return;
    }
    ctx.rcx = 100ULL;
    ctx.rip = kAddrMusicManagerWaitCall;
}

void OnAudioCoreShutdownWaitMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uint8_t shutdownFlag = 0u;
    if (!ru::seh::SafeReadU8(kGlobalAudioShutdownFlag, shutdownFlag) || shutdownFlag == 0u) {
        return;
    }
    const ULONGLONG nowMs = GetTickCount64();
    bool timedOut = false;

    AcquireSRWLockExclusive(&g_audioShutdownWaitLock);
    if (g_audioShutWaitSelf != ctx.rbx ||
        g_audioShutWaitStartMs == 0ULL ||
        (nowMs > g_audioShutWaitLastMs && (nowMs - g_audioShutWaitLastMs) > 5000ULL)) {
        g_audioShutWaitSelf    = ctx.rbx;
        g_audioShutWaitStartMs = nowMs;
    }
    g_audioShutWaitLastMs = nowMs;
    if (nowMs >= g_audioShutWaitStartMs &&
        (nowMs - g_audioShutWaitStartMs) >= kAudioShutdownWaitTimeoutMs) {
        timedOut = true;
        g_audioShutWaitSelf    = 0ULL;
        g_audioShutWaitStartMs = 0ULL;
        g_audioShutWaitLastMs  = 0ULL;
    }
    ReleaseSRWLockExclusive(&g_audioShutdownWaitLock);

    if (timedOut) {
        log::Warn("GinsuAudioFix: AudioCore::System::shutdown stalled waiting for mix thread after %llu ms; exiting cleanly.",
                  static_cast<unsigned long long>(kAudioShutdownWaitTimeoutMs));
        ctx.rip = kAddrAudioCoreShutdownEpilogue;
    }
}

void InstallAudioShutdownHangFixes() {
    static constexpr uint8_t kSigMusicWait[10] = {
        0xB9, 0xE8, 0x03, 0x00, 0x00, // mov ecx, 0x3e8
        0xE8, 0x96, 0x79, 0x0D, 0xFF, // call Sleep
    };
    static constexpr uint8_t kSigMusicBreak[7] = {
        0x4C, 0x8D, 0xB5, 0x40, 0x01, 0x00, 0x00, // lea r14, [rbp + 0x140]
    };
    static constexpr uint8_t kSigAudioShutWait[14] = {
        0x48, 0x8D, 0x4C, 0x24, 0x58,                   // lea rcx, [rsp + 0x58]
        0x48, 0xC7, 0x44, 0x24, 0x58, 0x01, 0x00, 0x00, 0x00, // mov qword ptr [rsp + 0x58], 1
    };
    static constexpr uint8_t kSigAudioShutEpilogue[11] = {
        0x48, 0xC7, 0x05, 0x5E, 0xE6, 0xDF, 0x00, 0x00, 0x00, 0x00, 0x00,
    };

    bool musicOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrMusicManagerWaitSite, kAddrMusicManagerDtorStart, kAddrMusicManagerDtorEnd, "MusicManager::~MusicManager", true) &&
        mem::IsMemoryReadable(kAddrMusicManagerWaitBreak, sizeof(kSigMusicBreak)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrMusicManagerWaitBreak), kSigMusicBreak, sizeof(kSigMusicBreak)) == 0) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (tx.AddMidVerified(
                g_musicManagerDtorWaitHook,
                kAddrMusicManagerWaitSite,
                kSigMusicWait,
                sizeof(kSigMusicWait),
                &OnMusicManagerDtorWaitMid,
                "MusicManager::~MusicManager bounded wait")) {
            tx.Commit();
            musicOk = true;
        }
    }

    bool audioCoreOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrAudioCoreShutdownWaitSite, kAddrAudioCoreShutdownStart, kAddrAudioCoreShutdownEnd, "AudioCore::System::shutdown", true) &&
        mem::IsMemoryReadable(kAddrAudioCoreShutdownEpilogue, sizeof(kSigAudioShutEpilogue)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrAudioCoreShutdownEpilogue), kSigAudioShutEpilogue, sizeof(kSigAudioShutEpilogue)) == 0) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (tx.AddMidVerified(
                g_audioCoreShutdownWaitHook,
                kAddrAudioCoreShutdownWaitSite,
                kSigAudioShutWait,
                sizeof(kSigAudioShutWait),
                &OnAudioCoreShutdownWaitMid,
                "AudioCore::System::shutdown bounded wait")) {
            tx.Commit();
            audioCoreOk = true;
        }
    }

    log::Info("GinsuAudioFix: shutdown hang guards installed (MusicManagerDtor=%d, AudioCoreShutdown=%d).",
              musicOk ? 1 : 0, audioCoreOk ? 1 : 0);
}

void OnWaveCacheLruMinMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uint8_t waveGen  = 0u;
    uint8_t evictGen = 0u;
    if (!ru::seh::SafeReadU8(ctx.r13 + 0x26ULL, waveGen) ||
        !ru::seh::SafeReadU8(ctx.rsi + 0x372ULL, evictGen)) {
        return;
    }

    // Vanilla initializes r12 = 0x000000FF (bit 16 == 0) before the wave scan and only reads r12b
    // at 0x14108D624. Bit 16 distinguishes "first candidate seen" from an unvisited initial 0xFF.
    const bool hasBest     = (ctx.r12 & 0x10000ULL) != 0ULL;
    const uint8_t bestGen  = static_cast<uint8_t>(ctx.r12 & 0xFFULL);
    const uint8_t distNew  = static_cast<uint8_t>(waveGen - evictGen);
    const uint8_t distBest = static_cast<uint8_t>(bestGen - evictGen);
    if (!hasBest || distNew < distBest) {
        ctx.r12 = 0x10000ULL | static_cast<uint64_t>(waveGen);
    }

    ctx.rdx = static_cast<uint64_t>(waveGen);
    ctx.rip = kAddrWaveCacheLruMinResume;
}

void OnWaveCacheBudgetMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeHookCalls);
    uint32_t budget = 0u;
    uint32_t used   = 0u;
    if (!ru::seh::SafeReadU32(ctx.rsi + 0x350ULL, budget) ||
        !ru::seh::SafeReadU32(ctx.rsi + 0x358ULL, used) ||
        used < budget) {
        return;
    }

    // Saturate (budget - used) to 0 instead of letting unsigned subtraction underflow to 0xFFFFxxxx.
    ctx.rip = (static_cast<uint32_t>(ctx.rdi) > 0u) ? kAddrWaveCacheBudgetEvict : kAddrWaveCacheBudgetNoEvict;
}

void InstallSoundDataWaveCacheLruFixes() {
    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrWaveCacheLruMinSite,
            kAddrSoundDataMgrUpdateBegin,
            kAddrSoundDataMgrUpdateEnd,
            "SoundDataManager::update",
            true)) {
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (tx.AddMidVerified(
            g_waveCacheLruMinHook,
            kAddrWaveCacheLruMinSite,
            kExpectedWaveCacheLruMin,
            sizeof(kExpectedWaveCacheLruMin),
            &OnWaveCacheLruMinMid,
            "SoundDataManager::waveCacheLruMin") &&
        tx.AddMidVerified(
            g_waveCacheBudgetHook,
            kAddrWaveCacheBudgetSite,
            kExpectedWaveCacheBudget,
            sizeof(kExpectedWaveCacheBudget),
            &OnWaveCacheBudgetMid,
            "SoundDataManager::waveCacheBudget")) {
        tx.Commit();
        log::Info("GinsuAudioFix: SoundDataManager WaveCache 8-bit LRU wrap & budget underflow guards installed.");
    } else {
        tx.Rollback();
        log::Warn("GinsuAudioFix: SoundDataManager WaveCache LRU/budget verification failed; rolled back.");
    }
}

void InstallUiPlaybackChunkPrePrime() {
    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrSoundDataMgrPrimeChunk, kAddrSoundDataMgrPrimeChunk, kAddrSoundDataMgrPrimeChunkEnd, "GinsuAudioFix", true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrSoundDataMgrPrimeChunk,
            kExpectedSoundDataMgrPrimeChunk,
            sizeof(kExpectedSoundDataMgrPrimeChunk),
            "SoundDataManager::primeChunk")) {
        log::Warn("GinsuAudioFix: SoundDataManager::primeChunk verification failed; skipping UI wave pre-priming.");
        return;
    }

    if (ru::hooks::VerifyFunctionPdataContaining(kAddrSoundDataMgrPostUpdateHook, kAddrSoundDataMgrUpdateBegin, kAddrSoundDataMgrUpdateEnd, "GinsuAudioFix", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeHookCalls, 200);
        if (tx.AddMidVerified(
                g_soundDataMgrPostUpdateHook,
                kAddrSoundDataMgrPostUpdateHook,
                kExpectedSoundDataMgrPostUpdate,
                sizeof(kExpectedSoundDataMgrPostUpdate),
                &OnSoundDataMgrPostUpdate,
                "SoundDataManager::postUpdate")) {
            tx.Commit();
        } else {
            tx.Rollback();
            log::Warn("GinsuAudioFix: deferred SoundDataManager::postUpdate hook failed verification; direct pre-priming only.");
        }
    } else {
        log::Warn("GinsuAudioFix: SoundDataManager::update .pdata bounds mismatch; direct pre-priming only.");
    }

    g_primeChunkVerified.store(true, std::memory_order_release);
    fb_patch::RegisterPreInstantiateCallback(&OnPreInstantiateUiAudioBlueprint);
    fb_patch::InstallBlueprintPatcher();
}

} // namespace

void ApplyGinsuAudioFixes() {
    if (g_audioPatched.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!mem::IsMemoryReadable(kAddrGinsuSlewMul, 0x500)) {
        log::Error("GinsuAudioFix: GinsuPlayer code region at 0x%llX is not readable.",
                   static_cast<unsigned long long>(kAddrGinsuSlewMul));
        g_audioPatched.store(false, std::memory_order_release);
        return;
    }

    if (!ru::hooks::VerifyFunctionPdataContaining(kAddrGinsuSlewMul, kAddrGinsuSlewOuterBegin, kAddrGinsuSlewOuterEnd, "GinsuAudioFix", true) ||
        !ru::hooks::VerifyFunctionPdataContaining(kAddrGinsuSlewRemaining, kAddrGinsuSynthBegin, kAddrGinsuSynthEnd, "GinsuAudioFix", true) ||
        !ru::hooks::VerifyFunctionPdataContaining(kAddrGinsuSampleClampR8, kAddrGinsuSynthBegin, kAddrGinsuSynthEnd, "GinsuAudioFix", true) ||
        !ru::hooks::VerifyFunctionPdataContaining(kAddrGinsuSampleClampRcx, kAddrGinsuSynthBegin, kAddrGinsuSynthEnd, "GinsuAudioFix", true)) {
        log::Error("GinsuAudioFix: .pdata bounds mismatch in GinsuPlayer synthesis functions; aborting.");
        g_audioPatched.store(false, std::memory_order_release);
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);

    // Swap `movss [rbx+0x218], xmm3` (0x9B) -> `xmm1` (0x8B) BEFORE installing SafetyHookMid at
    // 0x141031552 so neither instruction relocation into a trampoline nor 14-byte FF 25 fallback
    // can ever miss the register swap or overwrite a jump address!
    if (!tx.AddBytePatchVerified(kAddrGinsuSlewMul, kExpectedSlewMul, kNop8, sizeof(kNop8), "GinsuPlayer::slewMul") ||
        !tx.AddMid(g_slewTimeHook, kAddrGinsuSlewMul, &OnGinsuComputeSlewSamples, "GinsuPlayer::slewTime") ||
        !tx.AddBytePatchVerified(kAddrGinsuFreqAddNop, kExpectedFreqAddNop, kNop4, sizeof(kNop4), "GinsuPlayer::freqAdd") ||
        !tx.AddBytePatchVerified(kAddrGinsuFreqStepAdd, kExpectedFreqStepAdd, kAddXmm4, sizeof(kAddXmm4), "GinsuPlayer::freqStepAdd") ||
        !tx.AddBytePatchVerified(kAddrGinsuFreqCopy, kExpectedFreqCopy, kMovXmm7, sizeof(kMovXmm7), "GinsuPlayer::freqCopy") ||
        !tx.AddBytePatchVerified(kAddrGinsuFreqJump, kExpectedFreqJump, kJmpShort, sizeof(kJmpShort), "GinsuPlayer::freqJump") ||
        !tx.AddMidVerified(g_sampleClampR8Hook, kAddrGinsuSampleClampR8, kExpectedSampleClampR8, sizeof(kExpectedSampleClampR8), &OnGinsuClampSamplesR8, "GinsuPlayer::clampR8") ||
        !tx.AddMidVerified(g_sampleClampRcxHook, kAddrGinsuSampleClampRcx, kExpectedSampleClampRcx, sizeof(kExpectedSampleClampRcx), &OnGinsuClampSamplesRcx, "GinsuPlayer::clampRcx") ||
        !ru::hooks::VerifyPrologueBytes(kAddrGinsuSlewRemaining, kExpectedSlewRemaining, sizeof(kExpectedSlewRemaining), "GinsuPlayer::slewRemaining") ||
        !tx.AddBytePatchVerified(kAddrGinsuSlewStoreReg, kExpectedModRmXmm3, kPatchedModRmXmm1, sizeof(kPatchedModRmXmm1), "GinsuPlayer::slewStoreReg") ||
        !tx.AddMid(g_slewRemainingHook, kAddrGinsuSlewRemaining, &OnGinsuClampSlewRemaining, "GinsuPlayer::slewRemaining")) {
        tx.Rollback();
        log::Error("GinsuAudioFix: GinsuPlayer verification or patch failed; rolled back cleanly.");
        g_audioPatched.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info("GinsuAudioFix: standalone GinsuPlayer dynamic slew and sample clamp hooks installed.");

    InstallListenerOffsetPostFrameFix();
    InstallVehicleAudioLogicWheelInterpFix();
    InstallWallTrackerLerpDtFix();
    InstallRaceAudioGraphDtFixes();
    InstallSamplerNodePositionFix();
    InstallVehicleEffectDedupFix();
    InstallVoiceBudgetCadenceFix();
    InstallAudioShutdownHangFixes();
    InstallSoundDataWaveCacheLruFixes();
    InstallUiPlaybackChunkPrePrime();
}

void ShutdownGinsuAudioFixes() {
    g_pendingUiWavePrime.store(false, std::memory_order_release);
    g_primeChunkVerified.store(false, std::memory_order_release);
    if (!g_audioPatched.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    g_listenerOffsetStagingArmed.store(false, std::memory_order_release);

    if (fb::g_updateManagers != nullptr) {
        if (void* const updater = g_vehAudioPostFrameUpdater.exchange(nullptr, std::memory_order_acq_rel)) {
            fb::g_updateManagers[0].manager[fb::UpdatePass_PostFrame].removeUpdater(
                reinterpret_cast<fb::Updater*>(updater));
        }
        if (mem::IsMemoryReadable(kGlobalListenerOffsetUpdater, sizeof(uintptr_t))) {
            auto* const existing = *reinterpret_cast<uint8_t* const*>(kGlobalListenerOffsetUpdater);
            const uintptr_t existingAddr = reinterpret_cast<uintptr_t>(existing);
            if (IsPlausibleUserAddr(existingAddr) &&
                mem::IsMemoryReadable(existingAddr + kOffSimpleUpdaterUpdatePass, sizeof(int32_t))) {
                auto* const passPtr = reinterpret_cast<int32_t*>(existing + kOffSimpleUpdaterUpdatePass);
                if (*passPtr == static_cast<int32_t>(kUpdatePassPostFrame)) {
                    fb::g_updateManagers[0].manager[fb::UpdatePass_PostFrame].removeUpdater(
                        reinterpret_cast<fb::Updater*>(existing));
                    *passPtr = static_cast<int32_t>(fb::UpdatePass_PreSim);
                    fb::g_updateManagers[0].manager[fb::UpdatePass_PreSim].addUpdater(
                        reinterpret_cast<fb::Updater*>(existing));
                }
            }
        }
    } else {
        g_vehAudioPostFrameUpdater.store(nullptr, std::memory_order_release);
    }

    ru::NoDestruct<SafetyHookMid>* const kMidHooks[] = {
        &g_vehEffectPush3Hook,
        &g_vehEffectPush2Hook,
        &g_vehEffectPush1Hook,
        &g_vehEffectPush0Hook,
        &g_waveCacheBudgetHook,
        &g_waveCacheLruMinHook,
        &g_musicManagerDtorWaitHook,
        &g_audioCoreShutdownWaitHook,
        &g_soundDataMgrPostUpdateHook,
        &g_samplerPosHook,
        &g_dopplerSmoothHook,
        &g_deltaNodeWriteHook,
        &g_eventDelayShiftHook,
        &g_lfoNodeRateHook,
        &g_paramFilterLpRateHook,
        &g_spikeFilterWeightHook,
        &g_autoNormMaxWeightHook,
        &g_autoNormMinWeightHook,
        &g_autoNormBipolarDecayHook,
        &g_dynamicsGainLerpHook,
        &g_wallTrackerLevelDelayLerpHook,
        &g_wallTrackerOrientLerpHook,
        &g_vehAudioUpdaterRegHook,
        &g_soundMgrAddOffsetHook,
        &g_soundMgrCommitOffsetHook,
        &g_listenerOffsetPassHook,
        &g_sampleClampRcxHook,
        &g_sampleClampR8Hook,
        &g_slewRemainingHook,
        &g_slewTimeHook,
    };
    if (*g_vehAutoDtorHook) {
        g_vehAutoDtorHook->disable();
    }
    if (*g_vehAutoClearHook) {
        g_vehAutoClearHook->disable();
    }
    if (*g_audioCoreVoiceBudgetHook) {
        g_audioCoreVoiceBudgetHook->disable();
    }
    for (auto* hook : kMidHooks) {
        if (*hook && **hook) {
            (*hook)->disable();
        }
    }

    if (const auto orig = g_origListenerOffsetUpdaterUpdate.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotListenerOffsetUpdate, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origVehAudioEntityDtor.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotVehAudioEntityDtor, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origVehAudioUpdaterUpdate.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotVehAudioUpdaterUpdate, reinterpret_cast<void*>(orig), nullptr);
    }
    if (const auto orig = g_origVehAudioUpdaterDtor.load(std::memory_order_acquire)) {
        mem::PatchVtableSlot(kVtableSlotVehAudioUpdaterDtor, reinterpret_cast<void*>(orig), nullptr);
    }

    if (ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        if (*g_vehAutoDtorHook) {
            g_vehAutoDtorHook->reset();
        }
        if (*g_vehAutoClearHook) {
            g_vehAutoClearHook->reset();
        }
        if (*g_audioCoreVoiceBudgetHook) {
            g_audioCoreVoiceBudgetHook->reset();
        }
        for (auto* hook : kMidHooks) {
            if (*hook && **hook) {
                (*hook)->reset();
            }
        }

        g_origListenerOffsetUpdaterUpdate.store(nullptr, std::memory_order_release);
        g_origVehAudioEntityDtor.store(nullptr, std::memory_order_release);
        g_origVehAudioUpdaterUpdate.store(nullptr, std::memory_order_release);
        g_origVehAudioUpdaterDtor.store(nullptr, std::memory_order_release);

        mem::PatchBytes(kAddrGinsuSlewStoreReg, kExpectedModRmXmm3, sizeof(kExpectedModRmXmm3));
        mem::PatchBytes(kAddrGinsuFreqJump, kExpectedFreqJump, sizeof(kExpectedFreqJump));
        mem::PatchBytes(kAddrGinsuFreqCopy, kExpectedFreqCopy, sizeof(kExpectedFreqCopy));
        mem::PatchBytes(kAddrGinsuFreqStepAdd, kExpectedFreqStepAdd, sizeof(kExpectedFreqStepAdd));
        mem::PatchBytes(kAddrGinsuFreqAddNop, kExpectedFreqAddNop, sizeof(kExpectedFreqAddNop));
        mem::PatchBytes(kAddrGinsuSlewMul, kExpectedSlewMul, sizeof(kExpectedSlewMul));
    } else {
        log::Warn("GinsuAudioFix: shutdown drain timed out; retaining disabled hooks and GinsuPlayer byte patches.");
    }

    g_wheelAudioStates->Clear();
    AcquireSRWLockExclusive(&g_samplerPosLock);
    std::memset(g_samplerPosCache, 0, sizeof(g_samplerPosCache));
    g_samplerPosSeq = 0;
    g_samplerActiveSetMask.store(0ULL, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_samplerPosLock);

    AcquireSRWLockExclusive(&g_voiceBudgetLock);
    g_voiceBudgetLastQpc  = 0;
    g_voiceBudgetAccumSec = 0.0;
    g_voiceBudgetLastSelf = nullptr;
    ReleaseSRWLockExclusive(&g_voiceBudgetLock);

    AcquireSRWLockExclusive(&g_audioShutdownWaitLock);
    g_musicDtorWaitSelf    = 0ULL;
    g_musicDtorWaitStartMs = 0ULL;
    g_musicDtorWaitLastMs  = 0ULL;
    g_audioShutWaitSelf    = 0ULL;
    g_audioShutWaitStartMs = 0ULL;
    g_audioShutWaitLastMs  = 0ULL;
    ReleaseSRWLockExclusive(&g_audioShutdownWaitLock);

    AcquireSRWLockExclusive(&g_eventDelayLock);
    std::memset(g_eventDelayCache, 0, sizeof(g_eventDelayCache));
    g_eventDelaySeq = 0;
    g_eventDelayActiveSetMask.store(0ULL, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_eventDelayLock);

    AcquireSRWLockExclusive(&g_deltaNodeLock);
    std::memset(g_deltaNodeCache, 0, sizeof(g_deltaNodeCache));
    g_deltaNodeSeq = 0;
    ReleaseSRWLockExclusive(&g_deltaNodeLock);

    AcquireSRWLockExclusive(&g_vehEffectDedupLock);
    std::memset(g_vehEffectDedupSlots, 0, sizeof(g_vehEffectDedupSlots));
    g_vehEffectDedupSeq = 0u;
    ReleaseSRWLockExclusive(&g_vehEffectDedupLock);
}

} // namespace ru::audio
