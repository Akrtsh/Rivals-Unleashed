// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Scales HbaoTemporalFilterMaxNumFrames in HbaoSystem::drawHbaoTemporalComposite
// (0x1405C63E0..0x1405C676A, mid-hook at 0x1405C66AA) by render frame rate so
// stock HBAO and HbaoFull preserve the 30 FPS temporal window (267 ms default)
// at higher frame rates while leaving 30 FPS behavior unchanged.
void InstallHbaoTemporalFix() noexcept;

} // namespace ru::display
