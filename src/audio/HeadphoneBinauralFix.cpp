// SPDX-License-Identifier: MIT
#include "audio/HeadphoneBinauralFix.h"
#include "audio/HeadphoneBinauralDsp.h"

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <MinHook.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ru::audio {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 EAAudioCore HrtfEncoder / Dac ABI
// ============================================================================
// Verified via live read-only disassembly of HrtfEncoder::Create (0x14100D400),
// HrtfEncoder::Process (0x14100D5C0..0x14100DCC1), Dac::Init (0x141017D10),
// and Dac::Process (0x1410179C0..0x141017B60).

constexpr uintptr_t kAddrHrtfEncoderProcess = 0x14100D5C0ULL;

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

// AudioCore MixContext buffer-pair slots swapped by HrtfEncoder::Process:
//   0x14100D634: mov rdi, qword ptr [rdx + 0xc490]  (inBuf)
//   0x14100D648: mov r12, qword ptr [rdx + 0xc498]  (outBuf)
//   0x14100DC8C..0x14100DCA9: swaps [ctx + 0xc490] <-> [ctx + 0xc498]
constexpr size_t kOffMixContextInBuf  = 0xC490ULL;
constexpr size_t kOffMixContextOutBuf = 0xC498ULL;

// Live SoundSystem -> EA::Audio::Core::System -> Dac chain used for exact
// mixer sample-rate verification (Dac::Init @ 0x141017D3E..0x141017F13).
constexpr uintptr_t kGlobalSoundSystemPtr = 0x141DF2BA8ULL;
constexpr uintptr_t kVtableEaDac          = 0x14172CD60ULL;
constexpr size_t    kOffSoundSysChild1    = 0x98ULL;
constexpr size_t    kOffSoundSysChild2    = 0x98ULL;
constexpr size_t    kOffEaSysDac          = 0xB8ULL;
constexpr size_t    kOffDacMixerRate      = 0xA8ULL; // float (48000.0f)
constexpr size_t    kOffDacHrtfEncoder    = 0xB0ULL; // EaHrtfEncoderHeader*

constexpr int      kBlockFrames   = RivalsAudio::HeadphoneBinauralDsp::kBlockSize; // 256 (0x100)
constexpr uint32_t kBank0TapCount = 48U; // Selected by HrtfEncoder::Create when Fs >= 44100 Hz

// Reset DSP state if >250 ms elapses between consecutive HrtfEncoder::Process ticks
// (covers Stereo <-> Headphones mode switches, device resets, and long pauses where
// the HrtfEncoder* allocation pointer itself does not change).
constexpr int64_t kResetGapMs = 250;

// EA::Audio::Core::HrtfEncoder header (live_hrtf_encoder.bin + 0x14100D400).
struct EaHrtfEncoderHeader {
    uint32_t numInputChannels;    // +0x00 (8=7.1, 6=5.1, 4=quad, 2=stereo, 1=mono)
    uint32_t delayLineLen;        // +0x04 (96 = 0x60)
    uint32_t delayLineTotalBytes; // +0x08
    uint32_t numTaps;             // +0x0C (48 for >=44.1 kHz, 32 for >=32 kHz, 24 for <32 kHz)
};
static_assert(offsetof(EaHrtfEncoderHeader, numInputChannels) == 0x00, "Wrong numInputChannels offset");
static_assert(offsetof(EaHrtfEncoderHeader, delayLineLen)     == 0x04, "Wrong delayLineLen offset");
static_assert(offsetof(EaHrtfEncoderHeader, numTaps)          == 0x0C, "Wrong numTaps offset");

// EA::Audio::Core::SampleBuffer header (0x14100D653, 0x14100D6C6, 0x14100D729, 0x14100D73A).
struct EaSampleBuffer {
    uint64_t reserved0;     // +0x00
    float*   data;          // +0x08 planar float32 sample storage
    uint16_t field10;       // +0x10
    uint16_t channelStride; // +0x12 float stride between consecutive channels
};
static_assert(offsetof(EaSampleBuffer, data)          == 0x08, "Wrong SampleBuffer::data offset");
static_assert(offsetof(EaSampleBuffer, channelStride) == 0x12, "Wrong SampleBuffer::channelStride offset");

using FnHrtfEncoderProcess = void(__fastcall*)(EaHrtfEncoderHeader* self, uint8_t* ctx, uint32_t outChannels);

// Pre-allocated, cache-line/SSE-aligned binaural DSP engine (zero audio-thread allocations/locks).
alignas(64) RivalsAudio::HeadphoneBinauralDsp g_binauralDsp{};

FnHrtfEncoderProcess g_origHrtfEncoderProcess = nullptr;
std::atomic<bool>     g_hookInstalled{false};
std::atomic<bool>     g_enabled{false};
std::atomic<uint32_t> g_activeAudioCalls{0};

// Audio-thread-only state (EAAudioCore runs Dac::Process serially on its mixer thread).
const EaHrtfEncoderHeader* g_lastEncoder      = nullptr;
uint32_t                   g_lastInChannels   = 0;
bool                       g_sampleRateIs48k  = false;
bool                       g_wasBypassed      = true;
int64_t                    g_lastCallQpc      = 0;
int64_t                    g_qpcGapThreshold  = 0;

bool IsPlausibleUserPtr(uintptr_t p) noexcept {
    return p >= 0x10000ULL && p <= 0x00007FFFFFFFFFFFULL;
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

bool IsSupportedChannelLayout(uint32_t ch) noexcept {
    return ch == 8U || ch == 6U || ch == 4U || ch == 2U;
}

struct ScopedAudioCallGuard {
    ScopedAudioCallGuard() noexcept {
        g_activeAudioCalls.fetch_add(1, std::memory_order_acq_rel);
    }
    ~ScopedAudioCallGuard() noexcept {
        g_activeAudioCalls.fetch_sub(1, std::memory_order_acq_rel);
    }
    ScopedAudioCallGuard(const ScopedAudioCallGuard&) = delete;
    ScopedAudioCallGuard& operator=(const ScopedAudioCallGuard&) = delete;
};

void __fastcall Hooked_HrtfEncoderProcess(
    EaHrtfEncoderHeader* self,
    uint8_t* ctx,
    uint32_t outChannels) {
    ScopedAudioCallGuard callGuard;

    const FnHrtfEncoderProcess orig = g_origHrtfEncoderProcess;
    if (!g_enabled.load(std::memory_order_acquire) ||
        !Config::IsHeadphoneBinauralEnabled() ||
        !self || !ctx) {
        g_wasBypassed = true;
        if (orig) {
            orig(self, ctx, outChannels);
        }
        return;
    }

    const uint32_t inChannels = self->numInputChannels;
    if (!IsSupportedChannelLayout(inChannels) ||
        !IsSupportedChannelLayout(outChannels) ||
        self->numTaps != kBank0TapCount) {
        g_wasBypassed = true;
        if (orig) {
            orig(self, ctx, outChannels);
        }
        return;
    }

    // Re-verify sample rate on encoder instance/layout change (once per Dac lifecycle).
    const bool instanceChanged = (self != g_lastEncoder) || (inChannels != g_lastInChannels);
    if (instanceChanged) {
        float mixerSr = 0.0f;
        if (TryQueryDacMixerSampleRateSeh(self, mixerSr)) {
            g_sampleRateIs48k = std::isfinite(mixerSr) &&
                                (std::fabs(mixerSr - static_cast<float>(RivalsAudio::HeadphoneBinauralDsp::kSampleRate)) <= 1.0f);
        } else {
            // If SoundSystem pointer chain is unavailable, Bank 0 (48 taps) still guarantees >=44.1 kHz
            // and NFS Rivals's AudioCore mixer runs at 48000 Hz.
            g_sampleRateIs48k = true;
        }
        g_lastEncoder    = self;
        g_lastInChannels = inChannels;
    }

    if (!g_sampleRateIs48k) {
        g_wasBypassed = true;
        if (orig) {
            orig(self, ctx, outChannels);
        }
        return;
    }

    auto** const inBufSlot  = reinterpret_cast<EaSampleBuffer**>(ctx + kOffMixContextInBuf);
    auto** const outBufSlot = reinterpret_cast<EaSampleBuffer**>(ctx + kOffMixContextOutBuf);
    EaSampleBuffer* const inBuf  = *inBufSlot;
    EaSampleBuffer* const outBuf = *outBufSlot;

    if (!inBuf || !outBuf || inBuf == outBuf ||
        !inBuf->data || !outBuf->data ||
        inBuf->channelStride < static_cast<uint16_t>(kBlockFrames) ||
        outBuf->channelStride < static_cast<uint16_t>(kBlockFrames)) {
        g_wasBypassed = true;
        if (orig) {
            orig(self, ctx, outChannels);
        }
        return;
    }

    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    const bool timeGap = (g_lastCallQpc != 0) &&
                         (g_qpcGapThreshold > 0) &&
                         ((nowQpc.QuadPart - g_lastCallQpc) > g_qpcGapThreshold);

    if (instanceChanged || g_wasBypassed || timeGap) {
        g_binauralDsp.Reset();
    }
    g_lastCallQpc = nowQpc.QuadPart;
    g_wasBypassed = false;

    // Gather planar input channel pointers:
    //   8ch: 0=FL, 1=C, 2=FR, 3=RL, 4=RR, 5=FRL, 6=FRR, 7=LFE
    //   6ch: 0=FL, 1=C, 2=FR, 3=RL, 4=RR, 5=LFE
    //   4ch: 0=FL, 1=FR, 2=RL, 3=RR
    //   2ch: 0=FL, 1=FR
    const float* chPtrs[RivalsAudio::HeadphoneBinauralDsp::kNumInputChannels]{};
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

    g_binauralDsp.Process(
        chPtrs,
        static_cast<int>(inChannels),
        outL,
        outR,
        kBlockFrames);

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

void InstallHeadphoneBinauralFix() {
    if (!Config::Get().fixHeadphoneBinaural) {
        log::Info("HeadphoneBinauralFix: disabled by configuration (FixHeadphoneBinaural=false).");
        return;
    }
    if (g_hookInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!mem::IsMemoryReadable(kAddrHrtfEncoderProcess, sizeof(kExpectedHrtfProcessPrologue))) {
        g_hookInstalled.store(false, std::memory_order_release);
        log::Error("HeadphoneBinauralFix: HrtfEncoder::Process at 0x%llX is not readable.",
                   static_cast<unsigned long long>(kAddrHrtfEncoderProcess));
        return;
    }

    const auto* prologue = reinterpret_cast<const uint8_t*>(kAddrHrtfEncoderProcess);
    if (std::memcmp(prologue, kExpectedHrtfProcessPrologue, sizeof(kExpectedHrtfProcessPrologue)) != 0) {
        g_hookInstalled.store(false, std::memory_order_release);
        log::Warn("HeadphoneBinauralFix: prologue mismatch at 0x%llX (%02X %02X %02X %02X %02X %02X); falling back to stock HRTF.",
                  static_cast<unsigned long long>(kAddrHrtfEncoderProcess),
                  prologue[0], prologue[1], prologue[2], prologue[3], prologue[4], prologue[5]);
        return;
    }

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcGapThreshold = (freq.QuadPart * kResetGapMs) / 1000;
    } else {
        g_qpcGapThreshold = 0;
    }

    g_binauralDsp.Reset();
    g_lastEncoder     = nullptr;
    g_lastInChannels  = 0;
    g_sampleRateIs48k = false;
    g_wasBypassed     = true;
    g_lastCallQpc     = 0;

    void* origFn = nullptr;
    const MH_STATUS createSt = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrHrtfEncoderProcess),
        reinterpret_cast<LPVOID>(&Hooked_HrtfEncoderProcess),
        &origFn);
    if (createSt != MH_OK) {
        g_hookInstalled.store(false, std::memory_order_release);
        log::Error("HeadphoneBinauralFix: MH_CreateHook(HrtfEncoder::Process @ 0x%llX) failed (%d).",
                   static_cast<unsigned long long>(kAddrHrtfEncoderProcess),
                   static_cast<int>(createSt));
        return;
    }

    g_origHrtfEncoderProcess = reinterpret_cast<FnHrtfEncoderProcess>(origFn);
    g_enabled.store(true, std::memory_order_release);

    const MH_STATUS enableSt = MH_EnableHook(reinterpret_cast<LPVOID>(kAddrHrtfEncoderProcess));
    if (enableSt != MH_OK) {
        g_enabled.store(false, std::memory_order_release);
        MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrHrtfEncoderProcess));
        g_origHrtfEncoderProcess = nullptr;
        g_hookInstalled.store(false, std::memory_order_release);
        log::Error("HeadphoneBinauralFix: MH_EnableHook(HrtfEncoder::Process @ 0x%llX) failed (%d).",
                   static_cast<unsigned long long>(kAddrHrtfEncoderProcess),
                   static_cast<int>(enableSt));
        return;
    }

    log::Info("HeadphoneBinauralFix: installed binaural replacement hook on HrtfEncoder::Process (0x%llX).",
              static_cast<unsigned long long>(kAddrHrtfEncoderProcess));
}

void ShutdownHeadphoneBinauralFix() {
    g_enabled.store(false, std::memory_order_release);

    if (!g_hookInstalled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    MH_DisableHook(reinterpret_cast<LPVOID>(kAddrHrtfEncoderProcess));

    // Wait briefly for any in-flight audio callback to drain before removing the hook.
    for (int i = 0; i < 50 && g_activeAudioCalls.load(std::memory_order_acquire) != 0; ++i) {
        Sleep(1);
    }

    MH_RemoveHook(reinterpret_cast<LPVOID>(kAddrHrtfEncoderProcess));
    g_origHrtfEncoderProcess = nullptr;

    g_binauralDsp.Reset();
    g_lastEncoder     = nullptr;
    g_lastInChannels  = 0;
    g_sampleRateIs48k = false;
    g_wasBypassed     = true;
    g_lastCallQpc     = 0;

    log::Info("HeadphoneBinauralFix: shut down cleanly.");
}

} // namespace ru::audio
