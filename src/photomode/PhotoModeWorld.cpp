// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeWorld.h"
#include "photomode/PhotoModeWorldInternal.h"

#include "core/Logger.h"
#include "core/RuntimeState.h"
#include "display/VehicleRenderFix.h"
#include "frostbite/EngineAddresses.h"
#include "gameplay/SinglePlayerPauseFix.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::photomode::world_detail {
namespace {

// ============================================================================
// Verified Coordinator & Culling Bypass Addresses
// ============================================================================

constexpr uintptr_t kGlobalVemPtr                 = 0x141D3BA10ULL; // VisualEnvironmentManager*
constexpr uintptr_t kTiClientRaceVehicleEntity    = 0x141FA41F0ULL; // classId @ +0x28 (verified via 0x1407BF7E0)
constexpr uintptr_t kVtClientRaceVehicleEntity    = 0x14152E290ULL;
constexpr uintptr_t kAddrVemSetDirty              = 0x1406D2DA0ULL; // leaf: vem+0x2750 = 1
constexpr uintptr_t kAddrCacheDataCallListeners   = ru::frostbite::kAddrCacheDataCallListeners; // (cacheData*, bool firstWrite)

// Player-car culling bypass hooks (active strictly while Photo Mode is active):
// 1. GenericEntityRenderer::bucketEntitiesByType (0x1406A80B0..0x1406A82D8): runs single-threaded
//    immediately after all EntityGrid cull workers finish and before VehicleRenderHandler extracts
//    render state; guarantees localCar + 0x20 survives frustum, max-distance, screen-size, and
//    Software Hi-Z occlusion culling across eligible main/shadow/reflection views (never envmap).
// 2. VehicleRenderHandler::extractRenderState (0x1407B96F5 inside .pdata 0x1407B9063..0x1407B99EA):
//    disables the local-player camera-inside-AABB main-pass visibility cull ([rdi + 0x6C] = al)
//    so tight close-ups, interior shots, and Bumper/Hood camera entries never hide the car chassis.
constexpr uintptr_t kAddrBucketEntitiesByType     = 0x1406A80B0ULL;
constexpr uintptr_t kAddrBucketEntitiesByTypeEnd  = 0x1406A82D8ULL;
constexpr uint8_t   kPrologueBucketEntitiesByType[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83
};
constexpr uintptr_t kAddrVehicleExtractChunkBegin = 0x1407B9063ULL;
constexpr uintptr_t kAddrVehicleExtractChunkEnd   = 0x1407B99EAULL;
constexpr uintptr_t kAddrVehicleExtractMainVisSite = 0x1407B96F5ULL;
constexpr uint8_t   kSigVehicleExtractMainVis[16] = {
    0x88, 0x47, 0x6C,                               // mov byte ptr [rdi + 0x6c], al
    0x48, 0x8B, 0x86, 0x28, 0x06, 0x00, 0x00,       // mov rax, qword ptr [rsi + 0x628]
    0x48, 0x85, 0xC0,                               // test rax, rax
    0x0F, 0x84, 0xA6                                // je 0x1407b97ae (prefix)
};

// Player-car LOD0 lock runs via ru::display::SetVehicleSelectLodPostCallback registered
// against VehicleRenderFix's hook on VehicleRenderHandler::selectLod (0x1407C8860).

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);

ru::NoDestruct<SafetyHookInline> g_bucketEntitiesByTypeHook{};
ru::NoDestruct<SafetyHookMid>    g_vehicleExtractMainVisHook{};

// Protected by g_worldLock:
TodSnapshot         g_todSnap{};
WeatherSnapshot     g_weatherSnap{};
LightSnapshot       g_lightSnap{};
AeroSnapshot        g_aeroSnap{};
PhotoModeWorldState g_lastAppliedState{};
bool                g_hasLastAppliedState = false;
bool                g_todWasOverridden = false;
bool                g_weatherWasOverridden = false;
bool                g_lightsWereOverridden = false;
bool                g_aeroWasOverridden = false;
HiddenDriverEntry   g_hiddenDrivers[kMaxHiddenDrivers]{};
int                 g_hiddenDriverCount = 0;

using FnVemSetDirty            = void(__fastcall*)(void* vem);
using FnCacheDataCallListeners = void(__fastcall*)(void* cacheData, bool firstWrite);

struct EntityGridVisibleEntry {
    uint64_t entityPtr; // SpatialEntity* + 0x20
    uint32_t viewMask;  // bit i = view i in 0..viewCount-1
    uint16_t classId;   // *(uint16_t*)(entity->getType() + 0x28)
    uint16_t pad;
};
static_assert(sizeof(EntityGridVisibleEntry) == 0x10, "Unexpected EntityGridVisibleEntry size");

