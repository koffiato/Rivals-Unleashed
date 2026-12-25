// SPDX-License-Identifier: MIT
#include "audio/HeadphoneBinauralFix.h"
#include "audio/HeadphoneBinauralDsp.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::audio {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 EAAudioCore ABI (Tier 1 + Tier 2)
// ============================================================================
// Tier 1: HrtfEncoder::Create (0x14100D400),
// HrtfEncoder::Process (0x14100D5C0..0x14100DCC1), Dac::Init (0x141017D10),
// and Dac::Process (0x1410179C0..0x141017B60).
// Tier 2: NFS14.exe v1.4.0.0 x64 + MasterPatch_HP2 EBX:
// Send::Process (0x14103C750), Route::Process (0x140FFC400), Gain::Process (0x1410311E0),
// Compressor::Process (0x141018210), SubMix::Process (0x14103FE40).

constexpr uintptr_t kExeImageBase              = 0x140000000ULL;
constexpr uintptr_t kAddrHrtfEncoderProcess    = 0x14100D5C0ULL;
constexpr uintptr_t kAddrHrtfEncoderProcessEnd = 0x14100D61CULL; // .pdata Chunk 1 (chained 0x14100D5C0..0x14100DCC2)
constexpr uintptr_t kAddrSendProcess           = 0x14103C750ULL;
constexpr uintptr_t kAddrSendProcessEnd        = 0x14103C798ULL; // .pdata Chunk 1 (chained 0x14103C750..0x14103CA62)
constexpr uintptr_t kAddrDacSetSpeakerMode     = 0x14101C5A0ULL;
constexpr uintptr_t kAddrDacSetSpeakerModeEnd  = 0x14101C5DAULL; // .pdata Root Chunk 1 (chained 0x14101C5A0..0x14101C825)
constexpr uintptr_t kAddrDacReleaseDsBuffers   = 0x14101B260ULL;
constexpr uintptr_t kAddrDacReleaseDsBuffersEnd = 0x14101B2C6ULL; // .pdata single chunk
constexpr uintptr_t kAddrDacSetupHrtf          = 0x14101A1E0ULL; // .pdata Root Chunk 1 (0x14101A1E0..0x14101A21A)

constexpr uintptr_t kAddrDacHardwareState      = 0x141DF2314ULL; // uint32_t (0=stopped, 1=DS active, 2=null)
constexpr uintptr_t kAddrSupportedDacModes     = 0x141DF2330ULL; // uint32_t[6]
constexpr uintptr_t kAddrSupportedDacModeCount = 0x141DF2348ULL; // uint8_t
constexpr uintptr_t kAddrAudioOutputChannels   = 0x141DF2349ULL; // uint8_t
constexpr uintptr_t kAddrDacFadeInFlag         = 0x141DF234AULL; // uint8_t
constexpr uintptr_t kAddrModeToChannels        = 0x1417226A8ULL; // uint8_t[7]: {1,2,4,6,8,2,2}

constexpr size_t kOffDacChannelCount        = 0x51ULL;  // uint8_t
constexpr size_t kOffDacHrtfFilter          = 0xB8ULL;  // void*
constexpr size_t kOffDacResamplerHistOff    = 0xDEULL;  // uint16_t
constexpr size_t kOffDacSecondaryBuf8       = 0x160ULL; // IDirectSoundBuffer8*
constexpr size_t kOffDacNullOutputFallback  = 0x19EULL; // uint8_t
constexpr size_t kOffDsBufVtableStop        = 0x90ULL;  // IDirectSoundBuffer::Stop (slot 18)

constexpr uint8_t kExpectedSetSpeakerModePrologue[24] = {
    0x40, 0x53,
    0x55,
    0x56,
    0x48, 0x83, 0xEC, 0x40,
    0x48, 0x8B, 0x05, 0xD1, 0xCB, 0x9F, 0x00,
    0x48, 0x33, 0xC4,
    0x48, 0x89, 0x44, 0x24, 0x38,
    0x48,
};

constexpr uint8_t kExpectedReleaseDsBuffersPrologue[16] = {
    0x40, 0x53,
    0x48, 0x83, 0xEC, 0x20,
    0x48, 0x8B, 0xD9,
    0x48, 0x8B, 0x89, 0x60, 0x01, 0x00, 0x00,
};

// Exact 22-byte prologue at 0x14100D5C0..0x14100D5D5:
//   0x14100D5C0: mov dword ptr [rsp + 0x18], r8d   (44 89 44 24 18)
//   0x14100D5C5: mov qword ptr [rsp + 0x10], rdx   (48 89 54 24 10)
//   0x14100D5CA: push r13                          (41 55)
//   0x14100D5CC: sub rsp, 0xc0                     (48 81 EC C0 00 00 00)
//   0x14100D5D3: cmp dword ptr [rcx], 1            (83 39 01)
constexpr uint8_t kExpectedHrtfProcessPrologue[22] = {
    0x44, 0x89, 0x44, 0x24, 0x18,
    0x48, 0x89, 0x54, 0x24, 0x10,
    0x41, 0x55,
    0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00,
    0x83, 0x39, 0x01,
};

// Exact 22-byte prologue at 0x14103C750..0x14103C765:
//   0x14103C750: mov qword ptr [rsp + 0x20], rbx   (48 89 5C 24 20)
//   0x14103C755: push rdi                          (57)
//   0x14103C756: sub rsp, 0xe0                     (48 81 EC E0 00 00 00)
//   0x14103C75D: mov rdi, rdx                      (48 8B FA)
//   0x14103C760: mov rbx, rcx                      (48 8B D9)
//   0x14103C763: test r8b, r8b                     (45 84 C0)
constexpr uint8_t kExpectedSendProcessPrologue[22] = {
    0x48, 0x89, 0x5C, 0x24, 0x20,
    0x57,
    0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0xFA,
    0x48, 0x8B, 0xD9,
    0x45, 0x84, 0xC0,
};

// AudioCore MixContext buffer-pair slots swapped by HrtfEncoder::Process:
constexpr size_t kOffMixContextInBuf  = 0xC490ULL;
constexpr size_t kOffMixContextOutBuf = 0xC498ULL;

// Live SoundSystem -> EA::Audio::Core::System -> Dac chain (Tier 1 sample-rate check):
constexpr uintptr_t kGlobalSoundSystemPtr = 0x141DF2BA8ULL;
constexpr uintptr_t kVtableEaDac          = 0x14172CD60ULL;
constexpr size_t    kOffSoundSysChild1    = 0x98ULL;
constexpr size_t    kOffSoundSysChild2    = 0x98ULL;
constexpr size_t    kOffEaSysDac          = 0xB8ULL;
constexpr size_t    kOffDacOutputMode     = 0x58ULL; // uint32_t (6 == MODE_HRTF)
constexpr size_t    kOffDacMixerRate      = 0xA8ULL; // float (48000.0f)
constexpr size_t    kOffDacHrtfEncoder    = 0xB0ULL; // EaHrtfEncoderHeader*
constexpr uint32_t  kDacModeHrtf          = 6U;

// Live SoundSystemImpl -> MasterPatch_HP2 GraphRunner chain (Tier 2):
constexpr uintptr_t kGlobalSoundSystemImplPtr     = 0x141DF2BB8ULL;
constexpr size_t    kOffSoundSysImplMasterRunner  = 0x1438ULL;
constexpr size_t    kOffGraphRunnerVoices         = 0x178ULL; // VoiceEntry*
constexpr size_t    kOffGraphRunnerVoiceCount     = 0x19AULL; // uint16_t (37 for MasterPatch_HP2)
constexpr uint16_t  kExpectedMasterPatchVoices    = 37U;
constexpr size_t    kVoiceEntryStride             = 0x28ULL;
constexpr size_t    kOffVoiceEntryAudioCoreVoice  = 0x08ULL;

// AudioCore::Voice offsets (verified against Voice::Create & SinglePlayerPauseFix.cpp):
constexpr size_t  kOffVoicePluginCount      = 0x7CULL; // uint8_t
constexpr size_t  kOffVoicePauseState       = 0x80ULL; // uint8_t (0=PAUSED, 1=PAUSING, 2=RUNNING, 3=UNPAUSING)
constexpr size_t  kOffVoiceMuteFlag         = 0x84ULL; // uint8_t
constexpr size_t  kOffVoiceDacFlag          = 0x85ULL; // uint8_t (1 on V00)
constexpr size_t  kOffVoicePluginsArray     = 0x90ULL; // PlugIn* mpPlugins[mPluginCount]
constexpr uint8_t kVoicePauseStatePaused    = 0U;
constexpr uint8_t kVoicePauseStatePausing   = 1U;
constexpr uint8_t kVoicePauseStateRunning   = 2U;
constexpr uint8_t kVoicePauseStateUnpausing = 3U;

// AudioCore::PlugIn base & PlugInDesc offsets:
constexpr size_t kOffPlugInVoice      = 0x20ULL; // AudioCore::Voice*
constexpr size_t kOffPlugInDesc       = 0x38ULL; // PlugInDesc*
constexpr size_t kOffPlugInInCh       = 0x51ULL; // uint8_t
constexpr size_t kOffPlugInOutCh      = 0x52ULL; // uint8_t
constexpr size_t kOffPlugInDescFourCC = 0x58ULL; // uint32_t

constexpr uint32_t kFourCCDac0 = 0x44616330U; // 'Dac0'
constexpr uint32_t kFourCCSub0 = 0x53756230U; // 'Sub0'
constexpr uint32_t kFourCCSen0 = 0x53656E30U; // 'Sen0'
constexpr uint32_t kFourCCRou0 = 0x526F7530U; // 'Rou0'
constexpr uint32_t kFourCCGai0 = 0x47616930U; // 'Gai0'
constexpr uint32_t kFourCCCo10 = 0x436F3130U; // 'Co10'

// Plugin-specific verified offsets:
constexpr size_t kOffSubMixBuf          = 0x78ULL; // float*
constexpr size_t kOffSubMixChannels     = 0x80ULL; // uint8_t

constexpr size_t kOffSendGain             = 0x58ULL; // float
constexpr size_t kOffSendTargetConnection = 0x70ULL; // void* (NULL when disconnected)
constexpr size_t kOffSendTargetMixBuf     = 0x80ULL; // float*
constexpr size_t kOffSendTargetChannels   = 0x88ULL; // uint8_t
constexpr size_t kOffSendPrevGain         = 0xC0ULL; // float
constexpr size_t kOffSendFirstBlockFlag   = 0xC4ULL; // uint8_t
constexpr size_t kOffSendWasMuted         = 0xC5ULL; // uint8_t

constexpr size_t kOffRouteSourceChannel = 0x60ULL; // uint32_t
constexpr size_t kOffRouteTargetChannel = 0x68ULL; // uint32_t (vanilla bug: 5 -> fix: 7)
constexpr size_t kOffRouteNumChannels   = 0x70ULL; // uint32_t
constexpr size_t kOffRouteTargetMixBuf  = 0x98ULL; // float*
constexpr size_t kOffRouteTargetChCount = 0xA0ULL; // uint8_t

constexpr size_t kOffGainAmplitude      = 0x58ULL; // float

constexpr size_t kOffCompSidechainMixBuf = 0xA8ULL;  // float* (sidechain SubMix input +0x88 -> +0x20 mpMixBuf)
constexpr size_t kOffCompGrouped8ChGain  = 0x108ULL; // float (0..1 smoothed linear gain reduction)
constexpr size_t kOffCompGrouped         = 0x124ULL; // uint8_t (1 = grouped)
constexpr size_t kOffCompActive          = 0x140ULL; // uint32_t (!= 0 = active)

// MasterPatch_HP2 voice indices:
constexpr uint16_t kVoiceIdxMaster     = 0U;
constexpr uint16_t kVoiceIdxVoDuck     = 1U;
constexpr uint16_t kVoiceIdxPreVoSfx   = 2U;
constexpr uint16_t kVoiceIdxCinematics = 25U;
constexpr uint16_t kVoiceIdxLfeEffects = 26U;
constexpr uint16_t kVoiceIdxUiHud      = 31U;
constexpr uint16_t kVoiceIdxMusic      = 33U;
constexpr uint16_t kVoiceIdxVo         = 34U;

constexpr uint32_t kDrySlotMusic      = 0U;
constexpr uint32_t kDrySlotUi         = 1U;
constexpr uint32_t kDrySlotCinematics = 2U;
constexpr uint32_t kDrySlotVo         = 3U;
constexpr uint32_t kDrySlotCount      = 4U;

constexpr uint32_t kVanillaLfeBugDstCh = 5U; // Far Rear Left on 8ch bus
constexpr uint32_t kFixedLfeDstCh      = 7U; // LFE on 8ch bus

