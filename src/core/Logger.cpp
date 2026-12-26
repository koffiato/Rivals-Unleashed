// SPDX-License-Identifier: MIT
#include "core/Logger.h"

#include <windows.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cwchar>

namespace ru::log {
namespace {

SRWLOCK g_logLock = SRWLOCK_INIT;
std::atomic<DWORD> g_logOwnerTid{0};
FILE* g_logFile = nullptr;
ULONGLONG g_lastFlushTickMs = 0ULL;
wchar_t g_logPathW[MAX_PATH * 4]{};
std::atomic<int>             g_logLevel{static_cast<int>(LogLevel::Info)};
std::atomic<ExternalLogFn>   g_externalSink{nullptr};
std::atomic<ExternalFlushFn> g_externalFlush{nullptr};
constexpr ULONGLONG kBufferedFlushIntervalMs = 250ULL;

LogLevel ClampLogLevel(LogLevel level) noexcept {
    const int v = std::clamp(
        static_cast<int>(level),
        static_cast<int>(LogLevel::Off),
        static_cast<int>(LogLevel::Debug));
    return static_cast<LogLevel>(v);
}

class ScopedLogLock {
public:
    ScopedLogLock() noexcept {
        AcquireSRWLockExclusive(&g_logLock);
        g_logOwnerTid.store(GetCurrentThreadId(), std::memory_order_release);
    }
    ~ScopedLogLock() noexcept {
        g_logOwnerTid.store(0, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_logLock);
    }
    ScopedLogLock(const ScopedLogLock&) = delete;
    ScopedLogLock& operator=(const ScopedLogLock&) = delete;
};

const char* LevelTag(LogLevel level) noexcept {
    switch (ClampLogLevel(level)) {
        case LogLevel::Error: return "ERROR";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:
        default:              return "INFO ";
    }
}

void WriteFormattedMessage(const char* level, bool flushImmediate, const char* messageBuf) noexcept {
    if (!messageBuf) {
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const DWORD tid = GetCurrentThreadId();
    const ULONGLONG nowMs = flushImmediate ? 0ULL : GetTickCount64();

    ScopedLogLock lock;
    if (!g_logFile) {
        return;
    }

    std::fprintf(
        g_logFile,
        "%04u-%02u-%02u %02u:%02u:%02u.%03u [T:%05lu] [%s] %s\n",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds),
        static_cast<unsigned long>(tid),
        level,
        messageBuf);

    if (flushImmediate || g_lastFlushTickMs == 0ULL || nowMs < g_lastFlushTickMs ||
        (nowMs - g_lastFlushTickMs) >= kBufferedFlushIntervalMs) {
        std::fflush(g_logFile);
        g_lastFlushTickMs = flushImmediate ? GetTickCount64() : nowMs;
    }
}

void WriteLogV(LogLevel levelEnum, bool flushImmediate, const char* fmt, va_list args) {
    if (!fmt) {
        return;
    }

    char messageBuf[2048];
    const int written = std::vsnprintf(messageBuf, sizeof(messageBuf), fmt, args);
    if (written < 0) {
        return;
    }
    messageBuf[sizeof(messageBuf) - 1] = '\0';

    if (const ExternalLogFn sink = g_externalSink.load(std::memory_order_acquire); sink != nullptr) {
        sink(static_cast<uint8_t>(ClampLogLevel(levelEnum)), messageBuf);
        return;
    }

    if (g_logLevel.load(std::memory_order_relaxed) < static_cast<int>(ClampLogLevel(levelEnum))) {
        return;
    }

    WriteFormattedMessage(LevelTag(levelEnum), flushImmediate, messageBuf);
}

} // namespace

const char* FormatLogLevel(LogLevel level) noexcept {
    switch (ClampLogLevel(level)) {
        case LogLevel::Off:   return "Off";
        case LogLevel::Error: return "Error";
        case LogLevel::Warn:  return "Warn";
        case LogLevel::Debug: return "Debug";
        case LogLevel::Info:
        default:              return "Info";
    }
}

void Init(const std::filesystem::path& logPath, LogLevel level) {
    const LogLevel clamped = ClampLogLevel(level);
    g_logLevel.store(static_cast<int>(clamped), std::memory_order_release);

    ScopedLogLock lock;
    if (g_logFile) {
        FILE* oldFile = g_logFile;
        g_logFile = nullptr;
        std::fclose(oldFile);
    }
    g_logPathW[0] = L'\0';
    const wchar_t* rawPath = logPath.c_str();
    if (rawPath) {
        wcsncpy_s(g_logPathW, rawPath, _TRUNCATE);
    }
    if (clamped == LogLevel::Off) {
        // Keep g_logPathW populated for fatal WriteCrashLine() fallback without touching disk on normal boot.
        return;
    }
    // Truncate once on init, then keep the CRT stream in append mode so concurrent
    // WriteCrashLine() FILE_APPEND_DATA fallback writes can never be overwritten.
    if (FILE* truncFile = _wfopen(logPath.c_str(), L"w")) {
        std::fclose(truncFile);
    }
    g_logFile = _wfopen(logPath.c_str(), L"a");
    g_lastFlushTickMs = 0ULL;
}

void SetExternalSink(ExternalLogFn sink, ExternalFlushFn flush) noexcept {
    g_externalSink.store(sink, std::memory_order_release);
    g_externalFlush.store(flush, std::memory_order_release);
}

void WriteMessage(LogLevel level, const char* message) noexcept {
    if (!message) {
        return;
    }
    const LogLevel clamped = ClampLogLevel(level);
    if (clamped == LogLevel::Off) {
        return;
    }
    if (const ExternalLogFn sink = g_externalSink.load(std::memory_order_acquire); sink != nullptr) {
        sink(static_cast<uint8_t>(clamped), message);
        return;
    }
    if (g_logLevel.load(std::memory_order_relaxed) < static_cast<int>(clamped)) {
        return;
    }
    const bool flushImmediate = (clamped == LogLevel::Error || clamped == LogLevel::Warn);
    WriteFormattedMessage(LevelTag(clamped), flushImmediate, message);
}

void Flush() noexcept {
    if (const ExternalFlushFn flushFn = g_externalFlush.load(std::memory_order_acquire); flushFn != nullptr) {
        flushFn();
        return;
    }
    ScopedLogLock lock;
    if (g_logFile) {
        std::fflush(g_logFile);
    }
}

void Error(const char* fmt, ...) {
    if (g_externalSink.load(std::memory_order_acquire) == nullptr &&
        g_logLevel.load(std::memory_order_relaxed) < static_cast<int>(LogLevel::Error)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    WriteLogV(LogLevel::Error, /*flushImmediate=*/true, fmt, args);
    va_end(args);
}

void Warn(const char* fmt, ...) {
    if (g_externalSink.load(std::memory_order_acquire) == nullptr &&
        g_logLevel.load(std::memory_order_relaxed) < static_cast<int>(LogLevel::Warn)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    WriteLogV(LogLevel::Warn, /*flushImmediate=*/true, fmt, args);
    va_end(args);
}

void Info(const char* fmt, ...) {
    if (g_externalSink.load(std::memory_order_acquire) == nullptr &&
        g_logLevel.load(std::memory_order_relaxed) < static_cast<int>(LogLevel::Info)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    WriteLogV(LogLevel::Info, /*flushImmediate=*/false, fmt, args);
    va_end(args);
}

void Debug(const char* fmt, ...) {
    if (g_externalSink.load(std::memory_order_acquire) == nullptr &&
        g_logLevel.load(std::memory_order_relaxed) < static_cast<int>(LogLevel::Debug)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    WriteLogV(LogLevel::Debug, /*flushImmediate=*/false, fmt, args);
    va_end(args);
}

void WriteCrashLine(const char* text) noexcept {
    if (!text) {
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const DWORD tid = GetCurrentThreadId();

    const bool reentrantSameThread = (g_logOwnerTid.load(std::memory_order_acquire) == tid);
    const bool locked = !reentrantSameThread && (TryAcquireSRWLockExclusive(&g_logLock) != 0);
    if (locked) {
        g_logOwnerTid.store(tid, std::memory_order_release);
    }
    if (!reentrantSameThread && locked && g_logFile != nullptr) {
        std::fprintf(
            g_logFile,
            "%04u-%02u-%02u %02u:%02u:%02u.%03u [T:%05lu] [CRASH] %s\n",
            static_cast<unsigned>(st.wYear),
            static_cast<unsigned>(st.wMonth),
            static_cast<unsigned>(st.wDay),
            static_cast<unsigned>(st.wHour),
            static_cast<unsigned>(st.wMinute),
            static_cast<unsigned>(st.wSecond),
            static_cast<unsigned>(st.wMilliseconds),
            static_cast<unsigned long>(tid),
            text);
        std::fflush(g_logFile);
        const int fd = _fileno(g_logFile);
        if (fd >= 0) {
            const intptr_t osHandle = _get_osfhandle(fd);
            if (osHandle != -1 && osHandle != 0) {
                FlushFileBuffers(reinterpret_cast<HANDLE>(osHandle));
            }
        }
        g_logOwnerTid.store(0, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_logLock);
        return;
    }
    if (locked) {
        g_logOwnerTid.store(0, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_logLock);
    }

    // Fallback path: g_logLock is held by another thread or g_logFile is unavailable.
    if (g_logPathW[0] == L'\0') {
        return;
    }

    char rawBuf[2400]{};
    const int n = std::snprintf(
        rawBuf,
        sizeof(rawBuf),
        "%04u-%02u-%02u %02u:%02u:%02u.%03u [T:%05lu] [CRASH] %s\r\n",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds),
        static_cast<unsigned long>(tid),
        text);
    if (n <= 0) {
        return;
    }
    const size_t bytesToWrite =
        (static_cast<size_t>(n) < sizeof(rawBuf)) ? static_cast<size_t>(n) : (sizeof(rawBuf) - 1);

    HANDLE hFile = CreateFileW(
        g_logPathW,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hFile, rawBuf, static_cast<DWORD>(bytesToWrite), &written, nullptr);
        FlushFileBuffers(hFile);
        CloseHandle(hFile);
    }
}

} // namespace ru::log
