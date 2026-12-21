// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

using PreInstantiateBlueprintCallback = void (*)(void* dataBusPtr, const char* rawAssetName);

void RegisterPreInstantiateCallback(PreInstantiateBlueprintCallback callback);

void InstallBlueprintPatcher();
void NotifyEntityBus(const void* entityBus, const void* dataContainerPtr);
bool IsInterpolatedMultiplierData(const void* dataContainerPtr);

} // namespace ru::frostbite
