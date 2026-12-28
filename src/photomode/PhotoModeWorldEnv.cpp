// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeWorldInternal.h"

#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Types.h"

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
// Verified Environment Addresses, Vtables, TypeInfos & Prologues
// ============================================================================

constexpr uintptr_t kGlobalClientEntityWorldPtr   = 0x141D0C330ULL; // ClientEntityWorld* (ToD / Weather entities)
constexpr uintptr_t kGlobalTodGlobalTimeUpdater   = 0x141D87630ULL; // SimpleUpdaterWithAutoDelete* (Pass 0)
constexpr uintptr_t kGlobalTodEntityUpdater       = 0x141D87638ULL; // SimpleUpdaterWithAutoDelete* (Pass 2)
constexpr uintptr_t kGlobalWeatherQueryUpdater    = 0x141DA9998ULL; // WeatherQueryEntityUpdater* (Pass 0)
constexpr uintptr_t kGlobalClientTimelineUpdaters = 0x141CF64D0ULL; // TimelineEntityUpdater*[9] (Realm_Client=0, UpdatePass 0..8; ToD sun/moon timeline uses Pass 6)

// TypeInfos:
constexpr uintptr_t kTiWeatherGlobalEntity        = 0x141FEC380ULL;

// Verified entity/component vtables:
constexpr uintptr_t kVtClientTodGlobalTimeEntity  = 0x1415232B0ULL;
constexpr uintptr_t kVtClientTodEntity            = 0x1415231B0ULL;
constexpr uintptr_t kVtWeatherGlobalEntity        = 0x1415E5B60ULL;
constexpr uintptr_t kVtClientFxComp               = 0x14154E860ULL;
constexpr uintptr_t kVtTimelineEntity             = 0x1414217C0ULL; // TimelineEntity (m_rootTrack @ +0x48)
constexpr uintptr_t kVtTimeline                   = 0x141421750ULL; // Root Timeline track (children vector @ +0x20..+0x28)
constexpr uintptr_t kVtFloatTrack                 = 0x1414239B0ULL; // FloatTrack / IPropertyTrack<float> (data @ +0x48, curveEvaluator @ +0x80)
constexpr uintptr_t kVtFloatTrackData             = 0x141425350ULL; // FloatTrackData (SourcePinId @ +0x28, CurveData* @ +0x30)

// Callable native Frostbite helpers:
// CRITICAL ABI: EntityIterator::first takes (TypeInfo* rcx, EntityWorld* rdx).
//   0x14021ACD0: movsxd rax, dword [rdx+0x28]; add rax, 6; add rax, rax; mov rax, [rcx+rax*8]; ret
constexpr uintptr_t kAddrEntityIteratorFirst      = 0x14021ACD0ULL; // void* (typeInfo, entityWorld)
constexpr uintptr_t kAddrTodGlobalPostQueryUpdate = 0x14077BD10ULL; // (updater, updateInfo*, query*)
constexpr uintptr_t kAddrTodFindKeyframeIndices   = 0x140778900ULL; // (todEnt*, float hours, uint32* outPrev, uint32* outNext)
constexpr uintptr_t kAddrTodLoadBundle            = 0x1407799C0ULL; // uint32_t (todEnt*, entry*)
constexpr uintptr_t kAddrTodUnloadBundle          = 0x14077D9C0ULL; // void (todEnt*, entry*)
constexpr uintptr_t kAddrTodCheckLoadedEntry      = 0x14077B7D0ULL; // void (todEnt*, entry*)
constexpr uintptr_t kAddrTodOnBundleLoaded        = 0x14077B570ULL; // void (todEnt*, entry*)
constexpr uintptr_t kAddrSyncTodGroupsAndWeather  = 0x14077E170ULL; // uint32_t (float todHours, uint32 stage)
constexpr uintptr_t kAddrWeatherQueryPostUpdate   = 0x140A54840ULL; // (updater, updateInfo*, query*)
constexpr uintptr_t kAddrClientFxUpdateWeather    = 0x140872A50ULL; // void (ClientFxComponent*)
constexpr uintptr_t kAddrFloatTrackEvaluate       = 0x14025EED0ULL; // float (CurveEvaluator*, float time) (pure curve math, no entity bus side effects)
constexpr uintptr_t kAddrFloatTrackEvaluateEnd    = 0x14025F219ULL;

constexpr uint8_t kPrologueFloatTrackEvaluate[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x57,
    0x48, 0x83, 0xEC, 0x70, 0x4C, 0x63, 0x51, 0x08
};

// Inline hook targets (.pdata + 16-byte unpacked prologues verified against NFS14.exe):
constexpr uintptr_t kAddrTodEntityUpdate          = 0x14077DCF0ULL;
constexpr uintptr_t kAddrTodEntityUpdateEnd       = 0x14077DD0AULL;
constexpr uint8_t   kPrologueTodEntityUpdate[16]  = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83,
    0xEC, 0x40, 0x80, 0x79, 0x6C, 0x00, 0x48, 0x8B
};

constexpr uintptr_t kAddrTodEntityBlendVE         = 0x140775F50ULL;
constexpr uintptr_t kAddrTodEntityBlendVEEnd      = 0x140775FADULL;
constexpr uint8_t   kPrologueTodEntityBlendVE[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x4C, 0x8B,
    0x89, 0xB8, 0x00, 0x00, 0x00, 0x8B, 0xC2, 0x4C
};

constexpr uintptr_t kAddrWeatherOnPropChanged     = 0x140A54B20ULL;
constexpr uintptr_t kAddrWeatherOnPropChangedEnd  = 0x140A54C74ULL;
constexpr uint8_t   kPrologueWeatherOnPropChanged[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x81,
    0xEC, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xDA
};

// Entity / component member offsets:
constexpr size_t kOffTodGlobalCurrentTime      = 0x058ULL; // float (0..24)
constexpr size_t kOffTodGlobalOverrideActive   = 0x05CULL; // u8 (never set to 1; triggers buggy setOverrideTime)

// ClientTimeOfDayEntity offsets (0x1415231B0, size 0xE0):
constexpr size_t kOffTodEntPendingLoad         = 0x04CULL; // u8
constexpr size_t kOffTodEntPendingUnload       = 0x054ULL; // u8
constexpr size_t kOffTodEntPriorityA           = 0x064ULL; // u32
constexpr size_t kOffTodEntEnabled             = 0x06CULL; // u8
constexpr size_t kOffTodEntCurrentTime         = 0x070ULL; // float
constexpr size_t kOffTodEntLastTime            = 0x074ULL; // float
constexpr size_t kOffTodEntOverrideFlag        = 0x078ULL; // u8
constexpr size_t kOffTodEntVisibility          = 0x07CULL; // float
constexpr size_t kOffTodEntPaused              = 0x088ULL; // u8
constexpr size_t kOffTodEntPrevIdx             = 0x08CULL; // u32
constexpr size_t kOffTodEntNextIdx             = 0x090ULL; // u32
constexpr size_t kOffTodEntSunRotationX        = 0x094ULL; // float (stamped to OutdoorLightState +0x44 in blendVE)
constexpr size_t kOffTodEntSunRotationY        = 0x098ULL; // float (stamped to OutdoorLightState +0x48 in blendVE)
constexpr size_t kOffTodEntDirtyIndices        = 0x09DULL; // u8

// Redview County TOD_Streaming_Schematic TimelineEntity offsets & FloatTrack SourcePinIds
// (verified via TimelineEntity::vfunc_12_12 0x1402575E0, IPropertyTrack::ctor_14025C760, and HP2 EBXs):
constexpr size_t   kOffTimelineRootTrack       = 0x048ULL; // Timeline*
constexpr size_t   kOffTrackChildrenBegin      = 0x020ULL; // TimelineTrack**
constexpr size_t   kOffTrackChildrenEnd        = 0x028ULL; // TimelineTrack**
constexpr size_t   kOffTrackData               = 0x048ULL; // FloatTrackData*
constexpr size_t   kOffFloatTrackCurveEval     = 0x080ULL; // CurveEvaluator* (passed to FloatTrack::evaluate)
constexpr size_t   kOffFloatTrackDataPinId     = 0x028ULL; // uint32_t SourcePinId
constexpr uint32_t kPinTodSunRotationX         = 0xDDFDF011U; // -> SunRotationX (0x88184D61) on all 8 biome ToD entities
constexpr uint32_t kPinTodSunRotationY         = 0xF1AB829BU; // -> SunRotationY (0x88184D60) on all 8 biome ToD entities
constexpr size_t kOffTodEntEntriesBegin        = 0x0B8ULL; // entry* (stride 0x50)
constexpr size_t kOffTodEntEntriesEnd          = 0x0C0ULL; // entry*
constexpr size_t kOffTodEntOutputTimeProp      = 0x0D8ULL; // CacheData*
constexpr size_t kTodEntryStride               = 0x050ULL;
constexpr size_t kOffTodEntryBundlePtr         = 0x008ULL; // BlueprintBundle* (deref'd by onBundleLoaded 0x14077B57A)
constexpr size_t kOffTodEntryEntityBus         = 0x010ULL; // non-null when bundle is resident in BBM
constexpr size_t kOffTodEntryState             = 0x020ULL; // u32: 0=unloaded, 1=loading, 2=loaded
constexpr size_t kOffTodEntryVeHandle          = 0x028ULL; // VisualEnvironment wrapper* ([+0x08]+0x80 = VE state)

