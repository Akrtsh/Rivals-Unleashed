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
inline constexpr uintptr_t kGlobalMenuRootWidgetPtr   = 0x141D9ECF0ULL;
inline constexpr uintptr_t kVtableMenuRootWidget      = 0x1415BE8A0ULL;

inline constexpr uintptr_t kGlobalOnlineInitFlag      = 0x141D8D888ULL;
inline constexpr uintptr_t kGlobalOnlineMgrPtr        = 0x141D8D870ULL;

inline constexpr uintptr_t kAddrGameTimeTick          = 0x1403B7230ULL;
inline constexpr uintptr_t kAddrGameTimeTickEnd       = 0x1403B78B5ULL;
inline constexpr uintptr_t kAddrJobHandleIsDone       = 0x1407112E0ULL;
inline constexpr uintptr_t kAddrJobManagerWaitForJob  = 0x140134500ULL;

inline constexpr uintptr_t kAddrProfileCategoryGetFloat    = 0x1402A15B0ULL;
inline constexpr uintptr_t kAddrProfileCategoryGetFloatEnd = 0x1402A166CULL;
inline constexpr uintptr_t kAddrProfileCategorySetFloat    = 0x1402A7DB0ULL;
inline constexpr uintptr_t kAddrProfileCategorySetFloatEnd = 0x1402A7E6FULL;
inline constexpr uintptr_t kAddrProfileCategoryGetInt      = 0x1402A1760ULL;
inline constexpr uintptr_t kAddrProfileCategoryGetIntEnd   = 0x1402A1813ULL;

inline constexpr uintptr_t kAddrEntityBusLinkHandleCtor = 0x14020FCF0ULL;
inline constexpr uintptr_t kAddrEntityBusLinkHandleGet  = 0x140214830ULL;
inline constexpr uintptr_t kAddrEntityBusLinkHandleDtor = 0x140210E50ULL;

} // namespace ru::frostbite