void EnsurePlayerCarUnculledInViewGroupSeh(void* viewGroupSlot) noexcept {
    if (viewGroupSlot == nullptr) {
        return;
    }
    __try {
        const uintptr_t localCar = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        if (!ru::seh::IsPlausibleUserPtr(localCar)) {
            return;
        }
        if (*reinterpret_cast<const uintptr_t*>(localCar) != kVtClientRaceVehicleEntity) {
            return;
        }

        // Verify the player car is live, renderable, registered in EntityGrid, and has a MeshModel.
        const uint32_t flags18 = *reinterpret_cast<const uint32_t*>(localCar + kOffEntityFlags);
        if ((flags18 & kEntityFlagRenderable) == 0u) {
            return;
        }
        const uint32_t gridHandle = *reinterpret_cast<const uint32_t*>(localCar + 0x20ULL);
        if (gridHandle == 0xFFFFFFFFu) {
            return;
        }
        const uint8_t addedToRenderer = *reinterpret_cast<const uint8_t*>(localCar + 0x2345ULL);
        const uintptr_t baseMeshModel = *reinterpret_cast<const uintptr_t*>(localCar + 0x640ULL);
        if (addedToRenderer == 0u || !ru::seh::IsPlausibleUserPtr(baseMeshModel)) {
            return;
        }

        const uint16_t classId = *reinterpret_cast<const uint16_t*>(kTiClientRaceVehicleEntity + 0x28ULL);
        if (classId == 0u) {
            return;
        }

        const uintptr_t slotAddr = reinterpret_cast<uintptr_t>(viewGroupSlot);
        const uint32_t viewCount = *reinterpret_cast<const uint32_t*>(slotAddr + 0x20CULL);
        if (viewCount == 0u || viewCount > 32u) {
            return;
        }

        // Compute the eligible view mask matching EntityGrid::buildComponentCommand (0x14067F600)
        // and EntityGrid::cullCellBatch (0x14067C410), deliberately excluding Envmap (cullViewType 6)
        // so the player car never renders inside its own paint reflection cubemap.
        const uint32_t flags24 = *reinterpret_cast<const uint32_t*>(localCar + 0x24ULL);
        const bool allowShadow = ((flags18 >> 17) & 1u) != 0u;
        const bool allowPlanar = (((flags18 >> 18) | (flags18 >> 17)) & 1u) != 0u;
        const bool allowSec    = ((flags24 >> 2) & 1u) != 0u;

        uint32_t desiredViewMask = 0u;
        const auto* viewTypes = reinterpret_cast<const int32_t*>(slotAddr + 0x1320ULL);
        for (uint32_t i = 0u; i < viewCount; ++i) {
            const int32_t vt = viewTypes[i];
            const uint32_t bit = 1u << i;
            if (vt == 0) {
                desiredViewMask |= bit;
            } else if (vt == 2) {
                if (allowShadow) {
                    desiredViewMask |= bit;
                }
            } else if (vt == 4) {
                if (allowPlanar) {
                    desiredViewMask |= bit;
                }
            } else if (vt == 7) {
                if (allowSec) {
                    desiredViewMask |= bit;
                }
            }
        }
        if (desiredViewMask == 0u) {
            return;
        }

        auto* outCountPtr = reinterpret_cast<uint32_t*>(slotAddr + 0x1480ULL);
        const uint32_t outCount = *outCountPtr;
        const uint32_t maxCount = *reinterpret_cast<const uint32_t*>(slotAddr + 0x1484ULL);
        const uintptr_t outBufAddr = *reinterpret_cast<const uintptr_t*>(slotAddr + 0x1488ULL);
        if (!ru::seh::IsPlausibleUserPtr(outBufAddr) || maxCount == 0u || maxCount > 262144u || outCount > maxCount) {
            return;
        }

        auto* entries = reinterpret_cast<EntityGridVisibleEntry*>(outBufAddr);
        const uint64_t targetPtr = static_cast<uint64_t>(localCar + 0x20ULL);
        for (uint32_t i = 0u; i < outCount; ++i) {
            if (entries[i].entityPtr == targetPtr) {
                entries[i].viewMask |= desiredViewMask;
                return;
            }
        }

        if (outCount < maxCount) {
            entries[outCount].entityPtr = targetPtr;
            entries[outCount].viewMask  = desiredViewMask;
            entries[outCount].classId   = classId;
            entries[outCount].pad       = 0u;
            *outCountPtr = outCount + 1u;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hooked_BucketEntitiesByType(void* genericEntityRenderer, void* viewGroupSlot) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    if (g_worldActive.load(std::memory_order_acquire)) {
        EnsurePlayerCarUnculledInViewGroupSeh(viewGroupSlot);
    }
    if (*g_bucketEntitiesByTypeHook) {
        g_bucketEntitiesByTypeHook->fastcall<void>(genericEntityRenderer, viewGroupSlot);
    }
}

void OnVehicleExtractMainVisMid(SafetyHookContext& ctx) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    if (g_worldActive.load(std::memory_order_acquire)) {
        // Force [rdi + 0x6C] = 1 while Photo Mode is active so flying inside or tight against
        // the player car's OBB (or entering from Bumper/Hood cam) never hides the car chassis.
        ctx.rax = (ctx.rax & ~0xFFULL) | 1ULL;
    }
}

bool IsLocalPlayerSubPartSnapUnlocked(
    void* vehicleRenderHandler,
    uintptr_t snapAddr,
    uintptr_t targetMesh) noexcept {
    if (vehicleRenderHandler == nullptr) {
        return false;
    }
    const uintptr_t localCar = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
    if (!ru::seh::IsPlausibleUserPtr(localCar) ||
        *reinterpret_cast<const uintptr_t*>(localCar) != kVtClientRaceVehicleEntity) {
        return false;
    }
    const uintptr_t handlerAddr = reinterpret_cast<uintptr_t>(vehicleRenderHandler);
    const uint16_t minTypeId = *reinterpret_cast<const uint16_t*>(handlerAddr + 0xE8ULL);
    const uint16_t maxTypeId = *reinterpret_cast<const uint16_t*>(handlerAddr + 0xEAULL);
    if (minTypeId == 0u || maxTypeId < minTypeId) {
        return false;
    }

    const uintptr_t col = *reinterpret_cast<const uintptr_t*>(localCar + kOffEntityComponentCollection);
    if (!ru::seh::IsPlausibleUserPtr(col)) {
        return false;
    }
    const uint8_t compCount = *reinterpret_cast<const uint8_t*>(col + 0x08ULL);
    if (compCount == 0u) {
        return false;
    }

    const float sx = *reinterpret_cast<const float*>(snapAddr + 0x40ULL);
    const float sy = *reinterpret_cast<const float*>(snapAddr + 0x44ULL);
    const float sz = *reinterpret_cast<const float*>(snapAddr + 0x48ULL);

    const uintptr_t entries = col + 0x10ULL;
    for (uint32_t i = 0u; i < compCount; ++i) {
        const uintptr_t entry = entries + static_cast<size_t>(i) * 0x10ULL;
        const uint16_t typeId = *reinterpret_cast<const uint16_t*>(entry);
        if (typeId < minTypeId || typeId > maxTypeId) {
            continue;
        }
        const uintptr_t comp = *reinterpret_cast<const uintptr_t*>(entry + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(comp)) {
            continue;
        }
        if ((*reinterpret_cast<const uint8_t*>(comp + 0x108ULL) & 2u) == 0u) {
            continue;
        }
        const uintptr_t meshModel = *reinterpret_cast<const uintptr_t*>(comp + 0x38ULL);
        if (!ru::seh::IsPlausibleUserPtr(meshModel)) {
            continue;
        }
        if (*reinterpret_cast<const uintptr_t*>(meshModel + 0x08ULL) != targetMesh) {
            continue;
        }

        // Verify the component's world translation matches the snapshot (within 4 m to handle
        // unpaused high-speed driving while separating identical nearby Cop/Racer vehicles).
        const uintptr_t compCol = *reinterpret_cast<const uintptr_t*>(comp + kOffCompCollectionPtr);
        if (!ru::seh::IsPlausibleUserPtr(compCol)) {
            continue;
        }
        const uint8_t compIdx = *reinterpret_cast<const uint8_t*>(comp + 0x18ULL);
        const uint32_t packed =
            *reinterpret_cast<const uint32_t*>(compCol + 0x14ULL + static_cast<size_t>(compIdx) * 0x10ULL);
        const uint32_t txIdx = (packed >> 18) & 0xFFu;
        const size_t baseSlot = static_cast<size_t>(*reinterpret_cast<const uint8_t*>(compCol + 0x0AULL));
        const size_t xformOff = (txIdx == 0xFFu)
            ? (baseSlot * 4u + 1u)
            : ((baseSlot + static_cast<size_t>(txIdx)) * 4u + 5u);
        const size_t totalVecs = xformOff + static_cast<size_t>(*reinterpret_cast<const uint8_t*>(compCol + 0x09ULL));
        const auto* mat = reinterpret_cast<const float*>(compCol + totalVecs * 0x10ULL);
        const float dx = mat[12] - sx;
        const float dy = mat[13] - sy;
        const float dz = mat[14] - sz;
        if (dx * dx + dy * dy + dz * dz <= 16.0f) {
            return true;
        }
    }
    return false;
}

void ForcePlayerCarLod0Seh(
    void* vehicleRenderHandler,
    const void* snap,
    void* meshDrawArgs,
    const void* passInfo) noexcept {
    if (snap == nullptr || meshDrawArgs == nullptr || passInfo == nullptr) {
        return;
    }
    __try {
        // Restrict LOD0 lock to Main (0), Shadow cascades (1, 2), and Planar Reflection (4);
        // deliberately exclude Envmap (5) and Secondary (6) views.
        const uintptr_t renderView =
            *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(passInfo) + 0x08ULL);
        if (!ru::seh::IsPlausibleUserPtr(renderView)) {
            return;
        }
        const int32_t viewType = *reinterpret_cast<const int32_t*>(renderView + 0x10ULL);
        if (viewType != 0 && viewType != 1 && viewType != 2 && viewType != 4) {
            return;
        }

        const uintptr_t drawAddr = reinterpret_cast<uintptr_t>(meshDrawArgs);
        const uintptr_t mesh = *reinterpret_cast<const uintptr_t*>(drawAddr);
        if (!ru::seh::IsPlausibleUserPtr(mesh)) {
            return;
        }
        const uintptr_t meshRes = *reinterpret_cast<const uintptr_t*>(mesh + 0x20ULL);
        if (!ru::seh::IsPlausibleUserPtr(meshRes)) {
            return;
        }
        const uint16_t lodCount = *reinterpret_cast<const uint16_t*>(meshRes + 0x6CULL);
        if (lodCount == 0u || lodCount > 16u) {
            return;
        }

        // Clamp to mesh->minResidentLod (+0x34), matching Mesh::selectLod (0x1405BCAD0),
        // so we select LOD0 whenever resident without dereferencing evicted streamed LOD buffers.
        uint8_t targetLod = 0u;
        if (lodCount > 1u) {
            const uint8_t minResidentLod = *reinterpret_cast<const uint8_t*>(mesh + 0x34ULL);
            targetLod = (minResidentLod < lodCount)
                ? minResidentLod
                : static_cast<uint8_t>(lodCount - 1u);
        }

        auto* lodPtr = reinterpret_cast<uint8_t*>(drawAddr + 0x3DULL);
        if (*lodPtr <= targetLod) {
            return;
        }

        const uintptr_t snapAddr = reinterpret_cast<uintptr_t>(snap);
        const int32_t renderMode = *reinterpret_cast<const int32_t*>(snapAddr + 0x08ULL);
        bool isLocalCar = false;
        if (renderMode == 0) {
            // VehicleRenderHandler::extractRenderState stamps hasLocalPlayer() at snap + 0x1A9.
            isLocalCar = (*reinterpret_cast<const uint8_t*>(snapAddr + 0x1A9ULL) != 0u);
        } else if (renderMode == 4 || renderMode == 5) {
            isLocalCar = IsLocalPlayerSubPartSnapUnlocked(vehicleRenderHandler, snapAddr, mesh);
        }

        if (isLocalCar) {
            *lodPtr = targetLod;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void OnVehicleSelectLodPost(
    void* vehicleRenderHandler,
    const void* snap,
    void* meshDrawArgs,
    const void* passInfo) noexcept {
    if (!g_worldActive.load(std::memory_order_acquire)) {
        return;
    }
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    ForcePlayerCarLod0Seh(vehicleRenderHandler, snap, meshDrawArgs, passInfo);
}

} // namespace

// ============================================================================
// Shared Coordinator State & Helpers
// ============================================================================

SRWLOCK g_worldLock = SRWLOCK_INIT;
std::atomic<bool> g_worldHooksInstalled{false};
std::atomic<bool> g_worldActive{false};
std::atomic<int>  g_worldActiveHookCalls{0};
ru::seh::FaultSite g_entityWalkFault{"PhotoModeWorld::EntityWalk"};

void MarkVemDirtySeh() noexcept {
    __try {
        const uintptr_t vem = *reinterpret_cast<const uintptr_t*>(kGlobalVemPtr);
        if (ru::seh::IsPlausibleUserPtr(vem)) {
            auto setDirty = reinterpret_cast<FnVemSetDirty>(kAddrVemSetDirty);
            setDirty(reinterpret_cast<void*>(vem));
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

void PublishFloatCacheData(void* cacheDataPtr, float val) noexcept {
    auto* cachePtr = static_cast<uintptr_t*>(cacheDataPtr);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cachePtr))) {
        return;
    }
    const uintptr_t raw = *cachePtr;
    const uintptr_t valAddr = raw & ~3ULL;
    if (!ru::seh::IsPlausibleUserPtr(valAddr)) {
        return;
    }
    *cachePtr = raw | 3ULL;
    *reinterpret_cast<float*>(valAddr) = val;
    const bool firstWrite = ((~raw) & 1ULL) != 0;
    auto callListeners = reinterpret_cast<FnCacheDataCallListeners>(kAddrCacheDataCallListeners);
    callListeners(cachePtr, firstWrite);
}

void* FindComponentByVtableSeh(void* entity, uintptr_t expectedVtable) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entity))) {
        return nullptr;
    }
    __try {
        auto* col = *reinterpret_cast<uint8_t* const*>(
            static_cast<const uint8_t*>(entity) + kOffEntityComponentCollection);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(col))) {
            return nullptr;
        }
        const uint8_t count = col[0x08];
        for (uint8_t i = 0; i < count; ++i) {
            const uint8_t* entry = col + 0x10 + static_cast<size_t>(i) * 0x10;
            void* comp = *reinterpret_cast<void* const*>(entry + 0x08);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(comp))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(comp) == expectedVtable) {
                return comp;
            }
        }
        return nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

