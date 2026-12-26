// SPDX-License-Identifier: MIT
#include "frostbite/Lz4FastDecoder.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>
#include <intrin.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::frostbite {
namespace {

constexpr uintptr_t kAddrLz4DecompressSafe      = 0x140144AD0ULL;
constexpr uintptr_t kAddrLz4DecompressSafeEnd   = 0x140144D7EULL;
constexpr uintptr_t kAddrCasJobRunSync          = 0x14012A6E0ULL;
constexpr uintptr_t kAddrCasJobRunSyncEnd       = 0x14012A76DULL;
constexpr uintptr_t kAddrCasJobProcessNextBlock = 0x14012A4D0ULL;
constexpr uintptr_t kAddrCasJobProcessNextEnd   = 0x14012A6DCULL;

constexpr size_t   kOffCasJobBlockCount = 0x20ULL;
constexpr size_t   kCasScratchBytes     = 0x20000ULL; // Two 64 KiB scratch buffers per worker
constexpr size_t   kCasScratchHalf      = 0x10000ULL;
constexpr uint32_t kMinParallelBlocks   = 4u;
constexpr uint32_t kMaxHelperWorkers    = 3u; // Up to 4 threads including the caller

constexpr uint8_t kSigLz4DecompressSafe[16] = {
    0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x18, 0x49,
    0x89, 0x6B, 0x20, 0x56, 0x57, 0x41, 0x54, 0x41,
};
constexpr uint8_t kSigCasJobRunSync[16] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigCasJobProcessNextBlock[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x56, 0x41,
    0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,
};

using FnProcessNextBlock = uint8_t(__fastcall*)(void* jobCtx, void* scratchA, void* scratchB);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_lz4DecompressHook{};
ru::NoDestruct<SafetyHookInline> g_runSyncHook{};
std::atomic<uint32_t>            g_activeCalls{0u};

// Persistent low-latency worker pool for multi-block CasDecompressJob::runSync calls.
// Lazily started on first qualifying multi-block batch so no threads spawn during hook init.
INIT_ONCE             g_poolInitOnce  = INIT_ONCE_STATIC_INIT;
SRWLOCK               g_workLock      = SRWLOCK_INIT;
CONDITION_VARIABLE    g_workCv        = CONDITION_VARIABLE_INIT;
std::atomic_flag      g_poolBusy      = ATOMIC_FLAG_INIT;
std::atomic<void*>    g_activeJobCtx{nullptr};
std::atomic<uint64_t> g_workEpoch{0ULL};
std::atomic<uint32_t> g_targetWorkers{0u};
std::atomic<uint32_t> g_doneWorkers{0u};
std::atomic<bool>     g_poolStop{false};
uint32_t              g_workerCount   = 0u;
uint8_t*              g_callerScratch = nullptr;
HANDLE                g_workerThreads[kMaxHelperWorkers]{};

struct WorkerParam {
    uint32_t index   = 0u;
    uint8_t* scratch = nullptr;
};
WorkerParam g_workerParams[kMaxHelperWorkers]{};

bool CpuSupportsSsse3() noexcept {
    int regs[4]{};
    __cpuid(regs, 1);
    return (regs[2] & (1 << 9)) != 0;
}

DWORD WINAPI CasDecompressWorkerProc(LPVOID param) {
    const auto* wp = static_cast<const WorkerParam*>(param);
    const uint32_t workerIdx = wp->index;
    uint8_t* const scratch = wp->scratch;
    if (scratch == nullptr) {
        return 1u;
    }

    const auto processNext = reinterpret_cast<FnProcessNextBlock>(kAddrCasJobProcessNextBlock);
    uint64_t seenEpoch = 0ULL;

    for (;;) {
        uint64_t curEpoch = g_workEpoch.load(std::memory_order_acquire);
        for (int spin = 0; spin < 200 && curEpoch == seenEpoch; ++spin) {
            if (g_poolStop.load(std::memory_order_relaxed)) {
                VirtualFree(scratch, 0u, MEM_RELEASE);
                return 0u;
            }
            _mm_pause();
            curEpoch = g_workEpoch.load(std::memory_order_acquire);
        }

        if (curEpoch == seenEpoch) {
            AcquireSRWLockExclusive(&g_workLock);
            while (g_workEpoch.load(std::memory_order_relaxed) == seenEpoch &&
                   !g_poolStop.load(std::memory_order_relaxed)) {
                SleepConditionVariableSRW(&g_workCv, &g_workLock, INFINITE, 0u);
            }
            curEpoch = g_workEpoch.load(std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&g_workLock);
        }

        if (g_poolStop.load(std::memory_order_relaxed)) {
            VirtualFree(scratch, 0u, MEM_RELEASE);
            return 0u;
        }

        seenEpoch = curEpoch;
        if (workerIdx < g_targetWorkers.load(std::memory_order_relaxed)) {
            void* const jobCtx = g_activeJobCtx.load(std::memory_order_acquire);
            if (jobCtx != nullptr) {
                while (processNext(jobCtx, scratch, scratch + kCasScratchHalf) != 0u) {
                }
            }
            g_doneWorkers.fetch_add(1u, std::memory_order_release);
        }
    }
}

BOOL CALLBACK InitPoolOnce(PINIT_ONCE, PVOID, PVOID*) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uint32_t logicalCores = (si.dwNumberOfProcessors > 0u) ? si.dwNumberOfProcessors : 1u;
    const uint32_t desired = (logicalCores >= 4u)
        ? std::min(kMaxHelperWorkers, logicalCores / 2u)
        : 0u;
    if (desired == 0u) {
        return TRUE;
    }

