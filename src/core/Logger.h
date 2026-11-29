// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>

namespace ru::log {

void Init(const std::filesystem::path& logPath, bool debugEnabled);
void Shutdown();

void Info(const char* fmt, ...);
void Warn(const char* fmt, ...);
void Error(const char* fmt, ...);
void Debug(const char* fmt, ...);

// Lock-free / deadlock-safe crash logger invoked from UnhandledExceptionFilter.
// Uses g_logMutex.try_lock() when available, falling back to direct Win32 FILE_APPEND_DATA
// WriteFile + FlushFileBuffers so crashing while another thread holds g_logMutex never deadlocks.
void WriteCrashLine(const char* text) noexcept;

} // namespace ru::log
