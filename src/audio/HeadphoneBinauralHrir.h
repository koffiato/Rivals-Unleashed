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
//   1. Extracted exact Rivals Pan2D1 horizontal (elevation 0 deg) azimuths
//      directly on the 2-degree native grid (zero angular/rate interpolation):
//        FL = -30 deg (az 330/30), C = 0 deg (exact flat -6.02 dB delta),
//        FR = +30 deg, RL = -110 deg (az 250/110), RR = +110 deg,
//        FRL = -150 deg (az 210/150), FRR = +150 deg,
//        LFE = HRTF bypass (-9.03 dB flat fold into L & R).
//   2. Psychoacoustic 0.40-octave log-frequency power smoothing (smooths narrow
//      single-head mannequin notches while preserving KU100 head shadowing,
//      smooth bass response down to DC, and rear pinna darkening at +/-150 deg).
//   3. Power-preserving low-frequency ILD floor (< 1200 Hz, |H_ipsi|^2 +
//      |H_contra|^2 invariant: 4.5 dB @ +/-30 deg, 8.0 dB @ +/-110 deg,
//      3.5 dB @ +/-150 deg) so Front L/R retains clean low-end stereo width
//      under near-zero Front ITD (1 sample) and 1400 Hz split-band crossover.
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
//   - Static 7-speaker diffuse-field avg (100 Hz..16 kHz): -7.48 dB (<= 0.02 dB ripple)
//   - End-to-end DF avg w/ 1400 Hz LR4 + ITD + ER (100 Hz..16 kHz): <= 0.65 dB ripple
//   - Peak tap index: tap 0 on all ipsi HRIRs (tap 0-1 on contra; strictly causal)
//   - Low-band (< 1400 Hz) ITD pre-delay / total acoustic ITD @ 300 Hz:
//       +/-30 deg  :  1 sample  (0.021 ms pre-delay, ~0.12 ms total acoustic ITD)
//       +/-110 deg : 30 samples (0.625 ms pre-delay, ~0.73 ms total acoustic ITD)
//       +/-150 deg : 10 samples (0.208 ms pre-delay, ~0.36 ms total acoustic ITD)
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
// delay, total acoustic ITDs are ~0.12 ms (+/-30), ~0.73 ms (+/-110), ~0.36 ms (+/-150).
inline constexpr int kItdDelay30  = 1;   // 0.021 ms pre-delay (<= 2 samples, low-comb front)
inline constexpr int kItdDelay110 = 30;  // 0.625 ms pre-delay (~0.73 ms total side ITD)
inline constexpr int kItdDelay150 = 10;  // 0.208 ms pre-delay (~0.36 ms total rear ITD)

// Forward causal minimum-phase HRIRs h[0..63] (peak energy at tap 0).
// By bilateral head symmetry:
//   - Left-side speakers  (FL -30, RL -110, FRL -150): Left ear = Ipsi, Right ear = Contra
//   - Right-side speakers (FR +30, RR +110, FRR +150): Right ear = Ipsi, Left ear = Contra

