// SPDX-License-Identifier: MIT
#include "core/Logger.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace ru::log {
namespace {

std::mutex g_logMutex;
FILE* g_logFile = nullptr;
std::atomic<bool> g_debugEnabled{false};

void WriteLogV(const char* level, const char* fmt, va_list args) {
    if (!fmt) {
        return;
    }

    char messageBuf[2048];
    const int written = std::vsnprintf(messageBuf, sizeof(messageBuf), fmt, args);
    if (written < 0) {
        return;
    }
    messageBuf[sizeof(messageBuf) - 1] = '\0';

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const DWORD tid = GetCurrentThreadId();

    std::lock_guard<std::mutex> lock(g_logMutex);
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
    std::fflush(g_logFile);
}

} // namespace

void Init(const std::filesystem::path& logPath, bool debugEnabled) {
    g_debugEnabled.store(debugEnabled, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile) {
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
    g_logFile = _wfopen(logPath.c_str(), L"w");
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile) {
        std::fflush(g_logFile);
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
}

void Info(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteLogV("INFO ", fmt, args);
    va_end(args);
}

void Warn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteLogV("WARN ", fmt, args);
    va_end(args);
}

void Error(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteLogV("ERROR", fmt, args);
    va_end(args);
}

void Debug(const char* fmt, ...) {
    if (!g_debugEnabled.load(std::memory_order_relaxed)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    WriteLogV("DEBUG", fmt, args);
    va_end(args);
}

} // namespace ru::log
