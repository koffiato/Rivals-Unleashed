// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Installs VisualTerrain / TerrainTextureTree retirement & applySettings hooks
// for high-FPS virtual texture atlas stability on NFS14.exe v1.4.0.0 x64.
void InstallVisualTerrainHooks();

// Disarms VisualTerrain / TerrainTextureTree SafetyHookMid hooks on DLL detach.
void ShutdownVisualTerrainHooks();

} // namespace ru::frostbite
