// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <filesystem>

namespace ru::log {

enum class LogLevel : int {
    Off   = 0,
    Error = 1,
    Warn  = 2,
    Info  = 3,
    Debug = 4,
};

using ExternalLogFn   = void (*)(uint8_t level, const char* message) noexcept;
using ExternalFlushFn = void (*)() noexcept;

const char* FormatLogLevel(LogLevel level) noexcept;

void Init(const std::filesystem::path& logPath, LogLevel level);
void SetExternalSink(ExternalLogFn sink, ExternalFlushFn flush) noexcept;
void WriteMessage(LogLevel level, const char* message) noexcept;
void Flush() noexcept;

void Info(const char* fmt, ...);
void Warn(const char* fmt, ...);
void Error(const char* fmt, ...);
void Debug(const char* fmt, ...);

// Lock-free / deadlock-safe crash logger invoked from UnhandledExceptionFilter.
// Uses g_logLock when available, falling back to direct Win32 FILE_APPEND_DATA
// WriteFile + FlushFileBuffers so crashing while another thread holds g_logLock never deadlocks.
void WriteCrashLine(const char* text) noexcept;

} // namespace ru::log
