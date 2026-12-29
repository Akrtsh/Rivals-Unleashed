// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeWorldInternal.h"

#include "frostbite/EngineAddresses.h"
#include "frostbite/Types.h"
#include "interpolation/DriverAndAeroInterpolation.h"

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
// Verified Vehicle Staging Addresses, Vtables, TypeInfos & Prologues
// ============================================================================

constexpr uintptr_t kGlobalClientSeqUpdaters      = ru::frostbite::kGlobalClientSeqUpdaters; // SequenceEntityUpdater*[9] (UpdatePass 0..8; cars use Pass 2 PostFrame)
constexpr uintptr_t kGlobalClientValTrackUpdater  = 0x141DB1430ULL; // ValueTrackingEntityUpdater* (Realm_Client, Pass 1 PostSim; Pagani Huayra)

// TypeInfos:
constexpr uintptr_t kTiFloat32                    = ru::frostbite::kAddrTypeInfoFloat32;

// Verified component/entity vtables:
constexpr uintptr_t kVtClientAnimatedDriverComp   = 0x14154E3C0ULL;
constexpr uintptr_t kVtClientAnimationComp        = 0x14154E620ULL;
constexpr uintptr_t kVtClientStaticModelEntity    = 0x141429250ULL; // sizeof=0x180, visFlags +0x102 (bit 4 = hidden), MeshModel* +0xE0
constexpr uintptr_t kVtClientLadderEntity         = 0x1414294A0ULL; // Subclass of ClientStaticModelEntity (+0x102 bit 4)
constexpr uintptr_t kVtSequenceEntity             = 0x14141C760ULL; // Active aero TransformPartPropertyTrack evaluator (ExternalTime @ +0x58)
constexpr uintptr_t kVtValueTrackingEntity        = 0x141602930ULL; // Pagani Huayra aero flap tracker (m_currentValue @ +0x30, outCache @ +0x38)

// Callable native Frostbite helpers:
constexpr uintptr_t kAddrSpatialEntitySetRender   = 0x14024DD00ULL; // void (SpatialEntity*, bool renderable) -> SpatialEntity::updateFlags (0x14024CB50)
constexpr uintptr_t kAddrDriverUpdateRuntimeParam = ru::frostbite::kAddrDriverUpdateRuntimeParam; // (driverComp*)
constexpr uintptr_t kAddrProxyWriterFloatAssign   = 0x1407B7270ULL; // (writer*, const float*)
constexpr uintptr_t kAddrProxyWriterVec4Assign    = 0x1407B7340ULL; // (writer*, const Vec4*)
constexpr uintptr_t kAddrCompFireEventOn          = 0x14081E4B0ULL; // (comp*, uint32 eventHash)
constexpr uintptr_t kAddrCompFireEventOff         = 0x1402554A0ULL; // (comp*, uint32 eventHash)
constexpr uintptr_t kAddrSubCompFireEventOff      = 0x1408E2370ULL; // (subComp*, uint32 eventHash)
constexpr uintptr_t kAddrSeqUpdateSingle          = ru::frostbite::kAddrSequenceEntityUpdateSingle; // void (SequenceEntity*, float targetTime, float curTime, bool fireEvents)
constexpr uintptr_t kAddrSeqUpdateSingleEnd       = 0x140241421ULL;
constexpr uintptr_t kAddrGetBusInfo               = ru::frostbite::kAddrEntityBusGetBusInfo; // void (EntityBus*, void* outBusInfo24)
constexpr uintptr_t kAddrGetBusInfoEnd            = 0x14023B64AULL;
constexpr uintptr_t kAddrValTrackGetTargetProp    = 0x141384620ULL; // void* (ValueTrackingEntityData*, void* outPropRef16, const void* busInfo)
constexpr uintptr_t kAddrValTrackGetTargetPropEnd = 0x141384667ULL;
constexpr uintptr_t kAddrPropGetPtr               = ru::frostbite::kAddrPropGetPtr; // const void* (void* propRef, const void* typeInfo) (leaf)

constexpr uint8_t kPrologueSeqUpdateSingle[16] = {
    0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41,
    0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x00
};
constexpr uint8_t kPrologueGetBusInfo[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41,
    0x14, 0x48, 0x8B, 0xDA, 0xC1, 0xE8, 0x1A, 0x83
};
constexpr uint8_t kPrologueValTrackGetTargetProp[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x33, 0xC0,
    0x4D, 0x8B, 0xD0, 0x48, 0x8B, 0xDA, 0x48, 0x89
};
constexpr uint8_t kProloguePropGetPtr[16] = {
    0x48, 0x8B, 0x01, 0x48, 0x85, 0xC0, 0x74, 0x11,
    0x48, 0x8B, 0x00, 0x48, 0x85, 0xC0, 0x74, 0x09
};

// Verified component light event hashes (ClientRaceLightComponent::postPhysicsSync 0x1408215D0
// + LghtPrfb_VehicleLights EBX):
constexpr uint32_t kEvHeadlightsOn         = 0x8FE87A7FU; // HeadLights_Start (+0x338)
constexpr uint32_t kEvHeadlightsOff        = 0x426BE4E7U; // HeadLights_Stop (+0x338, FireLightOffWithSubComps)
constexpr uint32_t kEvTailLightsOn         = 0x575CC1E7U; // TailLights_Start (+0x339)
constexpr uint32_t kEvTailLightsOff        = 0x31315D7FU; // TailLights_Stop (+0x339, FireLightOffWithSubComps)
constexpr uint32_t kEvBrakeLightsOn        = 0x6239AE68U; // BrakeLights_Start (+0x33A)
constexpr uint32_t kEvBrakeLightsLeftOn    = 0x989F722CU; // BrakeLights_Left_Start (+0x33A)
constexpr uint32_t kEvBrakeLightsRightOn   = 0xBC255037U; // BrakeLights_Right_Start (+0x33A)
constexpr uint32_t kEvBrakeLightsOff       = 0xD46E5950U; // BrakeLights_Stop (+0x33A)
constexpr uint32_t kEvBrakeLightsLeftOff   = 0xBECE8614U; // BrakeLights_Left_Stop (+0x33A)
constexpr uint32_t kEvBrakeLightsRightOff  = 0x62CAD52FU; // BrakeLights_Right_Stop (+0x33A)
constexpr uint32_t kEvReverseFlareLeftOn   = 0x5C690F7DU; // Reverse_Flare_Left_Start (+0x33D)
constexpr uint32_t kEvReverseFlareRightOn  = 0x7C714006U; // Reverse_Flare_Right_Start (+0x33E)
constexpr uint32_t kEvReverseFlareLeftOff  = 0x0A8ED0A5U; // Reverse_Flare_Left_Stop (+0x33D)
constexpr uint32_t kEvReverseFlareRightOff = 0xB631FC7EU; // Reverse_Flare_Right_Stop (+0x33E)
constexpr uint32_t kEvSirenBarOn[4]        = { 0xF8B6AC2EU, 0xF8B70A86U, 0x35B9BF23U, 0x35B9F4CBU }; // +0x33F..+0x342
constexpr uint32_t kEvSirenBarOff[4]       = { 0x63D83936U, 0x63D7D19EU, 0x450BBC5BU, 0x450B8EF3U }; // +0x33F..+0x342
constexpr uint32_t kEvSirenBlinkerROn      = 0xE8DC503EU; // Siren_Blinker_R_Start (+0x343)
constexpr uint32_t kEvSirenBlinkerROff     = 0x070E6F46U; // Siren_Blinker_R_Stop (+0x343)
constexpr uint32_t kEvSirenBlinkerLOn      = 0x39DDC520U; // Siren_Blinker_L_Start (+0x344)
constexpr uint32_t kEvSirenBlinkerLOff     = 0x3FD06A98U; // Siren_Blinker_L_Stop (+0x344)

// Inline hook targets (.pdata + 16-byte unpacked prologues verified against NFS14.exe):
constexpr uintptr_t kAddrDriverPostPhysSync       = 0x14086CA90ULL;
constexpr uintptr_t kAddrDriverPostPhysSyncEnd    = 0x14086CB99ULL;
constexpr uint8_t   kPrologueDriverPostPhysSync[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x8B,
    0xD9, 0x48, 0x8B, 0x0D, 0xB8, 0x95, 0x49, 0x01
};

constexpr uintptr_t kAddrLightPostPhysSync        = 0x1408215D0ULL;
constexpr uintptr_t kAddrLightPostPhysSyncEnd     = 0x14082160DULL;
constexpr uint8_t   kPrologueLightPostPhysSync[16] = {
    0x40, 0x55, 0x53, 0x57, 0x48, 0x8D, 0x6C, 0x24,
    0x80, 0x48, 0x81, 0xEC, 0x80, 0x01, 0x00, 0x00
};

// Entity / component member offsets:
constexpr size_t kOffEntityBus                 = 0x020ULL; // Entity::m_entityBus (SequenceEntity, ValueTrackingEntity)
constexpr size_t kOffEntityData                = 0x028ULL; // Entity::m_data (SequenceEntity, ValueTrackingEntity)
constexpr size_t kOffSpatialEntityBus          = 0x028ULL; // SpatialEntity::m_entityBus (ClientRaceVehicleEntity, verified @ 0x140247B40 & 0x1407C37BB)

// Driver / SpatialEntity visibility offsets:
constexpr size_t   kOffDriverWeakEntitySlot      = 0x238ULL; // WeakPtr<Entity> slot ptr (ClientAnimatedDriverComponent)
constexpr size_t   kOffStatModelVisFlags         = 0x102ULL; // uint8 ClientStaticModelEntity visibility flags (bit 4 = 0x10 m_hidden, checked @ 0x14026ECD6)
constexpr uint8_t  kStatModelFlagHidden          = 0x10U;

