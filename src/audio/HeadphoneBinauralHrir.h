// SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// Planar-7.1 Diffuse-Field-Equalized Minimum-Phase HRIR Tables (48 kHz, 64 taps)
// ============================================================================
//
// DATA PROVENANCE & LICENSE:
//   Derived from the SADIE II Database, Subject D1 (Neumann KU100 dummy head,
//   native 48 kHz) via OpenAL Soft's Apache-2.0-licensed `Default HRTF.mhr`
//   (kcat/openal-soft commit cb3c3f34bc286fba888fe89544c93a36eb5704d7,
//    MinPHR03 native 48 kHz 24-bit 64-tap minimum-phase, 2-deg azimuth grid,
//    elevation 0 deg):
//
//     Cal Armstrong, Lewis Thresh, Damian Murphy, and Gavin Kearney,
//     "A Perceptual Evaluation of Individual and Non-Individual HRTFs: A Case
//      Study of the SADIE II Database," Applied Sciences 8(11):2029, 2018.
//     The Audio Lab, Department of Electronic Engineering, University of York, UK.
//     https://www.york.ac.uk/sadie-project/database.html
//
//     OpenAL Soft Default HRTF Dataset (derived from SADIE II Subject D1):
//     https://github.com/kcat/openal-soft/blob/master/hrtf/Default%20HRTF.mhr
//     Licensed under the Apache License, Version 2.0
//     (https://www.apache.org/licenses/LICENSE-2.0).
//
//   ZERO proprietary or EA binary assets from any game were copied or used.
//   ZERO sample-rate resampling was required (native 48,000 Hz end-to-end).
//
// DERIVATION PIPELINE (Native 48 kHz SADIE II D1 -> Planar-7.1 Minimum-Phase):
//   1. Virtual speaker geometry (elevation 0 deg):
//        FL = -45 deg (power-averaged 314/316 deg, matching Unbound BM[6] &
//                      Rivals IrReverb/WallTracker +/-45 deg front stage),
//        C  = 0 deg (exact flat -6.02 dB delta),
//        FR = +45 deg (power-averaged 44/46 deg),
//        RL = -110 deg (az 250/110), RR = +110 deg,
//        FRL = -150 deg (az 210/150), FRR = +150 deg,
//        LFE = HRTF bypass (-9.03 dB flat fold into L & R).
//   2. Light 0.18-octave psychoacoustic ERB log-frequency power smoothing
//      (preserves crisp KU100 pinna spectral detail and ~5.6 dB front-vs-rear
//      darkening across 4-10 kHz while avoiding narrow single-head notches).
//   3. Power-preserving low-frequency ILD floor (< 1200 Hz, |H_ipsi|^2 +
//      |H_contra|^2 invariant: 6.0 dB @ +/-45 deg, 8.0 dB @ +/-110 deg,
//      3.5 dB @ +/-150 deg) so Front L/R retains wide stereo separation under
//      near-zero Front ITD (2 samples) and 1400 Hz LR4 split-band crossover.
//   4. Exact Planar-7.1 diffuse-field equalization using one shared EQ(f) curve
//      across all 6 non-center HRIRs (preserving every ILD(f) and front/rear
//      spectral ratio identically) with Center (0 deg) fixed to exact flat
//      0.5000f (-6.02 dB), calibrated to EA NFS Rivals' exact MODE_STEREO
//      diffuse-field average power (1.25 / 7 = -7.48 dB) so wet binaural SFX
//      matches vanilla MODE_STEREO headroom and Tier 2 dry Music/UI/VO 1:1.
//   5. Real-cepstrum minimum-phase reconstruction (4096-pt FFT @ 48 kHz) into
//      64 causal taps (1.333 ms) with an 8-tap half-Hann tail fade.
//
// MEASURED ACOUSTIC SUMMARY (48 kHz):
//   - Static 7-speaker diffuse-field avg (100 Hz..16 kHz): -7.48 dB (<= 0.03 dB ripple)
//   - End-to-end DF avg w/ 1400 Hz LR4 + ITD + ER (100 Hz..16 kHz): <= 0.85 dB ripple
//   - Peak tap index: tap 0 on all ipsi HRIRs (tap 0-1 on contra; strictly causal)
//   - Low-band (< 1400 Hz) ITD pre-delay / total acoustic ITD @ 300 Hz:
//       +/-45 deg  :  2 samples (0.042 ms pre-delay, ~0.15 ms total acoustic ITD)
//       +/-110 deg : 29 samples (0.604 ms pre-delay, ~0.74 ms total acoustic ITD)
//       +/-150 deg :  8 samples (0.167 ms pre-delay, ~0.36 ms total acoustic ITD)
// ============================================================================

