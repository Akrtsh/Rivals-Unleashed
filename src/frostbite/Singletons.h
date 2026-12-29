// SPDX-License-Identifier: MIT
#pragma once

#include "core/HookTransaction.h"
#include "core/Memory.h"
#include "core/SehMemory.h"

#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace ru::frostbite {

// Canonical NFS14.exe v1.4.0.0 x64 image bounds and core singleton globals.
constexpr uintptr_t kExeBase                     = 0x140000000ULL;
constexpr uintptr_t kRdataStart                  = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd                    = 0x1419F1000ULL;

constexpr uintptr_t kGlobalSettingsManager       = 0x141CACD28ULL;
constexpr uintptr_t kAddrSettingsGetContainer    = 0x14016FAC0ULL;
constexpr uintptr_t kGlobalProfileOptionsManager = 0x141D043A8ULL;
constexpr uintptr_t kCachedClientSettingsAddr    = 0x141A4A8D0ULL;
constexpr uintptr_t kGlobalDx11DisplayManager    = 0x141D37490ULL; // Dx11Renderer / screen table (+0x30 count, +0x38 Dx11Screen[stride 0xF0])
constexpr uintptr_t kGlobalDx11RenderDevice      = 0x141D37498ULL; // Dx11RenderDevice*
constexpr uintptr_t kGlobalDxShaderSystem        = 0x141D35818ULL; // DxShaderSystem*
constexpr uintptr_t kGlobalLocalPlayerVehicle    = 0x141D89B58ULL; // ClientRaceVehicleEntity*
constexpr uintptr_t kGlobalPrimaryWindowHwnd     = 0x1419F6108ULL; // Primary game HWND*
constexpr uintptr_t kGlobalGameShutdownFlag      = 0x141A7A134ULL;

constexpr size_t kOffProfileOptionsGstRender     = 0x70ULL; // Category 1 = GstRender (0x10 + 1*0x60)
constexpr size_t kOffProfileOptionsGstInput      = 0xD0ULL; // Category 2 = GstInput  (0x10 + 2*0x60)

namespace detail {
inline std::atomic<int> g_profGetFloatVerifyState{0}; // 0=unchecked, 1=ok, -1=failed
inline std::atomic<int> g_profGetIntVerifyState{0};
} // namespace detail

inline bool IsGameShuttingDownSeh() noexcept {
    uint8_t flag = 0;
    return ru::seh::SafeReadU8(kGlobalGameShutdownFlag, flag) && (flag != 0u);
}

inline bool ResolveWeakPtrSeh(uintptr_t weakSlotAddr, uintptr_t& outObj) noexcept {
    outObj = 0u;
    uintptr_t slotTarget = 0u;
    if (!ru::seh::SafeReadPtr(weakSlotAddr, slotTarget) || slotTarget < 8u) {
        return false;
    }
    const uintptr_t obj = slotTarget - 8u;
    if (!ru::seh::IsPlausibleUserPtr(obj)) {
        return false;
    }
    outObj = obj;
    return true;
}

inline bool ValidateProfileOptionsCategoryHeader(size_t categoryOffset, uintptr_t& outCategoryAddr) noexcept {
    outCategoryAddr = 0u;
    uintptr_t mgr = 0u;
    if (!ru::seh::SafeReadPtr(kGlobalProfileOptionsManager, mgr) ||
        !ru::seh::IsPlausibleAlignedPtr(mgr, 8u)) {
        return false;
    }
    const uintptr_t catAddr = mgr + categoryOffset;
    uintptr_t bucketsPtr = 0u;
    uint32_t bucketCount = 0u;
    if (!ru::seh::SafeReadPtr(catAddr + 0x38ULL, bucketsPtr) ||
        !ru::seh::IsPlausibleAlignedPtr(bucketsPtr, 8u) ||
        !ru::seh::SafeReadU32(catAddr + 0x40ULL, bucketCount) ||
        bucketCount == 0u || bucketCount > 65536u) {
        return false;
    }
    outCategoryAddr = catAddr;
    return true;
}

inline bool QueryProfileOptionFloatSeh(
    size_t categoryOffset,
    const char* key,
    float fallback,
    float& outValue) noexcept {
    outValue = fallback;
    if (key == nullptr || !ru::mem::IsMainExecutableRivalsX64()) {
        return false;
    }
    constexpr uintptr_t kAddrGetFloat    = 0x1402A15B0ULL;
    constexpr uintptr_t kAddrGetFloatEnd = 0x1402A166CULL;
    static constexpr uint8_t kSigGetFloat[16] = {
        0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
        0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
    };
    int verifyState = detail::g_profGetFloatVerifyState.load(std::memory_order_acquire);
    if (verifyState == 0) {
        const bool ok = ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrGetFloat, kAddrGetFloatEnd, kSigGetFloat, sizeof(kSigGetFloat),
            "ProfileOptionsCategory::getFloat", true);
        verifyState = ok ? 1 : -1;
        detail::g_profGetFloatVerifyState.store(verifyState, std::memory_order_release);
    }
    if (verifyState != 1) {
        return false;
    }
    uintptr_t catAddr = 0u;
    if (!ValidateProfileOptionsCategoryHeader(categoryOffset, catAddr)) {
        return false;
    }
    using FnGetFloat = float(__fastcall*)(void* cat, const char* keyName, float fb);
    __try {
        outValue = reinterpret_cast<FnGetFloat>(kAddrGetFloat)(reinterpret_cast<void*>(catAddr), key, fallback);
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        outValue = fallback;
        return false;
    }
}

