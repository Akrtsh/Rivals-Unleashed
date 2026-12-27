// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::frostbite {

using MainUpdatePreCallback = void (*)(uintptr_t mainPtr);

// Hooks Main::update (0x14000C380) once to publish per-frame UI, menu, and weather
// snapshots into ru::state and invoke registered pre-update callbacks before
// calling the original Main::update.
void InstallMainStateObserver() noexcept;

bool IsMainStateObserverInstalled() noexcept;

// Registers a callback invoked on the main thread inside Main::update right
// before the original function runs. Safe during bootstrap; backed by a
// fixed-capacity trivially destructible atomic slot array.
void RegisterMainUpdatePreCallback(MainUpdatePreCallback fn) noexcept;

// Live SEH-guarded query for fullscreen UI/Flow/FadeWidget screen state.
bool IsScreenFadeActive() noexcept;

} // namespace ru::frostbite
