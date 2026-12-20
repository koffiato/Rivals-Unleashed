// SPDX-License-Identifier: MIT
#include "core/HangDebugger.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>
#include <tlhelp32.h>
#pragma warning(push, 0)
#include <Zydis.h>
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <vector>

namespace ru::diag {
namespace {

constexpr uintptr_t kNfsExeBase          = 0x140000000ULL;
constexpr uintptr_t kNfsExeEnd           = 0x1420BD000ULL;
constexpr size_t    kMaxUnwindFrames     = 24;
constexpr double    kStallSecondsThreshold = 4.0;

std::atomic<bool>     g_installed{false};
std::atomic<uint64_t> g_presentCount{0};
std::atomic<int64_t>  g_lastPresentQpc{0};
std::atomic<uintptr_t> g_gameHwnd{0};
int64_t               g_qpcFreq = 0;

HANDLE                                  g_stopEvent                  = nullptr;
HANDLE                                  g_watchdogThread             = nullptr;
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline>        g_uefHook{};
std::atomic<uint32_t>                   g_activeExceptionFilterCalls{0};
std::atomic<bool>                       g_crashLogged{false};

struct CachedModuleRange {
    uintptr_t base = 0;
    uintptr_t end  = 0;
    char      name[32]{};
};

constexpr size_t  kMaxCachedModules = 8;
CachedModuleRange g_cachedModules[kMaxCachedModules]{};
size_t            g_cachedModuleCount = 0;
uintptr_t         g_ntdllBase         = 0;
uintptr_t         g_ntdllEnd          = 0;

void CacheKnownModuleRanges() noexcept {
    static const struct {
        const wchar_t* wideName;
        const char*    shortName;
        bool           isNtdll;
    } kModules[] = {
        {L"ntdll.dll",           "ntdll.dll",          true},
        {L"KERNELBASE.dll",      "KERNELBASE.dll",     false},
        {L"kernel32.dll",        "kernel32.dll",       false},
        {L"d3d11.dll",           "d3d11.dll",          false},
        {L"dxgi.dll",            "dxgi.dll",           false},
        {L"dinput8.dll",         "dinput8.dll",        false},
        {L"RivalsUnleashed.asi", "RivalsUnleashed.asi",false},
    };
    g_cachedModuleCount = 0;
    for (const auto& m : kModules) {
        if (g_cachedModuleCount >= kMaxCachedModules) {
            break;
        }
        HMODULE hMod = GetModuleHandleW(m.wideName);
        if (!hMod) {
            continue;
        }
        const auto base = reinterpret_cast<uintptr_t>(hMod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
            continue;
        }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.SizeOfImage == 0) {
            continue;
        }
        const uintptr_t end = base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage);
        CachedModuleRange& entry = g_cachedModules[g_cachedModuleCount++];
        entry.base = base;
        entry.end  = end;
        std::snprintf(entry.name, sizeof(entry.name), "%s", m.shortName);
        if (m.isNtdll) {
            g_ntdllBase = base;
            g_ntdllEnd  = end;
        }
    }
}

struct ScopedExceptionFilterGuard {
    ScopedExceptionFilterGuard() noexcept { g_activeExceptionFilterCalls.fetch_add(1U, std::memory_order_acq_rel); }
    ~ScopedExceptionFilterGuard() noexcept { g_activeExceptionFilterCalls.fetch_sub(1U, std::memory_order_acq_rel); }
    ScopedExceptionFilterGuard(const ScopedExceptionFilterGuard&) = delete;
    ScopedExceptionFilterGuard& operator=(const ScopedExceptionFilterGuard&) = delete;
};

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
                const DWORD64 prevRsp = ctx.Rsp;
                RtlVirtualUnwind(
                    UNW_FLAG_NHANDLER,
                    imageBase,
                    rip,
                    rf,
                    &ctx,
                    &handlerData,
                    &establisherFrame,
                    nullptr);
                if (ctx.Rip == 0 || (ctx.Rip == rip && ctx.Rsp == prevRsp)) {
                    break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Stop unwinding cleanly if the target stack was mid-mutation.
    }
}

