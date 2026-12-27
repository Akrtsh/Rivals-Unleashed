// SPDX-License-Identifier: MIT
#pragma once

struct IUnknown;

namespace ru::display {

// Registers AMD Anti-Lag 2 DX11 callbacks with LowLatencyCommon.
void InstallAntiLag2();

// Probes the active D3D11 device's DXGI adapter and amdxx64.dll for AMD Radeon Anti-Lag 2 DX11
// support (safe to call after D3D11 device/swapchain creation).
// Strictly rejects non-AMD DX11 adapters (e.g., hybrid AMD iGPU + NVIDIA RTX systems where amdxx64.dll
// may still be loaded in-process during DXGI enumeration).
// Returns true if Anti-Lag 2 DX11 is available and initialized for the active AMD adapter.
bool TryInitAntiLag2(IUnknown* pDevice = nullptr) noexcept;

// Queries the active DXGI adapter synchronously and initializes AMD Anti-Lag 2 DX11 on a worker
// thread so swapchain creation does not block on amdxx64.dll extension setup.
// Returns true if the active adapter is AMD and async initialization was started (or completed inline).
bool StartAsyncInitAntiLag2(IUnknown* pDevice) noexcept;

// Returns true once AMD Radeon Anti-Lag 2 DX11 has been detected and initialized.
bool IsAntiLag2Available() noexcept;

// Tracks DXGI presentation occlusion and window activation, and serializes AMD Anti-Lag 2
// eMode/maxFPS updates onto Dx11Render outside Present() so Client::update never mutates
// amdxx64.dll's lockless Delag globals concurrently with DelagDevice::BeginDelag / DelagPresent
// or ResizeBuffers / SetFullscreenState.
void SetAntiLag2PresentOccluded(bool occluded) noexcept;
void NotifyAntiLag2WindowActive(bool active) noexcept;
void SyncAntiLag2StateBeforePresent(IUnknown* pSwapChain) noexcept;
void SyncAntiLag2StateAfterPresent(IUnknown* pSwapChain) noexcept;

} // namespace ru::display
