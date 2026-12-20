// SPDX-License-Identifier: MIT
#include "frostbite/JobSystemOpt.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <intrin.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace ru::frostbite {
namespace {

constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);

// Static fb::CoreSettings block (.data):
//   +0x00 (0x141A7A170): int32 ProcessorCount        = -1
//   +0x04 (0x141A7A174): int32 MaxProcessorCount     =  6
//   +0x08 (0x141A7A178): int32 MinProcessorCount     =  4
//   +0x0C (0x141A7A17C): int32 MinFreeProcessorCount =  1
//   +0x10 (0x141A7A180): int32 JobThreadPriority     = -1 (THREAD_PRIORITY_BELOW_NORMAL)
constexpr uintptr_t kAddrCoreSettingsBase = 0x141A7A170ULL;

struct CoreSettingsBlock {
    int32_t processorCount;
    int32_t maxProcessorCount;
    int32_t minProcessorCount;
    int32_t minFreeProcessorCount;
    int32_t jobThreadPriority;
};
static_assert(sizeof(CoreSettingsBlock) == 20u);

constexpr CoreSettingsBlock kExpectedCoreSettings{-1, 6, 4, 1, -1};

// fb::JobManager::init (.pdata 0x140132220..0x140132608):
//   0x1401324CF: 48 8D 85 A0 00 00 00  lea rax, [rbp+0xA0]
//   0x1401324D6: 48 89 44 24 60        mov qword ptr [rsp+0x60], rax
// At 0x1401324CF:
//   ebx          = 1-based worker index (1=Render Job1, 5=Server Job5, 6+=general)
//   esi          = total processor slot count (spawns esi - 1 worker threads)
//   [rsp + 0x50] = int32 ThreadParameters.mnPriority
//   [rsp + 0x54] = int32 ThreadParameters.mnProcessor (-1 -> MAXIMUM_PROCESSORS = no ideal hint)
constexpr uintptr_t kAddrJobManagerInitBegin      = 0x140132220ULL;
constexpr uintptr_t kAddrJobManagerInitEnd        = 0x140132608ULL;
constexpr uintptr_t kAddrJobManagerAddWorkerMid   = 0x1401324CFULL;
constexpr uint8_t   kSigJobManagerAddWorkerMid[12] = {
    0x48, 0x8D, 0x85, 0xA0, 0x00, 0x00, 0x00, // lea rax, [rbp+0xA0]
    0x48, 0x89, 0x44, 0x24, 0x60,             // mov qword ptr [rsp+0x60], rax
};

constexpr int32_t kMinMaxProcessorCount = 6;
constexpr int32_t kMaxMaxProcessorCount = 16; // Bounded by EntityGrid's 16-job cap

// CPU-08: fb::JobManager::waitForJobImpl (.pdata 0x140134540..0x1401345B7) loops
// tryRunOneJob + unconditional SwitchToThread() pounding [sched+0x328] every iteration.
// Replace with work-stealing + progressive _mm_pause -> SwitchToThread backoff.
// Avoid Sleep(1) on the hot wait path so Main/Render never stall 1-15.6 ms on timer coalescing.
constexpr uintptr_t kAddrWaitForJobImplBegin     = 0x140134540ULL;
constexpr uintptr_t kAddrWaitForJobImplEnd       = 0x1401345B7ULL;
constexpr uintptr_t kGlobalJobManagerPtr         = 0x141A7A138ULL;
constexpr uintptr_t kAddrJobAcquireContext       = 0x14070F790ULL;
constexpr uintptr_t kAddrJobIsFinished           = 0x1407112E0ULL;
constexpr uintptr_t kAddrJobTryRunOneJob         = 0x140711880ULL;
constexpr uintptr_t kAddrJobReleaseContext       = 0x1407113C0ULL;
constexpr uint8_t   kSigWaitForJobImplProlog[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x48, 0x8B, 0xF9, 0x48, 0x8B, 0x0D,
};

// CPU-13: EA::Thread::Mutex::Lock (.pdata 0x1401B3660..0x1401B3732) immediately calls
// Sleep(1) after a failed TryEnterCriticalSection for timed intra-process locks, stalling
// 1-15.6 ms on brief contention. Delegate infinite and kernel-handle locks verbatim; use
// _mm_pause -> SwitchToThread -> Sleep(1) backoff on finite-timeout intra-process locks.
constexpr uintptr_t kAddrEaMutexLockBegin        = 0x1401B3660ULL;
constexpr uintptr_t kAddrEaMutexLockEnd          = 0x1401B3732ULL;
constexpr uint8_t   kSigEaMutexLockProlog[16]    = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xEC, 0x20, 0x80, 0x79, 0x2C, 0x00, 0x48, 0x8B,
};