inline bool QueryProfileOptionIntSeh(
    size_t categoryOffset,
    const char* key,
    int32_t fallback,
    int32_t& outValue) noexcept {
    outValue = fallback;
    if (key == nullptr || !ru::mem::IsMainExecutableRivalsX64()) {
        return false;
    }
    constexpr uintptr_t kAddrGetInt    = 0x1402A1760ULL;
    constexpr uintptr_t kAddrGetIntEnd = 0x1402A1813ULL;
    static constexpr uint8_t kSigGetInt[16] = {
        0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
        0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
    };
    int verifyState = detail::g_profGetIntVerifyState.load(std::memory_order_acquire);
    if (verifyState == 0) {
        const bool ok = ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrGetInt, kAddrGetIntEnd, kSigGetInt, sizeof(kSigGetInt),
            "ProfileOptionsCategory::getInt", true);
        verifyState = ok ? 1 : -1;
        detail::g_profGetIntVerifyState.store(verifyState, std::memory_order_release);
    }
    if (verifyState != 1) {
        return false;
    }
    uintptr_t catAddr = 0u;
    if (!ValidateProfileOptionsCategoryHeader(categoryOffset, catAddr)) {
        return false;
    }
    using FnGetInt = int32_t(__fastcall*)(void* cat, const char* keyName, int32_t fb);
    __try {
        outValue = reinterpret_cast<FnGetInt>(kAddrGetInt)(reinterpret_cast<void*>(catAddr), key, fallback);
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        outValue = fallback;
        return false;
    }
}

// Inner helper for ResolveEntityBusLinkTargetSeh: guarantees EntityBusLinkHandle destruction
// via __try / __finally even if reading the link target faults.
template <typename InspectFn>
inline bool ResolveEntityBusLinkTargetInner(
    void* entityBus,
    const void* targetTypeInfo,
    const void* linkSpec,
    const void* busTypeInfo,
    InspectFn&& inspectTarget) noexcept {
    constexpr uintptr_t kAddrCtor = 0x14020FCF0ULL;
    constexpr uintptr_t kAddrGet  = 0x140214830ULL;
    constexpr uintptr_t kAddrDtor = 0x140210E50ULL;
    using FnCtor = void*(__fastcall*)(void*, const void*, const void*, const void*, void*);
    using FnGet  = void*(__fastcall*)(void*, uint8_t);
    using FnDtor = void(__fastcall*)(void*);

    alignas(16) uint8_t handleBuf[0x60]{};
    bool constructed = false;
    bool result = false;
    __try {
        reinterpret_cast<FnCtor>(kAddrCtor)(handleBuf, targetTypeInfo, linkSpec, busTypeInfo, entityBus);
        constructed = true;
        void* target = reinterpret_cast<FnGet>(kAddrGet)(handleBuf, 0u);
        result = inspectTarget(target);
    } __finally {
        if (constructed) {
            reinterpret_cast<FnDtor>(kAddrDtor)(handleBuf);
        }
    }
    return result;
}

// Resolves an EntityBus link target using a stack-allocated EntityBusLinkHandle, catching
// any SEH access violation after the handle destructor finishes.
template <typename InspectFn>
inline bool ResolveEntityBusLinkTargetSeh(
    void* entityBus,
    const void* targetTypeInfo,
    const void* linkSpec,
    const void* busTypeInfo,
    InspectFn&& inspectTarget) noexcept {
    if (entityBus == nullptr || linkSpec == nullptr) {
        return false;
    }
    __try {
        return ResolveEntityBusLinkTargetInner(
            entityBus, targetTypeInfo, linkSpec, busTypeInfo, inspectTarget);
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return false;
    }
}

struct AllDriveSessionInfo {
    bool      onlineReady    = false;
    int32_t   authState      = -1;
    bool      smLayoutValid  = false;
    uintptr_t allDriveSM     = 0u;
    uintptr_t curState       = 0u;
    uintptr_t spState        = 0u;
    uintptr_t idleState      = 0u;
    int32_t   smMode         = 0;
    bool      isSpState      = false;
    bool      isIdleState    = false;
    bool      isMpDriving    = false;
    char      curStateName[64]{};
};