// ClientRaceLightComponent offsets (0x141541170, size 0x350):
constexpr size_t kOffLightSubCompBegin      = 0x038ULL;
constexpr size_t kOffLightSubCompEnd        = 0x040ULL;
constexpr size_t kOffLightCopComponent      = 0x188ULL; // non-null on Cop vehicles
constexpr size_t kOffCopSirensActive        = 0x2E8ULL; // u8 on CopComponent (sirens enabled)
constexpr size_t kOffLightTailBrakeWriter   = 0x190ULL; // ProxyPropertyWriter<float> (value at +0x18)
constexpr size_t kOffLightMainWriter        = 0x1C0ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: .x=Head/Tail, .y=BrakeL, .z=BrakeR)
constexpr size_t kOffLightBlinkersWriter    = 0x200ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: .x=BlinkerL, .y=BlinkerR, .z=RevL, .w=RevR)
constexpr size_t kOffLightSirensWriter      = 0x240ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: external_RedBlueWhite; 0=800 HDR, 1=0 off)
constexpr size_t kOffLightOnOffWriter       = 0x280ULL; // ProxyPropertyWriter<Vec4>  (value at +0x20: external_OnOff; 4 red/blue banks)
constexpr size_t kOffLightInputHeadlights   = 0x330ULL; // u8
constexpr size_t kOffLightInputTailLights   = 0x331ULL; // u8 (1 when running taillights active, 0 when braking)
constexpr size_t kOffLightIsBraking         = 0x332ULL; // u8
constexpr size_t kOffLightFlagHeadlights    = 0x338ULL; // u8 (HeadLights_Start/Stop)
constexpr size_t kOffLightFlagTailLights    = 0x339ULL; // u8 (TailLights_Start/Stop)
constexpr size_t kOffLightFlagBrakeLights   = 0x33AULL; // u8 (BrakeLights_*_Start/Stop)
constexpr size_t kOffLightFlagReverseL      = 0x33DULL; // u8 (Reverse_Flare_Left_Start/Stop)
constexpr size_t kOffLightFlagReverseR      = 0x33EULL; // u8 (Reverse_Flare_Right_Start/Stop)
constexpr size_t kOffLightFlagSirenBarBase  = 0x33FULL; // u8[4] (+0x33F..+0x342: 36 roof lightbar lights/flares)
constexpr size_t kOffLightFlagSirenBlinkerR = 0x343ULL; // u8 (Siren_Blinker_R_Start/Stop)
constexpr size_t kOffLightFlagSirenBlinkerL = 0x344ULL; // u8 (Siren_Blinker_L_Start/Stop)

// ClientAnimationComponent & active-aero pipeline offsets
// (ClientAnimationComponent ctor 0x140863CC0 / 0x140816180 / ProxyPropertyWriter::assign 0x1407B7270):
constexpr size_t kOffAnimData                  = 0x010ULL; // AnimationComponentData*
constexpr size_t kOffAnimDataMaxWingMovement   = 0x084ULL; // float AnimationComponentData::MaxWingMovement (0.5 on MP4-12C/Huayra, 1.0 elsewhere)
constexpr size_t kOffAnimAeroWritersBase       = 0x188ULL; // ProxyPropertyWriter<float>[8], stride 0x28 (0..1 wing, 2..7 airbrake)
constexpr size_t kAnimAeroWriterStride         = 0x028ULL;
constexpr size_t kAnimAeroFirstAirbrakeChannel = 2ULL;     // +0x1D8..+0x2A0: Airbrake* channels
constexpr size_t kOffAnimAeroBackingFloats     = 0x2C8ULL; // float[8]
// ProxyPropertyWriter<float> internal layout (verified @ 0x1407C85E0 & 0x1407B7270):
constexpr size_t kOffWriterProxySource         = 0x008ULL; // eastl::vector<ProxyEntry>* (stride 0x10; [+0x00]=proxy, [+0x08]=active u8)
constexpr size_t kOffWriterPropIndex           = 0x014ULL; // uint32 property index in proxy slot map (proxy + 0x42 + propIdx)
constexpr size_t kOffWriterDirectCache         = 0x020ULL; // CacheData* (non-null iff EntityBus has an outgoing PropertyConnection)
constexpr size_t kOffProxySlotMapBase          = 0x042ULL; // uint8[86] slot index (0xFF = unwired)
constexpr size_t kOffProxyCacheTable           = 0x098ULL; // CacheData** indexed by slot
constexpr uint32_t kMaxProxyPropIndex          = 80U;      // 0x98 - 0x42 = 0x56 (86) bytes before kOffProxyCacheTable

// SequenceEntity offsets (vtable 0x14141C760, verified @ 0x1402343A0 & 0x140244B10):
constexpr size_t kOffSeqExternalTimePtr        = 0x058ULL; // float* live ExternalTime backing storage (non-null iff wired via PropertyConnection)
constexpr size_t kOffSeqCurrentTime            = 0x06CULL; // float m_currentTime

// ValueTrackingEntity offsets (vtable 0x141602930, verified @ 0x140AAFF30 & 0x140AB0BEB):
constexpr size_t kOffValTrackCurrentVal        = 0x030ULL; // float m_currentValue
constexpr size_t kOffValTrackOutCache          = 0x038ULL; // CacheData* Output (0xAC996E7A)

ru::NoDestruct<SafetyHookInline> g_driverPostPhysSyncHook{};
ru::NoDestruct<SafetyHookInline> g_lightPostPhysSyncHook{};

std::atomic<bool> g_seqUpdateSingleVerified{false};
std::atomic<bool> g_valTrackHelpersVerified{false};

using FnSpatialEntitySetRender = void(__fastcall*)(void* spatialEntity, bool renderable);
using FnDriverUpdateRuntime    = void(__fastcall*)(void* driverComp);
using FnProxyWriterFloatAssign = void(__fastcall*)(void* writer, const float* value);
using FnProxyWriterVec4Assign  = void(__fastcall*)(void* writer, const float* value4);
using FnCompFireEvent          = void(__fastcall*)(void* comp, uint32_t eventHash);
using FnSeqUpdateSingle        = void(__fastcall*)(void* seqEntity, float targetTime, float curTime, bool fireEvents);
using FnGetBusInfo             = void(__fastcall*)(void* entityBus, void* outBusInfo);
using FnValTrackGetTargetProp  = void*(__fastcall*)(void* entityData, void* outPropRef, const void* busInfo);
using FnPropGetPtr             = const void*(__fastcall*)(void* propRef, const void* typeInfo);

bool IsDriverComponentOnLocalCarSeh(void* driverComp, void* localCar) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(driverComp)) ||
        !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(localCar))) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(driverComp) != kVtClientAnimatedDriverComp) {
            return false;
        }
        const uintptr_t col = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(driverComp) + kOffCompCollectionPtr);
        if (!ru::seh::IsPlausibleUserPtr(col)) {
            return false;
        }
        void* ownerEntity = *reinterpret_cast<void* const*>(col);
        return ownerEntity == localCar;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

bool HideSingleDriverEntitySeh(
    uint8_t* driverEnt,
    DriverScanStats* ioStats,
    HiddenDriverEntry* outEntry) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(driverEnt)) || outEntry == nullptr) {
        return false;
    }
    __try {
        const uintptr_t entVt = *reinterpret_cast<const uintptr_t*>(driverEnt);
        const bool isStaticModel = (entVt == kVtClientStaticModelEntity || entVt == kVtClientLadderEntity);
        const uint8_t beforeVis = isStaticModel ? driverEnt[kOffStatModelVisFlags] : 0u;
        const uint32_t beforeFlags = *reinterpret_cast<const uint32_t*>(driverEnt + kOffEntityFlags);

        HiddenDriverEntry entry{};
        entry.driverEntity = driverEnt;
        entry.entityVtable = entVt;

        // 1. Primary path for ClientStaticModelEntity (char_driver.ebx / char_driver_harness.ebx / char_cop.ebx):
        //    Set bit 4 (0x10 = m_hidden) of [driverEnt + 0x102]. Checked at 0x14026ECD6 inside
        //    ClientStaticModelEntity::isVisible (0x14026ECD0), called every render pass by
        //    StaticModelProxy::cullCallback (0x140299BA0 @ 0x140299D0F) for main, shadow, and reflection views.
        if (isStaticModel && (beforeVis & kStatModelFlagHidden) == 0u) {
            driverEnt[kOffStatModelVisFlags] = static_cast<uint8_t>(beforeVis | kStatModelFlagHidden);
            entry.setStatModelHidden = 1u;
        }

        // 2. Native Frostbite SpatialEntity::setRenderable(entity, false) (0x14024DD00 -> 0x14024CB50):
        //    Clears Entity::m_flags bit 18 (0x40000) and unregisters from EntityWorld's spatial render scene
        //    (covers ClientStaticModelEntity AND any non-StaticModelEntity driver such as DynamicModel/Banger).
        if ((beforeFlags & kEntityFlagRenderable) != 0u) {
            auto setRenderable = reinterpret_cast<FnSpatialEntitySetRender>(kAddrSpatialEntitySetRender);
            setRenderable(driverEnt, false);
            entry.clearedRenderable = 1u;
        }

        const uint8_t afterVis = isStaticModel ? driverEnt[kOffStatModelVisFlags] : 0u;
        const uint32_t afterFlags = *reinterpret_cast<const uint32_t*>(driverEnt + kOffEntityFlags);

        if (ioStats != nullptr && ioStats->firstDriverVt == 0) {
            ioStats->firstDriverVt       = entVt;
            ioStats->firstVisFlagsBefore = beforeVis;
            ioStats->firstVisFlagsAfter  = afterVis;
            ioStats->firstEntFlagsBefore = beforeFlags;
            ioStats->firstEntFlagsAfter  = afterFlags;
        }

        const bool changed = (entry.setStatModelHidden != 0u) ||
                             (entry.clearedRenderable != 0u);
        if (changed) {
            *outEntry = entry;
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

bool VerifyHiddenDriverStillAlive(
    const HiddenDriverEntry& entry,
    void* const liveDrivers[kMaxHiddenDrivers],
    int liveDriverCount) noexcept {
    bool driverAlive = false;
    for (int d = 0; d < liveDriverCount; ++d) {
        if (liveDrivers[d] == entry.driverEntity) {
            driverAlive = true;
            break;
        }
    }
    if (!driverAlive || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entry.driverEntity))) {
        return false;
    }
    const uintptr_t entVt = *reinterpret_cast<const uintptr_t*>(entry.driverEntity);
    return entVt == entry.entityVtable;
}

