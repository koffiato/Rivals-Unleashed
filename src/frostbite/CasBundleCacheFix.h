// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Installs CasBundleCache / BundleFileSystem / SubStream hooks that refcount
// synthesized CasBundleBuffer objects across cache evictions and isolate
// per-SubStream read/skip cursors across concurrent AsyncIoManager threads.
void InstallCasBundleCacheFix();

// Disarms CasBundleCache / SubStream hooks on DLL detach.
void ShutdownCasBundleCacheFix();

} // namespace ru::frostbite
