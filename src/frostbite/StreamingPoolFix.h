// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Guards fixed-capacity streaming pools against slot collisions and unchecked vector overruns:
// - TextureStreamingManager (8,192 dual-ended slot pool, 0xFFFF handle guard, watermark compaction)
// - MeshStreamingManager (2,048-slot m_meshSlots and m_pendingStreamIn fixed-vector capacity guards)
void InstallStreamingPoolFixes();
void ShutdownStreamingPoolFixes();

} // namespace ru::frostbite
