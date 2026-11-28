// SPDX-License-Identifier: MIT
#pragma once

namespace ru::fb_patch {

void InstallBlueprintPatcher();
void NotifyEntityBus(const void* entityBus, const void* dataContainerPtr);
bool IsInterpolatedMultiplierData(const void* dataContainerPtr);

} // namespace ru::fb_patch
