// SPDX-License-Identifier: MIT
#pragma once

namespace ru::unpack {

using ReadyCallback = void (*)(const char* triggerSource);

// Arms the 3-slot CRT/KERNEL32 unpack-barrier IAT hooks and optionally spawns a
// background watchdog thread. Fires onReady exactly once after NFS14.exe unpacks.
void Start(ReadyCallback onReady, const char* logTag, bool spawnWatchdogThread = true) noexcept;

// Runs the unpack-barrier loop on the caller's thread until onReady fires, Stop()
// is called, or the watchdog times out.
void RunBlocking(ReadyCallback onReady, const char* logTag) noexcept;

// Restores any armed IAT hooks and signals/joins the background watchdog if running.
void Stop(bool waitForWatchdog = true) noexcept;

// Restores any armed IAT hooks immediately (safe to call from inside onReady).
void RestoreIatHooks() noexcept;

} // namespace ru::unpack
