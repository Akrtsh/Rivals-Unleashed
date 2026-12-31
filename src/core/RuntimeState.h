// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace ru::state {

// Producer-owned atomic runtime snapshots shared across layers without upward
// include dependencies. Each section names its single producer domain so state
// ownership and cross-layer dataflow remain explicit.

// ---------------------------------------------------------------------------
// 1. Photo Mode & Pause State (producers: PhotoMode, PhotoModeCapture, SinglePlayerPauseFix)
// ---------------------------------------------------------------------------
bool IsPhotoModeActive() noexcept;
void SetPhotoModeActive(bool active) noexcept;

bool IsPhotoModeCaptureBusy() noexcept;
void SetPhotoModeCaptureBusy(bool busy) noexcept;

bool IsSimulationPaused() noexcept;
void SetSimulationPaused(bool paused) noexcept;

void NotifyPausedSceneDirty() noexcept;
uint64_t GetPausedSceneRevision() noexcept;

// ---------------------------------------------------------------------------
// 2. Frame Timing & Main Loop Sequence (producers: MainStateObserver, EnginePatches)
// ---------------------------------------------------------------------------
void NotifyGameplaySimTick() noexcept;
bool IsGameplaySimActive() noexcept;

void UpdateFrameDelta(float dtSeconds) noexcept;
float GetSmoothedFrameDelta() noexcept;

uint64_t GetMainFrameSequence() noexcept;
uint64_t IncrementMainFrameSequence() noexcept;

// ---------------------------------------------------------------------------
// 3. Loading & FrontEnd State (producers: LoadingFix, EngineLoadingOpt, DecoupledLoadingOpt)
// ---------------------------------------------------------------------------
// Defaults to true until LoadingFix clears the initial boot burst window.
bool IsLoadingBurstWindowActive() noexcept;
void SetLoadingBurstWindowActive(bool active) noexcept;

void SetMode0LoadingActive(bool active) noexcept;

bool IsOpaqueLoadingOverlayActive() noexcept;
void SetOpaqueLoadingOverlayActive(bool active) noexcept;

bool IsLoadingVisualCapActive() noexcept;

bool IsFrontEndLevelActive() noexcept;
void SetFrontEndLevelActive(bool active) noexcept;

// ---------------------------------------------------------------------------
// 4. UI Context & Screen State (producer: SinglePlayerPauseFix / UI observers)
// ---------------------------------------------------------------------------
bool IsUiContextStateReady() noexcept;
void SetUiContextStateReady(bool ready) noexcept;

bool IsInGarageOrHideout() noexcept;
void SetInGarageOrHideout(bool inGarage) noexcept;

bool IsDrivingMenuOpen() noexcept;
void SetDrivingMenuOpen(bool open) noexcept;
void NotifyDrivingMenuClosed() noexcept;
uint64_t GetDrivingMenuCloseGeneration() noexcept;

bool IsMenuRootActive() noexcept;
void SetMenuRootActive(bool active) noexcept;

bool IsScreenFadeActiveCached() noexcept;
void SetScreenFadeActiveCached(bool active) noexcept;

// ---------------------------------------------------------------------------
// 5. Environment / Weather Snapshot (producer: TimeOfDayRandomizer / VEM observer)
// ---------------------------------------------------------------------------
bool IsWeatherStateValid() noexcept;
void SetWeatherStateValid(bool valid) noexcept;

bool IsWeatherWet() noexcept;
void SetWeatherWet(bool wet) noexcept;

// ---------------------------------------------------------------------------
// 6. Display & GPU Capability Probes (producers: AntiLag2, NvidiaReflex, FsrDx12Bridge, Dx11RhiOpt)
// ---------------------------------------------------------------------------
bool IsAntiLag2Available() noexcept;
void SetAntiLag2Available(bool available) noexcept;

bool IsNvidiaReflexAvailable() noexcept;
void SetNvidiaReflexAvailable(bool available) noexcept;

bool IsFsr3Supported() noexcept;
void SetFsr3Supported(bool supported) noexcept;

bool IsFsr4Supported() noexcept;
void SetFsr4Supported(bool supported) noexcept;

void SetFsr3DisplayName(const char* name) noexcept;
void CopyFsr3DisplayName(char* out, size_t cap) noexcept;

void SetFsr4DisplayName(const char* name) noexcept;
void CopyFsr4DisplayName(char* out, size_t cap) noexcept;

uint32_t GetDxAsyncInFlightCount() noexcept;
void IncrementDxAsyncInFlightCount() noexcept;
void DecrementDxAsyncInFlightCount() noexcept;

// ---------------------------------------------------------------------------
// 7. Window & Active Input Device (producers: RawInputFix, DisplayHub, WindowModeController)
// ---------------------------------------------------------------------------
void NotifyKeyboardActivity() noexcept;
void NotifyGamepadActivity() noexcept;
bool IsKeyboardActiveInputDevice() noexcept;

void SetGameWindowHwnd(void* hwnd) noexcept;
void* GetGameWindowHwnd() noexcept;
void SetGameWindowForeground(bool foreground) noexcept;
bool IsGameWindowForeground() noexcept;

} // namespace ru::state
