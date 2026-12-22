// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Replaces full O(N_shaders * N_dbs) ShaderSystem::updateSurfaceSolutions rebuilds
// with incremental per-hash updates and adds mutex locking to pruneUnusedDatabases.
void InstallShaderSystemFix();

} // namespace ru::frostbite