void FormatAddressSymbol(uintptr_t addr, char* outBuf, size_t outSize, bool allowModuleLookup = false) noexcept {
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

    for (size_t i = 0; i < g_cachedModuleCount; ++i) {
        if (mem::IsRangeWithin(addr, 1, g_cachedModules[i].base, g_cachedModules[i].end)) {
            std::snprintf(
                outBuf,
                outSize,
                "%s+0x%llX",
                g_cachedModules[i].name,
                static_cast<unsigned long long>(addr - g_cachedModules[i].base));
            return;
        }
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) != 0 &&
        mbi.AllocationBase != nullptr) {
        const auto modBase = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
        if (allowModuleLookup && mbi.Type == MEM_IMAGE) {
            char modPath[MAX_PATH]{};
            const DWORD len = GetModuleFileNameA(
                reinterpret_cast<HMODULE>(mbi.AllocationBase),
                modPath,
                static_cast<DWORD>(sizeof(modPath)));
            if (len > 0 && len < sizeof(modPath)) {
                const char* baseName = modPath;
                for (const char* p = modPath; *p != '\0'; ++p) {
                    if (*p == '\\' || *p == '/') {
                        baseName = p + 1;
                    }
                }
                if (baseName[0] != '\0') {
                    std::snprintf(
                        outBuf,
                        outSize,
                        "%s+0x%llX",
                        baseName,
                        static_cast<unsigned long long>(addr - modBase));
                    return;
                }
            }
        }
        std::snprintf(
            outBuf,
            outSize,
            "mod(0x%llX)+0x%llX",
            static_cast<unsigned long long>(modBase),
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

    if (g_stopEvent && WaitForSingleObject(g_stopEvent, 250) == WAIT_OBJECT_0) {
        return;
    }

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
                const auto rip = static_cast<uintptr_t>(ctx.Rip);
                // N4: never call RtlLookupFunctionEntry while a thread is suspended inside ntdll
                // (even at syscall boundaries, unwinding into ntdll frames risks LdrpInvertedFunctionTableSRWLock deadlock).
                if (g_ntdllBase != 0 && mem::IsRangeWithin(rip, 1, g_ntdllBase, g_ntdllEnd)) {
                    unwound.frames[0] = rip;
                    unwound.count     = 1;
                    uint8_t prev2[2]{};
                    const bool atSyscallBoundary =
                        (rip >= g_ntdllBase + 2) &&
                        SafeReadBytesSeh(rip - 2, prev2, sizeof(prev2)) &&
                        ((prev2[0] == 0x0F && prev2[1] == 0x05) || (prev2[0] == 0xCD && prev2[1] == 0x2E));
                    if (atSyscallBoundary) {
                        uintptr_t callerRip = 0u;
                        if (SafeReadBytesSeh(static_cast<uintptr_t>(ctx.Rsp), &callerRip, sizeof(callerRip)) &&
                            callerRip != 0u) {
                            unwound.frames[1] = callerRip;
                            unwound.count     = 2;
                        }
                    }
                } else {
                    UnwindContextFramesSeh(&ctx, &unwound);
                }
            }
            ResumeThread(ht);
        }
        CloseHandle(ht);

        if (!gotCtx || unwound.count == 0) {
            continue;
        }

        bool relevant = (dkMs + duMs >= 1.0);
        char stackLine[1600]{};
        size_t pos = 0;
        for (size_t i = 0; i < unwound.count && pos + 80 < sizeof(stackLine); ++i) {
            char sym[96]{};
            FormatAddressSymbol(unwound.frames[i], sym, sizeof(sym), true);
            if (std::strstr(sym, "NFS14.exe") != nullptr ||
                std::strstr(sym, "dinput8") != nullptr ||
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
            if (n <= 0 || static_cast<size_t>(n) >= sizeof(stackLine) - pos) {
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

LONG WINAPI Hooked_UnhandledExceptionFilter(PEXCEPTION_POINTERS ep) {
    ScopedExceptionFilterGuard callGuard;
    if (ep && ep->ExceptionRecord && ep->ContextRecord) {
        const EXCEPTION_RECORD* er = ep->ExceptionRecord;
        const CONTEXT* ctx         = ep->ContextRecord;
        const DWORD code           = er->ExceptionCode;

        if (code == EXCEPTION_STACK_OVERFLOW) {
            if (!g_crashLogged.exchange(true, std::memory_order_acq_rel)) {
                static char s_overflowLine[256]{};
                std::snprintf(
                    s_overflowLine,
                    sizeof(s_overflowLine),
                    "=== Unhandled EXCEPTION_STACK_OVERFLOW on TID=%lu (frame=#%llu, RIP=0x%016llX, RSP=0x%016llX) ===",
                    static_cast<unsigned long>(GetCurrentThreadId()),
                    static_cast<unsigned long long>(g_presentCount.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(ctx->Rip),
                    static_cast<unsigned long long>(ctx->Rsp));
                log::WriteCrashLine(s_overflowLine);
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }

        if (code >= 0x80000000U && code != EXCEPTION_BREAKPOINT && code != EXCEPTION_SINGLE_STEP &&
            !g_crashLogged.exchange(true, std::memory_order_acq_rel)) {
            const DWORD tid      = GetCurrentThreadId();
            const uint64_t frame = g_presentCount.load(std::memory_order_relaxed);

            char ripSym[96]{};
            FormatAddressSymbol(static_cast<uintptr_t>(ctx->Rip), ripSym, sizeof(ripSym));

            char insnText[128]{};
            DecodeInstructionAtRip(static_cast<uintptr_t>(ctx->Rip), insnText, sizeof(insnText));

            char avDetail[160]{};
            if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
                er->NumberParameters >= 2) {
                const ULONG_PTR mode   = er->ExceptionInformation[0];
                const ULONG_PTR target = er->ExceptionInformation[1];
                const char* modeStr =
                    (mode == 0) ? "READ" :
                    (mode == 1) ? "WRITE" :
                    (mode == 8) ? "DEP_EXEC" : "UNKNOWN_OP";
                std::snprintf(
                    avDetail,
                    sizeof(avDetail),
                    " AccessViolation(%s @ 0x%016llX)",
                    modeStr,
                    static_cast<unsigned long long>(target));
            }

            char line1[640]{};
            std::snprintf(
                line1,
                sizeof(line1),
                "=== Unhandled Exception 0x%08lX on TID=%lu (frame=#%llu) at %s (0x%016llX) {%s}%s ===",
                static_cast<unsigned long>(code),
                static_cast<unsigned long>(tid),
                static_cast<unsigned long long>(frame),
                ripSym,
                static_cast<unsigned long long>(ctx->Rip),
                insnText,
                avDetail);
            log::WriteCrashLine(line1);

            char line2[640]{};
            std::snprintf(
                line2,
                sizeof(line2),
                "Regs: RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX RSI=0x%016llX RDI=0x%016llX RBP=0x%016llX RSP=0x%016llX",
                static_cast<unsigned long long>(ctx->Rax),
                static_cast<unsigned long long>(ctx->Rbx),
                static_cast<unsigned long long>(ctx->Rcx),
                static_cast<unsigned long long>(ctx->Rdx),
                static_cast<unsigned long long>(ctx->Rsi),
                static_cast<unsigned long long>(ctx->Rdi),
                static_cast<unsigned long long>(ctx->Rbp),
                static_cast<unsigned long long>(ctx->Rsp));
            log::WriteCrashLine(line2);

            char line3[640]{};
            std::snprintf(
                line3,
                sizeof(line3),
                "Regs: R8 =0x%016llX R9 =0x%016llX R10=0x%016llX R11=0x%016llX R12=0x%016llX R13=0x%016llX R14=0x%016llX R15=0x%016llX EFlags=0x%08lX",
                static_cast<unsigned long long>(ctx->R8),
                static_cast<unsigned long long>(ctx->R9),
                static_cast<unsigned long long>(ctx->R10),
                static_cast<unsigned long long>(ctx->R11),
                static_cast<unsigned long long>(ctx->R12),
                static_cast<unsigned long long>(ctx->R13),
                static_cast<unsigned long long>(ctx->R14),
                static_cast<unsigned long long>(ctx->R15),
                static_cast<unsigned long>(ctx->EFlags));
            log::WriteCrashLine(line3);

            UnwindResult unwound{};
            UnwindContextFramesSeh(ctx, &unwound);

            char stackLine[1900]{};
            int headerLen = std::snprintf(stackLine, sizeof(stackLine), "Stack (%zu frames): ", unwound.count);
            size_t pos = (headerLen > 0 && static_cast<size_t>(headerLen) < sizeof(stackLine))
                             ? static_cast<size_t>(headerLen)
                             : 0;
            for (size_t i = 0; i < unwound.count && pos + 96 < sizeof(stackLine); ++i) {
                char sym[96]{};
                // Never take the Windows loader lock (GetModuleFileNameA) inside UnhandledExceptionFilter.
                FormatAddressSymbol(unwound.frames[i], sym, sizeof(sym), false);
                const int n = std::snprintf(
                    stackLine + pos,
                    sizeof(stackLine) - pos,
                    "%s#%02zu %s",
                    (i == 0 ? "" : " -> "),
                    i,
                    sym);
                if (n <= 0 || static_cast<size_t>(n) >= sizeof(stackLine) - pos) {
                    break;
                }
                pos += static_cast<size_t>(n);
            }
            log::WriteCrashLine(stackLine);
        }
    }

    return g_uefHook->stdcall<LONG>(ep);
}

bool InstallUnhandledCrashFilterHook() {
    FARPROC targetProc = nullptr;
    const char* moduleUsed = "KERNELBASE.dll";

    if (HMODULE hKernelBase = GetModuleHandleW(L"KERNELBASE.dll")) {
        targetProc = GetProcAddress(hKernelBase, "UnhandledExceptionFilter");
    }
    if (!targetProc) {
        moduleUsed = "kernel32.dll";
        if (HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll")) {
            targetProc = GetProcAddress(hKernel32, "UnhandledExceptionFilter");
        }
    }
    if (!targetProc) {
        log::Warn("HangDebugger: failed to locate UnhandledExceptionFilter export.");
        return false;
    }

    auto res = SafetyHookInline::create(
        reinterpret_cast<void*>(targetProc),
        reinterpret_cast<void*>(&Hooked_UnhandledExceptionFilter),
        SafetyHookInline::StartDisabled);
    if (!res) {
        log::Warn("HangDebugger: SafetyHookInline(%s!UnhandledExceptionFilter) failed.", moduleUsed);
        return false;
    }
    g_uefHook = std::move(*res);
    if (!g_uefHook->enable()) {
        g_uefHook->reset();
        log::Warn("HangDebugger: failed to enable %s!UnhandledExceptionFilter hook.", moduleUsed);
        return false;
    }
    return true;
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
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    CacheKnownModuleRanges();

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcFreq = freq.QuadPart;
    }

    const bool crashHooked = InstallUnhandledCrashFilterHook();

    if (Config::Get().hangWatchdog) {
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (g_stopEvent) {
            g_watchdogThread = CreateThread(nullptr, 0, &HangWatchdogThreadProc, nullptr, 0, nullptr);
            if (!g_watchdogThread) {
                CloseHandle(g_stopEvent);
                g_stopEvent = nullptr;
            }
        }
        log::Info(
            "HangDebugger active (4.0s frame-stall profiler & UnhandledExceptionFilter crash unwinder=%d).",
            crashHooked ? 1 : 0);
    } else if (crashHooked) {
        log::Info("HangDebugger: UnhandledExceptionFilter crash unwinder armed (frame-stall watchdog disabled).");
    }
}

void ShutdownHangDebugger(bool inDllMain) {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (g_stopEvent) {
        SetEvent(g_stopEvent);
    }
    bool threadExited = true;
    if (g_watchdogThread) {
        using FnRtlDllShutdownInProgress = BOOLEAN(NTAPI*)();
        bool shuttingDown = false;
        if (HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll")) {
            if (auto fn = reinterpret_cast<FnRtlDllShutdownInProgress>(
                    GetProcAddress(hNtdll, "RtlDllShutdownInProgress"))) {
                shuttingDown = (fn() != FALSE);
            }
        }
        // Avoid stalling under Loader Lock when detaching or during process shutdown
        // (the watchdog thread cannot complete LdrShutdownThread while Loader Lock is held).
        const DWORD waitMs = (inDllMain || shuttingDown) ? 0U : 500U;
        threadExited = (WaitForSingleObject(g_watchdogThread, waitMs) == WAIT_OBJECT_0);
        CloseHandle(g_watchdogThread);
        g_watchdogThread = nullptr;
    }
    if (g_stopEvent && threadExited) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
    if (*g_uefHook) {
        g_uefHook->disable();
        if (ru::hooks::DrainActiveCalls(g_activeExceptionFilterCalls, 200)) {
            g_uefHook->reset();
        }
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
