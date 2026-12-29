// SPDX-License-Identifier: MIT
#include "frostbite/MainStateObserver.h"

#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineAddresses.h"
#include "frostbite/Singletons.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <type_traits>

namespace ru::frostbite {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 Main::update entry, .pdata end, and prologue.
constexpr uintptr_t kAddrMainUpdate    = 0x14000C380ULL; // bool __fastcall Main::update(Main*)
constexpr uintptr_t kAddrMainUpdateEnd = 0x14000CAB1ULL;
constexpr uint8_t   kSigMainUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24,
};

// Driving Pause Menu singleton (ClientUIMenuRootWidgetEntity) and UISystem screen list.
// kGlobalMenuRootWidgetPtr and kVtableMenuRootWidget are defined in EngineAddresses.h
constexpr size_t    kOffEntityData            = 0x28ULL;        // Entity::m_data
constexpr size_t    kOffMenuRootIsInGarage    = 0xC0ULL;        // UIMenuRootWidgetEntityData::IsInGarage (bool)
constexpr size_t    kOffUiSysScreensBegin     = 0x398ULL;       // ClientUIScreenRenderEntity* vector begin
constexpr size_t    kOffUiSysScreensEnd       = 0x3A0ULL;       // ClientUIScreenRenderEntity* vector end
constexpr size_t    kOffScreenRenderScreenPtr = 0x40ULL;        // ClientUIScreenRenderEntity::m_screen
constexpr size_t    kOffScreenRenderEnabled   = 0x48ULL;        // ClientUIScreenRenderEntity::m_enabled (uint8)
constexpr size_t    kOffRefObjBlueprint       = 0x18ULL;        // ReferenceObjectData::Blueprint
constexpr size_t    kOffAssetName             = 0x10ULL;        // Asset::Name (const char*)
constexpr uintptr_t kBlueprintVtableMin       = kRdataStart;
constexpr uintptr_t kBlueprintVtableMax       = kRdataEnd;

// WeatherGlobalEntity singleton (Rain +0x40, Snow +0x44, Wetness +0x48).
constexpr uintptr_t kGlobalWeatherEntityPtr   = 0x141DB31B0ULL;
constexpr uintptr_t kVtableWeatherGlobal      = 0x1415E5B60ULL;
constexpr uintptr_t kOffWeatherRain           = 0x0040ULL;
constexpr uintptr_t kOffWeatherSnow           = 0x0044ULL;
constexpr uintptr_t kOffWeatherWetness        = 0x0048ULL;
constexpr float     kWeatherRainSnowThreshold = 0.01f;
constexpr float     kWeatherWetnessThreshold  = 0.02f;

// UISystem base vtable (0x141454A00) and RaceUISystem derived vtable (0x14152BB70).
constexpr uintptr_t kVtableUISystem                 = 0x141454A00ULL;
constexpr uintptr_t kExpectedUISystemSlot0          = 0x140236500ULL;
constexpr uintptr_t kExpectedUISystemAllocSlot      = 0x140353AA0ULL; // vt[+0x1B8]
constexpr uintptr_t kVtableSlotUISystemAlloc        = 0x141454BB8ULL;
constexpr uintptr_t kVtableSlotUISystemUpdate       = 0x141454BF8ULL; // vt[+0x1F8]
constexpr uintptr_t kAddrUISystemUpdate             = 0x140359FD0ULL;
constexpr uintptr_t kAddrUISystemUpdateEnd          = 0x14035A731ULL;

constexpr uintptr_t kVtableRaceUISystem             = 0x14152BB70ULL;
constexpr uintptr_t kVtableSlotRaceUISystemAlloc    = 0x14152BD28ULL; // vt[+0x1B8]
constexpr uintptr_t kVtableSlotRaceUISystemUpdate   = 0x14152BD68ULL; // vt[+0x1F8]
constexpr uintptr_t kAddrRaceUISystemUpdate         = 0x1407B2540ULL; // calls 0x140359FD0 @ 0x1407B256D
constexpr uintptr_t kAddrRaceUISystemUpdateEnd      = 0x1407B2820ULL;

constexpr uint8_t kSigUISystemUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83,
};
constexpr uint8_t kSigRaceUISystemUpdate[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x70, 0x48,
};

