// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <filesystem>

namespace ru::profiler {

void InitializeSymbols(const std::filesystem::path& moduleDir) noexcept;
size_t GetLoadedExternalSymbolCount() noexcept;

} // namespace ru::profiler
