// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru {
struct Config;
}

namespace ru::frostbite {

// Installs direct in-memory fb::SettingsManager container synchronization and
// LuaOptionSetManager / SettingsManager / Console flush hooks.
void InstallEngineSettings();

// Fast QPC-throttled settings re-verification safe to invoke once per Present frame.
void RefreshEngineSettings(void* hwnd = nullptr);

// Unthrottled settings re-verification invoked when intercepting profile fullscreen transitions.
void ForceRefreshEngineSettings(void* hwnd = nullptr);

// Queries the active/primary display refresh rate in Hz (exact float/double precision).
double GetPrimaryDisplayRefreshHz();

// Shared target FPS and VisualTerrain slot-wait helpers used by Bootstrap and TerrainVtFix.
float ResolveDesiredMaxVariableFps(const Config& cfg, void* hwnd = nullptr, bool forceDisplayRequery = false);
uint32_t ComputeTerrainWaitFrames(const Config& cfg, float desiredMaxVariableFps) noexcept;

// Resolves the active game HWND (candidate, cached target HWND, or engine global).
void* ResolveKnownGameHwnd(void* candidate = nullptr) noexcept;

// Immediately synchronizes all managed Frostbite settings containers and resets Present throttle.
void RequestImmediateSettingsSync();

// Sets or clears a temporary ResolutionScale override (e.g. for Photo Mode shutter capture up to 2.00f).
// Values <= 0.0f clear the override and restore user config + WorldRenderSettings resample state.
void SetTemporaryResolutionScaleOverride(float scale) noexcept;
float GetTemporaryResolutionScaleOverride() noexcept;

// Tracks the user's desired Exclusive Fullscreen resolution so Frostbite's deferred Graphics.lua
// console flush cannot overwrite DxDisplaySettings.FullscreenWidth/Height back to 0 or stale values.
// Passing 0, 0 clears the override (e.g. when leaving Exclusive Fullscreen).
void SetDesiredFullscreenResolution(uint32_t width, uint32_t height) noexcept;

// Resolves the target MeshStreamingSettings.PoolSize in KiB from GstRender MeshQuality
// (Low=200 MiB, Medium=250 MiB, High=300 MiB, Ultra=350 MiB).
uint32_t ResolveDesiredMeshStreamingPoolSizeKiB(int32_t* outMeshQualityTier = nullptr) noexcept;

// Shared VisualTerrain slot-reuse wait-frame count and locked settings clamp helper
// used by TerrainVtFix's VisualTerrain::applySettings hook.
uint32_t GetTerrainVtSlotWaitFrames() noexcept;
void SetTerrainVtSlotWaitFrames(uint32_t waitFrames) noexcept;
void ClampVisualTerrainSettings(uint8_t* bytes, uint32_t waitFrames, const char* sourceTag);

// Shared settings-sync lock helpers so EngineLoadingOpt serializes streaming-container mutations
// against EngineSettings without maintaining a separate lock.
bool TryAcquireSettingsSyncLock() noexcept;
void ReleaseSettingsSyncLock() noexcept;

} // namespace ru::frostbite
