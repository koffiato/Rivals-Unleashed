// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Installs core engine timing, networking, pass-rate, and read-only depth patches:
// - GameTime::tick Mode 4 average sim frame-time clamp bypass
// - fb::isWindowVisible background throttle for unfocused windows
// - EnginePeer::sendPackets multi-peer dt pacing fix
// - ClientSessionStatsEntity Pass-1 (30 Hz PostSim) registration fix
// - WorldRenderer ReadOnlyDepthEnable=1 and DecalVolume read-only DSV fix
void InstallEnginePatches();

} // namespace ru::frostbite