void* GetLocalPlayerVehicleSeh() noexcept {
    __try {
        const uintptr_t car = *reinterpret_cast<const uintptr_t*>(kGlobalLocalPlayerVehiclePtr);
        return ru::seh::IsPlausibleUserPtr(car) ? reinterpret_cast<void*>(car) : nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

} // namespace ru::photomode::world_detail

namespace ru::photomode {
using namespace world_detail;

// ============================================================================
// Public Helpers & Lifecycle API
// ============================================================================

const char* GetLightModeLabel(int mode) noexcept {
    switch (mode) {
        case 1:  return "On";
        case 2:  return "Off";
        default: return "Auto";
    }
}

const char* GetAeroModeLabel(int mode) noexcept {
    switch (mode) {
        case 1:  return "Retracted";
        case 2:  return "Deployed";
        case 3:  return "Airbrake Full";
        default: return "Auto";
    }
}

bool TryReadCurrentTimeOfDayHours(float& outHours) noexcept {
    if (g_todRestoring.load(std::memory_order_acquire)) {
        if (!g_todSyncGlobalTime.load(std::memory_order_acquire) && ReadTodGlobalTimeOnlySeh(&outHours)) {
            return true;
        }
        outHours = WrapTodHours(g_todTargetHours.load(std::memory_order_acquire));
        return true;
    }
    return ReadTodHoursSeh(&outHours);
}

bool TryReadCurrentWeather(float& outRain, float& outSnow, float& outCarWetness) noexcept {
    uint8_t* list[16]{};
    const bool hasEntity = (CollectWeatherGlobalEntitiesSeh(list) > 0) &&
                           ReadWeatherSeh(list[0], &outRain, &outSnow, &outCarWetness);
    if (!hasEntity) {
        outRain = 0.0f;
        outSnow = 0.0f;
        outCarWetness = 0.0f;
    }
    // In vanilla NFS Rivals, WeatherGlobalEntity::m_wetness (+0x48) is often 0.0 even on wet
    // Forest/Mountain regions where VisualEnvironment ShaderParams ("WetCarAmount") is 1.0.
    const float liveVeWet = g_lastVanillaVeCarWetness.load(std::memory_order_acquire);
    if (std::isfinite(liveVeWet) && liveVeWet > outCarWetness) {
        outCarWetness = (std::clamp)(liveVeWet, 0.0f, 1.0f);
    }
    return hasEntity || (liveVeWet > 0.0f);
}

bool IsPlayerVehicleCop() noexcept {
    void* car = GetLocalPlayerVehicleSeh();
    return car != nullptr && CheckIsCopVehicleSeh(car);
}

PlayerVehicleAeroCapabilities QueryPlayerVehicleAeroCapabilities() noexcept {
    void* car = GetLocalPlayerVehicleSeh();
    return QueryCarAeroCapabilitiesSeh(car);
}

void InstallPhotoModeWorld() noexcept {
    if (g_worldHooksInstalled.load(std::memory_order_acquire)) {
        return;
    }

    ru::display::SetVehicleSelectLodPostCallback(&OnVehicleSelectLodPost);

    const EnvHookInstallResult envHooks = InstallEnvHooks();
    const VehicleHookInstallResult vehHooks = InstallVehicleHooks();

    bool okBucketCull = false;
    if (VerifyFunctionPdataAndPrologue(
            kAddrBucketEntitiesByType, kAddrBucketEntitiesByTypeEnd,
            kPrologueBucketEntitiesByType, "GenericEntityRenderer::bucketEntitiesByType")) {
        okBucketCull = ru::hooks::InstallInlineHook(
            g_bucketEntitiesByTypeHook, kAddrBucketEntitiesByType,
            reinterpret_cast<void*>(&Hooked_BucketEntitiesByType),
            "GenericEntityRenderer::bucketEntitiesByType");
    }

    bool okVehMainVis = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrVehicleExtractMainVisSite,
            kAddrVehicleExtractChunkBegin,
            kAddrVehicleExtractChunkEnd,
            "VehicleRenderHandler::extractRenderState(MainVis)",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrVehicleExtractMainVisSite,
            kSigVehicleExtractMainVis,
            sizeof(kSigVehicleExtractMainVis),
            "VehicleRenderHandler::extractRenderState(MainVis)")) {
        okVehMainVis = ru::hooks::InstallMidHook(
            g_vehicleExtractMainVisHook,
            kAddrVehicleExtractMainVisSite,
            &OnVehicleExtractMainVisMid,
            "VehicleRenderHandler::extractRenderState(MainVis)");
    }

    const bool okSeq = VerifyVehicleSeqHelper();
    const bool okFloatTrack = VerifyEnvFloatTrackHelper();
    const bool okValTrack = VerifyVehicleValTrackHelpers();

    g_worldHooksInstalled.store(true, std::memory_order_release);
    ru::log::Debug(
        "PhotoModeWorld: installed hooks (todUpd=%d todBlend=%d weather=%d driver=%d light=%d carCull=%d/%d carLodCb=1 seq=%d floatTrack=%d valTrack=%d).",
        envHooks.okTodUpd ? 1 : 0, envHooks.okTodBlend ? 1 : 0, envHooks.okWeather ? 1 : 0,
        vehHooks.okDriver ? 1 : 0, vehHooks.okLight ? 1 : 0,
        okBucketCull ? 1 : 0, okVehMainVis ? 1 : 0,
        okSeq ? 1 : 0, okFloatTrack ? 1 : 0, okValTrack ? 1 : 0);
}