bool RestoreSingleDriverSeh(
    const HiddenDriverEntry& e,
    void* const liveDrivers[kMaxHiddenDrivers],
    int liveDriverCount) noexcept {
    __try {
        if (!VerifyHiddenDriverStillAlive(e, liveDrivers, liveDriverCount)) {
            return false;
        }
        auto* driverEnt = static_cast<uint8_t*>(e.driverEntity);
        bool restoredAny = false;

        if (e.setStatModelHidden != 0u &&
            (e.entityVtable == kVtClientStaticModelEntity || e.entityVtable == kVtClientLadderEntity)) {
            driverEnt[kOffStatModelVisFlags] = static_cast<uint8_t>(
                driverEnt[kOffStatModelVisFlags] & static_cast<uint8_t>(~kStatModelFlagHidden));
            restoredAny = true;
        }

        if (e.clearedRenderable != 0u) {
            auto setRenderable = reinterpret_cast<FnSpatialEntitySetRender>(kAddrSpatialEntitySetRender);
            setRenderable(driverEnt, true);
            restoredAny = true;
        }
        return restoredAny;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

void FireLightOffWithSubComps(uint8_t* comp, uint32_t eventHash) noexcept {
    auto fireOff    = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOff);
    auto fireSubOff = reinterpret_cast<FnCompFireEvent>(kAddrSubCompFireEventOff);
    fireOff(comp, eventHash);

    auto* begin = *reinterpret_cast<uint8_t* const*>(comp + kOffLightSubCompBegin);
    auto* end   = *reinterpret_cast<uint8_t* const*>(comp + kOffLightSubCompEnd);
    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) &&
        end > begin && ((end - begin) % 0x10) == 0 && ((end - begin) / 0x10) <= 64) {
        for (uint8_t* it = begin; it < end; it += 0x10) {
            if (it[0x08] != 0) {
                void* sub = *reinterpret_cast<void* const*>(it);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(sub))) {
                    fireSubOff(sub, eventHash);
                }
            }
        }
    }
}

void SetHeadlightsEventRaw(uint8_t* lc, bool wantOn) noexcept {
    if (wantOn && lc[kOffLightFlagHeadlights] == 0u) {
        reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn)(lc, kEvHeadlightsOn);
        lc[kOffLightFlagHeadlights] = 1u;
    } else if (!wantOn && lc[kOffLightFlagHeadlights] != 0u) {
        FireLightOffWithSubComps(lc, kEvHeadlightsOff);
        lc[kOffLightFlagHeadlights] = 0u;
    }
}

void SetTailLightsEventRaw(uint8_t* lc, bool wantOn) noexcept {
    if (wantOn && lc[kOffLightFlagTailLights] == 0u) {
        reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn)(lc, kEvTailLightsOn);
        lc[kOffLightFlagTailLights] = 1u;
    } else if (!wantOn && lc[kOffLightFlagTailLights] != 0u) {
        FireLightOffWithSubComps(lc, kEvTailLightsOff);
        lc[kOffLightFlagTailLights] = 0u;
    }
}

void SetBrakeLightsEventRaw(uint8_t* lc, bool wantOn) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    if (wantOn && lc[kOffLightFlagBrakeLights] == 0u) {
        fireOn(lc, kEvBrakeLightsOn);
        fireOn(lc, kEvBrakeLightsLeftOn);
        fireOn(lc, kEvBrakeLightsRightOn);
        lc[kOffLightFlagBrakeLights] = 1u;
    } else if (!wantOn && lc[kOffLightFlagBrakeLights] != 0u) {
        fireOn(lc, kEvBrakeLightsOff);
        fireOn(lc, kEvBrakeLightsLeftOff);
        fireOn(lc, kEvBrakeLightsRightOff);
        lc[kOffLightFlagBrakeLights] = 0u;
    }
}

void SetReverseFlaresEventRaw(uint8_t* lc, bool wantL, bool wantR) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    if (wantL && lc[kOffLightFlagReverseL] == 0u) {
        fireOn(lc, kEvReverseFlareLeftOn);
        lc[kOffLightFlagReverseL] = 1u;
    } else if (!wantL && lc[kOffLightFlagReverseL] != 0u) {
        fireOn(lc, kEvReverseFlareLeftOff);
        lc[kOffLightFlagReverseL] = 0u;
    }
    if (wantR && lc[kOffLightFlagReverseR] == 0u) {
        fireOn(lc, kEvReverseFlareRightOn);
        lc[kOffLightFlagReverseR] = 1u;
    } else if (!wantR && lc[kOffLightFlagReverseR] != 0u) {
        fireOn(lc, kEvReverseFlareRightOff);
        lc[kOffLightFlagReverseR] = 0u;
    }
}

void SetSirenBarEventRaw(uint8_t* lc, int idx, bool wantOn) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    uint8_t& flag = lc[kOffLightFlagSirenBarBase + static_cast<size_t>(idx)];
    if (wantOn && flag == 0u) {
        fireOn(lc, kEvSirenBarOn[idx]);
        flag = 1u;
    } else if (!wantOn && flag != 0u) {
        fireOn(lc, kEvSirenBarOff[idx]);
        flag = 0u;
    }
}

void SetSirenBlinkersEventRaw(uint8_t* lc, bool wantL, bool wantR) noexcept {
    auto fireOn = reinterpret_cast<FnCompFireEvent>(kAddrCompFireEventOn);
    if (wantL && lc[kOffLightFlagSirenBlinkerL] == 0u) {
        fireOn(lc, kEvSirenBlinkerLOn);
        lc[kOffLightFlagSirenBlinkerL] = 1u;
    } else if (!wantL && lc[kOffLightFlagSirenBlinkerL] != 0u) {
        fireOn(lc, kEvSirenBlinkerLOff);
        lc[kOffLightFlagSirenBlinkerL] = 0u;
    }
    if (wantR && lc[kOffLightFlagSirenBlinkerR] == 0u) {
        fireOn(lc, kEvSirenBlinkerROn);
        lc[kOffLightFlagSirenBlinkerR] = 1u;
    } else if (!wantR && lc[kOffLightFlagSirenBlinkerR] != 0u) {
        fireOn(lc, kEvSirenBlinkerROff);
        lc[kOffLightFlagSirenBlinkerR] = 0u;
    }
}