    auto* const callerBuf = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kCasScratchBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (callerBuf == nullptr) {
        return TRUE;
    }

    uint32_t started = 0u;
    for (uint32_t i = 0u; i < desired; ++i) {
        auto* const workerScratch = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kCasScratchBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (workerScratch == nullptr) {
            break;
        }
        g_workerParams[started].index   = started;
        g_workerParams[started].scratch = workerScratch;
        HANDLE h = CreateThread(nullptr, 0u, &CasDecompressWorkerProc, &g_workerParams[started], 0u, nullptr);
        if (h == nullptr) {
            VirtualFree(workerScratch, 0u, MEM_RELEASE);
            g_workerParams[started].scratch = nullptr;
            break;
        }
        SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);
        g_workerThreads[started++] = h;
    }

    if (started == 0u) {
        VirtualFree(callerBuf, 0u, MEM_RELEASE);
        return TRUE;
    }

    g_callerScratch = callerBuf;
    g_workerCount   = started;
    log::Info("Lz4FastDecoder: started %u CAS decompress worker thread(s) (%u-way parallel runSync).",
              started, started + 1u);
    return TRUE;
}

int32_t __fastcall Hooked_Lz4DecompressSafeSsse3(
    const char* src,
    char*       dst,
    int32_t     compressedSize,
    int32_t     maxDecompressedSize) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const int32_t result = RuLz4DecompressSafeSsse3Asm(src, dst, compressedSize, maxDecompressedSize);
    if (result < 0 && *g_lz4DecompressHook) {
        return g_lz4DecompressHook->call<int32_t>(src, dst, compressedSize, maxDecompressedSize);
    }
    return result;
}

int32_t __fastcall Hooked_Lz4DecompressSafeSse2(
    const char* src,
    char*       dst,
    int32_t     compressedSize,
    int32_t     maxDecompressedSize) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const int32_t result = DecompressBlockSafe(src, dst, compressedSize, maxDecompressedSize);
    if (result < 0 && *g_lz4DecompressHook) {
        return g_lz4DecompressHook->call<int32_t>(src, dst, compressedSize, maxDecompressedSize);
    }
    return result;
}

void ShutdownLz4FastDecoder() noexcept {
    g_poolStop.store(true, std::memory_order_release);
    AcquireSRWLockExclusive(&g_workLock);
    ReleaseSRWLockExclusive(&g_workLock);
    WakeAllConditionVariable(&g_workCv);

    const uint32_t count = g_workerCount;
    if (count > 0u) {
        (void)WaitForMultipleObjects(count, g_workerThreads, TRUE, 2000u);
        for (uint32_t i = 0u; i < count; ++i) {
            if (g_workerThreads[i] != nullptr) {
                CloseHandle(g_workerThreads[i]);
                g_workerThreads[i] = nullptr;
            }
        }
    }

    if (!g_poolBusy.test_and_set(std::memory_order_acquire)) {
        if (g_callerScratch != nullptr) {
            VirtualFree(g_callerScratch, 0u, MEM_RELEASE);
            g_callerScratch = nullptr;
        }
        g_workerCount = 0u;
        g_poolBusy.clear(std::memory_order_release);
    }
}