// WeatherGlobalEntity offsets (0x1415E5B60, size 0x68):
constexpr size_t kOffWeatherRain               = 0x040ULL; // float
constexpr size_t kOffWeatherSnow               = 0x044ULL; // float
constexpr size_t kOffWeatherWetness            = 0x048ULL; // float
constexpr size_t kOffWeatherPropRain           = 0x050ULL; // CacheData*
constexpr size_t kOffWeatherPropSnow           = 0x058ULL; // CacheData*
constexpr size_t kOffWeatherPropWetness        = 0x060ULL; // CacheData*
constexpr uint32_t kPropWeatherOverideRain     = 0xCA1BA037U; // djb2("OverideRain")
constexpr uint32_t kPropWeatherOverideSnow     = 0xCA1C6906U; // djb2("OverideSnow")
constexpr uint32_t kPropWeatherOverideWetness  = 0x2F7EA1CEU; // djb2("OverideWetness")

// VisualEnvironmentManager::m_activeState (vem + 0x1150) & GPU Car Wetness ShaderParams offsets
// (VisualEnvironmentManager::updateStates 0x1406F3F60 and
//  WorldRenderer::setupViewShaderParams 0x1406F20C0..0x1406F2647):
constexpr size_t   kOffVemActiveState               = 0x1150ULL; // VisualEnvironmentState inside VEM
constexpr size_t   kOffVeShaderParams               = 0x09A0ULL; // ShaderParamsEntry[16], stride 0x30 (ends at 0xCA0)
constexpr size_t   kVeShaderParamStride             = 0x0030ULL; // +0x00 Vec4 Value, +0x18 const char* ParameterName
constexpr size_t   kOffVeShaderParamName            = 0x0018ULL; // const char* (hashed via djb2_ci @ 0x1405A9230)
constexpr size_t   kOffVeShaderParamCount           = 0x0EF8ULL; // uint32_t count (0..16)
constexpr uint32_t kMaxVeShaderParams               = 16U;

static constexpr int       kMaxTodRestoreFrames   = 240;
static constexpr ULONGLONG kTodRestoreTimeoutMs   = 5000ULL;
static constexpr ULONGLONG kTodJumpTimeoutMs      = 4000ULL;
static constexpr ULONGLONG kTodJumpCooldownMs     = 5000ULL;

struct TodRepairSlot {
    uintptr_t entityAddr = 0;
    uint64_t  triedMask  = 0;
};

struct TodJumpSlot {
    uintptr_t entityAddr      = 0;
    ULONGLONG startTickMs     = 0;
    ULONGLONG cooldownUntilMs = 0;
    bool      active          = false;
};

struct TodJumpCheck {
    bool        needsGuard  = false;
    float       lastTime    = 0.0f;
    float       targetHours = 0.0f;
    uint32_t    curPrev     = 0;
    uint32_t    curNext     = 0;
    uint32_t    wantPrev    = 0;
    uint32_t    wantNext    = 0;
    const char* reason      = "";
};

ru::NoDestruct<SafetyHookInline> g_todEntityUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_todEntityBlendVeHook{};
ru::NoDestruct<SafetyHookInline> g_weatherOnPropChangedHook{};

std::atomic<bool> g_floatTrackEvalVerified{false};
SRWLOCK           g_todRepairLock = SRWLOCK_INIT;
TodRepairSlot     g_todRepairSlots[kMaxTrackedTodEntities]{};
size_t            g_todRepairNextEvict = 0;
SRWLOCK           g_todJumpLock = SRWLOCK_INIT;
TodJumpSlot       g_todJumpSlots[kMaxTrackedTodEntities]{};
size_t            g_todJumpNextEvict = 0;
std::atomic<bool> g_todJumpAnyActive{false};

using FnEntityIteratorFirst    = void*(__fastcall*)(const void* typeInfo, void* entityWorld);
using FnUpdaterPostQueryUpdate = void(__fastcall*)(void* updater, const fb::UpdateInfo* updateInfo, void* queryResult);
using FnTodFindKeyframes       = void(__fastcall*)(void* todEnt, float hours, uint32_t* outPrev, uint32_t* outNext);
using FnTodBlendVe             = void(__fastcall*)(void* todEnt, uint32_t prevIdx, uint32_t nextIdx);
using FnTodLoadBundle          = uint32_t(__fastcall*)(void* todEnt, void* entry);
using FnTodEntryVoid           = void(__fastcall*)(void* todEnt, void* entry);
using FnSyncTodGroupsWeather   = uint32_t(__fastcall*)(float todHours, uint32_t stage);
using FnClientFxUpdateWeather  = void(__fastcall*)(void* fxComp);
using FnFloatTrackEvaluate     = float(__fastcall*)(void* curveEvaluator, float time);

uint8_t* FindTodGlobalTimeEntitySeh() noexcept {
    __try {
        // ClientTimeOfDayGlobalTimeEntity::ctor (0x140773000) / onInit (0x14077A150) unconditionally
        // register the active instance into ClientTimeOfDayGlobalTimeEntityUpdater->m_instances (+0x18..+0x20).
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodGlobalTimeUpdater);
        if (ru::seh::IsPlausibleUserPtr(updater)) {
            const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) &&
                end > begin && (end - begin) <= 64) {
                void* inst = begin[0];
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(inst)) &&
                    *reinterpret_cast<const uintptr_t*>(inst) == kVtClientTodGlobalTimeEntity) {
                    return static_cast<uint8_t*>(inst);
                }
            }
        }
        return nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

uint8_t* FindFirstTodEntitySeh() noexcept {
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (ru::seh::IsPlausibleUserPtr(updater)) {
            const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) &&
                end > begin && (end - begin) <= 64) {
                const ptrdiff_t n = end - begin;
                for (ptrdiff_t i = 0; i < n; ++i) {
                    auto* inst = static_cast<uint8_t*>(begin[i]);
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(inst)) &&
                        *reinterpret_cast<const uintptr_t*>(inst) == kVtClientTodEntity &&
                        inst[kOffTodEntEnabled] != 0) {
                        return inst;
                    }
                }
            }
        }
        return nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

bool FixOneTodVeEntryVisibility(uint8_t* begin, uint32_t idx, float entityVis, bool isPrev) noexcept {
    uint8_t* entry = begin + static_cast<size_t>(idx) * kTodEntryStride;
    auto* veWrapper = *reinterpret_cast<uint8_t* const*>(entry + kOffTodEntryVeHandle);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veWrapper))) {
        return false;
    }
    auto* veObj = *reinterpret_cast<uint8_t* const*>(veWrapper + 0x08);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veObj))) {
        return false;
    }
    uint8_t* veState = veObj + 0x80;
    float vis = 0.0f;
    std::memcpy(&vis, veState, sizeof(float));
    if (!std::isfinite(vis) || vis < 0.0f || vis > 1.0f) {
        // Continuous limit of 1 - (1 - entityVis) / (1 - nextVis):
        // when entityVis == 1.0f, prevVis -> 1.0f; when entityVis < 1.0f, prevVis -> 0.0f.
        const float fixedVis = isPrev
            ? ((entityVis >= 0.9999f) ? 1.0f : 0.0f)
            : (std::isfinite(vis) ? (std::clamp)(vis, 0.0f, 1.0f) : entityVis);
        std::memcpy(veState, &fixedVis, sizeof(float));
        return true;
    }
    return false;
}

// Fixes Frostbite's 0.0f / 0.0f = -NaN bug in ClientTimeOfDayEntity::blendVE (0x140775F50)
// when m_currentTime == nextEntry.ActivateTime and m_visibility == 1.0f.
void SanitizeTodBlendVeSeh(uint8_t* todEnt, uint32_t prevIdx, uint32_t nextIdx) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return;
    }
    __try {
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (prevIdx >= entryCount || nextIdx >= entryCount) {
            return;
        }

        float entityVis = 1.0f;
        std::memcpy(&entityVis, todEnt + kOffTodEntVisibility, sizeof(float));
        if (!std::isfinite(entityVis)) {
            entityVis = 1.0f;
        }
        entityVis = (std::clamp)(entityVis, 0.0f, 1.0f);

        const bool fixedPrev = FixOneTodVeEntryVisibility(begin, prevIdx, entityVis, true);
        const bool fixedNext = FixOneTodVeEntryVisibility(begin, nextIdx, entityVis, false);
        if (fixedPrev || fixedNext) {
            MarkVemDirtySeh();
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

void CallOriginalTodBlendVe(uint8_t* todEnt, uint32_t prevIdx, uint32_t nextIdx) noexcept {
    if (static_cast<bool>(*g_todEntityBlendVeHook)) {
        g_todEntityBlendVeHook->fastcall<void>(todEnt, prevIdx, nextIdx);
        return;
    }
    auto* fn = reinterpret_cast<FnTodBlendVe>(kAddrTodEntityBlendVE);
    if (fn != nullptr) {
        fn(todEnt, prevIdx, nextIdx);
    }
}

void DisableTodEntryVe(uint8_t* todEnt, uint8_t* entry) noexcept {
    auto* veWrapper = *reinterpret_cast<uint8_t* const*>(entry + kOffTodEntryVeHandle);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veWrapper))) {
        return;
    }
    auto* veObj = *reinterpret_cast<uint8_t* const*>(veWrapper + 0x08);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(veObj))) {
        return;
    }
    uint8_t* veState = veObj + 0x80;
    const float zero = 0.0f;
    const uint32_t prioA = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntPriorityA);
    std::memcpy(veState + 0x00, &zero, sizeof(float));
    *reinterpret_cast<uint32_t*>(veState + 0x04) = prioA;
    veState[0x09] = 1u; // excluded
    std::memcpy(veState + 0x20, &zero, sizeof(float));
    MarkVemDirtySeh();
}

