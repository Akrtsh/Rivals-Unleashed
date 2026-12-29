// SPDX-License-Identifier: MIT
#pragma once

namespace ru::diag {

// Installs the unhandled-exception crash logger (Phase 0, spawns no threads).
void InstallHangDebugger();

// Starts the background stall watchdog thread (Phase 7, after hook installation completes).
void StartHangDebuggerWatchdog();

// Called once per real swapchain Present frame to update the watchdog heartbeat and game HWND.
void NotifyPresentFrame(void* hwnd) noexcept;

} // namespace ru::diag