void NotifyVehicleShRenderFrame() noexcept {
    ru::display::NotifyVehicleShRenderFrame();
}

void OnVemUpdateStatesPostHook(void* vem) noexcept {
    if (!g_worldHooksInstalled.load(std::memory_order_acquire) || vem == nullptr) {
        return;
    }
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    const bool overrideActive =
        g_worldActive.load(std::memory_order_acquire) &&
        g_weatherOverrideActive.load(std::memory_order_acquire);

    float vanillaCarWet = 0.0f;
    CarWetVeDiagStats diag{};

    const bool applied = ApplyCarWetnessToVeStateSeh(
        static_cast<uint8_t*>(vem),
        overrideActive,
        g_weatherTargetCarWetness.load(std::memory_order_acquire),
        g_weatherTargetRain.load(std::memory_order_acquire),
        &vanillaCarWet,
        &diag);

    if (!overrideActive) {
        g_lastVanillaVeCarWetness.store(vanillaCarWet, std::memory_order_release);
    } else if (applied) {
        if (!g_loggedWetVeApplyOnce.exchange(true, std::memory_order_acq_rel)) {
            ru::log::Debug(
                "PhotoModeWorld: Live GPU Car Wetness active (VEM ShaderParams %u->%u [upserted=%u: WetCarAmount/rainIntensity], carWet=%.2f, rainInt=%.2f).",
                diag.shaderParamCountBefore,
                diag.shaderParamCountAfter,
                diag.upsertedCount,
                static_cast<double>(diag.carWetness),
                static_cast<double>(diag.rainIntensity));
        }
    }
}

