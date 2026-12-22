// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs loading screen and asset-streaming optimizations for NFS14.exe v1.4.0.0 x64:
// - Replaces CasBundleReadManager's per-frame pump with a dedicated fb::Thread worker
//   (RuCasWorker) using sync in-place LZ4 decompression, direct shard flushes, wake hooks,
//   clean shutdown synchronization, and a 64-step per-slice shard cap.
// - Fixes AsyncIoManager lost wakeups and signals the CAS worker directly on I/O completions.
// - Pipelines ServerSubLevel loading with 16-deep lookahead and same-tick ready pops.
// - Accelerates local loopback PacketSocket, TimeSync, handshake pumping, and ServerGameplayEntity
//   sync countdowns while leaving remote multiplayer UDP connections untouched.
// - Eliminates 5-15.6 ms timer-quantum stalls in the 8 verified synchronous bundle/compartment
//   polling loops via zero-TLS alertable thread yields.
// - Uses UiLoadingScreen ShowImmediate / HideImmediate to remove the 300 ms pre/post hold timers
//   and caches the LoadingScreenHost bundle in Compartment 2 across transitions.
// - Separates occluded loading bursts (higher streaming limits, unlimited uploads, 2-frame terrain
//   VT retire) from active gameplay and idle Garage (driving limits and spare-pool prefill).
void InstallLoadingFix(bool fastLoading);

} // namespace ru::gameplay
