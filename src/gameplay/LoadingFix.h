// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs gameplay and UI loading-screen optimizations for NFS14.exe v1.4.0.0 x64:
// - Pipelines ServerSubLevel loading with 16-deep lookahead and same-tick ready pops.
// - Accelerates local loopback PacketSocket, TimeSync, handshake pumping, and ServerGameplayEntity
//   sync countdowns while leaving remote multiplayer UDP connections untouched.
// - Uses UiLoadingScreen ShowImmediate / HideImmediate to remove the 300 ms pre/post hold timers
//   and caches the LoadingScreenHost bundle in Compartment 2 across transitions.
// - Tracks occluded loading bursts vs driving/Garage states and registers the loading-mode and
//   UICppScreen delta-time callbacks consumed by EngineLoadingOpt.
void InstallLoadingFix(bool fastLoading);

} // namespace ru::gameplay
