// SPDX-License-Identifier: MIT
#pragma once

#include "HeadphoneBinauralHrir.h"

#include <atomic>
#include <cstdint>

namespace RivalsAudio {

// Standalone Planar-7.1 binaural DSP engine for Need for Speed: Rivals.
//
// Models Criterion's Planar-7.1 binaural architecture:
//   - Causal 64-tap @ 48 kHz SSE2/scalar FIR convolution using diffuse-field-
//     equalized minimum-phase HRIRs derived from SADIE II Subject D1 (Neumann
//     KU100, native 48 kHz, Apache 2.0 via OpenAL Soft) at +/-45, 0, +/-110,
//     +/-150 deg (matching Unbound BM[6] + Rivals IrReverb/WallTracker front
//     stage), calibrated to EA Rivals' exact MODE_STEREO headroom (-7.48 dB avg).
//   - Center (ch1, 0 deg): 1400 Hz LR4 phase-matched all-pass (-6.02 dB /
//     0.5000f, 0.000 dB flat magnitude, 0 ms ITD), phase-aligned with FL/FR
//     through the crossover so C + FL/FR panning has zero midrange cancellation.
//   - 1400 Hz 4th-order Linkwitz-Riley (LR4) split-band crossover: applies
//     per-ear ITD pre-delay ONLY to the < 1400 Hz low band; feeds the > 1400 Hz
//     high band directly into the HRIR FIR with zero ITD pre-delay.
//   - LFE (ch7 in 8ch, ch5 in 6ch): bypasses HRTF FIR and routes through the
//     same 1400 Hz LR4 phase-matched all-pass (-9.03 dB / 0.3536f, 0.000 dB
//     flat) into both outL and outR for constructive low-end summing.
//   - Subtle 4-tap low-passed (4 kHz) decorrelated early-reflection externalizer
//     on surround channels (RL/RR/FRL/FRR) with zero feedback / zero ringing.
//   - Zero-latency stereo-linked peak-envelope limiter (0.92 ceiling, 60 ms
//     smooth release, bit-exact 0% THD identity <= 0.92) + C^2 safety soft-
//     clipper (T = 0.95, strictly bounded within [-1.0, +1.0]).
//   - Zero heap allocations inside Process(), denormal/NaN-safe, and lock-free
//     thread-safe Reset().
class HeadphoneBinauralDsp {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kBlockSize  = 256;
    static constexpr int kNumInputChannels = 8; // 0=FL, 1=C, 2=FR, 3=RL, 4=RR, 5=FRL, 6=FRR, 7=LFE

    // Static LR4 1400 Hz @ 48 kHz biquad coefficients (publicly inspectable for verification).
    static constexpr double kCrossoverHz = 1400.0;
    static constexpr double kLr4LpB0 = 0.0074168155459040522;
    static constexpr double kLr4LpB1 = 0.014833631091808104;
    static constexpr double kLr4LpB2 = 0.0074168155459040522;
    static constexpr double kLr4HpB0 = 0.87843264443541547;
    static constexpr double kLr4HpB1 = -1.7568652888708309;
    static constexpr double kLr4HpB2 = 0.87843264443541547;
    static constexpr double kLr4A1   = -1.7420316577790227;
    static constexpr double kLr4A2   = 0.77169891996263895;

    HeadphoneBinauralDsp();

    // Thread-safe, lock-free state reset (takes effect at the start of the next Process call).
    void Reset();

    // Processes numFrames samples from chPtrs[0..numChannels-1] into stereo outL/outR.
    // Supports 8ch (7.1), 6ch (5.1, ch5=LFE), 4ch (quad), 2ch (stereo), and 1ch (mono).
    // Optional dryAddL/dryAddR buffers (e.g., bypassed non-diegetic stereo Music/UI/VO)
    // are sanitized and summed post-binaural / pre-soft-clip so the C^2 limiter acts
    // once cleanly on wet + dry. Passing nullptr is bit-identical to wet-only processing.
    // Safe for arbitrary numFrames (internally chunked to kBlockSize) and in-place aliasing.
    void Process(const float* const* chPtrs, int numChannels,
                 float* outL, float* outR, int numFrames,
                 const float* dryAddL = nullptr,
                 const float* dryAddR = nullptr);

private:
    static constexpr int kNumSpatialSpeakers = 6; // FL, FR, RL, RR, FRL, FRR
    static constexpr int kHrirLen            = Hrir::kHrirLength;
    static constexpr int kHrirHistory        = kHrirLen - 1;
    static constexpr int kFirBufSize         = ((kHrirHistory + kBlockSize + 15) / 16) * 16;
    static constexpr int kItdBufSize         = 64;
    static constexpr int kItdBufMask         = kItdBufSize - 1;

