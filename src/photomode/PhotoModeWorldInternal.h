// SPDX-License-Identifier: MIT
#pragma once

#include "photomode/PhotoModeWorld.h"

#include "core/HookTransaction.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Singletons.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru::photomode::world_detail {

// Shared NFS14.exe v1.4.0.0 x64 addresses, vtables, and entity offsets.
constexpr uintptr_t kGlobalLocalPlayerVehiclePtr  = ru::frostbite::kGlobalLocalPlayerVehicle;
constexpr uintptr_t kGlobalVemPtr                 = ru::frostbite::kGlobalVisualEnvironmentManager; // VisualEnvironmentManager*
constexpr uintptr_t kVtClientRaceLightComp        = 0x141541170ULL;

constexpr size_t   kOffCompCollectionPtr          = 0x008ULL; // Component::m_collection ([col + 0x00] = owner Entity*)
constexpr size_t   kOffEntityComponentCollection  = 0x038ULL;
constexpr size_t   kOffEntityFlags                = 0x018ULL; // uint32 Entity::m_flags (bit 18 = 0x40000 SpatialEntity::Flag_Renderable)
constexpr uint32_t kEntityFlagRenderable          = 0x00040000U;

// Shared fixed capacities.
constexpr int    kMaxAeroComps          = 8;
constexpr int    kMaxAeroTrackers       = 8;
constexpr int    kMaxHiddenDrivers      = 16;
constexpr size_t kMaxTrackedTodEntities = 16;

// ============================================================================
// Shared Snapshot & Diagnostic Structs (Trivially Destructible Only)
// ============================================================================

struct TodSnapshot {
    bool  valid = false;
    float currentTime = 12.0f;
};

struct WeatherSnapshot {
    bool  valid = false;
    float rain = 0.0f;
    float snow = 0.0f;
    float wetness = 0.0f;
};

struct LightSnapshot {
    bool      valid = false;
    uintptr_t vehicleAddr = 0;
    uintptr_t lightCompAddr = 0;
    float     tailBrakeIntensity = 0.0f;
    float     carLightsMain[4]{};
    float     carLightsBlinkers[4]{};
    float     sirens[4]{};
    float     onOff[4]{};
    uint8_t   inputHeadlights = 0;
    uint8_t   inputTailLights = 0;
    uint8_t   isBraking = 0;
    uint8_t   copSirensActive = 0;
    uint8_t   flagHeadlights = 0;
    uint8_t   flagTailLights = 0;
    uint8_t   flagBrakeLights = 0;
    uint8_t   flagReverseL = 0;
    uint8_t   flagReverseR = 0;
    uint8_t   flagSirenBar[4]{};
    uint8_t   flagSirenBlinkerR = 0;
    uint8_t   flagSirenBlinkerL = 0;
};

struct AeroSnapshot {
    bool      valid          = false;
    uintptr_t vehicleAddr    = 0;
    uintptr_t vehicleBusAddr = 0;
    int       compCount      = 0;
    uintptr_t animCompAddrs[kMaxAeroComps]{};
    float     values[kMaxAeroComps][8]{};
    int       trackerCount   = 0;
    uintptr_t trackerAddrs[kMaxAeroTrackers]{};
    float     trackerOrigValues[kMaxAeroTrackers]{};
};

struct AeroApplyStats {
    int compsFound      = 0;
    int compsUpdated    = 0;
    int trackersUpdated = 0;
    int seqsUpdated     = 0;
};

struct HiddenDriverEntry {
    void*     driverEntity       = nullptr;
    uintptr_t entityVtable       = 0;
    uint8_t   setStatModelHidden = 0;       // 1 if we set bit 4 (0x10) of [driverEntity + 0x102]
    uint8_t   clearedRenderable  = 0;       // 1 if we called SpatialEntity::setRenderable(driverEntity, false)
};

struct DriverScanStats {
    int       hasLocalVehicle     = 0;
    int       driverCompCount     = 0;
    int       driverEntityCount   = 0;
    int       newlyHiddenCount    = 0;
    uintptr_t firstDriverVt       = 0;
    uint8_t   firstVisFlagsBefore = 0;
    uint8_t   firstVisFlagsAfter  = 0;
    uint32_t  firstEntFlagsBefore = 0;
    uint32_t  firstEntFlagsAfter  = 0;
};