void __fastcall Hooked_CasRunSync(void* jobCtx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);

    uint32_t blockCount = 0u;
    if (g_poolStop.load(std::memory_order_acquire) ||
        jobCtx == nullptr ||
        !ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(jobCtx) + kOffCasJobBlockCount, blockCount) ||
        blockCount < kMinParallelBlocks) {
        g_runSyncHook->call<void>(jobCtx);
        return;
    }

    if (g_poolBusy.test_and_set(std::memory_order_acquire)) {
        g_runSyncHook->call<void>(jobCtx);
        return;
    }

    InitOnceExecuteOnce(&g_poolInitOnce, &InitPoolOnce, nullptr, nullptr);
    if (g_workerCount == 0u || g_callerScratch == nullptr) {
        g_poolBusy.clear(std::memory_order_release);
        g_runSyncHook->call<void>(jobCtx);
        return;
    }

    const uint32_t targetWorkers = std::min(g_workerCount, blockCount - 1u);
    g_activeJobCtx.store(jobCtx, std::memory_order_relaxed);
    g_targetWorkers.store(targetWorkers, std::memory_order_relaxed);
    g_doneWorkers.store(0u, std::memory_order_relaxed);

    AcquireSRWLockExclusive(&g_workLock);
    g_workEpoch.fetch_add(1ULL, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_workLock);
    WakeAllConditionVariable(&g_workCv);

    const auto processNext = reinterpret_cast<FnProcessNextBlock>(kAddrCasJobProcessNextBlock);
    while (processNext(jobCtx, g_callerScratch, g_callerScratch + kCasScratchHalf) != 0u) {
    }

    uint32_t spins = 0u;
    while (g_doneWorkers.load(std::memory_order_acquire) < targetWorkers) {
        if (++spins > 2048u) {
            SwitchToThread();
        } else {
            _mm_pause();
        }
    }

    g_activeJobCtx.store(nullptr, std::memory_order_release);
    g_poolBusy.clear(std::memory_order_release);
}

} // namespace

void InstallLz4FastDecoder() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    const bool useSsse3 = CpuSupportsSsse3();
    void* const lz4Detour = useSsse3
        ? reinterpret_cast<void*>(&Hooked_Lz4DecompressSafeSsse3)
        : reinterpret_cast<void*>(&Hooked_Lz4DecompressSafeSse2);

    bool lz4Ok = false;
    {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeCalls, 200);
        if (tx.AddInlineVerified(
                g_lz4DecompressHook,
                kAddrLz4DecompressSafe,
                kAddrLz4DecompressSafeEnd,
                kSigLz4DecompressSafe,
                sizeof(kSigLz4DecompressSafe),
                lz4Detour,
                "Lz4FastDecoder(LZ4::decompressSafe)",
                true)) {
            tx.Commit();
            lz4Ok = true;
            log::Info("Lz4FastDecoder: armed %s LZ4 block decompressor at 0x%llX.",
                      useSsse3 ? "MASM SSSE3" : "SSE2",
                      static_cast<unsigned long long>(kAddrLz4DecompressSafe));
        } else {
            tx.Rollback();
            log::Warn("Lz4FastDecoder: signature or .pdata mismatch at 0x%llX; keeping stock LZ4 decoder.",
                      static_cast<unsigned long long>(kAddrLz4DecompressSafe));
        }
    }

    if (!lz4Ok) {
        return;
    }

    const bool processNextOk =
        ru::hooks::VerifyFunctionPdata(
            kAddrCasJobProcessNextBlock,
            kAddrCasJobProcessNextEnd,
            "CasDecompressJob::processNextBlock",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrCasJobProcessNextBlock,
            kSigCasJobProcessNextBlock,
            sizeof(kSigCasJobProcessNextBlock),
            "CasDecompressJob::processNextBlock");
    if (!processNextOk) {
        log::Warn("Lz4FastDecoder: processNextBlock verification failed; skipping parallel runSync.");
        return;
    }

    ru::hooks::HookTransaction txRun;
    txRun.SetDrainCounter(&g_activeCalls, 200);
    if (txRun.AddInlineVerified(
            g_runSyncHook,
            kAddrCasJobRunSync,
            kAddrCasJobRunSyncEnd,
            kSigCasJobRunSync,
            sizeof(kSigCasJobRunSync),
            reinterpret_cast<void*>(&Hooked_CasRunSync),
            "Lz4FastDecoder(CasDecompressJob::runSync)",
            true)) {
        txRun.Commit();
        ru::events::RegisterOnCleanExit(&ShutdownLz4FastDecoder);
        log::Info("Lz4FastDecoder: armed parallel CasDecompressJob::runSync hook at 0x%llX (minBlocks=%u).",
                  static_cast<unsigned long long>(kAddrCasJobRunSync),
                  kMinParallelBlocks);
    } else {
        txRun.Rollback();
        log::Warn("Lz4FastDecoder: CasDecompressJob::runSync verification failed; keeping single-thread runSync.");
    }
}

} // namespace ru::frostbite
