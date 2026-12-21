// SPDX-License-Identifier: MIT
#pragma once

#include "core/SehMemory.h"

#include <cstdint>

namespace ru::frostbite {

// Canonical NFS14.exe v1.4.0.0 x64 image bounds and core singleton globals.
constexpr uintptr_t kExeBase                     = 0x140000000ULL;
constexpr uintptr_t kExeEnd                      = 0x1420BD000ULL;
constexpr uintptr_t kRdataStart                  = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd                    = 0x1419F0288ULL;

constexpr uintptr_t kGlobalSettingsManager       = 0x141CACD28ULL;
constexpr uintptr_t kAddrSettingsGetContainer    = 0x14016FAC0ULL;
constexpr uintptr_t kGlobalClientGameContext     = 0x141D89B58ULL;
constexpr uintptr_t kGlobalDx11RenderContext     = 0x141D37498ULL;
constexpr uintptr_t kGlobalProfileOptionsManager = 0x141D043A8ULL;
constexpr uintptr_t kGlobalGameShutdownFlag      = 0x141A7A134ULL;

inline bool IsGameShuttingDownSeh() noexcept {
    uint8_t flag = 0;
    return ru::seh::SafeReadU8(kGlobalGameShutdownFlag, flag) && (flag != 0u);
}

} // namespace ru::frostbite