inline constexpr std::array<float, kHrirLength> kHrir30Ipsi = {{
    +6.24003973e-01f, -1.08487710e-01f, +7.47301760e-02f, +8.41023302e-02f,
    -1.04502279e-01f, -4.80598098e-02f, -3.38209582e-02f, -3.67244430e-02f,
    -2.85405803e-02f, -7.13799507e-03f, +6.03419558e-03f, +1.89728219e-02f,
    +1.68620587e-02f, +1.07036028e-02f, +2.36701796e-03f, +1.31250314e-03f,
    +9.45098521e-04f, +2.28932638e-03f, +7.27371543e-05f, -1.27826728e-03f,
    -2.92391816e-03f, -1.57429515e-03f, -6.50206265e-04f, +8.10076572e-04f,
    +3.27032408e-04f, +2.56065504e-04f, -4.64249714e-04f, -2.37679853e-05f,
    -1.79349440e-04f, +1.10921936e-04f, -4.81491099e-04f, -5.31072517e-04f,
    -9.26907374e-04f, -5.78629409e-04f, -6.08295284e-04f, -2.22252697e-04f,
    -3.30654098e-04f, -4.52936061e-05f, -9.56695487e-05f, +2.64167730e-04f,
    +2.77363792e-04f, +5.75500125e-04f, +5.19379688e-04f, +7.48502106e-04f,
    +7.00621629e-04f, +9.28959032e-04f, +8.86645842e-04f, +1.06973805e-03f,
    +9.89861625e-04f, +1.12240317e-03f, +1.02518456e-03f, +1.12735182e-03f,
    +1.01128380e-03f, +1.07345450e-03f, +9.32610710e-04f, +9.62668570e-04f,
    +7.88645504e-04f, +7.32511017e-04f, +5.10962654e-04f, +4.04939113e-04f,
    +2.26640767e-04f, +1.39172104e-04f, +4.99147230e-05f, +1.32563975e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir30Contra = {{
    +1.39510794e-01f, +2.84297530e-02f, +1.99505915e-02f, +3.95599840e-02f,
    +8.13689324e-03f, -5.37802589e-03f, +3.56762276e-04f, +5.01512548e-03f,
    +3.19523681e-03f, +2.87469881e-03f, +6.86539621e-04f, -5.31586372e-04f,
    -8.13281566e-04f, +2.30538598e-04f, +6.89220245e-04f, +1.31603578e-03f,
    +1.37980688e-03f, +1.66777324e-03f, +1.65290906e-03f, +1.87293168e-03f,
    +1.86535776e-03f, +2.16208192e-03f, +2.45816214e-03f, +3.10775821e-03f,
    +3.66428164e-03f, +4.27656835e-03f, +4.55056606e-03f, +4.70751318e-03f,
    +4.52762092e-03f, +4.27109176e-03f, +3.76911124e-03f, +3.24918812e-03f,
    +2.58183241e-03f, +1.99390035e-03f, +1.37869883e-03f, +9.15939538e-04f,
    +4.74659203e-04f, +1.83908379e-04f, -9.15973831e-05f, -2.40842084e-04f,
    -3.87134648e-04f, -4.36901642e-04f, -5.07954549e-04f, -5.13833063e-04f,
    -5.55104124e-04f, -5.46252293e-04f, -5.74597677e-04f, -5.60697583e-04f,
    -5.85336800e-04f, -5.74326390e-04f, -5.99542041e-04f, -5.92140069e-04f,
    -6.19093488e-04f, -6.16065476e-04f, -6.44057001e-04f, -6.42763898e-04f,
    -6.47867147e-04f, -5.85691437e-04f, -5.10636591e-04f, -3.91859362e-04f,
    -2.77815105e-04f, -1.61482480e-04f, -7.42557476e-05f, -1.79115441e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir110Ipsi = {{
    +5.91757293e-01f, +1.64793556e-02f, -3.81760419e-02f, -1.29354714e-01f,
    +4.56358574e-02f, +4.07376593e-02f, +3.84789053e-02f, +4.23305544e-02f,
    +3.72362848e-02f, +1.65484037e-02f, +1.25130969e-03f, -1.33185047e-02f,
    -1.62713359e-02f, -1.53671063e-02f, -1.03107876e-02f, -8.74104140e-03f,
    -6.46694568e-03f, -5.57565842e-03f, -2.59622822e-03f, -1.04389571e-03f,
    +3.77478813e-04f, -6.78640197e-04f, -1.49042569e-03f, -2.83459189e-03f,
    -2.68579563e-03f, -2.71330902e-03f, -1.96794474e-03f, -1.87488238e-03f,
    -1.20291396e-03f, -9.04912459e-04f, -2.84262348e-05f, +3.24738811e-04f,
    +8.62431169e-04f, +7.52306289e-04f, +8.52276718e-04f, +5.59775178e-04f,
    +5.95187332e-04f, +3.14313235e-04f, +3.04022436e-04f, +5.27171757e-06f,
    -1.22562203e-05f, -2.35969811e-04f, -1.82795160e-04f, -3.40541212e-04f,
    -2.85808140e-04f, -4.41673356e-04f, -3.99856370e-04f, -5.38653526e-04f,
    -4.87376361e-04f, -6.02280317e-04f, -5.48521810e-04f, -6.47639391e-04f,
    -5.83902828e-04f, -6.55844350e-04f, -5.76036395e-04f, -6.23772967e-04f,
    -5.20007925e-04f, -5.06046808e-04f, -3.64508574e-04f, -3.02688659e-04f,
    -1.78887010e-04f, -1.15352312e-04f, -4.50712124e-05f, -1.25160466e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir110Contra = {{
    +4.58846289e-02f, +4.70840226e-02f, +3.03736078e-02f, +1.67878119e-02f,
    +1.17023871e-02f, +9.79902202e-03f, +7.18281966e-03f, +4.84876180e-03f,
    +2.11566608e-03f, +4.60434562e-04f, +1.27896101e-03f, +4.50894112e-03f,
    +8.44474890e-03f, +1.17998508e-02f, +1.36361863e-02f, +1.38779538e-02f,
    +1.26385596e-02f, +1.03386053e-02f, +7.34053736e-03f, +4.23057840e-03f,
    +1.47111140e-03f, -5.44299517e-04f, -1.78403471e-03f, -2.35762133e-03f,
    -2.53730124e-03f, -2.48455827e-03f, -2.34481823e-03f, -2.14562957e-03f,
    -1.95790019e-03f, -1.79494239e-03f, -1.70185681e-03f, -1.65151388e-03f,
    -1.63817360e-03f, -1.61468913e-03f, -1.58599028e-03f, -1.53564131e-03f,
    -1.48847761e-03f, -1.43462517e-03f, -1.39158690e-03f, -1.34769678e-03f,
    -1.31873021e-03f, -1.29538921e-03f, -1.28963586e-03f, -1.28562185e-03f,
    -1.28647109e-03f, -1.27388114e-03f, -1.25191921e-03f, -1.20772288e-03f,
    -1.14925080e-03f, -1.06795014e-03f, -9.73604792e-04f, -8.60833146e-04f,
    -7.41340483e-04f, -6.11976662e-04f, -4.84129022e-04f, -3.54418181e-04f,
    -2.25341280e-04f, -1.00288856e-04f, -4.54518818e-06f, +5.57455782e-05f,
    +7.56043601e-05f, +6.57625935e-05f, +3.85370175e-05f, +1.16833056e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir150Ipsi = {{
    +3.45844520e-01f, +7.74783824e-02f, -4.94764359e-02f, -3.55007453e-03f,
    +9.93199188e-02f, +4.17153510e-02f, +1.33115001e-02f, +3.10876698e-03f,
    -8.95477167e-03f, -1.87210659e-02f, -1.61606487e-02f, -1.50072816e-02f,
    -9.51758503e-03f, -4.54224920e-03f, +6.18504381e-04f, +1.91270788e-03f,
    +2.86383483e-03f, +2.06264276e-03f, +2.25876645e-03f, +1.71527044e-03f,
    +1.84934786e-03f, +1.07619339e-03f, +8.99897319e-04f, +3.01318912e-04f,
    +4.23991764e-04f, +1.07357706e-04f, +1.41986521e-04f, -3.72433109e-04f,
    -5.48435153e-04f, -1.01543820e-03f, -1.03798340e-03f, -1.28133924e-03f,
    -1.18337543e-03f, -1.31552047e-03f, -1.13180511e-03f, -1.11719808e-03f,
    -8.16589287e-04f, -7.06521597e-04f, -3.99177931e-04f, -3.06689529e-04f,
    -5.24318440e-05f, +9.18801241e-06f, +2.15539595e-04f, +2.38500627e-04f,
    +3.83998938e-04f, +3.62467398e-04f, +4.62035605e-04f, +4.20111744e-04f,
    +4.95954297e-04f, +4.44409572e-04f, +5.02616049e-04f, +4.46053578e-04f,
    +4.94592926e-04f, +4.41270880e-04f, +4.87415561e-04f, +4.38907182e-04f,
    +4.67565782e-04f, +3.86144470e-04f, +3.58179646e-04f, +2.55339636e-04f,
    +1.94764014e-04f, +1.07390427e-04f, +5.38481921e-05f, +1.25937302e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir150Contra = {{
    +1.08583289e-01f, +7.75122890e-02f, +3.64335210e-02f, +1.36351222e-02f,
    +1.96228449e-02f, +1.23846513e-02f, +2.27481190e-03f, +8.27760159e-04f,
    -7.25519603e-04f, -3.67407880e-03f, -4.16956726e-03f, -2.13329953e-03f,
    +1.16289112e-03f, +3.89171610e-03f, +4.76905116e-03f, +3.83072773e-03f,
    +2.34971626e-03f, +1.33022484e-03f, +1.06893145e-03f, +1.21769990e-03f,
    +1.44858748e-03f, +1.62683533e-03f, +1.87216328e-03f, +2.18933436e-03f,
    +2.48725703e-03f, +2.58149066e-03f, +2.44864121e-03f, +2.17007636e-03f,
    +1.92938296e-03f, +1.80993222e-03f, +1.83252078e-03f, +1.92513915e-03f,
    +2.04937924e-03f, +2.17259172e-03f, +2.29854898e-03f, +2.39745468e-03f,
    +2.44687236e-03f, +2.40793085e-03f, +2.28467816e-03f, +2.08355426e-03f,
    +1.84082699e-03f, +1.56957644e-03f, +1.29207790e-03f, +1.00949862e-03f,
    +7.39499685e-04f, +4.84893182e-04f, +2.60111067e-04f, +6.03520485e-05f,
    -1.10307879e-04f, -2.61602530e-04f, -3.89462957e-04f, -4.99989630e-04f,
    -5.87892645e-04f, -6.59488401e-04f, -7.11623978e-04f, -7.51292912e-04f,
    -7.51875736e-04f, -6.96850475e-04f, -5.92549022e-04f, -4.60158152e-04f,
    -3.17888280e-04f, -1.87919058e-04f, -8.52515161e-05f, -2.12712146e-05f
}};

} // namespace Hrir
} // namespace RivalsAudio
