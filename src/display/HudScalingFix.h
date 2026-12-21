// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs resolution- and aspect-ratio scaling fixes:
// - UICppScreen::setupViewport 4K/16:10 scaling fix
// - WorldRenderer::prepareView native-res HUD offscreen overlay RT
// - PostProcessSystem::drawTonemap Chromostereopsis CA scaling fix
void InstallHudScalingFix();

} // namespace ru::display
