// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <unknwn.h>

namespace ru::display {

void ApplyEarlyDpiFix();
void InstallDisplayAndInputHooks();
void WrapDirectInput8Interface(const IID& riid, void** ppvOut);
void ApplyWindowAndVSyncConfig(uint32_t targetWidth = 0, uint32_t targetHeight = 0);

} // namespace ru::display