int CollectTodEntitiesSeh(uintptr_t outAddrs[kMaxTrackedTodEntities]) noexcept {
    int count = 0;
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return 0;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 64) {
            return 0;
        }
        for (auto* it = begin; it < end && count < static_cast<int>(kMaxTrackedTodEntities); ++it) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(*it);
            if (ru::seh::IsPlausibleUserPtr(addr)) {
                outAddrs[count++] = addr;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return count;
}

void TryRepairResidentTodEntry(uint8_t* todEnt, uint8_t* entry, size_t entryIdx) noexcept {
    if (entryIdx >= 64) {
        return;
    }
    const uintptr_t bundlePtr = *reinterpret_cast<const uintptr_t*>(entry + kOffTodEntryBundlePtr);
    const uintptr_t busPtr    = *reinterpret_cast<const uintptr_t*>(entry + kOffTodEntryEntityBus);
    void* ve = *reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle);
    // CRITICAL: onBundleLoaded (0x14077B570) unconditionally dereferences [entry+0x08]->+0x80.
    if (!ru::seh::IsPlausibleUserPtr(bundlePtr) || !ru::seh::IsPlausibleUserPtr(busPtr) || ve != nullptr) {
        return;
    }
    const uintptr_t entAddr = reinterpret_cast<uintptr_t>(todEnt);
    const uint64_t bit = 1ULL << entryIdx;
    bool alreadyTried = false;

    AcquireSRWLockExclusive(&g_todRepairLock);
    TodRepairSlot* targetSlot = nullptr;
    for (auto& sl : g_todRepairSlots) {
        if (sl.entityAddr == entAddr) {
            targetSlot = &sl;
            break;
        }
        if (sl.entityAddr == 0 && targetSlot == nullptr) {
            targetSlot = &sl;
        }
    }
    if (targetSlot == nullptr) {
        targetSlot = &g_todRepairSlots[g_todRepairNextEvict % kMaxTrackedTodEntities];
        ++g_todRepairNextEvict;
    }
    if (targetSlot->entityAddr != entAddr) {
        targetSlot->entityAddr = entAddr;
        targetSlot->triedMask  = 0ULL;
    }
    alreadyTried = (targetSlot->triedMask & bit) != 0ULL;
    targetSlot->triedMask |= bit;
    ReleaseSRWLockExclusive(&g_todRepairLock);

    if (alreadyTried) {
        // Already invoked onBundleLoaded once for this load cycle; never spin-call every frame
        // if createVEFromBundle (0x140777700) early-returned leaving ve == nullptr.
        return;
    }
    auto onBundleLoaded = reinterpret_cast<FnTodEntryVoid>(kAddrTodOnBundleLoaded);
    onBundleLoaded(todEnt, entry);
}

void ClearTodRepairBit(uint8_t* todEnt, size_t entryIdx) noexcept {
    if (entryIdx >= 64) {
        return;
    }
    const uintptr_t entAddr = reinterpret_cast<uintptr_t>(todEnt);
    const uint64_t clearMask = ~(1ULL << entryIdx);
    AcquireSRWLockExclusive(&g_todRepairLock);
    for (auto& sl : g_todRepairSlots) {
        if (sl.entityAddr == entAddr) {
            sl.triedMask &= clearMask;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_todRepairLock);
}

void EnsureTodEntryLoadingOrReady(uint8_t* todEnt, uint8_t* entry, size_t entryIdx) noexcept {
    auto checkLoadedEntry = reinterpret_cast<FnTodEntryVoid>(kAddrTodCheckLoadedEntry);
    auto loadBundle       = reinterpret_cast<FnTodLoadBundle>(kAddrTodLoadBundle);

    const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState);
    void* ve = *reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle);

    if (ve != nullptr && state == 2u) {
        return;
    }
    if (state == 1u) {
        checkLoadedEntry(todEnt, entry);
    }
    // CRITICAL FIX FOR FROSTBITE'S loadBundle BUG (0x140779A8A):
    // If a bundle is already resident in BlueprintBundleManager (bundle != nullptr && bus != nullptr)
    // but its VisualEnvironment entity was never created (ve == nullptr),
    // call ClientTimeOfDayEntity::onBundleLoaded (0x14077B570) at most once for this load cycle.
    TryRepairResidentTodEntry(todEnt, entry, entryIdx);
    if (*reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle) != nullptr) {
        return;
    }
    if (*reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState) == 0u) {
        ClearTodRepairBit(todEnt, entryIdx);
        (void)loadBundle(todEnt, entry);
        TryRepairResidentTodEntry(todEnt, entry, entryIdx);
    }
}

void CleanupStrayLoadingTodBundlesSeh(uint8_t* todEnt) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(todEnt) != kVtClientTodEntity) {
            return;
        }
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (entryCount < 2 || entryCount > 64) {
            return;
        }
        const uint32_t curPrev = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntPrevIdx);
        const uint32_t curNext = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntNextIdx);
        auto unloadBundle = reinterpret_cast<FnTodEntryVoid>(kAddrTodUnloadBundle);
        for (size_t i = 0; i < entryCount; ++i) {
            if (i == curPrev || i == curNext) {
                continue;
            }
            uint8_t* entry = begin + i * kTodEntryStride;
            const bool hasVe  = (*reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle) != nullptr);
            const bool hasBus = (*reinterpret_cast<void* const*>(entry + kOffTodEntryEntityBus) != nullptr);
            const uint32_t st = *reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState);
            if (hasVe) {
                DisableTodEntryVe(todEnt, entry);
            }
            if (hasVe || hasBus || st != 0u) {
                ClearTodRepairBit(todEnt, i);
                unloadBundle(todEnt, entry);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

void ScanTimelineTrackForTodSunEvals(
    const uint8_t* track,
    int depth,
    void** outEvalX,
    void** outEvalY) noexcept {
    if (depth > 3 || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(track))) {
        return;
    }
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(track);
    if (vt == kVtFloatTrack) {
        const auto* trackData = *reinterpret_cast<const uint8_t* const*>(track + kOffTrackData);
        void* curveEval = *reinterpret_cast<void* const*>(track + kOffFloatTrackCurveEval);
        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(trackData)) &&
            ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(curveEval)) &&
            *reinterpret_cast<const uintptr_t*>(trackData) == kVtFloatTrackData) {
            const uint32_t pinId = *reinterpret_cast<const uint32_t*>(trackData + kOffFloatTrackDataPinId);
            if (pinId == kPinTodSunRotationX) {
                *outEvalX = curveEval;
            } else if (pinId == kPinTodSunRotationY) {
                *outEvalY = curveEval;
            }
        }
        return;
    }
    const auto* childBegin = *reinterpret_cast<const uint8_t* const* const*>(track + kOffTrackChildrenBegin);
    const auto* childEnd   = *reinterpret_cast<const uint8_t* const* const*>(track + kOffTrackChildrenEnd);
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(childBegin)) ||
        childEnd <= childBegin || (childEnd - childBegin) > 64) {
        return;
    }
    for (auto* it = childBegin; it < childEnd; ++it) {
        if (*outEvalX != nullptr && *outEvalY != nullptr) {
            return;
        }
        ScanTimelineTrackForTodSunEvals(*it, depth + 1, outEvalX, outEvalY);
    }
}

