// SPDX-License-Identifier: MIT
#include "profiler/ProfilerCore.h"
#include "profiler/HookProfiler.h"
#include "profiler/ProfilerHostClient.h"

#include "core/Logger.h"
#include "core/NoDestruct.h"

#include <windows.h>

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <new>
#include <vector>

namespace ru::profiler {
namespace {

constexpr size_t kRingCapacity    = 4096u;
constexpr size_t kRollingWindow   = 120u;
constexpr size_t kSparklineLen    = 180u;
constexpr size_t kHitchCapacity   = 128u;
constexpr size_t kTopHookDisplay  = 8u;
constexpr size_t kMaxDumpHooks    = 512u;

struct LiveAccum {
    std::atomic<int64_t>  ticks[static_cast<size_t>(SubsystemId::Count)]{};
    std::atomic<uint32_t> wakeupQueue{0};
    std::atomic<uint32_t> primaryIslands{0};
    std::atomic<uint32_t> effectIslands{0};
    std::atomic<uint32_t> toiQueue{0};
    std::atomic<uint32_t> allocCount{0};
    std::atomic<uint64_t> allocBytes{0};
    std::atomic<uint32_t> lockWaitCount{0};
    std::atomic<int64_t>  lockWaitTicks{0};
};

LiveAccum g_accum{};

SRWLOCK     g_stateLock = SRWLOCK_INIT;
FrameSample g_ring[kRingCapacity]{};
size_t      g_ringWrite = 0;
size_t      g_ringCount = 0;
uint64_t    g_frameSeq  = 0;

HitchRecord g_hitches[kHitchCapacity]{};
size_t      g_hitchWrite = 0;
size_t      g_hitchCount = 0;
uint32_t    g_totalHitches = 0;

double              g_lastGpuMs        = 0.0;
bool                g_lastGpuValid     = false;
double              g_lastMvCamMs      = 0.0;
double              g_lastMvDynMs      = 0.0;
double              g_lastMvReactMs    = 0.0;
double              g_lastMvBlurMs     = 0.0;
double              g_lastFsr1EasuMs   = 0.0;
double              g_lastFsr3Ms       = 0.0;
double              g_lastFsr4Ms       = 0.0;
double              g_lastEnvCopyMs    = 0.0;
double              g_lastEnvReprojMs  = 0.0;
double              g_lastGpuPassMs[GpuPass_Count]{};

std::atomic<UpscalerHudTelemetryProviderFn> g_upscalerTelemetryProvider{nullptr};

double g_vramUsedMb   = 0.0;
double g_vramBudgetMb = 0.0;
double g_workingSetMb = 0.0;

ru::NoDestruct<std::filesystem::path> g_outputDir{};
bool                  g_isVanilla   = false;
double                g_qpcToMs     = 0.0;
int64_t               g_lastPresentEndQpc   = 0;
int64_t               g_presentStartQpc     = 0;
bool                  g_wasForeground       = true;
uint32_t              g_refocusCooldownFrames = 0u;
std::atomic<bool>     g_overlayEnabled{true};
std::atomic<bool>     g_dumpRequested{false};
std::atomic<bool>     g_dumpInProgress{false};

char     g_toastText[160]{};
int64_t  g_toastExpireQpc = 0;

const char* SubsystemName(SubsystemId id) noexcept {
    switch (id) {
        case SubsystemId::Main:          return "Main";
        case SubsystemId::ServerJob:     return "ServerJob";
        case SubsystemId::GameTime:      return "GameTime";
        case SubsystemId::Client:        return "Client";
        case SubsystemId::RenderJob:     return "RenderJob";
        case SubsystemId::Gpu:           return "GPU";
        case SubsystemId::Havok:         return "Havok";
        case SubsystemId::HavokPrimary:  return "HavokPrimary";
        case SubsystemId::HavokEffect:   return "HavokEffect";
        case SubsystemId::HavokToi:      return "HavokTOI";
        case SubsystemId::Streaming:     return "Streaming";
        case SubsystemId::Enlighten:     return "Enlighten";
        case SubsystemId::Audio:         return "Audio";
        case SubsystemId::Ui:            return "UI";
        case SubsystemId::LockWait:      return "LockWait";
        default:                         return "Other";
    }
}

void SetToastLocked(const char* text, double durationSec) noexcept {
    std::snprintf(g_toastText, sizeof(g_toastText), "%s", text ? text : "");
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_toastExpireQpc = QueryQpcNow() + static_cast<int64_t>(durationSec * static_cast<double>(freq.QuadPart));
}

double ComputeMedianMsLocked(size_t window, size_t& outValidCount) noexcept {
    outValidCount = 0u;
    if (g_ringCount == 0) {
        return 0.0;
    }
    double tmp[kRollingWindow]{};
    const size_t target   = (window < kRollingWindow) ? window : kRollingWindow;
    const size_t maxScan  = (g_ringCount < (kRollingWindow * 4u)) ? g_ringCount : (kRollingWindow * 4u);
    size_t validN         = 0u;
    for (size_t i = 0; i < maxScan && validN < target; ++i) {
        const size_t idx = (g_ringWrite + kRingCapacity - 1u - i) % kRingCapacity;
        const FrameSample& rs = g_ring[idx];
        if ((rs.flags & kFrameFlagBgThrottled) == 0u && rs.frameMs > 0.0) {
            tmp[validN++] = rs.frameMs;
        }
    }
    outValidCount = validN;
    if (validN == 0u) {
        return 0.0;
    }
    std::sort(tmp, tmp + validN);
    return tmp[validN / 2u];
}

struct DumpPayload {
    std::vector<FrameSample>         samples;
    std::vector<HitchRecord>         hitches;
    std::vector<InstalledHookRecord> hooks;
    std::filesystem::path            dir;
    bool                             isVanilla = false;
};

void ExecuteDumpPayload(const DumpPayload& payload) noexcept {
    const std::vector<FrameSample>& samples = payload.samples;
    const std::vector<HitchRecord>& hitches = payload.hitches;
    const std::vector<InstalledHookRecord>& hooks = payload.hooks;
    std::filesystem::path dir = payload.dir;
    const bool isVanilla = payload.isVanilla;

    if (dir.empty()) {
        dir = std::filesystem::current_path();
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char stem[96]{};
    std::snprintf(
        stem,
        sizeof(stem),
        "ru_profile_%s_%04u%02u%02u_%02u%02u%02u",
        isVanilla ? "vanilla" : "mod",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    const std::filesystem::path csvPath   = dir / (std::string(stem) + ".csv");
    const std::filesystem::path hitchPath = dir / (std::string(stem) + "_hitches.txt");

    {
        std::ofstream csv(csvPath, std::ios::trunc);
        if (csv.is_open()) {
            csv << "frame_index,frame_ms,main_ms,server_job_ms,gametime_ms,client_ms,render_job_ms,"
                   "gpu_ms,present_ms,lock_wait_ms,lock_wait_count,havok_ms,havok_primary_ms,"
                   "havok_effect_ms,havok_toi_ms,streaming_ms,enlighten_ms,audio_ms,ui_ms,"
                   "ru_mid_ms,ru_mid_calls,wakeup_queue,primary_islands,effect_islands,"
                   "toi_queue,alloc_count,alloc_bytes,flags,mv_cam_ms,mv_dyn_ms,mv_react_ms,mv_blur_ms,"
                   "fsr1_easu_ms,fsr3_ms,fsr4_ms,env_copy_ms,env_reproj_ms";
            for (size_t i = 0; i < GpuPass_Count; ++i) {
                csv << ',' << kGpuPassCsvNames[i];
            }
            csv << '\n';
            csv << std::fixed << std::setprecision(4);
            for (const FrameSample& s : samples) {
                csv << s.frameIndex << ','
                    << s.frameMs << ','
                    << s.mainMs << ','
                    << s.serverJobMs << ','
                    << s.gameTimeMs << ','
                    << s.clientMs << ','
                    << s.renderJobMs << ','
                    << s.gpuMs << ','
                    << s.presentMs << ','
                    << s.lockWaitMs << ','
                    << s.lockWaitCount << ','
                    << s.havokMs << ','
                    << s.havokPrimaryMs << ','
                    << s.havokEffectMs << ','
                    << s.havokToiMs << ','
                    << s.streamingMs << ','
                    << s.enlightenMs << ','
                    << s.audioMs << ','
                    << s.uiMs << ','
                    << s.ruMidHookMs << ','
                    << s.ruMidHookCalls << ','
                    << s.wakeupQueueCount << ','
                    << s.primaryActiveIslands << ','
                    << s.effectActiveIslands << ','
                    << s.toiQueueCount << ','
                    << s.allocCount << ','
                    << s.allocBytes << ','
                    << s.flags << ','
                    << s.mvCameraMs << ','
                    << s.mvDynamicMs << ','
                    << s.mvReactiveMs << ','
                    << s.mvMotionBlurMs << ','
                    << s.fsr1EasuMs << ','
                    << s.fsr3Ms << ','
                    << s.fsr4Ms << ','
                    << s.envCopyMs << ','
                    << s.envReprojMs;
                for (size_t i = 0; i < GpuPass_Count; ++i) {
                    csv << ',' << s.gpuPassMs[i];
                }
                csv << '\n';
            }
        }
    }

    {
        std::ofstream rep(hitchPath, std::ios::trunc);
        if (rep.is_open()) {
            rep << "Rivals-Unleashed Profiler Dump (" << (isVanilla ? "vanilla" : "modded") << ")\n";
            rep << "Captured frames: " << samples.size() << "\n";
            rep << "Hitches recorded: " << hitches.size() << "\n\n";

            if (!samples.empty()) {
                std::vector<double> ft;
                ft.reserve(samples.size());
                double sum = 0.0;
                size_t bgCount = 0u;
                for (const FrameSample& s : samples) {
                    if ((s.flags & kFrameFlagBgThrottled) != 0u) {
                        ++bgCount;
                        continue;
                    }
                    ft.push_back(s.frameMs);
                    sum += s.frameMs;
                }
                if (ft.empty()) {
                    bgCount = 0u;
                    for (const FrameSample& s : samples) {
                        ft.push_back(s.frameMs);
                        sum += s.frameMs;
                    }
                }
                std::sort(ft.begin(), ft.end());
                const double avg = sum / static_cast<double>(ft.size());
                const double p99 = ft[static_cast<size_t>(std::min(ft.size() - 1u, (ft.size() * 99u) / 100u))];
                const double p999 = ft[static_cast<size_t>(std::min(ft.size() - 1u, (ft.size() * 999u) / 1000u))];
                rep << std::fixed << std::setprecision(3);
                rep << "Summary: avg=" << avg << " ms (" << (avg > 0.0 ? 1000.0 / avg : 0.0) << " FPS)"
                    << ", p99=" << p99 << " ms (" << (p99 > 0.0 ? 1000.0 / p99 : 0.0) << " FPS)"
                    << ", p99.9=" << p999 << " ms (" << (p999 > 0.0 ? 1000.0 / p999 : 0.0) << " FPS)"
                    << ", max=" << ft.back() << " ms";
                if (bgCount > 0u) {
                    rep << " (excluded " << bgCount << " bg-throttled frames)";
                }
                rep << "\n";

                std::vector<double> mvCam, mvDyn, mvReact, mvBlur, mvTot;
                double sumCam = 0.0, sumDyn = 0.0, sumReact = 0.0, sumBlur = 0.0, sumTot = 0.0;
                for (const FrameSample& s : samples) {
                    if ((s.flags & kFrameFlagBgThrottled) != 0u) {
                        continue;
                    }
                    const double tot = s.mvCameraMs + s.mvDynamicMs + s.mvReactiveMs + s.mvMotionBlurMs;
                    if (tot > 0.0) {
                        mvCam.push_back(s.mvCameraMs);
                        mvDyn.push_back(s.mvDynamicMs);
                        mvReact.push_back(s.mvReactiveMs);
                        mvBlur.push_back(s.mvMotionBlurMs);
                        mvTot.push_back(tot);
                        sumCam   += s.mvCameraMs;
                        sumDyn   += s.mvDynamicMs;
                        sumReact += s.mvReactiveMs;
                        sumBlur  += s.mvMotionBlurMs;
                        sumTot   += tot;
                    }
                }
                if (!mvTot.empty()) {
                    std::sort(mvCam.begin(), mvCam.end());
                    std::sort(mvDyn.begin(), mvDyn.end());
                    std::sort(mvReact.begin(), mvReact.end());
                    std::sort(mvBlur.begin(), mvBlur.end());
                    std::sort(mvTot.begin(), mvTot.end());
                    const size_t n   = mvTot.size();
                    const size_t mid = n / 2u;
                    const size_t p99i = (std::min)(n - 1u, (n * 99u) / 100u);
                    const double invN = 1.0 / static_cast<double>(n);
                    rep << "MV GPU (" << n << " frames): "
                        << "cam avg=" << (sumCam * invN) << " med=" << mvCam[mid] << " p99=" << mvCam[p99i] << " ms | "
                        << "dyn avg=" << (sumDyn * invN) << " med=" << mvDyn[mid] << " p99=" << mvDyn[p99i] << " ms | "
                        << "react avg=" << (sumReact * invN) << " med=" << mvReact[mid] << " p99=" << mvReact[p99i] << " ms | "
                        << "blur avg=" << (sumBlur * invN) << " med=" << mvBlur[mid] << " p99=" << mvBlur[p99i] << " ms | "
                        << "tot avg=" << (sumTot * invN) << " med=" << mvTot[mid] << " p99=" << mvTot[p99i] << " ms\n";
                }
                {
                    constexpr size_t kExtraCount = 5u;
                    constexpr size_t kTotalCols  = GpuPass_Count + kExtraCount;
                    static const char* const kExtraNames[kExtraCount] = { "fsr1_easu", "fsr3", "fsr4", "env_copy", "env_reproj" };
                    std::vector<double> cols[kTotalCols];
                    double colSums[kTotalCols]{};
                    for (const FrameSample& s : samples) {
                        if ((s.flags & kFrameFlagBgThrottled) != 0u || (s.flags & kFrameFlagGpuValid) == 0u) {
                            continue;
                        }
                        for (size_t i = 0; i < GpuPass_Count; ++i) {
                            cols[i].push_back(s.gpuPassMs[i]);
                            colSums[i] += s.gpuPassMs[i];
                        }
                        const double extraVals[kExtraCount] = { s.fsr1EasuMs, s.fsr3Ms, s.fsr4Ms, s.envCopyMs, s.envReprojMs };
                        for (size_t i = 0; i < kExtraCount; ++i) {
                            cols[GpuPass_Count + i].push_back(extraVals[i]);
                            colSums[GpuPass_Count + i] += extraVals[i];
                        }
                    }
                    bool wroteHeader = false;
                    for (size_t i = 0; i < kTotalCols; ++i) {
                        if (cols[i].empty()) {
                            continue;
                        }
                        std::sort(cols[i].begin(), cols[i].end());
                        if (cols[i].back() <= 0.0005) {
                            continue;
                        }
                        if (!wroteHeader) {
                            rep << "GPU Passes (non-bg frames, avg / med / p99 ms):\n";
                            wroteHeader = true;
                        }
                        const size_t n    = cols[i].size();
                        const size_t mid  = n / 2u;
                        const size_t p99i = (std::min)(n - 1u, (n * 99u) / 100u);
                        const char* name  = (i < GpuPass_Count) ? kGpuPassShortNames[i] : kExtraNames[i - GpuPass_Count];
                        rep << "  " << name
                            << ": avg=" << (colSums[i] / static_cast<double>(n))
                            << " med=" << cols[i][mid]
                            << " p99=" << cols[i][p99i] << " ms\n";
                    }
                }
                rep << "\n";
            }

            rep << "Hitches:\n";
            rep << std::fixed << std::setprecision(3);
            for (const HitchRecord& h : hitches) {
                rep << "  frame=" << h.frameIndex
                    << " dt=" << h.frameMs << "ms (med=" << h.medianMs << "ms)"
                    << " top=" << h.topSubsys << ":" << h.topSubMs << "ms";
                if (h.topHook[0] != '\0') {
                    rep << " ru_hook=" << h.topHook << ":" << h.topHookMs << "ms";
                }
                rep << '\n';
            }

            const size_t hookCount = hooks.size();
            rep << "\nRegistered RU hooks (" << hookCount << "):\n";
            for (size_t i = 0; i < hookCount; ++i) {
                const char* k = (hooks[i].kind == 0) ? "inline" : ((hooks[i].kind == 1) ? "mid" : "vtable");
                rep << "  [" << k << "] 0x" << std::hex << hooks[i].target << std::dec
                    << " " << hooks[i].label << '\n';
            }
        }
    }

    char toast[160]{};
    std::snprintf(toast, sizeof(toast), "Saved %s.csv (%zu frames)", stem, samples.size());
    AcquireSRWLockExclusive(&g_stateLock);
    SetToastLocked(toast, 2.5);
    ReleaseSRWLockExclusive(&g_stateLock);
    ru::log::Info("Profiler: dumped %zu frames to %s", samples.size(), csvPath.string().c_str());
}

DWORD WINAPI DumpWorkerThreadProc(LPVOID param) {
    auto* payload = static_cast<DumpPayload*>(param);
    if (payload != nullptr) {
        ExecuteDumpPayload(*payload);
        delete payload;
    }
    g_dumpInProgress.store(false, std::memory_order_release);
    return 0;
}

void WriteDumpFiles() noexcept {
    if (g_dumpInProgress.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    auto* payload = new (std::nothrow) DumpPayload();
    if (payload == nullptr) {
        g_dumpInProgress.store(false, std::memory_order_release);
        return;
    }

    AcquireSRWLockShared(&g_stateLock);
    payload->dir       = *g_outputDir;
    payload->isVanilla = g_isVanilla;
    payload->samples.reserve(g_ringCount);
    for (size_t i = 0; i < g_ringCount; ++i) {
        const size_t idx = (g_ringWrite + kRingCapacity - g_ringCount + i) % kRingCapacity;
        payload->samples.push_back(g_ring[idx]);
    }
    payload->hitches.reserve(g_hitchCount);
    for (size_t i = 0; i < g_hitchCount; ++i) {
        const size_t idx = (g_hitchWrite + kHitchCapacity - g_hitchCount + i) % kHitchCapacity;
        payload->hitches.push_back(g_hitches[idx]);
    }
    ReleaseSRWLockShared(&g_stateLock);

    payload->hooks.resize(kMaxDumpHooks);
    const size_t hookCount = CopyInstalledHooks(payload->hooks.data(), kMaxDumpHooks);
    payload->hooks.resize(hookCount);

    HANDLE thread = CreateThread(nullptr, 0, &DumpWorkerThreadProc, payload, 0, nullptr);
    if (thread != nullptr) {
        CloseHandle(thread);
        return;
    }

    delete payload;
    g_dumpInProgress.store(false, std::memory_order_release);
}

void EmitTracyPlots(const FrameSample& s) noexcept {
    TracyPlot("Frame ms", s.frameMs);
    TracyPlot("Main ms", s.mainMs);
    TracyPlot("ServerJob ms", s.serverJobMs);
    TracyPlot("RenderJob ms", s.renderJobMs);
    TracyPlot("GPU ms", s.gpuMs);
    TracyPlot("Present ms", s.presentMs);
    TracyPlot("LockWait ms", s.lockWaitMs);
    TracyPlot("Havok ms", s.havokMs);
    TracyPlot("Havok Primary ms", s.havokPrimaryMs);
    TracyPlot("Havok Effect ms", s.havokEffectMs);
    TracyPlot("Havok TOI ms", s.havokToiMs);
    TracyPlot("Streaming ms", s.streamingMs);
    TracyPlot("Enlighten ms", s.enlightenMs);
    TracyPlot("Audio ms", s.audioMs);
    TracyPlot("UI ms", s.uiMs);
    TracyPlot("RU MidHooks ms", s.ruMidHookMs);
    TracyPlot("RU MidHook Calls", static_cast<int64_t>(s.ruMidHookCalls));
    TracyPlot("Havok Wakeup Queue", static_cast<int64_t>(s.wakeupQueueCount));
    TracyPlot("Havok Primary Islands", static_cast<int64_t>(s.primaryActiveIslands));
    TracyPlot("Havok Effect Islands", static_cast<int64_t>(s.effectActiveIslands));
    TracyPlot("Havok TOI Queue", static_cast<int64_t>(s.toiQueueCount));
    TracyPlot("Alloc Count", static_cast<int64_t>(s.allocCount));
    TracyPlot("Alloc KB", static_cast<double>(s.allocBytes) / 1024.0);
    if (g_vramBudgetMb > 0.0) {
        TracyPlot("VRAM Used MB", g_vramUsedMb);
    }
    if (g_workingSetMb > 0.0) {
        TracyPlot("RAM WorkingSet MB", g_workingSetMb);
    }
}

} // namespace

void InitProfilerCore(const std::filesystem::path& outputDir, bool isVanillaMode) noexcept {
    AcquireSRWLockExclusive(&g_stateLock);
    *g_outputDir  = outputDir;
    g_isVanilla   = isVanillaMode;
    g_qpcToMs     = QueryQpcFrequencyInvMs();
    ReleaseSRWLockExclusive(&g_stateLock);
}

void AddSubsystemTicks(SubsystemId id, int64_t ticks) noexcept {
    if (ticks <= 0) {
        return;
    }
    const size_t idx = static_cast<size_t>(id);
    if (idx < static_cast<size_t>(SubsystemId::Count)) {
        g_accum.ticks[idx].fetch_add(ticks, std::memory_order_relaxed);
    }
}

void SetHavokCounts(uint32_t wakeupQueue, uint32_t primaryIslands, uint32_t effectIslands, uint32_t toiQueue) noexcept {
    g_accum.wakeupQueue.store(wakeupQueue, std::memory_order_relaxed);
    g_accum.primaryIslands.store(primaryIslands, std::memory_order_relaxed);
    g_accum.effectIslands.store(effectIslands, std::memory_order_relaxed);
    g_accum.toiQueue.store(toiQueue, std::memory_order_relaxed);
}

void AddAllocStat(uint64_t bytes) noexcept {
    g_accum.allocCount.fetch_add(1u, std::memory_order_relaxed);
    g_accum.allocBytes.fetch_add(bytes, std::memory_order_relaxed);
}

void AddLockWaitTicks(int64_t ticks) noexcept {
    if (ticks <= 0) {
        return;
    }
    g_accum.lockWaitCount.fetch_add(1u, std::memory_order_relaxed);
    g_accum.lockWaitTicks.fetch_add(ticks, std::memory_order_relaxed);
}

void SetMemoryStats(double vramUsedMb, double vramBudgetMb, double workingSetMb) noexcept {
    AcquireSRWLockExclusive(&g_stateLock);
    g_vramUsedMb   = vramUsedMb;
    g_vramBudgetMb = vramBudgetMb;
    g_workingSetMb = workingSetMb;
    ReleaseSRWLockExclusive(&g_stateLock);
}

void SetLastGpuFrame(
    double        gpuMs,
    bool          valid,
    double        mvCamMs,
    double        mvDynMs,
    double        mvReactMs,
    double        mvBlurMs,
    double        fsr1EasuMs,
    double        fsr3Ms,
    double        fsr4Ms,
    double        envCopyMs,
    double        envReprojMs,
    const double* gpuPassMs) noexcept {
    AcquireSRWLockExclusive(&g_stateLock);
    g_lastGpuMs      = gpuMs;
    g_lastGpuValid   = valid;
    g_lastMvCamMs    = mvCamMs;
    g_lastMvDynMs    = mvDynMs;
    g_lastMvReactMs  = mvReactMs;
    g_lastMvBlurMs   = mvBlurMs;
    g_lastFsr1EasuMs = fsr1EasuMs;
    g_lastFsr3Ms     = fsr3Ms;
    g_lastFsr4Ms     = fsr4Ms;
    g_lastEnvCopyMs  = envCopyMs;
    g_lastEnvReprojMs = envReprojMs;
    if (gpuPassMs != nullptr) {
        std::memcpy(g_lastGpuPassMs, gpuPassMs, sizeof(g_lastGpuPassMs));
    } else {
        std::memset(g_lastGpuPassMs, 0, sizeof(g_lastGpuPassMs));
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

void SetUpscalerHudTelemetryProvider(UpscalerHudTelemetryProviderFn fn) noexcept {
    g_upscalerTelemetryProvider.store(fn, std::memory_order_release);
}

bool GetUpscalerHudTelemetry(UpscalerHudTelemetry& out) noexcept {
    out = UpscalerHudTelemetry{};
    const UpscalerHudTelemetryProviderFn fn =
        g_upscalerTelemetryProvider.load(std::memory_order_acquire);
    if (fn == nullptr) {
        return false;
    }
    return fn(out);
}

void BeginPresentFrame(void*) noexcept {
    g_presentStartQpc = QueryQpcNow();
}

void EndPresentFrame(void*) noexcept {
    const int64_t endQpc = QueryQpcNow();
    if (g_qpcToMs <= 0.0) {
        g_qpcToMs = QueryQpcFrequencyInvMs();
    }
    const double presentMs = (g_presentStartQpc > 0 && endQpc >= g_presentStartQpc)
                                 ? (static_cast<double>(endQpc - g_presentStartQpc) * g_qpcToMs)
                                 : 0.0;
    const double frameMs = (g_lastPresentEndQpc > 0 && endQpc > g_lastPresentEndQpc)
                               ? (static_cast<double>(endQpc - g_lastPresentEndQpc) * g_qpcToMs)
                               : 0.0;
    g_lastPresentEndQpc = endQpc;

    auto consumeTicksMs = [](SubsystemId id) -> double {
        const int64_t t = g_accum.ticks[static_cast<size_t>(id)].exchange(0, std::memory_order_relaxed);
        return (t > 0) ? (static_cast<double>(t) * g_qpcToMs) : 0.0;
    };

    FrameSample s{};
    s.frameMs        = frameMs;
    s.mainMs         = consumeTicksMs(SubsystemId::Main);
    s.serverJobMs    = consumeTicksMs(SubsystemId::ServerJob);
    s.gameTimeMs     = consumeTicksMs(SubsystemId::GameTime);
    s.clientMs       = consumeTicksMs(SubsystemId::Client);
    s.renderJobMs    = consumeTicksMs(SubsystemId::RenderJob);
    s.presentMs      = presentMs;
    s.havokMs        = consumeTicksMs(SubsystemId::Havok);
    s.havokPrimaryMs = consumeTicksMs(SubsystemId::HavokPrimary);
    s.havokEffectMs  = consumeTicksMs(SubsystemId::HavokEffect);
    s.havokToiMs     = consumeTicksMs(SubsystemId::HavokToi);
    s.streamingMs    = consumeTicksMs(SubsystemId::Streaming) +
                       consumeTicksMs(SubsystemId::TerrainChunk) +
                       consumeTicksMs(SubsystemId::VisualTerrain) +
                       consumeTicksMs(SubsystemId::TexUpload) +
                       consumeTicksMs(SubsystemId::MeshRead) +
                       consumeTicksMs(SubsystemId::AsyncIo) +
                       consumeTicksMs(SubsystemId::DeferredCreate) +
                       consumeTicksMs(SubsystemId::DeferredDestroy);
    s.enlightenMs    = consumeTicksMs(SubsystemId::Enlighten);
    s.audioMs        = consumeTicksMs(SubsystemId::Audio);
    s.uiMs           = consumeTicksMs(SubsystemId::Ui);

    const int64_t lockTicks = g_accum.lockWaitTicks.exchange(0, std::memory_order_relaxed);
    s.lockWaitMs    = (lockTicks > 0) ? (static_cast<double>(lockTicks) * g_qpcToMs) : 0.0;
    s.lockWaitCount = g_accum.lockWaitCount.exchange(0, std::memory_order_relaxed);

    s.wakeupQueueCount     = g_accum.wakeupQueue.load(std::memory_order_relaxed);
    s.primaryActiveIslands = g_accum.primaryIslands.load(std::memory_order_relaxed);
    s.effectActiveIslands  = g_accum.effectIslands.load(std::memory_order_relaxed);
    s.toiQueueCount        = g_accum.toiQueue.load(std::memory_order_relaxed);
    s.allocCount           = g_accum.allocCount.exchange(0u, std::memory_order_relaxed);
    s.allocBytes           = g_accum.allocBytes.exchange(0u, std::memory_order_relaxed);

    MidHookStatSnapshot topHooks[kTopHookDisplay]{};
    size_t   topHookCount  = 0;
    uint64_t totalMidCalls = 0;
    double   totalMidMs    = 0.0;
    size_t   activeHooks   = 0;
    ConsumeFrameMidHookSummary(topHooks, kTopHookDisplay, topHookCount, totalMidCalls, totalMidMs, activeHooks);
    (void)activeHooks;
    s.ruMidHookMs    = totalMidMs;
    s.ruMidHookCalls = static_cast<uint32_t>((totalMidCalls > 0xFFFFFFFFULL) ? 0xFFFFFFFFULL : totalMidCalls);

    if (HostIsInGarageOrHideout()) {
        s.flags |= kFrameFlagInGarage;
    }
    if (HostIsPhotoModeActive()) {
        s.flags |= kFrameFlagPhotoMode;
    }
    if (HostIsSimulationPaused()) {
        s.flags |= kFrameFlagSimPaused;
    }

    const bool isForeground = HostIsGameWindowForeground();
    if (!isForeground) {
        s.flags |= kFrameFlagBgThrottled;
        g_wasForeground         = false;
        g_refocusCooldownFrames = 4u;
    } else if (!g_wasForeground) {
        g_wasForeground = true;
        s.flags |= kFrameFlagBgThrottled;
        if (g_refocusCooldownFrames > 0u) {
            --g_refocusCooldownFrames;
        }
    } else if (g_refocusCooldownFrames > 0u) {
        s.flags |= kFrameFlagBgThrottled;
        --g_refocusCooldownFrames;
    }

    bool   isHitch  = false;
    double medianMs = 0.0;
    AcquireSRWLockExclusive(&g_stateLock);
    s.frameIndex   = ++g_frameSeq;
    s.gpuMs        = g_lastGpuMs;
    s.mvCameraMs     = g_lastMvCamMs;
    s.mvDynamicMs    = g_lastMvDynMs;
    s.mvReactiveMs   = g_lastMvReactMs;
    s.mvMotionBlurMs = g_lastMvBlurMs;
    s.fsr1EasuMs     = g_lastFsr1EasuMs;
    s.fsr3Ms         = g_lastFsr3Ms;
    s.fsr4Ms         = g_lastFsr4Ms;
    s.envCopyMs      = g_lastEnvCopyMs;
    s.envReprojMs    = g_lastEnvReprojMs;
    std::memcpy(s.gpuPassMs, g_lastGpuPassMs, sizeof(s.gpuPassMs));
    if (g_lastGpuValid) {
        s.flags |= kFrameFlagGpuValid;
    }

    if ((s.flags & kFrameFlagBgThrottled) == 0u && s.frameMs > 0.0) {
        size_t validMedianCount = 0u;
        medianMs = ComputeMedianMsLocked(kRollingWindow, validMedianCount);
        if (validMedianCount >= 16u && (s.frameMs > 25.0 || (medianMs > 1.0 && s.frameMs > 2.5 * medianMs))) {
            isHitch = true;
            s.flags |= kFrameFlagHitch;
        }
    }

    g_ring[g_ringWrite] = s;
    g_ringWrite = (g_ringWrite + 1u) % kRingCapacity;
    if (g_ringCount < kRingCapacity) {
        ++g_ringCount;
    }

    if (isHitch) {
        HitchRecord h{};
        h.frameIndex = s.frameIndex;
        h.frameMs    = s.frameMs;
        h.medianMs   = medianMs;
        struct Candidate { SubsystemId id; double ms; };
        const Candidate cands[] = {
            { SubsystemId::Main, s.mainMs },
            { SubsystemId::ServerJob, s.serverJobMs },
            { SubsystemId::RenderJob, s.renderJobMs },
            { SubsystemId::Gpu, s.gpuMs },
            { SubsystemId::Havok, s.havokMs },
            { SubsystemId::Streaming, s.streamingMs },
            { SubsystemId::Enlighten, s.enlightenMs },
            { SubsystemId::Audio, s.audioMs },
            { SubsystemId::Ui, s.uiMs },
            { SubsystemId::LockWait, s.lockWaitMs },
        };
        for (const Candidate& c : cands) {
            if (c.ms > h.topSubMs) {
                h.topSubMs  = c.ms;
                h.topSubsys = SubsystemName(c.id);
            }
        }
        if (topHookCount > 0) {
            std::snprintf(h.topHook, sizeof(h.topHook), "%s", topHooks[0].label);
            h.topHookMs = topHooks[0].frameMs;
        }
        g_hitches[g_hitchWrite] = h;
        g_hitchWrite = (g_hitchWrite + 1u) % kHitchCapacity;
        if (g_hitchCount < kHitchCapacity) {
            ++g_hitchCount;
        }
        ++g_totalHitches;
    }
    ReleaseSRWLockExclusive(&g_stateLock);

    if (tracy::IsProfilerStarted()) {
        if (isHitch) {
            char msg[160]{};
            const int n = std::snprintf(
                msg, sizeof(msg), "HITCH f#%llu: %.2f ms (med %.2f ms)",
                static_cast<unsigned long long>(s.frameIndex), s.frameMs, medianMs);
            const size_t len = (n > 0) ? (std::min)(static_cast<size_t>(n), sizeof(msg) - 1u) : 0u;
            TracyMessageC(msg, len, tracy::Color::Red3);
        }

        EmitTracyPlots(s);
        FrameMark;
    }

    if (g_dumpRequested.exchange(false, std::memory_order_acq_rel)) {
        WriteDumpFiles();
    }
}

bool IsOverlayEnabled() noexcept {
    return g_overlayEnabled.load(std::memory_order_relaxed);
}

void ToggleOverlayEnabled() noexcept {
    g_overlayEnabled.store(!g_overlayEnabled.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

void RequestCsvDump() noexcept {
    g_dumpRequested.store(true, std::memory_order_release);
}

void GetHudSnapshot(HudSnapshot& out) noexcept {
    out = HudSnapshot{};
    out.overlayEnabled = IsOverlayEnabled();
    out.tracyConnected = tracy::IsProfilerStarted() && TracyIsConnected;

    AcquireSRWLockShared(&g_stateLock);
    out.hitchCount = g_totalHitches;
    out.fsr1EasuMs = g_lastFsr1EasuMs;
    out.fsr3Ms     = g_lastFsr3Ms;
    out.fsr4Ms     = g_lastFsr4Ms;

    if (g_ringCount > 0) {
        const size_t latestIdx = (g_ringWrite + kRingCapacity - 1u) % kRingCapacity;
        const FrameSample& s = g_ring[latestIdx];
        out.frameMs     = s.frameMs;
        out.instantFps  = (s.frameMs > 0.001) ? (1000.0 / s.frameMs) : 0.0;
        out.mainMs      = s.mainMs;
        out.renderJobMs = s.renderJobMs;
        out.gpuMs       = s.gpuMs;
        out.havokMs     = s.havokMs;
        out.streamingMs = s.streamingMs;
        out.uiMs        = s.uiMs;
        out.ruMidHookMs = s.ruMidHookMs;
        out.lockWaitMs  = s.lockWaitMs;

        const size_t rollN = (g_ringCount < kRollingWindow) ? g_ringCount : kRollingWindow;
        double sorted[kRollingWindow]{};
        double sum = 0.0;
        size_t validN = 0;
        for (size_t i = 0; i < rollN; ++i) {
            const size_t idx = (g_ringWrite + kRingCapacity - 1u - i) % kRingCapacity;
            const FrameSample& rs = g_ring[idx];
            if ((rs.flags & kFrameFlagBgThrottled) == 0u && rs.frameMs > 0.001) {
                sorted[validN++] = rs.frameMs;
                sum += rs.frameMs;
            }
        }
        if (validN == 0) {
            for (size_t i = 0; i < rollN; ++i) {
                const size_t idx = (g_ringWrite + kRingCapacity - 1u - i) % kRingCapacity;
                const double dt = g_ring[idx].frameMs;
                if (dt > 0.001) {
                    sorted[validN++] = dt;
                    sum += dt;
                }
            }
        }
        if (validN > 0) {
            std::sort(sorted, sorted + validN);
            const double avgMs  = sum / static_cast<double>(validN);
            const double p99Ms  = sorted[(validN * 99u) / 100u];
            const double p999Ms = sorted[(validN * 999u) / 1000u];
            out.avgFps   = 1000.0 / avgMs;
            out.low1Fps  = 1000.0 / p99Ms;
            out.low01Fps = 1000.0 / p999Ms;
        }

        const size_t sparkN = (g_ringCount < kSparklineLen) ? g_ringCount : kSparklineLen;
        for (size_t i = 0; i < sparkN; ++i) {
            const size_t idx = (g_ringWrite + kRingCapacity - sparkN + i) % kRingCapacity;
            const FrameSample& ss = g_ring[idx];
            out.sparklineMs[i]    = ss.frameMs;
            out.sparklineHitch[i] = ((ss.flags & kFrameFlagHitch) != 0u) ? 1u : 0u;
        }
        out.sparklineCount = sparkN;
    }

    if (g_toastExpireQpc > 0 && QueryQpcNow() < g_toastExpireQpc && g_toastText[0] != '\0') {
        std::snprintf(out.toastText, sizeof(out.toastText), "%s", g_toastText);
        out.showToast = true;
    }
    ReleaseSRWLockShared(&g_stateLock);
}

} // namespace ru::profiler
