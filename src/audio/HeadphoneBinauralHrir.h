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
//        FL = -30 deg (az 330/30), C = 0 deg (exact flat delta),
//        FR = +30 deg, RL = -110 deg (az 250/110), RR = +110 deg,
//        FRL = -150 deg (az 210/150), FRR = +150 deg,
//        LFE = HRTF bypass (-3.01 dB flat fold into L & R).
//   2. Psychoacoustic 0.40-octave log-frequency power smoothing (smooths narrow
//      single-head mannequin notches while preserving KU100 head shadowing,
//      smooth bass response down to DC, and rear pinna darkening at +/-150 deg).
//   3. Power-preserving low-frequency ILD floor (< 1200 Hz, |H_ipsi|^2 +
//      |H_contra|^2 invariant: 4.5 dB @ +/-30 deg, 8.0 dB @ +/-110 deg,
//      3.5 dB @ +/-150 deg) so Front L/R retains clean low-end stereo width
//      under near-zero Front ITD (1 sample) and 1400 Hz split-band crossover.
//   4. Exact Planar-7.1 diffuse-field equalization using one shared EQ(f) curve
//      across all 6 non-center HRIRs (preserving every ILD(f) and front/rear
//      spectral ratio identically) with Center (0 deg) fixed to an exact flat
//      -3.01 dB (1/sqrt(2) = 0.70710678f) delta impulse, calibrated to -3.01 dB
//      diffuse-field average power across all 7 virtual speakers.
//   5. Real-cepstrum minimum-phase reconstruction (4096-pt FFT @ 48 kHz) into
//      64 causal taps (1.333 ms) with an 8-tap half-Hann tail fade.
//
// MEASURED ACOUSTIC SUMMARY (48 kHz):
//   - Static 7-speaker diffuse-field avg (100 Hz..16 kHz): -3.01 dB (<= 0.02 dB ripple)
//   - End-to-end DF avg w/ 1400 Hz LR4 + ITD + ER (100 Hz..16 kHz): <= 0.80 dB ripple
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