constexpr int      kBlockFrames    = HeadphoneBinauralDsp::kBlockSize; // 256
constexpr int      kGainRampFrames = 64;
constexpr uint32_t kBank0TapCount  = 48U;
constexpr int64_t  kResetGapMs     = 250;
constexpr int64_t  kSendPollGapMs  = 350;

// EA MODE_STEREO folddown constants (0x1417219A0):
constexpr float kStereoFrontCoeff    = 0.70710678f; // 1/sqrt(2) (-3.01 dB)
constexpr float kStereoSurroundCoeff = 0.50000000f; // -6.02 dB

// Local VO sidechain ducking envelope follower matching MasterPatch_HP2 node [59] (V01.P1):
//   Threshold = -24.0 dBFS (10^(-24/20)), Ratio = 2:1, Attack = 0 ms, Release = 400 ms @ 48 kHz.
constexpr float kVoDuckThreshold         = 0.0630957344f; // 10^(-24/20) on raw 1ch VO
constexpr float kVoDuckReleaseCoeff      = 0.99994792f;   // exp(-1 / (0.4 * 48000))
constexpr float kVoDuckBlockReleaseCoeff = 0.98675516f;   // exp(-256 / (0.4 * 48000))
constexpr float kInvVoFoldGain           = 1.0f / kStereoSurroundCoeff; // recovers raw post-V34.P2 VO

struct EaHrtfEncoderHeader {
    uint32_t numInputChannels;    // +0x00 (8=7.1, 6=5.1, 4=quad, 2=stereo, 1=mono)
    uint32_t delayLineLen;        // +0x04 (96 = 0x60)
    uint32_t delayLineTotalBytes; // +0x08
    uint32_t numTaps;             // +0x0C (48 for >=44.1 kHz, 32 for >=32 kHz, 24 for <32 kHz)
};
static_assert(offsetof(EaHrtfEncoderHeader, numInputChannels) == 0x00, "Wrong numInputChannels offset");
static_assert(offsetof(EaHrtfEncoderHeader, delayLineLen)     == 0x04, "Wrong delayLineLen offset");
static_assert(offsetof(EaHrtfEncoderHeader, numTaps)          == 0x0C, "Wrong numTaps offset");

struct EaSampleBuffer {
    uint64_t reserved0;     // +0x00
    float*   data;          // +0x08 planar float32 sample storage
    uint16_t field10;       // +0x10
    uint16_t channelStride; // +0x12 float stride between consecutive channels
};
static_assert(offsetof(EaSampleBuffer, data)          == 0x08, "Wrong SampleBuffer::data offset");
static_assert(offsetof(EaSampleBuffer, channelStride) == 0x12, "Wrong SampleBuffer::channelStride offset");

// Double-buffered immutable snapshot of resolved MasterPatch_HP2 plugin pointers.
struct MasterPatchTargets {
    uintptr_t       graphRunner = 0;
    const void*     sendPtrs[kDrySlotCount]{}; // [0]=V33.P2, [1]=V31.P2, [2]=V25.P2, [3]=V34.P4
    uint8_t         sendInCh[kDrySlotCount]{}; // expected input channels: 8, 2, 8, 1
    const uint32_t* dacModePtr  = nullptr;     // &(V00.P7 + 0x58)
    const float*    sfxGainPtr  = nullptr;     // &(V02.P1 + 0x58)
    const float*    mGain1Ptr   = nullptr;     // &(V00.P1 + 0x58)
    const uint8_t*  mCompPtr    = nullptr;     // V00.P3
    const float*    mGain4Ptr   = nullptr;     // &(V00.P4 + 0x58)
    const float*    mDacAmpPtr  = nullptr;     // &(V00.P6 + 0x58)
    uint8_t*        lfeRoutePtr = nullptr;     // V26.P1 (optional bonus fix)
    const void*     dacPtr      = nullptr;     // V00.P7 (for diagnostics)
};

// Lock-free 4-slot Tier 2 dry stereo bypass state.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional 64-byte cache-line padding to prevent worker false sharing
#endif
struct Tier2DryState {
    MasterPatchTargets    targets[4]{};
    std::atomic<uint32_t> activeTargetIdx{0};
    std::atomic<bool>     tier2Armed{false};

    // Separate cache line so MixJob worker activeSlotMask.fetch_or never false-shares
    // read-mostly targets or V00-private gain/ducking state.
    alignas(64) std::atomic<uint32_t> activeSlotMask{0};

    // V00 audio-thread-only 64-sample linear gain ramp & local VO ducking envelope state.
    alignas(64) float     prevSlotGain[kDrySlotCount]{1.0f, 1.0f, 1.0f, 1.0f};
    bool                  prevSlotGainInit = false;
    float                 voDuckEnv        = 0.0f;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
static_assert((offsetof(Tier2DryState, activeSlotMask) % 64) == 0,
              "Tier2DryState::activeSlotMask must start on its own cache line.");
static_assert((offsetof(Tier2DryState, prevSlotGain) % 64) == 0,
              "Tier2DryState V00-private state must start on its own cache line.");

// Seqlock-protected POD diagnostic record published by audio thread, logged off-thread.
struct DiagRecord {
    uint32_t  kind        = 0; // 0=none, 1=resolved, 2=mismatch, 3=disarmed
    uintptr_t runner      = 0;
    uint16_t  voiceCount  = 0;
    uint16_t  failStage   = 0;
    uint32_t  failDetail  = 0;
    uint32_t  lfeStatus   = 0; // 0=not found, 1=patched 5->7, 2=already 7
    uintptr_t dacPtr      = 0;
    uintptr_t sendPtrs[kDrySlotCount]{};
    uintptr_t lfeRoutePtr = 0;
};

// Pre-allocated, cache-line/SSE-aligned DSP & Tier 2 buffers (zero audio-thread allocs/locks).
// Each dry slot is 256 floats = 1024 bytes (16 cache lines), preventing false sharing across workers.
alignas(64) HeadphoneBinauralDsp g_binauralDsp{};
alignas(64) float                g_tier2DryL[kDrySlotCount][kBlockFrames]{};
alignas(64) float                g_tier2DryR[kDrySlotCount][kBlockFrames]{};
alignas(64) Tier2DryState        g_tier2{};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_hrtfEncoderHook{};
ru::NoDestruct<SafetyHookInline> g_sendProcessHook{};
ru::NoDestruct<SafetyHookInline> g_setSpeakerModeHook{};
ru::NoDestruct<SafetyHookInline> g_releaseDsBufsHook{};
std::atomic<bool>     g_hookInstalled{false};
std::atomic<bool>     g_sendHookInstalled{false};
std::atomic<bool>     g_enabled{false};
std::atomic<bool>     g_tier1FallbackActive{false};
std::atomic<uint32_t> g_activeAudioCalls{0};
std::atomic<uint32_t> g_activeSendCalls{0};
std::atomic<bool>     g_refreshBusy{false};
std::atomic<uint32_t> g_sendPollDiv{0};
std::atomic<int64_t>  g_lastRefreshQpc{0};
std::atomic<bool>     g_lfePatchedByUs{false};

// Seqlock-protected speaker switch and first-active HRTF diagnostics logged off the audio thread.
struct SpeakerSwitchDiag {
    uint32_t reqMode     = 0u;
    uint32_t oldMode     = 0u;
    uint32_t newMode     = 0u;
    uint8_t  oldChannels = 0u;
    uint8_t  newChannels = 0u;
    uint8_t  fastPath    = 0u;
    uint8_t  hrtfReady   = 0u;
};
SpeakerSwitchDiag     g_speakerDiag{};
std::atomic<uint32_t> g_speakerDiagSeq{0u};
std::atomic<uint32_t> g_lastLoggedSpeakerDiagSeq{0u};
std::atomic<uint32_t> g_hrtfFirstActivePack{0u}; // 0=pending, else packed (1 | inCh<<8 | outCh<<16 | tier2<<24)
std::atomic<bool>     g_loggedFirstHrtf{false};

// Audio-thread-only state (V00 HrtfEncoder::Process serial mixer thread):
const EaHrtfEncoderHeader* g_lastEncoder      = nullptr;
uint32_t                   g_lastInChannels   = 0;
bool                       g_sampleRateIs48k  = false;
bool                       g_wasBypassed      = true;
int64_t                    g_lastCallQpc      = 0;
int64_t                    g_qpcGapThreshold  = 0;
int64_t                    g_qpcSendPollGap   = 0;
uint32_t                   g_hrtfTickCounter  = 0;

// Off-audio-thread diagnostic logger state (polled lazily by RefreshEngineSettings & shutdown):
DiagRecord            g_diagRecord{};
std::atomic<uint32_t> g_diagSeq{0};
std::atomic<uint32_t> g_lastLoggedDiagSeq{0};
DiagRecord            g_lastPublishedDiag{}; // written only under g_refreshBusy

bool IsPlausibleUserPtr(uintptr_t p) noexcept {
    return p >= 0x10000ULL && p <= 0x00007FFFFFFFFFFFULL;
}

bool VerifyPdataFunctionBounds(uintptr_t expectedBegin, uintptr_t expectedEnd) noexcept {
    DWORD64 imageBase = 0;
    const RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(
        static_cast<DWORD64>(expectedBegin),
        &imageBase,
        nullptr);
    if (!rf || imageBase != kExeImageBase) {
        return false;
    }
    return (imageBase + static_cast<uintptr_t>(rf->BeginAddress)) == expectedBegin &&
           (imageBase + static_cast<uintptr_t>(rf->EndAddress)) == expectedEnd;
}

bool IsSupportedChannelLayout(uint32_t ch) noexcept {
    return ch == 8U || ch == 6U || ch == 4U || ch == 2U;
}

float SanitizeDrySample(float x) noexcept {
    return std::isfinite(x) ? x : 0.0f;
}

float ClampGain(float g) noexcept {
    if (!std::isfinite(g)) {
        return 1.0f;
    }
    return std::clamp(g, 0.0f, 4.0f);
}

float ReadCompressorGain(const uint8_t* comp) noexcept {
    if (!comp) {
        return 1.0f;
    }
    const uint32_t active = *reinterpret_cast<const uint32_t*>(comp + kOffCompActive);
    if (active == 0U) {
        return 1.0f;
    }
    const uint8_t grouped = *(comp + kOffCompGrouped);
    if (grouped == 0U) {
        return 1.0f;
    }
    const float g = *reinterpret_cast<const float*>(comp + kOffCompGrouped8ChGain);
    // Open interval (0, 1] with small floor: a 2:1 / 3:1 compressor never legitimately
    // yields 0.0f; a zero-initialized plugin before its first active tick falls back to 1.0f.
    if (!std::isfinite(g) || g < 1e-4f || g > 1.0f) {
        return 1.0f;
    }
    return g;
}

struct SendBypassParams {
    uint8_t               pauseState         = kVoicePauseStateRunning;
    uint8_t               muteFlag           = 0U;
    uint8_t               firstBlock         = 0U;
    uint8_t               wasMuted           = 0U;
    uint8_t               targetDisconnected = 0U;
    float                 sendGain           = 0.0f;
    float                 prevGain           = 0.0f;
    const float*          inData             = nullptr;
    uint16_t              inStride           = 0U;
};

// SEH-protected read of MasterPatch_HP2 downstream gain/compressor targets.
// Verifies the cached GraphRunner is still live before touching any plugin pointer.
bool TryReadMasterPatchGainsSeh(
    const MasterPatchTargets& t,
    float& outSfxGain,
    float& outMasterGain) noexcept {
    outSfxGain    = 1.0f;
    outMasterGain = 1.0f;
    __try {
        const uintptr_t soundSysImpl = *reinterpret_cast<const uintptr_t*>(kGlobalSoundSystemImplPtr);
        if (!IsPlausibleUserPtr(soundSysImpl)) {
            return false;
        }
        const uintptr_t liveRunner = *reinterpret_cast<const uintptr_t*>(soundSysImpl + kOffSoundSysImplMasterRunner);
        if (liveRunner != t.graphRunner) {
            return false;
        }
        if (!t.sfxGainPtr || !t.mGain1Ptr || !t.mCompPtr || !t.mGain4Ptr || !t.mDacAmpPtr) {
            return false;
        }
        const float gSfx    = ClampGain(*t.sfxGainPtr);
        const float gCompM  = ReadCompressorGain(t.mCompPtr);
        const float gMaster = ClampGain(*t.mGain1Ptr) * gCompM * ClampGain(*t.mGain4Ptr) * ClampGain(*t.mDacAmpPtr);
        outSfxGain    = gSfx;
        outMasterGain = gMaster;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// SEH-protected read of Send::Process bypass parameters.
// Sets outRunnerStale = true if MasterPatch_HP2's GraphRunner changed or an access violation occurred.
bool TryReadSendBypassParamsSeh(
    const MasterPatchTargets& t,
    const uint8_t* self,
    const uint8_t* ctx,
    uint8_t expectedInCh,
    SendBypassParams& out,
    bool& outRunnerStale) noexcept {
    out            = SendBypassParams{};
    outRunnerStale = false;
    __try {
        const uintptr_t soundSysImpl = *reinterpret_cast<const uintptr_t*>(kGlobalSoundSystemImplPtr);
        if (!IsPlausibleUserPtr(soundSysImpl)) {
            outRunnerStale = true;
            return false;
        }
        const uintptr_t liveRunner = *reinterpret_cast<const uintptr_t*>(soundSysImpl + kOffSoundSysImplMasterRunner);
        if (liveRunner != t.graphRunner) {
            outRunnerStale = true;
            return false;
        }

        // Live mode guard: instant click-free passthrough whenever Dac is NOT in MODE_HRTF (6).
        if (!t.dacModePtr || *t.dacModePtr != kDacModeHrtf) {
            return false;
        }

        // Match stock Send::Process (0x14103C781): when targetConnection (+0x70) is NULL,
        // set rampReset (+0xC4) = 1 and return without mixing.
        if (*reinterpret_cast<const void* const*>(self + kOffSendTargetConnection) == nullptr) {
            *reinterpret_cast<uint8_t*>(const_cast<uint8_t*>(self) + kOffSendFirstBlockFlag) = 1U;
            out.targetDisconnected = 1U;
            return true;
        }

        const uint8_t* const voice = *reinterpret_cast<const uint8_t* const*>(self + kOffPlugInVoice);
        if (voice) {
            if (!IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(voice))) {
                return false;
            }
            out.muteFlag   = *(voice + kOffVoiceMuteFlag);
            out.pauseState = *(voice + kOffVoicePauseState);
        }

        const uint8_t inCh = *(self + kOffPlugInInCh);
        if (inCh != expectedInCh) {
            return false;
        }

        const float sendGain = *reinterpret_cast<const float*>(self + kOffSendGain);
        if (!std::isfinite(sendGain)) {
            return false;
        }

        const EaSampleBuffer* const inBuf = *reinterpret_cast<EaSampleBuffer* const*>(ctx + kOffMixContextInBuf);
        if (!inBuf || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(inBuf)) ||
            !inBuf->data || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(inBuf->data)) ||
            inBuf->channelStride < static_cast<uint16_t>(kBlockFrames)) {
            return false;
        }

        out.sendGain   = sendGain;
        out.prevGain   = *reinterpret_cast<const float*>(self + kOffSendPrevGain);
        out.firstBlock = *(self + kOffSendFirstBlockFlag);
        out.wasMuted   = *(self + kOffSendWasMuted);
        out.inData     = inBuf->data;
        out.inStride   = inBuf->channelStride;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outRunnerStale = true;
        return false;
    }
}