void OnPhotoModeEnterWorld() noexcept {
    // If a previous exit's ToD bundle restore is still finishing within deadline on a live entity,
    // preserve its original pre-Photo-Mode hour.
    const ULONGLONG prevDeadline = g_todRestoreDeadlineMs.load(std::memory_order_acquire);
    const bool withinDeadline = (prevDeadline == 0ULL) || (GetTickCount64() < prevDeadline);
    bool wasRestoringTod = false;
    if (g_todRestoring.exchange(false, std::memory_order_acq_rel) && withinDeadline) {
        uintptr_t trackedAddrs[kMaxTrackedTodEntities]{};
        int trackedCount = 0;
        AcquireSRWLockShared(&g_todRestoreLock);
        for (const auto& sl : g_todRestoreSlots) {
            if (sl.active && sl.entityAddr != 0ULL) {
                trackedAddrs[trackedCount++] = sl.entityAddr;
            }
        }
        ReleaseSRWLockShared(&g_todRestoreLock);
        for (int i = 0; i < trackedCount; ++i) {
            if (IsTodEntityAliveInUpdaterSeh(trackedAddrs[i])) {
                wasRestoringTod = true;
                break;
            }
        }
    }
    const bool prevSyncGlobal = g_todSyncGlobalTime.load(std::memory_order_acquire);
    const float restoreTodHour = g_todTargetHours.load(std::memory_order_acquire);
    CancelTodRestore();
    ResetAllTodRepairMasks();

    float liveTodHours = 12.0f;
    bool hasTod = false;
    if (wasRestoringTod) {
        if ((!prevSyncGlobal || !ru::gameplay::IsPhotoModePauseEligible()) &&
            ReadTodGlobalTimeOnlySeh(&liveTodHours)) {
            hasTod = true;
        } else {
            liveTodHours = WrapTodHours(restoreTodHour);
            hasTod = true;
        }
    } else {
        hasTod = ReadTodHoursSeh(&liveTodHours);
    }

    uint8_t* weatherList[16]{};
    const int weatherCount = CollectWeatherGlobalEntitiesSeh(weatherList);
    void* car = GetLocalPlayerVehicleSeh();

    AcquireSRWLockExclusive(&g_worldLock);
    g_todSnap = TodSnapshot{};
    if (hasTod) {
        g_todSnap.valid       = true;
        g_todSnap.currentTime = liveTodHours;
    }

    g_weatherSnap = WeatherSnapshot{};
    if (weatherCount > 0 &&
        ReadWeatherSeh(weatherList[0], &g_weatherSnap.rain, &g_weatherSnap.snow, &g_weatherSnap.wetness)) {
        g_weatherSnap.valid = true;
    }

    g_lightSnap = LightSnapshot{};
    if (car != nullptr) {
        SnapshotLightsSeh(car, &g_lightSnap);
    }

    g_aeroSnap = AeroSnapshot{};
    if (car != nullptr) {
        SnapshotAeroSeh(car, &g_aeroSnap);
    }

    g_hasLastAppliedState   = false;
    g_todWasOverridden      = wasRestoringTod;
    g_weatherWasOverridden  = false;
    g_lightsWereOverridden  = false;
    g_aeroWasOverridden     = false;
    g_hiddenDriverCount     = 0;
    ReleaseSRWLockExclusive(&g_worldLock);

    g_todOverrideActive.store(false, std::memory_order_release);
    g_todSyncGlobalTime.store(false, std::memory_order_release);
    g_weatherOverrideActive.store(false, std::memory_order_release);
    g_weatherLiveDirtyMask.store(0u, std::memory_order_release);
    g_showDriverDesired.store(true, std::memory_order_release);
    g_liveHeadlightsMode.store(0, std::memory_order_release);
    g_liveBrakeLightsMode.store(0, std::memory_order_release);
    g_liveHazardsMode.store(0, std::memory_order_release);
    g_liveSirensMode.store(0, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_stagedLightCompAddr.store(g_lightSnap.valid ? g_lightSnap.lightCompAddr : 0ULL, std::memory_order_release);
    SetStagedAeroOverrides(nullptr, 0, false);
    g_loggedDriverHideOnce.store(false, std::memory_order_release);
    g_loggedWeatherApplyOnce.store(false, std::memory_order_release);
    g_loggedWetVeApplyOnce.store(false, std::memory_order_release);
    g_loggedTodApplyOnce.store(false, std::memory_order_release);
    g_loggedTodSunApplyOnce.store(false, std::memory_order_release);
    g_worldActive.store(true, std::memory_order_release);
}

void OnPhotoModeExitWorld() noexcept {
    g_worldActive.store(false, std::memory_order_release);
    g_showDriverDesired.store(true, std::memory_order_release);
    g_anyLightOverrideActive.store(false, std::memory_order_release);
    g_liveHeadlightsMode.store(0, std::memory_order_release);
    g_liveBrakeLightsMode.store(0, std::memory_order_release);
    g_liveHazardsMode.store(0, std::memory_order_release);
    g_liveSirensMode.store(0, std::memory_order_release);
    g_stagedLightCompAddr.store(0ULL, std::memory_order_release);
    g_weatherOverrideActive.store(false, std::memory_order_release);

    TodSnapshot     todCopy{};
    WeatherSnapshot weatherCopy{};
    LightSnapshot   lightCopy{};
    AeroSnapshot      aeroCopy{};
    HiddenDriverEntry hiddenCopy[kMaxHiddenDrivers]{};
    int               hiddenCount = 0;
    bool              todWasOverridden = false;
    bool              weatherWasOverridden = false;
    bool              restoreLights = false;
    bool              restoreAero = false;

    const bool todRestoreInFlight = g_todRestoring.load(std::memory_order_acquire);
    const uint32_t dirtyWeatherMask = g_weatherLiveDirtyMask.exchange(0u, std::memory_order_acq_rel);

    AcquireSRWLockExclusive(&g_worldLock);
    todCopy            = g_todSnap;
    weatherCopy        = g_weatherSnap;
    lightCopy          = g_lightSnap;
    aeroCopy           = g_aeroSnap;
    todWasOverridden   = (g_todWasOverridden || todRestoreInFlight);
    weatherWasOverridden = g_weatherWasOverridden;
    restoreLights      = g_lightsWereOverridden && g_lightSnap.valid;
    restoreAero        = g_aeroWasOverridden && g_aeroSnap.valid;
    hiddenCount        = g_hiddenDriverCount;
    if (hiddenCount > 0) {
        std::memcpy(hiddenCopy, g_hiddenDrivers, static_cast<size_t>(hiddenCount) * sizeof(HiddenDriverEntry));
    }

    g_todSnap.valid         = false;
    g_weatherSnap.valid     = false;
    g_lightSnap.valid       = false;
    g_aeroSnap.valid        = false;
    g_hasLastAppliedState   = false;
    g_todWasOverridden      = false;
    g_weatherWasOverridden  = false;
    g_lightsWereOverridden  = false;
    g_aeroWasOverridden     = false;
    g_hiddenDriverCount     = 0;
    ReleaseSRWLockExclusive(&g_worldLock);

    // 1. Always restore all hidden local drivers on exit.
    if (hiddenCount > 0) {
        int liveDriverCount = 0;
        const int restored = RestoreAllDriversSeh(hiddenCopy, hiddenCount, &liveDriverCount);
        ru::log::Debug("PhotoModeWorld: Local driver restored on exit (restored=%d/%d, liveDrivers=%d).",
                      restored, hiddenCount, liveDriverCount);
    }

    // 2. Restore Active Aero override & snapshotted wing/tracker/sequence state immediately.
    void* car = GetLocalPlayerVehicleSeh();
    SetStagedAeroOverrides(nullptr, 0, false);
    if (restoreAero && car != nullptr) {
        const AeroApplyStats aeroStats = RestoreAeroFromSnapshot(car, aeroCopy);
        ru::log::Debug(
            "PhotoModeWorld: Active Aero -> Auto on exit (comps=%d, trackers=%d, seqs=%d, updated=%d).",
            aeroStats.compsFound,
            aeroStats.trackersUpdated,
            aeroStats.seqsUpdated,
            aeroStats.compsUpdated);
    }

    // 3. Restore Vehicle Lights & Sirens.
    if (restoreLights && car != nullptr) {
        void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
        if (lightComp != nullptr && reinterpret_cast<uintptr_t>(lightComp) == lightCopy.lightCompAddr) {
            ApplyLightsToCompSeh(static_cast<uint8_t*>(lightComp), &lightCopy, nullptr, nullptr, true);
        }
    }

    const bool isSoloSp = ru::gameplay::IsPhotoModePauseEligible();

    // 4. Restore Weather & Car Wetness (WeatherGlobalEntity + VEM Car Wetness ShaderParams).
    //    In Live MP, never overwrite WeatherGlobalEntity with stale entry snapshots unless Photo Mode
    //    overrode weather, and replay any live host/schematic updates received while overridden.
    bool dirtyVem = false;
    float liveGlobalHour = 12.0f;
    const bool hasLiveGlobalHour = !isSoloSp && ReadTodGlobalTimeOnlySeh(&liveGlobalHour);
    const float weatherRestoreHour = hasLiveGlobalHour
                                         ? liveGlobalHour
                                         : (todCopy.valid ? todCopy.currentTime : 12.0f);
    if (isSoloSp) {
        if (weatherWasOverridden && weatherCopy.valid) {
            (void)WriteAndPumpAllWeatherSeh(
                weatherCopy.rain, weatherCopy.snow, weatherCopy.wetness, weatherRestoreHour);
            dirtyVem = true;
        } else if (g_loggedWetVeApplyOnce.load(std::memory_order_acquire)) {
            dirtyVem = true;
        }
    } else {
        if (weatherWasOverridden) {
            if (weatherCopy.valid) {
                (void)WriteAndPumpAllWeatherSeh(
                    weatherCopy.rain, weatherCopy.snow, weatherCopy.wetness, weatherRestoreHour);
            }
            if (dirtyWeatherMask != 0u) {
                ReplayWeatherPropNotificationsSeh(dirtyWeatherMask, weatherRestoreHour);
            }
            dirtyVem = true;
        } else if (g_loggedWetVeApplyOnce.load(std::memory_order_acquire)) {
            dirtyVem = true;
        }
    }

    // 5. Restore Time of Day cleanly via our zero-flicker keyframe controller.
    //    - Solo SP: write back snapshotted entry-time global hour & restore pre-entry keyframe bundles.
    //    - Live MP: never overwrite ClientTimeOfDayGlobalTimeEntity with stale entry time; if ToD was
    //      overridden, transition bundles cleanly back to the host's live advancing global hour.
    if (isSoloSp) {
        if (todWasOverridden && todCopy.valid) {
            BeginTodRestore(todCopy.currentTime, /*writeGlobalTime=*/true);
            dirtyVem = true;
        } else {
            g_todOverrideActive.store(false, std::memory_order_release);
            g_todSyncGlobalTime.store(false, std::memory_order_release);
            CancelTodRestore();
        }
    } else if (todWasOverridden && hasLiveGlobalHour) {
        BeginTodRestore(liveGlobalHour, /*writeGlobalTime=*/false);
        dirtyVem = true;
    } else {
        g_todOverrideActive.store(false, std::memory_order_release);
        g_todSyncGlobalTime.store(false, std::memory_order_release);
        CancelTodRestore();
    }

    if (dirtyVem) {
        MarkVemDirtySeh();
    }
}

void ApplyPhotoModeWorld(const PhotoModeWorldState& state) noexcept {
    if (!g_worldActive.load(std::memory_order_acquire)) {
        return;
    }

    PhotoModeWorldState prev{};
    bool hasPrev = false;
    TodSnapshot     todSnap{};
    WeatherSnapshot weatherSnap{};
    LightSnapshot   lightSnap{};
    AeroSnapshot    aeroSnap{};
    bool            weatherWasOverridden = false;
    bool            lightsWereOverridden = false;
    bool            aeroWasOverridden    = false;

    AcquireSRWLockShared(&g_worldLock);
    prev                 = g_lastAppliedState;
    hasPrev              = g_hasLastAppliedState;
    todSnap              = g_todSnap;
    weatherSnap          = g_weatherSnap;
    lightSnap            = g_lightSnap;
    aeroSnap             = g_aeroSnap;
    weatherWasOverridden = g_weatherWasOverridden;
    lightsWereOverridden = g_lightsWereOverridden;
    aeroWasOverridden    = g_aeroWasOverridden;
    ReleaseSRWLockShared(&g_worldLock);

    const bool isSoloSp = ru::gameplay::IsPhotoModePauseEligible();
    bool needVemDirty = false;

    // ------------------------------------------------------------------------
    // 1. Time of Day (0..24h) - Driven cleanly by Hooked_TodEntity_Update
    // ------------------------------------------------------------------------
    const float clampedTod = WrapTodHours(state.todHours);
    if (state.overrideTod) {
        g_todSyncGlobalTime.store(isSoloSp, std::memory_order_release);
    }
    const bool todChanged = !hasPrev ||
                            (state.overrideTod != prev.overrideTod) ||
                            (state.overrideTod && std::fabs(clampedTod - prev.todHours) > 1e-3f);
    if (todChanged) {
        if (state.overrideTod) {
            g_todTargetHours.store(clampedTod, std::memory_order_release);
            CancelTodRestore();
            g_todSyncGlobalTime.store(isSoloSp, std::memory_order_release);
            g_todOverrideActive.store(true, std::memory_order_release);
            if (isSoloSp) {
                WriteTodGlobalTimeOnlySeh(clampedTod);
            }
            AcquireSRWLockExclusive(&g_worldLock);
            g_todWasOverridden = true;
            ReleaseSRWLockExclusive(&g_worldLock);
            needVemDirty = true;
            if (!g_loggedTodApplyOnce.exchange(true, std::memory_order_acq_rel)) {
                ru::log::Debug("PhotoModeWorld: ToD override active (target=%.2fh, orig=%.2fh, soloSp=%d).",
                              static_cast<double>(clampedTod),
                              static_cast<double>(todSnap.valid ? todSnap.currentTime : -1.0f),
                              isSoloSp ? 1 : 0);
            }
        } else if (g_todOverrideActive.load(std::memory_order_acquire)) {
            float restoreHour = todSnap.valid ? todSnap.currentTime : 12.0f;
            bool canRestore = todSnap.valid;
            if (!isSoloSp) {
                float liveGlobalHour = restoreHour;
                if (ReadTodGlobalTimeOnlySeh(&liveGlobalHour)) {
                    restoreHour = liveGlobalHour;
                    canRestore = true;
                } else {
                    canRestore = false;
                }
            }
            if (canRestore) {
                BeginTodRestore(restoreHour, /*writeGlobalTime=*/isSoloSp);
                needVemDirty = true;
            } else {
                g_todOverrideActive.store(false, std::memory_order_release);
                g_todSyncGlobalTime.store(false, std::memory_order_release);
                CancelTodRestore();
            }
            AcquireSRWLockExclusive(&g_worldLock);
            g_todWasOverridden = false;
            ReleaseSRWLockExclusive(&g_worldLock);
        }
    }

    // ------------------------------------------------------------------------
    // 2. Weather & Car Wetness (Rain / Snow / Car Wetness)
    // ------------------------------------------------------------------------
    const float cRain = (std::clamp)(state.rain,       0.0f, 1.0f);
    const float cSnow = (std::clamp)(state.snow,       0.0f, 1.0f);
    const float cWet  = (std::clamp)(state.carWetness, 0.0f, 1.0f);
    const bool weatherChanged = !hasPrev ||
                                (state.overrideWeather != prev.overrideWeather) ||
                                (state.overrideWeather &&
                                 (std::fabs(cRain - prev.rain) > 1e-3f ||
                                  std::fabs(cSnow - prev.snow) > 1e-3f ||
                                  std::fabs(cWet  - prev.carWetness) > 1e-3f));
    if (weatherChanged) {
        float activeTod = state.overrideTod ? clampedTod : (todSnap.valid ? todSnap.currentTime : 12.0f);
        if (!state.overrideTod && !isSoloSp) {
            float liveGlobalHour = activeTod;
            if (ReadTodGlobalTimeOnlySeh(&liveGlobalHour)) {
                activeTod = liveGlobalHour;
            }
        }
        if (state.overrideWeather) {
            if (!weatherSnap.valid) {
                uint8_t* weatherList[16]{};
                if (CollectWeatherGlobalEntitiesSeh(weatherList) > 0 &&
                    ReadWeatherSeh(weatherList[0], &weatherSnap.rain, &weatherSnap.snow, &weatherSnap.wetness)) {
                    weatherSnap.valid = true;
                    AcquireSRWLockExclusive(&g_worldLock);
                    if (!g_weatherSnap.valid) {
                        g_weatherSnap = weatherSnap;
                    }
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            g_weatherTargetRain.store(cRain, std::memory_order_release);
            g_weatherTargetCarWetness.store(cWet, std::memory_order_release);
            g_weatherOverrideActive.store(true, std::memory_order_release);
            const int updated = WriteAndPumpAllWeatherSeh(cRain, cSnow, cWet, activeTod);
            AcquireSRWLockExclusive(&g_worldLock);
            g_weatherWasOverridden = true;
            ReleaseSRWLockExclusive(&g_worldLock);
            needVemDirty = true;
            if (!g_loggedWeatherApplyOnce.exchange(true, std::memory_order_acq_rel)) {
                ru::log::Debug("PhotoModeWorld: Weather override applied (entities=%d, rain=%.2f, snow=%.2f, carWet=%.2f; VEM Car Wetness ShaderParams hooked).",
                              updated, static_cast<double>(cRain),
                              static_cast<double>(cSnow), static_cast<double>(cWet));
            }
        } else {
            g_weatherOverrideActive.store(false, std::memory_order_release);
            g_loggedWetVeApplyOnce.store(false, std::memory_order_release);
            const uint32_t dirtyWeatherMask = g_weatherLiveDirtyMask.exchange(0u, std::memory_order_acq_rel);
            if (weatherWasOverridden) {
                if (weatherSnap.valid) {
                    (void)WriteAndPumpAllWeatherSeh(weatherSnap.rain, weatherSnap.snow, weatherSnap.wetness, activeTod);
                }
                if (!isSoloSp && dirtyWeatherMask != 0u) {
                    ReplayWeatherPropNotificationsSeh(dirtyWeatherMask, activeTod);
                }
                AcquireSRWLockExclusive(&g_worldLock);
                g_weatherWasOverridden = false;
                ReleaseSRWLockExclusive(&g_worldLock);
                needVemDirty = true;
            }
        }
    }

    if (needVemDirty) {
        MarkVemDirtySeh();
    }

    // ------------------------------------------------------------------------
    // 3. Drivers Toggle (Local Player Car Only in SP + MP, Preserves Exact Pose)
    // ------------------------------------------------------------------------
    const bool driverToggleChanged = !hasPrev || (state.showDriver != prev.showDriver);
    g_showDriverDesired.store(state.showDriver, std::memory_order_release);
    if (!state.showDriver) {
        void* liveDrivers[kMaxHiddenDrivers]{};
        const int liveDriverCount = CollectLocalPlayerDriversSeh(
            liveDrivers, nullptr, nullptr);

        AcquireSRWLockExclusive(&g_worldLock);
        g_hiddenDriverCount = PruneStaleHiddenDriversSeh(
            g_hiddenDrivers, g_hiddenDriverCount, liveDrivers, liveDriverCount);
        const int remainingCap = kMaxHiddenDrivers - g_hiddenDriverCount;
        ReleaseSRWLockExclusive(&g_worldLock);

        HiddenDriverEntry newlyHidden[kMaxHiddenDrivers]{};
        DriverScanStats stats{};
        const int newlyCount = HideLocalDriversSeh(newlyHidden, &stats, remainingCap);
        int totalHiddenCount = 0;
        if (newlyCount > 0) {
            AcquireSRWLockExclusive(&g_worldLock);
            for (int i = 0; i < newlyCount; ++i) {
                bool merged = false;
                for (int j = 0; j < g_hiddenDriverCount; ++j) {
                    if (g_hiddenDrivers[j].driverEntity == newlyHidden[i].driverEntity) {
                        g_hiddenDrivers[j].entityVtable       = newlyHidden[i].entityVtable;
                        g_hiddenDrivers[j].setStatModelHidden |= newlyHidden[i].setStatModelHidden;
                        g_hiddenDrivers[j].clearedRenderable  |= newlyHidden[i].clearedRenderable;
                        merged = true;
                        break;
                    }
                }
                if (!merged && g_hiddenDriverCount < kMaxHiddenDrivers) {
                    g_hiddenDrivers[g_hiddenDriverCount++] = newlyHidden[i];
                }
            }
            totalHiddenCount = g_hiddenDriverCount;
            ReleaseSRWLockExclusive(&g_worldLock);
        } else {
            AcquireSRWLockShared(&g_worldLock);
            totalHiddenCount = g_hiddenDriverCount;
            ReleaseSRWLockShared(&g_worldLock);
        }
        if (driverToggleChanged || (!g_loggedDriverHideOnce.load(std::memory_order_acquire) && newlyCount > 0)) {
            g_loggedDriverHideOnce.store(true, std::memory_order_release);
            ru::log::Debug(
                "PhotoModeWorld: Local driver hidden (hasLocalCar=%d, driverComps=%d, driverEntities=%d, newlyHidden=%d, totalHidden=%d, firstVt=0x%llX, visFlags=0x%02X->0x%02X, entFlags=0x%08X->0x%08X).",
                stats.hasLocalVehicle,
                stats.driverCompCount,
                stats.driverEntityCount,
                newlyCount,
                totalHiddenCount,
                static_cast<unsigned long long>(stats.firstDriverVt),
                static_cast<unsigned>(stats.firstVisFlagsBefore),
                static_cast<unsigned>(stats.firstVisFlagsAfter),
                stats.firstEntFlagsBefore,
                stats.firstEntFlagsAfter);
        }
    } else {
        HiddenDriverEntry toRestore[kMaxHiddenDrivers]{};
        int restoreCount = 0;
        AcquireSRWLockExclusive(&g_worldLock);
        restoreCount = g_hiddenDriverCount;
        if (restoreCount > 0) {
            std::memcpy(toRestore, g_hiddenDrivers, static_cast<size_t>(restoreCount) * sizeof(HiddenDriverEntry));
            g_hiddenDriverCount = 0;
        }
        ReleaseSRWLockExclusive(&g_worldLock);
        if (restoreCount > 0) {
            int liveDriverCount = 0;
            const int restored = RestoreAllDriversSeh(toRestore, restoreCount, &liveDriverCount);
            ru::log::Debug(
                "PhotoModeWorld: Local driver shown (restored=%d/%d, liveDrivers=%d).",
                restored,
                restoreCount,
                liveDriverCount);
        } else if (driverToggleChanged && hasPrev) {
            ru::log::Debug("PhotoModeWorld: Local driver shown (no hidden drivers tracked).");
        }
        if (driverToggleChanged) {
            g_loggedDriverHideOnce.store(false, std::memory_order_release);
        }
    }

    void* car = GetLocalPlayerVehicleSeh();

    // ------------------------------------------------------------------------
    // 4. Vehicle Lights & Sirens
    // ------------------------------------------------------------------------
    const bool anyLightOverride = (state.headlightsMode != 0) ||
                                  (state.brakeLightsMode != 0) ||
                                  (state.hazardsMode != 0) ||
                                  (state.sirensMode != 0);
    g_liveHeadlightsMode.store(state.headlightsMode, std::memory_order_release);
    g_liveBrakeLightsMode.store(state.brakeLightsMode, std::memory_order_release);
    g_liveHazardsMode.store(state.hazardsMode, std::memory_order_release);
    g_liveSirensMode.store(state.sirensMode, std::memory_order_release);
    g_anyLightOverrideActive.store(anyLightOverride, std::memory_order_release);

    const bool lightsChanged = !hasPrev ||
                               (state.headlightsMode  != prev.headlightsMode) ||
                               (state.brakeLightsMode != prev.brakeLightsMode) ||
                               (state.hazardsMode     != prev.hazardsMode) ||
                               (state.sirensMode      != prev.sirensMode);
    if (lightsChanged && car != nullptr) {
        void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
        if (lightComp != nullptr) {
            if ((!lightsWereOverridden && anyLightOverride) ||
                !lightSnap.valid ||
                lightSnap.lightCompAddr != reinterpret_cast<uintptr_t>(lightComp)) {
                if (SnapshotLightsSeh(car, &lightSnap)) {
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightSnap = lightSnap;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            g_stagedLightCompAddr.store(reinterpret_cast<uintptr_t>(lightComp), std::memory_order_release);
            if (lightSnap.valid) {
                if (anyLightOverride) {
                    ApplyLightsToCompSeh(
                        static_cast<uint8_t*>(lightComp),
                        &lightSnap,
                        &state,
                        hasPrev ? &prev : nullptr,
                        false);
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightsWereOverridden = true;
                    ReleaseSRWLockExclusive(&g_worldLock);
                } else if (lightsWereOverridden) {
                    ApplyLightsToCompSeh(static_cast<uint8_t*>(lightComp), &lightSnap, nullptr, nullptr, true);
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_lightsWereOverridden = false;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // 5. Active Aero / Spoiler Staging (Pause-Safe Multi-Component + SequenceEntity Pump)
    // ------------------------------------------------------------------------
    const bool aeroChanged = !hasPrev || (state.aeroMode != prev.aeroMode);
    if (aeroChanged && car != nullptr) {
        if (state.aeroMode == 0) {
            if (aeroWasOverridden) {
                const AeroApplyStats stats = RestoreAeroFromSnapshot(car, aeroSnap);
                AcquireSRWLockExclusive(&g_worldLock);
                g_aeroWasOverridden = false;
                ReleaseSRWLockExclusive(&g_worldLock);
                ru::log::Debug(
                    "PhotoModeWorld: Active Aero -> Auto (comps=%d, trackers=%d, seqs=%d, updated=%d).",
                    stats.compsFound,
                    stats.trackersUpdated,
                    stats.seqsUpdated,
                    stats.compsUpdated);
            }
        } else {
            const uintptr_t carAddr = reinterpret_cast<uintptr_t>(car);
            if (!aeroSnap.valid || aeroSnap.vehicleAddr != carAddr) {
                if (SnapshotAeroSeh(car, &aeroSnap)) {
                    AcquireSRWLockExclusive(&g_worldLock);
                    g_aeroSnap = aeroSnap;
                    ReleaseSRWLockExclusive(&g_worldLock);
                }
            }
            const AeroApplyStats stats = ApplyAeroModeToCar(car, state.aeroMode);
            if (stats.compsUpdated > 0) {
                AcquireSRWLockExclusive(&g_worldLock);
                g_aeroWasOverridden = true;
                ReleaseSRWLockExclusive(&g_worldLock);
            }
            ru::log::Debug(
                "PhotoModeWorld: Active Aero -> %s (comps=%d, trackers=%d, seqs=%d, updated=%d).",
                GetAeroModeLabel(state.aeroMode),
                stats.compsFound,
                stats.trackersUpdated,
                stats.seqsUpdated,
                stats.compsUpdated);
        }
    }

    const bool worldDirty = todChanged || weatherChanged || driverToggleChanged || lightsChanged || aeroChanged;
    AcquireSRWLockExclusive(&g_worldLock);
    g_lastAppliedState            = state;
    g_lastAppliedState.todHours   = clampedTod;
    g_lastAppliedState.rain       = cRain;
    g_lastAppliedState.snow       = cSnow;
    g_lastAppliedState.carWetness = cWet;
    g_hasLastAppliedState         = true;
    ReleaseSRWLockExclusive(&g_worldLock);
    if (worldDirty) {
        ru::state::NotifyPausedSceneDirty();
    }
}

} // namespace ru::photomode