void RunLiveLightPostPhysicsSyncSeh(
    void* self,
    const fb::UpdateInfo* updateInfo,
    void* player,
    int hm,
    int bm,
    int zm,
    int sm) noexcept {
    __try {
        auto* lc = static_cast<uint8_t*>(self);
        const uint8_t origHeadIn    = lc[kOffLightInputHeadlights];
        const uint8_t origTailIn    = lc[kOffLightInputTailLights];
        const uint8_t prevIsBraking = lc[kOffLightIsBraking];
        uint8_t* copComp            = *reinterpret_cast<uint8_t* const*>(lc + kOffLightCopComponent);
        const bool hasCop           = ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(copComp));
        const uint8_t origCopSiren  = hasCop ? copComp[kOffCopSirensActive] : 0u;

        // Pre-orig: feed overridden inputs directly into vanilla postPhysicsSync so untouched
        // Auto channels keep running natively and Cop Sirens = On runs real live strobing.
        if (hm == 1) {
            lc[kOffLightInputHeadlights] = 1u;
        } else if (hm == 2) {
            lc[kOffLightInputHeadlights] = 0u;
        }

        if (hasCop) {
            if (sm == 1) {
                copComp[kOffCopSirensActive] = 1u;
            } else if (sm == 2) {
                copComp[kOffCopSirensActive] = 0u;
            }
        }

        const bool maskBrakes        = (bm != 0);
        const uint8_t savedTailFlag  = lc[kOffLightFlagTailLights];
        const uint8_t savedBrakeFlag = lc[kOffLightFlagBrakeLights];
        if (bm == 1) {
            lc[kOffLightInputTailLights] = 0u;
            lc[kOffLightFlagTailLights]  = 0u;
            lc[kOffLightFlagBrakeLights] = prevIsBraking;
        } else if (bm == 2) {
            const uint8_t desiredTailIn  = (hm == 2) ? 0u : ((hm == 1) ? 1u : origTailIn);
            lc[kOffLightInputTailLights] = desiredTailIn;
            lc[kOffLightFlagTailLights]  = (desiredTailIn != 0u && prevIsBraking == 0u) ? 1u : 0u;
            lc[kOffLightFlagBrakeLights] = prevIsBraking;
        } else if (hm == 2) {
            lc[kOffLightInputTailLights] = 0u;
        } else if (hm == 1) {
            lc[kOffLightInputTailLights] = 1u;
        }

        g_lightPostPhysSyncHook->fastcall<void>(self, updateInfo, player);

        const uint8_t curIsBraking = lc[kOffLightIsBraking];

        // Restore transient input mutations so vanilla game state is never corrupted.
        lc[kOffLightInputHeadlights] = origHeadIn;
        lc[kOffLightInputTailLights] = (curIsBraking != prevIsBraking)
                                           ? ((curIsBraking != 0u) ? 0u : 1u)
                                           : origTailIn;
        if (hasCop) {
            copComp[kOffCopSirensActive] = origCopSiren;
        }

        // If physical braking did not change this tick, orig fired zero brake/tail events;
        // restore our tracked flags before reconciling forced brake/taillight state.
        if (maskBrakes && curIsBraking == prevIsBraking) {
            lc[kOffLightFlagTailLights]  = savedTailFlag;
            lc[kOffLightFlagBrakeLights] = savedBrakeFlag;
        }

        auto writeFloat = reinterpret_cast<FnProxyWriterFloatAssign>(kAddrProxyWriterFloatAssign);
        auto writeVec4  = reinterpret_cast<FnProxyWriterVec4Assign>(kAddrProxyWriterVec4Assign);

        if (hm == 2 || bm != 0) {
            alignas(16) float mainLights[4]{};
            std::memcpy(mainLights, lc + kOffLightMainWriter + 0x20u, 16);
            if (hm == 2) {
                mainLights[0] = -1.0f; // Defeat night shader (1 - TOD_Weather.x) + CarLightsMain.x
            }
            if (bm == 1) {
                mainLights[1] = 1.0f;
                mainLights[2] = 1.0f;
                const float fullBrake = 2.0f;
                writeFloat(lc + kOffLightTailBrakeWriter, &fullBrake);
                SetTailLightsEventRaw(lc, false);
                SetBrakeLightsEventRaw(lc, true);
            } else if (bm == 2) {
                mainLights[1] = 0.0f;
                mainLights[2] = 0.0f;
                const bool wantTail = (hm != 2) &&
                                      ((hm == 1) || (origTailIn != 0u) || (prevIsBraking != 0u) || (curIsBraking != 0u));
                const float tailVal = wantTail ? 0.25f : 0.0f;
                writeFloat(lc + kOffLightTailBrakeWriter, &tailVal);
                SetBrakeLightsEventRaw(lc, false);
                SetTailLightsEventRaw(lc, wantTail);
            }
            writeVec4(lc + kOffLightMainWriter, mainLights);
        }

        if (zm != 0) {
            alignas(16) float blinkers[4]{};
            std::memcpy(blinkers, lc + kOffLightBlinkersWriter + 0x20u, 16);
            const float hazVal = (zm == 1) ? 1.0f : 0.0f;
            blinkers[0] = hazVal;
            blinkers[1] = hazVal;
            writeVec4(lc + kOffLightBlinkersWriter, blinkers);
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

} // namespace

int CollectComponentsByVtableSeh(
    void* entity,
    uintptr_t expectedVtable,
    void* outComps[kMaxAeroComps],
    int maxComps) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entity)) || outComps == nullptr || maxComps <= 0) {
        return 0;
    }
    int found = 0;
    __try {
        auto* col = *reinterpret_cast<uint8_t* const*>(
            static_cast<const uint8_t*>(entity) + kOffEntityComponentCollection);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(col))) {
            return 0;
        }
        const uint8_t count = col[0x08];
        for (uint8_t i = 0; i < count && found < maxComps; ++i) {
            const uint8_t* entry = col + 0x10 + static_cast<size_t>(i) * 0x10;
            void* comp = *reinterpret_cast<void* const*>(entry + 0x08);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(comp))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(comp) == expectedVtable) {
                outComps[found++] = comp;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return found;
}

namespace {

void* ReadCarEntityBusSeh(void* car) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(car))) {
        return nullptr;
    }
    __try {
        const uintptr_t bus = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(car) + kOffSpatialEntityBus);
        return ru::seh::IsPlausibleUserPtr(bus) ? reinterpret_cast<void*>(bus) : nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return nullptr;
    }
}

float ReadAnimMaxWingMovementSeh(void* animComp) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(animComp))) {
        return 1.0f;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(animComp) != kVtClientAnimationComp) {
            return 1.0f;
        }
        const uintptr_t dataPtr = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(animComp) + kOffAnimData);
        if (!ru::seh::IsPlausibleUserPtr(dataPtr)) {
            return 1.0f;
        }
        float maxWing = 1.0f;
        std::memcpy(&maxWing, reinterpret_cast<const uint8_t*>(dataPtr) + kOffAnimDataMaxWingMovement, sizeof(float));
        if (!std::isfinite(maxWing) || maxWing <= 0.0f) {
            return 1.0f;
        }
        return (std::clamp)(maxWing, 0.0f, 1.0f);
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return 1.0f;
    }
}

int SnapshotVehicleValueTrackersSeh(void* carBus, AeroSnapshot* out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(carBus)) || out == nullptr) {
        return 0;
    }
    int count = 0;
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalClientValTrackUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return 0;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 4096) {
            return 0;
        }
        for (auto* it = begin; it < end && count < kMaxAeroTrackers; ++it) {
            auto* ent = static_cast<uint8_t*>(*it);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(ent))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(ent) != kVtValueTrackingEntity) {
                continue;
            }
            if (*reinterpret_cast<void* const*>(ent + kOffEntityBus) != carBus) {
                continue;
            }
            float curVal = 0.0f;
            std::memcpy(&curVal, ent + kOffValTrackCurrentVal, sizeof(float));
            out->trackerAddrs[count]      = reinterpret_cast<uintptr_t>(ent);
            out->trackerOrigValues[count] = std::isfinite(curVal) ? curVal : 0.0f;
            ++count;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    out->trackerCount = count;
    return count;
}

bool WriteAeroValuesToCompSeh(void* animComp, const float values[8]) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(animComp)) || values == nullptr) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uintptr_t*>(animComp) != kVtClientAnimationComp) {
            return false;
        }
        auto* compBytes = static_cast<uint8_t*>(animComp);
        // 1. Write all 8 backing floats (+0x2C8..+0x2E4) immediately.
        std::memcpy(compBytes + kOffAnimAeroBackingFloats, values, 8 * sizeof(float));

        // 2. Synchronously push all 8 ProxyPropertyWriter<float> outputs (+0x188..+0x2A0, stride 0x28)
        //    so downstream SequenceEntity::ExternalTime / MathOpEntity / ClampEntity receive them
        //    immediately even while Main::m_isPaused == true or EnableVehicleAndCamera == false.
        auto writeFloat = reinterpret_cast<FnProxyWriterFloatAssign>(kAddrProxyWriterFloatAssign);
        for (size_t i = 0; i < 8; ++i) {
            uint8_t* writer = compBytes + kOffAnimAeroWritersBase + i * kAnimAeroWriterStride;
            const uintptr_t proxySource = *reinterpret_cast<const uintptr_t*>(writer + 0x08);
            if (ru::seh::IsPlausibleUserPtr(proxySource)) {
                writeFloat(writer, &values[i]);
            } else {
                std::memcpy(writer + 0x18, &values[i], sizeof(float));
                void* cacheData = *reinterpret_cast<void* const*>(writer + 0x20);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(cacheData))) {
                    PublishFloatCacheData(cacheData, values[i]);
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
    // 3. Synchronize DriverAndAero's SideTable prev history immediately so unpausing never
    //    lerps back toward stale pre-Photo-Mode aero values.
    ru::interp::SyncActiveAeroHistory(animComp, values);
    return true;
}

int SyncVehicleValueTrackersSeh(void* carBus, const AeroSnapshot* restoreSnap) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(carBus))) {
        return 0;
    }
    if (restoreSnap == nullptr && !g_valTrackHelpersVerified.load(std::memory_order_acquire)) {
        return 0;
    }
    int updated = 0;
    __try {
        const uintptr_t updater = *reinterpret_cast<const uintptr_t*>(kGlobalClientValTrackUpdater);
        if (!ru::seh::IsPlausibleUserPtr(updater)) {
            return 0;
        }
        const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
        const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
        const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
            end <= begin || (end - begin) > 4096) {
            return 0;
        }
        auto getBusInfo = reinterpret_cast<FnGetBusInfo>(kAddrGetBusInfo);
        auto getTarget  = reinterpret_cast<FnValTrackGetTargetProp>(kAddrValTrackGetTargetProp);
        auto propGetPtr = reinterpret_cast<FnPropGetPtr>(kAddrPropGetPtr);

        for (auto* it = begin; it < end; ++it) {
            auto* ent = static_cast<uint8_t*>(*it);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(ent))) {
                continue;
            }
            if (*reinterpret_cast<const uintptr_t*>(ent) != kVtValueTrackingEntity) {
                continue;
            }
            if (*reinterpret_cast<void* const*>(ent + kOffEntityBus) != carBus) {
                continue;
            }

            float newVal = 0.0f;
            bool hasVal = false;
            if (restoreSnap != nullptr) {
                const uintptr_t entAddr = reinterpret_cast<uintptr_t>(ent);
                for (int i = 0; i < restoreSnap->trackerCount; ++i) {
                    if (restoreSnap->trackerAddrs[i] == entAddr) {
                        newVal = restoreSnap->trackerOrigValues[i];
                        hasVal = true;
                        break;
                    }
                }
            } else {
                void* entData = *reinterpret_cast<void* const*>(ent + kOffEntityData);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(entData))) {
                    uint8_t busInfo[32]{};
                    uint8_t propRef[16]{};
                    getBusInfo(carBus, busInfo);
                    void* refPtr = getTarget(entData, propRef, busInfo);
                    const void* valPtr = propGetPtr(refPtr, reinterpret_cast<const void*>(kTiFloat32));
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(valPtr))) {
                        std::memcpy(&newVal, valPtr, sizeof(float));
                        if (std::isfinite(newVal)) {
                            hasVal = true;
                        }
                    }
                }
            }

            if (!hasVal) {
                continue;
            }

            std::memcpy(ent + kOffValTrackCurrentVal, &newVal, sizeof(float));
            void* outCache = *reinterpret_cast<void* const*>(ent + kOffValTrackOutCache);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outCache))) {
                PublishFloatCacheData(outCache, newVal);
            }
            ++updated;
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return updated;
}