using FnUISystemUpdate = void(__fastcall*)(void* uiSystem, float deltaTime);

constexpr size_t kMaxPreCallbacks = 8u;
constexpr size_t kMaxUiCallbacks  = 8u;

SRWLOCK                             g_callbackRegLock = SRWLOCK_INIT;
ru::NoDestruct<SafetyHookInline>    g_mainUpdateHook{};
std::atomic<bool>                   g_installed{false};
std::atomic<bool>                   g_uiSystemHooksInstalled{false};
std::atomic<uint32_t>               g_activeHookCalls{0u};
std::atomic<uint32_t>               g_activeUiHookCalls{0u};
std::atomic<FnUISystemUpdate>       g_origUISystemUpdate{nullptr};
std::atomic<FnUISystemUpdate>       g_origRaceUISystemUpdate{nullptr};
std::atomic<MainUpdatePreCallback>  g_preCallbacks[kMaxPreCallbacks]{};
std::atomic<size_t>                 g_preCallbackCount{0u};
std::atomic<UiSystemUpdateCallback> g_uiPreCallbacks[kMaxUiCallbacks]{};
std::atomic<size_t>                 g_uiPreCallbackCount{0u};
std::atomic<UiSystemUpdateCallback> g_uiPostCallbacks[kMaxUiCallbacks]{};
std::atomic<size_t>                 g_uiPostCallbackCount{0u};

static_assert(std::is_trivially_destructible_v<std::atomic<MainUpdatePreCallback>>);
static_assert(std::is_trivially_destructible_v<std::atomic<UiSystemUpdateCallback>>);
static_assert(std::is_trivially_destructible_v<std::atomic<size_t>>);

ru::seh::FaultSite g_stateFault{"MainStateObserver::Snapshot"};

void ReadMenuRootSnapshotSeh(bool& outMenuRootActive, bool& outInGarage, bool& outDrivingMenuOpen) noexcept {
    outMenuRootActive  = false;
    outInGarage        = false;
    outDrivingMenuOpen = false;
    __try {
        const uintptr_t menuRootAddr = *reinterpret_cast<const uintptr_t*>(kGlobalMenuRootWidgetPtr);
        if (ru::seh::IsPlausibleUserPtr(menuRootAddr) &&
            *reinterpret_cast<const uintptr_t*>(menuRootAddr) == kVtableMenuRootWidget) {
            outMenuRootActive = true;
            const uintptr_t menuDataAddr = *reinterpret_cast<const uintptr_t*>(menuRootAddr + kOffEntityData);
            if (ru::seh::IsPlausibleUserPtr(menuDataAddr)) {
                const uint8_t isInGarage = *reinterpret_cast<const uint8_t*>(menuDataAddr + kOffMenuRootIsInGarage);
                if (isInGarage != 0u) {
                    outInGarage = true;
                } else {
                    outDrivingMenuOpen = true;
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_stateFault, GetExceptionCode())) {
        outMenuRootActive  = false;
        outInGarage        = false;
        outDrivingMenuOpen = false;
    }
}

bool IsScreenFadeWidgetActiveSeh() noexcept {
    __try {
        const uintptr_t uiSys = *reinterpret_cast<const uintptr_t*>(kGlobalUiSystemPtr);
        if (!ru::seh::IsPlausibleUserPtr(uiSys)) {
            return false;
        }
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysScreensBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(uiSys + kOffUiSysScreensEnd);
        if (end <= begin || ((end - begin) & 7ULL) != 0ULL) {
            return false;
        }
        const size_t count = (end - begin) / sizeof(uintptr_t);
        if (count == 0u || count > 64u || !ru::seh::IsPlausibleUserPtr(begin)) {
            return false;
        }
        const auto* screens = reinterpret_cast<const uintptr_t*>(begin);
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t sre = screens[i];
            if (!ru::seh::IsPlausibleUserPtr(sre)) {
                continue;
            }
            if (*reinterpret_cast<const uint8_t*>(sre + kOffScreenRenderEnabled) == 0u) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(sre + kOffScreenRenderScreenPtr) == 0ULL) {
                continue;
            }
            const uintptr_t data = *reinterpret_cast<const uintptr_t*>(sre + kOffEntityData);
            if (!ru::seh::IsPlausibleUserPtr(data)) {
                continue;
            }
            const uintptr_t bp = *reinterpret_cast<const uintptr_t*>(data + kOffRefObjBlueprint);
            if (!ru::seh::IsPlausibleUserPtr(bp)) {
                continue;
            }
            const uintptr_t bpVt = *reinterpret_cast<const uintptr_t*>(bp);
            if (bpVt < kBlueprintVtableMin || bpVt >= kBlueprintVtableMax) {
                continue;
            }
            const char* assetName = *reinterpret_cast<const char* const*>(bp + kOffAssetName);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(assetName)) &&
                ru::mem::AsciiEqualsIgnoreCase(assetName, "UI/Flow/FadeWidget")) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_stateFault, GetExceptionCode())) {
        return false;
    }
}