// Evaluates the live Redview County ToD TimelineEntity's SunRotationX (0xDDFDF011) and
// SunRotationY (0xF1AB829B) FloatTracks directly via FloatTrack::evaluate (0x14025EED0).
// Works while paused (Pass 6 TimelineEntityUpdater is frozen during Main::m_isPaused) and
// in Live MP (where ClientTimeOfDayGlobalTimeEntity remains on the host clock) without
// mutating TimelineEntity state or firing dynamic weather tracks.
bool EvaluateTodSunAnglesUnchecked(float hours, float* outSunX, float* outSunY) noexcept {
    if (!g_floatTrackEvalVerified.load(std::memory_order_acquire) ||
        outSunX == nullptr || outSunY == nullptr) {
        return false;
    }
    static constexpr size_t kPassOrder[7] = { 6, 2, 0, 1, 5, 8, 7 };
    const auto* updaterTable = reinterpret_cast<const uintptr_t*>(kGlobalClientTimelineUpdaters);
    for (size_t passIdx : kPassOrder) {
        const uintptr_t updater = updaterTable[passIdx];
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            continue;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<const uint8_t* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<const uint8_t* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 256) {
            continue;
        }
        for (auto* it = begin; it < end; ++it) {
            const uint8_t* timelineEnt = *it;
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(timelineEnt)) ||
                *reinterpret_cast<const uintptr_t*>(timelineEnt) != kVtTimelineEntity) {
                continue;
            }
            const auto* rootTrack = *reinterpret_cast<const uint8_t* const*>(timelineEnt + kOffTimelineRootTrack);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rootTrack)) ||
                *reinterpret_cast<const uintptr_t*>(rootTrack) != kVtTimeline) {
                continue;
            }
            void* evalX = nullptr;
            void* evalY = nullptr;
            ScanTimelineTrackForTodSunEvals(rootTrack, 0, &evalX, &evalY);
            if (evalX != nullptr && evalY != nullptr) {
                auto evalFn = reinterpret_cast<FnFloatTrackEvaluate>(kAddrFloatTrackEvaluate);
                const float sx = evalFn(evalX, hours);
                const float sy = evalFn(evalY, hours);
                if (std::isfinite(sx) && std::isfinite(sy)) {
                    *outSunX = sx;
                    *outSunY = sy;
                    return true;
                }
            }
        }
    }
    return false;
}

// Cleanly scrubs or restores a ClientTimeOfDayEntity without ever invoking Frostbite's
// broken setOverrideTime (0x14077D530).
// Returns: -1 = disabled/invalid (ignored), 0 = still streaming target bundles, 1 = target active.
int RunCleanTodControllerSeh(uint8_t* todEnt, float targetHours) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return -1;
    }
    int result = -1;
    bool evaluatedSun = false;
    float evalSunX = 0.0f;
    float evalSunY = 0.0f;
    const float clampedTarget = WrapTodHours(targetHours);
    __try {
        if (*reinterpret_cast<const uintptr_t*>(todEnt) != kVtClientTodEntity) {
            return -1;
        }
        if (todEnt[kOffTodEntEnabled] == 0) {
            return -1;
        }
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return -1;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (entryCount < 2 || entryCount > 64) {
            return -1;
        }

        // Evaluate the live ToD Timeline sun/moon angles for clampedTarget and write them onto
        // ClientTimeOfDayEntity before blendVE stamps them onto both active VE OutdoorLightStates.
        evaluatedSun = EvaluateTodSunAnglesUnchecked(clampedTarget, &evalSunX, &evalSunY);
        if (evaluatedSun) {
            std::memcpy(todEnt + kOffTodEntSunRotationX, &evalSunX, sizeof(float));
            std::memcpy(todEnt + kOffTodEntSunRotationY, &evalSunY, sizeof(float));
        }

        // 1. Poll any in-flight loading bundles and safely repair resident-but-missing-VE entries once.
        auto checkLoadedEntry = reinterpret_cast<FnTodEntryVoid>(kAddrTodCheckLoadedEntry);
        for (size_t i = 0; i < entryCount; ++i) {
            uint8_t* entry = begin + i * kTodEntryStride;
            if (*reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState) == 1u) {
                checkLoadedEntry(todEnt, entry);
            }
            TryRepairResidentTodEntry(todEnt, entry, i);
        }

        // 2. Find the exact bracketing keyframe indices for clampedTarget.
        uint32_t wantPrev = 0;
        uint32_t wantNext = 1;
        auto findKeyframes = reinterpret_cast<FnTodFindKeyframes>(kAddrTodFindKeyframeIndices);
        findKeyframes(todEnt, clampedTarget, &wantPrev, &wantNext);
        if (wantPrev >= entryCount || wantNext >= entryCount) {
            return -1;
        }

        // 3. Ensure both target keyframes are loaded (or loading).
        uint8_t* wantPrevEntry = begin + static_cast<size_t>(wantPrev) * kTodEntryStride;
        uint8_t* wantNextEntry = begin + static_cast<size_t>(wantNext) * kTodEntryStride;
        EnsureTodEntryLoadingOrReady(todEnt, wantPrevEntry, wantPrev);
        if (wantNext != wantPrev) {
            EnsureTodEntryLoadingOrReady(todEnt, wantNextEntry, wantNext);
        }

        const bool wantReady =
            (*reinterpret_cast<void* const*>(wantPrevEntry + kOffTodEntryVeHandle) != nullptr) &&
            (*reinterpret_cast<void* const*>(wantNextEntry + kOffTodEntryVeHandle) != nullptr);

        if (wantReady) {
            // 4a. Unload any OTHER keyframe bundles once the new pair is 100% ready (zero black frames).
            auto unloadBundle = reinterpret_cast<FnTodEntryVoid>(kAddrTodUnloadBundle);
            for (size_t i = 0; i < entryCount; ++i) {
                if (i == wantPrev || i == wantNext) {
                    continue;
                }
                uint8_t* entry = begin + i * kTodEntryStride;
                const bool hasVe  = (*reinterpret_cast<void* const*>(entry + kOffTodEntryVeHandle) != nullptr);
                const bool hasBus = (*reinterpret_cast<void* const*>(entry + kOffTodEntryEntityBus) != nullptr);
                const uint32_t st = *reinterpret_cast<const uint32_t*>(entry + kOffTodEntryState);
                if (hasVe) {
                    DisableTodEntryVe(todEnt, entry);
                }
                if (hasVe || hasBus || st != 0u) {
                    ClearTodRepairBit(todEnt, i);
                    unloadBundle(todEnt, entry);
                }
            }

            // 4b. Commit clean indices & time and publish schematic output.
            *reinterpret_cast<uint32_t*>(todEnt + kOffTodEntPrevIdx) = wantPrev;
            *reinterpret_cast<uint32_t*>(todEnt + kOffTodEntNextIdx) = wantNext;
            std::memcpy(todEnt + kOffTodEntCurrentTime, &clampedTarget, sizeof(float));
            std::memcpy(todEnt + kOffTodEntLastTime,    &clampedTarget, sizeof(float));
            todEnt[kOffTodEntPendingLoad]   = 0u;
            todEnt[kOffTodEntPendingUnload] = 0u;
            todEnt[kOffTodEntOverrideFlag]  = 0u;
            todEnt[kOffTodEntDirtyIndices]  = 0u;

            void* outProp = *reinterpret_cast<void* const*>(todEnt + kOffTodEntOutputTimeProp);
            if (outProp != nullptr) {
                PublishFloatCacheData(outProp, clampedTarget);
            }

            // Sync ClientTimeOfDayGlobalTimeEntity in Solo SP only while keeping m_overrideActive == 0.
            // In Live MP, leave ClientTimeOfDayGlobalTimeEntity untouched so the host's replicated clock keeps advancing.
            if (g_todSyncGlobalTime.load(std::memory_order_acquire)) {
                uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
                if (todGlobal != nullptr) {
                    std::memcpy(todGlobal + kOffTodGlobalCurrentTime, &clampedTarget, sizeof(float));
                    todGlobal[kOffTodGlobalOverrideActive] = 0u;
                }
            }

            // Call original blendVE + our NaN sanitizer.
            CallOriginalTodBlendVe(todEnt, wantPrev, wantNext);
            SanitizeTodBlendVeSeh(todEnt, wantPrev, wantNext);
            result = 1;
        } else {
            // 4c. Target bundles are still streaming asynchronously from disk:
            // KEEP the currently active loaded pair visible so there is ZERO pitch-black frame.
            const uint32_t curPrev = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntPrevIdx);
            const uint32_t curNext = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntNextIdx);
            if (curPrev < entryCount && curNext < entryCount) {
                uint8_t* curPrevEntry = begin + static_cast<size_t>(curPrev) * kTodEntryStride;
                uint8_t* curNextEntry = begin + static_cast<size_t>(curNext) * kTodEntryStride;
                if (*reinterpret_cast<void* const*>(curPrevEntry + kOffTodEntryVeHandle) != nullptr &&
                    *reinterpret_cast<void* const*>(curNextEntry + kOffTodEntryVeHandle) != nullptr) {
                    CallOriginalTodBlendVe(todEnt, curPrev, curNext);
                    SanitizeTodBlendVeSeh(todEnt, curPrev, curNext);
                }
            }
            result = 0;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return -1;
    }

    if (result >= 0 && g_todOverrideActive.load(std::memory_order_acquire) &&
        !g_loggedTodSunApplyOnce.exchange(true, std::memory_order_acq_rel)) {
        ru::log::Debug(
            "PhotoModeWorld: ToD sun/moon track eval (found=%d, hours=%.2f, sunRotX=%.2f, sunRotY=%.2f).",
            evaluatedSun ? 1 : 0,
            static_cast<double>(clampedTarget),
            static_cast<double>(evalSunX),
            static_cast<double>(evalSunY));
    }
    return result;
}