int PumpVehicleAeroSequencesSeh(void* carBus) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(carBus)) ||
        !g_seqUpdateSingleVerified.load(std::memory_order_acquire)) {
        return 0;
    }
    int updated = 0;
    __try {
        auto updateSingle = reinterpret_cast<FnSeqUpdateSingle>(kAddrSeqUpdateSingle);
        const auto* updaters = reinterpret_cast<const uintptr_t*>(kGlobalClientSeqUpdaters);
        for (int pass = 0; pass < 9; ++pass) {
            const uintptr_t updater = updaters[pass];
            if (!ru::seh::IsPlausibleUserPtr(updater)) {
                continue;
            }
            const auto* u8    = reinterpret_cast<const uint8_t*>(updater);
            const auto* begin = *reinterpret_cast<void* const* const*>(u8 + 0x18);
            const auto* end   = *reinterpret_cast<void* const* const*>(u8 + 0x20);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(begin)) ||
                end <= begin || (end - begin) > 4096) {
                continue;
            }
            for (auto* it = begin; it < end; ++it) {
                auto* seq = static_cast<uint8_t*>(*it);
                if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(seq))) {
                    continue;
                }
                if (*reinterpret_cast<const uintptr_t*>(seq) != kVtSequenceEntity) {
                    continue;
                }
                if (*reinterpret_cast<void* const*>(seq + kOffEntityBus) != carBus) {
                    continue;
                }
                const auto* extTimePtr = *reinterpret_cast<const float* const*>(seq + kOffSeqExternalTimePtr);
                if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(extTimePtr))) {
                    continue;
                }
                const float extTime = *extTimePtr;
                if (!std::isfinite(extTime)) {
                    continue;
                }
                float prevTime = 0.0f;
                std::memcpy(&prevTime, seq + kOffSeqCurrentTime, sizeof(float));
                if (!std::isfinite(prevTime)) {
                    prevTime = 0.0f;
                }
                // Passing curTime > targetTime forces SequenceEntity::updateSingle to reset track
                // cursors before evaluating *ExternalTime (0x14024116E..0x140241211), and
                // fireEvents=false prevents any stop-command or audio/gameplay event side effects.
                const float curTimeArg = (extTime <= prevTime) ? (prevTime + 1e-4f) : prevTime;
                updateSingle(seq, extTime, curTimeArg, false);
                ++updated;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
    return updated;
}

void BuildAeroValuesForMode(int aeroMode, float maxWing, float outValues[8]) noexcept {
    const float clampedMax = std::isfinite(maxWing) ? (std::clamp)(maxWing, 0.0f, 1.0f) : 1.0f;
    if (aeroMode == 1) {
        // Retracted: all 8 channels 0.0f
        for (int i = 0; i < 8; ++i) {
            outValues[i] = 0.0f;
        }
    } else if (aeroMode == 2) {
        // Deployed (High-Speed Wing Up, Airbrake Flat): respects per-car AnimationComponentData::MaxWingMovement
        // (0.50f on MP4-12C & Pagani Huayra where AirbrakeSimplePlusHighSpeed drives 0..0.5 wing, 0.5..1.0 airbrake).
        outValues[0] = clampedMax; // highSpeedWingMovement
        outValues[1] = 1.0f;       // highSpeedWingMovementSimple
        outValues[2] = 0.0f;       // airbrakeMovement
        outValues[3] = 0.0f;       // airbrakeMovementSimple
        outValues[4] = 1.0f;       // airbrakeSimplePlusHighSpeedSimple
        outValues[5] = clampedMax; // airbrakeSimplePlusHighSpeed
        outValues[6] = 1.0f;       // airbrakePlusHighSpeedSimple
        outValues[7] = clampedMax; // airbrakePlusHighSpeed
    } else {
        // Airbrake Full: full wing + full airbrake across all 8 channels.
        outValues[0] = clampedMax; // highSpeedWingMovement
        outValues[1] = 1.0f;       // highSpeedWingMovementSimple
        outValues[2] = 1.0f;       // airbrakeMovement
        outValues[3] = 1.0f;       // airbrakeMovementSimple
        outValues[4] = 1.0f;       // airbrakeSimplePlusHighSpeedSimple
        outValues[5] = 1.0f;       // airbrakeSimplePlusHighSpeed
        outValues[6] = 1.0f;       // airbrakePlusHighSpeedSimple
        outValues[7] = 1.0f;       // airbrakePlusHighSpeed
    }
}

// Live check for whether a ClientAnimationComponent ProxyPropertyWriter<float> slot has any
// outgoing Frostbite PropertyConnection (direct CacheData* at +0x20 populated by
// EntityBus::internalCreateFieldOverride 0x140152890 with createIfMissing=0, OR an active
// proxy target in IProxySource at +0x08 matching ProxyPropertyWriter<float>::assign 0x1407B72BD).
// Caller must invoke inside an SEH __try block.
bool IsAnimWriterConnectedRaw(const uint8_t* writer) noexcept {
    const uintptr_t directCache = *reinterpret_cast<const uintptr_t*>(writer + kOffWriterDirectCache);
    if (ru::seh::IsPlausibleUserPtr(directCache)) {
        return true;
    }

    const uintptr_t proxySource = *reinterpret_cast<const uintptr_t*>(writer + kOffWriterProxySource);
    if (!ru::seh::IsPlausibleUserPtr(proxySource)) {
        return false;
    }
    const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(proxySource + 0x00ULL);
    const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(proxySource + 0x08ULL);
    if (!ru::seh::IsPlausibleUserPtr(begin) || end <= begin || ((end - begin) % 0x10ULL) != 0ULL) {
        return false;
    }
    const size_t entryCount = static_cast<size_t>((end - begin) / 0x10ULL);
    if (entryCount > 256U) {
        return false;
    }
    const uint32_t propIdx = *reinterpret_cast<const uint32_t*>(writer + kOffWriterPropIndex);
    if (propIdx >= kMaxProxyPropIndex) {
        return false;
    }
    for (size_t i = 0; i < entryCount; ++i) {
        const uintptr_t entry = begin + i * 0x10ULL;
        if (*reinterpret_cast<const uint8_t*>(entry + 0x08ULL) == 0U) {
            continue;
        }
        const uintptr_t proxy = *reinterpret_cast<const uintptr_t*>(entry);
        if (!ru::seh::IsPlausibleUserPtr(proxy)) {
            continue;
        }
        const uint8_t slot = *reinterpret_cast<const uint8_t*>(proxy + kOffProxySlotMapBase + propIdx);
        if (slot == 0xFFU) {
            continue;
        }
        const uintptr_t cacheTable = *reinterpret_cast<const uintptr_t*>(proxy + kOffProxyCacheTable);
        if (!ru::seh::IsPlausibleUserPtr(cacheTable)) {
            continue;
        }
        const uintptr_t proxyCache = *reinterpret_cast<const uintptr_t*>(
            cacheTable + static_cast<uintptr_t>(slot) * sizeof(uintptr_t));
        if (ru::seh::IsPlausibleUserPtr(proxyCache)) {
            return true;
        }
    }
    return false;
}

bool TryDriverKeepAliveWhilePhotoModeSeh(void* driverComp) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(driverComp))) {
        return false;
    }
    __try {
        const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(
            static_cast<const uint8_t*>(driverComp) + kOffDriverWeakEntitySlot);
        if (ru::seh::IsPlausibleUserPtr(weakSlot) && *reinterpret_cast<const uintptr_t*>(weakSlot) != 0) {
            // Driver is already spawned: keep runtime parameters updated without running the
            // 15.8m camera distance-cull branch so telephoto Photo Mode shots never hide the driver.
            auto updateRuntime = reinterpret_cast<FnDriverUpdateRuntime>(kAddrDriverUpdateRuntimeParam);
            updateRuntime(driverComp);
            return true;
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

void __fastcall Hooked_Driver_OnPostPhysicsUpdateSync(
    void* self,
    const fb::UpdateInfo* updateInfo,
    void* player) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    if (g_worldActive.load(std::memory_order_acquire)) {
        if (!g_showDriverDesired.load(std::memory_order_acquire)) {
            void* localCar = GetLocalPlayerVehicleSeh();
            if (IsDriverComponentOnLocalCarSeh(self, localCar)) {
                // Suppress driver spawn/cull strictly on the local player's vehicle while hidden.
                return;
            }
            // Let AI cops/racers and remote human players run normally.
            g_driverPostPhysSyncHook->fastcall<void>(self, updateInfo, player);
            return;
        }
        // When Drivers == ON in unpaused/live Photo Mode, prevent >15.8m telephoto distance culling
        // on already-spawned drivers.
        if (TryDriverKeepAliveWhilePhotoModeSeh(self)) {
            return;
        }
    }

    g_driverPostPhysSyncHook->fastcall<void>(self, updateInfo, player);
}

void __fastcall Hooked_Light_OnPostPhysicsUpdateSync(
    void* self,
    const fb::UpdateInfo* updateInfo,
    void* player) {
    WorldHookCallGuard guard(g_worldActiveHookCalls);

    if (g_worldActive.load(std::memory_order_acquire) &&
        g_anyLightOverrideActive.load(std::memory_order_acquire) &&
        reinterpret_cast<uintptr_t>(self) == g_stagedLightCompAddr.load(std::memory_order_acquire)) {
        const int hm = g_liveHeadlightsMode.load(std::memory_order_acquire);
        const int bm = g_liveBrakeLightsMode.load(std::memory_order_acquire);
        const int zm = g_liveHazardsMode.load(std::memory_order_acquire);
        const int sm = g_liveSirensMode.load(std::memory_order_acquire);
        RunLiveLightPostPhysicsSyncSeh(self, updateInfo, player, hm, bm, zm, sm);
        return;
    }

    g_lightPostPhysSyncHook->fastcall<void>(self, updateInfo, player);
}

} // namespace

