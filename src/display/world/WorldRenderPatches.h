// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs WorldRenderer render-target and view-pass patches:
// - ReadOnlyDepthEnable=1 and DecalVolume read-only DSV fix
// - Unused legacy SSAO half-res ping-pong allocation skip
// - Unused HBAO half-res linear depth allocation skip and settings-change check
// - Unused Screen-Space Subsurface Scattering (SSSS) HDR/RTV/split-light drop
// - Stock motion-blur teardown, SMAA velocity null guard, and decoupled wheel radial blur
void InstallWorldRenderPatches() noexcept;

} // namespace ru::display