void UpdateWeatherSnapshotSeh() noexcept {
    bool valid = false;
    bool wet   = false;
    __try {
        const uintptr_t weatherAddr = *reinterpret_cast<const uintptr_t*>(kGlobalWeatherEntityPtr);
        if (ru::seh::IsPlausibleUserPtr(weatherAddr) &&
            *reinterpret_cast<const uintptr_t*>(weatherAddr) == kVtableWeatherGlobal) {
            const float rain    = *reinterpret_cast<const float*>(weatherAddr + kOffWeatherRain);
            const float snow    = *reinterpret_cast<const float*>(weatherAddr + kOffWeatherSnow);
            const float wetness = *reinterpret_cast<const float*>(weatherAddr + kOffWeatherWetness);
            if (std::isfinite(rain) && std::isfinite(snow) && std::isfinite(wetness)) {
                valid = true;
                wet   = (rain > kWeatherRainSnowThreshold) ||
                        (snow > kWeatherRainSnowThreshold) ||
                        (wetness > kWeatherWetnessThreshold);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_stateFault, GetExceptionCode())) {
        valid = false;
        wet   = false;
    }
    ru::state::SetWeatherWet(wet);
    ru::state::SetWeatherStateValid(valid);
}

void DispatchPreCallbacks(uintptr_t mainPtr) noexcept {
    size_t n = g_preCallbackCount.load(std::memory_order_acquire);
    if (n > kMaxPreCallbacks) {
        n = kMaxPreCallbacks;
    }
    for (size_t i = 0u; i < n; ++i) {
        const MainUpdatePreCallback fn = g_preCallbacks[i].load(std::memory_order_acquire);
        if (fn != nullptr) {
            fn(mainPtr);
        }
    }
}

void DispatchUiCallbacks(
    const std::atomic<UiSystemUpdateCallback>* callbacks,
    const std::atomic<size_t>& countAtom,
    void* uiSystem,
    float deltaTime) noexcept {
    size_t n = countAtom.load(std::memory_order_acquire);
    if (n > kMaxUiCallbacks) {
        n = kMaxUiCallbacks;
    }
    for (size_t i = 0u; i < n; ++i) {
        const UiSystemUpdateCallback fn = callbacks[i].load(std::memory_order_acquire);
        if (fn != nullptr) {
            fn(uiSystem, deltaTime);
        }
    }
}

void RunUiSystemUpdateImpl(
    void* uiSystem,
    float deltaTime,
    const std::atomic<FnUISystemUpdate>& origAtom) {
    ru::hooks::ScopedActiveCall<uint32_t> hookGuard(g_activeUiHookCalls);
    DispatchUiCallbacks(g_uiPreCallbacks, g_uiPreCallbackCount, uiSystem, deltaTime);
    if (const FnUISystemUpdate orig = origAtom.load(std::memory_order_acquire)) {
        orig(uiSystem, deltaTime);
    }
    DispatchUiCallbacks(g_uiPostCallbacks, g_uiPostCallbackCount, uiSystem, deltaTime);
}

void __fastcall Hooked_UISystemUpdate(void* uiSystem, float deltaTime) {
    RunUiSystemUpdateImpl(uiSystem, deltaTime, g_origUISystemUpdate);
}

void __fastcall Hooked_RaceUISystemUpdate(void* uiSystem, float deltaTime) {
    // RaceUISystem::update (0x1407B2540) invokes base UISystem::update (0x140359FD0)
    // via a direct relative call, not via vtable 0x141454BF8, so this runs once per frame.
    RunUiSystemUpdateImpl(uiSystem, deltaTime, g_origRaceUISystemUpdate);
}

void InstallUiSystemUpdateHooks() noexcept {
    if (!ru::hooks::VerifyFunctionPdata(kAddrUISystemUpdate, kAddrUISystemUpdateEnd, "UISystem::update", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrRaceUISystemUpdate, kAddrRaceUISystemUpdateEnd, "RaceUISystem::update", true)) {
        ru::log::Warn("MainStateObserver: UISystem::update .pdata verification failed; skipping UI update hooks.");
        return;
    }

    if (!ru::mem::IsMemoryReadable(kVtableUISystem, 0x208) ||
        !ru::mem::IsMemoryReadable(kVtableRaceUISystem, 0x208) ||
        !ru::mem::IsMemoryReadable(kAddrUISystemUpdate, sizeof(kSigUISystemUpdate)) ||
        !ru::mem::IsMemoryReadable(kAddrRaceUISystemUpdate, sizeof(kSigRaceUISystemUpdate))) {
        ru::log::Warn("MainStateObserver: UISystem vtable or code region not readable; skipping UI update hooks.");
        return;
    }

    if (*reinterpret_cast<const uintptr_t*>(kVtableUISystem) != kExpectedUISystemSlot0 ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotUISystemAlloc) != kExpectedUISystemAllocSlot ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotUISystemUpdate) != kAddrUISystemUpdate ||
        *reinterpret_cast<const uintptr_t*>(kVtableRaceUISystem) != kExpectedUISystemSlot0 ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotRaceUISystemAlloc) != kExpectedUISystemAllocSlot ||
        *reinterpret_cast<const uintptr_t*>(kVtableSlotRaceUISystemUpdate) != kAddrRaceUISystemUpdate) {
        ru::log::Warn("MainStateObserver: UISystem vtable signature mismatch; skipping UI update hooks.");
        return;
    }

    if (!ru::mem::VerifyBytesEqual(kAddrUISystemUpdate, kSigUISystemUpdate, sizeof(kSigUISystemUpdate)) ||
        !ru::mem::VerifyBytesEqual(kAddrRaceUISystemUpdate, kSigRaceUISystemUpdate, sizeof(kSigRaceUISystemUpdate))) {
        ru::log::Warn("MainStateObserver: UISystem::update prologue mismatch; skipping UI update hooks.");
        return;
    }

    void* origUiUpdate     = nullptr;
    void* origRaceUiUpdate = nullptr;
    const ru::hooks::VtablePatchSpec specs[2] = {
        {kVtableSlotUISystemUpdate,     kAddrUISystemUpdate,     reinterpret_cast<void*>(&Hooked_UISystemUpdate),     &origUiUpdate,     "UISystem::update"},
        {kVtableSlotRaceUISystemUpdate, kAddrRaceUISystemUpdate, reinterpret_cast<void*>(&Hooked_RaceUISystemUpdate), &origRaceUiUpdate, "RaceUISystem::update"},
    };

    g_origUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(kAddrUISystemUpdate), std::memory_order_release);
    g_origRaceUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(kAddrRaceUISystemUpdate), std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeUiHookCalls, 200);
    if (!tx.AddVtablePatchTable(specs, std::size(specs))) {
        tx.Rollback();
        g_origUISystemUpdate.store(nullptr, std::memory_order_release);
        g_origRaceUISystemUpdate.store(nullptr, std::memory_order_release);
        ru::log::Error("MainStateObserver: failed to patch UISystem::update vtable slots; rolled back.");
        return;
    }
    tx.Commit();

    if (origUiUpdate) {
        g_origUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(origUiUpdate), std::memory_order_release);
    }
    if (origRaceUiUpdate) {
        g_origRaceUISystemUpdate.store(reinterpret_cast<FnUISystemUpdate>(origRaceUiUpdate), std::memory_order_release);
    }
    g_uiSystemHooksInstalled.store(true, std::memory_order_release);
}

