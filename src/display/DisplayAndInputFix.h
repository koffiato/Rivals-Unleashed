// SPDX-License-Identifier: MIT
#pragma once

#include <unknwn.h>

namespace ru::display {

void ApplyEarlyDpiFix();
void InstallDisplayAndInputHooks();
void WrapDirectInput8Interface(const IID& riid, void** ppvOut);

} // namespace ru::display