// Constant-power -3.0103 dB (1 / sqrt(2)) gain used for Center (0 deg) and LFE bypass.
inline constexpr float kCenterAndLfeGain = 0.7071067811865475f;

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
    +1.08080658e+00f, -1.87906225e-01f, +1.29436462e-01f, +1.45669509e-01f,
    -1.81003256e-01f, -8.32420323e-02f, -5.85796180e-02f, -6.36086011e-02f,
    -4.94337351e-02f, -1.23633701e-02f, +1.04515333e-02f, +3.28618915e-02f,
    +2.92059425e-02f, +1.85391839e-02f, +4.09979537e-03f, +2.27332213e-03f,
    +1.63695866e-03f, +3.96522960e-03f, +1.25984447e-04f, -2.21402388e-03f,
    -5.06437481e-03f, -2.72675919e-03f, -1.12619029e-03f, +1.40309378e-03f,
    +5.66436747e-04f, +4.43518462e-04f, -8.04104092e-04f, -4.11673581e-05f,
    -3.10642342e-04f, +1.92122429e-04f, -8.33967047e-04f, -9.19844581e-04f,
    -1.60545067e-03f, -1.00221553e-03f, -1.05359834e-03f, -3.84952963e-04f,
    -5.72709698e-04f, -7.84508271e-05f, -1.65704519e-04f, +4.57551930e-04f,
    +4.80408180e-04f, +9.96795456e-04f, +8.99592009e-04f, +1.29644368e-03f,
    +1.21351226e-03f, +1.60900424e-03f, +1.53571565e-03f, +1.85284065e-03f,
    +1.71449063e-03f, +1.94405931e-03f, +1.77567174e-03f, +1.95263063e-03f,
    +1.75159492e-03f, +1.85927774e-03f, +1.61532913e-03f, +1.66739087e-03f,
    +1.36597408e-03f, +1.26874630e-03f, +8.85013277e-04f, +7.01375118e-04f,
    +3.92553324e-04f, +2.41053155e-04f, +8.64548362e-05f, +2.29607540e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir30Contra = {{
    +2.41639783e-01f, +4.92417767e-02f, +3.45554381e-02f, +6.85199023e-02f,
    +1.40935125e-02f, -9.31501408e-03f, +6.17930388e-04f, +8.68645214e-03f,
    +5.53431249e-03f, +4.97912440e-03f, +1.18912151e-03f, -9.20734606e-04f,
    -1.40864499e-03f, +3.99304565e-04f, +1.19376448e-03f, +2.27944084e-03f,
    +2.38989561e-03f, +2.88866799e-03f, +2.86292247e-03f, +3.24401283e-03f,
    +3.23089441e-03f, +3.74483574e-03f, +4.25766171e-03f, +5.38279512e-03f,
    +6.34672197e-03f, +7.40723366e-03f, +7.88181162e-03f, +8.15365201e-03f,
    +7.84206948e-03f, +7.39774793e-03f, +6.52829216e-03f, +5.62775891e-03f,
    +4.47186492e-03f, +3.45353672e-03f, +2.38797642e-03f, +1.58645382e-03f,
    +8.22133856e-04f, +3.18538657e-04f, -1.58651321e-04f, -4.17150726e-04f,
    -6.70536880e-04f, -7.56735842e-04f, -8.79803086e-04f, -8.89984971e-04f,
    -9.61468547e-04f, -9.46136725e-04f, -9.95232370e-04f, -9.71156702e-04f,
    -1.01383308e-03f, -9.94762487e-04f, -1.03843728e-03f, -1.02561669e-03f,
    -1.07230138e-03f, -1.06705670e-03f, -1.11553945e-03f, -1.11329973e-03f,
    -1.12213882e-03f, -1.01444733e-03f, -8.84448520e-04f, -6.78720325e-04f,
    -4.81189878e-04f, -2.79695861e-04f, -1.28614728e-04f, -3.10237043e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir110Ipsi = {{
    +1.02495370e+00f, +2.85430812e-02f, -6.61228443e-02f, -2.24048938e-01f,
    +7.90436237e-02f, +7.05596958e-02f, +6.66474189e-02f, +7.33186709e-02f,
    +6.44951372e-02f, +2.86626760e-02f, +2.16733196e-03f, -2.30683269e-02f,
    -2.81827806e-02f, -2.66166088e-02f, -1.78588079e-02f, -1.51399278e-02f,
    -1.12010785e-02f, -9.65732367e-03f, -4.49679918e-03f, -1.80808041e-03f,
    +6.53812483e-04f, -1.17543930e-03f, -2.58149303e-03f, -4.90965716e-03f,
    -4.65193450e-03f, -4.69958907e-03f, -3.40858028e-03f, -3.24739153e-03f,
    -2.08350809e-03f, -1.56735435e-03f, -4.92356830e-05f, +5.62464120e-04f,
    +1.49377460e-03f, +1.30303272e-03f, +1.47618658e-03f, +9.69559048e-04f,
    +1.03089470e-03f, +5.44406492e-04f, +5.26582307e-04f, +9.13088267e-06f,
    -2.12283963e-05f, -4.08711701e-04f, -3.16610505e-04f, -5.89834682e-04f,
    -4.95034220e-04f, -7.65000694e-04f, -6.92571548e-04f, -9.32975275e-04f,
    -8.44160620e-04f, -1.04318011e-03f, -9.50067644e-04f, -1.12174433e-03f,
    -1.01134936e-03f, -1.13595574e-03f, -9.97724303e-04f, -1.08040647e-03f,
    -9.00680146e-04f, -8.76498783e-04f, -6.31347371e-04f, -5.24272135e-04f,
    -3.09841390e-04f, -1.99796065e-04f, -7.80656298e-05f, -2.16784286e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir110Contra = {{
    +7.94745085e-02f, +8.15519194e-02f, +5.26086320e-02f, +2.90773432e-02f,
    +2.02691291e-02f, +1.69724040e-02f, +1.24410086e-02f, +8.39830179e-03f,
    +3.66444113e-03f, +7.97496056e-04f, +2.21522545e-03f, +7.80971511e-03f,
    +1.46267342e-02f, +2.04379412e-02f, +2.36185675e-02f, +2.40373210e-02f,
    +2.18906273e-02f, +1.79069897e-02f, +1.27141837e-02f, +7.32757674e-03f,
    +2.54803968e-03f, -9.42754418e-04f, -3.09003876e-03f, -4.08351993e-03f,
    -4.39473467e-03f, -4.30338116e-03f, -4.06134430e-03f, -3.71633943e-03f,
    -3.39118260e-03f, -3.10893141e-03f, -2.94770246e-03f, -2.86050595e-03f,
    -2.83739991e-03f, -2.79672361e-03f, -2.74701574e-03f, -2.65980877e-03f,
    -2.57811884e-03f, -2.48484368e-03f, -2.41029922e-03f, -2.33427929e-03f,
    -2.28410772e-03f, -2.24367993e-03f, -2.23371483e-03f, -2.22676237e-03f,
    -2.22823330e-03f, -2.20642686e-03f, -2.16838767e-03f, -2.09183740e-03f,
    -1.99056078e-03f, -1.84974390e-03f, -1.68633297e-03f, -1.49100675e-03f,
    -1.28403938e-03f, -1.05997467e-03f, -8.38536064e-04f, -6.13870296e-04f,
    -3.90302546e-04f, -1.73705394e-04f, -7.87249686e-06f, +9.65541738e-05f,
    +1.30950593e-04f, +1.13904153e-04f, +6.67480723e-05f, +2.02360789e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir150Ipsi = {{
    +5.99020280e-01f, +1.34196495e-01f, -8.56957008e-02f, -6.14890946e-03f,
    +1.72027146e-01f, +7.22531075e-02f, +2.30561945e-02f, +5.38454236e-03f,
    -1.55101195e-02f, -3.24258372e-02f, -2.79910647e-02f, -2.59933743e-02f,
    -1.64849408e-02f, -7.86740640e-03f, +1.07128101e-03f, +3.31290723e-03f,
    +4.96030743e-03f, +3.57260205e-03f, +3.91229826e-03f, +2.97093555e-03f,
    +3.20316445e-03f, +1.86402163e-03f, +1.55866788e-03f, +5.21899664e-04f,
    +7.34375277e-04f, +1.85949001e-04f, +2.45927868e-04f, -6.45073067e-04f,
    -9.49917549e-04f, -1.75879056e-03f, -1.79783999e-03f, -2.21934466e-03f,
    -2.04966638e-03f, -2.27854829e-03f, -1.96034396e-03f, -1.93504383e-03f,
    -1.41437413e-03f, -1.22373130e-03f, -6.91396457e-04f, -5.31201847e-04f,
    -9.08146177e-05f, +1.59141043e-05f, +3.73325529e-04f, +4.13095204e-04f,
    +6.65105671e-04f, +6.27811949e-04f, +8.00269143e-04f, +7.27654885e-04f,
    +8.59018040e-04f, +7.69739957e-04f, +8.70556533e-04f, +7.72587460e-04f,
    +8.56660077e-04f, +7.64303584e-04f, +8.44228516e-04f, +7.60209539e-04f,
    +8.09847691e-04f, +6.68821841e-04f, +6.20385344e-04f, +4.42261222e-04f,
    +3.37341167e-04f, +1.86005676e-04f, +9.32678047e-05f, +2.18129806e-05f
}};

inline constexpr std::array<float, kHrirLength> kHrir150Contra = {{
    +1.88071773e-01f, +1.34255223e-01f, +6.31047094e-02f, +2.36167244e-02f,
    +3.39877644e-02f, +2.14508452e-02f, +3.94008979e-03f, +1.43372265e-03f,
    -1.25663681e-03f, -6.36369115e-03f, -7.22190234e-03f, -3.69498317e-03f,
    +2.01418650e-03f, +6.74065002e-03f, +8.26023892e-03f, +6.63501506e-03f,
    +4.06982795e-03f, +2.30401701e-03f, +1.85144358e-03f, +2.10911810e-03f,
    +2.50902712e-03f, +2.81776145e-03f, +3.24268192e-03f, +3.79203835e-03f,
    +4.30805555e-03f, +4.47127299e-03f, +4.24117098e-03f, +3.75868252e-03f,
    +3.34178932e-03f, +3.13489457e-03f, +3.17401910e-03f, +3.33443883e-03f,
    +3.54962897e-03f, +3.76303924e-03f, +3.98120362e-03f, +4.15251332e-03f,
    +4.23810725e-03f, +4.17065857e-03f, +3.95717866e-03f, +3.60882184e-03f,
    +3.18840587e-03f, +2.71858615e-03f, +2.23794457e-03f, +1.74850290e-03f,
    +1.28085103e-03f, +8.39859628e-04f, +4.50525583e-04f, +1.04532814e-04f,
    -1.91058851e-04f, -4.53108874e-04f, -6.74569629e-04f, -8.66007443e-04f,
    -1.01825993e-03f, -1.14226742e-03f, -1.23256888e-03f, -1.30127749e-03f,
    -1.30228698e-03f, -1.20698043e-03f, -1.02632501e-03f, -7.97017299e-04f,
    -5.50598653e-04f, -3.25485356e-04f, -1.47659957e-04f, -3.68428244e-05f
}};

} // namespace Hrir
} // namespace RivalsAudio