bool TryQueryDacMixerSampleRateSeh(const void* expectedEncoder, float& outSampleRate) noexcept {
    outSampleRate = 0.0f;
    __try {
        const uintptr_t soundSys = *reinterpret_cast<const uintptr_t*>(kGlobalSoundSystemPtr);
        if (!IsPlausibleUserPtr(soundSys)) {
            return false;
        }
        const uintptr_t child1 = *reinterpret_cast<const uintptr_t*>(soundSys + kOffSoundSysChild1);
        if (!IsPlausibleUserPtr(child1)) {
            return false;
        }
        const uintptr_t eaSys = *reinterpret_cast<const uintptr_t*>(child1 + kOffSoundSysChild2);
        if (!IsPlausibleUserPtr(eaSys)) {
            return false;
        }
        const uintptr_t dac = *reinterpret_cast<const uintptr_t*>(eaSys + kOffEaSysDac);
        if (!IsPlausibleUserPtr(dac)) {
            return false;
        }
        if (*reinterpret_cast<const uintptr_t*>(dac) != kVtableEaDac) {
            return false;
        }
        const void* const dacEncoder = *reinterpret_cast<void* const*>(dac + kOffDacHrtfEncoder);
        if (dacEncoder != expectedEncoder) {
            return false;
        }
        outSampleRate = *reinterpret_cast<const float*>(dac + kOffDacMixerRate);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryReadMasterPatchRunnerSeh(uintptr_t& outRunner) noexcept {
    outRunner = 0;
    __try {
        const uintptr_t soundSysImpl = *reinterpret_cast<const uintptr_t*>(kGlobalSoundSystemImplPtr);
        if (!IsPlausibleUserPtr(soundSysImpl)) {
            return false;
        }
        const uintptr_t runner = *reinterpret_cast<const uintptr_t*>(soundSysImpl + kOffSoundSysImplMasterRunner);
        if (!IsPlausibleUserPtr(runner)) {
            return false;
        }
        outRunner = runner;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Helper for SEH-guarded MasterPatch_HP2 fingerprinting (pure POD, no C++ unwind objects).
uintptr_t ReadVoicePluginUnchecked(uintptr_t voicesBase, uint16_t voiceIdx, uint8_t expectedCount, uint8_t pluginIdx, uintptr_t* outVoice) noexcept {
    const uintptr_t entry = voicesBase + static_cast<size_t>(voiceIdx) * kVoiceEntryStride;
    const uintptr_t voice = *reinterpret_cast<const uintptr_t*>(entry + kOffVoiceEntryAudioCoreVoice);
    if (!IsPlausibleUserPtr(voice)) {
        return 0;
    }
    const uint8_t count = *reinterpret_cast<const uint8_t*>(voice + kOffVoicePluginCount);
    if (count != expectedCount || pluginIdx >= count) {
        return 0;
    }
    if (outVoice) {
        *outVoice = voice;
    }
    const uintptr_t plugin = *reinterpret_cast<const uintptr_t*>(voice + kOffVoicePluginsArray + static_cast<size_t>(pluginIdx) * sizeof(uintptr_t));
    if (!IsPlausibleUserPtr(plugin)) {
        return 0;
    }
    return plugin;
}

bool ReadPluginFourCCUnchecked(uintptr_t plugin, uint32_t& outFourCC) noexcept {
    const uintptr_t desc = *reinterpret_cast<const uintptr_t*>(plugin + kOffPlugInDesc);
    if (!IsPlausibleUserPtr(desc)) {
        return false;
    }
    outFourCC = *reinterpret_cast<const uint32_t*>(desc + kOffPlugInDescFourCC);
    return true;
}

bool CheckSubMixUnchecked(uintptr_t plugin, uint8_t expectedCh, uintptr_t& outMixBuf) noexcept {
    uint32_t fourCC = 0;
    if (!ReadPluginFourCCUnchecked(plugin, fourCC) || fourCC != kFourCCSub0) {
        return false;
    }
    const uint8_t outCh = *reinterpret_cast<const uint8_t*>(plugin + kOffPlugInOutCh);
    const uint8_t subCh = *reinterpret_cast<const uint8_t*>(plugin + kOffSubMixChannels);
    if (outCh != expectedCh || subCh != expectedCh) {
        return false;
    }
    const uintptr_t mixBuf = *reinterpret_cast<const uintptr_t*>(plugin + kOffSubMixBuf);
    if (!IsPlausibleUserPtr(mixBuf)) {
        return false;
    }
    outMixBuf = mixBuf;
    return true;
}

bool CheckGainUnchecked(uintptr_t plugin, uint8_t expectedCh) noexcept {
    uint32_t fourCC = 0;
    if (!ReadPluginFourCCUnchecked(plugin, fourCC) || fourCC != kFourCCGai0) {
        return false;
    }
    const uint8_t outCh = *reinterpret_cast<const uint8_t*>(plugin + kOffPlugInOutCh);
    return outCh == expectedCh;
}

bool CheckCompUnchecked(uintptr_t plugin, uint8_t expectedCh) noexcept {
    uint32_t fourCC = 0;
    if (!ReadPluginFourCCUnchecked(plugin, fourCC) || fourCC != kFourCCCo10) {
        return false;
    }
    const uint8_t outCh = *reinterpret_cast<const uint8_t*>(plugin + kOffPlugInOutCh);
    return outCh == expectedCh;
}

bool CheckSendUnchecked(
    uintptr_t plugin,
    uint8_t expectedInCh,
    uint8_t expectedTargetCh,
    uintptr_t expectedTargetBuf,
    uint32_t* outDetail = nullptr) noexcept {
    uint32_t fourCC = 0;
    if (!ReadPluginFourCCUnchecked(plugin, fourCC) || fourCC != kFourCCSen0) {
        if (outDetail) {
            *outDetail = fourCC;
        }
        return false;
    }
    const uint8_t inCh     = *reinterpret_cast<const uint8_t*>(plugin + kOffPlugInInCh);
    const uint8_t targetCh = *reinterpret_cast<const uint8_t*>(plugin + kOffSendTargetChannels);
    if (inCh != expectedInCh || targetCh != expectedTargetCh) {
        if (outDetail) {
            *outDetail = 0x10000U | (static_cast<uint32_t>(inCh) << 8) | static_cast<uint32_t>(targetCh);
        }
        return false;
    }
    if (expectedTargetBuf != 0) {
        const uintptr_t targetBuf = *reinterpret_cast<const uintptr_t*>(plugin + kOffSendTargetMixBuf);
        if (targetBuf != expectedTargetBuf) {
            if (outDetail) {
                *outDetail = 0x20000U | (static_cast<uint32_t>(inCh) << 8) | static_cast<uint32_t>(targetCh);
            }
            return false;
        }
    }
    return true;
}

bool CheckLfeRouteUnchecked(uintptr_t plugin, uintptr_t expectedTargetBuf) noexcept {
    uint32_t fourCC = 0;
    if (!ReadPluginFourCCUnchecked(plugin, fourCC) || fourCC != kFourCCRou0) {
        return false;
    }
    const uint8_t  inCh          = *reinterpret_cast<const uint8_t*>(plugin + kOffPlugInInCh);
    const uint32_t srcCh         = *reinterpret_cast<const uint32_t*>(plugin + kOffRouteSourceChannel);
    const uint32_t dstCh         = static_cast<uint32_t>(__iso_volatile_load32(
        reinterpret_cast<const volatile int*>(plugin + kOffRouteTargetChannel)));
    const uint32_t numCh         = *reinterpret_cast<const uint32_t*>(plugin + kOffRouteNumChannels);
    const uintptr_t targetBuf    = *reinterpret_cast<const uintptr_t*>(plugin + kOffRouteTargetMixBuf);
    const uint8_t  targetChCount = *reinterpret_cast<const uint8_t*>(plugin + kOffRouteTargetChCount);
    return inCh == 1U &&
           srcCh == 0U &&
           (dstCh == kVanillaLfeBugDstCh || dstCh == kFixedLfeDstCh) &&
           numCh == 1U &&
           targetBuf == expectedTargetBuf &&
           targetChCount == 8U;
}

// Fail stages for diagnostic reporting:
//   1 = voiceCount != 37 or invalid voices ptr
//   2 = V00 [Master] fingerprint mismatch
//   3 = V01 [Pre-Master VO-Duck] fingerprint mismatch
//   4 = V02 [Pre-VO SFX] fingerprint mismatch
//   5 = V33 [Music] fingerprint mismatch
//   6 = V31 [UI/HUD] fingerprint mismatch
//   7 = V25 [Cinematics] fingerprint mismatch
//   8 = V34 [VO] fingerprint mismatch
//   99 = SEH access violation during walk
bool TryFingerprintMasterPatchSeh(
    uintptr_t runner,
    MasterPatchTargets& outTargets,
    uint16_t& outVoiceCount,
    uint16_t& outFailStage,
    uint32_t& outFailDetail) noexcept {
    outTargets    = MasterPatchTargets{};
    outVoiceCount = 0;
    outFailStage  = 0;
    outFailDetail = 0;

    __try {
        const uint16_t voiceCount = *reinterpret_cast<const uint16_t*>(runner + kOffGraphRunnerVoiceCount);
        outVoiceCount = voiceCount;
        const uintptr_t voicesBase = *reinterpret_cast<const uintptr_t*>(runner + kOffGraphRunnerVoices);
        if (voiceCount != kExpectedMasterPatchVoices || !IsPlausibleUserPtr(voicesBase)) {
            outFailStage  = 1;
            outFailDetail = voiceCount;
            return false;
        }

        // --- V00 [Master 8ch]: 8 plugins, mDacFlag==1 ---
        uintptr_t v00Voice = 0;
        const uintptr_t v00P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMaster, 8U, 0U, &v00Voice);
        const uintptr_t v00P1 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMaster, 8U, 1U, nullptr);
        const uintptr_t v00P3 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMaster, 8U, 3U, nullptr);
        const uintptr_t v00P4 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMaster, 8U, 4U, nullptr);
        const uintptr_t v00P6 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMaster, 8U, 6U, nullptr);
        const uintptr_t v00P7 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMaster, 8U, 7U, nullptr);
        uintptr_t v00MixBuf = 0;
        uint32_t dacFourCC = 0;
        if (!v00Voice ||
            *reinterpret_cast<const uint8_t*>(v00Voice + kOffVoiceDacFlag) != 1U ||
            !v00P0 || !v00P1 || !v00P3 || !v00P4 || !v00P6 || !v00P7 ||
            !CheckSubMixUnchecked(v00P0, 8U, v00MixBuf) ||
            !CheckGainUnchecked(v00P1, 8U) ||
            !CheckCompUnchecked(v00P3, 8U) ||
            !CheckGainUnchecked(v00P4, 8U) ||
            !CheckGainUnchecked(v00P6, 8U) ||
            !ReadPluginFourCCUnchecked(v00P7, dacFourCC) || dacFourCC != kFourCCDac0 ||
            *reinterpret_cast<const uintptr_t*>(v00P7) != kVtableEaDac) {
            outFailStage  = 2;
            outFailDetail = dacFourCC;
            return false;
        }
        const float dacMixerRate = *reinterpret_cast<const float*>(v00P7 + kOffDacMixerRate);
        if (!std::isfinite(dacMixerRate) || std::fabs(dacMixerRate - 48000.0f) > 1.0f) {
            outFailStage  = 2;
            outFailDetail = 0x48000U;
            return false;
        }

        // --- V01 [Pre-Master VO-Duck 8ch]: P0:Sub0(8), P1:Co10(8), P2:Sen0(8->8, V00.P0) ---
        const uintptr_t v01P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxVoDuck, 3U, 0U, nullptr);
        const uintptr_t v01P1 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxVoDuck, 3U, 1U, nullptr);
        const uintptr_t v01P2 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxVoDuck, 3U, 2U, nullptr);
        uintptr_t v01MixBuf = 0;
        if (!v01P0 || !v01P1 || !v01P2 ||
            !CheckSubMixUnchecked(v01P0, 8U, v01MixBuf) ||
            !CheckCompUnchecked(v01P1, 8U) ||
            !CheckSendUnchecked(v01P2, 8U, 8U, v00MixBuf, &outFailDetail)) {
            outFailStage = 3;
            return false;
        }
        const uintptr_t v01SidechainBuf = *reinterpret_cast<const uintptr_t*>(v01P1 + kOffCompSidechainMixBuf);
        if (!IsPlausibleUserPtr(v01SidechainBuf)) {
            outFailStage  = 3;
            outFailDetail = 0x30000U;
            return false;
        }

        // --- V02 [Pre-VO SFX/UI/Cine/LFE 8ch]: P0:Sub0(8), P1:Gai0(8), P2:Sen0(8->8, V01.P0) ---
        const uintptr_t v02P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxPreVoSfx, 3U, 0U, nullptr);
        const uintptr_t v02P1 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxPreVoSfx, 3U, 1U, nullptr);
        const uintptr_t v02P2 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxPreVoSfx, 3U, 2U, nullptr);
        uintptr_t v02MixBuf = 0;
        if (!v02P0 || !v02P1 || !v02P2 ||
            !CheckSubMixUnchecked(v02P0, 8U, v02MixBuf) ||
            !CheckGainUnchecked(v02P1, 8U) ||
            !CheckSendUnchecked(v02P2, 8U, 8U, v01MixBuf, &outFailDetail)) {
            outFailStage = 4;
            return false;
        }

        // --- V33 [Music 8ch] (Slot 0): P0:Sub0(8), P1:Gai0(8), P2:Sen0(8->8, V01.P0) ---
        const uintptr_t v33P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMusic, 3U, 0U, nullptr);
        const uintptr_t v33P1 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMusic, 3U, 1U, nullptr);
        const uintptr_t v33P2 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxMusic, 3U, 2U, nullptr);
        uintptr_t v33MixBuf = 0;
        if (!v33P0 || !v33P1 || !v33P2 ||
            !CheckSubMixUnchecked(v33P0, 8U, v33MixBuf) ||
            !CheckGainUnchecked(v33P1, 8U) ||
            !CheckSendUnchecked(v33P2, 8U, 8U, v01MixBuf, &outFailDetail)) {
            outFailStage = 5;
            return false;
        }

        // --- V31 [UI/HUD 2ch] (Slot 1): P0:Sub0(2), P1:Gai0(2), P2:Sen0(2->8, V02.P0) ---
        const uintptr_t v31P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxUiHud, 3U, 0U, nullptr);
        const uintptr_t v31P1 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxUiHud, 3U, 1U, nullptr);
        const uintptr_t v31P2 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxUiHud, 3U, 2U, nullptr);
        uintptr_t v31MixBuf = 0;
        if (!v31P0 || !v31P1 || !v31P2 ||
            !CheckSubMixUnchecked(v31P0, 2U, v31MixBuf) ||
            !CheckGainUnchecked(v31P1, 2U) ||
            !CheckSendUnchecked(v31P2, 2U, 8U, v02MixBuf, &outFailDetail)) {
            outFailStage = 6;
            return false;
        }

        // --- V25 [Cinematics 8ch] (Slot 2): P0:Sub0(8), P1:Gai0(8), P2:Sen0(8->8, V02.P0) ---
        const uintptr_t v25P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxCinematics, 3U, 0U, nullptr);
        const uintptr_t v25P1 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxCinematics, 3U, 1U, nullptr);
        const uintptr_t v25P2 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxCinematics, 3U, 2U, nullptr);
        uintptr_t v25MixBuf = 0;
        if (!v25P0 || !v25P1 || !v25P2 ||
            !CheckSubMixUnchecked(v25P0, 8U, v25MixBuf) ||
            !CheckGainUnchecked(v25P1, 8U) ||
            !CheckSendUnchecked(v25P2, 8U, 8U, v02MixBuf, &outFailDetail)) {
            outFailStage = 7;
            return false;
        }

        // --- V34 [VO 1ch] (Slot 3): P0:Sub0(1), P2:Gai0(1), P3:Sen0(1->8 sidechain -> V01.P1+0xA8), P4:Sen0(1->8, V00.P0) ---
        const uintptr_t v34P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxVo, 5U, 0U, nullptr);
        const uintptr_t v34P2 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxVo, 5U, 2U, nullptr);
        const uintptr_t v34P3 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxVo, 5U, 3U, nullptr);
        const uintptr_t v34P4 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxVo, 5U, 4U, nullptr);
        uintptr_t v34MixBuf = 0;
        if (!v34P0 || !v34P2 || !v34P3 || !v34P4 ||
            !CheckSubMixUnchecked(v34P0, 1U, v34MixBuf) ||
            !CheckGainUnchecked(v34P2, 1U) ||
            !CheckSendUnchecked(v34P3, 1U, 8U, v01SidechainBuf, &outFailDetail) ||
            !CheckSendUnchecked(v34P4, 1U, 8U, v00MixBuf, &outFailDetail)) {
            outFailStage = 8;
            return false;
        }

        // --- V26 [LFEEffects 1ch] (Bonus routing bug fix): P0:Sub0(1), P1:Rou0(1->8, V02.P0) ---
        uintptr_t v26Route = 0;
        const uintptr_t v26P0 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxLfeEffects, 2U, 0U, nullptr);
        const uintptr_t v26P1 = ReadVoicePluginUnchecked(voicesBase, kVoiceIdxLfeEffects, 2U, 1U, nullptr);
        uintptr_t v26MixBuf = 0;
        if (v26P0 && v26P1 &&
            CheckSubMixUnchecked(v26P0, 1U, v26MixBuf) &&
            CheckLfeRouteUnchecked(v26P1, v02MixBuf)) {
            v26Route = v26P1;
        }

        outTargets.graphRunner                 = runner;
        outTargets.sendPtrs[kDrySlotMusic]      = reinterpret_cast<const void*>(v33P2);
        outTargets.sendPtrs[kDrySlotUi]         = reinterpret_cast<const void*>(v31P2);
        outTargets.sendPtrs[kDrySlotCinematics] = reinterpret_cast<const void*>(v25P2);
        outTargets.sendPtrs[kDrySlotVo]         = reinterpret_cast<const void*>(v34P4);
        outTargets.sendInCh[kDrySlotMusic]      = 8U;
        outTargets.sendInCh[kDrySlotUi]         = 2U;
        outTargets.sendInCh[kDrySlotCinematics] = 8U;
        outTargets.sendInCh[kDrySlotVo]         = 1U;
        outTargets.dacModePtr  = reinterpret_cast<const uint32_t*>(v00P7 + kOffDacOutputMode);
        outTargets.sfxGainPtr  = reinterpret_cast<const float*>(v02P1 + kOffGainAmplitude);
        outTargets.mGain1Ptr   = reinterpret_cast<const float*>(v00P1 + kOffGainAmplitude);
        outTargets.mCompPtr    = reinterpret_cast<const uint8_t*>(v00P3);
        outTargets.mGain4Ptr   = reinterpret_cast<const float*>(v00P4 + kOffGainAmplitude);
        outTargets.mDacAmpPtr  = reinterpret_cast<const float*>(v00P6 + kOffGainAmplitude);
        outTargets.lfeRoutePtr = reinterpret_cast<uint8_t*>(v26Route);
        outTargets.dacPtr      = reinterpret_cast<const void*>(v00P7);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outFailStage = 99;
        return false;
    }
}