void PumpWeatherEffectsSeh(float currentTodHours) noexcept {
    __try {
        // 1. Pump WeatherQueryEntityUpdater (Pass 0) so WeatherQueryEntity schematic outputs refresh immediately while paused.
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalWeatherQueryUpdater);
        if (ru::seh::IsPlausibleUserPtr(updater)) {
            fb::UpdateInfo ui{};
            ui.deltaTime = 0.0f;
            ui.interpolationFactor = 1.0f;
            auto pump = reinterpret_cast<FnUpdaterPostQueryUpdate>(kAddrWeatherQueryPostUpdate);
            pump(reinterpret_cast<void*>(updater), &ui, nullptr);
        }

        // 2. Immediately run Stage 3 of syncTimeOfDayGroupsAndWeather (0x14077E170) to start/stop
        //    TimeAndWeatherControllable EffectEntity emitters (rain/snow effects) on this very frame.
        auto syncWeatherFx = reinterpret_cast<FnSyncTodGroupsWeather>(kAddrSyncTodGroupsAndWeather);
        (void)syncWeatherFx(WrapTodHours(currentTodHours), 3u);

        // 3. Refresh local player vehicle ClientFxComponent rain/snow parameters immediately while paused.
        void* car = GetLocalPlayerVehicleSeh();
        if (car != nullptr) {
            void* fxComp = FindComponentByVtableSeh(car, kVtClientFxComp);
            if (fxComp != nullptr) {
                auto updateCarWeatherFx = reinterpret_cast<FnClientFxUpdateWeather>(kAddrClientFxUpdateWeather);
                updateCarWeatherFx(fxComp);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

uint32_t ReadWeatherPropHashSeh(const void* propNotification) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(propNotification))) {
        return 0u;
    }
    __try {
        return *reinterpret_cast<const uint32_t*>(propNotification);
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return 0u;
    }
}

bool UpsertVeShaderParamUnchecked(uint8_t* veState, const char* paramName, float value) noexcept {
    uint32_t count = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
    if (count > kMaxVeShaderParams) {
        return false;
    }
    const float vec[4] = { value, value, value, value };
    uint8_t* base = veState + kOffVeShaderParams;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* entry = base + static_cast<size_t>(i) * kVeShaderParamStride;
        const char* existingName = *reinterpret_cast<const char* const*>(entry + kOffVeShaderParamName);
        if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(existingName)) &&
            ru::mem::AsciiEqualsIgnoreCase(existingName, paramName)) {
            std::memcpy(entry, vec, sizeof(vec));
            return true;
        }
    }
    if (count >= kMaxVeShaderParams) {
        return false;
    }
    uint8_t* dst = base + static_cast<size_t>(count) * kVeShaderParamStride;
    std::memset(dst, 0, kVeShaderParamStride);
    std::memcpy(dst, vec, sizeof(vec));
    *reinterpret_cast<const char**>(dst + kOffVeShaderParamName) = paramName;
    *reinterpret_cast<uint32_t*>(veState + kOffVeShaderParamCount) = count + 1U;
    return true;
}

float ReadVanillaVeCarWetnessUnchecked(const uint8_t* veState) noexcept {
    const uint32_t count = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
    if (count > kMaxVeShaderParams) {
        return 0.0f;
    }
    float bestWet = 0.0f;
    const uint8_t* base = veState + kOffVeShaderParams;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = base + static_cast<size_t>(i) * kVeShaderParamStride;
        const char* name = *reinterpret_cast<const char* const*>(entry + kOffVeShaderParamName);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(name))) {
            continue;
        }
        if (ru::mem::AsciiEqualsIgnoreCase(name, "WetCarAmount")) {
            float v = 0.0f;
            std::memcpy(&v, entry, sizeof(float));
            if (std::isfinite(v) && v > bestWet) {
                bestWet = v;
            }
        }
    }
    return (std::clamp)(bestWet, 0.0f, 1.0f);
}

void ClearAllTodJumpSlots() noexcept {
    if (!g_todJumpAnyActive.load(std::memory_order_acquire)) {
        return;
    }
    AcquireSRWLockExclusive(&g_todJumpLock);
    for (auto& sl : g_todJumpSlots) {
        sl.active = false;
        sl.startTickMs = 0;
    }
    g_todJumpAnyActive.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_todJumpLock);
}

bool ClearTodJumpSlot(uintptr_t entityAddr) noexcept {
    if (!g_todJumpAnyActive.load(std::memory_order_acquire)) {
        return false;
    }
    bool wasActive = false;
    bool anyLeft = false;
    AcquireSRWLockExclusive(&g_todJumpLock);
    for (auto& sl : g_todJumpSlots) {
        if (sl.entityAddr == entityAddr && sl.active) {
            sl.active = false;
            sl.startTickMs = 0;
            wasActive = true;
        }
        if (sl.active) {
            anyLeft = true;
        }
    }
    g_todJumpAnyActive.store(anyLeft, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_todJumpLock);
    return wasActive;
}

// Detects incoming global ToD clock discontinuities that would cause vanilla
// ClientTimeOfDayEntity::update (0x14077DCF0) to crawl keyframe-by-keyframe,
// overwrite its single-slot pendingLoad/pendingUnload indices, and leak
// intermediate VisualEnvironment bundles into VisualEnvironmentManager.
void DetectTodTimeJumpSeh(uint8_t* todEnt, TodJumpCheck& out) noexcept {
    out = TodJumpCheck{};
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(todEnt))) {
        return;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(todEnt) != kVtClientTodEntity) {
            return;
        }
        if (todEnt[kOffTodEntEnabled] == 0u ||
            todEnt[kOffTodEntPaused] != 0u ||
            todEnt[kOffTodEntDirtyIndices] != 0u ||
            todEnt[kOffTodEntOverrideFlag] != 0u) {
            return;
        }
        auto* begin = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesBegin);
        auto* end   = *reinterpret_cast<uint8_t* const*>(todEnt + kOffTodEntEntriesEnd);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) || end <= begin) {
            return;
        }
        const size_t entryCount = static_cast<size_t>(end - begin) / kTodEntryStride;
        if (entryCount < 3u || entryCount > 64u) {
            return;
        }

        uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
        if (todGlobal == nullptr || todGlobal[kOffTodGlobalOverrideActive] != 0u) {
            return;
        }
        float rawGlobalTime = 0.0f;
        std::memcpy(&rawGlobalTime, todGlobal + kOffTodGlobalCurrentTime, sizeof(float));
        if (!std::isfinite(rawGlobalTime)) {
            return;
        }
        const float targetHours = WrapTodHours(rawGlobalTime);

        const uint32_t curPrev = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntPrevIdx);
        const uint32_t curNext = *reinterpret_cast<const uint32_t*>(todEnt + kOffTodEntNextIdx);
        if (curPrev >= entryCount || curNext >= entryCount) {
            return;
        }

        float lastTime = 0.0f;
        std::memcpy(&lastTime, todEnt + kOffTodEntLastTime, sizeof(float));
        const uint8_t pendingLoad   = todEnt[kOffTodEntPendingLoad];
        const uint8_t pendingUnload = todEnt[kOffTodEntPendingUnload];

        uint32_t wantPrev = 0u;
        uint32_t wantNext = 1u;
        auto findKeyframes = reinterpret_cast<FnTodFindKeyframes>(kAddrTodFindKeyframeIndices);
        findKeyframes(todEnt, targetHours, &wantPrev, &wantNext);
        if (wantPrev >= entryCount || wantNext >= entryCount) {
            return;
        }

        const bool isSameInterval = (wantPrev == curPrev && wantNext == curNext);
        const bool isSingleForwardStep =
            (wantPrev == curNext) &&
            (wantNext == ((curNext + 1u) % static_cast<uint32_t>(entryCount)));

        const char* reason = nullptr;
        if (!isSameInterval && !isSingleForwardStep) {
            reason = "multi-keyframe jump";
        } else if (isSingleForwardStep && (pendingLoad != 0u || pendingUnload != 0u)) {
            reason = "overlapping pending transition";
        } else if (isSameInterval && curPrev <= curNext &&
                   std::isfinite(lastTime) && targetHours < (lastTime - 1e-4f)) {
            reason = "backward clock step";
        }

        if (reason != nullptr) {
            out.needsGuard  = true;
            out.lastTime    = lastTime;
            out.targetHours = targetHours;
            out.curPrev     = curPrev;
            out.curNext     = curNext;
            out.wantPrev    = wantPrev;
            out.wantNext    = wantNext;
            out.reason      = reason;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        out = TodJumpCheck{};
    }
}

