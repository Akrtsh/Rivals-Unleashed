// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Computes the Chromostereopsis CA offset scale factor relative to a 1920px baseline.
float ComputeChromostereopsisScale(float viewportWidth) noexcept;

// Installs resolution- and aspect-ratio scaling fixes:
// - UICppScreen::setupViewport 4K/16:10 scaling fix
// - WorldRenderer::prepareView native-res HUD offscreen overlay RT
// - PostProcessSystem::drawTonemap Chromostereopsis CA scaling fix
void InstallHudScalingFix();

} // namespace ru::display