// Applies V26.P1 [LFEEffects] dstCh (5 -> 7) under SEH using atomic volatile 32-bit access.
// Returns lfeStatus: 0=missing, 1=patched 5->7, 2=already 7.
uint32_t MaintainLfeRoutePatchSeh(uint8_t* lfeRoutePtr) noexcept {
    if (!lfeRoutePtr) {
        return 0U;
    }
    __try {
        const uint8_t  inCh          = *(lfeRoutePtr + kOffPlugInInCh);
        const uint32_t srcCh         = *reinterpret_cast<const uint32_t*>(lfeRoutePtr + kOffRouteSourceChannel);
        const uint32_t numCh         = *reinterpret_cast<const uint32_t*>(lfeRoutePtr + kOffRouteNumChannels);
        const uint8_t  targetChCount = *(lfeRoutePtr + kOffRouteTargetChCount);
        if (inCh != 1U || srcCh != 0U || numCh != 1U || targetChCount != 8U) {
            return 0U;
        }
        auto* const dstChPtr = reinterpret_cast<volatile int*>(lfeRoutePtr + kOffRouteTargetChannel);
        const uint32_t curDst = static_cast<uint32_t>(__iso_volatile_load32(dstChPtr));
        if (curDst == kVanillaLfeBugDstCh) {
            __iso_volatile_store32(dstChPtr, static_cast<int>(kFixedLfeDstCh));
            g_lfePatchedByUs.store(true, std::memory_order_release);
            return 1U;
        }
        if (curDst == kFixedLfeDstCh) {
            return 2U;
        }
        return 0U;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0U;
    }
}

void PublishDiagRecordLocked(const DiagRecord& rec) noexcept {
    // Deduplicate so steady-state ticks never republish identical state.
    if (rec.kind == g_lastPublishedDiag.kind &&
        rec.runner == g_lastPublishedDiag.runner &&
        rec.failStage == g_lastPublishedDiag.failStage &&
        rec.lfeStatus == g_lastPublishedDiag.lfeStatus) {
        return;
    }
    g_lastPublishedDiag = rec;
    const uint32_t seq = g_diagSeq.load(std::memory_order_relaxed);
    g_diagSeq.store(seq + 1U, std::memory_order_relaxed); // odd = write in progress
    std::atomic_thread_fence(std::memory_order_release);
    g_diagRecord = rec;
    g_diagSeq.store(seq + 2U, std::memory_order_release); // even = stable
}

