// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::frostbite {

using MainUpdatePreCallback = void (*)(uintptr_t mainPtr);
using UiSystemUpdateCallback = void (*)(void* uiSystem, float deltaTime);

// Hooks Main::update (0x14000C380) and UISystem/RaceUISystem::update vtable slots once
// to publish per-frame UI, menu, and weather snapshots into ru::state and dispatch
// registered Main::update and UISystem::update callbacks cleanly across modules.
void InstallMainStateObserver() noexcept;

bool IsMainStateObserverInstalled() noexcept;
bool AreUiSystemUpdateHooksInstalled() noexcept;

// Registers a callback invoked on the main thread inside Main::update right
// before the original function runs. Safe during bootstrap; backed by a
// fixed-capacity trivially destructible atomic slot array.
void RegisterMainUpdatePreCallback(MainUpdatePreCallback fn) noexcept;

// Registers callbacks invoked right before and right after UISystem::update /
// RaceUISystem::update runs on realDeltaTime.
void RegisterUiSystemPreUpdateCallback(UiSystemUpdateCallback fn) noexcept;
void RegisterUiSystemPostUpdateCallback(UiSystemUpdateCallback fn) noexcept;

// Live SEH-guarded query for fullscreen UI/Flow/FadeWidget screen state.
bool IsScreenFadeActive() noexcept;

} // namespace ru::frostbite
