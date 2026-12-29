// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::frostbite {

// Verified NFS14.exe v1.4.0.0 x64 PE section bounds (ImageBase = 0x140000000).
inline constexpr uintptr_t kExeBase       = 0x140000000ULL;
inline constexpr uintptr_t kExeScanEnd    = 0x1420BD000ULL;
inline constexpr uintptr_t kCodeStart     = 0x140001000ULL;
inline constexpr uintptr_t kCodeEnd       = 0x1413A961CULL;
inline constexpr uintptr_t kRdataStart    = 0x1413AA000ULL;
inline constexpr uintptr_t kRdataEnd      = 0x1419F1000ULL;
inline constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
inline constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
inline constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
inline constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
inline constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
inline constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

// Shared Frostbite singleton pointers.
inline constexpr uintptr_t kGlobalMainPtr                  = 0x141A4A868ULL; // fb::Main*
inline constexpr uintptr_t kGlobalGameTimeSettings         = 0x141A4A8C8ULL; // GameTimeSettings*
inline constexpr uintptr_t kCachedClientSettingsAddr       = 0x141A4A8D0ULL;
inline constexpr uintptr_t kGlobalGameShutdownFlag         = 0x141A7A134ULL;
inline constexpr uintptr_t kGlobalPrimaryWindowHwnd        = 0x1419F6108ULL; // Primary game HWND*
inline constexpr uintptr_t kGlobalSettingsManager          = 0x141CACD28ULL;
inline constexpr uintptr_t kGlobalClientDelayUpdater       = 0x141CF1810ULL;
inline constexpr uintptr_t kGlobalClientSeqUpdaters        = 0x141CF5370ULL;
inline constexpr uintptr_t kGlobalProfileOptionsManager    = 0x141D043A8ULL;
inline constexpr uintptr_t kGlobalWorldRenderSettings      = 0x141D04600ULL;
inline constexpr uintptr_t kGlobalStreamingGatePtr         = 0x141D08BC8ULL;
inline constexpr uintptr_t kGlobalUiSystemPtr              = 0x141D09F10ULL;
inline constexpr uintptr_t kGlobalDxShaderSystem           = 0x141D35818ULL; // DxShaderSystem*
inline constexpr uintptr_t kGlobalDx11DisplayManager       = 0x141D37490ULL; // Dx11Renderer / screen table
inline constexpr uintptr_t kGlobalDx11RenderDevice         = 0x141D37498ULL; // Dx11RenderDevice*
inline constexpr uintptr_t kGlobalVisualEnvironmentManager = 0x141D3BA10ULL; // VisualEnvironmentManager*
inline constexpr uintptr_t kGlobalLocalPlayerVehicle       = 0x141D89B58ULL; // ClientRaceVehicleEntity*
inline constexpr uintptr_t kGlobalOnlineMgrPtr             = 0x141D8D870ULL;
inline constexpr uintptr_t kGlobalOnlineInitFlag           = 0x141D8D888ULL;
inline constexpr uintptr_t kGlobalMenuRootWidgetPtr        = 0x141D9ECF0ULL;
inline constexpr uintptr_t kGlobalSupportedDacModes        = 0x141DF2330ULL;
inline constexpr uintptr_t kGlobalSupportedDacModeCount    = 0x141DF2348ULL;
inline constexpr uintptr_t kGlobalSoundSystem              = 0x141DF2BA8ULL; // SoundSystem*
inline constexpr uintptr_t kGlobalAudioSettings            = 0x141DF2BD0ULL; // AudioSettings*
inline constexpr uintptr_t kAddrTypeInfoFloat32            = 0x141F2F2A8ULL;
inline constexpr uintptr_t kAddrTypeInfoClientSettings     = 0x141F717F0ULL;
inline constexpr uintptr_t kVtableMenuRootWidget           = 0x1415BE8A0ULL;

// Shared Frostbite helper / vtable stub addresses duplicated across multiple modules.
inline constexpr uintptr_t kAddrStubNoop                   = 0x140169F90ULL;
inline constexpr uintptr_t kAddrStubReturnFalse            = 0x14030A0B0ULL;
inline constexpr uintptr_t kAddrStubReturnTrue             = 0x140759840ULL;

inline constexpr uintptr_t kAddrJobManagerWaitForJob       = 0x140134500ULL;
inline constexpr uintptr_t kAddrMemoryArenaAlloc           = 0x140146020ULL;
inline constexpr uintptr_t kAddrMemoryArenaFree            = 0x140146AD0ULL;
inline constexpr uintptr_t kAddrCacheDataCallListeners     = 0x140150CB0ULL;
inline constexpr uintptr_t kAddrPropGetPtr                 = 0x140156620ULL;
inline constexpr uintptr_t kAddrMutexLock                  = 0x140162FC0ULL;
inline constexpr uintptr_t kAddrMutexUnlock                = 0x140164890ULL;
inline constexpr uintptr_t kAddrSettingsGetContainer       = 0x14016FAC0ULL;
inline constexpr uintptr_t kAddrEntityBusLinkHandleCtor    = 0x14020FCF0ULL;
inline constexpr uintptr_t kAddrEntityBusLinkHandleDtor    = 0x140210E50ULL;
inline constexpr uintptr_t kAddrEntityBusLinkHandleGet     = 0x140214830ULL;
inline constexpr uintptr_t kAddrEntityBusGetBusInfo        = 0x14023B600ULL;
inline constexpr uintptr_t kAddrEntityBusFireEvent         = 0x14023CEE0ULL;
inline constexpr uintptr_t kAddrEntityFireEvent            = 0x140240550ULL;
inline constexpr uintptr_t kAddrSequenceEntityUpdateSingle = 0x140241120ULL;
inline constexpr uintptr_t kAddrSimpleUpdaterFlush         = 0x14024B430ULL;

inline constexpr uintptr_t kAddrProfileCategoryGetFloat    = 0x1402A15B0ULL;
inline constexpr uintptr_t kAddrProfileCategoryGetFloatEnd = 0x1402A166CULL;
inline constexpr uintptr_t kAddrProfileCategoryGetInt      = 0x1402A1760ULL;
inline constexpr uintptr_t kAddrProfileCategoryGetIntEnd   = 0x1402A1813ULL;
inline constexpr uintptr_t kAddrProfileCategorySetFloat    = 0x1402A7DB0ULL;
inline constexpr uintptr_t kAddrProfileCategorySetFloatEnd = 0x1402A7E6FULL;

inline constexpr uintptr_t kAddrGameTimeTick               = 0x1403B7230ULL;
inline constexpr uintptr_t kAddrGameTimeTickEnd            = 0x1403B78B5ULL;
inline constexpr uintptr_t kAddrJobHandleIsDone            = 0x1407112E0ULL;
inline constexpr uintptr_t kAddrDriverUpdateRuntimeParam   = 0x140872630ULL;

} // namespace ru::frostbite