ru::NoDestruct<SafetyHookMid>    g_addWorkerMidHook{};
ru::NoDestruct<SafetyHookInline> g_waitForJobImplHook{};
ru::NoDestruct<SafetyHookInline> g_eaMutexLockHook{};
std::atomic<uint32_t>            g_activeCalls{0u};
std::atomic<bool>                g_installed{false};
std::atomic<bool>                g_coreSettingsPatched{false};
std::atomic<uint32_t>            g_configuredWorkerCount{5u};
std::atomic<uint32_t>            g_hwCpuCount{6u};

int32_t __fastcall Hooked_EaMutexLock(void* mutex, const uint64_t* pTimeout) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (mutex == nullptr ||
        pTimeout == nullptr ||
        *pTimeout == UINT64_MAX ||
        *reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(mutex) + 0x2CULL) == 0u) {
        return g_eaMutexLockHook->call<int32_t>(mutex, pTimeout);
    }

    auto* const cs        = reinterpret_cast<CRITICAL_SECTION*>(mutex);
    auto* const lockCount = reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(mutex) + 0x28ULL);
    if (TryEnterCriticalSection(cs)) {
        return ++(*lockCount);
    }

    const uint64_t deadline = *pTimeout;
    uint32_t       spin     = 0u;
    while (GetTickCount64() < deadline) {
        if (spin < 32u) {
            for (int p = 0; p < 8; ++p) {
                _mm_pause();
            }
        } else if (spin < 96u) {
            SwitchToThread();
        } else {
            Sleep(1u);
        }
        ++spin;
        if (TryEnterCriticalSection(cs)) {
            return ++(*lockCount);
        }
    }
    return static_cast<int32_t>(0xFFFFFFFEu);
}

void __fastcall Hooked_WaitForJobImpl(void* jobHandle) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    using AcquireCtxFn = void*(__fastcall*)(void*);
    using IsDoneFn     = bool(__fastcall*)(void*);
    using TryRunOneFn  = bool(__fastcall*)(void*, uint32_t);
    using ReleaseCtxFn = void(__fastcall*)(void*, void*);

    void* const jobMgr = *reinterpret_cast<void* const*>(kGlobalJobManagerPtr);
    void* const jobCtx = reinterpret_cast<AcquireCtxFn>(kAddrJobAcquireContext)(jobMgr);
    auto isDone        = reinterpret_cast<IsDoneFn>(kAddrJobIsFinished);
    auto tryRunOne     = reinterpret_cast<TryRunOneFn>(kAddrJobTryRunOneJob);

    uint32_t idleIters = 0u;
    while (!isDone(jobHandle)) {
        if (tryRunOne(jobCtx, 1u)) {
            idleIters = 0u;
            continue;
        }
        ++idleIters;
        if (idleIters < 64u) {
            for (int p = 0; p < 8; ++p) {
                _mm_pause();
            }
        } else {
            SwitchToThread();
        }
    }

    reinterpret_cast<ReleaseCtxFn>(kAddrJobReleaseContext)(jobMgr, jobCtx);
}

void OnJobManagerAddWorkerMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
    const uint32_t workerIdx = static_cast<uint32_t>(ctx.rbx & 0xFFFFFFFFULL);
    const uint32_t totalSlots = static_cast<uint32_t>(ctx.rsi & 0xFFFFFFFFULL);
    if (totalSlots >= 2u) {
        g_configuredWorkerCount.store(totalSlots - 1u, std::memory_order_release);
    }

    // Match Main Thread 1's ABOVE_NORMAL (+1) priority for Render (Job1) and SP Server (Job5)
    // while keeping general job workers at NORMAL (0) to eliminate 2-level priority inversion.
    if (workerIdx == 1u || workerIdx == 5u) {
        (void)ru::seh::WriteFieldSafeNoProtect<int32_t>(origRsp + 0x50ULL, THREAD_PRIORITY_ABOVE_NORMAL);
    }

    // On 8+ logical-processor CPUs, pass -1 (which EA::Thread::SetProcessor maps to
    // MAXIMUM_PROCESSORS = 0x40) instead of sequential logical IDs 1..N so Windows
    // spreads job workers across physical cores rather than clustering onto SMT siblings 0..2.
    if (g_hwCpuCount.load(std::memory_order_acquire) >= 8u) {
        (void)ru::seh::WriteFieldSafeNoProtect<int32_t>(origRsp + 0x54ULL, -1);
    }
}

} // namespace

