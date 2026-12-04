// SPDX-License-Identifier: MIT
#pragma once

namespace ru::ui {

using LaunchPhotoModeCallback = void (*)();

void InstallSettingsMenuMod();
void SetLaunchPhotoModeFromMenuCallback(LaunchPhotoModeCallback callback) noexcept;

} // namespace ru::ui