// ============================================================================
// Vehicle Staging State Definitions
// ============================================================================

std::atomic<bool> g_showDriverDesired{true};
std::atomic<bool>      g_anyLightOverrideActive{false};
std::atomic<uintptr_t> g_stagedLightCompAddr{0};
std::atomic<int>       g_liveHeadlightsMode{0};
std::atomic<int>       g_liveBrakeLightsMode{0};
std::atomic<int>       g_liveHazardsMode{0};
std::atomic<int>       g_liveSirensMode{0};
std::atomic<bool>  g_loggedDriverHideOnce{false};

// ============================================================================
// Vehicle Staging Helpers (Internal Linkage via world_detail)
// ============================================================================

int CollectLocalPlayerDriversSeh(
    void* outDrivers[kMaxHiddenDrivers],
    int* outHasLocalVehicle,
    int* outDriverCompCount) noexcept {
    void* localCar = GetLocalPlayerVehicleSeh();
    if (outHasLocalVehicle != nullptr) {
        *outHasLocalVehicle = (localCar != nullptr) ? 1 : 0;
    }
    int driverCompCount = 0;
    int driverCount = 0;

    if (localCar != nullptr) {
        __try {
            auto* col = *reinterpret_cast<uint8_t* const*>(
                static_cast<const uint8_t*>(localCar) + kOffEntityComponentCollection);
            if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(col))) {
                const uint8_t compCount = col[0x08];
                for (uint8_t i = 0; i < compCount && driverCount < kMaxHiddenDrivers; ++i) {
                    void* comp = *reinterpret_cast<void* const*>(
                        col + 0x10 + static_cast<size_t>(i) * 0x10 + 0x08);
                    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(comp))) {
                        continue;
                    }
                    if (*reinterpret_cast<const uintptr_t*>(comp) != kVtClientAnimatedDriverComp) {
                        continue;
                    }
                    ++driverCompCount;
                    const uintptr_t weakSlot = *reinterpret_cast<const uintptr_t*>(
                        static_cast<const uint8_t*>(comp) + kOffDriverWeakEntitySlot);
                    if (!ru::seh::IsPlausibleUserPtr(weakSlot)) {
                        continue;
                    }
                    const uintptr_t weakToken = *reinterpret_cast<const uintptr_t*>(weakSlot);
                    if (weakToken < 8ULL || !ru::seh::IsPlausibleUserPtr(weakToken - 8ULL)) {
                        continue;
                    }
                    void* driverEnt = reinterpret_cast<void*>(weakToken - 8ULL);
                    bool duplicate = false;
                    for (int d = 0; d < driverCount; ++d) {
                        if (outDrivers[d] == driverEnt) {
                            duplicate = true;
                            break;
                        }
                    }
                    if (!duplicate) {
                        outDrivers[driverCount++] = driverEnt;
                    }
                }
            }
        } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        }
    }
    if (outDriverCompCount != nullptr) {
        *outDriverCompCount = driverCompCount;
    }
    return driverCount;
}

int HideCollectedDriversSeh(
    void* const drivers[kMaxHiddenDrivers],
    int driverCount,
    int hasLocalVehicle,
    int driverCompCount,
    HiddenDriverEntry outEntries[kMaxHiddenDrivers],
    DriverScanStats* outStats,
    int maxToHide) noexcept {
    DriverScanStats stats{};
    stats.hasLocalVehicle   = hasLocalVehicle;
    stats.driverCompCount   = driverCompCount;
    stats.driverEntityCount = driverCount;

    const int limit = (std::min)(maxToHide, kMaxHiddenDrivers);
    int hiddenCount = 0;
    if (limit > 0) {
        for (int di = 0; di < stats.driverEntityCount && hiddenCount < limit; ++di) {
            HiddenDriverEntry entry{};
            if (HideSingleDriverEntitySeh(
                    static_cast<uint8_t*>(drivers[di]),
                    &stats,
                    &entry)) {
                outEntries[hiddenCount++] = entry;
            }
        }
    }
    stats.newlyHiddenCount = hiddenCount;
    if (outStats != nullptr) {
        *outStats = stats;
    }
    return hiddenCount;
}

