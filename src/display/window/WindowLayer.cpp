// SPDX-License-Identifier: MIT
#include "display/window/WindowLayer.h"

#include "display/window/AntiLag2.h"
#include "display/window/DisplayHub.h"
#include "display/window/LowLatencyCommon.h"

namespace ru::display {

void ApplyEarlyWindowDpiFix() noexcept {
    ApplyEarlyDpiFix();
}

void InstallWindowAndLatencySubsystems() noexcept {
    // Low-latency hooks precede DisplayHub (which hooks CreateSwapChain).
    InstallLowLatencyCommon();
    InstallAntiLag2();
    InstallDisplayHub();
}

} // namespace ru::display