// Reads OnlineRoot -> OnlineController -> AllDriveSM state inside the caller's SEH context
// (no nested __try, safe to call directly from existing SEH readers).
inline void ReadAllDriveSessionInfoUnchecked(
    uintptr_t onlineInitFlagAddr,
    uintptr_t onlineMgrPtrAddr,
    AllDriveSessionInfo& out) noexcept {
    constexpr uintptr_t kVtableOnlineRoot        = 0x141526150ULL;
    constexpr uintptr_t kVtableAllDriveSM        = 0x1415CCAA0ULL;
    constexpr uintptr_t kVtableSinglePlayerState = 0x1415CCF08ULL;
    constexpr uintptr_t kVtableMultiplayerState  = 0x1415CCE30ULL;
    constexpr size_t    kOffOnlineMgrRoot        = 0x58ULL;
    constexpr size_t    kOffOnlineRootAuthState  = 0xE44ULL;
    constexpr size_t    kOffOnlineRootController = 0x1518ULL;
    constexpr size_t    kOffOnlineCtrlStateMach  = 0x40ULL;
    constexpr size_t    kOffSMCurrentState       = 0x68ULL;
    constexpr size_t    kOffSMSinglePlayerState  = 0xA8ULL;
    constexpr size_t    kOffSMIdleState          = 0x80ULL;
    constexpr size_t    kOffSMMode               = 0x418ULL;
    constexpr size_t    kOffStateName            = 0x98ULL;
    constexpr size_t    kOffMpSubSMCurrentState  = 0xE0ULL;

    out = {};
    if ((*reinterpret_cast<const uint32_t*>(onlineInitFlagAddr) & 1u) == 0u) {
        return;
    }
    const uintptr_t onlineMgr = *reinterpret_cast<const uintptr_t*>(onlineMgrPtrAddr);
    if (!ru::seh::IsPlausibleUserPtr(onlineMgr)) {
        return;
    }
    const uintptr_t onlineRoot = *reinterpret_cast<const uintptr_t*>(onlineMgr + kOffOnlineMgrRoot);
    if (!ru::seh::IsPlausibleUserPtr(onlineRoot) ||
        *reinterpret_cast<const uintptr_t*>(onlineRoot) != kVtableOnlineRoot) {
        return;
    }
    out.onlineReady = true;
    out.authState = *reinterpret_cast<const int32_t*>(onlineRoot + kOffOnlineRootAuthState);
    out.smLayoutValid = true;

    const uintptr_t onlineCtrl = *reinterpret_cast<const uintptr_t*>(onlineRoot + kOffOnlineRootController);
    if (ru::seh::IsPlausibleUserPtr(onlineCtrl)) {
        const uintptr_t candidateSM = *reinterpret_cast<const uintptr_t*>(onlineCtrl + kOffOnlineCtrlStateMach);
        if (candidateSM != 0ULL) {
            if (ru::seh::IsPlausibleUserPtr(candidateSM) &&
                *reinterpret_cast<const uintptr_t*>(candidateSM) == kVtableAllDriveSM) {
                out.allDriveSM = candidateSM;
            } else {
                out.smLayoutValid = false;
            }
        }
    }
    if (out.allDriveSM == 0ULL) {
        return;
    }
    out.curState  = *reinterpret_cast<const uintptr_t*>(out.allDriveSM + kOffSMCurrentState);
    out.spState   = *reinterpret_cast<const uintptr_t*>(out.allDriveSM + kOffSMSinglePlayerState);
    out.idleState = *reinterpret_cast<const uintptr_t*>(out.allDriveSM + kOffSMIdleState);
    out.smMode    = *reinterpret_cast<const int32_t*>(out.allDriveSM + kOffSMMode);

    if (!ru::seh::IsPlausibleUserPtr(out.curState)) {
        return;
    }
    const char* stateName = *reinterpret_cast<const char* const*>(out.curState + kOffStateName);
    ru::mem::CopySafeAsciiName(stateName, out.curStateName);
    out.isSpState = (out.curState == out.spState &&
                     *reinterpret_cast<const uintptr_t*>(out.curState) == kVtableSinglePlayerState);
    out.isIdleState = (out.curState == out.idleState);

    if (std::strcmp(out.curStateName, "MultiplayerGameState") == 0) {
        out.isMpDriving = true;
        if (*reinterpret_cast<const uintptr_t*>(out.curState) == kVtableMultiplayerState) {
            const uintptr_t mpSubState = *reinterpret_cast<const uintptr_t*>(out.curState + kOffMpSubSMCurrentState);
            if (ru::seh::IsPlausibleUserPtr(mpSubState)) {
                char subName[64]{};
                const char* subNamePtr = *reinterpret_cast<const char* const*>(mpSubState + kOffStateName);
                ru::mem::CopySafeAsciiName(subNamePtr, subName);
                if (std::strcmp(subName, "WaitingForHostMigration") == 0 ||
                    std::strcmp(subName, "HostMigration") == 0) {
                    out.isMpDriving = false;
                }
            }
        }
    }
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
    constexpr uintptr_t kClientSettingsTypeInfo = 0x141F717F0ULL;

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
