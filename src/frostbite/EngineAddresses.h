// SPDX-License-Identifier: MIT
#pragma once

#include "frostbite/Singletons.h"

#include <cstdint>

namespace ru::frostbite {

// Verified NFS14.exe v1.4.0.0 x64 PE section bounds (ImageBase = 0x140000000).
inline constexpr uintptr_t kExeScanEnd    = 0x1420BD000ULL;
inline constexpr uintptr_t kCodeStart     = 0x140001000ULL;
inline constexpr uintptr_t kCodeEnd       = 0x1413A961CULL;
inline constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
inline constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
inline constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
inline constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
inline constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
inline constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

// Shared Frostbite helper / vtable stub addresses duplicated across multiple modules.
inline constexpr uintptr_t kAddrStubNoop              = 0x140169F90ULL;
inline constexpr uintptr_t kAddrStubReturnFalse       = 0x14030A0B0ULL;
inline constexpr uintptr_t kAddrStubReturnTrue        = 0x140759840ULL;

inline constexpr uintptr_t kAddrMutexLock             = 0x140162FC0ULL;
inline constexpr uintptr_t kAddrMutexUnlock           = 0x140164890ULL;
inline constexpr uintptr_t kAddrCacheDataCallListeners = 0x140150CB0ULL;
inline constexpr uintptr_t kAddrEntityFireEvent       = 0x140240550ULL;
inline constexpr uintptr_t kAddrSimpleUpdaterFlush    = 0x14024B430ULL;

inline constexpr uintptr_t kGlobalUiSystemPtr         = 0x141D09F10ULL;
inline constexpr uintptr_t kGlobalStreamingGatePtr    = 0x141D08BC8ULL;

} // namespace ru::frostbite