void InstallJobSystemOpt() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    const int32_t hwCpus = std::max<int32_t>(1, static_cast<int32_t>(sysInfo.dwNumberOfProcessors));
    g_hwCpuCount.store(static_cast<uint32_t>(hwCpus), std::memory_order_release);

    const int32_t targetMaxProc = std::clamp<int32_t>(hwCpus, kMinMaxProcessorCount, kMaxMaxProcessorCount);
    const int32_t effectiveSlots = std::max<int32_t>(2, std::min<int32_t>(targetMaxProc, std::max<int32_t>(2, hwCpus - 1)));
    g_configuredWorkerCount.store(static_cast<uint32_t>(effectiveSlots - 1), std::memory_order_release);

    CoreSettingsBlock patched = kExpectedCoreSettings;
    patched.maxProcessorCount = targetMaxProc;
    patched.jobThreadPriority = THREAD_PRIORITY_NORMAL;

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls);

    if (!tx.AddBytePatchVerified(
            kAddrCoreSettingsBase,
            &kExpectedCoreSettings,
            &patched,
            sizeof(CoreSettingsBlock),
            "JobSystemOpt::CoreSettings")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    bool midHookArmed = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrJobManagerAddWorkerMid,
            kAddrJobManagerInitBegin,
            kAddrJobManagerInitEnd,
            "JobSystemOpt::JobManager::init",
            true)) {
        midHookArmed = tx.AddMidVerified(
            g_addWorkerMidHook,
            kAddrJobManagerAddWorkerMid,
            kSigJobManagerAddWorkerMid,
            sizeof(kSigJobManagerAddWorkerMid),
            &OnJobManagerAddWorkerMid,
            "JobSystemOpt::JobManager::init");
    }

    tx.Commit();
    g_coreSettingsPatched.store(true, std::memory_order_release);

    bool waitBackoffOk = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrWaitForJobImplBegin, kAddrWaitForJobImplEnd,
            kSigWaitForJobImplProlog, sizeof(kSigWaitForJobImplProlog),
            "JobManager::waitForJobImpl")) {
        ru::hooks::HookTransaction waitTx;
        waitTx.SetDrainCounter(&g_activeCalls, 200);
        if (waitTx.AddInlineVerified(
                g_waitForJobImplHook,
                kAddrWaitForJobImplBegin,
                kAddrWaitForJobImplEnd,
                kSigWaitForJobImplProlog,
                sizeof(kSigWaitForJobImplProlog),
                reinterpret_cast<void*>(&Hooked_WaitForJobImpl),
                "JobManager::waitForJobImpl(Backoff)",
                true)) {
            waitTx.Commit();
            waitBackoffOk = true;
        }
    }

    bool eaMutexBackoffOk = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrEaMutexLockBegin, kAddrEaMutexLockEnd,
            kSigEaMutexLockProlog, sizeof(kSigEaMutexLockProlog),
            "EA::Thread::Mutex::Lock")) {
        ru::hooks::HookTransaction mutexTx;
        mutexTx.SetDrainCounter(&g_activeCalls, 200);
        if (mutexTx.AddInlineVerified(
                g_eaMutexLockHook,
                kAddrEaMutexLockBegin,
                kAddrEaMutexLockEnd,
                kSigEaMutexLockProlog,
                sizeof(kSigEaMutexLockProlog),
                reinterpret_cast<void*>(&Hooked_EaMutexLock),
                "EA::Thread::Mutex::Lock(Backoff)",
                true)) {
            mutexTx.Commit();
            eaMutexBackoffOk = true;
        }
    }

    ru::log::Info(
        "JobSystemOpt: MaxProcessorCount 6 -> %d (hwCpus=%d, targetWorkers=%u), JobThreadPriority -1 -> 0%s, waitBackoff=%d, mutexBackoff=%d",
        targetMaxProc,
        hwCpus,
        g_configuredWorkerCount.load(std::memory_order_acquire),
        midHookArmed ? " (Job1/Job5=+1, physical-core scheduling enabled)" : "",
        waitBackoffOk ? 1 : 0,
        eaMutexBackoffOk ? 1 : 0);
}

void ShutdownJobSystemOpt() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_eaMutexLockHook) {
        (void)g_eaMutexLockHook->disable();
    }
    if (*g_waitForJobImplHook) {
        (void)g_waitForJobImplHook->disable();
    }
    if (*g_addWorkerMidHook) {
        (void)g_addWorkerMidHook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
        g_eaMutexLockHook->reset();
        g_waitForJobImplHook->reset();
        g_addWorkerMidHook->reset();
    }

    if (g_coreSettingsPatched.exchange(false, std::memory_order_acq_rel)) {
        (void)ru::mem::PatchBytes(kAddrCoreSettingsBase, &kExpectedCoreSettings, sizeof(CoreSettingsBlock));
    }
}

uint32_t GetConfiguredJobWorkerCount() noexcept {
    return g_configuredWorkerCount.load(std::memory_order_acquire);
}

} // namespace ru::frostbite
