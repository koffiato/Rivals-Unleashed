// SPDX-License-Identifier: MIT
#pragma once

namespace ru::pathfinding {

// Installs high-FPS NavPower (bfxSystem) streamed NavMesh lifetime and validation hooks
// to prevent access violations when Frostbite VirtualFrees streamed compartments ahead
// of the 30 Hz AI Worker Thread command queue.
void InstallPathfindingFix();
void ShutdownPathfindingFix();

} // namespace ru::pathfinding
