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

} // namespace ru::log
