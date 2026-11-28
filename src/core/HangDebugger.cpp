// SPDX-License-Identifier: MIT
#include "core/HangDebugger.h"

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"

#include <windows.h>
#include <tlhelp32.h>
#pragma warning(push, 0)
#include <Zydis.h>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

namespace ru::diag {
namespace {

constexpr uintptr_t kNfsExeBase    = 0x140000000ULL;
constexpr uintptr_t kNfsExeEnd     = 0x1420BD000ULL;
constexpr size_t    kMaxUnwindFrames = 14;
constexpr double    kStallSecondsThreshold = 4.0;

std::atomic<bool>     g_installed{false};
std::atomic<uint64_t> g_presentCount{0};
std::atomic<int64_t>  g_lastPresentQpc{0};
std::atomic<uintptr_t> g_gameHwnd{0};
int64_t               g_qpcFreq = 0;

HANDLE g_stopEvent      = nullptr;
HANDLE g_watchdogThread = nullptr;
PVOID  g_vehContinueHandle = nullptr;
std::atomic<bool> g_crashLogged{false};

struct UnwindResult {
    uintptr_t frames[kMaxUnwindFrames];
    size_t count;
};

struct ThreadCpuSample {
    DWORD tid;
    uint64_t kernel100ns;
    uint64_t user100ns;
};

bool SafeReadBytesSeh(uintptr_t addr, void* outBuf, size_t len) noexcept {
    if (addr < 0x10000ULL || addr > 0x00007FFFFFFEFFFFULL) {
        return false;
    }
    __try {
        std::memcpy(outBuf, reinterpret_cast<const void*>(addr), len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void UnwindContextFramesSeh(const CONTEXT* initialCtx, UnwindResult* out) noexcept {
    out->count = 0;
    if (!initialCtx) {
        return;
    }

    __try {
        CONTEXT ctx = *initialCtx;
        for (size_t i = 0; i < kMaxUnwindFrames; ++i) {
            const DWORD64 rip = ctx.Rip;
            if (rip < 0x10000ULL || rip > 0x00007FFFFFFEFFFFULL) {
                break;
            }
            out->frames[out->count++] = static_cast<uintptr_t>(rip);

            DWORD64 imageBase = 0;
            RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(rip, &imageBase, nullptr);
            if (!rf) {
                // Leaf function: return address sits at [RSP].
                if (ctx.Rsp < 0x10000ULL || ctx.Rsp > 0x00007FFFFFFEFFFFULL || (ctx.Rsp & 0x7ULL) != 0) {
                    break;
                }
                const DWORD64 retAddr = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                if (retAddr == 0 || retAddr == rip) {
                    break;
                }
                ctx.Rip = retAddr;
                ctx.Rsp += sizeof(DWORD64);
            } else {
                PVOID handlerData = nullptr;
                DWORD64 establisherFrame = 0;
                RtlVirtualUnwind(
                    UNW_FLAG_NHANDLER,
                    imageBase,
                    rip,
                    rf,
                    &ctx,
                    &handlerData,
                    &establisherFrame,
                    nullptr);
                if (ctx.Rip == 0) {
                    break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Stop unwinding cleanly if the target stack was mid-mutation.
    }
}

void FormatAddressSymbol(uintptr_t addr, char* outBuf, size_t outSize) noexcept {
    if (outSize == 0) {
        return;
    }
    if (mem::IsRangeWithin(addr, 1, kNfsExeBase, kNfsExeEnd)) {
        DWORD64 imgBase = 0;
        if (RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(addr, &imgBase, nullptr); rf && imgBase == kNfsExeBase) {
            const uintptr_t fnStart = imgBase + rf->BeginAddress;
            std::snprintf(
                outBuf,
                outSize,
                "NFS14.exe!0x%llX+0x%llX",
                static_cast<unsigned long long>(fnStart),
                static_cast<unsigned long long>(addr - fnStart));
            return;
        }
        std::snprintf(outBuf, outSize, "NFS14.exe!0x%llX", static_cast<unsigned long long>(addr));
        return;
    }

    HMODULE mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr),
            &mod) &&
        mod != nullptr) {
        wchar_t pathBuf[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(mod, pathBuf, MAX_PATH);
        const wchar_t* baseName = pathBuf;
        for (DWORD i = 0; i < len; ++i) {
            if (pathBuf[i] == L'\\' || pathBuf[i] == L'/') {
                baseName = &pathBuf[i + 1];
            }
        }
        char narrowName[96]{};
        size_t pos = 0;
        while (baseName[pos] != L'\0' && pos + 1 < sizeof(narrowName)) {
            const wchar_t wc = baseName[pos];
            narrowName[pos] = (wc >= 0x20 && wc <= 0x7E) ? static_cast<char>(wc) : '?';
            ++pos;
        }
        narrowName[pos] = '\0';

        const uintptr_t modBase = reinterpret_cast<uintptr_t>(mod);
        std::snprintf(
            outBuf,
            outSize,
            "%s+0x%llX",
            narrowName[0] ? narrowName : "module",
            static_cast<unsigned long long>(addr - modBase));
        return;
    }

    std::snprintf(outBuf, outSize, "0x%llX", static_cast<unsigned long long>(addr));
}

void DecodeInstructionAtRip(uintptr_t rip, char* outBuf, size_t outSize) noexcept {
    if (outSize == 0) {
        return;
    }
    uint8_t codeBytes[16]{};
    if (!SafeReadBytesSeh(rip, codeBytes, sizeof(codeBytes))) {
        std::snprintf(outBuf, outSize, "<unreadable>");
        return;
    }

    ZydisDecoder decoder{};
    ZydisFormatter formatter{};
    ZydisDecodedInstruction ix{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
    if (ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64)) &&
        ZYAN_SUCCESS(ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL)) &&
        ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, codeBytes, sizeof(codeBytes), &ix, ops))) {
        char asmText[128]{};
        if (ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &ix, ops, ix.operand_count_visible, asmText, sizeof(asmText), rip, nullptr))) {
            std::snprintf(outBuf, outSize, "%s", asmText);
            return;
        }
    }