// Wait-free try-refresh of MasterPatch_HP2 targets & V26 LFE routing patch.
// Safe to call from either V00 (HrtfEncoder::Process) or throttled Send::Process.
// Returns true if the armed MasterPatch target set changed/disarmed during this call.
bool TryRefreshMasterPatch(int64_t nowQpc) noexcept {
    if (g_refreshBusy.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }

    g_lastRefreshQpc.store(nowQpc, std::memory_order_release);

    uintptr_t liveRunner = 0;
    if (!TryReadMasterPatchRunnerSeh(liveRunner)) {
        const bool wasArmed = g_tier2.tier2Armed.exchange(false, std::memory_order_acq_rel);
        if (wasArmed) {
            g_tier2.activeSlotMask.store(0U, std::memory_order_release);
            g_lfePatchedByUs.store(false, std::memory_order_release);
            DiagRecord rec{};
            rec.kind = 3U;
            PublishDiagRecordLocked(rec);
        }
        g_refreshBusy.store(false, std::memory_order_release);
        return wasArmed;
    }

    const uint32_t curIdx = g_tier2.activeTargetIdx.load(std::memory_order_acquire) & 3U;
    const MasterPatchTargets curTargets = g_tier2.targets[curIdx];

    // Steady-state fast path: same GraphRunner already fingerprinted.
    if (g_tier2.tier2Armed.load(std::memory_order_acquire) && curTargets.graphRunner == liveRunner) {
        if (curTargets.lfeRoutePtr) {
            (void)MaintainLfeRoutePatchSeh(curTargets.lfeRoutePtr);
        }
        g_refreshBusy.store(false, std::memory_order_release);
        return false;
    }

    // MasterPatch changed or not yet resolved: disarm first before re-fingerprinting.
    if (g_tier2.tier2Armed.exchange(false, std::memory_order_acq_rel)) {
        g_tier2.activeSlotMask.store(0U, std::memory_order_release);
        g_lfePatchedByUs.store(false, std::memory_order_release);
    }
    g_tier1FallbackActive.store(false, std::memory_order_release);

    MasterPatchTargets nextTargets{};
    uint16_t voiceCount = 0;
    uint16_t failStage  = 0;
    uint32_t failDetail = 0;

    if (TryFingerprintMasterPatchSeh(liveRunner, nextTargets, voiceCount, failStage, failDetail)) {
        const uint32_t lfeStatus = MaintainLfeRoutePatchSeh(nextTargets.lfeRoutePtr);
        const uint32_t nextIdx   = (curIdx + 1U) & 3U;
        g_tier2.targets[nextIdx] = nextTargets;
        g_tier2.activeTargetIdx.store(nextIdx, std::memory_order_release);
        g_tier2.activeSlotMask.store(0U, std::memory_order_release);
        g_tier2.tier2Armed.store(true, std::memory_order_release);

        DiagRecord rec{};
        rec.kind        = 1U;
        rec.runner      = liveRunner;
        rec.voiceCount  = voiceCount;
        rec.lfeStatus   = lfeStatus;
        rec.dacPtr      = reinterpret_cast<uintptr_t>(nextTargets.dacPtr);
        rec.lfeRoutePtr = reinterpret_cast<uintptr_t>(nextTargets.lfeRoutePtr);
        for (uint32_t s = 0; s < kDrySlotCount; ++s) {
            rec.sendPtrs[s] = reinterpret_cast<uintptr_t>(nextTargets.sendPtrs[s]);
        }
        PublishDiagRecordLocked(rec);
    } else {
        DiagRecord rec{};
        rec.kind       = 2U;
        rec.runner     = liveRunner;
        rec.voiceCount = voiceCount;
        rec.failStage  = failStage;
        rec.failDetail = failDetail;
        PublishDiagRecordLocked(rec);
    }

    g_refreshBusy.store(false, std::memory_order_release);
    return true;
}

const char* FailStageName(uint16_t stage) noexcept {
    switch (stage) {
        case 1:  return "GraphRunner(voiceCount/voicesPtr)";
        case 2:  return "V00(Master/Dac0)";
        case 3:  return "V01(VoDuck)";
        case 4:  return "V02(PreVoSfx)";
        case 5:  return "V33(Music)";
        case 6:  return "V31(UI/HUD)";
        case 7:  return "V25(Cinematics)";
        case 8:  return "V34(VO)";
        case 99: return "SEH_Exception";
        default: return "Unknown";
    }
}

const char* LfeStatusName(uint32_t status) noexcept {
    switch (status) {
        case 1:  return "patched dstCh 5->7";
        case 2:  return "verified dstCh=7";
        default: return "not found";
    }
}

struct ScopedAudioCallGuard {
    ScopedAudioCallGuard() noexcept {
        g_activeAudioCalls.fetch_add(1U, std::memory_order_acq_rel);
    }
    ~ScopedAudioCallGuard() noexcept {
        g_activeAudioCalls.fetch_sub(1U, std::memory_order_acq_rel);
    }
    ScopedAudioCallGuard(const ScopedAudioCallGuard&) = delete;
    ScopedAudioCallGuard& operator=(const ScopedAudioCallGuard&) = delete;
};

struct ScopedSendCallGuard {
    ScopedSendCallGuard() noexcept {
        g_activeSendCalls.fetch_add(1U, std::memory_order_acq_rel);
    }
    ~ScopedSendCallGuard() noexcept {
        g_activeSendCalls.fetch_sub(1U, std::memory_order_acq_rel);
    }
    ScopedSendCallGuard(const ScopedSendCallGuard&) = delete;
    ScopedSendCallGuard& operator=(const ScopedSendCallGuard&) = delete;
};

struct HrtfCallParams {
    uint32_t        inChannels = 0u;
    uint32_t        numTaps    = 0u;
    EaSampleBuffer** inBufSlot = nullptr;
    EaSampleBuffer** outBufSlot = nullptr;
    EaSampleBuffer* inBuf      = nullptr;
    EaSampleBuffer* outBuf     = nullptr;
    float*          inData     = nullptr;
    float*          outData    = nullptr;
    uint16_t        inStride   = 0u;
    uint16_t        outStride  = 0u;
};