void RegisterUiCallbackImpl(
    std::atomic<UiSystemUpdateCallback>* callbacks,
    std::atomic<size_t>& countAtom,
    UiSystemUpdateCallback fn,
    const char* label) noexcept {
    if (fn == nullptr) {
        return;
    }
    ru::SrwExclusiveLock lock(g_callbackRegLock);
    const size_t current = countAtom.load(std::memory_order_relaxed);
    for (size_t i = 0u; i < current && i < kMaxUiCallbacks; ++i) {
        if (callbacks[i].load(std::memory_order_relaxed) == fn) {
            return;
        }
    }
    if (current >= kMaxUiCallbacks) {
        ru::log::Error(
            "MainStateObserver: %s registry capacity (%zu) exceeded; callback dropped.",
            label,
            kMaxUiCallbacks);
        return;
    }
    callbacks[current].store(fn, std::memory_order_release);
    countAtom.store(current + 1u, std::memory_order_release);
}

bool __fastcall Hooked_MainUpdate(void* mainPtr) {
    ru::hooks::ScopedActiveCall<uint32_t> hookGuard(g_activeHookCalls);

    bool menuRootActive  = false;
    bool inGarage        = false;
    bool drivingMenuOpen = false;
    ReadMenuRootSnapshotSeh(menuRootActive, inGarage, drivingMenuOpen);
    const bool screenFadeActive = IsScreenFadeWidgetActiveSeh();

    ru::state::SetMenuRootActive(menuRootActive);
    ru::state::SetInGarageOrHideout(inGarage);
    ru::state::SetDrivingMenuOpen(drivingMenuOpen);
    ru::state::SetScreenFadeActiveCached(screenFadeActive);
    UpdateWeatherSnapshotSeh();
    (void)ru::state::IncrementMainFrameSequence();
    ru::state::SetUiContextStateReady(true);

    DispatchPreCallbacks(reinterpret_cast<uintptr_t>(mainPtr));

    return (*g_mainUpdateHook) ? g_mainUpdateHook->call<bool>(mainPtr) : false;
}

} // namespace