    std::snprintf(
        outBuf,
        outSize,
        "%02X %02X %02X %02X %02X %02X %02X %02X",
        codeBytes[0], codeBytes[1], codeBytes[2], codeBytes[3],
        codeBytes[4], codeBytes[5], codeBytes[6], codeBytes[7]);
}

bool QueryThreadCpuTimes(HANDLE hThread, uint64_t& outKernel, uint64_t& outUser) noexcept {
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetThreadTimes(hThread, &ct, &et, &kt, &ut)) {
        return false;
    }
    outKernel = (static_cast<uint64_t>(kt.dwHighDateTime) << 32) | kt.dwLowDateTime;
    outUser   = (static_cast<uint64_t>(ut.dwHighDateTime) << 32) | ut.dwLowDateTime;
    return true;
}

void CaptureProcessHangReport(double stallSeconds, uint64_t frameCount) {
    const DWORD pid     = GetCurrentProcessId();
    const DWORD selfTid = GetCurrentThreadId();

    log::Warn(
        "=== HangDebugger: Present stalled for %.2f s at frame #%llu; capturing live thread stacks ===",
        stallSeconds,
        static_cast<unsigned long long>(frameCount));

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }

    std::vector<DWORD> tids;
    tids.reserve(64);
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid && te.th32ThreadID != selfTid) {
                tids.push_back(te.th32ThreadID);
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);

    std::vector<ThreadCpuSample> cpuStart;
    cpuStart.reserve(tids.size());
    for (DWORD tid : tids) {
        HANDLE ht = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
        if (ht) {
            uint64_t k = 0, u = 0;
            if (QueryThreadCpuTimes(ht, k, u)) {
                cpuStart.push_back(ThreadCpuSample{tid, k, u});
            }
            CloseHandle(ht);
        }
    }

    Sleep(250);

    for (DWORD tid : tids) {
        HANDLE ht = OpenThread(
            THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
            FALSE,
            tid);
        if (!ht) {
            continue;
        }

        uint64_t k2 = 0, u2 = 0;
        QueryThreadCpuTimes(ht, k2, u2);
        uint64_t k1 = k2, u1 = u2;
        for (const auto& s : cpuStart) {
            if (s.tid == tid) {
                k1 = s.kernel100ns;
                u1 = s.user100ns;
                break;
            }
        }
        const double dkMs = static_cast<double>(k2 >= k1 ? (k2 - k1) : 0) / 10000.0;
        const double duMs = static_cast<double>(u2 >= u1 ? (u2 - u1) : 0) / 10000.0;

        UnwindResult unwound{};
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_FULL;
        bool gotCtx = false;
        if (SuspendThread(ht) != static_cast<DWORD>(-1)) {
            if (GetThreadContext(ht, &ctx)) {
                gotCtx = true;
                UnwindContextFramesSeh(&ctx, &unwound);
            }
            ResumeThread(ht);
        }
        CloseHandle(ht);

        if (!gotCtx || unwound.count == 0) {
            continue;
        }

        bool relevant = (dkMs + duMs >= 1.0);
        char stackLine[1400]{};
        size_t pos = 0;
        for (size_t i = 0; i < unwound.count && pos + 80 < sizeof(stackLine); ++i) {
            char sym[96]{};
            FormatAddressSymbol(unwound.frames[i], sym, sizeof(sym));
            if (std::strstr(sym, "NFS14.exe") != nullptr ||
                std::strstr(sym, "dinput8") != nullptr ||
                std::strstr(sym, "d3d11") != nullptr ||
                std::strstr(sym, "dxgi") != nullptr ||
                std::strstr(sym, "RivalsUnleashed") != nullptr) {
                relevant = true;
            }
            const int n = std::snprintf(
                stackLine + pos,
                sizeof(stackLine) - pos,
                "%s%s",
                (i == 0 ? "" : " -> "),
                sym);
            if (n <= 0) {
                break;
            }
            pos += static_cast<size_t>(n);
        }

        if (!relevant) {
            continue;
        }

        char insnText[128]{};
        DecodeInstructionAtRip(static_cast<uintptr_t>(ctx.Rip), insnText, sizeof(insnText));

        log::Warn(
            "HangDebugger [T:%05lu] CPU_250ms=(U:%.1fms K:%.1fms) Insn={%s} RCX=0x%llX RDX=0x%llX Stack: %s",
            static_cast<unsigned long>(tid),
            duMs,
            dkMs,
            insnText,
            static_cast<unsigned long long>(ctx.Rcx),
            static_cast<unsigned long long>(ctx.Rdx),
            stackLine);
    }

    log::Warn("=== HangDebugger: End of live thread snapshot ===");
}