void __fastcall Hooked_TodEntity_Update(void* self, const fb::UpdateInfo* updateInfo) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    const bool overrideOn = g_todOverrideActive.load(std::memory_order_acquire);
    if (overrideOn) {
        ClearAllTodJumpSlots();
        const float target = g_todTargetHours.load(std::memory_order_acquire);
        const int res = RunCleanTodControllerSeh(static_cast<uint8_t*>(self), target);
        if (res >= 0) {
            return;
        }
        g_todEntityUpdateHook->fastcall<void>(self, updateInfo);
        return;
    }

    if (g_todRestoring.load(std::memory_order_acquire)) {
        ClearAllTodJumpSlots();
        const uintptr_t selfAddr   = reinterpret_cast<uintptr_t>(self);
        const ULONGLONG deadlineMs = g_todRestoreDeadlineMs.load(std::memory_order_acquire);
        const bool timedOut        = (deadlineMs != 0ULL && GetTickCount64() >= deadlineMs);

        if (timedOut) {
            bool wasTracked = false;
            AcquireSRWLockShared(&g_todRestoreLock);
            for (const auto& sl : g_todRestoreSlots) {
                if (sl.active && sl.entityAddr == selfAddr) {
                    wasTracked = true;
                    break;
                }
            }
            ReleaseSRWLockShared(&g_todRestoreLock);
            if (wasTracked) {
                CleanupStrayLoadingTodBundlesSeh(static_cast<uint8_t*>(self));
            }
            CancelTodRestore();
            g_todEntityUpdateHook->fastcall<void>(self, updateInfo);
            return;
        }

        // Snapshot tracked slot states so updater-liveness checks run outside g_todRestoreLock.
        uintptr_t trackedAddrs[kMaxTrackedTodEntities]{};
        bool      trackedActive[kMaxTrackedTodEntities]{};
        AcquireSRWLockShared(&g_todRestoreLock);
        for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
            trackedAddrs[i]  = g_todRestoreSlots[i].entityAddr;
            trackedActive[i] = g_todRestoreSlots[i].active;
        }
        ReleaseSRWLockShared(&g_todRestoreLock);

        bool deadFound = false;
        for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
            if (trackedActive[i] && trackedAddrs[i] != 0ULL && !IsTodEntityAliveInUpdaterSeh(trackedAddrs[i])) {
                trackedActive[i] = false;
                deadFound = true;
            }
        }
        bool selfTracked = false;
        bool anyStillActive = false;
        if (deadFound) {
            AcquireSRWLockExclusive(&g_todRestoreLock);
            for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
                if (!trackedActive[i] && g_todRestoreSlots[i].active &&
                    g_todRestoreSlots[i].entityAddr == trackedAddrs[i]) {
                    g_todRestoreSlots[i].active = false;
                }
                if (g_todRestoreSlots[i].active) {
                    anyStillActive = true;
                    if (g_todRestoreSlots[i].entityAddr == selfAddr) {
                        selfTracked = true;
                    }
                }
            }
            ReleaseSRWLockExclusive(&g_todRestoreLock);
            if (!anyStillActive) {
                CancelTodRestore();
            }
        } else {
            for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
                if (trackedActive[i]) {
                    anyStillActive = true;
                    if (trackedAddrs[i] == selfAddr) {
                        selfTracked = true;
                    }
                }
            }
        }

        if (!selfTracked) {
            // Different (e.g. secondary/disabled or newly loaded level) ToD entity: never hijack it.
            g_todEntityUpdateHook->fastcall<void>(self, updateInfo);
            return;
        }

        float target = g_todTargetHours.load(std::memory_order_acquire);
        if (!g_todSyncGlobalTime.load(std::memory_order_acquire)) {
            float liveGlobal = target;
            if (ReadTodGlobalTimeOnlySeh(&liveGlobal)) {
                target = liveGlobal;
            }
        }
        const int res = RunCleanTodControllerSeh(static_cast<uint8_t*>(self), target);
        auto finishSelfSlot = [&](bool clearDeadAll) {
            bool anyLeft = false;
            AcquireSRWLockExclusive(&g_todRestoreLock);
            for (auto& sl : g_todRestoreSlots) {
                if (sl.active && sl.entityAddr == selfAddr) {
                    sl.active = false;
                } else if (sl.active && !clearDeadAll) {
                    anyLeft = true;
                }
            }
            ReleaseSRWLockExclusive(&g_todRestoreLock);
            if (!anyLeft) {
                g_todRestoring.store(false, std::memory_order_release);
                g_todSyncGlobalTime.store(false, std::memory_order_release);
                g_todRestoreDeadlineMs.store(0ULL, std::memory_order_release);
            }
        };

        if (res == 1) {
            finishSelfSlot(false);
            return;
        }
        if (res < 0) {
            // Disabled, entryCount < 2, or SEH fault: deactivate this slot and fall through cleanly.
            finishSelfSlot(false);
            g_todEntityUpdateHook->fastcall<void>(self, updateInfo);
            return;
        }
        // res == 0 (still streaming target bundles): enforce per-slot frame cap & cleanup stray loading entries.
        bool capReached = false;
        bool anyLeft = false;
        AcquireSRWLockExclusive(&g_todRestoreLock);
        for (auto& sl : g_todRestoreSlots) {
            if (sl.active && sl.entityAddr == selfAddr) {
                if (--sl.framesLeft <= 0) {
                    sl.active = false;
                    capReached = true;
                }
            }
            if (sl.active) {
                anyLeft = true;
            }
        }
        ReleaseSRWLockExclusive(&g_todRestoreLock);
        if (capReached) {
            CleanupStrayLoadingTodBundlesSeh(static_cast<uint8_t*>(self));
        }
        if (!anyLeft) {
            g_todRestoring.store(false, std::memory_order_release);
            g_todSyncGlobalTime.store(false, std::memory_order_release);
            g_todRestoreDeadlineMs.store(0ULL, std::memory_order_release);
        }
        return;
    }

    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    TodJumpCheck jumpCheck{};
    DetectTodTimeJumpSeh(static_cast<uint8_t*>(self), jumpCheck);
    if (jumpCheck.needsGuard) {
        const ULONGLONG nowMs = GetTickCount64();
        bool inCooldown = false;
        bool justStarted = false;
        ULONGLONG startMs = nowMs;

        AcquireSRWLockExclusive(&g_todJumpLock);
        TodJumpSlot* slot = nullptr;
        for (auto& sl : g_todJumpSlots) {
            if (sl.entityAddr == selfAddr) {
                slot = &sl;
                break;
            }
            if (sl.entityAddr == 0ULL && slot == nullptr) {
                slot = &sl;
            }
        }
        if (slot == nullptr) {
            slot = &g_todJumpSlots[g_todJumpNextEvict % kMaxTrackedTodEntities];
            ++g_todJumpNextEvict;
        }
        if (slot->entityAddr != selfAddr) {
            slot->entityAddr      = selfAddr;
            slot->startTickMs     = 0ULL;
            slot->cooldownUntilMs = 0ULL;
            slot->active          = false;
        }
        if (!slot->active && slot->cooldownUntilMs != 0ULL && nowMs < slot->cooldownUntilMs) {
            inCooldown = true;
        } else {
            if (!slot->active) {
                slot->active      = true;
                slot->startTickMs = nowMs;
                justStarted       = true;
                g_todJumpAnyActive.store(true, std::memory_order_release);
            }
            startMs = slot->startTickMs;
        }
        ReleaseSRWLockExclusive(&g_todJumpLock);

        if (!inCooldown) {
            if (justStarted) {
                ru::log::Info(
                    "TimeOfDayJumpGuard: %s on ToD entity 0x%llX (%.2fh -> %.2fh, slots [%u,%u] -> [%u,%u]); switching cleanly.",
                    jumpCheck.reason,
                    static_cast<unsigned long long>(selfAddr),
                    static_cast<double>(jumpCheck.lastTime),
                    static_cast<double>(jumpCheck.targetHours),
                    jumpCheck.curPrev,
                    jumpCheck.curNext,
                    jumpCheck.wantPrev,
                    jumpCheck.wantNext);
            }
            const int res = RunCleanTodControllerSeh(static_cast<uint8_t*>(self), jumpCheck.targetHours);
            if (res == 1) {
                ClearTodJumpSlot(selfAddr);
                ru::log::Debug(
                    "TimeOfDayJumpGuard: completed clean switch on ToD entity 0x%llX -> [%u,%u] at %.2fh.",
                    static_cast<unsigned long long>(selfAddr),
                    jumpCheck.wantPrev,
                    jumpCheck.wantNext,
                    static_cast<double>(jumpCheck.targetHours));
                return;
            }
            if (res < 0) {
                ClearTodJumpSlot(selfAddr);
                g_todEntityUpdateHook->fastcall<void>(self, updateInfo);
                return;
            }
            // res == 0: target bundles still streaming asynchronously; keep current pair visible until ready.
            if (nowMs >= startMs && (nowMs - startMs) >= kTodJumpTimeoutMs) {
                bool anyLeft = false;
                AcquireSRWLockExclusive(&g_todJumpLock);
                for (auto& sl : g_todJumpSlots) {
                    if (sl.entityAddr == selfAddr && sl.active) {
                        sl.active          = false;
                        sl.startTickMs     = 0ULL;
                        sl.cooldownUntilMs = nowMs + kTodJumpCooldownMs;
                    }
                    if (sl.active) {
                        anyLeft = true;
                    }
                }
                g_todJumpAnyActive.store(anyLeft, std::memory_order_release);
                ReleaseSRWLockExclusive(&g_todJumpLock);

                CleanupStrayLoadingTodBundlesSeh(static_cast<uint8_t*>(self));
                ru::log::Warn(
                    "TimeOfDayJumpGuard: timed out streaming ToD entity 0x%llX target [%u,%u] at %.2fh after %llums; falling back to vanilla.",
                    static_cast<unsigned long long>(selfAddr),
                    jumpCheck.wantPrev,
                    jumpCheck.wantNext,
                    static_cast<double>(jumpCheck.targetHours),
                    static_cast<unsigned long long>(nowMs - startMs));
                g_todEntityUpdateHook->fastcall<void>(self, updateInfo);
                return;
            }
            return;
        }
    } else if (ClearTodJumpSlot(selfAddr)) {
        CleanupStrayLoadingTodBundlesSeh(static_cast<uint8_t*>(self));
    }

    g_todEntityUpdateHook->fastcall<void>(self, updateInfo);
}

