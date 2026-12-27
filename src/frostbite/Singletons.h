// SPDX-License-Identifier: MIT
#pragma once

#include "core/SehMemory.h"

#include <intrin.h>
#include <cstdint>

namespace ru::frostbite {

// Canonical NFS14.exe v1.4.0.0 x64 image bounds and core singleton globals.
constexpr uintptr_t kExeBase                     = 0x140000000ULL;
constexpr uintptr_t kRdataStart                  = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd                    = 0x1419F1000ULL;

constexpr uintptr_t kGlobalSettingsManager       = 0x141CACD28ULL;
constexpr uintptr_t kAddrSettingsGetContainer    = 0x14016FAC0ULL;
constexpr uintptr_t kGlobalProfileOptionsManager = 0x141D043A8ULL;
constexpr uintptr_t kGlobalDx11DisplayManager    = 0x141D37490ULL; // Dx11Renderer / screen table (+0x30 count, +0x38 Dx11Screen[stride 0xF0])
constexpr uintptr_t kGlobalDx11RenderDevice      = 0x141D37498ULL; // Dx11RenderDevice*
constexpr uintptr_t kGlobalLocalPlayerVehicle    = 0x141D89B58ULL; // ClientRaceVehicleEntity*
constexpr uintptr_t kGlobalPrimaryWindowHwnd     = 0x1419F6108ULL; // Primary game HWND*
constexpr uintptr_t kGlobalGameShutdownFlag      = 0x141A7A134ULL;

inline bool IsGameShuttingDownSeh() noexcept {
    uint8_t flag = 0;
    return ru::seh::SafeReadU8(kGlobalGameShutdownFlag, flag) && (flag != 0u);
}

inline uintptr_t QuerySettingsContainerSafe(uintptr_t typeInfoAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(typeInfoAddr)) {
        return 0u;
    }
    uintptr_t settingsMgr = 0u;
    uintptr_t bucketsPtr  = 0u;
    uint32_t  bucketCount = 0u;
    // Validate SettingsManager hash-table header before calling getContainer outside SEH (+0x40 CS).
    if (!ru::seh::SafeReadPtr(kGlobalSettingsManager, settingsMgr) ||
        !ru::seh::IsPlausibleAlignedPtr(settingsMgr, 8u) ||
        !ru::seh::SafeReadPtr(settingsMgr + 0xA8ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(settingsMgr + 0xB0ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return 0u;
    }
    using GetContainerFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);
    const uintptr_t container = reinterpret_cast<GetContainerFn>(kAddrSettingsGetContainer)(
        settingsMgr, typeInfoAddr);
    return ru::seh::IsPlausibleUserPtr(container) ? container : 0u;
}

inline bool IsVisualFrameInterpolationEnabled() noexcept {
    constexpr uintptr_t kCachedClientSettingsAddr = 0x141A4A8D0ULL;
    constexpr uintptr_t kClientSettingsTypeInfo   = 0x141F717F0ULL;

    uintptr_t container = 0u;
    if (!ru::seh::SafeReadPtr(kCachedClientSettingsAddr, container) || container == 0u) {
        container = QuerySettingsContainerSafe(kClientSettingsTypeInfo);
        if (container == 0u) {
            return false;
        }
        _InterlockedExchange64(
            reinterpret_cast<volatile long long*>(kCachedClientSettingsAddr),
            static_cast<long long>(container));
    }
    uint8_t enabled = 0u;
    return ru::seh::IsPlausibleUserPtr(container) &&
           ru::seh::SafeReadU8(container + 0xCAULL, enabled) &&
           (enabled != 0u);
}

} // namespace ru::frostbite