LONG CALLBACK UnhandledCrashContinueHandler(PEXCEPTION_POINTERS ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Ignore informational/debugger/RPC/C++ throw codes; log only fatal unhandled faults.
    if (code < 0x80000000U || code == EXCEPTION_BREAKPOINT || code == EXCEPTION_SINGLE_STEP || code == 0xE06D7363U) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (g_crashLogged.exchange(true, std::memory_order_acq_rel)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    UnwindResult unwound{};
    UnwindContextFramesSeh(ep->ContextRecord, &unwound);

    char ripSym[96]{};
    FormatAddressSymbol(static_cast<uintptr_t>(ep->ContextRecord->Rip), ripSym, sizeof(ripSym));

    char insnText[128]{};
    DecodeInstructionAtRip(static_cast<uintptr_t>(ep->ContextRecord->Rip), insnText, sizeof(insnText));

    char stackLine[1400]{};
    size_t pos = 0;
    for (size_t i = 0; i < unwound.count && pos + 80 < sizeof(stackLine); ++i) {
        char sym[96]{};
        FormatAddressSymbol(unwound.frames[i], sym, sizeof(sym));
        const int n = std::snprintf(
            stackLine + pos,
            sizeof(stackLine) - pos,
            "%s%s",
            (i == 0 ? "" : " -> "),
            sym);
        if (n <= 0) {
            break;
        }
        pos += static_cast<size_t>(n);
    }

    log::Error(
        "CrashDebugger: Unhandled exception 0x%08lX at %s {%s} (RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX RSP=0x%llX) Stack: %s",
        static_cast<unsigned long>(code),
        ripSym,
        insnText,
        static_cast<unsigned long long>(ep->ContextRecord->Rax),
        static_cast<unsigned long long>(ep->ContextRecord->Rbx),
        static_cast<unsigned long long>(ep->ContextRecord->Rcx),
        static_cast<unsigned long long>(ep->ContextRecord->Rdx),
        static_cast<unsigned long long>(ep->ContextRecord->Rsp),
        stackLine);

    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD WINAPI HangWatchdogThreadProc(LPVOID) {
    bool reportedCurrentEpisode = false;
    uint64_t armedAtFrame = 0;

    while (WaitForSingleObject(g_stopEvent, 500) == WAIT_TIMEOUT) {
        const uint64_t frames = g_presentCount.load(std::memory_order_acquire);
        if (frames < 30 || g_qpcFreq <= 0) {
            continue;
        }

        if (reportedCurrentEpisode) {
            if (frames >= armedAtFrame + 30) {
                reportedCurrentEpisode = false;
            } else {
                continue;
            }
        }

        const HWND hwnd = reinterpret_cast<HWND>(g_gameHwnd.load(std::memory_order_relaxed));
        if (hwnd && (!IsWindow(hwnd) || IsIconic(hwnd))) {
            // Minimized / occluded swapchain legitimately pauses Present; reset heartbeat baseline.
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            g_lastPresentQpc.store(now.QuadPart, std::memory_order_relaxed);
            continue;
        }

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const int64_t lastQpc = g_lastPresentQpc.load(std::memory_order_acquire);
        if (lastQpc <= 0 || now.QuadPart <= lastQpc) {
            continue;
        }

        const double elapsedSec = static_cast<double>(now.QuadPart - lastQpc) / static_cast<double>(g_qpcFreq);
        if (elapsedSec >= kStallSecondsThreshold) {
            reportedCurrentEpisode = true;
            armedAtFrame = frames;
            CaptureProcessHangReport(elapsedSec, frames);
        }
    }
    return 0;
}

} // namespace

void InstallHangDebugger() {
    if (!Config::Get().hangWatchdog) {
        return;
    }
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcFreq = freq.QuadPart;
    }

    g_vehContinueHandle = AddVectoredContinueHandler(1, &UnhandledCrashContinueHandler);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_stopEvent) {
        g_watchdogThread = CreateThread(nullptr, 0, &HangWatchdogThreadProc, nullptr, 0, nullptr);
    }

    log::Info("HangDebugger active (non-invasive 4.0s frame-stall profiler & crash unwinder armed).");
}

void ShutdownHangDebugger() {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (g_stopEvent) {
        SetEvent(g_stopEvent);
    }
    if (g_watchdogThread) {
        WaitForSingleObject(g_watchdogThread, 1000);
        CloseHandle(g_watchdogThread);
        g_watchdogThread = nullptr;
    }
    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
    if (g_vehContinueHandle) {
        RemoveVectoredContinueHandler(g_vehContinueHandle);
        g_vehContinueHandle = nullptr;
    }
}

void NotifyPresentFrame(void* hwnd) noexcept {
    if (hwnd != nullptr) {
        g_gameHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    g_lastPresentQpc.store(now.QuadPart, std::memory_order_release);
    g_presentCount.fetch_add(1, std::memory_order_release);
}

} // namespace ru::diag
