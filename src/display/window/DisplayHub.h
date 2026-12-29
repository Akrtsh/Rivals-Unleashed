// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Applies Per-Monitor DPI Awareness V2 before any game window is created.
void ApplyEarlyDpiFix();

// Installs DXGI factory/swapchain hooks, 3-way window mode state machine,
// and WndProc subclass dispatching to registered observers and clean-exit hooks.
void InstallDisplayHub();

} // namespace ru::display
