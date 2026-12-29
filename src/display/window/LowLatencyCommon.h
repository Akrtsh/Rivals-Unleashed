// SPDX-License-Identifier: MIT
#pragma once

struct IUnknown;

namespace ru {
struct Config;
}

namespace ru::display {

using LowLatencyPreInputFn        = bool (*)() noexcept;
using LowLatencyPostSimFn         = void (*)() noexcept;
using LowLatencyTransitionBeginFn = void (*)(IUnknown* pSwapChain) noexcept;
using LowLatencyTransitionEndFn   = void (*)() noexcept;

// Installs the shared Client::update pre-input hook used to pace frames via low-latency backends
// and dispatch Client::update observers across decoupled layers.
void InstallLowLatencyCommon();

// Returns true once the Client::update pre-input latency hook has been armed.
bool IsLowLatencyHookArmed() noexcept;

// Registers a low-latency backend's per-frame Client::update callbacks.
// preInput returns true if the backend claimed the frame (stopping subsequent backends from
// running); postSim runs after Client::update returns iff preInput returned true.
void RegisterLowLatencyClientUpdate(
    LowLatencyPreInputFn preInput,
    LowLatencyPostSimFn postSim = nullptr) noexcept;

// Registers callbacks invoked around primary swapchain mode/buffer transitions.
// onBegin runs in registration order; onEnd runs in reverse order.
void RegisterLowLatencySwapChainTransition(
    LowLatencyTransitionBeginFn onBegin,
    LowLatencyTransitionEndFn onEnd) noexcept;

// Notifies registered low-latency backends that a primary swapchain transition is starting/ending.
void BeginLowLatencySwapChainTransition(IUnknown* pSwapChain = nullptr) noexcept;
void EndLowLatencySwapChainTransition() noexcept;

// Queries PCI vendor/device IDs and sanitized adapter description from a D3D11/DXGI device under SEH.
bool QueryDxgiAdapterInfoSeh(
    IUnknown* pDevice,
    unsigned int& outVendorId,
    unsigned int& outDeviceId,
    char (&outDesc)[128]) noexcept;

// Resolves a driver-side target FPS limit from Config::maxFps (0 = unlimited, negative = active display Hz).
unsigned int ResolveDriverTargetFps(const Config& cfg) noexcept;

} // namespace ru::display