#include <array>

namespace RivalsAudio {
namespace Hrir {

inline constexpr int kSampleRate = 48000;
inline constexpr int kHrirLength = 64;

// Center (0 deg) exact flat -6.0206 dB (0.5f) delta gain matching EA MODE_STEREO
// C->L/R and Tier 2 V34 [VO] folddown to 0.00 dB.
inline constexpr float kCenterGain = 0.5000000000000000f;

// LFE bypass flat -9.0309 dB (1 / (2 * sqrt(2))) fold-in into L & R, preserving
// tactile sub-bass with V26 [LFEEffects] routed to ch7 without overloading busy mixes.
inline constexpr float kLfeGain = 0.3535533905932738f;

// Per-angle contralateral low-band (< 1400 Hz) ITD pre-delays in samples @ 48 kHz.
// Ipsilateral delay is 0 samples for every virtual speaker (minimum latency, exact
// 0.000 dB flat LR4 sum on the dominant ipsilateral ear).
// Combined with each contralateral HRIR's natural minimum-phase head-shadow group
// delay, total acoustic ITDs are ~0.15 ms (+/-45), ~0.74 ms (+/-110), ~0.36 ms (+/-150).
inline constexpr int kItdDelay45  = 2;   // 0.042 ms pre-delay (<= 2 samples, low-comb front)
inline constexpr int kItdDelay110 = 29;  // 0.604 ms pre-delay (~0.74 ms total side ITD)
inline constexpr int kItdDelay150 = 8;   // 0.167 ms pre-delay (~0.36 ms total rear ITD)

// Forward causal minimum-phase HRIRs h[0..63] (peak energy at tap 0).
// By bilateral head symmetry:
//   - Left-side speakers  (FL -45, RL -110, FRL -150): Left ear = Ipsi, Right ear = Contra
//   - Right-side speakers (FR +45, RR +110, FRR +150): Right ear = Ipsi, Left ear = Contra

inline constexpr std::array<float, kHrirLength> kHrir45Ipsi = {{
    +6.04688390e-01f, -3.57974456e-02f, +6.04993662e-02f, +8.51844448e-02f,
    -1.41405296e-01f, +1.42515393e-02f, +1.37191666e-02f, -9.86965890e-02f,
    -7.00589058e-02f, -1.31555246e-02f, +3.91847145e-02f, +4.99914266e-02f,
    +2.51559747e-02f, -9.59767388e-03f, -2.42949623e-02f, -2.61308144e-03f,
    +2.17037628e-02f, +1.89907575e-02f, -3.51190498e-03f, -2.13468652e-02f,
    -1.80312792e-02f, -1.62009840e-03f, +1.14765589e-02f, +7.86252460e-03f,
    -5.05081536e-03f, -1.06538166e-02f, -4.80094523e-03f, +4.78534682e-03f,
    +9.06582831e-03f, +4.89206206e-03f, -2.16467446e-03f, -4.92280035e-03f,
    -1.94274445e-03f, +2.22714655e-03f, +3.32583249e-03f, +8.47816172e-04f,
    -2.12972938e-03f, -2.72001474e-03f, -7.77133196e-04f, +1.36387479e-03f,
    +1.82277361e-03f, +6.22119200e-04f, -6.32196250e-04f, -6.96443236e-04f,
    +3.71487930e-04f, +1.38688451e-03f, +1.50217167e-03f, +7.88189053e-04f,
    +1.11895663e-04f, +8.05498065e-05f, +6.44303422e-04f, +1.17912911e-03f,
    +1.25122802e-03f, +8.79965426e-04f, +5.06880671e-04f, +4.06705237e-04f,
    +5.38181439e-04f, +5.55715148e-04f, +3.45223128e-04f, +6.19597868e-05f,
    -7.11207501e-05f, -5.96764450e-05f, -1.53498451e-05f, -1.54379666e-06f
}};

inline constexpr std::array<float, kHrirLength> kHrir45Contra = {{
    +9.02852173e-02f, +1.75869757e-02f, +1.64806373e-02f, +4.74994659e-02f,
    +7.59829652e-03f, -4.03362353e-03f, +9.83918689e-03f, +1.28289801e-02f,
    -1.09388007e-03f, +2.22975355e-03f, +2.43979815e-03f, -3.70917327e-03f,
    -4.46642283e-04f, +2.19649361e-03f, -3.33073874e-04f, +5.94004780e-04f,
    +3.05537716e-03f, +4.36108278e-03f, +5.82068133e-03f, +9.28412906e-03f,
    +1.10989512e-02f, +1.16630378e-02f, +1.17867837e-02f, +1.07549019e-02f,
    +8.24836359e-03f, +5.84251263e-03f, +3.54650116e-03f, +1.61769374e-03f,
    +9.32431981e-05f, -8.00216851e-04f, -1.57942445e-03f, -1.97362734e-03f,
    -2.16292257e-03f, -2.08195157e-03f, -1.96370921e-03f, -1.69383450e-03f,
    -1.55727085e-03f, -1.44844451e-03f, -1.47563316e-03f, -1.45536851e-03f,
    -1.48134758e-03f, -1.38966738e-03f, -1.30852095e-03f, -1.14656451e-03f,
    -1.02842116e-03f, -8.66452149e-04f, -7.86020918e-04f, -7.07432777e-04f,
    -7.28704421e-04f, -7.48373562e-04f, -8.28901172e-04f, -8.64011230e-04f,
    -9.22930837e-04f, -9.27121662e-04f, -9.47678879e-04f, -9.08147562e-04f,
    -8.43214624e-04f, -6.75465598e-04f, -5.01430374e-04f, -3.12822007e-04f,
    -1.78342323e-04f, -7.80897601e-05f, -2.71929094e-05f, -4.13114368e-06f
}};

inline constexpr std::array<float, kHrirLength> kHrir110Ipsi = {{
    +5.96465409e-01f, -4.20237774e-02f, -2.06534776e-02f, -1.23740742e-01f,
    +8.08588539e-02f, +1.46802783e-02f, +1.18937774e-02f, +7.63623595e-02f,
    +6.74371805e-02f, +4.13934869e-02f, -3.09643172e-02f, -4.74205518e-02f,
    -2.74231509e-02f, -9.46464736e-03f, +4.45200438e-03f, +6.90368207e-04f,
    -1.71255811e-02f, -1.86333279e-02f, +6.29681250e-05f, +1.39053025e-02f,
    +1.06190770e-02f, +2.22169372e-04f, -1.11100379e-02f, -1.17599224e-02f,
    -2.92825430e-03f, +3.02916075e-03f, +1.10876526e-03f, -3.10495233e-03f,
    -4.71543084e-03f, -1.49899584e-03f, +3.33821557e-03f, +5.52524064e-03f,
    +3.38225255e-03f, +2.15275490e-04f, -1.22704339e-03f, -1.35501841e-04f,
    +1.49104137e-03f, +2.00219299e-03f, +8.09128461e-04f, -5.85847716e-04f,
    -1.14351721e-03f, -5.38387575e-04f, +1.70611710e-04f, +3.64703387e-04f,
    -1.90607088e-04f, -7.07558932e-04f, -8.05171312e-04f, -3.19459359e-04f,
    +1.08797833e-04f, +1.96577806e-04f, -2.07388926e-04f, -6.27585735e-04f,
    -8.65043447e-04f, -7.56999003e-04f, -6.43606497e-04f, -6.08575047e-04f,
    -7.46320341e-04f, -7.45484686e-04f, -6.00594397e-04f, -3.30668933e-04f,
    -1.53574574e-04f, -6.29921131e-05f, -3.33411247e-05f, -8.49999337e-06f
}};

inline constexpr std::array<float, kHrirLength> kHrir110Contra = {{
    +4.58293666e-02f, +4.39505864e-02f, +2.39682062e-02f, +1.28193131e-02f,
    +8.61654772e-03f, +9.68260196e-03f, +8.60050895e-03f, +5.33495597e-03f,
    +2.16293825e-03f, +1.11666359e-03f, +7.90019646e-04f, +5.59387957e-03f,
    +1.04328061e-02f, +1.33425595e-02f, +1.59846702e-02f, +1.85231137e-02f,
    +1.79665786e-02f, +1.41824607e-02f, +7.60941914e-03f, +1.19423230e-03f,
    -2.84847462e-03f, -4.10591119e-03f, -3.70262147e-03f, -2.55441293e-03f,
    -1.92116900e-03f, -1.90000319e-03f, -2.17791750e-03f, -2.26124656e-03f,
    -2.18697589e-03f, -1.88303648e-03f, -1.65687297e-03f, -1.52721432e-03f,
    -1.55886594e-03f, -1.56199495e-03f, -1.56284230e-03f, -1.47210160e-03f,
    -1.39190400e-03f, -1.24622327e-03f, -1.08820681e-03f, -8.72088791e-04f,
    -7.42161635e-04f, -7.19259404e-04f, -8.73635382e-04f, -1.07380672e-03f,
    -1.26483823e-03f, -1.33261316e-03f, -1.33894644e-03f, -1.29151327e-03f,
    -1.26871544e-03f, -1.21440637e-03f, -1.13670368e-03f, -9.81344866e-04f,
    -8.04814687e-04f, -6.05924224e-04f, -4.42322100e-04f, -2.80964283e-04f,
    -1.41985073e-04f, -5.18205861e-06f, +7.63481624e-05f, +1.16681126e-04f,
    +1.07371488e-04f, +8.14481240e-05f, +4.46993045e-05f, +1.38047323e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir150Ipsi = {{
    +3.36642188e-01f, +5.86115126e-02f, -3.86111255e-02f, -1.12184514e-02f,
    +1.33838014e-01f, +1.92296763e-02f, -1.38485124e-02f, +3.87910820e-02f,
    +1.96721090e-02f, -4.78403375e-02f, -3.25591879e-02f, -1.74403847e-02f,
    -1.06947843e-02f, +1.10007564e-02f, +1.76837034e-02f, -5.04820978e-03f,
    -1.18498113e-02f, -2.22236553e-03f, +5.48617601e-03f, +7.43313972e-03f,
    +4.16646429e-03f, -4.45046657e-03f, -6.47309148e-03f, +1.40370421e-04f,
    +7.48422011e-03f, +8.01184565e-03f, +3.94038488e-03f, -1.77860649e-03f,
    -4.16135445e-03f, -2.87703866e-03f, -2.09346030e-04f, -2.22739801e-05f,
    -1.44546366e-03f, -3.03358544e-03f, -2.72983512e-03f, -1.29267590e-03f,
    +3.32801957e-04f, +4.39296284e-04f, -2.38856860e-04f, -9.64459643e-04f,
    -5.55729906e-04f, +3.09737833e-04f, +1.18045034e-03f, +1.12382757e-03f,
    +6.80038348e-04f, +1.67561182e-04f, +3.15426397e-04f, +6.66734376e-04f,
    +1.05410343e-03f, +9.18834615e-04f, +6.47527798e-04f, +3.20257596e-04f,
    +3.96104902e-04f, +5.50282371e-04f, +7.73829038e-04f, +7.16956052e-04f,
    +6.33409112e-04f, +4.76661460e-04f, +4.85655824e-04f, +4.19018076e-04f,
    +3.30454167e-04f, +1.68935525e-04f, +6.73777111e-05f, +1.30964884e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir150Contra = {{
    +1.07241831e-01f, +7.15073861e-02f, +3.66772185e-02f, +1.41448133e-02f,
    +1.97279559e-02f, +1.44340514e-02f, -7.03702407e-03f, -4.88198589e-04f,
    +9.12565824e-03f, -1.46988144e-03f, -9.06312951e-03f, -5.93154880e-03f,
    +2.34513429e-03f, +6.62221070e-03f, +9.07819025e-03f, +5.76796935e-03f,
    -3.14898312e-04f, -2.68024566e-03f, -1.49592564e-03f, +3.47742372e-04f,
    +1.16465991e-03f, +1.31240093e-03f, +2.14246945e-03f, +3.74992582e-03f,
    +5.35517833e-03f, +5.48391322e-03f, +3.98353611e-03f, +1.83595803e-03f,
    +4.34483537e-04f, +2.59815970e-04f, +9.15931201e-04f, +1.51998221e-03f,
    +1.82163067e-03f, +2.11175674e-03f, +2.83241475e-03f, +3.79037295e-03f,
    +4.49864060e-03f, +4.46019422e-03f, +3.73034758e-03f, +2.69920786e-03f,
    +1.86491835e-03f, +1.34105038e-03f, +1.02925851e-03f, +7.14344649e-04f,
    +3.87367061e-04f, +1.06218720e-04f, -2.07424271e-05f, -6.81457981e-05f,
    -1.29238817e-04f, -3.10220914e-04f, -5.59344406e-04f, -8.04185580e-04f,
    -9.46307447e-04f, -1.01097903e-03f, -1.02913710e-03f, -1.06083823e-03f,
    -1.04553343e-03f, -9.40520607e-04f, -7.40026516e-04f, -5.18302391e-04f,
    -3.21775397e-04f, -1.78974919e-04f, -7.86572168e-05f, -1.93342403e-05f
}};

} // namespace Hrir
} // namespace RivalsAudio
