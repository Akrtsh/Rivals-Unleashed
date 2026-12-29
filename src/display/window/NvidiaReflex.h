// SPDX-License-Identifier: MIT
#pragma once

struct IUnknown;

namespace ru::display {

// Probes the active D3D11 device's DXGI adapter and nvapi64.dll for NVIDIA Reflex DX11 support
// (safe to call after D3D11 device/swapchain creation). Strictly rejects non-NVIDIA adapters
// and GPUs/drivers that fail the NVAPI Reflex sleep-mode capability check.
// Returns true if NVIDIA Reflex DX11 is available and initialized for the active NVIDIA device.
bool TryInitNvidiaReflex(IUnknown* pDevice = nullptr) noexcept;

// Returns true once NVIDIA Reflex DX11 has been detected and initialized on the active device.
bool IsNvidiaReflexAvailable() noexcept;

// Emits PRESENT_START / PRESENT_END around the primary swapchain Present() call when a valid
// frameID is active on the render thread. Callers must skip DXGI_PRESENT_TEST probes.
// Returns true when PRESENT_START was emitted and NotifyNvidiaReflexPresentEnd() must run.
bool NotifyNvidiaReflexPresentStart() noexcept;
void NotifyNvidiaReflexPresentEnd() noexcept;

// Handles NVIDIA PCLStats ping window messages (PC_Latency_Stats_Ping) from the game's WndProc,
// emitting PC_LATENCY_PING (marker 8) to both PCLStats ETW and NVAPI.
// Returns true if msg matched the registered PCLStats ping message.
bool HandleNvidiaReflexWindowMessage(unsigned int msg) noexcept;

} // namespace ru::display