void InstallMainStateObserver() noexcept {
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }

    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 50);
    if (!tx.AddInlineVerified(
            g_mainUpdateHook,
            kAddrMainUpdate,
            kAddrMainUpdateEnd,
            kSigMainUpdate,
            sizeof(kSigMainUpdate),
            reinterpret_cast<void*>(&Hooked_MainUpdate),
            "MainStateObserver(Main::update)",
            true)) {
        g_installed.store(false, std::memory_order_release);
        ru::log::Warn("MainStateObserver: failed to hook Main::update; aborting install.");
        return;
    }
    tx.Commit();

    InstallUiSystemUpdateHooks();

    ru::log::Debug("MainStateObserver: installed (uiUpdateHooks=%d).",
                   g_uiSystemHooksInstalled.load(std::memory_order_acquire) ? 1 : 0);
}

bool IsMainStateObserverInstalled() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

bool AreUiSystemUpdateHooksInstalled() noexcept {
    return g_uiSystemHooksInstalled.load(std::memory_order_acquire);
}

void RegisterMainUpdatePreCallback(MainUpdatePreCallback fn) noexcept {
    if (fn == nullptr) {
        return;
    }
    ru::SrwExclusiveLock lock(g_callbackRegLock);
    const size_t current = g_preCallbackCount.load(std::memory_order_relaxed);
    for (size_t i = 0u; i < current && i < kMaxPreCallbacks; ++i) {
        if (g_preCallbacks[i].load(std::memory_order_relaxed) == fn) {
            return;
        }
    }
    if (current >= kMaxPreCallbacks) {
        ru::log::Error(
            "MainStateObserver: pre-callback registry capacity (%zu) exceeded; callback dropped.",
            kMaxPreCallbacks);
        return;
    }
    g_preCallbacks[current].store(fn, std::memory_order_release);
    g_preCallbackCount.store(current + 1u, std::memory_order_release);
}

void RegisterUiSystemPreUpdateCallback(UiSystemUpdateCallback fn) noexcept {
    RegisterUiCallbackImpl(g_uiPreCallbacks, g_uiPreCallbackCount, fn, "ui-pre-callback");
}

void RegisterUiSystemPostUpdateCallback(UiSystemUpdateCallback fn) noexcept {
    RegisterUiCallbackImpl(g_uiPostCallbacks, g_uiPostCallbackCount, fn, "ui-post-callback");
}

bool IsScreenFadeActive() noexcept {
    return IsScreenFadeWidgetActiveSeh();
}

} // namespace ru::frostbite