void __fastcall Hooked_TodEntity_BlendVE(void* self, uint32_t prevIdx, uint32_t nextIdx) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    g_todEntityBlendVeHook->fastcall<void>(self, prevIdx, nextIdx);
    SanitizeTodBlendVeSeh(static_cast<uint8_t*>(self), prevIdx, nextIdx);
}

void __fastcall Hooked_Weather_OnPropertyChanged(void* self, const void* propNotification) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);
    if (g_worldActive.load(std::memory_order_acquire) &&
        g_weatherOverrideActive.load(std::memory_order_acquire)) {
        // Track which weather channels received live updates so Live MP can replay them on exit/reset.
        const uint32_t hash = ReadWeatherPropHashSeh(propNotification);
        if (hash == kPropWeatherOverideRain) {
            g_weatherLiveDirtyMask.fetch_or(1u, std::memory_order_release);
        } else if (hash == kPropWeatherOverideSnow) {
            g_weatherLiveDirtyMask.fetch_or(2u, std::memory_order_release);
        } else if (hash == kPropWeatherOverideWetness) {
            g_weatherLiveDirtyMask.fetch_or(4u, std::memory_order_release);
        }
        // Suppress dynamic weather schematic overwrites while Photo Mode weather override is active.
        return;
    }
    g_weatherOnPropChangedHook->fastcall<void>(self, propNotification);
}

} // namespace

// ============================================================================
// Environment State Definitions
// ============================================================================

std::atomic<bool>      g_todOverrideActive{false};
std::atomic<bool>      g_todSyncGlobalTime{false};
std::atomic<bool>      g_todRestoring{false};
std::atomic<float>     g_todTargetHours{12.0f};
std::atomic<ULONGLONG> g_todRestoreDeadlineMs{0};
SRWLOCK                g_todRestoreLock = SRWLOCK_INIT;
TodRestoreSlot         g_todRestoreSlots[kMaxTrackedTodEntities]{};
std::atomic<bool>      g_weatherOverrideActive{false};
std::atomic<uint32_t>  g_weatherLiveDirtyMask{0u};
std::atomic<float>     g_weatherTargetRain{0.0f};
std::atomic<float>     g_weatherTargetCarWetness{0.0f};
std::atomic<bool>  g_loggedWeatherApplyOnce{false};
std::atomic<bool>  g_loggedWetVeApplyOnce{false};
std::atomic<bool>  g_loggedTodApplyOnce{false};
std::atomic<bool>  g_loggedTodSunApplyOnce{false};

// ============================================================================
// Environment Helpers (Internal Linkage via world_detail)
// ============================================================================

float WrapTodHours(float hours) noexcept {
    if (!std::isfinite(hours)) {
        return 12.0f;
    }
    float wrapped = std::fmod(hours, 24.0f);
    if (wrapped < 0.0f) {
        wrapped += 24.0f;
    }
    // Keep strictly inside [0.0f, 24.0f) so wrap-around edge 24.0f doesn't fall out of bounds.
    if (wrapped >= 23.999f) {
        wrapped = 23.999f;
    }
    return wrapped;
}

