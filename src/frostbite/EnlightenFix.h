// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Installs EnlightenDatabase::ctor GPU atlas initialization hooks so newly
// streamed radiosity textures start with clean initial data instead of raw VRAM.
void InstallEnlightenHooks();

// Disarms EnlightenDatabase SafetyHookMid hooks on DLL detach.
void ShutdownEnlightenHooks();

} // namespace ru::frostbite