int PruneStaleHiddenDriversSeh(
    HiddenDriverEntry entries[kMaxHiddenDrivers],
    int count,
    void* const liveDrivers[kMaxHiddenDrivers],
    int liveDriverCount) noexcept {
    int kept = 0;
    __try {
        for (int i = 0; i < count && i < kMaxHiddenDrivers; ++i) {
            if (VerifyHiddenDriverStillAlive(entries[i], liveDrivers, liveDriverCount)) {
                if (kept != i) {
                    entries[kept] = entries[i];
                }
                ++kept;
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return kept;
    }
    return kept;
}

int RestoreAllDriversSeh(
    const HiddenDriverEntry entries[kMaxHiddenDrivers],
    int count,
    int* outLiveDriverCount) noexcept {
    if (outLiveDriverCount != nullptr) {
        *outLiveDriverCount = 0;
    }
    if (count <= 0) {
        return 0;
    }
    void* liveDrivers[kMaxHiddenDrivers]{};
    const int liveDriverCount = CollectLocalPlayerDriversSeh(
        liveDrivers, nullptr, nullptr);
    if (outLiveDriverCount != nullptr) {
        *outLiveDriverCount = liveDriverCount;
    }
    if (liveDriverCount <= 0) {
        return 0;
    }

    int restored = 0;
    for (int idx = 0; idx < count; ++idx) {
        if (RestoreSingleDriverSeh(entries[idx], liveDrivers, liveDriverCount)) {
            ++restored;
        }
    }
    return restored;
}

bool SnapshotLightsSeh(void* car, LightSnapshot* out) noexcept {
    void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
    if (lightComp == nullptr || out == nullptr) {
        return false;
    }
    __try {
        auto* lc = static_cast<uint8_t*>(lightComp);
        out->vehicleAddr        = reinterpret_cast<uintptr_t>(car);
        out->lightCompAddr      = reinterpret_cast<uintptr_t>(lightComp);
        std::memcpy(&out->tailBrakeIntensity, lc + kOffLightTailBrakeWriter + 0x18u, sizeof(float));
        std::memcpy(out->carLightsMain,       lc + kOffLightMainWriter      + 0x20u, 16);
        std::memcpy(out->carLightsBlinkers,   lc + kOffLightBlinkersWriter  + 0x20u, 16);
        std::memcpy(out->sirens,              lc + kOffLightSirensWriter    + 0x20u, 16);
        std::memcpy(out->onOff,               lc + kOffLightOnOffWriter     + 0x20u, 16);
        out->inputHeadlights   = lc[kOffLightInputHeadlights];
        out->inputTailLights   = lc[kOffLightInputTailLights];
        out->isBraking         = lc[kOffLightIsBraking];
        uint8_t* copComp       = *reinterpret_cast<uint8_t* const*>(lc + kOffLightCopComponent);
        out->copSirensActive   = ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(copComp))
                                     ? copComp[kOffCopSirensActive]
                                     : 0u;
        out->flagHeadlights    = lc[kOffLightFlagHeadlights];
        out->flagTailLights    = lc[kOffLightFlagTailLights];
        out->flagBrakeLights   = lc[kOffLightFlagBrakeLights];
        out->flagReverseL      = lc[kOffLightFlagReverseL];
        out->flagReverseR      = lc[kOffLightFlagReverseR];
        for (int i = 0; i < 4; ++i) {
            out->flagSirenBar[i] = lc[kOffLightFlagSirenBarBase + static_cast<size_t>(i)];
        }
        out->flagSirenBlinkerR = lc[kOffLightFlagSirenBlinkerR];
        out->flagSirenBlinkerL = lc[kOffLightFlagSirenBlinkerL];
        out->valid = true;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        out->valid = false;
        return false;
    }
}

void ApplyLightsToCompSeh(
    uint8_t* lc,
    const LightSnapshot* snap,
    const PhotoModeWorldState* st,
    const PhotoModeWorldState* prevSt,
    bool restoreOnly) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(lc)) || snap == nullptr || !snap->valid) {
        return;
    }
    __try {
        auto writeFloat = reinterpret_cast<FnProxyWriterFloatAssign>(kAddrProxyWriterFloatAssign);
        auto writeVec4  = reinterpret_cast<FnProxyWriterVec4Assign>(kAddrProxyWriterVec4Assign);

        float tailBrake = 0.0f;
        alignas(16) float mainLights[4]{};
        alignas(16) float blinkers[4]{};
        alignas(16) float sirens[4]{};
        alignas(16) float onOff[4]{};

        if (restoreOnly || st == nullptr) {
            tailBrake = snap->tailBrakeIntensity;
            std::memcpy(mainLights, snap->carLightsMain,     16);
            std::memcpy(blinkers,   snap->carLightsBlinkers, 16);
            std::memcpy(sirens,     snap->sirens,            16);
            std::memcpy(onOff,      snap->onOff,             16);

            writeFloat(lc + kOffLightTailBrakeWriter, &tailBrake);
            writeVec4(lc + kOffLightMainWriter,       mainLights);
            writeVec4(lc + kOffLightBlinkersWriter,   blinkers);
            writeVec4(lc + kOffLightSirensWriter,     sirens);
            writeVec4(lc + kOffLightOnOffWriter,      onOff);

            SetHeadlightsEventRaw(lc, snap->flagHeadlights != 0u);
            SetTailLightsEventRaw(lc, snap->flagTailLights != 0u);
            SetBrakeLightsEventRaw(lc, snap->flagBrakeLights != 0u);
            SetReverseFlaresEventRaw(lc, snap->flagReverseL != 0u, snap->flagReverseR != 0u);
            for (int i = 0; i < 4; ++i) {
                SetSirenBarEventRaw(lc, i, snap->flagSirenBar[i] != 0u);
            }
            SetSirenBlinkersEventRaw(lc, snap->flagSirenBlinkerL != 0u, snap->flagSirenBlinkerR != 0u);

            lc[kOffLightInputHeadlights] = snap->inputHeadlights;
            lc[kOffLightInputTailLights] = snap->inputTailLights;
            lc[kOffLightIsBraking]       = snap->isBraking;
            return;
        }

        // Start from the component's current live state so untouched Auto channels
        // are never overwritten with stale entry-time snapshots in Live mode.
        std::memcpy(&tailBrake, lc + kOffLightTailBrakeWriter + 0x18u, sizeof(float));
        std::memcpy(mainLights, lc + kOffLightMainWriter      + 0x20u, 16);
        std::memcpy(blinkers,   lc + kOffLightBlinkersWriter  + 0x20u, 16);
        std::memcpy(sirens,     lc + kOffLightSirensWriter    + 0x20u, 16);
        std::memcpy(onOff,      lc + kOffLightOnOffWriter     + 0x20u, 16);

        bool wantHeadlights    = (lc[kOffLightFlagHeadlights] != 0u);
        bool wantTailLights    = (lc[kOffLightFlagTailLights] != 0u);
        bool wantBrakes        = (lc[kOffLightFlagBrakeLights] != 0u);
        bool wantRevL          = (lc[kOffLightFlagReverseL] != 0u);
        bool wantRevR          = (lc[kOffLightFlagReverseR] != 0u);
        bool wantSirenBar[4]{};
        for (int i = 0; i < 4; ++i) {
            wantSirenBar[i] = (lc[kOffLightFlagSirenBarBase + static_cast<size_t>(i)] != 0u);
        }
        bool wantSirenBlinkerL = (lc[kOffLightFlagSirenBlinkerL] != 0u);
        bool wantSirenBlinkerR = (lc[kOffLightFlagSirenBlinkerR] != 0u);

        const bool headReturnedAuto  = (prevSt != nullptr && prevSt->headlightsMode != 0 && st->headlightsMode == 0);
        const bool brakeReturnedAuto = (prevSt != nullptr && prevSt->brakeLightsMode != 0 && st->brakeLightsMode == 0);
        const bool hazReturnedAuto   = (prevSt != nullptr && prevSt->hazardsMode != 0 && st->hazardsMode == 0);
        const bool sirenReturnedAuto = (prevSt != nullptr && prevSt->sirensMode != 0 && st->sirensMode == 0);

        if (headReturnedAuto) {
            wantHeadlights = (snap->flagHeadlights != 0u);
            mainLights[0]  = snap->carLightsMain[0];
        }
        if (brakeReturnedAuto) {
            wantBrakes     = (snap->flagBrakeLights != 0u);
            wantTailLights = (snap->flagTailLights != 0u);
            mainLights[1]  = snap->carLightsMain[1];
            mainLights[2]  = snap->carLightsMain[2];
            tailBrake      = snap->tailBrakeIntensity;
        }
        if (hazReturnedAuto) {
            blinkers[0] = snap->carLightsBlinkers[0];
            blinkers[1] = snap->carLightsBlinkers[1];
        }

        const bool isCop = ru::seh::IsPlausibleUserPtr(
            reinterpret_cast<uintptr_t>(*reinterpret_cast<void* const*>(lc + kOffLightCopComponent)));
        if (isCop && sirenReturnedAuto) {
            std::memcpy(sirens, snap->sirens, 16);
            std::memcpy(onOff,  snap->onOff,  16);
            for (int i = 0; i < 4; ++i) {
                wantSirenBar[i] = (snap->flagSirenBar[i] != 0u);
            }
            wantSirenBlinkerL = (snap->flagSirenBlinkerL != 0u);
            wantSirenBlinkerR = (snap->flagSirenBlinkerR != 0u);
            if (st->hazardsMode == 0) {
                blinkers[0] = snap->carLightsBlinkers[0];
                blinkers[1] = snap->carLightsBlinkers[1];
            }
            if (snap->copSirensActive != 0u) {
                blinkers[2] = snap->carLightsBlinkers[2];
                blinkers[3] = snap->carLightsBlinkers[3];
                wantRevL    = (snap->flagReverseL != 0u);
                wantRevR    = (snap->flagReverseR != 0u);
            }
        }

        // 1. Headlights (CS_Light_High computes saturate((1 - TOD_Weather.x) + CarLightsMain.x),
        //    so -1.0f cleanly turns off emissives at both Day and Night, and +1.0f forces them on).
        if (st->headlightsMode == 1) {
            wantHeadlights = true;
            mainLights[0]  = 1.0f;
        } else if (st->headlightsMode == 2) {
            wantHeadlights = false;
            mainLights[0]  = -1.0f;
        }

        // 2. Brake Lights & Running Taillights (CarLightsMain.y = Left Brake, .z = Right Brake;
        //    +0x33A = BrakeLights_*_Start/Stop, +0x339 = TailLights_Start/Stop).
        if (st->brakeLightsMode == 1) {
            wantBrakes     = true;
            wantTailLights = false;
            mainLights[1]  = 1.0f;
            mainLights[2]  = 1.0f;
            tailBrake      = 2.0f; // Full brake intensity (verified @ 0x1408215D0)
        } else if (st->brakeLightsMode == 2) {
            wantBrakes    = false;
            mainLights[1] = 0.0f;
            mainLights[2] = 0.0f;
            if (st->headlightsMode == 2) {
                wantTailLights = false;
                tailBrake      = 0.0f;
            } else {
                wantTailLights = (st->headlightsMode == 1) ||
                                 (snap->flagTailLights != 0u) ||
                                 (snap->inputTailLights != 0u) ||
                                 (snap->flagBrakeLights != 0u);
                tailBrake = wantTailLights ? 0.25f : 0.0f;
            }
        } else {
            // Brake Lights = Auto: keep running taillights consistent with Headlights override when not braking.
            if (wantBrakes) {
                wantTailLights = false;
                tailBrake      = 2.0f;
            } else if (st->headlightsMode == 1) {
                wantTailLights = true;
                if (tailBrake < 0.25f) {
                    tailBrake = 0.25f;
                }
            } else if (st->headlightsMode == 2) {
                wantTailLights = false;
                tailBrake      = 0.0f;
            } else if (headReturnedAuto) {
                wantTailLights = (snap->flagTailLights != 0u);
                tailBrake      = wantTailLights ? 0.25f : 0.0f;
            }
        }

        // 3. Cop Sirens (CS_CopLight_High computes intensity = (1 - RedBlueWhite.x/y) * 800.0,
        //    so RedBlueWhite (+0x240) = 0 gives full 800 HDR brightness and OnOff (+0x280) = 1 lights all 4 banks;
        //    plus all 4 dynamic roof lightbar event pairs (+0x33F..+0x342) and cop wig-wags (+0x343/+0x344)).
        if (isCop) {
            if (st->sirensMode == 1) {
                sirens[0] = 0.0f; sirens[1] = 0.0f; sirens[2] = 0.0f; sirens[3] = 0.0f;
                onOff[0]  = 1.0f; onOff[1]  = 1.0f; onOff[2]  = 1.0f; onOff[3]  = 1.0f;
                for (int i = 0; i < 4; ++i) {
                    wantSirenBar[i] = true;
                }
                wantSirenBlinkerL = true;
                wantSirenBlinkerR = true;
                if (st->hazardsMode == 0) {
                    blinkers[0] = 1.0f;
                    blinkers[1] = 1.0f;
                }
            } else if (st->sirensMode == 2) {
                sirens[0] = 0.0f; sirens[1] = 0.0f; sirens[2] = 0.0f; sirens[3] = 0.0f;
                onOff[0]  = 0.0f; onOff[1]  = 0.0f; onOff[2]  = 0.0f; onOff[3]  = 0.0f;
                for (int i = 0; i < 4; ++i) {
                    wantSirenBar[i] = false;
                }
                wantSirenBlinkerL = false;
                wantSirenBlinkerR = false;
                if (st->hazardsMode == 0) {
                    blinkers[0] = 0.0f;
                    blinkers[1] = 0.0f;
                }
                if (snap->copSirensActive != 0u) {
                    blinkers[2] = 0.0f;
                    blinkers[3] = 0.0f;
                    wantRevL    = false;
                    wantRevR    = false;
                }
            }
        }

        // 4. Hazard Lights (CS_Light_High: CarLightsBlinkers.x/.y = Left/Right amber blinkers;
        //    never touches .z/.w white reverse lights or Reverse_Flare events).
        if (st->hazardsMode == 1) {
            blinkers[0] = 1.0f;
            blinkers[1] = 1.0f;
        } else if (st->hazardsMode == 2) {
            blinkers[0] = 0.0f;
            blinkers[1] = 0.0f;
        }

        // Synchronously push emissive shader parameters via ProxyPropertyWriters.
        writeFloat(lc + kOffLightTailBrakeWriter, &tailBrake);
        writeVec4(lc + kOffLightMainWriter,       mainLights);
        writeVec4(lc + kOffLightBlinkersWriter,   blinkers);
        writeVec4(lc + kOffLightSirensWriter,     sirens);
        writeVec4(lc + kOffLightOnOffWriter,      onOff);

        // Toggle dynamic ClientSpotLightEntity / point light / flare component events cleanly.
        SetHeadlightsEventRaw(lc, wantHeadlights);
        SetTailLightsEventRaw(lc, wantTailLights);
        SetBrakeLightsEventRaw(lc, wantBrakes);
        SetReverseFlaresEventRaw(lc, wantRevL, wantRevR);
        for (int i = 0; i < 4; ++i) {
            SetSirenBarEventRaw(lc, i, wantSirenBar[i]);
        }
        SetSirenBlinkersEventRaw(lc, wantSirenBlinkerL, wantSirenBlinkerR);
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
    }
}