int CollectWeatherGlobalEntitiesSeh(uint8_t* outList[16]) noexcept {
    int count = 0;
    __try {
        const uintptr_t world = *reinterpret_cast<const uintptr_t*>(kGlobalClientEntityWorldPtr);
        if (!ru::seh::IsPlausibleUserPtr(world)) {
            return 0;
        }
        auto iterFirst = reinterpret_cast<FnEntityIteratorFirst>(kAddrEntityIteratorFirst);
        // Verified ABI: RCX = TypeInfo*, RDX = EntityWorld*
        void* node = iterFirst(
            reinterpret_cast<const void*>(kTiWeatherGlobalEntity),
            reinterpret_cast<void*>(world));
        int safety = 0;
        while (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(node)) &&
               reinterpret_cast<uintptr_t>(node) > 0x30ULL &&
               count < 16 && safety < 64) {
            ++safety;
            void* nextNode = *reinterpret_cast<void* const*>(node);
            auto* entity = static_cast<uint8_t*>(node) - 0x30;
            if (*reinterpret_cast<const uintptr_t*>(entity) == kVtWeatherGlobalEntity) {
                outList[count++] = entity;
            }
            node = nextNode;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return count;
}

bool ReadTodGlobalTimeOnlySeh(float* outTime) noexcept {
    if (outTime == nullptr) {
        return false;
    }
    __try {
        uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
        if (todGlobal != nullptr) {
            float t = 12.0f;
            std::memcpy(&t, todGlobal + kOffTodGlobalCurrentTime, sizeof(float));
            if (std::isfinite(t)) {
                *outTime = WrapTodHours(t);
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadTodHoursSeh(float* outTime) noexcept {
    if (outTime == nullptr) {
        return false;
    }
    if (ReadTodGlobalTimeOnlySeh(outTime)) {
        return true;
    }
    __try {
        uint8_t* todEnt = FindFirstTodEntitySeh();
        if (todEnt != nullptr) {
            float t = 12.0f;
            std::memcpy(&t, todEnt + kOffTodEntCurrentTime, sizeof(float));
            if (std::isfinite(t)) {
                *outTime = WrapTodHours(t);
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

void WriteTodGlobalTimeOnlySeh(float hours) noexcept {
    __try {
        uint8_t* todGlobal = FindTodGlobalTimeEntitySeh();
        if (todGlobal == nullptr) {
            return;
        }
        std::memcpy(todGlobal + kOffTodGlobalCurrentTime, &hours, sizeof(float));
        // CRITICAL: ALWAYS keep m_overrideActive (+0x5C) == 0 so Frostbite's broken
        // ClientTimeOfDayEntity::setOverrideTime (0x14077D530) is NEVER invoked.
        todGlobal[kOffTodGlobalOverrideActive] = 0u;

        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodGlobalTimeUpdater);
        if (ru::seh::IsPlausibleUserPtr(updater)) {
            fb::UpdateInfo ui{};
            ui.deltaTime = 0.0f;
            ui.interpolationFactor = 1.0f;
            auto pump = reinterpret_cast<FnUpdaterPostQueryUpdate>(kAddrTodGlobalPostQueryUpdate);
            pump(reinterpret_cast<void*>(updater), &ui, nullptr);
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

bool IsTodEntityAliveInUpdaterSeh(uintptr_t entityAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalTodEntityUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return false;
        }
        const auto* u8 = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 64) {
            return false;
        }
        for (auto* it = begin; it < end; ++it) {
            if (reinterpret_cast<uintptr_t>(*it) == entityAddr) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

void ResetAllTodRepairMasks() noexcept {
    AcquireSRWLockExclusive(&g_todRepairLock);
    for (auto& slot : g_todRepairSlots) {
        slot = TodRepairSlot{};
    }
    g_todRepairNextEvict = 0;
    ReleaseSRWLockExclusive(&g_todRepairLock);
}

bool ReadWeatherSeh(uint8_t* weatherEnt, float* outRain, float* outSnow, float* outWetness) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(weatherEnt))) {
        return false;
    }
    __try {
        float r = 0.0f, s = 0.0f, w = 0.0f;
        std::memcpy(&r, weatherEnt + kOffWeatherRain,    sizeof(float));
        std::memcpy(&s, weatherEnt + kOffWeatherSnow,    sizeof(float));
        std::memcpy(&w, weatherEnt + kOffWeatherWetness, sizeof(float));
        if (!std::isfinite(r) || !std::isfinite(s) || !std::isfinite(w)) {
            return false;
        }
        if (outRain) *outRain = r;
        if (outSnow) *outSnow = s;
        if (outWetness) *outWetness = w;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

int WriteAndPumpAllWeatherSeh(float rain, float snow, float wetness, float currentTodHours) noexcept {
    uint8_t* list[16]{};
    const int count = CollectWeatherGlobalEntitiesSeh(list);
    if (count <= 0) {
        return 0;
    }
    __try {
        for (int i = 0; i < count; ++i) {
            uint8_t* weatherEnt = list[i];
            std::memcpy(weatherEnt + kOffWeatherRain,    &rain,    sizeof(float));
            std::memcpy(weatherEnt + kOffWeatherSnow,    &snow,    sizeof(float));
            std::memcpy(weatherEnt + kOffWeatherWetness, &wetness, sizeof(float));

            PublishFloatCacheData(*reinterpret_cast<void* const*>(weatherEnt + kOffWeatherPropRain),    rain);
            PublishFloatCacheData(*reinterpret_cast<void* const*>(weatherEnt + kOffWeatherPropSnow),    snow);
            PublishFloatCacheData(*reinterpret_cast<void* const*>(weatherEnt + kOffWeatherPropWetness), wetness);
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    PumpWeatherEffectsSeh(currentTodHours);
    return count;
}

void ReplayWeatherPropNotificationsSeh(uint32_t dirtyMask, float currentTodHours) noexcept {
    if (dirtyMask == 0u || !static_cast<bool>(*g_weatherOnPropChangedHook)) {
        return;
    }
    uint8_t* list[16]{};
    const int count = CollectWeatherGlobalEntitiesSeh(list);
    if (count <= 0) {
        return;
    }
    __try {
        for (int i = 0; i < count; ++i) {
            uint8_t* weatherEnt = list[i];
            if ((dirtyMask & 1u) != 0u) {
                uint32_t propHash = kPropWeatherOverideRain;
                g_weatherOnPropChangedHook->fastcall<void>(weatherEnt, &propHash);
            }
            if ((dirtyMask & 2u) != 0u) {
                uint32_t propHash = kPropWeatherOverideSnow;
                g_weatherOnPropChangedHook->fastcall<void>(weatherEnt, &propHash);
            }
            if ((dirtyMask & 4u) != 0u) {
                uint32_t propHash = kPropWeatherOverideWetness;
                g_weatherOnPropChangedHook->fastcall<void>(weatherEnt, &propHash);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    PumpWeatherEffectsSeh(currentTodHours);
}

// SEH leaf helper called immediately after VisualEnvironmentManager::updateStates (0x1406F3F60).
// Injects live GPU Car Wetness ShaderParams ("WetCarAmount", "rainIntensity") into
// VisualEnvironmentState::m_shaderParams (+0x9A0/+0xEF8) before WorldRenderer copies VEState
// into RenderView, leaving road PlanarReflectionState (+0xCA0) 100% vanilla and untouched.
bool ApplyCarWetnessToVeStateSeh(
    uint8_t* vem,
    bool overrideActive,
    float targetCarWetness,
    float targetRain,
    float* outVanillaCarWetness,
    CarWetVeDiagStats* outDiag) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vem))) {
        return false;
    }
    __try {
        uint8_t* veState = vem + kOffVemActiveState;
        const uint32_t countBefore = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
        if (countBefore > kMaxVeShaderParams) {
            return false;
        }

        if (!overrideActive) {
            if (outVanillaCarWetness != nullptr) {
                *outVanillaCarWetness = ReadVanillaVeCarWetnessUnchecked(veState);
            }
            return false;
        }

        const float w = (std::clamp)(std::isfinite(targetCarWetness) ? targetCarWetness : 0.0f, 0.0f, 1.0f);
        const float r = (std::clamp)(std::isfinite(targetRain) ? targetRain : 0.0f, 0.0f, 1.0f);
        // Vehicle paint/glass shaders compute (external_WetCarAmount.x * external_rainIntensity):
        // - w == 0.0f cleanly dries the car (0 * r == 0) even when rain > 0.
        // - w >  0.0f ensures external_rainIntensity >= w so the car wets cleanly even when rain == 0.
        const float rainIntensity = (w > 0.0f) ? (std::max)(r, w) : r;

        // Static string literals reside in our DLL's read-only .rdata and are hashed (not freed/retained)
        // by WorldRenderer::setupViewShaderParams (0x1406F258A -> 0x1405A9230).
        static constexpr const char kParamWetCarAmount[]  = "WetCarAmount";
        static constexpr const char kParamRainIntensity[] = "rainIntensity";

        uint32_t upserted = 0;
        if (UpsertVeShaderParamUnchecked(veState, kParamWetCarAmount, w))              ++upserted;
        if (UpsertVeShaderParamUnchecked(veState, kParamRainIntensity, rainIntensity)) ++upserted;

        if (outDiag != nullptr) {
            outDiag->shaderParamCountBefore = countBefore;
            outDiag->shaderParamCountAfter  = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
            outDiag->upsertedCount          = upserted;
            outDiag->carWetness             = w;
            outDiag->rainIntensity          = rainIntensity;
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

bool ReadVanillaVeCarWetnessSeh(float* outVanillaCarWetness) noexcept {
    if (outVanillaCarWetness != nullptr) {
        *outVanillaCarWetness = 0.0f;
    }
    __try {
        const uintptr_t vemAddr = *reinterpret_cast<const uintptr_t*>(kGlobalVemPtr);
        if (!ru::seh::IsPlausibleUserPtr(vemAddr)) {
            return false;
        }
        const uint8_t* veState = reinterpret_cast<const uint8_t*>(vemAddr) + kOffVemActiveState;
        const uint32_t count = *reinterpret_cast<const uint32_t*>(veState + kOffVeShaderParamCount);
        if (count > kMaxVeShaderParams) {
            return false;
        }
        if (outVanillaCarWetness != nullptr) {
            *outVanillaCarWetness = ReadVanillaVeCarWetnessUnchecked(veState);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

void BeginTodRestore(float targetHours, bool writeGlobalTime) noexcept {
    const float wrapped = WrapTodHours(targetHours);
    uintptr_t entAddrs[kMaxTrackedTodEntities]{};
    const int count = CollectTodEntitiesSeh(entAddrs);

    g_todSyncGlobalTime.store(writeGlobalTime, std::memory_order_release);
    g_todTargetHours.store(wrapped, std::memory_order_release);
    {
        ru::SrwExclusiveLock lock(g_todRestoreLock);
        for (size_t i = 0; i < kMaxTrackedTodEntities; ++i) {
            if (static_cast<int>(i) < count) {
                g_todRestoreSlots[i].entityAddr = entAddrs[i];
                g_todRestoreSlots[i].framesLeft = kMaxTodRestoreFrames;
                g_todRestoreSlots[i].active     = true;
            } else {
                g_todRestoreSlots[i] = TodRestoreSlot{};
            }
        }
    }

    g_todRestoreDeadlineMs.store(GetTickCount64() + kTodRestoreTimeoutMs, std::memory_order_release);
    ResetAllTodRepairMasks();
    g_todOverrideActive.store(false, std::memory_order_release);
    g_todRestoring.store(count > 0, std::memory_order_release);
    if (writeGlobalTime) {
        WriteTodGlobalTimeOnlySeh(wrapped);
    }
}

void CancelTodRestore() noexcept {
    g_todRestoring.store(false, std::memory_order_release);
    g_todSyncGlobalTime.store(false, std::memory_order_release);
    {
        ru::SrwExclusiveLock lock(g_todRestoreLock);
        for (auto& sl : g_todRestoreSlots) {
            sl = TodRestoreSlot{};
        }
    }
    g_todRestoreDeadlineMs.store(0ULL, std::memory_order_release);
}

EnvHookInstallResult InstallEnvHooks() noexcept {
    EnvHookInstallResult res{};
    res.okTodUpd = ru::hooks::InstallInlineHookVerified(
        g_todEntityUpdateHook, kAddrTodEntityUpdate, kAddrTodEntityUpdateEnd,
        kPrologueTodEntityUpdate, sizeof(kPrologueTodEntityUpdate),
        reinterpret_cast<void*>(&Hooked_TodEntity_Update),
        "ClientTimeOfDayEntity::update");
    res.okTodBlend = ru::hooks::InstallInlineHookVerified(
        g_todEntityBlendVeHook, kAddrTodEntityBlendVE, kAddrTodEntityBlendVEEnd,
        kPrologueTodEntityBlendVE, sizeof(kPrologueTodEntityBlendVE),
        reinterpret_cast<void*>(&Hooked_TodEntity_BlendVE),
        "ClientTimeOfDayEntity::blendVE");
    res.okWeather = ru::hooks::InstallInlineHookVerified(
        g_weatherOnPropChangedHook, kAddrWeatherOnPropChanged, kAddrWeatherOnPropChangedEnd,
        kPrologueWeatherOnPropChanged, sizeof(kPrologueWeatherOnPropChanged),
        reinterpret_cast<void*>(&Hooked_Weather_OnPropertyChanged),
        "WeatherGlobalEntity::onPropertyChanged");
    return res;
}

bool VerifyEnvFloatTrackHelper() noexcept {
    const bool okFloatTrack = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrFloatTrackEvaluate, kAddrFloatTrackEvaluateEnd, kPrologueFloatTrackEvaluate,
        16, "FloatTrack::evaluate", false);
    g_floatTrackEvalVerified.store(okFloatTrack, std::memory_order_release);
    return okFloatTrack;
}

} // namespace ru::photomode::world_detail