    // Early-reflection externalizer parameters (RL/RR/FRL/FRR only, zero feedback, zero FL/FR ER).
    // 4 mutually-prime tap delays: 461 (9.60 ms), 523 (10.90 ms), 631 (13.15 ms), 719 (14.98 ms).
    // 1-pole air-absorption LPF @ 4.0 kHz; gains (+0.062 ipsi / -0.080 xfeed on 0.5*(RL+FRL) and
    // 0.5*(RR+FRR)) sit ~-21.6 dB below RL direct sound — subtle externalization with zero boxiness.
    static constexpr int   kErBufSize   = 1024;
    static constexpr int   kErBufMask   = kErBufSize - 1;
    static constexpr int   kErTapIpsiL  = 461;
    static constexpr int   kErTapIpsiR  = 523;
    static constexpr int   kErTapXFeedL = 719; // R_surr -> L ear
    static constexpr int   kErTapXFeedR = 631; // L_surr -> R ear
    static constexpr float kErGainIpsi  = +0.062f;
    static constexpr float kErGainXFeed = -0.080f;
    static constexpr float kErLpfA      = 0.592384847f; // exp(-2*pi*4000/48000)
    static constexpr float kErLpfB      = 0.407615153f; // 1 - kErLpfA

    // Zero-latency stereo-linked peak-envelope limiter + C^2 safety soft-clipper.
    static constexpr float kLimiterCeiling      = 0.92f;
    static constexpr float kLimiterReleaseCoeff = 0.99965284f; // exp(-1 / (0.060 * 48000))
    static constexpr float kSoftClipThreshold   = 0.95f;
    static constexpr float kSoftClipHeadroom    = 1.0f - kSoftClipThreshold;

    struct BiquadState {
        double z1 = 0.0;
        double z2 = 0.0;
    };

    struct Lr4AllPassState {
        BiquadState lp1;
        BiquadState lp2;
        BiquadState hp1;
        BiquadState hp2;
    };

    struct SpeakerState {
        Lr4AllPassState lr4;

        float itdBuf[kItdBufSize] = {};
        int   itdWriteIdx         = 0;

        float firBufIpsi[kFirBufSize]   = {};
        float firBufContra[kFirBufSize] = {};
    };

    void ClearState();
    void ProcessChunk(const float* inFL,  const float* inC,  const float* inFR,
                      const float* inRL,  const float* inRR,
                      const float* inFRL, const float* inFRR,
                      const float* inLFE,
                      const float* dryAddL, const float* dryAddR,
                      float* outL, float* outR, int chunkFrames);

    void ProcessSpeaker(SpeakerState& st, const float* in, int chunkFrames,
                        int itdContraSamples,
                        const float* hRevIpsi, const float* hRevContra,
                        float* earIpsiAcc, float* earContraAcc);

    std::atomic<bool> resetRequested_{false};

    SpeakerState    speakers_[kNumSpatialSpeakers];
    Lr4AllPassState centerLr4_;
    Lr4AllPassState lfeLr4_;

    // Surround early-reflection externalizer state.
    float erBufL_[kErBufSize] = {};
    float erBufR_[kErBufSize] = {};
    float erLpfStateL_        = 0.0f;
    float erLpfStateR_        = 0.0f;
    int   erWriteIdx_         = 0;

    // Stereo-linked peak-envelope limiter state.
    float limiterEnv_ = 0.0f;

    // Per-chunk stereo accumulation buffers (ensures in-place aliasing safety).
    float accL_[kBlockSize] = {};
    float accR_[kBlockSize] = {};
};

} // namespace RivalsAudio
