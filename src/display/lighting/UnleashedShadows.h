// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Installs mid-hook in LightRenderer::drawShadowAccumSlice (0x1406E3D59) to replace
// Frostbite's fixed 5x5 tent shadow filter with real sun-disc (0.533 deg) variable-penumbra
// PCSS when Lighting Quality is set to Unleashed.
void InstallUnleashedShadows() noexcept;

} // namespace ru::display
