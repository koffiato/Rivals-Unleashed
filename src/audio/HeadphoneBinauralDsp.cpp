// SPDX-License-Identifier: MIT

#include "HeadphoneBinauralDsp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define RIVALS_AUDIO_USE_SSE2 1
#include <emmintrin.h>
#else
#define RIVALS_AUDIO_USE_SSE2 0
#endif

namespace RivalsAudio {

namespace {

static_assert(std::atomic<bool>::is_always_lock_free,
              "HeadphoneBinauralDsp::Reset requires lock-free std::atomic<bool>.");
static_assert(Hrir::kHrirLength == 64 && (Hrir::kHrirLength % 8) == 0,
              "SSE2 FIR kernel expects 64-tap HRIR tables (multiple of 8).");

constexpr std::array<float, Hrir::kHrirLength> ReverseHrir(
    const std::array<float, Hrir::kHrirLength>& h) noexcept
{
    std::array<float, Hrir::kHrirLength> rev{};
    for (int i = 0; i < Hrir::kHrirLength; ++i) {
        rev[static_cast<size_t>(i)] = h[static_cast<size_t>(Hrir::kHrirLength - 1 - i)];
    }
    return rev;
}

// Reversed 16-byte-aligned HRIR tables for strictly causal dot-product convolution:
//   y[i] = sum_{k=0}^{63} h[k] * x[i - k] = sum_{j=0}^{63} hRev[j] * buf[i + j]
// where buf[63 + i] = x[i] and hRev[j] = h[63 - j].
alignas(16) constexpr auto kHrir45IpsiRev    = ReverseHrir(Hrir::kHrir45Ipsi);
alignas(16) constexpr auto kHrir45ContraRev  = ReverseHrir(Hrir::kHrir45Contra);
alignas(16) constexpr auto kHrir110IpsiRev   = ReverseHrir(Hrir::kHrir110Ipsi);
alignas(16) constexpr auto kHrir110ContraRev = ReverseHrir(Hrir::kHrir110Contra);
alignas(16) constexpr auto kHrir150IpsiRev   = ReverseHrir(Hrir::kHrir150Ipsi);
alignas(16) constexpr auto kHrir150ContraRev = ReverseHrir(Hrir::kHrir150Contra);

#if RIVALS_AUDIO_USE_SSE2
class ScopedFtzDaz {
public:
    ScopedFtzDaz() noexcept
        : savedCsr_(_mm_getcsr())
    {
        // Enable Flush-To-Zero (bit 15 = 0x8000) and Denormals-Are-Zero (bit 6 = 0x0040).
        _mm_setcsr(savedCsr_ | _MM_FLUSH_ZERO_ON | 0x0040u);
    }

    ~ScopedFtzDaz() noexcept
    {
        _mm_setcsr(savedCsr_);
    }

