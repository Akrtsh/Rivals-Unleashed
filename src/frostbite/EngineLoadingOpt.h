// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::frostbite {

struct LoadingModeState {
    bool screenOccludedLoading = false;
    bool shouldUseTurboSlice   = false;
    bool allowSparePoolFill    = false;
};

using RefreshLoadingModeCallback = LoadingModeState (*)() noexcept;
using SyncUiDeltaTimeCallback    = void (*)(float dtSeconds) noexcept;

// Installs low-level Frostbite engine loading optimizations for NFS14.exe v1.4.0.0 x64:
// - CasBundleReadManager dedicated fb::Thread worker (RuCasWorker), sync in-place LZ4
//   decompression, direct shard flushes, wake hooks, shutdown synchronization, and
//   streaming settings throttling.
// - AsyncIoManager lost-wakeup fixes and event-driven CAS completion wake.
// - Synchronous bundle/compartment polling Thread::sleep OS timer-quantum unstall.
// - Decoupled loading (uncapped GameTime::tick in Mode 0 and Mode 4 opaque overlay, with
//   GameRenderer::createUpdateJob gated to phase-locked 30 FPS visuals).
// - FileSuperBundleManager::updateConfig O(N log N) cas.cat SHA-1 index sort.
void InstallEngineLoadingOpt() noexcept;

// Enables or disables runtime behavior of the installed engine loading hooks.
void SetEngineLoadingOptEnabled(bool enabled) noexcept;

// Registers gameplay/UI callbacks used by the engine loading hooks without upward coupling.
void SetLoadingModeCallbacks(
    RefreshLoadingModeCallback refreshCb,
    SyncUiDeltaTimeCallback syncUiDtCb) noexcept;

// Re-evaluates loading-mode gating via the registered gameplay/UI callback and updates
// cached engine worker priority/turbo flags.
LoadingModeState RefreshLoadingMode() noexcept;

// Applies Texture/Mesh/Terrain streaming settings for occluded burst loads vs driving.
void SyncLoadingStreamingSettings(bool burstMode, bool allowSparePoolFill) noexcept;

// Returns the active CasBundleReadManager instance pointer observed by EngineLoadingOpt.
uintptr_t GetCasBundleReadManagerPtr() noexcept;

// Returns true when the GameTime::tick + GameRenderer::createUpdateJob group committed.
bool IsDecoupledLoadingInstalled() noexcept;

} // namespace ru::frostbite
