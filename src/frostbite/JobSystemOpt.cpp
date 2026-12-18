// SPDX-License-Identifier: MIT
#include "frostbite/JobSystemOpt.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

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

ru::NoDestruct<SafetyHookMid> g_addWorkerMidHook{};
std::atomic<uint32_t>         g_activeCalls{0u};
std::atomic<bool>             g_installed{false};
std::atomic<bool>             g_coreSettingsPatched{false};
std::atomic<uint32_t>         g_configuredWorkerCount{5u};
std::atomic<uint32_t>         g_hwCpuCount{6u};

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
    ru::log::Info(
        "JobSystemOpt: MaxProcessorCount 6 -> %d (hwCpus=%d, targetWorkers=%u), JobThreadPriority -1 -> 0%s",
        targetMaxProc,
        hwCpus,
        g_configuredWorkerCount.load(std::memory_order_acquire),
        midHookArmed ? " (Job1/Job5=+1, physical-core scheduling enabled)" : "");
}

void ShutdownJobSystemOpt() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (*g_addWorkerMidHook) {
        (void)g_addWorkerMidHook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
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