    ScopedFtzDaz(const ScopedFtzDaz&) = delete;
    ScopedFtzDaz& operator=(const ScopedFtzDaz&) = delete;

private:
    unsigned int savedCsr_;
};
#endif

inline float SanitizeSample(float x) noexcept
{
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    return (std::fabs(x) < 1.0e-30f) ? 0.0f : x;
}

inline double FlushDenormalDouble(double x) noexcept
{
    if (!std::isfinite(x) || std::fabs(x) < 1.0e-25) {
        return 0.0;
    }
    return x;
}

inline float FlushDenormalFloat(float x) noexcept
{
    if (!std::isfinite(x) || std::fabs(x) < 1.0e-25f) {
        return 0.0f;
    }
    return x;
}

inline double RunBiquadDf2T(double x, double b0, double b1, double b2,
                            double a1, double a2, double& z1, double& z2) noexcept
{
    const double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
}

// Causal 64-tap FIR convolution accumulating into dst[0..numFrames-1].
// Every single output sample sums all 64 taps with zero lane truncation.
inline void ConvolveAccumulate(const float* firBuf, const float* hRevAligned,
                               float* dst, int numFrames) noexcept
{
#if RIVALS_AUDIO_USE_SSE2
    for (int i = 0; i < numFrames; ++i) {
        const float* src = firBuf + i;
        __m128 acc0 = _mm_setzero_ps();
        __m128 acc1 = _mm_setzero_ps();

        for (int j = 0; j < Hrir::kHrirLength; j += 8) {
            const __m128 x0 = _mm_loadu_ps(src + j);
            const __m128 h0 = _mm_load_ps(hRevAligned + j);
            acc0 = _mm_add_ps(acc0, _mm_mul_ps(x0, h0));

            const __m128 x1 = _mm_loadu_ps(src + j + 4);
            const __m128 h1 = _mm_load_ps(hRevAligned + j + 4);
            acc1 = _mm_add_ps(acc1, _mm_mul_ps(x1, h1));
        }

        acc0 = _mm_add_ps(acc0, acc1);
        const __m128 hi = _mm_movehl_ps(acc0, acc0);
        __m128 sum = _mm_add_ps(acc0, hi);
        const __m128 shuf = _mm_shuffle_ps(sum, sum, 1);
        sum = _mm_add_ss(sum, shuf);
        dst[i] += _mm_cvtss_f32(sum);
    }
#else
    for (int i = 0; i < numFrames; ++i) {
        const float* src = firBuf + i;
        float acc = 0.0f;
        for (int j = 0; j < Hrir::kHrirLength; ++j) {
            acc += src[j] * hRevAligned[j];
        }
        dst[i] += acc;
    }
#endif
}

inline float TransparentSoftClip(float x, float threshold, float headroom) noexcept
{
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    const float ax = std::fabs(x);
    if (ax < 1.0e-30f) {
        return 0.0f;
    }
    if (ax <= threshold) {
        return x;
    }
    const float shaped = threshold + headroom * std::tanh((ax - threshold) / headroom);
    const float bounded = (shaped > 1.0f) ? 1.0f : shaped;
    return (x >= 0.0f) ? bounded : -bounded;
}

} // namespace

HeadphoneBinauralDsp::HeadphoneBinauralDsp()
{
    ClearState();
    resetRequested_.store(false, std::memory_order_relaxed);
}

void HeadphoneBinauralDsp::Reset()
{
    // Lock-free, wait-free thread-safe reset request.
    // Applied synchronously at the start of the next Process() invocation.
    resetRequested_.store(true, std::memory_order_release);
}

void HeadphoneBinauralDsp::ClearState()
{
    for (int s = 0; s < kNumSpatialSpeakers; ++s) {
        SpeakerState& st = speakers_[s];
        st.lr4 = {};
        std::memset(st.itdBuf, 0, sizeof(st.itdBuf));
        st.itdWriteIdx = 0;
        std::memset(st.firBufIpsi, 0, sizeof(st.firBufIpsi));
        std::memset(st.firBufContra, 0, sizeof(st.firBufContra));
    }

    centerLr4_ = {};
    lfeLr4_    = {};

    std::memset(erBufL_, 0, sizeof(erBufL_));
    std::memset(erBufR_, 0, sizeof(erBufR_));
    erLpfStateL_ = 0.0f;
    erLpfStateR_ = 0.0f;
    erWriteIdx_  = 0;

    limiterEnv_  = 0.0f;

    std::memset(accL_, 0, sizeof(accL_));
    std::memset(accR_, 0, sizeof(accR_));
}

void HeadphoneBinauralDsp::ProcessSpeaker(SpeakerState& st, const float* in, int chunkFrames,
                                          int itdContraSamples,
                                          const float* hRevIpsi, const float* hRevContra,
                                          float* earIpsiAcc, float* earContraAcc)
{
    float* const dstIpsi   = st.firBufIpsi   + kHrirHistory;
    float* const dstContra = st.firBufContra + kHrirHistory;

    int wr = st.itdWriteIdx;

    // 1400 Hz 4th-order Linkwitz-Riley (LR4) split-band crossover:
    //   - Low band (< 1400 Hz) receives the contralateral per-ear ITD pre-delay.
    //   - High band (> 1400 Hz) receives ZERO ITD pre-delay (eliminating HF comb filtering).
    //   - Ipsilateral ear has 0-sample delay on both bands -> exact 0.000 dB flat all-pass sum.
    for (int i = 0; i < chunkFrames; ++i) {
        const double x = (in != nullptr) ? static_cast<double>(SanitizeSample(in[i])) : 0.0;

        const double lpStage1 = RunBiquadDf2T(x, kLr4LpB0, kLr4LpB1, kLr4LpB2,
                                              kLr4A1, kLr4A2, st.lr4.lp1.z1, st.lr4.lp1.z2);
        const double lp = RunBiquadDf2T(lpStage1, kLr4LpB0, kLr4LpB1, kLr4LpB2,
                                        kLr4A1, kLr4A2, st.lr4.lp2.z1, st.lr4.lp2.z2);

        const double hpStage1 = RunBiquadDf2T(x, kLr4HpB0, kLr4HpB1, kLr4HpB2,
                                              kLr4A1, kLr4A2, st.lr4.hp1.z1, st.lr4.hp1.z2);
        const double hp = RunBiquadDf2T(hpStage1, kLr4HpB0, kLr4HpB1, kLr4HpB2,
                                        kLr4A1, kLr4A2, st.lr4.hp2.z1, st.lr4.hp2.z2);

        const float lpF = static_cast<float>(lp);
        const float hpF = static_cast<float>(hp);

        st.itdBuf[wr] = lpF;
        const float lpContra = st.itdBuf[(wr - itdContraSamples) & kItdBufMask];
        wr = (wr + 1) & kItdBufMask;

        dstIpsi[i]   = lpF + hpF;
        dstContra[i] = lpContra + hpF;
    }

    st.itdWriteIdx = wr;

    // Flush any subnormal biquad states at chunk boundary.
    st.lr4.lp1.z1 = FlushDenormalDouble(st.lr4.lp1.z1);
    st.lr4.lp1.z2 = FlushDenormalDouble(st.lr4.lp1.z2);
    st.lr4.lp2.z1 = FlushDenormalDouble(st.lr4.lp2.z1);
    st.lr4.lp2.z2 = FlushDenormalDouble(st.lr4.lp2.z2);
    st.lr4.hp1.z1 = FlushDenormalDouble(st.lr4.hp1.z1);
    st.lr4.hp1.z2 = FlushDenormalDouble(st.lr4.hp1.z2);
    st.lr4.hp2.z1 = FlushDenormalDouble(st.lr4.hp2.z1);
    st.lr4.hp2.z2 = FlushDenormalDouble(st.lr4.hp2.z2);

    // Strictly causal 64-tap minimum-phase HRIR convolution into both ears.
    ConvolveAccumulate(st.firBufIpsi,   hRevIpsi,   earIpsiAcc,   chunkFrames);
    ConvolveAccumulate(st.firBufContra, hRevContra, earContraAcc, chunkFrames);

    // Preserve last (kHrirLength - 1) input samples for seamless block continuity.
    std::memmove(st.firBufIpsi,   st.firBufIpsi   + chunkFrames,
                 static_cast<size_t>(kHrirHistory) * sizeof(float));
    std::memmove(st.firBufContra, st.firBufContra + chunkFrames,
                 static_cast<size_t>(kHrirHistory) * sizeof(float));
}

void HeadphoneBinauralDsp::ProcessChunk(const float* inFL,  const float* inC,  const float* inFR,
                                        const float* inRL,  const float* inRR,
                                        const float* inFRL, const float* inFRR,
                                        const float* inLFE,
                                        const float* dryAddL, const float* dryAddR,
                                        float* outL, float* outR, int chunkFrames)
{
    std::memset(accL_, 0, static_cast<size_t>(chunkFrames) * sizeof(float));
    std::memset(accR_, 0, static_cast<size_t>(chunkFrames) * sizeof(float));

    // 1. Center (0 deg): 1400 Hz LR4 phase-matched all-pass (-6.02 dB / 0.5000f, 0.000 dB flat,
    //    0 ms ITD), phase-aligned with FL/FR through the crossover so C + FL/FR panning sums
    //    constructively without midrange cancellation. Always stepped so tails decay cleanly.
    for (int i = 0; i < chunkFrames; ++i) {
        const double x = (inC != nullptr) ? static_cast<double>(SanitizeSample(inC[i])) : 0.0;
        const double lp1 = RunBiquadDf2T(x, kLr4LpB0, kLr4LpB1, kLr4LpB2,
                                         kLr4A1, kLr4A2, centerLr4_.lp1.z1, centerLr4_.lp1.z2);
        const double lp  = RunBiquadDf2T(lp1, kLr4LpB0, kLr4LpB1, kLr4LpB2,
                                         kLr4A1, kLr4A2, centerLr4_.lp2.z1, centerLr4_.lp2.z2);
        const double hp1 = RunBiquadDf2T(x, kLr4HpB0, kLr4HpB1, kLr4HpB2,
                                         kLr4A1, kLr4A2, centerLr4_.hp1.z1, centerLr4_.hp1.z2);
        const double hp  = RunBiquadDf2T(hp1, kLr4HpB0, kLr4HpB1, kLr4HpB2,
                                         kLr4A1, kLr4A2, centerLr4_.hp2.z1, centerLr4_.hp2.z2);
        const float c = static_cast<float>(lp + hp) * Hrir::kCenterGain;
        accL_[i] += c;
        accR_[i] += c;
    }
    centerLr4_.lp1.z1 = FlushDenormalDouble(centerLr4_.lp1.z1);
    centerLr4_.lp1.z2 = FlushDenormalDouble(centerLr4_.lp1.z2);
    centerLr4_.lp2.z1 = FlushDenormalDouble(centerLr4_.lp2.z1);
    centerLr4_.lp2.z2 = FlushDenormalDouble(centerLr4_.lp2.z2);
    centerLr4_.hp1.z1 = FlushDenormalDouble(centerLr4_.hp1.z1);
    centerLr4_.hp1.z2 = FlushDenormalDouble(centerLr4_.hp1.z2);
    centerLr4_.hp2.z1 = FlushDenormalDouble(centerLr4_.hp2.z1);
    centerLr4_.hp2.z2 = FlushDenormalDouble(centerLr4_.hp2.z2);

    // 2. LFE: bypasses HRTF FIR and routes through the same 1400 Hz LR4 phase-matched all-pass
    //    (-9.03 dB / 0.3536f, 0.000 dB flat) into L & R for constructive low-end summing.
    for (int i = 0; i < chunkFrames; ++i) {
        const double x = (inLFE != nullptr) ? static_cast<double>(SanitizeSample(inLFE[i])) : 0.0;
        const double lp1 = RunBiquadDf2T(x, kLr4LpB0, kLr4LpB1, kLr4LpB2,
                                         kLr4A1, kLr4A2, lfeLr4_.lp1.z1, lfeLr4_.lp1.z2);
        const double lp  = RunBiquadDf2T(lp1, kLr4LpB0, kLr4LpB1, kLr4LpB2,
                                         kLr4A1, kLr4A2, lfeLr4_.lp2.z1, lfeLr4_.lp2.z2);
        const double hp1 = RunBiquadDf2T(x, kLr4HpB0, kLr4HpB1, kLr4HpB2,
                                         kLr4A1, kLr4A2, lfeLr4_.hp1.z1, lfeLr4_.hp1.z2);
        const double hp  = RunBiquadDf2T(hp1, kLr4HpB0, kLr4HpB1, kLr4HpB2,
                                         kLr4A1, kLr4A2, lfeLr4_.hp2.z1, lfeLr4_.hp2.z2);
        const float lfe = static_cast<float>(lp + hp) * Hrir::kLfeGain;
        accL_[i] += lfe;
        accR_[i] += lfe;
    }
    lfeLr4_.lp1.z1 = FlushDenormalDouble(lfeLr4_.lp1.z1);
    lfeLr4_.lp1.z2 = FlushDenormalDouble(lfeLr4_.lp1.z2);
    lfeLr4_.lp2.z1 = FlushDenormalDouble(lfeLr4_.lp2.z1);
    lfeLr4_.lp2.z2 = FlushDenormalDouble(lfeLr4_.lp2.z2);
    lfeLr4_.hp1.z1 = FlushDenormalDouble(lfeLr4_.hp1.z1);
    lfeLr4_.hp1.z2 = FlushDenormalDouble(lfeLr4_.hp1.z2);
    lfeLr4_.hp2.z1 = FlushDenormalDouble(lfeLr4_.hp2.z1);
    lfeLr4_.hp2.z2 = FlushDenormalDouble(lfeLr4_.hp2.z2);

    // 3. Six horizontal planar virtual speakers (+/-45, +/-110, +/-150 deg) with 1400 Hz LR4
    //    split-band ITD/pinna crossover on every speaker (zero HF comb filtering on rear beds).
    //    Left-side speakers (FL, RL, FRL): ipsi -> L, contra -> R.
    //    Right-side speakers (FR, RR, FRR): ipsi -> R, contra -> L.
    ProcessSpeaker(speakers_[0], inFL,  chunkFrames, Hrir::kItdDelay45,
                   kHrir45IpsiRev.data(),  kHrir45ContraRev.data(),  accL_, accR_);
    ProcessSpeaker(speakers_[1], inFR,  chunkFrames, Hrir::kItdDelay45,
                   kHrir45IpsiRev.data(),  kHrir45ContraRev.data(),  accR_, accL_);
    ProcessSpeaker(speakers_[2], inRL,  chunkFrames, Hrir::kItdDelay110,
                   kHrir110IpsiRev.data(), kHrir110ContraRev.data(), accL_, accR_);
    ProcessSpeaker(speakers_[3], inRR,  chunkFrames, Hrir::kItdDelay110,
                   kHrir110IpsiRev.data(), kHrir110ContraRev.data(), accR_, accL_);
    ProcessSpeaker(speakers_[4], inFRL, chunkFrames, Hrir::kItdDelay150,
                   kHrir150IpsiRev.data(), kHrir150ContraRev.data(), accL_, accR_);
    ProcessSpeaker(speakers_[5], inFRR, chunkFrames, Hrir::kItdDelay150,
                   kHrir150IpsiRev.data(), kHrir150ContraRev.data(), accR_, accL_);

    // 4. Subtle decorrelated early-reflection externalizer on surround channels (RL/RR/FRL/FRR).
    //    Pure feedforward (zero feedback / zero metallic ringing), 1-pole LPF @ 4.0 kHz,
    //    4 mutually-prime tap delays (9.60, 10.90, 13.15, 14.98 ms).
    int erWr = erWriteIdx_;
    float lpfL = erLpfStateL_;
    float lpfR = erLpfStateR_;
    for (int i = 0; i < chunkFrames; ++i) {
        const float rl  = (inRL  != nullptr) ? SanitizeSample(inRL[i])  : 0.0f;
        const float rr  = (inRR  != nullptr) ? SanitizeSample(inRR[i])  : 0.0f;
        const float frl = (inFRL != nullptr) ? SanitizeSample(inFRL[i]) : 0.0f;
        const float frr = (inFRR != nullptr) ? SanitizeSample(inFRR[i]) : 0.0f;

        const float surrL = 0.5f * (rl + frl);
        const float surrR = 0.5f * (rr + frr);

        lpfL = kErLpfB * surrL + kErLpfA * lpfL;
        lpfR = kErLpfB * surrR + kErLpfA * lpfR;

        erBufL_[erWr] = lpfL;
        erBufR_[erWr] = lpfR;

        const float erOutL = kErGainIpsi  * erBufL_[(erWr - kErTapIpsiL)  & kErBufMask]
                           + kErGainXFeed * erBufR_[(erWr - kErTapXFeedL) & kErBufMask];
        const float erOutR = kErGainIpsi  * erBufR_[(erWr - kErTapIpsiR)  & kErBufMask]
                           + kErGainXFeed * erBufL_[(erWr - kErTapXFeedR) & kErBufMask];

        accL_[i] += erOutL;
        accR_[i] += erOutR;

        erWr = (erWr + 1) & kErBufMask;
    }
    erWriteIdx_  = erWr;
    erLpfStateL_ = FlushDenormalFloat(lpfL);
    erLpfStateR_ = FlushDenormalFloat(lpfR);

    // 5. Optional post-binaural / pre-soft-clip dry stereo summing (Tier 2 non-diegetic bypass).
    if (dryAddL != nullptr) {
        for (int i = 0; i < chunkFrames; ++i) {
            accL_[i] += SanitizeSample(dryAddL[i]);
        }
    }
    if (dryAddR != nullptr) {
        for (int i = 0; i < chunkFrames; ++i) {
            accR_[i] += SanitizeSample(dryAddR[i]);
        }
    }

    // 6. Zero-latency stereo-linked peak-envelope limiter (0.92 ceiling, 60 ms smooth release)
    //    + C^2 safety soft-clipper (T = 0.95) keeping wet + dry peaks strictly within [-1.0, +1.0].
    float limEnv = limiterEnv_;
    for (int i = 0; i < chunkFrames; ++i) {
        const float rawL = SanitizeSample(accL_[i]);
        const float rawR = SanitizeSample(accR_[i]);
        const float peak = std::max(std::fabs(rawL), std::fabs(rawR));

        const float decayed = limEnv * kLimiterReleaseCoeff;
        limEnv = (peak > decayed) ? peak : decayed;

        const float gain = (limEnv <= kLimiterCeiling) ? 1.0f : (kLimiterCeiling / limEnv);

        outL[i] = TransparentSoftClip(rawL * gain, kSoftClipThreshold, kSoftClipHeadroom);
        outR[i] = TransparentSoftClip(rawR * gain, kSoftClipThreshold, kSoftClipHeadroom);
    }
    limiterEnv_ = FlushDenormalFloat(limEnv);
}

void HeadphoneBinauralDsp::Process(const float* const* chPtrs, int numChannels,
                                   float* outL, float* outR, int numFrames,
                                   const float* dryAddL, const float* dryAddR)
{
    if (outL == nullptr || outR == nullptr || numFrames <= 0) {
        return;
    }

#if RIVALS_AUDIO_USE_SSE2
    const ScopedFtzDaz ftzGuard;
#endif

    if (resetRequested_.exchange(false, std::memory_order_acquire)) {
        ClearState();
    }

    if ((chPtrs == nullptr || numChannels <= 0) && dryAddL == nullptr && dryAddR == nullptr) {
        std::memset(outL, 0, static_cast<size_t>(numFrames) * sizeof(float));
        std::memset(outR, 0, static_cast<size_t>(numFrames) * sizeof(float));
        return;
    }

    // Map EAAudioCore planar speaker order for 8ch / 6ch / 4ch / 2ch / 1ch.
    const float* baseFL  = nullptr;
    const float* baseC   = nullptr;
    const float* baseFR  = nullptr;
    const float* baseRL  = nullptr;
    const float* baseRR  = nullptr;
    const float* baseFRL = nullptr;
    const float* baseFRR = nullptr;
    const float* baseLFE = nullptr;

    if (chPtrs != nullptr && numChannels > 0) {
        if (numChannels >= 8) {
            // 7.1: 0=FL, 1=C, 2=FR, 3=RL, 4=RR, 5=FRL, 6=FRR, 7=LFE
            baseFL  = chPtrs[0];
            baseC   = chPtrs[1];
            baseFR  = chPtrs[2];
            baseRL  = chPtrs[3];
            baseRR  = chPtrs[4];
            baseFRL = chPtrs[5];
            baseFRR = chPtrs[6];
            baseLFE = chPtrs[7];
        } else if (numChannels == 6) {
            // 5.1: 0=FL, 1=C, 2=FR, 3=RL, 4=RR, 5=LFE
            baseFL  = chPtrs[0];
            baseC   = chPtrs[1];
            baseFR  = chPtrs[2];
            baseRL  = chPtrs[3];
            baseRR  = chPtrs[4];
            baseLFE = chPtrs[5];
        } else if (numChannels == 4) {
            // Quad: 0=FL, 1=FR, 2=RL, 3=RR
            baseFL = chPtrs[0];
            baseFR = chPtrs[1];
            baseRL = chPtrs[2];
            baseRR = chPtrs[3];
        } else if (numChannels >= 2) {
            // Stereo (and safe fallback for 3/5/7): 0=FL, 1=FR (+ 2=C if odd >= 3)
            if (numChannels == 3) {
                baseFL = chPtrs[0];
                baseC  = chPtrs[1];
                baseFR = chPtrs[2];
            } else if (numChannels == 5) {
                baseFL = chPtrs[0];
                baseC  = chPtrs[1];
                baseFR = chPtrs[2];
                baseRL = chPtrs[3];
                baseRR = chPtrs[4];
            } else if (numChannels == 7) {
                baseFL  = chPtrs[0];
                baseC   = chPtrs[1];
                baseFR  = chPtrs[2];
                baseRL  = chPtrs[3];
                baseRR  = chPtrs[4];
                baseFRL = chPtrs[5];
                baseFRR = chPtrs[6];
            } else {
                baseFL = chPtrs[0];
                baseFR = chPtrs[1];
            }
        } else {
            // Mono: route to flat Center (0 deg).
            baseC = chPtrs[0];
        }
    }

    int offset = 0;
    while (offset < numFrames) {
        const int chunk = std::min(kBlockSize, numFrames - offset);
        ProcessChunk(
            (baseFL  != nullptr) ? (baseFL  + offset) : nullptr,
            (baseC   != nullptr) ? (baseC   + offset) : nullptr,
            (baseFR  != nullptr) ? (baseFR  + offset) : nullptr,
            (baseRL  != nullptr) ? (baseRL  + offset) : nullptr,
            (baseRR  != nullptr) ? (baseRR  + offset) : nullptr,
            (baseFRL != nullptr) ? (baseFRL + offset) : nullptr,
            (baseFRR != nullptr) ? (baseFRR + offset) : nullptr,
            (baseLFE != nullptr) ? (baseLFE + offset) : nullptr,
            (dryAddL != nullptr) ? (dryAddL + offset) : nullptr,
            (dryAddR != nullptr) ? (dryAddR + offset) : nullptr,
            outL + offset,
            outR + offset,
            chunk);
        offset += chunk;
    }
}

} // namespace RivalsAudio