struct CarWetVeDiagStats {
    uint32_t shaderParamCountBefore = 0;
    uint32_t shaderParamCountAfter  = 0;
    uint32_t upsertedCount          = 0;
    float    carWetness             = 0.0f;
    float    rainIntensity          = 0.0f;
};

struct TodRestoreSlot {
    uintptr_t entityAddr = 0;
    int       framesLeft = 0;
    bool      active     = false;
};

struct EnvHookInstallResult {
    bool okTodUpd   = false;
    bool okTodBlend = false;
    bool okWeather  = false;
};

struct VehicleHookInstallResult {
    bool okDriver = false;
    bool okLight  = false;
};

using WorldHookCallGuard = ru::hooks::ScopedActiveCall<int>;

// ============================================================================
// Shared Coordinator State & Helpers (Defined in PhotoModeWorld.cpp)
// Lock ordering: g_worldLock, g_todRestoreLock, and g_todRepairLock are never
// nested with each other.
// ============================================================================

extern SRWLOCK            g_worldLock;
extern std::atomic<bool>  g_worldHooksInstalled;
extern std::atomic<bool>  g_worldActive;
extern std::atomic<int>   g_worldActiveHookCalls;
extern ru::seh::FaultSite g_entityWalkFault;

void  MarkVemDirtySeh() noexcept;
void  MarkVemDirtySeh(uint8_t* vem) noexcept;
void  PublishFloatCacheData(void* cacheDataPtr, float val) noexcept;
int   CollectComponentsByVtableSeh(
    void* entity,
    uintptr_t expectedVtable,
    void* outComps[kMaxAeroComps],
    int maxComps) noexcept;
inline void* FindComponentByVtableSeh(void* entity, uintptr_t expectedVtable) noexcept {
    void* comp = nullptr;
    return (CollectComponentsByVtableSeh(entity, expectedVtable, &comp, 1) == 1) ? comp : nullptr;
}
inline bool ReadUpdaterSpanUnchecked(
    uintptr_t updaterGlobalAddr,
    void* const*& outBegin,
    ptrdiff_t& outCount,
    ptrdiff_t maxCount = 64) noexcept {
    outBegin = nullptr;
    outCount = 0;
    const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(updaterGlobalAddr);
    if (!ru::seh::IsPlausibleUserPtr(updater)) {
        return false;
    }
    const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
    auto* const begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
    auto* const end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
        end <= begin || (end - begin) > maxCount) {
        return false;
    }
    outBegin = begin;
    outCount = end - begin;
    return true;
}
void* GetLocalPlayerVehicleSeh() noexcept;

// ============================================================================
// Environment State & Helpers (Defined in PhotoModeWorldEnv.cpp)
// ============================================================================

extern std::atomic<bool>      g_todOverrideActive;
extern std::atomic<bool>      g_todSyncGlobalTime;
extern std::atomic<bool>      g_todRestoring;
extern std::atomic<float>     g_todTargetHours;
extern std::atomic<ULONGLONG> g_todRestoreDeadlineMs;
extern SRWLOCK                g_todRestoreLock;
extern TodRestoreSlot         g_todRestoreSlots[kMaxTrackedTodEntities];

extern std::atomic<bool>     g_weatherOverrideActive;
extern std::atomic<uint32_t> g_weatherLiveDirtyMask;
extern std::atomic<float>    g_weatherTargetRain;
extern std::atomic<float>    g_weatherTargetCarWetness;

extern std::atomic<bool> g_loggedWeatherApplyOnce;
extern std::atomic<bool> g_loggedWetVeApplyOnce;
extern std::atomic<bool> g_loggedTodApplyOnce;
extern std::atomic<bool> g_loggedTodSunApplyOnce;