bool SnapshotAeroSeh(void* car, AeroSnapshot* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    *out = AeroSnapshot{};
    void* comps[kMaxAeroComps]{};
    const int compCount = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, comps, kMaxAeroComps);
    if (compCount <= 0) {
        return false;
    }
    void* carBus = ReadCarEntityBusSeh(car);
    __try {
        out->vehicleAddr    = reinterpret_cast<uintptr_t>(car);
        out->vehicleBusAddr = reinterpret_cast<uintptr_t>(carBus);
        out->compCount      = compCount;
        for (int i = 0; i < compCount; ++i) {
            out->animCompAddrs[i] = reinterpret_cast<uintptr_t>(comps[i]);
            std::memcpy(
                out->values[i],
                static_cast<const uint8_t*>(comps[i]) + kOffAnimAeroBackingFloats,
                sizeof(out->values[i]));
        }
        out->valid = true;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        *out = AeroSnapshot{};
        return false;
    }
    if (carBus != nullptr) {
        (void)SnapshotVehicleValueTrackersSeh(carBus, out);
    }
    return true;
}

void SetStagedAeroOverrides(void* const* comps, int count, bool active) noexcept {
    if (!active || comps == nullptr || count <= 0) {
        ru::interp::SetActiveAeroPhotoModeOverrides(nullptr, 0);
        return;
    }
    const int clamped = (count < kMaxAeroComps) ? count : kMaxAeroComps;
    ru::interp::SetActiveAeroPhotoModeOverrides(comps, static_cast<size_t>(clamped));
}

PlayerVehicleAeroCapabilities QueryCarAeroCapabilitiesSeh(void* car) noexcept {
    PlayerVehicleAeroCapabilities caps{};
    if (car == nullptr) {
        return caps;
    }
    void* comps[kMaxAeroComps]{};
    const int compCount = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, comps, kMaxAeroComps);
    if (compCount <= 0) {
        return caps;
    }
    __try {
        for (int c = 0; c < compCount; ++c) {
            const auto* compBytes = static_cast<const uint8_t*>(comps[c]);
            if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(compBytes)) ||
                *reinterpret_cast<const uintptr_t*>(compBytes) != kVtClientAnimationComp) {
                continue;
            }
            for (size_t ch = 0; ch < 8U; ++ch) {
                const uint8_t* writer = compBytes + kOffAnimAeroWritersBase + ch * kAnimAeroWriterStride;
                if (IsAnimWriterConnectedRaw(writer)) {
                    caps.hasActiveAero = true;
                    if (ch >= kAnimAeroFirstAirbrakeChannel) {
                        caps.hasAirbrake = true;
                    }
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return PlayerVehicleAeroCapabilities{};
    }
    return caps;
}

AeroApplyStats ApplyAeroModeToCar(void* car, int aeroMode) noexcept {
    AeroApplyStats stats{};
    const PlayerVehicleAeroCapabilities caps = QueryCarAeroCapabilitiesSeh(car);
    if (!caps.hasActiveAero) {
        SetStagedAeroOverrides(nullptr, 0, false);
        return stats;
    }
    const int effectiveMode = (aeroMode == 3 && !caps.hasAirbrake) ? 2 : aeroMode;

    void* comps[kMaxAeroComps]{};
    stats.compsFound = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, comps, kMaxAeroComps);
    if (stats.compsFound <= 0) {
        SetStagedAeroOverrides(nullptr, 0, false);
        return stats;
    }

    SetStagedAeroOverrides(comps, stats.compsFound, true);
    for (int i = 0; i < stats.compsFound; ++i) {
        const float maxWing = ReadAnimMaxWingMovementSeh(comps[i]);
        float vals[8]{};
        BuildAeroValuesForMode(effectiveMode, maxWing, vals);
        if (WriteAeroValuesToCompSeh(comps[i], vals)) {
            ++stats.compsUpdated;
        }
    }

    void* carBus = ReadCarEntityBusSeh(car);
    if (carBus != nullptr) {
        stats.trackersUpdated = SyncVehicleValueTrackersSeh(carBus, nullptr);
        stats.seqsUpdated     = PumpVehicleAeroSequencesSeh(carBus);
    }
    return stats;
}

AeroApplyStats RestoreAeroFromSnapshot(void* car, const AeroSnapshot& snap) noexcept {
    AeroApplyStats stats{};
    SetStagedAeroOverrides(nullptr, 0, false);
    if (!snap.valid || car == nullptr) {
        return stats;
    }

    void* liveComps[kMaxAeroComps]{};
    stats.compsFound = CollectComponentsByVtableSeh(car, kVtClientAnimationComp, liveComps, kMaxAeroComps);
    for (int i = 0; i < stats.compsFound; ++i) {
        const uintptr_t liveAddr = reinterpret_cast<uintptr_t>(liveComps[i]);
        for (int j = 0; j < snap.compCount; ++j) {
            if (snap.animCompAddrs[j] == liveAddr) {
                if (WriteAeroValuesToCompSeh(liveComps[i], snap.values[j])) {
                    ++stats.compsUpdated;
                }
                break;
            }
        }
    }

    void* carBus = ReadCarEntityBusSeh(car);
    if (carBus != nullptr && reinterpret_cast<uintptr_t>(carBus) == snap.vehicleBusAddr) {
        stats.trackersUpdated = SyncVehicleValueTrackersSeh(carBus, &snap);
        stats.seqsUpdated     = PumpVehicleAeroSequencesSeh(carBus);
    }
    return stats;
}

bool CheckIsCopVehicleSeh(void* car) noexcept {
    void* lightComp = FindComponentByVtableSeh(car, kVtClientRaceLightComp);
    if (lightComp == nullptr) {
        return false;
    }
    __try {
        return *reinterpret_cast<void* const*>(
            static_cast<const uint8_t*>(lightComp) + kOffLightCopComponent) != nullptr;
    } __except (ru::seh::RecordFaultFilter(g_entityWalkFault, GetExceptionCode())) {
        return false;
    }
}

VehicleHookInstallResult InstallVehicleHooks() noexcept {
    VehicleHookInstallResult res{};
    res.okDriver = ru::hooks::InstallInlineHookVerified(
        g_driverPostPhysSyncHook, kAddrDriverPostPhysSync, kAddrDriverPostPhysSyncEnd,
        kPrologueDriverPostPhysSync, sizeof(kPrologueDriverPostPhysSync),
        reinterpret_cast<void*>(&Hooked_Driver_OnPostPhysicsUpdateSync),
        "ClientAnimatedDriverComponent::onPostPhysicsUpdateSync");
    res.okLight = ru::hooks::InstallInlineHookVerified(
        g_lightPostPhysSyncHook, kAddrLightPostPhysSync, kAddrLightPostPhysSyncEnd,
        kPrologueLightPostPhysSync, sizeof(kPrologueLightPostPhysSync),
        reinterpret_cast<void*>(&Hooked_Light_OnPostPhysicsUpdateSync),
        "ClientRaceLightComponent::onPostPhysicsUpdateSync");
    return res;
}

bool VerifyVehicleSeqHelper() noexcept {
    const bool okSeq = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrSeqUpdateSingle, kAddrSeqUpdateSingleEnd, kPrologueSeqUpdateSingle,
        16, "SequenceEntity::updateSingle", false);
    g_seqUpdateSingleVerified.store(okSeq, std::memory_order_release);
    return okSeq;
}

bool VerifyVehicleValTrackHelpers() noexcept {
    const bool okValTrack =
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrGetBusInfo, kAddrGetBusInfoEnd, kPrologueGetBusInfo,
            16, "EntityBus::getBusInfo", false) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrValTrackGetTargetProp, kAddrValTrackGetTargetPropEnd, kPrologueValTrackGetTargetProp,
            16, "ValueTrackingEntityData::getTargetProp", false) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrPropGetPtr, kProloguePropGetPtr, sizeof(kProloguePropGetPtr),
            "PropGetPtr");
    g_valTrackHelpersVerified.store(okValTrack, std::memory_order_release);
    return okValTrack;
}

} // namespace ru::photomode::world_detail