bool TryReadHrtfCallParamsSeh(EaHrtfEncoderHeader* self, uint8_t* ctx, HrtfCallParams& out) noexcept {
    out = HrtfCallParams{};
    __try {
        out.inChannels = self->numInputChannels;
        out.numTaps    = self->numTaps;
        out.inBufSlot  = reinterpret_cast<EaSampleBuffer**>(ctx + kOffMixContextInBuf);
        out.outBufSlot = reinterpret_cast<EaSampleBuffer**>(ctx + kOffMixContextOutBuf);
        out.inBuf      = *out.inBufSlot;
        out.outBuf     = *out.outBufSlot;
        if (out.inBuf && IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.inBuf))) {
            out.inData   = out.inBuf->data;
            out.inStride = out.inBuf->channelStride;
        }
        if (out.outBuf && IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.outBuf))) {
            out.outData   = out.outBuf->data;
            out.outStride = out.outBuf->channelStride;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void TrySwapHrtfBufSlotsSeh(uint8_t* ctx) noexcept {
    __try {
        auto** const inBufSlot  = reinterpret_cast<EaSampleBuffer**>(ctx + kOffMixContextInBuf);
        auto** const outBufSlot = reinterpret_cast<EaSampleBuffer**>(ctx + kOffMixContextOutBuf);
        EaSampleBuffer* const inBuf  = *inBufSlot;
        EaSampleBuffer* const outBuf = *outBufSlot;
        *inBufSlot  = outBuf;
        *outBufSlot = inBuf;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void StopDirectSoundBufferSeh(void* dsBuf8) noexcept {
    const auto bufAddr = reinterpret_cast<uintptr_t>(dsBuf8);
    if (!IsPlausibleUserPtr(bufAddr)) {
        return;
    }
    __try {
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(bufAddr);
        if (!IsPlausibleUserPtr(vft)) {
            return;
        }
        using FnDsBufStop = HRESULT(__stdcall*)(void*);
        const auto stopFn = *reinterpret_cast<const FnDsBufStop*>(vft + kOffDsBufVtableStop);
        if (IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(stopFn))) {
            (void)stopFn(dsBuf8);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void PublishSpeakerSwitchDiag(const SpeakerSwitchDiag& rec) noexcept {
    const uint32_t seq = g_speakerDiagSeq.load(std::memory_order_relaxed);
    g_speakerDiagSeq.store(seq + 1U, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    g_speakerDiag = rec;
    g_speakerDiagSeq.store(seq + 2U, std::memory_order_release);
}

struct DacSpeakerModeSnapshot {
    uint8_t* dac             = nullptr;
    uint32_t requestedMode   = 0u;
    uint32_t oldMode         = 0u;
    uint32_t dacState        = 0u;
    uint8_t  modeCount       = 0u;
    uint8_t  oldChannels     = 0u;
    uint8_t  nullFallback    = 0u;
    uint8_t  dacChannelCount = 0u;
    uint16_t resamplerOff    = 0u;
    void*    dsBuf8          = nullptr;
    void*    hrtfEncoder     = nullptr;
    void*    hrtfFilter      = nullptr;
    uint32_t supportedModes[6]{};
};

bool TryReadDacSpeakerModeSnapshotSeh(uint8_t* cmd, DacSpeakerModeSnapshot& out) noexcept {
    out = DacSpeakerModeSnapshot{};
    if (!cmd || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cmd))) {
        return false;
    }
    __try {
        uint8_t* const dac = *reinterpret_cast<uint8_t* const*>(cmd + 0x08ULL);
        if (!dac || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dac))) {
            return false;
        }
        out.dac             = dac;
        out.requestedMode   = *reinterpret_cast<const uint32_t*>(cmd + 0x10ULL);
        out.oldMode         = *reinterpret_cast<const uint32_t*>(dac + kOffDacOutputMode);
        out.dacState        = *reinterpret_cast<const uint32_t*>(kAddrDacHardwareState);
        out.modeCount       = *reinterpret_cast<const uint8_t*>(kAddrSupportedDacModeCount);
        out.oldChannels     = *reinterpret_cast<const uint8_t*>(kAddrAudioOutputChannels);
        out.nullFallback    = *(dac + kOffDacNullOutputFallback);
        out.dacChannelCount = *(dac + kOffDacChannelCount);
        out.resamplerOff    = *reinterpret_cast<const uint16_t*>(dac + kOffDacResamplerHistOff);
        out.dsBuf8          = *reinterpret_cast<void* const*>(dac + kOffDacSecondaryBuf8);
        out.hrtfEncoder     = *reinterpret_cast<void* const*>(dac + kOffDacHrtfEncoder);
        out.hrtfFilter      = *reinterpret_cast<void* const*>(dac + kOffDacHrtfFilter);
        const uint8_t cnt = (out.modeCount <= 6U) ? out.modeCount : 0U;
        for (uint8_t i = 0; i < cnt; ++i) {
            out.supportedModes[i] =
                *reinterpret_cast<const uint32_t*>(kAddrSupportedDacModes + static_cast<size_t>(i) * 4U);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryApplySameChannelSpeakerModeSeh(
    const DacSpeakerModeSnapshot& snap,
    uint32_t resolvedMode,
    bool runSetupHrtf) noexcept {
    __try {
        *reinterpret_cast<uint32_t*>(snap.dac + kOffDacOutputMode) = resolvedMode;
        *reinterpret_cast<uint8_t*>(kAddrDacFadeInFlag) = 1U;
        if (runSetupHrtf) {
            using FnDacSetupHrtf = void(__fastcall*)(void*);
            reinterpret_cast<FnDacSetupHrtf>(kAddrDacSetupHrtf)(snap.dac);
        }
        if (snap.resamplerOff >= 0x200U && snap.resamplerOff <= 0x400U) {
            std::memset(snap.dac + snap.resamplerOff, 0, 0x100U);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryClampCmdSpeakerModeSeh(uint8_t* cmd, uint32_t resolvedMode) noexcept {
    __try {
        *reinterpret_cast<uint32_t*>(cmd + 0x10ULL) = resolvedMode;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryReadDacSecondaryBufSeh(const uint8_t* dac, void*& outBuf) noexcept {
    outBuf = nullptr;
    if (!dac || !IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dac))) {
        return false;
    }
    __try {
        outBuf = *reinterpret_cast<void* const*>(dac + kOffDacSecondaryBuf8);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf = nullptr;
        return false;
    }
}

bool TryReadModeToChannelsSeh(uint32_t mode, uint8_t& outChannels) noexcept {
    outChannels = 0U;
    if (mode > 6U) {
        return false;
    }
    __try {
        outChannels = *reinterpret_cast<const uint8_t*>(kAddrModeToChannels + mode);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outChannels = 0U;
        return false;
    }
}

void __fastcall Hooked_DacReleaseDirectSoundBuffers(uint8_t* dac) {
    ScopedAudioCallGuard callGuard;
    void* dsBuf8 = nullptr;
    if (TryReadDacSecondaryBufSeh(dac, dsBuf8) && dsBuf8) {
        StopDirectSoundBufferSeh(dsBuf8);
    }
    if (*g_releaseDsBufsHook) {
        g_releaseDsBufsHook->call<void>(dac);
    }
}

// Intercepts Dac::SetSpeakerMode (0x14101C5A0). Must return command slot stride 0x18.
// Skips DirectSound teardown/recreation when channel count is unchanged (Stereo 2ch <-> Headphones 2ch),
// and stops the active IDirectSoundBuffer8 before Release() on real channel-count changes.
uint32_t __fastcall Hooked_DacSetSpeakerMode(uint8_t* cmd) {
    ScopedAudioCallGuard callGuard;
    auto callOrig = [&](uint8_t* c) noexcept -> uint32_t {
        return (*g_setSpeakerModeHook) ? g_setSpeakerModeHook->call<uint32_t>(c) : 0x18U;
    };

    DacSpeakerModeSnapshot snap{};
    if (!TryReadDacSpeakerModeSnapshotSeh(cmd, snap) ||
        snap.modeCount == 0U || snap.modeCount > 6U) {
        return callOrig(cmd);
    }

    static constexpr uint32_t kPriorityOrder[6] = {4U, 3U, 2U, 1U, 6U, 0U};
    uint32_t startIdx = 0U;
    for (uint32_t i = 0U; i < 6U; ++i) {
        if (snap.requestedMode == kPriorityOrder[i]) {
            startIdx = i;
            break;
        }
    }
    uint32_t resolvedMode = snap.oldMode;
    bool matched = false;
    for (uint32_t i = startIdx; i < 6U && !matched; ++i) {
        for (uint8_t j = 0U; j < snap.modeCount; ++j) {
            if (kPriorityOrder[i] == snap.supportedModes[j]) {
                resolvedMode = kPriorityOrder[i];
                matched = true;
                break;
            }
        }
    }
    if (resolvedMode > 6U) {
        return callOrig(cmd);
    }

    uint8_t newChannels = 0U;
    if (!TryReadModeToChannelsSeh(resolvedMode, newChannels)) {
        return callOrig(cmd);
    }

    const bool hrtfStateValid =
        (snap.hrtfFilter != nullptr) &&
        (snap.hrtfEncoder != nullptr) &&
        (snap.dacChannelCount >= 2U);

    // If HRTF was requested but hardware is mono-only or HRTF pointers are invalid,
    // pick a non-HRTF fallback mode (prefer Stereo=1, then oldMode if != 6, then any supported != 6)
    // so neither our fast path nor stock Dac::SetSpeakerMode (0x14101C7E0) enters MODE_HRTF.
    const bool rejectHrtf =
        (snap.requestedMode == kDacModeHrtf) && (newChannels < 2U || !hrtfStateValid);
    if (rejectHrtf && resolvedMode == kDacModeHrtf) {
        uint32_t fallbackMode = (snap.oldMode != kDacModeHrtf && snap.oldMode <= 6U) ? snap.oldMode : 1U;
        bool foundFallback = false;
        for (uint8_t j = 0U; j < snap.modeCount; ++j) {
            if (snap.supportedModes[j] == 1U) {
                fallbackMode = 1U;
                foundFallback = true;
                break;
            }
        }
        if (!foundFallback) {
            for (uint8_t j = 0U; j < snap.modeCount; ++j) {
                if (snap.supportedModes[j] != kDacModeHrtf && snap.supportedModes[j] <= 6U) {
                    fallbackMode = snap.supportedModes[j];
                    foundFallback = true;
                    break;
                }
            }
        }
        resolvedMode = fallbackMode;
        if (!TryReadModeToChannelsSeh(resolvedMode, newChannels)) {
            return callOrig(cmd);
        }
    }

    // Fast path: keep existing DirectSound device/buffer running when channel count is unchanged.
    const bool sameChannelFastPath =
        (snap.dacState == 1U) &&
        (snap.nullFallback == 0U) &&
        (snap.dsBuf8 != nullptr) &&
        (snap.oldChannels == newChannels) &&
        (newChannels >= 1U);

    if (sameChannelFastPath) {
        uint32_t finalMode = resolvedMode;
        bool runSetupHrtf = false;
        if (!rejectHrtf && snap.requestedMode == kDacModeHrtf && snap.oldMode != kDacModeHrtf &&
            newChannels >= 2U && hrtfStateValid) {
            finalMode = kDacModeHrtf;
            runSetupHrtf = true;
        }
        if ((snap.oldMode == kDacModeHrtf) != (finalMode == kDacModeHrtf)) {
            g_binauralDsp.Reset();
        }
        if (TryApplySameChannelSpeakerModeSeh(snap, finalMode, runSetupHrtf)) {
            SpeakerSwitchDiag diag{};
            diag.reqMode     = snap.requestedMode;
            diag.oldMode     = snap.oldMode;
            diag.newMode     = finalMode;
            diag.oldChannels = snap.oldChannels;
            diag.newChannels = newChannels;
            diag.fastPath    = 1U;
            diag.hrtfReady   = hrtfStateValid ? 1U : 0U;
            PublishSpeakerSwitchDiag(diag);
            return 0x18U;
        }
    }

    if ((snap.oldMode == kDacModeHrtf) != (resolvedMode == kDacModeHrtf)) {
        g_binauralDsp.Reset();
    }

    // Full path (channel count changed or hardware output not running): stop active buffer before Release().
    if (snap.dacState == 1U && snap.dsBuf8 != nullptr) {
        StopDirectSoundBufferSeh(snap.dsBuf8);
    }

    // Prevent stock Dac::SetSpeakerMode (0x14101C7E0) from forcing outputMode=6 or calling
    // Dac::SetupHrtf when mono fallback or missing HRTF pointers would crash/OOB.
    if (rejectHrtf) {
        (void)TryClampCmdSpeakerModeSeh(cmd, resolvedMode);
    }

    SpeakerSwitchDiag diag{};
    diag.reqMode     = snap.requestedMode;
    diag.oldMode     = snap.oldMode;
    diag.newMode     = resolvedMode;
    diag.oldChannels = snap.oldChannels;
    diag.newChannels = newChannels;
    diag.fastPath    = 0U;
    diag.hrtfReady   = hrtfStateValid ? 1U : 0U;
    PublishSpeakerSwitchDiag(diag);

    return callOrig(cmd);
}

// ============================================================================
// Tier 2 Hook: EA::Audio::Core::Send::Process (0x14103C750)
// ============================================================================
int __fastcall Hooked_SendProcess(uint8_t* self, uint8_t* ctx, uint8_t forceGainJump) {
    ScopedSendCallGuard callGuard;
    const ScopedFtzDaz  ftzGuard;

    auto callOrigSend = [&](uint8_t* s, uint8_t* c, uint8_t fgj) noexcept -> int {
        return (*g_sendProcessHook) ? g_sendProcessHook->call<int>(s, c, fgj) : 1;
    };
    if (!g_enabled.load(std::memory_order_acquire) || !self || !ctx) {
        return callOrigSend(self, ctx, forceGainJump);
    }

    // Throttled MasterPatch resolution & V26 LFE maintenance (also keeps V26 fixed
    // in Stereo / 5.1 / 7.1 modes where HrtfEncoder::Process is not running).
    if ((g_sendPollDiv.fetch_add(1U, std::memory_order_relaxed) & 0x3FFU) == 0U) {
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        const int64_t lastQpc = g_lastRefreshQpc.load(std::memory_order_acquire);
        if (!g_tier2.tier2Armed.load(std::memory_order_acquire) ||
            (g_qpcSendPollGap > 0 && (nowQpc.QuadPart - lastQpc) > g_qpcSendPollGap)) {
            (void)TryRefreshMasterPatch(nowQpc.QuadPart);
        }
    }

    if (!g_tier2.tier2Armed.load(std::memory_order_acquire) ||
        g_tier1FallbackActive.load(std::memory_order_acquire)) {
        return callOrigSend(self, ctx, forceGainJump);
    }

    const MasterPatchTargets t = g_tier2.targets[g_tier2.activeTargetIdx.load(std::memory_order_acquire) & 3U];

    uint32_t slot = kDrySlotCount;
    for (uint32_t s = 0; s < kDrySlotCount; ++s) {
        if (self == t.sendPtrs[s]) {
            slot = s;
            break;
        }
    }
    if (slot == kDrySlotCount) {
        return callOrigSend(self, ctx, forceGainJump);
    }

    SendBypassParams params{};
    bool runnerStale = false;
    if (!TryReadSendBypassParamsSeh(t, self, ctx, t.sendInCh[slot], params, runnerStale)) {
        if (runnerStale) {
            g_tier2.tier2Armed.store(false, std::memory_order_release);
            g_tier2.activeSlotMask.store(0U, std::memory_order_release);
        }
        return callOrigSend(self, ctx, forceGainJump);
    }
    if (params.targetDisconnected != 0U) {
        return 1;
    }

    // Match stock Send::Process (0x14103C763..0x14103C86A) 1-block gain/mute/pause ramping
    // and [self + 0xC0 / 0xC4 / 0xC5] state updates for click-free Alt-Tab mute, SinglePlayerPause
    // transitions, MixGroup ducking, and live Speakers switching.
    const bool isMuted    = (params.muteFlag != 0U);
    const bool wasMuted   = (params.wasMuted != 0U);
    const bool firstBlock = (params.firstBlock != 0U);
    const bool jumpGain   = (forceGainJump != 0U);
    const float safePrev  = std::isfinite(params.prevGain) ? params.prevGain : params.sendGain;

    if (params.pauseState == kVoicePauseStatePaused) {
        *reinterpret_cast<float*>(self + kOffSendPrevGain) = params.sendGain;
        *(self + kOffSendFirstBlockFlag) = 0U;
        *(self + kOffSendWasMuted)       = isMuted ? 1U : 0U;
        return 1;
    }

    float startGain = params.sendGain;
    float endGain   = params.sendGain;
    if (isMuted) {
        endGain   = 0.0f;
        startGain = (wasMuted || jumpGain) ? 0.0f : (firstBlock ? params.sendGain : safePrev);
    } else if (params.pauseState == kVoicePauseStatePausing) {
        endGain   = 0.0f;
        startGain = (wasMuted || jumpGain) ? 0.0f : (firstBlock ? params.sendGain : safePrev);
    } else if (params.pauseState == kVoicePauseStateUnpausing || wasMuted) {
        startGain = jumpGain ? params.sendGain : 0.0f;
        endGain   = params.sendGain;
    } else {
        startGain = (firstBlock || jumpGain) ? params.sendGain : safePrev;
        endGain   = params.sendGain;
    }

    if (startGain == 0.0f && endGain == 0.0f) {
        *reinterpret_cast<float*>(self + kOffSendPrevGain) = params.sendGain;
        *(self + kOffSendFirstBlockFlag) = 0U;
        *(self + kOffSendWasMuted)       = isMuted ? 1U : 0U;
        return 1;
    }

    constexpr float kInvBlockFrames = 1.0f / static_cast<float>(kBlockFrames);
    const float gainStep = (endGain - startGain) * kInvBlockFrames;

    const size_t stride = static_cast<size_t>(params.inStride);
    const float* const base = params.inData;
    float* const dstL = g_tier2DryL[slot];
    float* const dstR = g_tier2DryR[slot];

    if (slot == kDrySlotMusic) {
        // V33 [Music 8ch]: exact EA MODE_STEREO 8ch->2ch folddown (omits LFE ch7).
        const float* const c0 = base;
        const float* const c1 = base + stride * 1U;
        const float* const c2 = base + stride * 2U;
        const float* const c3 = base + stride * 3U;
        const float* const c4 = base + stride * 4U;
        const float* const c5 = base + stride * 5U;
        const float* const c6 = base + stride * 6U;
        float g = startGain;
        for (int i = 0; i < kBlockFrames; ++i) {
            const float gF = g * kStereoFrontCoeff;
            const float gS = g * kStereoSurroundCoeff;
            const float center = SanitizeDrySample(c1[i]) * gS;
            dstL[i] = SanitizeDrySample(c0[i]) * gF + center + (SanitizeDrySample(c3[i]) + SanitizeDrySample(c5[i])) * gS;
            dstR[i] = SanitizeDrySample(c2[i]) * gF + center + (SanitizeDrySample(c4[i]) + SanitizeDrySample(c6[i])) * gS;
            g += gainStep;
        }
    } else if (slot == kDrySlotUi) {
        // V31 [UI/HUD 2ch]: matches SendMix(2->8) + MODE_STEREO (0.707*L, 0.707*R).
        const float* const c0 = base;
        const float* const c1 = base + stride;
        float g = startGain;
        for (int i = 0; i < kBlockFrames; ++i) {
            const float gF = g * kStereoFrontCoeff;
            dstL[i] = SanitizeDrySample(c0[i]) * gF;
            dstR[i] = SanitizeDrySample(c1[i]) * gF;
            g += gainStep;
        }
    } else if (slot == kDrySlotCinematics) {
        // V25 [Cinematics 8ch]: EA MODE_STEREO 8ch->2ch + clean 0.5*LFE(ch7) weight.
        const float* const c0 = base;
        const float* const c1 = base + stride * 1U;
        const float* const c2 = base + stride * 2U;
        const float* const c3 = base + stride * 3U;
        const float* const c4 = base + stride * 4U;
        const float* const c5 = base + stride * 5U;
        const float* const c6 = base + stride * 6U;
        const float* const c7 = base + stride * 7U;
        float g = startGain;
        for (int i = 0; i < kBlockFrames; ++i) {
            const float gF = g * kStereoFrontCoeff;
            const float gS = g * kStereoSurroundCoeff;
            const float shared = (SanitizeDrySample(c1[i]) + SanitizeDrySample(c7[i])) * gS;
            dstL[i] = SanitizeDrySample(c0[i]) * gF + shared + (SanitizeDrySample(c3[i]) + SanitizeDrySample(c5[i])) * gS;
            dstR[i] = SanitizeDrySample(c2[i]) * gF + shared + (SanitizeDrySample(c4[i]) + SanitizeDrySample(c6[i])) * gS;
            g += gainStep;
        }
    } else {
        // V34.P4 [VO 1ch]: exact EA MODE_STEREO center fold (0.5*c0 into L & R).
        const float* const c0 = base;
        float g = startGain;
        for (int i = 0; i < kBlockFrames; ++i) {
            const float v = SanitizeDrySample(c0[i]) * (g * kStereoSurroundCoeff);
            dstL[i] = v;
            dstR[i] = v;
            g += gainStep;
        }
    }

    // Publish dry slot for V00 and keep stock Send state synchronized for click-free transitions.
    g_tier2.activeSlotMask.fetch_or(1U << slot, std::memory_order_release);
    *reinterpret_cast<float*>(self + kOffSendPrevGain) = endGain;
    *(self + kOffSendFirstBlockFlag) = 0U;
    *(self + kOffSendWasMuted)       = isMuted ? 1U : 0U;
    return 1;
}

// ============================================================================
// Tier 1 + Tier 2 Post-Sum Hook: EA::Audio::Core::HrtfEncoder::Process (0x14100D5C0)
// ============================================================================
void __fastcall Hooked_HrtfEncoderProcess(
    EaHrtfEncoderHeader* self,
    uint8_t* ctx,
    uint32_t outChannels) {
    ScopedAudioCallGuard callGuard;
    const ScopedFtzDaz   ftzGuard;

    // Unconditionally consume & clear active dry slot mask every tick so stale audio
    // can never leak across resets, bypasses, or mode toggles.
    const uint32_t dryMask = g_tier2.activeSlotMask.exchange(0U, std::memory_order_acq_rel);

    auto callOrigHrtf = [&](EaHrtfEncoderHeader* s, uint8_t* c, uint32_t oc) noexcept {
        if (*g_hrtfEncoderHook) {
            g_hrtfEncoderHook->call<void>(s, c, oc);
        }
    };
    if (!g_enabled.load(std::memory_order_acquire)) {
        g_tier1FallbackActive.store(false, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        callOrigHrtf(self, ctx, outChannels);
        return;
    }

    if (!self || !ctx) {
        g_tier1FallbackActive.store(true, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        return;
    }

    HrtfCallParams callParams{};
    if (!TryReadHrtfCallParamsSeh(self, ctx, callParams)) {
        g_tier1FallbackActive.store(true, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        return;
    }

    if (!callParams.inBuf || !callParams.outBuf ||
        !callParams.inData || !callParams.outData) {
        g_tier1FallbackActive.store(true, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        return;
    }

    if (outChannels < 2U) {
        g_tier1FallbackActive.store(true, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        TrySwapHrtfBufSlotsSeh(ctx);
        return;
    }

    const uint32_t inChannels = callParams.inChannels;
    if (!IsSupportedChannelLayout(inChannels) ||
        !IsSupportedChannelLayout(outChannels) ||
        callParams.numTaps != kBank0TapCount) {
        g_tier1FallbackActive.store(true, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        callOrigHrtf(self, ctx, outChannels);
        return;
    }

    // Re-verify sample rate on encoder instance/layout change (once per Dac lifecycle).
    const bool instanceChanged = (self != g_lastEncoder) || (inChannels != g_lastInChannels);
    if (instanceChanged) {
        float mixerSr = 0.0f;
        if (TryQueryDacMixerSampleRateSeh(self, mixerSr)) {
            g_sampleRateIs48k = std::isfinite(mixerSr) &&
                                (std::fabs(mixerSr - static_cast<float>(HeadphoneBinauralDsp::kSampleRate)) <= 1.0f);
        } else {
            // If SoundSystem pointer chain is unavailable, Bank 0 (48 taps) still guarantees >=44.1 kHz
            // and NFS Rivals's AudioCore mixer runs at 48000 Hz.
            g_sampleRateIs48k = true;
        }
        g_lastEncoder    = self;
        g_lastInChannels = inChannels;
    }

    if (!g_sampleRateIs48k) {
        g_tier1FallbackActive.store(true, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        callOrigHrtf(self, ctx, outChannels);
        return;
    }

    auto** const inBufSlot       = callParams.inBufSlot;
    auto** const outBufSlot      = callParams.outBufSlot;
    EaSampleBuffer* const inBuf  = callParams.inBuf;
    EaSampleBuffer* const outBuf = callParams.outBuf;

    if (inBuf == outBuf ||
        callParams.inStride < static_cast<uint16_t>(kBlockFrames) ||
        callParams.outStride < static_cast<uint16_t>(kBlockFrames)) {
        g_tier1FallbackActive.store(true, std::memory_order_release);
        g_wasBypassed = true;
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
        callOrigHrtf(self, ctx, outChannels);
        return;
    }

    g_tier1FallbackActive.store(false, std::memory_order_release);

    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    const bool timeGap = (g_lastCallQpc != 0) &&
                         (g_qpcGapThreshold > 0) &&
                         ((nowQpc.QuadPart - g_lastCallQpc) > g_qpcGapThreshold);

    const bool wasBypassed = g_wasBypassed;
    const bool didReset = instanceChanged || wasBypassed || timeGap;
    if (didReset) {
        g_binauralDsp.Reset();
        g_tier2.prevSlotGainInit = false;
        g_tier2.voDuckEnv = 0.0f;
    }
    g_lastCallQpc = nowQpc.QuadPart;
    g_wasBypassed = false;

    // Validate / refresh MasterPatch_HP2 targets on reset, disarm, or every 64 ticks (~340 ms).
    bool targetsChanged = false;
    const uint32_t tickNum = g_hrtfTickCounter++;
    if (g_sendHookInstalled.load(std::memory_order_acquire) &&
        (didReset || !g_tier2.tier2Armed.load(std::memory_order_acquire) || (tickNum & 63U) == 0U)) {
        targetsChanged = TryRefreshMasterPatch(nowQpc.QuadPart);
    }

    // Gather planar input channel pointers:
    //   8ch: 0=FL, 1=C, 2=FR, 3=RL, 4=RR, 5=FRL, 6=FRR, 7=LFE
    //   6ch: 0=FL, 1=C, 2=FR, 3=RL, 4=RR, 5=LFE
    //   4ch: 0=FL, 1=FR, 2=RL, 3=RR
    //   2ch: 0=FL, 1=FR
    const float* chPtrs[HeadphoneBinauralDsp::kNumInputChannels]{};
    const size_t inStride = static_cast<size_t>(inBuf->channelStride);
    for (uint32_t ch = 0; ch < inChannels; ++ch) {
        chPtrs[ch] = inBuf->data + inStride * ch;
    }

    // Match stock HrtfEncoder::Process output channel slots (0x14100D653..0x14100D6E8):
    //   outChannels == 2 or 4 -> L=ch0, R=ch1
    //   outChannels == 6 or 8 -> L=ch0, R=ch2 (ch1 is Center)
    const size_t outStride    = static_cast<size_t>(outBuf->channelStride);
    const uint32_t rightOutCh = (outChannels >= 6U) ? 2U : 1U;
    float* const outL = outBuf->data;
    float* const outR = outBuf->data + outStride * rightOutCh;

    // Sum any active Tier 2 dry stereo slots (with downstream volume/duck/master gain tracking
    // and 64-sample linear ramping) for post-binaural, pre-soft-clip mixing.
    alignas(16) float drySumL[kBlockFrames]{};
    alignas(16) float drySumR[kBlockFrames]{};
    const float* dryAddL = nullptr;
    const float* dryAddR = nullptr;

    const bool tier2Active = !targetsChanged &&
                             g_tier2.tier2Armed.load(std::memory_order_acquire);

    // Update local VO sidechain envelope follower on every active tick (matching MasterPatch_HP2
    // V01.P1: -24 dBFS thresh, 2:1 ratio, 0 ms attack, 400 ms release @ 48 kHz). Runs even when
    // V01 is idle (Hideout, menus, SP pause) so dry Music/UI ducking works and never freezes.
    float gDuck = 1.0f;
    if (tier2Active) {
        float voEnv = g_tier2.voDuckEnv;
        if ((dryMask & (1U << kDrySlotVo)) != 0U) {
            const float* const voL = g_tier2DryL[kDrySlotVo];
            for (int i = 0; i < kBlockFrames; ++i) {
                const float s = voL[i];
                const float rawVo = std::isfinite(s) ? (std::fabs(s) * kInvVoFoldGain) : 0.0f;
                voEnv *= kVoDuckReleaseCoeff;
                if (rawVo > voEnv) {
                    voEnv = rawVo;
                }
            }
        } else {
            voEnv *= kVoDuckBlockReleaseCoeff;
        }
        if (!std::isfinite(voEnv) || voEnv < 1e-12f) {
            voEnv = 0.0f;
        }
        g_tier2.voDuckEnv = voEnv;
        if (voEnv > kVoDuckThreshold) {
            gDuck = std::clamp(std::sqrt(kVoDuckThreshold / voEnv), 1e-4f, 1.0f);
        }
    } else {
        g_tier2.voDuckEnv = 0.0f;
    }

    if (tier2Active && dryMask != 0U) {
        const MasterPatchTargets t = g_tier2.targets[g_tier2.activeTargetIdx.load(std::memory_order_acquire) & 3U];
        float gSfx    = 1.0f;
        float gMaster = 1.0f;
        if (!TryReadMasterPatchGainsSeh(t, gSfx, gMaster)) {
            g_tier2.tier2Armed.store(false, std::memory_order_release);
            g_tier2.activeSlotMask.store(0U, std::memory_order_release);
            g_tier2.prevSlotGainInit = false;
            g_tier2.voDuckEnv = 0.0f;
        } else {
            const float slotGain[kDrySlotCount] = {
                gDuck * gMaster,        // Slot 0: V33 [Music]
                gSfx * gDuck * gMaster, // Slot 1: V31 [UI/HUD]
                gSfx * gDuck * gMaster, // Slot 2: V25 [Cinematics]
                gMaster,                // Slot 3: V34.P4 [VO] (never ducks itself, ignores SFX slider)
            };

            constexpr float kInvRampFrames = 1.0f / static_cast<float>(kGainRampFrames);
            for (uint32_t s = 0; s < kDrySlotCount; ++s) {
                const float targetGain = slotGain[s];
                if ((dryMask & (1U << s)) != 0U) {
                    const float startGain = g_tier2.prevSlotGainInit
                                                ? g_tier2.prevSlotGain[s]
                                                : ((wasBypassed || instanceChanged) ? 0.0f : targetGain);
                    const float stepGain  = (targetGain - startGain) * kInvRampFrames;
                    const float* const sL = g_tier2DryL[s];
                    const float* const sR = g_tier2DryR[s];
                    float g = startGain;
                    for (int i = 0; i < kGainRampFrames; ++i) {
                        drySumL[i] += SanitizeDrySample(sL[i]) * g;
                        drySumR[i] += SanitizeDrySample(sR[i]) * g;
                        g += stepGain;
                    }
                    for (int i = kGainRampFrames; i < kBlockFrames; ++i) {
                        drySumL[i] += SanitizeDrySample(sL[i]) * targetGain;
                        drySumR[i] += SanitizeDrySample(sR[i]) * targetGain;
                    }
                }
                g_tier2.prevSlotGain[s] = targetGain;
            }
            g_tier2.prevSlotGainInit = true;
            dryAddL = drySumL;
            dryAddR = drySumR;
        }
    } else if (dryMask == 0U || targetsChanged) {
        g_tier2.prevSlotGainInit = false;
    }

    g_binauralDsp.Process(
        chPtrs,
        static_cast<int>(inChannels),
        outL,
        outR,
        kBlockFrames,
        dryAddL,
        dryAddR);

    if (g_hrtfFirstActivePack.load(std::memory_order_relaxed) == 0u) {
        const uint32_t packed =
            1u |
            ((inChannels & 0xFFu) << 8u) |
            ((outChannels & 0xFFu) << 16u) |
            ((tier2Active ? 1u : 0u) << 24u);
        uint32_t expected = 0u;
        (void)g_hrtfFirstActivePack.compare_exchange_strong(
            expected, packed, std::memory_order_release, std::memory_order_relaxed);
    }

    // Zero any unused output channels identically to 0x14100DB82..0x14100DC8C.
    if (outChannels > 2U) {
        for (uint32_t ch = 0; ch < outChannels; ++ch) {
            if (ch != 0U && ch != rightOutCh) {
                std::memset(
                    outBuf->data + outStride * ch,
                    0,
                    static_cast<size_t>(kBlockFrames) * sizeof(float));
            }
        }
    }

    // Perform the exact inBuf <-> outBuf pointer swap expected by Dac::Process (0x14100DC8C..0x14100DCA9).
    *inBufSlot  = outBuf;
    *outBufSlot = inBuf;
}


} // namespace

void PollHeadphoneBinauralDiagnostics() noexcept {
    // Log first active binaural DSP block once at INFO level off the audio thread.
    const uint32_t firstPack = g_hrtfFirstActivePack.load(std::memory_order_acquire);
    if (firstPack != 0u && !g_loggedFirstHrtf.exchange(true, std::memory_order_acq_rel)) {
        try {
            log::Info(
                "HeadphoneBinauralFix: first active binaural block (inCh=%u, outCh=%u, tier2=%u).",
                static_cast<unsigned>((firstPack >> 8u) & 0xFFu),
                static_cast<unsigned>((firstPack >> 16u) & 0xFFu),
                static_cast<unsigned>((firstPack >> 24u) & 0x1u));
        } catch (...) {
        }
    }

    // Log speaker mode switches off the audio thread at INFO level.
    const uint32_t sp1 = g_speakerDiagSeq.load(std::memory_order_acquire);
    if ((sp1 & 1U) == 0U && sp1 != g_lastLoggedSpeakerDiagSeq.load(std::memory_order_relaxed)) {
        const SpeakerSwitchDiag snap = g_speakerDiag;
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t sp2 = g_speakerDiagSeq.load(std::memory_order_acquire);
        if (sp1 == sp2) {
            uint32_t expected = g_lastLoggedSpeakerDiagSeq.load(std::memory_order_relaxed);
            if (expected != sp1 &&
                g_lastLoggedSpeakerDiagSeq.compare_exchange_strong(
                    expected, sp1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                try {
                    log::Info(
                        "HeadphoneBinauralFix: Dac::SetSpeakerMode req=%u old=%u new=%u ch=%u->%u fastPath=%u hrtfReady=%u.",
                        static_cast<unsigned>(snap.reqMode),
                        static_cast<unsigned>(snap.oldMode),
                        static_cast<unsigned>(snap.newMode),
                        static_cast<unsigned>(snap.oldChannels),
                        static_cast<unsigned>(snap.newChannels),
                        static_cast<unsigned>(snap.fastPath),
                        static_cast<unsigned>(snap.hrtfReady));
                } catch (...) {
                }
            }
        }
    }

    const uint32_t s1 = g_diagSeq.load(std::memory_order_acquire);
    if ((s1 & 1U) != 0U || s1 == g_lastLoggedDiagSeq.load(std::memory_order_relaxed)) {
        return;
    }
    const DiagRecord snap = g_diagRecord;
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint32_t s2 = g_diagSeq.load(std::memory_order_acquire);
    if (s1 != s2) {
        return;
    }
    uint32_t expected = g_lastLoggedDiagSeq.load(std::memory_order_relaxed);
    if (expected == s1 ||
        !g_lastLoggedDiagSeq.compare_exchange_strong(
            expected, s1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        return;
    }

    try {
        if (snap.kind == 1U) {
            log::Debug(
                "HeadphoneBinauralFix: MasterPatch_HP2 resolved (runner=0x%llX, voices=%u, Dac=0x%llX, "
                "V33.P2[Music]=0x%llX, V31.P2[UI]=0x%llX, V25.P2[Cine]=0x%llX, V34.P4[VO]=0x%llX, "
                "V26.P1[LFE]=0x%llX %s).",
                static_cast<unsigned long long>(snap.runner),
                static_cast<unsigned>(snap.voiceCount),
                static_cast<unsigned long long>(snap.dacPtr),
                static_cast<unsigned long long>(snap.sendPtrs[kDrySlotMusic]),
                static_cast<unsigned long long>(snap.sendPtrs[kDrySlotUi]),
                static_cast<unsigned long long>(snap.sendPtrs[kDrySlotCinematics]),
                static_cast<unsigned long long>(snap.sendPtrs[kDrySlotVo]),
                static_cast<unsigned long long>(snap.lfeRoutePtr),
                LfeStatusName(snap.lfeStatus));
        } else if (snap.kind == 2U) {
            log::Warn(
                "HeadphoneBinauralFix: MasterPatch_HP2 fingerprint mismatch at %s (runner=0x%llX, voices=%u, detail=0x%X); "
                "Tier 2 dry bypass inactive (Tier 1 remains active).",
                FailStageName(snap.failStage),
                static_cast<unsigned long long>(snap.runner),
                static_cast<unsigned>(snap.voiceCount),
                static_cast<unsigned>(snap.failDetail));
        } else if (snap.kind == 3U) {
            log::Debug("HeadphoneBinauralFix: MasterPatch_HP2 torn down; Tier 2 disarmed until next load.");
        }
    } catch (...) {
    }
}

void InstallHeadphoneBinauralFix() {
    if (g_hookInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnPeriodicTick(&PollHeadphoneBinauralDiagnostics);

    if (!VerifyPdataFunctionBounds(kAddrHrtfEncoderProcess, kAddrHrtfEncoderProcessEnd)) {
        g_hookInstalled.store(false, std::memory_order_release);
        log::Warn("HeadphoneBinauralFix: .pdata bounds mismatch for HrtfEncoder::Process (expected 0x%llX..0x%llX); falling back to stock HRTF.",
                  static_cast<unsigned long long>(kAddrHrtfEncoderProcess),
                  static_cast<unsigned long long>(kAddrHrtfEncoderProcessEnd));
        return;
    }

    if (!mem::IsMemoryReadable(kAddrHrtfEncoderProcess, sizeof(kExpectedHrtfProcessPrologue))) {
        g_hookInstalled.store(false, std::memory_order_release);
        log::Error("HeadphoneBinauralFix: HrtfEncoder::Process at 0x%llX is not readable.",
                   static_cast<unsigned long long>(kAddrHrtfEncoderProcess));
        return;
    }

    const auto* hrtfPrologue = reinterpret_cast<const uint8_t*>(kAddrHrtfEncoderProcess);
    if (std::memcmp(hrtfPrologue, kExpectedHrtfProcessPrologue, sizeof(kExpectedHrtfProcessPrologue)) != 0) {
        g_hookInstalled.store(false, std::memory_order_release);
        log::Warn("HeadphoneBinauralFix: prologue mismatch at 0x%llX (%02X %02X %02X %02X %02X %02X); falling back to stock HRTF.",
                  static_cast<unsigned long long>(kAddrHrtfEncoderProcess),
                  hrtfPrologue[0], hrtfPrologue[1], hrtfPrologue[2], hrtfPrologue[3], hrtfPrologue[4], hrtfPrologue[5]);
        return;
    }

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcGapThreshold = (freq.QuadPart * kResetGapMs) / 1000;
        g_qpcSendPollGap  = (freq.QuadPart * kSendPollGapMs) / 1000;
    } else {
        g_qpcGapThreshold = 0;
        g_qpcSendPollGap  = 0;
    }

    g_binauralDsp.Reset();
    g_lastEncoder            = nullptr;
    g_lastInChannels         = 0;
    g_sampleRateIs48k        = false;
    g_wasBypassed            = true;
    g_lastCallQpc            = 0;
    g_hrtfTickCounter        = 0;
    g_tier2.tier2Armed.store(false, std::memory_order_release);
    g_tier1FallbackActive.store(false, std::memory_order_release);
    g_tier2.activeSlotMask.store(0U, std::memory_order_release);
    g_tier2.prevSlotGainInit = false;
    g_tier2.voDuckEnv        = 0.0f;
    g_lastRefreshQpc.store(0, std::memory_order_release);
    g_lfePatchedByUs.store(false, std::memory_order_release);
    g_lastPublishedDiag = DiagRecord{};

    g_enabled.store(true, std::memory_order_release);
    if (!ru::hooks::InstallInlineHook(
            g_hrtfEncoderHook,
            kAddrHrtfEncoderProcess,
            reinterpret_cast<void*>(&Hooked_HrtfEncoderProcess),
            "HrtfEncoder::Process")) {
        g_enabled.store(false, std::memory_order_release);
        g_hookInstalled.store(false, std::memory_order_release);
        return;
    }

    // Tier 2: hook Send::Process (0x14103C750) for dry stereo bypass & V26 LFE routing fix.
    bool sendHookActive = false;
    if (!VerifyPdataFunctionBounds(kAddrSendProcess, kAddrSendProcessEnd)) {
        log::Warn("HeadphoneBinauralFix: .pdata bounds mismatch for Send::Process (expected 0x%llX..0x%llX); Tier 2 disabled.",
                  static_cast<unsigned long long>(kAddrSendProcess),
                  static_cast<unsigned long long>(kAddrSendProcessEnd));
    } else if (!mem::IsMemoryReadable(kAddrSendProcess, sizeof(kExpectedSendProcessPrologue))) {
        log::Warn("HeadphoneBinauralFix: Send::Process at 0x%llX is not readable; Tier 2 disabled.",
                  static_cast<unsigned long long>(kAddrSendProcess));
    } else {
        const auto* sendPrologue = reinterpret_cast<const uint8_t*>(kAddrSendProcess);
        if (std::memcmp(sendPrologue, kExpectedSendProcessPrologue, sizeof(kExpectedSendProcessPrologue)) != 0) {
            log::Warn("HeadphoneBinauralFix: Send::Process prologue mismatch at 0x%llX (%02X %02X %02X %02X %02X %02X); Tier 2 disabled.",
                      static_cast<unsigned long long>(kAddrSendProcess),
                      sendPrologue[0], sendPrologue[1], sendPrologue[2], sendPrologue[3], sendPrologue[4], sendPrologue[5]);
        } else {
            g_sendHookInstalled.store(true, std::memory_order_release);
            if (ru::hooks::InstallInlineHook(
                    g_sendProcessHook,
                    kAddrSendProcess,
                    reinterpret_cast<void*>(&Hooked_SendProcess),
                    "Send::Process")) {
                sendHookActive = true;
            } else {
                g_sendHookInstalled.store(false, std::memory_order_release);
            }
        }
    }

    // Guard Dac::SetSpeakerMode (0x14101C5A0) and Dac::releaseDirectSoundBuffers (0x14101B260)
    // to skip unnecessary DirectSound teardown on same-channel switches (Stereo <-> Headphones)
    // and stop playing secondary buffers before Release().
    bool setModeOk = false;
    if (VerifyPdataFunctionBounds(kAddrDacSetSpeakerMode, kAddrDacSetSpeakerModeEnd) &&
        mem::IsMemoryReadable(kAddrDacSetSpeakerMode, sizeof(kExpectedSetSpeakerModePrologue)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrDacSetSpeakerMode),
            kExpectedSetSpeakerModePrologue,
            sizeof(kExpectedSetSpeakerModePrologue)) == 0) {
        setModeOk = ru::hooks::InstallInlineHook(
            g_setSpeakerModeHook,
            kAddrDacSetSpeakerMode,
            reinterpret_cast<void*>(&Hooked_DacSetSpeakerMode),
            "Dac::SetSpeakerMode");
    } else {
        log::Warn("HeadphoneBinauralFix: .pdata or prologue mismatch for Dac::SetSpeakerMode @ 0x%llX.",
                  static_cast<unsigned long long>(kAddrDacSetSpeakerMode));
    }

    bool releaseBufsOk = false;
    if (VerifyPdataFunctionBounds(kAddrDacReleaseDsBuffers, kAddrDacReleaseDsBuffersEnd) &&
        mem::IsMemoryReadable(kAddrDacReleaseDsBuffers, sizeof(kExpectedReleaseDsBuffersPrologue)) &&
        std::memcmp(
            reinterpret_cast<const void*>(kAddrDacReleaseDsBuffers),
            kExpectedReleaseDsBuffersPrologue,
            sizeof(kExpectedReleaseDsBuffersPrologue)) == 0) {
        releaseBufsOk = ru::hooks::InstallInlineHook(
            g_releaseDsBufsHook,
            kAddrDacReleaseDsBuffers,
            reinterpret_cast<void*>(&Hooked_DacReleaseDirectSoundBuffers),
            "Dac::releaseDirectSoundBuffers");
    } else {
        log::Warn("HeadphoneBinauralFix: .pdata or prologue mismatch for Dac::releaseDirectSoundBuffers @ 0x%llX.",
                  static_cast<unsigned long long>(kAddrDacReleaseDsBuffers));
    }

    log::Info(
        "HeadphoneBinauralFix: installed (HrtfEncoder::Process=0x%llX, Send::Process=%s, SetSpeakerMode=%d, ReleaseDsBufs=%d).",
        static_cast<unsigned long long>(kAddrHrtfEncoderProcess),
        sendHookActive ? "0x14103C750" : "inactive",
        setModeOk ? 1 : 0,
        releaseBufsOk ? 1 : 0);
}

} // namespace ru::audio
