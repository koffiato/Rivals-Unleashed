// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs 100% safe loading screen & asset-streaming speedups for NFS14.exe v1.4.0.0 x64:
// - Activates Frostbite's stripped/dead-coded 20.0 ms CasBundleReadManager::turboLoop worker slice
//   (instead of the 3.0 ms gameplay cap that leaves decompression idle 91% — 30.33 ms — of every
//   33.33 ms / 30 FPS vanilla loading frame) whenever UiLoadingScreen or StreamingGateUpdater is
//   active (including seamless open-world Hideout <-> FreeRoam / Fast Travel transitions) or before
//   a local player vehicle is spawned in gameplay, restoring 3.0 ms during live driving regardless
//   of interpolation settings.
// - Synchronizes TextureStreamingSettings (MaxPendingLoadCount / MaxPendingUnloadCount: 4 -> 64,
//   boosting streaming from 120 to 1,920 textures/sec at vanilla 30 FPS within the 8,192-slot
//   inline fixed_vector) and MeshStreamingSettings (MaxPendingLoadCount: 4 -> 16, boosting from
//   120 to 480 meshes/sec at 30 FPS while clamped to the 16-entry inline fixed_vector).
// - Eliminates 5-15.6 ms OS timer-quantum stalls in the 8 verified synchronous bundle/compartment
//   polling loops via zero-TLS alertable thread yields while leaving other Thread::sleep calls intact.
// - Uses Frostbite's native ShowImmediate / HideImmediate path on UiLoadingScreen::show and
//   UiLoadingScreen::hide to remove the hardcoded 300 ms pre-load + 300 ms post-load hold timers
//   (9 + 9 = 18 wasted frames at vanilla 30 FPS, plus the delayed 300 ms mid-gameplay %s_UiLoadingSp
//   unmount hitch) while keeping all readiness gates (StreamingGateMgr, TextureStreamingManager,
//   VisualTerrain, FadeManager) 100% intact.
void InstallLoadingFixes(bool fastLoading);
void ShutdownLoadingFixes();

// Returns true during loading screens, StreamingGate waits, UI SubLevel mounts, and
// boot/FrontEnd/Hideout transitions (when full texture-upload burst throughput should stay uncapped).
bool IsLoadingBurstWindowActive() noexcept;

} // namespace ru::gameplay