float WrapTodHours(float hours) noexcept;
int   CollectWeatherGlobalEntitiesSeh(uint8_t* outList[16]) noexcept;
bool  ReadTodGlobalTimeOnlySeh(float* outTime) noexcept;
bool  ReadTodHoursSeh(float* outTime) noexcept;
void  WriteTodGlobalTimeOnlySeh(float hours) noexcept;
bool  IsTodEntityAliveInUpdaterSeh(uintptr_t entityAddr) noexcept;
void  ResetAllTodRepairMasks() noexcept;
bool  ReadWeatherSeh(uint8_t* weatherEnt, float* outRain, float* outSnow, float* outWetness) noexcept;
int   WriteAndPumpAllWeatherSeh(float rain, float snow, float wetness, float currentTodHours) noexcept;
void  ReplayWeatherPropNotificationsSeh(uint32_t dirtyMask, float currentTodHours) noexcept;
bool  ApplyCarWetnessToVeStateSeh(
    uint8_t* vem,
    bool overrideActive,
    float targetCarWetness,
    float targetRain,
    float* outVanillaCarWetness,
    CarWetVeDiagStats* outDiag) noexcept;
bool  ReadVanillaVeCarWetnessSeh(float* outVanillaCarWetness) noexcept;
void  BeginTodRestore(float targetHours, bool writeGlobalTime) noexcept;
void  CancelTodRestore() noexcept;

EnvHookInstallResult InstallEnvHooks() noexcept;
bool                 VerifyEnvFloatTrackHelper() noexcept;

// ============================================================================
// Vehicle Staging State & Helpers (Defined in PhotoModeWorldVehicle.cpp)
// ============================================================================

extern std::atomic<bool>      g_showDriverDesired;
extern std::atomic<bool>      g_anyLightOverrideActive;
extern std::atomic<uintptr_t> g_stagedLightCompAddr;
extern std::atomic<int>       g_liveHeadlightsMode;
extern std::atomic<int>       g_liveBrakeLightsMode;
extern std::atomic<int>       g_liveHazardsMode;
extern std::atomic<int>       g_liveSirensMode;
extern std::atomic<bool>      g_loggedDriverHideOnce;

int CollectLocalPlayerDriversSeh(
    void* outDrivers[kMaxHiddenDrivers],
    int* outHasLocalVehicle,
    int* outDriverCompCount) noexcept;
int HideCollectedDriversSeh(
    void* const drivers[kMaxHiddenDrivers],
    int driverCount,
    int hasLocalVehicle,
    int driverCompCount,
    HiddenDriverEntry outEntries[kMaxHiddenDrivers],
    DriverScanStats* outStats,
    int maxToHide) noexcept;
int PruneStaleHiddenDriversSeh(
    HiddenDriverEntry entries[kMaxHiddenDrivers],
    int count,
    void* const liveDrivers[kMaxHiddenDrivers],
    int liveDriverCount) noexcept;
int RestoreAllDriversSeh(
    const HiddenDriverEntry entries[kMaxHiddenDrivers],
    int count,
    int* outLiveDriverCount) noexcept;

bool SnapshotLightsSeh(void* car, LightSnapshot* out) noexcept;
void ApplyLightsToCompSeh(
    uint8_t* lc,
    const LightSnapshot* snap,
    const PhotoModeWorldState* st,
    const PhotoModeWorldState* prevSt,
    bool restoreOnly) noexcept;

bool                          SnapshotAeroSeh(void* car, AeroSnapshot* out) noexcept;
void                          SetStagedAeroOverrides(void* const* comps, int count, bool active) noexcept;
PlayerVehicleAeroCapabilities QueryCarAeroCapabilitiesSeh(void* car) noexcept;
AeroApplyStats                ApplyAeroModeToCar(void* car, int aeroMode) noexcept;
AeroApplyStats                RestoreAeroFromSnapshot(void* car, const AeroSnapshot& snap) noexcept;
bool                          CheckIsCopVehicleSeh(void* car) noexcept;

VehicleHookInstallResult InstallVehicleHooks() noexcept;
bool                     VerifyVehicleSeqHelper() noexcept;
bool                     VerifyVehicleValTrackHelpers() noexcept;

} // namespace ru::photomode::world_detail
