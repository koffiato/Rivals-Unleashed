// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs 100% safe loading screen & asset-streaming speedups for NFS14.exe v1.4.0.0 x64:
// - Activates Frostbite's stripped/dead-coded 20.0 ms CasBundleReadManager::turboLoop worker slice
//   (instead of the 3.0 ms gameplay cap that leaves decompression idle 82% of every 16.67 ms VSync
//   loading frame) whenever UiLoadingScreen or StreamingGateUpdater is active (including seamless
//   open-world Hideout <-> FreeRoam / Fast Travel transitions) or before a local player vehicle is
//   spawned in gameplay, restoring 3.0 ms during live driving regardless of interpolation settings.
// - Synchronizes TextureStreamingSettings (MaxPendingLoadCount / MaxPendingUnloadCount: 4 -> 64,
//   within the 8,192-slot inline fixed_vector), MeshStreamingSettings (MaxPendingLoadCount: 4 -> 16,
//   clamped to the 16-entry inline fixed_vector), and GameTimeSettings (MaxInactiveVariableFps:
//   10.0 -> >= 60.0 so unfocused / Alt-Tab loading never drops to 10 Hz / 100 ms per tick).
// - Eliminates 5-15.6 ms OS timer-quantum stalls in the 8 verified synchronous bundle/compartment
//   polling loops via zero-TLS alertable thread yields while leaving other Thread::sleep calls intact.
// - Uses Frostbite's native ShowImmediate / HideImmediate path on UiLoadingScreen::show and
//   UiLoadingScreen::hide to remove the hardcoded 300 ms pre-load + 300 ms post-load hold timers
//   (and the delayed 300 ms mid-gameplay %s_UiLoadingSp unmount hitch) while keeping all readiness
//   gates (StreamingGateMgr, TextureStreamingManager, VisualTerrain, FadeManager) 100% intact.
void InstallLoadingFixes(bool fastLoading);

} // namespace ru::gameplay
