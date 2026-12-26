// SPDX-License-Identifier: MIT
#pragma once

#include "core/SehMemory.h"

#include <cstdint>

namespace ru::frostbite {

// Canonical NFS14.exe v1.4.0.0 x64 image bounds and core singleton globals.
constexpr uintptr_t kExeBase                     = 0x140000000ULL;
constexpr uintptr_t kRdataStart                  = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd                    = 0x1419F0288ULL;

constexpr uintptr_t kGlobalSettingsManager       = 0x141CACD28ULL;
constexpr uintptr_t kAddrSettingsGetContainer    = 0x14016FAC0ULL;
constexpr uintptr_t kGlobalProfileOptionsManager = 0x141D043A8ULL;
constexpr uintptr_t kGlobalDx11DisplayManager    = 0x141D37490ULL; // Dx11Renderer / screen table (+0x30 count, +0x38 Dx11Screen[stride 0xF0])
constexpr uintptr_t kGlobalDx11RenderDevice      = 0x141D37498ULL; // Dx11RenderDevice*
constexpr uintptr_t kGlobalLocalPlayerVehicle    = 0x141D89B58ULL; // ClientRaceVehicleEntity*
constexpr uintptr_t kGlobalPrimaryWindowHwnd     = 0x1419F6108ULL; // Primary game HWND*
constexpr uintptr_t kGlobalGameShutdownFlag      = 0x141A7A134ULL;

inline bool IsGameShuttingDownSeh() noexcept {
    uint8_t flag = 0;
    return ru::seh::SafeReadU8(kGlobalGameShutdownFlag, flag) && (flag != 0u);
}

inline bool IsVisualFrameInterpolationEnabled() noexcept {
    auto* cachedClientSettings = reinterpret_cast<uintptr_t*>(0x141A4A8D0ULL);
    constexpr uintptr_t kClientSettingsTypeInfo = 0x141F717F0ULL;
    using GetContainerFn = char*(__fastcall*)(uintptr_t, uintptr_t);

    char* container = reinterpret_cast<char*>(*cachedClientSettings);
    if (!container) {
        const uintptr_t settingsMgr = *reinterpret_cast<const uintptr_t*>(kGlobalSettingsManager);
        if (ru::seh::IsPlausibleUserPtr(settingsMgr)) {
            container = reinterpret_cast<GetContainerFn>(kAddrSettingsGetContainer)(
                settingsMgr, kClientSettingsTypeInfo);
            *cachedClientSettings = reinterpret_cast<uintptr_t>(container);
        }
    }
    return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(container)) &&
           *reinterpret_cast<const bool*>(container + 0xCA);
}

} // namespace ru::frostbite
