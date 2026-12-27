// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Post-selectLod callback invoked right after VehicleRenderHandler::selectLod (0x1407C8860)
// completes and SH probe scaling deduplication has restored or recorded coefficients.
using VehicleSelectLodPostCallback = void (*)(
    void* vehicleRenderHandler,
    const void* snap,
    void* meshDrawArgs,
    const void* passInfo) noexcept;

// Installs always-on vehicle rendering fixes:
// - Zeroes the 4 uninitialized trailing bytes of the 16-byte stencil descriptor passed from
//   VehicleRenderHandler::submitVehicleMesh (0x1407BCB51) to 0x1406094F0.
// - Deduplicates in-place SH probe coefficient scaling per Present frame across multi-pass
//   calls to VehicleRenderHandler::selectLod (0x1407C8860).
void InstallVehicleRenderFix() noexcept;

// Advances the per-frame vehicle SH scaling deduplication epoch once per rendered Present frame.
void NotifyVehicleShRenderFrame() noexcept;

// Registers or clears (nullptr) an optional post-selectLod callback so consumers such as
// Photo Mode can clamp the local player vehicle to LOD0 without installing a second hook
// on 0x1407C8860.
void SetVehicleSelectLodPostCallback(VehicleSelectLodPostCallback callback) noexcept;

} // namespace ru::display
