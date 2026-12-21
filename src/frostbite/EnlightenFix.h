// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Installs EnlightenDatabase::ctor GPU atlas initialization hooks so newly
// streamed radiosity textures start with clean initial data instead of raw VRAM.
void InstallEnlightenFix();

// Disarms EnlightenDatabase SafetyHookMid hooks on DLL detach.

} // namespace ru::frostbite
