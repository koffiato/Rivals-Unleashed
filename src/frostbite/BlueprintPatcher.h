// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::fb_patch {

using PreInstantiateBlueprintCallback = void (*)(void* dataBusPtr, const char* rawAssetName);

void RegisterPreInstantiateCallback(PreInstantiateBlueprintCallback callback);
uintptr_t FindVtableForClass(const char* className);

void InstallBlueprintPatcher();
void ShutdownBlueprintPatcher();
void NotifyEntityBus(const void* entityBus, const void* dataContainerPtr);
bool IsInterpolatedMultiplierData(const void* dataContainerPtr);

} // namespace ru::fb_patch
