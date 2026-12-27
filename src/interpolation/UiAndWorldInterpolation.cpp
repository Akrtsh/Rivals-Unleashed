// SPDX-License-Identifier: MIT
#include "interpolation/UiAndWorldInterpolation.h"

#include "core/RuntimeState.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/SideTable.h"
#include "core/Time.h"
#include "frostbite/BlueprintPatcher.h"
#include "frostbite/EngineAddresses.h"
#include "frostbite/HavokPhysicsFix.h"
#include "frostbite/Types.h"
#include "interpolation/CameraInterpolation.h"
#include "interpolation/InterpCommon.h"
#include "interpolation/VehicleInterpolation.h"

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

namespace ru::interp {

namespace {

// ============================================================================
// 1. ClientUIScreenEffectEntity (Fixes 16-byte EntityBus Arena Buffer Overflow)
// ============================================================================

class CameraViewNative {
public:
    const fb::LinearTransform& getTransform() const { return m_transform; }

private:
    void** m_vftable;
    fb::LinearTransform m_transform; // 0x10
};

class CameraManagerNative {
public:
    CameraViewNative* getActiveCamera(uint32_t viewIndex) {
        using Fn = CameraViewNative*(__fastcall*)(CameraManagerNative*, uint32_t);
        return reinterpret_cast<Fn>(m_vftable[5])(this, viewIndex);
    }

private:
    void** m_vftable;
};

struct ScreenEffectVehicleNative {
    bool hasLocalPlayer() {
        using Fn = bool(__fastcall*)(ScreenEffectVehicleNative*);
        return reinterpret_cast<Fn>(0x1407BFCD0ULL)(this);
    }

    bool tryGetLinearVelocity(fb::Vec3& outVel) const {
        void* physicsEntity = *reinterpret_cast<void* const*>(reinterpret_cast<const char*>(this) + 0x3E8);
        if (!physicsEntity) {
            return false;
        }
        using Fn = const fb::Vec3*(__fastcall*)(void*);
        const fb::Vec3* v = reinterpret_cast<Fn>(0x1405444A0ULL)(physicsEntity);
        if (!v) {
            return false;
        }
        outVel = *v;
        return true;
    }

    float impulseMagnitude() {
        auto& writer = *reinterpret_cast<fb::ProxyPropertyWriter<float>*>(reinterpret_cast<char*>(this) + 0xA30);
        return writer.get();
    }

    fb::Vec3 impulseNormal() {
        auto& writer = *reinterpret_cast<fb::ProxyPropertyWriter<fb::Vec3>*>(reinterpret_cast<char*>(this) + 0xA60);
        return writer.get();
    }

    fb::Vec3 accelerationWorldSpace() const {
        return *reinterpret_cast<const fb::Vec3*>(reinterpret_cast<const char*>(this) + 0x2350);
    }

    float electrifiedAmount() const {
        return *reinterpret_cast<const float*>(reinterpret_cast<const char*>(this) + 0xDD0);
    }
};

struct CreationInfo;
class UIScreenEffectEntityData;
class EntityInitInfo;
class EntityDeinitInfo;

// Exact native 0x78-byte layout: NO extra fields appended, so Frostbite's 0x78 arena allocation is NEVER overflowed.
struct ScreenEffectEntityNative {
    void** m_vftable;                                      // 0x00
    char m_gap8[24];                                       // 0x08..0x20
    void* m_entityBus;                                     // 0x20
    void* m_data;                                          // 0x28
    char m_gap30[16];                                      // 0x30..0x40
    fb::PropertyWriter<fb::Vec3> m_velocity;               // 0x40
    fb::PropertyWriter<fb::Vec3> m_acceleration;           // 0x48
    fb::PropertyWriter<fb::Vec3> m_vehicleImpulse;         // 0x50
    fb::PropertyWriter<float> m_cameraAngularVelocityZ;    // 0x58
    void* m_vehicleProxy;                                  // 0x60
    bool m_isElectrified;                                  // 0x68
    float m_rotationZ;                                     // 0x6C
    float m_prevRotationZ;                                 // 0x70
    float m_prevDeltaTime;                                 // 0x74

    void update(const fb::UpdateInfo& info);
};
static_assert(sizeof(ScreenEffectEntityNative) == 0x78, "Unexpected native ClientUIScreenEffectEntity size");

struct alignas(16) ScreenEffectInterpState {
    fb::Vec3 prevVehicleVel{};
    fb::Vec3 currentVehicleVel{};
    fb::Vec3 prevVehicleAccel{};
    fb::Vec3 currentVehicleAccel{};
    float smoothedAngVelZ = 0.0f;
    bool simInitialized = false;
    bool rotInitialized = false;
};

ru::NoDestruct<ru::SideTable<ScreenEffectEntityNative, ScreenEffectInterpState>> g_screenEffectStates{};

ru::hooks::StripedCallCounter    g_activeUiWorldCalls{};

class ScreenEffectUpdaterProxy : public fb::SimpleUpdater<ScreenEffectEntityNative> {
public:
    void* dtorHook(uintptr_t flags) {
        ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
        using NativeDtorFn = void*(__fastcall*)(ScreenEffectUpdaterProxy*, uintptr_t);
        auto nativeDtor = reinterpret_cast<NativeDtorFn>(0x1407618E0ULL);
        fb::g_updateManagers[m_realm].manager[fb::UpdatePass_PostSim].removeUpdater(this);
        return nativeDtor(this, flags);
    }

    void postQueryUpdateHook(const fb::UpdateInfo& info, void* ctx) {
        ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
        fb::SimpleUpdater<ScreenEffectEntityNative>::postQueryUpdate(info, ctx);
    }

    void addToPass(fb::UpdatePass pass) {
        fb::g_updateManagers[m_realm].manager[pass].addUpdater(this);
    }
};

auto** const g_screenEffectUpdater = reinterpret_cast<ScreenEffectUpdaterProxy**>(0x141D996D0ULL);
auto** const g_cameraManagerPtr = reinterpret_cast<CameraManagerNative**>(0x141D0C7D0ULL);

constexpr uintptr_t kSlotScreenEffectOnDeinit           = 0x14159EB30ULL;
constexpr uintptr_t kSlotScreenEffectDtor               = 0x14159EAF0ULL;
constexpr uintptr_t kSlotScreenEffectUpdaterDtor        = 0x14159EBA0ULL;
constexpr uintptr_t kSlotScreenEffectUpdaterPostQuery   = 0x14159EBB0ULL;
constexpr uintptr_t kExpectedScreenEffectOnDeinit       = 0x14098BAB0ULL;
constexpr uintptr_t kExpectedScreenEffectDtor           = 0x140985760ULL;
constexpr uintptr_t kExpectedScreenEffectUpdaterDtor    = 0x1407618E0ULL;
constexpr uintptr_t kExpectedScreenEffectUpdaterPostQ   = 0x14098D780ULL;

using ScreenEffectOnDeinitFn = void(__fastcall*)(ScreenEffectEntityNative*, const EntityDeinitInfo&);
using ScreenEffectDtorFn = void*(__fastcall*)(ScreenEffectEntityNative*, uintptr_t);

ru::NoDestruct<SafetyHookInline> g_screenEffectCtorHook{};
ru::NoDestruct<SafetyHookInline> g_screenEffectOnInitHook{};
std::atomic<ScreenEffectOnDeinitFn> o_screenEffectOnDeinit{nullptr};
std::atomic<ScreenEffectDtorFn>     o_screenEffectDtor{nullptr};

ScreenEffectEntityNative* __fastcall Hooked_ScreenEffect_Ctor(
    ScreenEffectEntityNative* self,
    CreationInfo* info,
    const UIScreenEffectEntityData& data) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    ScreenEffectEntityNative* ret = *g_screenEffectCtorHook
        ? g_screenEffectCtorHook->call<
              ScreenEffectEntityNative*,
              ScreenEffectEntityNative*,
              CreationInfo*,
              const UIScreenEffectEntityData&>(self, info, data)
        : nullptr;
    if (ret) {
        ru::frostbite::NotifyEntityBus(ret->m_entityBus, &data);
        ret->m_rotationZ = 0.0f;
        ret->m_prevRotationZ = 0.0f;
        ret->m_prevDeltaTime = 1.0f / 30.0f;
        g_screenEffectStates->WithOrCreateMut(ret, [](ScreenEffectInterpState& st) {
            st = ScreenEffectInterpState{};
        });
    }
    return ret;
}

void __fastcall Hooked_ScreenEffect_OnInit(ScreenEffectEntityNative* self, const EntityInitInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    const bool isFirstInit = (*g_screenEffectUpdater == nullptr);
    if (*g_screenEffectOnInitHook) {
        g_screenEffectOnInitHook->call<void, ScreenEffectEntityNative*, const EntityInitInfo&>(self, info);
    }
    if (isFirstInit && *g_screenEffectUpdater != nullptr) {
        (*g_screenEffectUpdater)->addToPass(fb::UpdatePass_PostSim);
    }
}

void __fastcall Hooked_ScreenEffect_OnDeinit(ScreenEffectEntityNative* self, const EntityDeinitInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    (void)g_screenEffectStates->WithFoundMut(self, [](ScreenEffectInterpState& st) {
        st.simInitialized = false;
        st.rotInitialized = false;
    });
    if (const ScreenEffectOnDeinitFn orig = o_screenEffectOnDeinit.load(std::memory_order_acquire)) {
        orig(self, info);
    }
}

void CleanupScreenEffect(ScreenEffectEntityNative* self) {
    g_screenEffectStates->Erase(self);
}

using ScreenEffectDtorBridge = MiDtorBridge<
    ScreenEffectEntityNative,
    o_screenEffectDtor,
    g_activeUiWorldCalls,
    &CleanupScreenEffect>;

void ScreenEffectEntityNative::update(const fb::UpdateInfo& info) {
    if (!m_vehicleProxy) {
        return;
    }

    auto* vehicle = *reinterpret_cast<ScreenEffectVehicleNative**>(reinterpret_cast<char*>(m_vehicleProxy) + 0xB8);
    if (!vehicle || !vehicle->hasLocalPlayer()) {
        return;
    }

    if (!g_cameraManagerPtr || !*g_cameraManagerPtr) {
        return;
    }
    CameraViewNative* activeCamera = (*g_cameraManagerPtr)->getActiveCamera(0);
    if (!activeCamera) {
        return;
    }

    if (info.updatePass == fb::UpdatePass_PostSim) {
        fb::Vec3 curVel{};
        const bool hasVel = vehicle->tryGetLinearVelocity(curVel);
        const fb::Vec3 curAcc = hasVel ? vehicle->accelerationWorldSpace() : fb::Vec3{};
        g_screenEffectStates->WithOrCreateMut(this, [&](ScreenEffectInterpState& st) {
            if (!hasVel) {
                return;
            }
            if (!st.simInitialized) {
                st.prevVehicleVel = curVel;
                st.currentVehicleVel = curVel;
                st.prevVehicleAccel = curAcc;
                st.currentVehicleAccel = curAcc;
                st.simInitialized = true;
            } else {
                st.prevVehicleVel = st.currentVehicleVel;
                st.currentVehicleVel = curVel;
                st.prevVehicleAccel = st.currentVehicleAccel;
                st.currentVehicleAccel = curAcc;
            }
        });

        const bool prevIsElectrified = m_isElectrified;
        m_isElectrified = vehicle->electrifiedAmount() > 0.000001f;
        if (m_isElectrified != prevIsElectrified) {
            using FireEventFn = void(__fastcall*)(void*, void*, void*, int32_t);
            auto fireEvent = reinterpret_cast<FireEventFn>(ru::frostbite::kAddrEntityFireEvent);
            fireEvent(
                this,
                m_entityBus,
                m_data,
                prevIsElectrified ? static_cast<int32_t>(0x8CD5957B) : static_cast<int32_t>(0x8CB26B33));
        }
    }

    if (info.updatePass != fb::UpdatePass_PostFrame) {
        return;
    }

    if (ru::state::IsSimulationPaused()) {
        return;
    }

    // ClientLevel::postFrameUpdate (0x140281B85) runs before ClientCameraViewManager::postFrameUpdate
    // (0x140281C46), so activeCamera->getTransform() is still 1 render frame behind info.interpolationFactor.
    // Rotating current-t vehicle velocity by a 1-frame-stale camera injects |V| * omega * dt_frame lateral
    // velocity jitter (~3-6 px horizontal HUD snap on 30 Hz sim-tick frames) and shifts getRotationZ()
    // onto the previous frame's dt. Evaluate the active CinebotCamera at the exact same t first.
    const float t = fb::clamp(info.interpolationFactor, 0.0f, 1.0f);
    fb::LinearTransform cameraTransform = activeCamera->getTransform();
    (void)TryEvaluateInterpolatedCameraTransform(activeCamera, t, cameraTransform);

    ScreenEffectInterpState snapshot{};
    (void)g_screenEffectStates->WithFoundConst(this, [&snapshot](const ScreenEffectInterpState& st) {
        snapshot = st;
    });

    if (snapshot.simInitialized) {
        const fb::Vec3 lerpVel = fb::LerpVec3(snapshot.prevVehicleVel, snapshot.currentVehicleVel, t);
        m_velocity = fb::invRotate(lerpVel, cameraTransform);

        const fb::Vec3 lerpAccel = fb::LerpVec3(snapshot.prevVehicleAccel, snapshot.currentVehicleAccel, t);
        m_acceleration = fb::invRotate(lerpAccel, cameraTransform);
    }

    const fb::Vec3 normal = vehicle->impulseNormal();
    const float mag = vehicle->impulseMagnitude();
    m_vehicleImpulse = fb::Vec3(normal.x * mag, normal.y * mag, normal.z * mag);

    {
        using GetRotationZFn = float(__fastcall*)(const fb::LinearTransform*);
        auto getRotationZ = reinterpret_cast<GetRotationZFn>(0x1402AEC20ULL);
        const float rotationZ = getRotationZ(&cameraTransform);

        // Wrap per-frame heading delta into [-pi, pi] to prevent +/-180 deg discontinuity spikes,
        // and exponentially smooth over a constant 1/30 s time horizon (~66.7 ms settle, matching
        // vanilla 30 FPS 2-frame differentiation without amplifying angular jitter at 60-240 FPS).
        constexpr float kTwoPi = 6.283185307179586f;
        const float dt = (std::isfinite(info.deltaTime) && info.deltaTime > 1e-5f)
                             ? info.deltaTime
                             : 0.0f;
        const float deltaRot   = (dt > 0.0f) ? std::remainder(rotationZ - m_rotationZ, kTwoPi) : 0.0f;
        const float instAngVel = (dt > 0.0f) ? (deltaRot / dt) : 0.0f;
        const float alpha      = (dt > 0.0f) ? (1.0f - std::exp(-dt * 30.0f)) : 0.0f;

        bool wasRotInit = false;
        float outSmoothedAngVelZ = 0.0f;
        g_screenEffectStates->WithOrCreateMut(this, [&](ScreenEffectInterpState& st) {
            wasRotInit = st.rotInitialized;
            if (!st.rotInitialized) {
                st.smoothedAngVelZ = 0.0f;
                st.rotInitialized = true;
                outSmoothedAngVelZ = 0.0f;
            } else if (dt > 0.0f) {
                const float prevSmoothed = std::isfinite(st.smoothedAngVelZ) ? st.smoothedAngVelZ : 0.0f;
                const float smoothed     = prevSmoothed + (instAngVel - prevSmoothed) * alpha;
                st.smoothedAngVelZ       = std::isfinite(smoothed) ? smoothed : 0.0f;
                outSmoothedAngVelZ       = st.smoothedAngVelZ;
            }
        });

        if (!wasRotInit) {
            m_rotationZ = rotationZ;
            m_prevRotationZ = rotationZ;
            m_prevDeltaTime = (info.deltaTime > 1e-5f) ? info.deltaTime : (1.0f / 30.0f);
            m_cameraAngularVelocityZ = 0.0f;
        } else {
            if (dt > 0.0f) {
                m_cameraAngularVelocityZ = outSmoothedAngVelZ;
                m_prevDeltaTime          = dt;
            }
            m_prevRotationZ = m_rotationZ;
            m_rotationZ     = rotationZ;
        }
    }
}

// ============================================================================
// 2. TransformMultiplierEntity (Fixes s_updater UAF & Uninitialized Arena Read)
// ============================================================================

constexpr int32_t kFieldHash_InterpolatedOut = 0x1DD6C2C8;
constexpr uint32_t kWorldSpaceTransformTag = 0xAFAFAFAFU;

struct alignas(16) TransformMultiplierEntityDataNative {
    char m_entityDataBase[0x18];   // 0x00..0x18 (GameObjectData / EntityData)
    fb::Realm m_realm;             // 0x18
    uint32_t m_pad1C;              // 0x1C
    fb::LinearTransform m_in1;     // 0x20..0x60
    fb::LinearTransform m_in2;     // 0x60..0xA0
};
static_assert(offsetof(TransformMultiplierEntityDataNative, m_in1) == 0x20, "Unexpected TransformMultiplierEntityData::m_in1 offset");

struct EntityCreationInfoStub {
    void* entityBus; // 0x00 (EntityBusPeerCreationInfo::entityBus)
};

// Native 0x58-byte layout: NO size-patching of TransformMultiplierEntity needed.
struct TransformMultiplierNative {
    void** m_vftable;                                      // 0x00
    char m_gap8[24];                                       // 0x08..0x20
    void* m_entityBus;                                     // 0x20
    TransformMultiplierEntityDataNative* m_data;           // 0x28
    fb::PropertyReader<fb::LinearTransform> m_in1;         // 0x30
    fb::PropertyReader<fb::LinearTransform> m_in2;         // 0x40
    fb::PropertyWriter<fb::LinearTransform> m_out;         // 0x50

    void update(const fb::UpdateInfo& info);
};
static_assert(sizeof(TransformMultiplierNative) == 0x58, "Unexpected native TransformMultiplierEntity size");

struct alignas(16) TransformMulInterpState {
    fb::PropertyWriter<fb::LinearTransform> interpolatedOut{};
    fb::LinearTransform outCache{fb::LinearTransform::Identity};
    fb::Quat prevOrientation{};
    fb::Quat currentOrientation{};
    fb::Vec3 prevPosition{};
    fb::Vec3 currentPosition{};
    fb::Updater* registeredUpdater = nullptr;
    std::atomic<bool> registeredInUpdater{false};
    bool optedIn = false;
    bool hasValidHistory = false;

    void ResetForCreate() noexcept {
        interpolatedOut = fb::PropertyWriter<fb::LinearTransform>{};
        outCache = fb::LinearTransform(fb::LinearTransform::Identity);
        prevOrientation = fb::Quat{};
        currentOrientation = fb::Quat{};
        prevPosition = fb::Vec3{};
        currentPosition = fb::Vec3{};
        registeredUpdater = nullptr;
        registeredInUpdater.store(false, std::memory_order_relaxed);
        optedIn = false;
        hasValidHistory = false;
    }
};

using TransformMulDualUpdater = fb::DualPassUpdater<TransformMultiplierNative>;

ru::NoDestruct<ru::SideTable<TransformMultiplierNative, TransformMulInterpState>> g_transformMulStates{};
TransformMulDualUpdater* g_transformMulUpdater = nullptr;

constexpr uintptr_t kSlotTransformMulOnDeinit     = 0x141412D60ULL;
constexpr uintptr_t kSlotTransformMulDtor         = 0x141412D20ULL;
constexpr uintptr_t kExpectedTransformMulOnDeinit = 0x140221FC0ULL;
constexpr uintptr_t kExpectedTransformMulDtor     = 0x140211660ULL;

using TransformMulOnDeinitFn = void(__fastcall*)(TransformMultiplierNative*, const EntityDeinitInfo&);
using TransformMulDtorFn = void*(__fastcall*)(TransformMultiplierNative*, uintptr_t);

ru::NoDestruct<SafetyHookInline> g_transformMulOnCreateHook{};
ru::NoDestruct<SafetyHookInline> g_transformMulOnInitHook{};
std::atomic<TransformMulOnDeinitFn> o_transformMulOnDeinit{nullptr};
std::atomic<TransformMulDtorFn>     o_transformMulDtor{nullptr};
ru::NoDestruct<SafetyHookInline> g_transformMulWriteOutHook{};

bool __fastcall IsTransformMulInstanceActive(const TransformMultiplierNative* self) {
    return DualPassSideTableReg::IsInstanceActive(
        *g_transformMulStates, self, [](const TransformMulInterpState& st) {
            return st.optedIn && st.registeredInUpdater.load(std::memory_order_acquire);
        });
}

void UnregisterTransformMulFromUpdater(TransformMultiplierNative* self) {
    DualPassSideTableReg::Unregister(
        *g_transformMulStates, g_transformMulUpdater, self, [](TransformMulInterpState& st) {
            st.hasValidHistory = false;
        });
}

void __fastcall Hooked_TransformMul_OnCreate(TransformMultiplierNative* self, const EntityCreationInfoStub& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    if (*g_transformMulOnCreateHook) {
        g_transformMulOnCreateHook->call<void, TransformMultiplierNative*, const EntityCreationInfoStub&>(self, info);
    }
    UnregisterTransformMulFromUpdater(self);
    g_transformMulStates->Erase(self);

    if (!self->m_data || !info.entityBus) {
        return;
    }

    ru::frostbite::NotifyEntityBus(info.entityBus, self->m_data);

    if (ru::frostbite::IsInterpolatedMultiplierData(self->m_data)) {
        fb::PropertyWriter<fb::LinearTransform> createdOut{};
        fb::LinearTransform ident(fb::LinearTransform::Identity);
        using CreateFieldOverrideFn = fb::PropertyWriterBase*(__fastcall*)(
            void*, fb::PropertyWriterBase*, void*, int32_t, uintptr_t, void*);
        auto createFieldOverride = reinterpret_cast<CreateFieldOverrideFn>(0x14023FC00ULL);
        createFieldOverride(
            info.entityBus,
            &createdOut,
            self->m_data,
            kFieldHash_InterpolatedOut,
            0x1419F5640ULL,
            &ident);

        g_transformMulStates->WithOrCreateMut(self, [&createdOut](TransformMulInterpState& st) {
            st.ResetForCreate();
            st.optedIn = true;
            st.interpolatedOut = createdOut;
        });
    }
}

void __fastcall Hooked_TransformMul_OnInit(TransformMultiplierNative* self, const EntityInitInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    if (*g_transformMulOnInitHook) {
        g_transformMulOnInitHook->call<void, TransformMultiplierNative*, const EntityInitInfo&>(self, info);
    }

    bool shouldRegister = false;
    (void)g_transformMulStates->WithFoundConst(self, [&shouldRegister](const TransformMulInterpState& st) {
        shouldRegister = st.optedIn && st.interpolatedOut.hasOutgoingConnections();
    });
    if (!shouldRegister) {
        return;
    }

    fb::UpdaterSrwLockGuard guard(TransformMulDualUpdater::lock());
    bool optedIn = false;
    const bool found = g_transformMulStates->WithFoundMut(self, [&optedIn](TransformMulInterpState& st) {
        optedIn = st.optedIn && st.interpolatedOut.hasOutgoingConnections();
        if (optedIn) {
            st.hasValidHistory = false;
        }
    });
    if (!found || !optedIn) {
        return;
    }

    if (!g_transformMulUpdater && fb::s_levelArena) {
        g_transformMulUpdater = new (*fb::s_levelArena) TransformMulDualUpdater(
            fb::Realm_Client,
            fb::UpdatePass_PostSim,
            fb::UpdatePass_PostFrame,
            "TransformMultiplierEntityUpdater",
            1,
            reinterpret_cast<fb::Updater**>(&g_transformMulUpdater),
            &IsTransformMulInstanceActive);
    }

    if (g_transformMulUpdater) {
        auto* updaterAsBase = static_cast<fb::Updater*>(g_transformMulUpdater);
        bool needsAdd = false;
        (void)g_transformMulStates->WithFoundConst(self, [&](const TransformMulInterpState& st) {
            needsAdd = st.optedIn &&
                       st.interpolatedOut.hasOutgoingConnections() &&
                       (!st.registeredInUpdater.load(std::memory_order_relaxed) ||
                        st.registeredUpdater != updaterAsBase);
        });
        if (needsAdd) {
            g_transformMulUpdater->addInstance(self);
            (void)g_transformMulStates->WithFoundMut(self, [updaterAsBase](TransformMulInterpState& st) {
                st.registeredUpdater = updaterAsBase;
                st.registeredInUpdater.store(true, std::memory_order_release);
            });
        }
    }
}

void __fastcall Hooked_TransformMul_OnDeinit(TransformMultiplierNative* self, const EntityDeinitInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    UnregisterTransformMulFromUpdater(self);
    if (const TransformMulOnDeinitFn orig = o_transformMulOnDeinit.load(std::memory_order_acquire)) {
        orig(self, info);
    }
}

void CleanupTransformMul(TransformMultiplierNative* self) {
    UnregisterTransformMulFromUpdater(self);
    g_transformMulStates->Erase(self);
}

using TransformMulDtorBridge = MiDtorBridge<
    TransformMultiplierNative,
    o_transformMulDtor,
    g_activeUiWorldCalls,
    &CleanupTransformMul>;

void __fastcall Hooked_TransformMul_WriteOut(TransformMultiplierNative* self) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    bool optedIn = false;
    (void)g_transformMulStates->WithFoundConst(self, [&optedIn](const TransformMulInterpState& st) {
        optedIn = st.optedIn;
    });
    if (!optedIn) {
        // Fast path for the 99.9% of TransformMultiplierEntity instances that do not interpolate.
        if (*g_transformMulWriteOutHook) {
            g_transformMulWriteOutHook->call<void>(self);
        }
        return;
    }

    if ((self->m_in1.hasConnection() && !self->m_in1.hasConnectionValue()) ||
        (self->m_in2.hasConnection() && !self->m_in2.hasConnectionValue())) {
        return;
    }

    const fb::LinearTransform& in1 = self->m_in1.get();
    const fb::LinearTransform& in2 = self->m_in2.get();
    fb::LinearTransform mul = in1 * in2;
    if (in1.trans.simdValue.m128_u32[3] == kWorldSpaceTransformTag ||
        in2.trans.simdValue.m128_u32[3] == kWorldSpaceTransformTag) {
        mul.trans.simdValue.m128_u32[3] = kWorldSpaceTransformTag;
    }
    self->m_out = mul;

    (void)g_transformMulStates->WithFoundMut(self, [&mul](TransformMulInterpState& st) {
        if (st.interpolatedOut.hasOutgoingConnections()) {
            st.outCache = mul;
        }
    });
}

void TransformMultiplierNative::update(const fb::UpdateInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);

    if (info.updatePass == fb::UpdatePass_PostSim) {
        bool active = false;
        fb::LinearTransform outCacheSnapshot(fb::LinearTransform::Identity);
        (void)g_transformMulStates->WithFoundConst(this, [&](const TransformMulInterpState& st) {
            if (!st.optedIn ||
                !st.registeredInUpdater.load(std::memory_order_acquire) ||
                !st.interpolatedOut.hasOutgoingConnections()) {
                return;
            }
            outCacheSnapshot = st.outCache;
            active = true;
        });
        if (!active) {
            return;
        }

        const fb::Quat curRot(outCacheSnapshot);
        constexpr float kTeleportThresholdSq = 400.0f;
        (void)g_transformMulStates->WithFoundMut(this, [&](TransformMulInterpState& st) {
            if (!st.optedIn ||
                !st.registeredInUpdater.load(std::memory_order_relaxed) ||
                !st.interpolatedOut.hasOutgoingConnections()) {
                return;
            }
            if (!st.hasValidHistory ||
                fb::DistanceSqVec3(outCacheSnapshot.trans, st.currentPosition) > kTeleportThresholdSq) {
                st.prevPosition = outCacheSnapshot.trans;
                st.currentPosition = outCacheSnapshot.trans;
                st.prevOrientation = curRot;
                st.currentOrientation = curRot;
                st.hasValidHistory = true;
            } else {
                st.prevPosition = st.currentPosition;
                st.currentPosition = outCacheSnapshot.trans;
                st.prevOrientation = st.currentOrientation;
                st.currentOrientation = curRot;
            }
        });
        return;
    }

    if (info.updatePass == fb::UpdatePass_PostFrame && !ru::state::IsSimulationPaused()) {
        bool active = false;
        fb::Vec3 prevPos{};
        fb::Vec3 currPos{};
        fb::Quat prevRot{};
        fb::Quat currRot{};
        uint32_t outCacheTagW = 0u;
        fb::PropertyWriter<fb::LinearTransform> outWriter{};
        (void)g_transformMulStates->WithFoundConst(this, [&](const TransformMulInterpState& st) {
            if (!st.optedIn ||
                !st.registeredInUpdater.load(std::memory_order_acquire) ||
                !st.interpolatedOut.hasOutgoingConnections() ||
                !st.hasValidHistory) {
                return;
            }
            prevPos = st.prevPosition;
            currPos = st.currentPosition;
            prevRot = st.prevOrientation;
            currRot = st.currentOrientation;
            outCacheTagW = st.outCache.trans.simdValue.m128_u32[3];
            outWriter = st.interpolatedOut;
            active = true;
        });
        if (!active) {
            return;
        }

        const float t = fb::clamp(info.interpolationFactor, 0.0f, 1.0f);
        const fb::Vec3 interpPos = fb::LerpVec3(prevPos, currPos, t);
        const fb::Quat interpRot = fb::slerp(prevRot, currRot, t);
        fb::LinearTransform interpT(interpRot, interpPos);
        if (outCacheTagW == kWorldSpaceTransformTag) {
            interpT.trans.simdValue.m128_u32[3] = kWorldSpaceTransformTag;
        }
        if (!outWriter.hasValue() ||
            interpT != outWriter.get() ||
            (_mm_movemask_ps(_mm_cmpeq_ps(interpT.trans.simdValue, outWriter.get().trans.simdValue)) != 0xF)) {
            outWriter = interpT;
        }
    }
}

// ============================================================================
// 2b. EMP ClientTargetingEntity / ClientTargetEntity Reticle Interpolation
// ============================================================================
// Vanilla ClientTargetingEntity::update (UpdatePass_PostSim, prio=1, hash 0x7A1A90F6) runs BEFORE
// ClientRaceVehicleEntity (prio=1, hash 0xB894B44A) and pushes stale VFI transforms (0x7BDE9651),
// 30 Hz camera distance (0x250A3AA9 -> ReticuleOnTargetScreenRoot.Scale), and 30 Hz lock progress
// (0x0A4E9271 -> ReticuleScreenRoot.0xE013B79B -> ReticuleWidget.inst[29].ExternalTime) onto
// ClientTargetEntity. Running a single-pass UpdatePass_PostFrame updater in Phase 1 (preQueryUpdate,
// priority 0) runs strictly before BOTH SequenceEntityUpdater::preQueryUpdate (Phase 1, priority 2,
// which schedules Phase 2 worker jobs in sub_140244B10 reading ReticuleWidget.inst[29].ExternalTime
// for left_line / right_line / left_box / right_box) AND ClientTargetReticuleMovementBehaviourEntity
// (Phase 3, priority 1). Reads the target vehicle's live interpolated body transform via UAF-safe
// SideTable lookup and drives both sub_140901B60 and sub_140901970 at render FPS, staying bit-exact
// 1:1 with vanilla at 30 FPS (t == 1.0).

constexpr uintptr_t kAddrTargetSlotUpdate       = 0x1409030E0ULL;
constexpr uintptr_t kAddrTargetSlotUpdateEnd    = 0x1409032D8ULL;
constexpr uintptr_t kAddrTargetSetTransform     = 0x140901B60ULL;
constexpr uintptr_t kAddrTargetSetTransformEnd  = 0x140901C30ULL;
constexpr uintptr_t kAddrTargetSetTimers        = 0x140901970ULL;
constexpr uintptr_t kAddrTargetSetTimersEnd     = 0x140901B5BULL;
constexpr uintptr_t kVtableClientTargetEntity   = 0x141570A90ULL;
constexpr uintptr_t kSlotClientTargetDtor       = 0x141570AD0ULL; // vt[8]
constexpr uintptr_t kSlotClientTargetOnDeinit   = 0x141570B10ULL; // vt[16]
constexpr uintptr_t kExpectedClientTargetDtor   = 0x1408F7930ULL;
constexpr uintptr_t kExpectedClientTargetDeinit = 0x140221FC0ULL;
constexpr uintptr_t kVtableClientRaceVehCompEmp = 0x1415404A0ULL;

struct EmpTargetEntityNative {
    void update(const fb::UpdateInfo& info);
};

struct EmpTargetInterpState {
    const void* targetVehComp = nullptr;
    float prevLockElapsed = 0.0f;
    float currLockElapsed = 0.0f;
    float lockTime = 0.0f;
    float prevLoseElapsed = 0.0f;
    float currLoseElapsed = 0.0f;
    float loseTime = 0.0f;
    fb::Updater* registeredUpdater = nullptr;
    std::atomic<bool> registeredInUpdater{false};
    bool hasTarget = false;
    bool postSimSeenThisTick = false;
};

using EmpTargetPostFrameUpdater = fb::DualPassUpdater<EmpTargetEntityNative, true>;
using EmpTargetOnDeinitFn       = void(__fastcall*)(EmpTargetEntityNative*, const EntityDeinitInfo&);
using EmpTargetDtorFn           = void*(__fastcall*)(EmpTargetEntityNative*, uintptr_t);
using TargetSetTransformFn      = void(__fastcall*)(void* targetEntity, const fb::LinearTransform* aligned16Transform);
using TargetSetTimersFn         = void(__fastcall*)(void* targetEntity, float lockTime, float lockElapsed, float loseTime, float loseElapsed);

ru::NoDestruct<ru::SideTable<EmpTargetEntityNative, EmpTargetInterpState>> g_empTargetStates{};
EmpTargetPostFrameUpdater* g_empTargetUpdater = nullptr;

ru::NoDestruct<SafetyHookInline> g_targetSlotUpdateHook{};
std::atomic<EmpTargetOnDeinitFn> o_empTargetOnDeinit{nullptr};
std::atomic<EmpTargetDtorFn>     o_empTargetDtor{nullptr};

uintptr_t ResolveWeakEntityPtrSeh(uintptr_t weakTokSlotAddr) noexcept {
    uintptr_t weakTok = 0ULL;
    uintptr_t realPtr = 0ULL;
    if (!ru::seh::SafeReadPtr(weakTokSlotAddr, weakTok) ||
        !ru::seh::IsPlausibleUserPtr(weakTok) ||
        !ru::seh::SafeReadPtr(weakTok, realPtr) ||
        !ru::seh::IsPlausibleUserPtr(realPtr) ||
        realPtr < 8ULL) {
        return 0ULL;
    }
    return realPtr - 8ULL;
}

bool __fastcall IsEmpTargetInstanceActive(const EmpTargetEntityNative* self) {
    return DualPassSideTableReg::IsInstanceActive(
        *g_empTargetStates, self, [](const EmpTargetInterpState& st) {
            return st.registeredInUpdater.load(std::memory_order_acquire);
        });
}

void UnregisterEmpTargetFromUpdater(EmpTargetEntityNative* self) {
    DualPassSideTableReg::Unregister(
        *g_empTargetStates, g_empTargetUpdater, self, [](EmpTargetInterpState& st) {
            st.hasTarget = false;
            st.targetVehComp = nullptr;
            st.postSimSeenThisTick = false;
        });
}

void __fastcall Hooked_EmpTarget_OnDeinit(EmpTargetEntityNative* self, const EntityDeinitInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    UnregisterEmpTargetFromUpdater(self);
    if (const EmpTargetOnDeinitFn orig = o_empTargetOnDeinit.load(std::memory_order_acquire)) {
        orig(self, info);
    }
}

void CleanupEmpTarget(EmpTargetEntityNative* self) {
    UnregisterEmpTargetFromUpdater(self);
    g_empTargetStates->Erase(self);
}

using EmpTargetDtorBridge = MiDtorBridge<
    EmpTargetEntityNative,
    o_empTargetDtor,
    g_activeUiWorldCalls,
    &CleanupEmpTarget>;

void __fastcall Hooked_TargetSlot_Update(void* slot, const fb::UpdateInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);

    const uintptr_t slotAddr = reinterpret_cast<uintptr_t>(slot);
    uintptr_t beforeTargetVeh = 0ULL;
    float beforeLockElapsed = 0.0f;
    float beforeLoseElapsed = 0.0f;
    bool haveBefore = false;
    if (ru::seh::IsPlausibleUserPtr(slotAddr)) {
        beforeTargetVeh = ResolveWeakEntityPtrSeh(slotAddr + 0x20ULL);
        haveBefore =
            ru::seh::SafeReadF32(slotAddr + 0x00ULL, beforeLockElapsed) &&
            ru::seh::SafeReadF32(slotAddr + 0x08ULL, beforeLoseElapsed) &&
            std::isfinite(beforeLockElapsed) &&
            std::isfinite(beforeLoseElapsed);
    }

    if (*g_targetSlotUpdateHook) {
        g_targetSlotUpdateHook->call<void, void*, const fb::UpdateInfo&>(slot, info);
    }

    if (!ru::seh::IsPlausibleUserPtr(slotAddr) || !IsVehicleInterpolationActive()) {
        return;
    }

    uintptr_t targetEntityAddr = 0ULL;
    uintptr_t targetEntityVft  = 0ULL;
    if (!ru::seh::SafeReadPtr(slotAddr + 0x18ULL, targetEntityAddr) ||
        !ru::seh::IsPlausibleUserPtr(targetEntityAddr) ||
        !ru::seh::SafeReadPtr(targetEntityAddr, targetEntityVft) ||
        targetEntityVft != kVtableClientTargetEntity) {
        return;
    }
    auto* targetEntity = reinterpret_cast<EmpTargetEntityNative*>(targetEntityAddr);

    int32_t state = 0;
    const uintptr_t afterTargetVeh = ResolveWeakEntityPtrSeh(slotAddr + 0x20ULL);
    if (!ru::seh::SafeReadI32(slotAddr + 0x2CULL, state) ||
        afterTargetVeh == 0ULL ||
        (state != 3 && state != 4 && state != 5)) {
        (void)g_empTargetStates->WithFoundMut(targetEntity, [](EmpTargetInterpState& st) {
            st.hasTarget = false;
            st.targetVehComp = nullptr;
            st.postSimSeenThisTick = false;
        });
        return;
    }

    uintptr_t vehCompAddr = 0ULL;
    uintptr_t vehCompVft  = 0ULL;
    if (!ru::seh::SafeReadPtr(afterTargetVeh + 0x618ULL, vehCompAddr) ||
        !ru::seh::IsPlausibleUserPtr(vehCompAddr) ||
        !ru::seh::SafeReadPtr(vehCompAddr, vehCompVft) ||
        vehCompVft != kVtableClientRaceVehCompEmp) {
        (void)g_empTargetStates->WithFoundMut(targetEntity, [](EmpTargetInterpState& st) {
            st.hasTarget = false;
            st.targetVehComp = nullptr;
            st.postSimSeenThisTick = false;
        });
        return;
    }

    float afterLockElapsed = 0.0f;
    float afterLockTime    = 0.0f;
    float afterLoseElapsed = 0.0f;
    float afterLoseTime    = 0.0f;
    if (!ru::seh::SafeReadF32(slotAddr + 0x00ULL, afterLockElapsed) ||
        !ru::seh::SafeReadF32(slotAddr + 0x04ULL, afterLockTime) ||
        !ru::seh::SafeReadF32(slotAddr + 0x08ULL, afterLoseElapsed) ||
        !ru::seh::SafeReadF32(slotAddr + 0x0CULL, afterLoseTime) ||
        !std::isfinite(afterLockElapsed) || !std::isfinite(afterLockTime) ||
        !std::isfinite(afterLoseElapsed) || !std::isfinite(afterLoseTime)) {
        return;
    }

    const bool sameTarget = haveBefore && (beforeTargetVeh != 0ULL) && (afterTargetVeh == beforeTargetVeh);
    const float prevLock = (sameTarget && afterLockElapsed >= beforeLockElapsed)
        ? beforeLockElapsed
        : ((!sameTarget && afterLockElapsed > 0.0f && afterLockElapsed < 0.05f) ? 0.0f : afterLockElapsed);
    const float prevLose = (sameTarget && afterLoseElapsed >= beforeLoseElapsed)
        ? beforeLoseElapsed
        : ((!sameTarget && afterLoseElapsed > 0.0f && afterLoseElapsed < 0.05f) ? 0.0f : afterLoseElapsed);

    fb::UpdaterSrwLockGuard guard(EmpTargetPostFrameUpdater::lock());
    g_empTargetStates->WithOrCreateMut(targetEntity, [&](EmpTargetInterpState& st) {
        st.targetVehComp       = reinterpret_cast<const void*>(vehCompAddr);
        st.prevLockElapsed     = prevLock;
        st.currLockElapsed     = afterLockElapsed;
        st.lockTime            = afterLockTime;
        st.prevLoseElapsed     = prevLose;
        st.currLoseElapsed     = afterLoseElapsed;
        st.loseTime            = afterLoseTime;
        st.hasTarget           = true;
        st.postSimSeenThisTick = true;
    });

    if (!g_empTargetUpdater && fb::s_levelArena) {
        g_empTargetUpdater = new (*fb::s_levelArena) EmpTargetPostFrameUpdater(
            fb::Realm_Client,
            fb::UpdatePass_PostFrame,
            fb::UpdatePass_PostFrame,
            "EmpTargetReticleUpdater",
            0,
            reinterpret_cast<fb::Updater**>(&g_empTargetUpdater),
            &IsEmpTargetInstanceActive);
    }

    if (g_empTargetUpdater) {
        auto* updaterAsBase = static_cast<fb::Updater*>(g_empTargetUpdater);
        bool needsAdd = false;
        (void)g_empTargetStates->WithFoundConst(targetEntity, [&](const EmpTargetInterpState& st) {
            needsAdd = !st.registeredInUpdater.load(std::memory_order_relaxed) ||
                       st.registeredUpdater != updaterAsBase;
        });
        if (needsAdd) {
            g_empTargetUpdater->addInstance(targetEntity);
            (void)g_empTargetStates->WithFoundMut(targetEntity, [updaterAsBase](EmpTargetInterpState& st) {
                st.registeredUpdater = updaterAsBase;
                st.registeredInUpdater.store(true, std::memory_order_release);
            });
        }
    }
}

void EmpTargetEntityNative::update(const fb::UpdateInfo& info) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    if (info.updatePass != fb::UpdatePass_PostFrame || ru::state::IsSimulationPaused()) {
        return;
    }

    const void* vehComp = nullptr;
    float prevLock = 0.0f;
    float currLock = 0.0f;
    float lockTime = 0.0f;
    float prevLose = 0.0f;
    float currLose = 0.0f;
    float loseTime = 0.0f;
    bool active = false;
    (void)g_empTargetStates->WithFoundMut(this, [&](EmpTargetInterpState& st) {
        if (!st.hasTarget || st.targetVehComp == nullptr) {
            return;
        }
        // EntityWorld::postFrameUpdate (0x1403AE460) stores simTicks in low 16 bits of info.ticks.
        // If a sim tick ran on this frame without ClientTargetingEntity updating this slot, the target
        // was cleared or the targeting entity went inactive; stop pushing updates immediately.
        if ((info.ticks & 0xFFFFu) != 0u) {
            if (!st.postSimSeenThisTick) {
                st.hasTarget = false;
                st.targetVehComp = nullptr;
                return;
            }
            st.postSimSeenThisTick = false;
        }
        vehComp  = st.targetVehComp;
        prevLock = st.prevLockElapsed;
        currLock = st.currLockElapsed;
        lockTime = st.lockTime;
        prevLose = st.prevLoseElapsed;
        currLose = st.currLoseElapsed;
        loseTime = st.loseTime;
        active   = true;
    });
    if (!active) {
        return;
    }

    alignas(16) fb::LinearTransform interpT(fb::LinearTransform::Identity);
    if (!TryGetLiveVehicleInterpolatedBodyTransform(vehComp, interpT)) {
        (void)g_empTargetStates->WithFoundMut(this, [vehComp](EmpTargetInterpState& st) {
            if (st.targetVehComp == vehComp) {
                st.hasTarget = false;
                st.targetVehComp = nullptr;
                st.postSimSeenThisTick = false;
            }
        });
        return;
    }

    uintptr_t selfVft = 0ULL;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(this), selfVft) ||
        selfVft != kVtableClientTargetEntity) {
        return;
    }

    // sub_140901B60 requires 16-byte aligned LinearTransform* (movaps xmm0, [rdi]).
    // Updates both TargetTransform (0x7BDE9651 -> TargetReticule.inst[3].Out) and live camera
    // distance (0x250A3AA9 -> ReticuleOnTargetScreenRoot.Scale) synchronously before
    // ClientTargetReticuleMovementBehaviourEntity (priority 1) runs in the same PostFrame pass.
    auto setTargetTransform = reinterpret_cast<TargetSetTransformFn>(kAddrTargetSetTransform);
    setTargetTransform(this, &interpT);

    // Smoothly interpolate lock/lose timers into sub_140901970 (0x0A4E9271 -> ReticuleScreenRoot
    // lock-on bars) while staying bit-exact 1:1 with vanilla at 30 FPS (t == 1.0).
    const float t = std::isfinite(info.interpolationFactor) ? fb::clamp(info.interpolationFactor, 0.0f, 1.0f) : 1.0f;
    const float interpLock = fb::lerp(prevLock, currLock, t);
    const float interpLose = fb::lerp(prevLose, currLose, t);
    auto setTargetTimers = reinterpret_cast<TargetSetTimersFn>(kAddrTargetSetTimers);
    setTargetTimers(this, lockTime, interpLock, loseTime, interpLose);
}

// ============================================================================
// 3. Map UI Cursor & World Procedural Mesh Animation Hooks
// ============================================================================

ru::NoDestruct<SafetyHookMid> g_uiCursorMidHook{};
ru::NoDestruct<SafetyHookMid> g_uiCursorAccelMidHook{};
ru::NoDestruct<SafetyHookMid> g_uiCursorIntegrateMidHook{};
ru::NoDestruct<SafetyHookMid> g_uiMapZoomMidHook{};
ru::NoDestruct<SafetyHookMid> g_uiMapPanMidHook{};
ru::NoDestruct<SafetyHookMid> g_allDriveMapRingMidHook{};
ru::NoDestruct<SafetyHookMid> g_hudBarRenderMidHook{};
ru::NoDestruct<SafetyHookMid> g_hudMeterRenderMidHook{};
ru::NoDestruct<SafetyHookMid> g_hudTexBarClipMidHook{};
ru::NoDestruct<SafetyHookMid> g_rigidMeshProcAnimMidHook{};
ru::NoDestruct<SafetyHookMid> g_rigidMeshProcAnimSimpleMidHook{};
ru::NoDestruct<SafetyHookMid> g_compositeMeshProcAnimMidHook{};
ru::NoDestruct<SafetyHookMid> g_compositeMeshProcAnimSimpleMidHook{};
ru::NoDestruct<SafetyHookMid> g_staticMeshProcAnimMidHook{};
ru::NoDestruct<SafetyHookMid> g_staticMeshProcAnimSimpleMidHook{};
ru::NoDestruct<SafetyHookInline> g_procAnimWindHelperHook{};
ru::NoDestruct<SafetyHookMid> g_breakableLaunchClampMidHook{};
ru::NoDestruct<SafetyHookMid> g_breakableSkipVelMidHook{};
ru::NoDestruct<SafetyHookMid> g_breakableSkipShardMidHook{};
ru::NoDestruct<SafetyHookMid> g_debrisActivateBudgetMidHook{};
ru::NoDestruct<SafetyHookMid> g_debrisManagerUpdateMidHook{};
ru::NoDestruct<SafetyHookMid> g_debrisPollUninitGuardMidHook{};

constexpr uint32_t  kMaxDebrisShardsPerTick      = 40u;
constexpr size_t    kDebrisBudgetSlotCount       = 2u; // [0] = Client, [1] = Server
constexpr uint64_t  kDebrisStateInitBit          = (1ULL << 63);
constexpr uintptr_t kDebrisMgrTransitionSentinel = 1ULL;

struct DebrisManagerBudgetSlot {
    std::atomic<uintptr_t> mgr{0ULL};
    std::atomic<uint64_t>  packedState{0ULL};
};

DebrisManagerBudgetSlot g_debrisBudgetSlots[kDebrisBudgetSlotCount]{};

inline uint64_t PackDebrisBudgetState(uint32_t budgetTickId, int32_t rem) noexcept {
    const uint32_t clampedRem = (rem > 0) ? static_cast<uint32_t>(rem) : 0u;
    return kDebrisStateInitBit |
           (static_cast<uint64_t>(clampedRem & 0x7FFFFFFFu) << 32) |
           static_cast<uint64_t>(budgetTickId);
}

inline void UnpackDebrisBudgetState(
    uint64_t packed, bool& outInit, uint32_t& outBudgetTickId, int32_t& outRem) noexcept {
    outInit         = (packed & kDebrisStateInitBit) != 0ULL;
    outBudgetTickId = static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
    outRem          = static_cast<int32_t>((packed >> 32) & 0x7FFFFFFFULL);
}

DebrisManagerBudgetSlot* GetDebrisBudgetSlot(uintptr_t mgrAddr) noexcept {
    uint32_t stateFlags = 0u;
    if (!ru::seh::IsPlausibleUserPtr(mgrAddr) ||
        !ru::seh::SafeReadU32(mgrAddr + 0xF0ULL, stateFlags)) {
        return nullptr;
    }
    const size_t slotIdx = ((stateFlags & 4u) != 0u) ? 1u : 0u;
    DebrisManagerBudgetSlot* slot = &g_debrisBudgetSlots[slotIdx];

    uintptr_t cur = slot->mgr.load(std::memory_order_acquire);
    while (cur != mgrAddr) {
        if (cur == kDebrisMgrTransitionSentinel) {
            YieldProcessor();
            cur = slot->mgr.load(std::memory_order_acquire);
            continue;
        }
        if (slot->mgr.compare_exchange_weak(
                cur,
                kDebrisMgrTransitionSentinel,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            slot->packedState.store(0ULL, std::memory_order_release);
            slot->mgr.store(mgrAddr, std::memory_order_release);
            break;
        }
    }
    return slot;
}

struct MapRingTimestampSlot {
    uintptr_t entity;
    int64_t lastQpc;
};

SRWLOCK g_mapRingLock = SRWLOCK_INIT;
MapRingTimestampSlot g_mapRingSlots[8]{};
size_t g_mapRingNextEvict = 0;

float ComputeMapRingDeltaSec(uintptr_t entityAddr) noexcept {
    const int64_t now = ru::time::NowQpc();
    const int64_t qpcFreq = ru::time::QpcFreq();

    int64_t prevQpc = 0;
    bool found = false;
    {
        ru::SrwExclusiveLock lock(g_mapRingLock);
        int emptyIdx = -1;
        for (int i = 0; i < 8; ++i) {
            if (g_mapRingSlots[i].entity == entityAddr) {
                prevQpc = g_mapRingSlots[i].lastQpc;
                g_mapRingSlots[i].lastQpc = now;
                found = true;
                break;
            }
            if (g_mapRingSlots[i].entity == 0 && emptyIdx < 0) {
                emptyIdx = i;
            }
        }
        if (!found) {
            const size_t slotIdx = (emptyIdx >= 0) ? static_cast<size_t>(emptyIdx) : (g_mapRingNextEvict++ & 7u);
            g_mapRingSlots[slotIdx] = MapRingTimestampSlot{entityAddr, now};
        }
    }

    if (found && qpcFreq > 0 && now > prevQpc) {
        const double elapsed =
            static_cast<double>(now - prevQpc) / static_cast<double>(qpcFreq);
        if (elapsed > 0.0001 && elapsed < 0.25) {
            return static_cast<float>(elapsed);
        }
    }
    return ru::state::GetSmoothedFrameDelta();
}

// ============================================================================
// 3b. 30 Hz HUD Bar & Meter Sub-Tick Smoothing
// ============================================================================
// ClientRaceUIElementBarEntity, ClientRaceUIElementMeterEntity,
// ClientRaceUIElementRotatableBarEntity, and ClientRaceUIElementTexturedBarEntity
// read simulation-rate (30 Hz) normalized float properties directly during
// render. Smooth stepped 30 Hz gauges across intermediate render frames while
// passing render-rate properties, discrete jumps, and paused frames through
// with zero added latency.

struct HudGaugeSlot {
    uintptr_t key;
    float prevVal;
    float currVal;
    float lastOut;
    float periodSec;
    int64_t lastChangeQpc;
    int64_t interpStartQpc;
    int64_t lastCallQpc;
    uint16_t holdFrames;
    uint8_t consecImmediateChanges;
    uint8_t isStepped30Hz;
};

constexpr size_t kHudGaugeSets = 64;
constexpr size_t kHudGaugeWays = 4;

SRWLOCK g_hudGaugeLock = SRWLOCK_INIT;
HudGaugeSlot g_hudGaugeCache[kHudGaugeSets][kHudGaugeWays]{};

float SmoothHudGaugeValue(uintptr_t key, float rawVal) noexcept {
    const int64_t qpcFreq = ru::time::QpcFreq();
    if (!key || !std::isfinite(rawVal) || qpcFreq <= 0) {
        return rawVal;
    }

    const int64_t now = ru::time::NowQpc();
    const double freq = static_cast<double>(qpcFreq);
    const bool paused = ru::state::IsSimulationPaused();

    const size_t setIdx = ((key >> 4) ^ (key >> 11) ^ (key >> 18)) & (kHudGaugeSets - 1u);
    float outVal = rawVal;

    ru::SrwExclusiveLock lock(g_hudGaugeLock);
    HudGaugeSlot* ways = g_hudGaugeCache[setIdx];
    HudGaugeSlot* slot = nullptr;
    HudGaugeSlot* emptyWay = nullptr;
    HudGaugeSlot* lruWay = &ways[0];

    for (size_t i = 0; i < kHudGaugeWays; ++i) {
        if (ways[i].key == key) {
            slot = &ways[i];
            break;
        }
        if (ways[i].key == 0 && !emptyWay) {
            emptyWay = &ways[i];
        }
        if (ways[i].lastCallQpc < lruWay->lastCallQpc) {
            lruWay = &ways[i];
        }
    }

    if (!slot) {
        slot = emptyWay ? emptyWay : lruWay;
        *slot = HudGaugeSlot{
            key,
            rawVal,
            rawVal,
            rawVal,
            1.0f / 30.0f,
            now,
            now,
            now,
            0u,
            0u,
            0u,
        };
        return rawVal;
    }

    const double dtCall = (now > slot->lastCallQpc)
        ? (static_cast<double>(now - slot->lastCallQpc) / freq)
        : 0.0;
    const float delta = std::fabs(rawVal - slot->currVal);

    // Same-frame secondary render pass (e.g. glow/layer sharing a property slot).
    if (dtCall < 0.0005 && delta <= 1e-6f) {
        return slot->lastOut;
    }

    constexpr double kIdleSnapSec = 0.15;
    constexpr double kSlowChangeSnapSec = 0.12;
    constexpr float kLargeJumpThreshold = 0.25f;

    if (paused || dtCall > kIdleSnapSec || delta > kLargeJumpThreshold) {
        slot->prevVal = rawVal;
        slot->currVal = rawVal;
        slot->lastOut = rawVal;
        slot->lastChangeQpc = now;
        slot->interpStartQpc = now;
        slot->lastCallQpc = now;
        slot->holdFrames = 0u;
        slot->consecImmediateChanges = 0u;
        slot->isStepped30Hz = 0u;
        return rawVal;
    }

    if (delta > 1e-6f) {
        const double dtChange = (now > slot->lastChangeQpc)
            ? (static_cast<double>(now - slot->lastChangeQpc) / freq)
            : 0.0;

        if (dtChange > kSlowChangeSnapSec) {
            // First tick after being idle or discrete menu change: snap with 0 ms lag.
            slot->prevVal = rawVal;
            slot->currVal = rawVal;
            slot->lastOut = rawVal;
            slot->lastChangeQpc = now;
            slot->interpStartQpc = now;
            slot->lastCallQpc = now;
            slot->holdFrames = 0u;
            slot->consecImmediateChanges = 0u;
            slot->isStepped30Hz = 0u;
            return rawVal;
        }

        if (slot->holdFrames >= 1u && dtChange >= 0.014 && dtChange <= 0.08) {
            // Confirmed 30 Hz stepped signal: ramp from lastOut to rawVal over the measured tick period.
            const float updatedPeriod = slot->periodSec * 0.7f + static_cast<float>(dtChange) * 0.3f;
            slot->periodSec = fb::clamp(updatedPeriod, 0.016f, 0.055f);
            slot->prevVal = slot->lastOut;
            slot->currVal = rawVal;
            slot->interpStartQpc = (dtCall >= 0.0005 && dtCall <= 0.05) ? slot->lastCallQpc : now;
            slot->lastChangeQpc = now;
            slot->holdFrames = 0u;
            slot->consecImmediateChanges = 0u;
            slot->isStepped30Hz = 1u;
        } else if (slot->holdFrames == 0u) {
            // Render-rate animation (e.g. InterpolatedRpm) or 30 FPS lock: pass through with 0 ms lag.
            if (slot->consecImmediateChanges < 255u) {
                ++slot->consecImmediateChanges;
            }
            if (slot->consecImmediateChanges >= 2u) {
                slot->isStepped30Hz = 0u;
            }
            slot->prevVal = rawVal;
            slot->currVal = rawVal;
            slot->lastOut = rawVal;
            slot->lastChangeQpc = now;
            slot->interpStartQpc = now;
            slot->lastCallQpc = now;
            return rawVal;
        } else {
            // Unusual step cadence outside [14 ms, 80 ms]: update target without re-classifying.
            slot->prevVal = slot->isStepped30Hz ? slot->lastOut : rawVal;
            slot->currVal = rawVal;
            slot->interpStartQpc = (slot->isStepped30Hz && dtCall >= 0.0005 && dtCall <= 0.05)
                ? slot->lastCallQpc
                : now;
            slot->lastChangeQpc = now;
            slot->holdFrames = 0u;
        }
    } else if (slot->holdFrames < 65535u) {
        ++slot->holdFrames;
    }

    slot->lastCallQpc = now;

    if (slot->isStepped30Hz) {
        const double elapsed = (now > slot->interpStartQpc)
            ? (static_cast<double>(now - slot->interpStartQpc) / freq)
            : 0.0;
        const float alpha = fb::clamp(static_cast<float>(elapsed) / slot->periodSec, 0.0f, 1.0f);
        outVal = slot->prevVal + (slot->currVal - slot->prevVal) * alpha;
        if (alpha >= 1.0f) {
            slot->prevVal = slot->currVal;
        }
    } else {
        outVal = rawVal;
    }

    if (!std::isfinite(outVal)) {
        outVal = rawVal;
    }
    slot->lastOut = outVal;
    return outVal;
}

bool ReadViewInfoSimDeltaTime(uintptr_t viewInfoAddr, float& outSimDt) noexcept {
    float rawDt = 0.0f;
    if (!ru::seh::IsPlausibleAlignedPtr(viewInfoAddr, 8u) ||
        !ru::seh::SafeReadF32(viewInfoAddr + 0x210ULL, rawDt) ||
        !std::isfinite(rawDt)) {
        return false;
    }
    outSimDt = fb::clamp(rawDt, 0.0f, 0.25f);
    return true;
}

bool ReadBuilderSimDeltaTime(uintptr_t builderAddr, float& outSimDt) noexcept {
    uintptr_t viewInfoAddr = 0;
    if (!ru::seh::IsPlausibleAlignedPtr(builderAddr, 8u) ||
        !ru::seh::SafeReadPtr(builderAddr + 0x8ULL, viewInfoAddr)) {
        return false;
    }
    return ReadViewInfoSimDeltaTime(viewInfoAddr, outSimDt);
}

bool ReadStaticProxySimDeltaTime(const SafetyHookContext& ctx, float& outSimDt) noexcept {
    // SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8;
    // orig_rsp + 0x48 (StaticModelProxy::cullCallback builder slot) lives at ctx.rsp + 0x50.
    using ru::hooks::kSafetyHookMidRspShift;
    uintptr_t builderAddr = 0;
    if (!ctx.rsp ||
        !ru::seh::SafeReadPtr(ctx.rsp + 0x48ULL + kSafetyHookMidRspShift, builderAddr)) {
        return false;
    }
    return ReadBuilderSimDeltaTime(builderAddr, outSimDt);
}

void OnRigidMeshProcAnimPhaseScale(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
    float simDeltaTime = 0.0f;
    if (!ReadBuilderSimDeltaTime(ctx.r12, simDeltaTime)) {
        return;
    }
    constexpr float kDt30 = 1.0f / 30.0f;
    ctx.xmm2.f32[0] *= (simDeltaTime / kDt30);
}

void __fastcall Hooked_ProcAnimWindHelper(
    void* arg1,
    const void* viewInfo,
    const void* pos,
    float* phasePtr,
    float* outParams) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);

    float oldPhase = 0.0f;
    float simDt = 0.0f;
    const uintptr_t phaseAddr = reinterpret_cast<uintptr_t>(phasePtr);
    const bool hasOldPhase = ru::seh::IsPlausibleUserPtr(phaseAddr) && ru::seh::SafeReadF32(phaseAddr, oldPhase);
    const bool hasSimDt = ReadViewInfoSimDeltaTime(reinterpret_cast<uintptr_t>(viewInfo), simDt);

    if (*g_procAnimWindHelperHook) {
        g_procAnimWindHelperHook->call<void, void*, const void*, const void*, float*, float*>(
            arg1, viewInfo, pos, phasePtr, outParams);
    }

    if (!hasOldPhase || !hasSimDt || !std::isfinite(oldPhase)) {
        return;
    }

    float newPhase = 0.0f;
    if (!ru::seh::SafeReadF32(phaseAddr, newPhase) || !std::isfinite(newPhase)) {
        return;
    }

    const float delta = newPhase - oldPhase;
    if (!std::isfinite(delta) || delta == 0.0f) {
        return;
    }

    constexpr float kDt30 = 1.0f / 30.0f;
    const float scaledPhase = oldPhase + delta * (simDt / kDt30);
    if (!std::isfinite(scaledPhase)) {
        return;
    }

    (void)ru::seh::WriteFieldSafeNoProtect<float>(phaseAddr, scaledPhase);

    const uintptr_t outPhaseAddr = reinterpret_cast<uintptr_t>(outParams) + 4ULL;
    float outPhase = 0.0f;
    if (outParams &&
        ru::seh::IsPlausibleUserPtr(outPhaseAddr) &&
        ru::seh::SafeReadF32(outPhaseAddr, outPhase) &&
        outPhase == newPhase) {
        (void)ru::seh::WriteFieldSafeNoProtect<float>(outPhaseAddr, scaledPhase);
    }
}

} // namespace

void InstallUiAndWorldInterpolation() {
    // Procedural world mesh animations (wind/foliage/props) belong to world rendering.
    // RigidMeshProxy::cullCallback (0x1406AEBC0 / chunk 0x1406AEC38..0x1406AFF07),
    // CompositeMeshProxy::cullCallback (0x14068AAA0 / chunk 0x14068AACA..0x14068BDD9), and
    // StaticModelProxy::cullCallback (0x140299BA0..0x14029BA11) each have two wind-phase
    // accumulation paths (Undulation vs Simple/Wind/Wiggle), plus WindSway::accumulatePhaseUnscaled (0x14029C3B0).
    static constexpr uint8_t kSigRigidMeshPhaseAccum[12] = {
        0xF3, 0x0F, 0x58, 0x96, 0x8C, 0x00, 0x00, 0x00, // addss xmm2, dword ptr [rsi + 0x8c]
        0xF3, 0x0F, 0x59, 0xC0,                         // mulss xmm0, xmm0
    };
    static constexpr uint8_t kSigCompositeMeshPhaseAccum1[20] = {
        0xF3, 0x0F, 0x58, 0x96, 0xA0, 0x00, 0x00, 0x00, // addss xmm2, dword ptr [rsi + 0xa0]
        0xF3, 0x0F, 0x59, 0xC0,                         // mulss xmm0, xmm0
        0xF3, 0x0F, 0x11, 0x96, 0xA0, 0x00, 0x00, 0x00, // movss dword ptr [rsi + 0xa0], xmm2
    };
    static constexpr uint8_t kSigCompositeMeshPhaseAccum2[20] = {
        0xF3, 0x0F, 0x58, 0xAE, 0xA0, 0x00, 0x00, 0x00, // addss xmm5, dword ptr [rsi + 0xa0]
        0xF3, 0x0F, 0x59, 0xC0,                         // mulss xmm0, xmm0
        0xF3, 0x0F, 0x11, 0xAE, 0xA0, 0x00, 0x00, 0x00, // movss dword ptr [rsi + 0xa0], xmm5
    };
    static constexpr uint8_t kSigStaticProxyPhaseAccum1[16] = {
        0xF3, 0x0F, 0x58, 0xAE, 0x34, 0x01, 0x00, 0x00, // addss xmm5, dword ptr [rsi + 0x134]
        0xF3, 0x0F, 0x11, 0xAE, 0x34, 0x01, 0x00, 0x00, // movss dword ptr [rsi + 0x134], xmm5
    };
    static constexpr uint8_t kSigStaticProxyPhaseAccum2[16] = {
        0xF3, 0x0F, 0x58, 0x96, 0x34, 0x01, 0x00, 0x00, // addss xmm2, dword ptr [rsi + 0x134]
        0xF3, 0x0F, 0x11, 0x96, 0x34, 0x01, 0x00, 0x00, // movss dword ptr [rsi + 0x134], xmm2
    };
    static constexpr uint8_t kPrologueWindHelper[16] = {
        0x48, 0x8B, 0xC4, 0x48, 0x89, 0x70, 0x10, 0x57,
        0x48, 0x83, 0xEC, 0x70, 0x48, 0x8B, 0x3D, 0x7D,
    };

    const ru::hooks::MidHookSpec kProcAnimSpecs[] = {
        {&g_rigidMeshProcAnimMidHook, 0x1406AF293ULL, 0x1406AEC38ULL, 0x1406AFF07ULL, kSigRigidMeshPhaseAccum, sizeof(kSigRigidMeshPhaseAccum), &OnRigidMeshProcAnimPhaseScale, "RigidMeshProcAnim", true},
        {&g_rigidMeshProcAnimSimpleMidHook, 0x1406AFD67ULL, 0x1406AEC38ULL, 0x1406AFF07ULL, kSigRigidMeshPhaseAccum, sizeof(kSigRigidMeshPhaseAccum), &OnRigidMeshProcAnimPhaseScale, "RigidMeshProcAnimSimple", true},
        {
            &g_compositeMeshProcAnimMidHook,
            0x14068B1A2ULL,
            0x14068AACAULL,
            0x14068BDD9ULL,
            kSigCompositeMeshPhaseAccum1,
            sizeof(kSigCompositeMeshPhaseAccum1),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                float simDeltaTime = 0.0f;
                if (!ReadBuilderSimDeltaTime(ctx.r13, simDeltaTime)) {
                    return;
                }
                constexpr float kDt30 = 1.0f / 30.0f;
                ctx.xmm2.f32[0] *= (simDeltaTime / kDt30);
            },
            "CompositeMeshProcAnim",
            true,
        },
        {
            &g_compositeMeshProcAnimSimpleMidHook,
            0x14068BC38ULL,
            0x14068AACAULL,
            0x14068BDD9ULL,
            kSigCompositeMeshPhaseAccum2,
            sizeof(kSigCompositeMeshPhaseAccum2),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                float simDeltaTime = 0.0f;
                if (!ReadBuilderSimDeltaTime(ctx.r13, simDeltaTime)) {
                    return;
                }
                constexpr float kDt30 = 1.0f / 30.0f;
                ctx.xmm5.f32[0] *= (simDeltaTime / kDt30);
            },
            "CompositeMeshProcAnimSimple",
            true,
        },
        {
            &g_staticMeshProcAnimMidHook,
            0x14029AD4AULL,
            0x140299BA0ULL,
            0x14029BA11ULL,
            kSigStaticProxyPhaseAccum1,
            sizeof(kSigStaticProxyPhaseAccum1),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                float simDeltaTime = 0.0f;
                if (!ReadStaticProxySimDeltaTime(ctx, simDeltaTime)) {
                    return;
                }
                constexpr float kDt30 = 1.0f / 30.0f;
                ctx.xmm5.f32[0] *= (simDeltaTime / kDt30);
            },
            "StaticMeshProcAnim",
            true,
        },
        {
            &g_staticMeshProcAnimSimpleMidHook,
            0x14029B815ULL,
            0x140299BA0ULL,
            0x14029BA11ULL,
            kSigStaticProxyPhaseAccum2,
            sizeof(kSigStaticProxyPhaseAccum2),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                float simDeltaTime = 0.0f;
                if (!ReadStaticProxySimDeltaTime(ctx, simDeltaTime)) {
                    return;
                }
                constexpr float kDt30 = 1.0f / 30.0f;
                ctx.xmm2.f32[0] *= (simDeltaTime / kDt30);
            },
            "StaticMeshProcAnimSimple",
            true,
        },
    };
    (void)ru::hooks::InstallMidHookTable(kProcAnimSpecs, sizeof(kProcAnimSpecs) / sizeof(kProcAnimSpecs[0]));

    {
        ru::hooks::HookTransaction windTx;
        windTx.SetDrainCounter(&g_activeUiWorldCalls, 200);
        if (windTx.AddInlineVerified(
                g_procAnimWindHelperHook,
                0x14029C3B0ULL,
                0x14029C3D7ULL,
                kPrologueWindHelper,
                sizeof(kPrologueWindHelper),
                reinterpret_cast<void*>(&Hooked_ProcAnimWindHelper),
                "ProcAnimWindHelper",
                true)) {
            windTx.Commit();
        }
    }

    // 1. ClientUIVehicleDisplayEntity::update -> read ClientRaceVehicleComponent::m_interpolatedTransform (+0x13F0)
    // Only redirect if VehicleInterpolation actually expanded ClientRaceVehicleComponent to 0x1530.
    if (IsVehicleInterpolationActive()) {
        constexpr uint8_t kExp1[2] = {0x60, 0x13};
        constexpr uint8_t kExp2[2] = {0x70, 0x13};
        constexpr uint8_t kExp3[2] = {0x80, 0x13};
        constexpr uint8_t kExp4[2] = {0x90, 0x13};
        constexpr uint8_t kPat1[2] = {0xF0, 0x13};
        constexpr uint8_t kPat2[2] = {0x00, 0x14};
        constexpr uint8_t kPat3[2] = {0x10, 0x14};
        constexpr uint8_t kPat4[2] = {0x20, 0x14};
        ru::hooks::HookTransaction uiVehTx;
        uiVehTx.SetDrainCounter(&g_activeUiWorldCalls, 200);
        if (uiVehTx.AddBytePatchVerified(
                0x140914CAFULL, kExp1, kPat1, sizeof(kPat1), "ClientUIVehicleDisplayEntity::update(+0x13F0)") &&
            uiVehTx.AddBytePatchVerified(
                0x140914CB7ULL, kExp2, kPat2, sizeof(kPat2), "ClientUIVehicleDisplayEntity::update(+0x1400)") &&
            uiVehTx.AddBytePatchVerified(
                0x140914CBFULL, kExp3, kPat3, sizeof(kPat3), "ClientUIVehicleDisplayEntity::update(+0x1410)") &&
            uiVehTx.AddBytePatchVerified(
                0x140914CC6ULL, kExp4, kPat4, sizeof(kPat4), "ClientUIVehicleDisplayEntity::update(+0x1420)")) {
            uiVehTx.Commit();
        } else {
            uiVehTx.Rollback();
        }
    }

    // 2. Map UI cursor, zoom, and pan-follow framerate independence (SubMenuMapWidget::update
    //    0x1409AA8E0..0x1409AAC9E and SubMenuMapWidget::updateZoomAndPan 0x1409B4AF0..0x1409B4EEE).
    //    Vanilla integrates pos += dT * vel * dT (quadratic dT^2 -> ~1.8x sim-tick frame-time surge),
    //    adds unscaled accel/snap impulse to vel every frame, integrates zoom += dT * zoomVel * dT,
    //    and applies AlignPanSpeed pan-follow unscaled by dT.
    {
        constexpr uint8_t kSigMapCursorFriction[7]  = {0x0F, 0x29, 0x83, 0x00, 0x02, 0x00, 0x00};
        constexpr uint8_t kSigMapCursorAccel[7]     = {0x0F, 0x58, 0x93, 0x00, 0x02, 0x00, 0x00};
        constexpr uint8_t kSigMapCursorIntegrate[7] = {0x0F, 0x59, 0x8B, 0x00, 0x02, 0x00, 0x00};
        constexpr uint8_t kSigMapZoomIntegrate[8]   = {0xF3, 0x0F, 0x58, 0x91, 0xE8, 0x04, 0x00, 0x00};
        constexpr uint8_t kSigMapPanFollow[8]       = {0x0F, 0x5C, 0x4C, 0x24, 0x30, 0x0F, 0x59, 0xC8};

        const ru::hooks::MidHookSpec kMapUiSpecs[] = {
            // 2a. Exponential cursor friction: vel *= (1 - f)^(dT / dt30).
            {
                &g_uiCursorMidHook,
                0x1409AAAD5ULL,
                0x1409AA8E0ULL,
                0x1409AAC9EULL,
                kSigMapCursorFriction,
                sizeof(kSigMapCursorFriction),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    if (!ctx.rsi || !ctx.rbx) {
                        return;
                    }
                    const float rawDt = ctx.xmm10.f32[0];
                    const float dT = (std::isfinite(rawDt) && rawDt > 0.0f) ? rawDt : 0.0f;
                    const float frictionalForce = *reinterpret_cast<const float*>(ctx.rsi + 0x108);
                    const __m128 currentForce = _mm_loadu_ps(reinterpret_cast<const float*>(ctx.rbx + 0x200));
                    constexpr float kDt30 = 1.0f / 30.0f;
                    const float base = fb::clamp(1.0f - frictionalForce, 0.0001f, 1.0f);
                    const float stepRatio = fb::clamp(dT / kDt30, 0.0f, 10.0f);
                    const float speedMul = std::pow(base, stepRatio);
                    const __m128 scaled = _mm_mul_ps(currentForce, _mm_set1_ps(speedMul));
                    _mm_storeu_ps(ctx.xmm0.f32, scaled);
                },
                "MapUiCursorFriction",
                true,
            },
            // 2b. Exact continuous-time impulse scaling so steady-state velocity a/f and ramp match 30 FPS:
            //     vel_next = r * vel + a * (1 - r) / f, where r = (1 - f)^(dT / dt30).
            {
                &g_uiCursorAccelMidHook,
                0x1409AAB6EULL,
                0x1409AA8E0ULL,
                0x1409AAC9EULL,
                kSigMapCursorAccel,
                sizeof(kSigMapCursorAccel),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    if (!ctx.rsi) {
                        return;
                    }
                    const float rawDt = ctx.xmm10.f32[0];
                    const float dT = (std::isfinite(rawDt) && rawDt > 0.0f) ? rawDt : 0.0f;
                    const float frictionalForce = *reinterpret_cast<const float*>(ctx.rsi + 0x108);
                    constexpr float kDt30 = 1.0f / 30.0f;
                    const float stepRatio = fb::clamp(dT / kDt30, 0.0f, 10.0f);
                    float impulseScale = stepRatio;
                    if (std::isfinite(frictionalForce) && frictionalForce > 1e-5f) {
                        const float base = fb::clamp(1.0f - frictionalForce, 0.0001f, 1.0f);
                        impulseScale = (1.0f - std::pow(base, stepRatio)) / frictionalForce;
                    }
                    if (std::isfinite(impulseScale)) {
                        const __m128 accel = _mm_loadu_ps(ctx.xmm2.f32);
                        _mm_storeu_ps(ctx.xmm2.f32, _mm_mul_ps(accel, _mm_set1_ps(impulseScale)));
                    }
                },
                "MapUiCursorAccel",
                true,
            },
            // 2c. Linearize cursor position integration: pos += (dT * vel) * kDt30 instead of dT * vel * dT.
            {
                &g_uiCursorIntegrateMidHook,
                0x1409AAB8EULL,
                0x1409AA8E0ULL,
                0x1409AAC9EULL,
                kSigMapCursorIntegrate,
                sizeof(kSigMapCursorIntegrate),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    constexpr float kDt30 = 1.0f / 30.0f;
                    const float rawDt = ctx.xmm10.f32[0];
                    const float dT = (std::isfinite(rawDt) && rawDt > 0.0f) ? fb::clamp(rawDt, 0.0f, 0.333f) : 0.0f;
                    _mm_storeu_ps(ctx.xmm1.f32, _mm_set1_ps(dT));
                    _mm_storeu_ps(ctx.xmm0.f32, _mm_set1_ps(kDt30));
                },
                "MapUiCursorIntegrate",
                true,
            },
            // 2d. Linearize map zoom integration: zoom += dT * zoomVel * kDt30 instead of dT * zoomVel * dT.
            {
                &g_uiMapZoomMidHook,
                0x1409B4B4AULL,
                0x1409B4AF0ULL,
                0x1409B4EEEULL,
                kSigMapZoomIntegrate,
                sizeof(kSigMapZoomIntegrate),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    float zoomVel = 0.0f;
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rcx) ||
                        !ru::seh::SafeReadF32(ctx.rcx + 0x4F4ULL, zoomVel) ||
                        !std::isfinite(zoomVel)) {
                        return;
                    }
                    constexpr float kDt30 = 1.0f / 30.0f;
                    const float rawDt = ctx.xmm1.f32[0];
                    const float dT = (std::isfinite(rawDt) && rawDt > 0.0f) ? fb::clamp(rawDt, 0.0f, 0.333f) : 0.0f;
                    const float deltaZoom = dT * zoomVel * kDt30;
                    if (std::isfinite(deltaZoom)) {
                        ctx.xmm2.f32[0] = deltaZoom;
                    }
                },
                "MapUiZoomIntegrate",
                true,
            },
            // 2e. Scale AlignPanSpeed exponential map pan-follow to match vanilla 30 FPS convergence rate.
            {
                &g_uiMapPanMidHook,
                0x1409B4CBDULL,
                0x1409B4AF0ULL,
                0x1409B4EEEULL,
                kSigMapPanFollow,
                sizeof(kSigMapPanFollow),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    uintptr_t screenPtr = 0;
                    float rawDt = 0.0f;
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rcx) ||
                        !ru::seh::SafeReadPtr(ctx.rcx + 0xA0ULL, screenPtr) ||
                        !ru::seh::IsPlausibleUserPtr(screenPtr) ||
                        !ru::seh::SafeReadF32(screenPtr + 0x68ULL, rawDt) ||
                        !std::isfinite(rawDt)) {
                        return;
                    }
                    constexpr float kDt30 = 1.0f / 30.0f;
                    const float dT = (rawDt > 0.0f) ? rawDt : 0.0f;
                    const float stepRatio = fb::clamp(dT / kDt30, 0.0f, 10.0f);
                    const float alignPanSpeed = ctx.xmm0.f32[0];
                    const float mapWidth = ctx.xmm9.f32[0];
                    const float zoom = ctx.xmm6.f32[0];
                    const float denom = mapWidth * zoom;
                    const float k30 = alignPanSpeed * denom;
                    float scaledAlignPan = alignPanSpeed * stepRatio;
                    if (std::isfinite(k30) && std::isfinite(denom) && denom > 1e-6f && k30 > 1e-6f) {
                        const float base = fb::clamp(1.0f - k30, 0.0001f, 1.0f);
                        scaledAlignPan = (1.0f - std::pow(base, stepRatio)) / denom;
                    }
                    if (std::isfinite(scaledAlignPan)) {
                        _mm_storeu_ps(ctx.xmm0.f32, _mm_set1_ps(scaledAlignPan));
                    }
                },
                "MapUiPanFollow",
                true,
            },
        };
        (void)ru::hooks::InstallMidHookTable(kMapUiSpecs, sizeof(kMapUiSpecs) / sizeof(kMapUiSpecs[0]));
    }

    // 2b. AllDrive player rotating map ring: scale per-PostFrame step by actual render delta time (vs 30 Hz ref).
    {
        constexpr uintptr_t kAddrAllDriveMapRingStore = 0x140990072ULL;
        constexpr uint8_t kSigAllDriveMapRingStore[9] = {
            0xF3, 0x41, 0x0F, 0x11, 0x97, 0x80, 0x00, 0x00, 0x00,
        };
        const ru::hooks::MidHookSpec kMapRingSpec{
            &g_allDriveMapRingMidHook,
            kAddrAllDriveMapRingStore,
            0x14098FFF0ULL,
            0x14099033DULL,
            kSigAllDriveMapRingStore,
            sizeof(kSigAllDriveMapRingStore),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                if (!ru::seh::IsPlausibleUserPtr(ctx.r15) || !ru::seh::IsPlausibleUserPtr(ctx.rdx)) {
                    return;
                }
                float prevAngle = 0.0f;
                float rotSpeed  = 0.0f;
                if (!ru::seh::SafeReadF32(ctx.r15 + 0x80ULL, prevAngle) ||
                    !ru::seh::SafeReadF32(ctx.rdx + 0x50ULL, rotSpeed) ||
                    !std::isfinite(prevAngle) || !std::isfinite(rotSpeed)) {
                    return;
                }
                const float dtSec = ComputeMapRingDeltaSec(ctx.r15);
                const float scale = fb::clamp(dtSec * 30.0f, 0.0f, 4.0f);
                float newAngle = prevAngle - rotSpeed * scale;
                if (std::fabs(newAngle) > 36000.0f) {
                    newAngle = std::fmod(newAngle, 360.0f);
                }
                if (std::isfinite(newAngle)) {
                    ctx.xmm2.f32[0] = newAngle;
                }
            },
            "AllDriveMapRingRotation",
            true,
        };
        (void)ru::hooks::InstallMidHookTable(&kMapRingSpec, 1u);
    }

    // 2c. 30 Hz HUD bar/meter sub-tick smoothing (Bar, Meter, RotatableBar, TexturedBar).
    {
        static constexpr uint8_t kSigHudBarRender[11] = {
            0xE8, 0x4E, 0xD5, 0xFF, 0xFF, // call 0x14090edb0
            0x8B, 0x93, 0xF4, 0x00, 0x00, 0x00, // mov edx, dword ptr [rbx + 0xf4]
        };
        static constexpr uint8_t kSigHudMeterRender[11] = {
            0xF3, 0x0F, 0x11, 0x44, 0x24, 0x28, // movss dword ptr [rsp + 0x28], xmm0
            0x4C, 0x89, 0x4C, 0x24, 0x20,       // mov qword ptr [rsp + 0x20], r9
        };
        static constexpr uint8_t kSigHudTexBarClip[11] = {
            0x48, 0x63, 0x83, 0x00, 0x01, 0x00, 0x00, // movsxd rax, dword ptr [rbx + 0x100]
            0xF3, 0x0F, 0x5C, 0xF0,                   // subss xmm6, xmm0
        };

        const ru::hooks::MidHookSpec kHudSpecs[] = {
            {
                &g_hudBarRenderMidHook,
                0x14091185DULL,
                0x140911810ULL,
                0x1409118FBULL,
                kSigHudBarRender,
                sizeof(kSigHudBarRender),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rax)) {
                        return;
                    }
                    ctx.xmm3.f32[0] = SmoothHudGaugeValue(ctx.rax, ctx.xmm3.f32[0]);
                },
                "HudBarRenderSmooth",
                true,
            },
            {
                &g_hudMeterRenderMidHook,
                0x140912BA6ULL,
                0x140912AF0ULL,
                0x140912BF3ULL,
                kSigHudMeterRender,
                sizeof(kSigHudMeterRender),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rax)) {
                        return;
                    }
                    ctx.xmm0.f32[0] = SmoothHudGaugeValue(ctx.rax, ctx.xmm0.f32[0]);
                },
                "HudMeterRenderSmooth",
                true,
            },
            {
                &g_hudTexBarClipMidHook,
                0x140909E95ULL,
                0x140909E30ULL,
                0x14090A0A0ULL,
                kSigHudTexBarClip,
                sizeof(kSigHudTexBarClip),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    float rawVal = 0.0f;
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rax) || !ru::seh::SafeReadF32(ctx.rax, rawVal)) {
                        return;
                    }
                    const float smoothed = SmoothHudGaugeValue(ctx.rax, rawVal);
                    if (smoothed != rawVal) {
                        const float span = ctx.xmm6.f32[0] - ctx.xmm3.f32[0] - ctx.xmm7.f32[0];
                        const float scaled = span * smoothed;
                        if (std::isfinite(scaled)) {
                            ctx.xmm0.f32[0] = scaled;
                        }
                    }
                },
                "HudTexBarClipSmooth",
                true,
            },
        };
        (void)ru::hooks::InstallMidHookTable(kHudSpecs, sizeof(kHudSpecs) / sizeof(kHudSpecs[0]));
    }

    // 3. ClientUIScreenEffectEntity (native 0x78 allocation preserved; SideTable prevents 16B arena overflow)
    {
        ru::hooks::HookTransaction seTx;
        seTx.SetDrainCounter(&g_activeUiWorldCalls, 200);
        void* origSeDeinit = reinterpret_cast<void*>(kExpectedScreenEffectOnDeinit);
        void* origSeDtor   = reinterpret_cast<void*>(kExpectedScreenEffectDtor);
        o_screenEffectOnDeinit.store(reinterpret_cast<ScreenEffectOnDeinitFn>(origSeDeinit), std::memory_order_release);
        ScreenEffectDtorBridge::StoreOrig(origSeDtor);
        const ru::hooks::InlineHookSpec kSeInlineSpecs[] = {
            {&g_screenEffectCtorHook, 0x1409847F0ULL, 0x14098495EULL, nullptr, 0u, reinterpret_cast<void*>(&Hooked_ScreenEffect_Ctor), "ClientUIScreenEffectEntity::ctor", true},
            {&g_screenEffectOnInitHook, 0x14098C150ULL, 0x14098C24EULL, nullptr, 0u, reinterpret_cast<void*>(&Hooked_ScreenEffect_OnInit), "ClientUIScreenEffectEntity::onInit", true},
        };
        const ru::hooks::VtablePatchSpec kSeVtSpecs[] = {
            {kSlotScreenEffectOnDeinit, kExpectedScreenEffectOnDeinit, reinterpret_cast<void*>(&Hooked_ScreenEffect_OnDeinit), &origSeDeinit, "ClientUIScreenEffectEntity::onDeinit"},
            {kSlotScreenEffectDtor, kExpectedScreenEffectDtor, reinterpret_cast<void*>(&ScreenEffectDtorBridge::Primary), &origSeDtor, "ClientUIScreenEffectEntity::dtor"},
            {kSlotScreenEffectUpdaterDtor, kExpectedScreenEffectUpdaterDtor, ru::mem::MemberFuncToPtr(&ScreenEffectUpdaterProxy::dtorHook), nullptr, "ClientUIScreenEffectEntityUpdater::dtor"},
            {kSlotScreenEffectUpdaterPostQuery, kExpectedScreenEffectUpdaterPostQ, ru::mem::MemberFuncToPtr(&ScreenEffectUpdaterProxy::postQueryUpdateHook), nullptr, "ClientUIScreenEffectEntityUpdater::postQueryUpdate"},
        };
        if (seTx.AddInlineTable(kSeInlineSpecs, sizeof(kSeInlineSpecs) / sizeof(kSeInlineSpecs[0])) &&
            seTx.AddVtablePatchTable(kSeVtSpecs, sizeof(kSeVtSpecs) / sizeof(kSeVtSpecs[0]))) {
            seTx.Commit();
            o_screenEffectOnDeinit.store(reinterpret_cast<ScreenEffectOnDeinitFn>(origSeDeinit), std::memory_order_release);
            ScreenEffectDtorBridge::StoreOrig(origSeDtor);
        } else {
            seTx.Rollback();
            if (g_activeUiWorldCalls.IsZero()) {
                o_screenEffectOnDeinit.store(nullptr, std::memory_order_release);
                ScreenEffectDtorBridge::ClearOrig();
            }
        }
    }

    // 4. TransformMultiplierEntity (SideTable + DualPassUpdater fixes s_updater UAF & uninitialized arena reads)
    {
        ru::hooks::HookTransaction tmTx;
        tmTx.SetDrainCounter(&g_activeUiWorldCalls, 200);
        void* origTmDeinit = reinterpret_cast<void*>(kExpectedTransformMulOnDeinit);
        void* origTmDtor   = reinterpret_cast<void*>(kExpectedTransformMulDtor);
        o_transformMulOnDeinit.store(reinterpret_cast<TransformMulOnDeinitFn>(origTmDeinit), std::memory_order_release);
        TransformMulDtorBridge::StoreOrig(origTmDtor);
        const ru::hooks::InlineHookSpec kTmInlineSpecs[] = {
            {&g_transformMulOnCreateHook, 0x140221200ULL, 0x140221295ULL, nullptr, 0u, reinterpret_cast<void*>(&Hooked_TransformMul_OnCreate), "TransformMultiplierEntity::onCreate", true},
            {&g_transformMulOnInitHook, 0x1402233F0ULL, 0x140223489ULL, nullptr, 0u, reinterpret_cast<void*>(&Hooked_TransformMul_OnInit), "TransformMultiplierEntity::onInit", true},
            {&g_transformMulWriteOutHook, 0x140229F90ULL, 0x140229FB4ULL, nullptr, 0u, reinterpret_cast<void*>(&Hooked_TransformMul_WriteOut), "TransformMultiplierEntity::writeOut", true},
        };
        const ru::hooks::VtablePatchSpec kTmVtSpecs[] = {
            {kSlotTransformMulOnDeinit, kExpectedTransformMulOnDeinit, reinterpret_cast<void*>(&Hooked_TransformMul_OnDeinit), &origTmDeinit, "TransformMultiplierEntity::onDeinit"},
            {kSlotTransformMulDtor, kExpectedTransformMulDtor, reinterpret_cast<void*>(&TransformMulDtorBridge::Primary), &origTmDtor, "TransformMultiplierEntity::dtor"},
        };
        if (tmTx.AddInlineTable(kTmInlineSpecs, sizeof(kTmInlineSpecs) / sizeof(kTmInlineSpecs[0])) &&
            tmTx.AddVtablePatchTable(kTmVtSpecs, sizeof(kTmVtSpecs) / sizeof(kTmVtSpecs[0]))) {
            tmTx.Commit();
            o_transformMulOnDeinit.store(reinterpret_cast<TransformMulOnDeinitFn>(origTmDeinit), std::memory_order_release);
            TransformMulDtorBridge::StoreOrig(origTmDtor);
        } else {
            tmTx.Rollback();
            if (g_activeUiWorldCalls.IsZero()) {
                o_transformMulOnDeinit.store(nullptr, std::memory_order_release);
                TransformMulDtorBridge::ClearOrig();
            }
        }
    }

    // 4b. EMP ClientTargetingEntity / ClientTargetEntity reticle interpolation (PostFrame prio=0)
    {
        static constexpr uint8_t kPrologueTargetSlotUpdate[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x81,
            0xEC, 0x80, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xD9,
        };
        static constexpr uint8_t kPrologueTargetSetTransform[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
            0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x49,
        };
        static constexpr uint8_t kPrologueTargetSetTimers[16] = {
            0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x0F, 0x29,
            0x74, 0x24, 0x50, 0x0F, 0x29, 0x7C, 0x24, 0x40,
        };

        const bool helpersVerified =
            ru::hooks::VerifyFunctionPdataAndPrologue(
                kAddrTargetSetTransform, kAddrTargetSetTransformEnd,
                kPrologueTargetSetTransform, sizeof(kPrologueTargetSetTransform),
                "ClientTargetEntity::setTransform", true) &&
            ru::hooks::VerifyFunctionPdataAndPrologue(
                kAddrTargetSetTimers, kAddrTargetSetTimersEnd,
                kPrologueTargetSetTimers, sizeof(kPrologueTargetSetTimers),
                "ClientTargetEntity::setTimers", true);

        if (helpersVerified) {
            ru::hooks::HookTransaction empTx;
            empTx.SetDrainCounter(&g_activeUiWorldCalls, 200);
            void* origEmpDeinit = reinterpret_cast<void*>(kExpectedClientTargetDeinit);
            void* origEmpDtor   = reinterpret_cast<void*>(kExpectedClientTargetDtor);
            o_empTargetOnDeinit.store(reinterpret_cast<EmpTargetOnDeinitFn>(origEmpDeinit), std::memory_order_release);
            EmpTargetDtorBridge::StoreOrig(origEmpDtor);
            const ru::hooks::VtablePatchSpec kEmpVtSpecs[] = {
                {kSlotClientTargetOnDeinit, kExpectedClientTargetDeinit, reinterpret_cast<void*>(&Hooked_EmpTarget_OnDeinit), &origEmpDeinit, "ClientTargetEntity::onDeinit"},
                {kSlotClientTargetDtor, kExpectedClientTargetDtor, reinterpret_cast<void*>(&EmpTargetDtorBridge::Primary), &origEmpDtor, "ClientTargetEntity::dtor"},
            };
            if (empTx.AddInlineVerified(
                    g_targetSlotUpdateHook,
                    kAddrTargetSlotUpdate,
                    kAddrTargetSlotUpdateEnd,
                    kPrologueTargetSlotUpdate,
                    sizeof(kPrologueTargetSlotUpdate),
                    reinterpret_cast<void*>(&Hooked_TargetSlot_Update),
                    "ClientTargetingEntity::updateTargetSlot",
                    true) &&
                empTx.AddVtablePatchTable(kEmpVtSpecs, sizeof(kEmpVtSpecs) / sizeof(kEmpVtSpecs[0]))) {
                empTx.Commit();
                o_empTargetOnDeinit.store(reinterpret_cast<EmpTargetOnDeinitFn>(origEmpDeinit), std::memory_order_release);
                EmpTargetDtorBridge::StoreOrig(origEmpDtor);
            } else {
                empTx.Rollback();
                if (g_activeUiWorldCalls.IsZero()) {
                    o_empTargetOnDeinit.store(nullptr, std::memory_order_release);
                    EmpTargetDtorBridge::ClearOrig();
                }
            }
        }
    }

    // 5. Breakables & Debris responsiveness fixes (SP & MP safe; all client-local Havok/Debris):
    //    a) sub_14026B680 @ 0x14026B6F5: raise 80 mph (35.7624 m/s) launch clamp to 110 m/s (~246 mph)
    //       only for ClientPartComponent (0x14026B633, detached vehicle parts), keeping vanilla 80 mph
    //       for roadside ClientStaticModelGroupMember (0x14026B545) NoCollision props and splinters.
    //       At 0x14026B7E0, skip the premature setLinearVelocity overwrite for colliding roadside
    //       ClientDynamicModelEntity props ((flags & 0x200000) && !(flags & 0x400000)) when Effect-world
    //       swept collision is active so the car shadow hull strikes the prop in the same tick.
    //       At 0x14026B766, skip scatterDetachedShards for colliding roadside ClientDebrisCluster
    //       instances (DebrisClusterData::NoCollision == 0) for the same reason.
    //    b) sub_1401D0240 @ 0x1401D02E2: raise Havok debris activation budget from [2, 6] to [8, 16]/frame.
    //    c) DebrisManager::update (0x1401D1FD0) @ 0x1401D2041: poll Havok VFI transforms (0x1401D2780)
    //       BEFORE pushing to MeshStreamingManager::setInstanceTransform (0x1401CFF90 -> 0x1405DB180)
    //       to remove 1-frame stale render lag, and preserve the single vanilla [DebrisSystem+0x100]->vt[2]
    //       drain call when the deque is non-empty.
    {
        constexpr uintptr_t kAddrBreakableLoadClamp   = 0x14026B6ECULL;
        constexpr uintptr_t kAddrBreakableLaunchHook  = 0x14026B6F5ULL;
        constexpr uintptr_t kAddrBreakableClampConst  = 0x14142A8ACULL;
        constexpr uint8_t   kSigBreakableLoadClamp[9] = {
            0xF3, 0x44, 0x0F, 0x10, 0x05, 0xB7, 0xF1, 0x1B, 0x01,
        };
        constexpr uint8_t kSigBreakableLaunchHook[11] = {
            0x0F, 0x57, 0xFF, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
        };
        float vanillaClampMps = 0.0f;
        const bool okClampConst =
            ru::seh::SafeReadF32(kAddrBreakableClampConst, vanillaClampMps) &&
            std::fabs(vanillaClampMps - 35.7624f) < 0.01f;
        constexpr uintptr_t kRetAddrPartComponentVel       = 0x14026B633ULL;
        constexpr uintptr_t kRetAddrStaticModelGroupVel    = 0x14026B545ULL;
        // orig_rsp + 0x78 (push r14 + sub rsp, 0x70), shifted +8 by SafetyHookMid trampoline push.
        constexpr uintptr_t kApplyDetachedVelRetAddrOffset = 0x78ULL + ru::hooks::kSafetyHookMidRspShift;
        constexpr uintptr_t kAddrBreakableSetVelSite   = 0x14026B7E0ULL;
        constexpr uintptr_t kAddrBreakableSetVelResume = 0x14026B7EEULL;
        constexpr uint8_t   kSigBreakableSetVel[14]    = {
            0x0F, 0x29, 0x4C, 0x24, 0x30,             // movaps xmmword ptr [rsp + 0x30], xmm1
            0x48, 0x8B, 0x00,                         // mov rax, qword ptr [rax]
            0xFF, 0x90, 0x70, 0x01, 0x00, 0x00,       // call qword ptr [rax + 0x170]
        };
        constexpr uintptr_t kAddrBreakableScatterSite   = 0x14026B766ULL;
        constexpr uintptr_t kAddrBreakableScatterResume = 0x14026B770ULL;
        constexpr uint8_t   kSigBreakableScatter[10]    = {
            0x0F, 0x29, 0x4C, 0x24, 0x20,             // movaps xmmword ptr [rsp + 0x20], xmm1
            0xE8, 0x20, 0x09, 0xF6, 0xFF,             // call 0x1401CC090 (scatterDetachedShards)
        };
        constexpr uintptr_t kAddrDebrisBudgetHook    = 0x1401D02E2ULL;
        constexpr uint8_t   kSigDebrisBudgetHook[16] = {
            0x4D, 0x8D, 0xB5, 0x10, 0x02, 0x00, 0x00, 0x49,
            0x8B, 0x56, 0x08, 0x49, 0x2B, 0x16, 0x48, 0xC1,
        };
        const ru::hooks::MidHookSpec kBreakableSpecs[] = {
            {
                &g_breakableLaunchClampMidHook,
                kAddrBreakableLaunchHook,
                0x14026B6E3ULL,
                0x14026B814ULL,
                kSigBreakableLaunchHook,
                sizeof(kSigBreakableLaunchHook),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    uintptr_t retAddr = 0ULL;
                    if (!ru::seh::SafeReadPtr(ctx.rsp + kApplyDetachedVelRetAddrOffset, retAddr) ||
                        retAddr != kRetAddrPartComponentVel) {
                        return;
                    }
                    constexpr float kRaisedBreakableLaunchSpeedMps = 110.0f; // ~246 mph
                    if (std::isfinite(ctx.xmm8.f32[0]) && ctx.xmm8.f32[0] < kRaisedBreakableLaunchSpeedMps) {
                        ctx.xmm8.f32[0] = kRaisedBreakableLaunchSpeedMps;
                    }
                },
                "BreakableLaunchClamp",
                true,
            },
            {
                &g_breakableSkipVelMidHook,
                kAddrBreakableSetVelSite,
                0x14026B6E3ULL,
                0x14026B814ULL,
                kSigBreakableSetVel,
                sizeof(kSigBreakableSetVel),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    if (!ru::frostbite::IsDynamicModelSweptCollisionEnabled()) {
                        return;
                    }
                    uintptr_t retAddr = 0ULL;
                    if (!ru::seh::SafeReadPtr(ctx.rsp + kApplyDetachedVelRetAddrOffset, retAddr) ||
                        retAddr != kRetAddrStaticModelGroupVel) {
                        return;
                    }
                    uint32_t physFlags = 0u;
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rcx) ||
                        !ru::seh::SafeReadU32(ctx.rcx + 0x38ULL, physFlags)) {
                        return;
                    }
                    if ((physFlags & 0xF0u) == 0x30u &&
                        (physFlags & 0x200000u) != 0u &&
                        (physFlags & 0x400000u) == 0u) {
                        ctx.rip = kAddrBreakableSetVelResume;
                    }
                },
                "BreakableSkipVelOverwrite",
                true,
            },
            {
                &g_breakableSkipShardMidHook,
                kAddrBreakableScatterSite,
                0x14026B6E3ULL,
                0x14026B814ULL,
                kSigBreakableScatter,
                sizeof(kSigBreakableScatter),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    if (!ru::frostbite::IsDynamicModelSweptCollisionEnabled()) {
                        return;
                    }
                    uintptr_t retAddr = 0ULL;
                    if (!ru::seh::SafeReadPtr(ctx.rsp + kApplyDetachedVelRetAddrOffset, retAddr) ||
                        retAddr != kRetAddrStaticModelGroupVel) {
                        return;
                    }
                    uintptr_t clusterData = 0ULL;
                    uint8_t noCollision = 1u;
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rbx) ||
                        !ru::seh::SafeReadPtr(ctx.rbx + 0x30ULL, clusterData) ||
                        !ru::seh::IsPlausibleUserPtr(clusterData) ||
                        !ru::seh::SafeReadU8(clusterData + 0x104ULL, noCollision)) {
                        return;
                    }
                    if (noCollision == 0u) {
                        ctx.rip = kAddrBreakableScatterResume;
                    }
                },
                "BreakableSkipShardScatter",
                true,
            },
            {
                &g_debrisActivateBudgetMidHook,
                kAddrDebrisBudgetHook,
                0x1401D0240ULL,
                0x1401D07EFULL,
                kSigDebrisBudgetHook,
                sizeof(kSigDebrisBudgetHook),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);

                    uintptr_t qBeg = 0ULL;
                    uintptr_t qEnd = 0ULL;
                    if (!ru::seh::IsPlausibleUserPtr(ctx.r13) ||
                        !ru::seh::SafeReadPtr(ctx.r13 + 0x210ULL, qBeg) ||
                        !ru::seh::SafeReadPtr(ctx.r13 + 0x218ULL, qEnd) ||
                        qEnd <= qBeg) {
                        return;
                    }
                    const uint64_t pending = (qEnd - qBeg) >> 7;
                    if (pending == 0ULL) {
                        return;
                    }

                    uint32_t tickId = 0u;
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rbx) ||
                        !ru::seh::SafeReadU32(ctx.rbx + 0xE4ULL, tickId)) {
                        return;
                    }
                    DebrisManagerBudgetSlot* slot = GetDebrisBudgetSlot(ctx.rbx);
                    if (!slot) {
                        return;
                    }

                    // Never defer to 0 on initial cluster break (activated == 0);
                    // updateActiveShards destroys 0-active-shard clusters and leaks +0xEC.
                    bool hasActiveShards = false;
                    uintptr_t partHandleBuf = 0ULL;
                    int32_t partCap = 0;
                    int32_t partUnactivated = 0;
                    if (ru::seh::SafeReadPtr(ctx.r13 + 0xD0ULL, partHandleBuf) &&
                        ru::seh::IsPlausibleUserPtr(partHandleBuf) &&
                        ru::seh::SafeReadI32(partHandleBuf + 0x0ULL, partCap) &&
                        ru::seh::SafeReadI32(partHandleBuf + 0x4ULL, partUnactivated)) {
                        hasActiveShards = (partCap > partUnactivated);
                    }

                    const float rawBudget = ctx.xmm1.f32[0];
                    uint32_t raised = 8u;
                    if (std::isfinite(rawBudget) && rawBudget > 8.0f) {
                        raised = (rawBudget >= 16.0f) ? 16u : static_cast<uint32_t>(rawBudget);
                    }
                    const uint32_t vanilla = static_cast<uint32_t>(ctx.rax);
                    uint32_t desired = (raised > vanilla) ? raised : vanilla;
                    if (pending < static_cast<uint64_t>(desired)) {
                        desired = static_cast<uint32_t>(pending);
                    }

                    uint32_t granted = 0u;
                    uint64_t expected = slot->packedState.load(std::memory_order_acquire);
                    for (;;) {
                        bool init = false;
                        uint32_t budgetTick = 0u;
                        int32_t rem = 0;
                        UnpackDebrisBudgetState(expected, init, budgetTick, rem);

                        const int32_t tickDiff = static_cast<int32_t>(tickId - budgetTick);
                        if (!init || tickDiff > 0 || tickDiff < -1) {
                            budgetTick = tickId;
                            rem = static_cast<int32_t>(kMaxDebrisShardsPerTick);
                        }

                        if (rem <= 0) {
                            if (hasActiveShards) {
                                granted = 0u;
                                break;
                            }
                            granted = 1u;
                            const uint64_t nextState = PackDebrisBudgetState(budgetTick, 0);
                            if (expected == nextState ||
                                slot->packedState.compare_exchange_weak(
                                    expected, nextState, std::memory_order_acq_rel, std::memory_order_acquire)) {
                                break;
                            }
                            continue;
                        }

                        granted = (desired <= static_cast<uint32_t>(rem))
                            ? desired
                            : static_cast<uint32_t>(rem);
                        const int32_t nextRem = rem - static_cast<int32_t>(granted);
                        const uint64_t nextState = PackDebrisBudgetState(budgetTick, nextRem);
                        if (slot->packedState.compare_exchange_weak(
                                expected, nextState, std::memory_order_acq_rel, std::memory_order_acquire)) {
                            break;
                        }
                    }

                    if (granted == 0u) {
                        // Compensate the unconditional +8.0f tail add to m_lightProbeUpdateTime (+0x254).
                        float probeTime = 0.0f;
                        if (ru::seh::SafeReadF32(ctx.r13 + 0x254ULL, probeTime) &&
                            std::isfinite(probeTime)) {
                            (void)ru::seh::WriteFieldSafeNoProtect<float>(
                                ctx.r13 + 0x254ULL, probeTime - 8.0f);
                        }
                        ctx.rax = 0ULL;
                        return;
                    }

                    ctx.rax = static_cast<uintptr_t>(granted);
                },
                "DebrisActivationBudget",
                true,
            },
        };

        if (okClampConst &&
            ru::hooks::VerifyPrologueBytes(
                kAddrBreakableLoadClamp, kSigBreakableLoadClamp, sizeof(kSigBreakableLoadClamp),
                "BreakableLaunchClampLoad")) {
            (void)ru::hooks::InstallMidHookTable(&kBreakableSpecs[0], 1u);
        } else {
            ru::log::Warn(
                "UiAndWorldInterpolation: BreakableLaunchClamp signature/const mismatch (const=%.4f); skipping.",
                vanillaClampMps);
        }
        (void)ru::hooks::InstallMidHookTable(&kBreakableSpecs[1], 3u);

        constexpr uintptr_t kAddrDebrisMgrReorderHook = 0x1401D2041ULL;
        constexpr uintptr_t kAddrDebrisMgrPollVfi     = 0x1401D2780ULL;
        constexpr uintptr_t kAddrDebrisMgrPushPool    = 0x1401CFF90ULL;
        constexpr uint8_t   kSigDebrisMgrReorder[20]  = {
            0x0F, 0x28, 0xCE, 0x48, 0x8B, 0xCB, 0xE8, 0x44, 0xDF, 0xFF,
            0xFF, 0x48, 0x8B, 0x8B, 0x00, 0x01, 0x00, 0x00, 0x48, 0x8B,
        };
        constexpr uint8_t kSigDebrisMgrPollVfi[16] = {
            0x48, 0x8B, 0xC4, 0x53, 0x57, 0x41, 0x55, 0x48,
            0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48, 0x8B,
        };
        constexpr uint8_t kSigDebrisMgrPushPool[16] = {
            0x48, 0x8B, 0xC4, 0x53, 0x56, 0x57, 0x41, 0x54,
            0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00, 0x0F,
        };
        if (ru::hooks::VerifyPrologueBytes(
                kAddrDebrisMgrPollVfi, kSigDebrisMgrPollVfi, sizeof(kSigDebrisMgrPollVfi),
                "DebrisManagerPollVfi") &&
            ru::hooks::VerifyPrologueBytes(
                kAddrDebrisMgrPushPool, kSigDebrisMgrPushPool, sizeof(kSigDebrisMgrPushPool),
                "DebrisManagerPushPool")) {
            const ru::hooks::MidHookSpec kReorderSpec{
                &g_debrisManagerUpdateMidHook,
                kAddrDebrisMgrReorderHook,
                0x1401D1FD0ULL,
                0x1401D207EULL,
                kSigDebrisMgrReorder,
                sizeof(kSigDebrisMgrReorder),
                [](SafetyHookContext& ctx) {
                    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                    if (!ru::seh::IsPlausibleUserPtr(ctx.rbx)) {
                        return;
                    }
                    void* mgr = reinterpret_cast<void*>(ctx.rbx);
                    const float dt = ctx.xmm6.f32[0];
                    using DebrisStepFn  = void(__fastcall*)(void*, float);
                    using DebrisDrainFn = void(__fastcall*)(void*);
                    auto pollVfi  = reinterpret_cast<DebrisStepFn>(0x1401D2780ULL);
                    auto pushPool = reinterpret_cast<DebrisStepFn>(0x1401CFF90ULL);

                    // Poll current-frame Havok VFI transforms before pushing them to MeshStreamingManager::setInstanceTransform.
                    pollVfi(mgr, dt);
                    pushPool(mgr, dt);

                    // Reset this manager's budget for the upcoming frame after pushPool finishes
                    // so draining to 0 during post-frame update does not starve next-frame breaks.
                    uint32_t curTick = 0u;
                    if (ru::seh::SafeReadU32(ctx.rbx + 0xE4ULL, curTick)) {
                        if (DebrisManagerBudgetSlot* slot = GetDebrisBudgetSlot(ctx.rbx)) {
                            slot->packedState.store(
                                PackDebrisBudgetState(curTick + 1u, static_cast<int32_t>(kMaxDebrisShardsPerTick)),
                                std::memory_order_release);
                        }
                    }

                    // Vanilla calls [mgr+0x100]->vt[2] once after the pool push. Checking head != tail
                    // avoids unnecessary indirect calls on the normally empty queue.
                    uintptr_t queuePtr = 0;
                    if (ru::seh::SafeReadPtr(ctx.rbx + 0x100ULL, queuePtr) &&
                        ru::seh::IsPlausibleUserPtr(queuePtr)) {
                        uintptr_t vtablePtr = 0;
                        uintptr_t drainVa   = 0;
                        uintptr_t head      = 0;
                        uintptr_t tail      = 0;
                        if (ru::seh::SafeReadPtr(queuePtr, vtablePtr) &&
                            ru::seh::IsPlausibleUserPtr(vtablePtr) &&
                            ru::seh::SafeReadPtr(vtablePtr + 0x10ULL, drainVa) &&
                            ru::seh::IsPlausibleUserPtr(drainVa) &&
                            ru::seh::SafeReadPtr(queuePtr + 0x30ULL, head) &&
                            ru::seh::SafeReadPtr(queuePtr + 0x50ULL, tail) &&
                            head != tail) {
                            auto drainFn = reinterpret_cast<DebrisDrainFn>(drainVa);
                            drainFn(reinterpret_cast<void*>(queuePtr));
                        }
                    }

                    // Resume at `0x1401D2064: mov bl, 1` -> SRW unlock -> epilogue.
                    ctx.rip = 0x1401D2064ULL;
                },
                "DebrisManagerUpdateReorder",
                true,
            };
            (void)ru::hooks::InstallMidHookTable(&kReorderSpec, 1u);
        }

        // DebrisManager::pollPhysicsTransforms skips writing [rsp+0x20..0x5F] when
        // (rbp->flags & 0xF) != 7, leaving uninitialized stack garbage copied to [rsi+0x00..0x3F].
        // Seed [origRsp+0x20..0x5F] from the existing transform at [rsi+0x00..0x3F] in that case.
        constexpr uintptr_t kAddrDebrisPollChunkBeg  = 0x1401D27A8ULL;
        constexpr uintptr_t kAddrDebrisPollChunkEnd  = 0x1401D296EULL;
        constexpr uintptr_t kAddrDebrisPollCheckSite = 0x1401D2818ULL;
        constexpr uint8_t   kSigDebrisPollCheck[9]   = {
            0x45, 0x0F, 0xB6, 0xF4, // movzx r14d, r12b
            0x83, 0xE0, 0x0F,       // and eax, 0xf
            0x3C, 0x07,             // cmp al, 7
        };
        const ru::hooks::MidHookSpec kPollGuardSpec{
            &g_debrisPollUninitGuardMidHook,
            kAddrDebrisPollCheckSite,
            kAddrDebrisPollChunkBeg,
            kAddrDebrisPollChunkEnd,
            kSigDebrisPollCheck,
            sizeof(kSigDebrisPollCheck),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeUiWorldCalls);
                if ((ctx.rax & 0xFULL) == 7ULL || !ru::seh::IsPlausibleUserPtr(ctx.rsi)) {
                    return;
                }
                uintptr_t existingTransform[8]{};
                for (size_t i = 0u; i < 8u; ++i) {
                    if (!ru::seh::SafeReadPtr(ctx.rsi + i * sizeof(uintptr_t), existingTransform[i])) {
                        return;
                    }
                }
                const uintptr_t origRsp = ctx.rsp + ru::hooks::kSafetyHookMidRspShift;
                for (size_t i = 0u; i < 8u; ++i) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(
                        origRsp + 0x20ULL + i * sizeof(uintptr_t), existingTransform[i]);
                }
            },
            "DebrisPollUninitGuard",
            true,
        };
        (void)ru::hooks::InstallMidHookTable(&kPollGuardSpec, 1u);
    }

    ru::log::Debug(
        "UiAndWorldInterpolation: installed (ScreenEffect, TransformMultiplier, EmpTarget=%d, MapUi=%d/%d/%d/%d/%d, HudBars=%d/%d/%d, ProcAnim rigid=%d/%d composite=%d/%d static=%d/%d helper=%d, Breakables launch=%d/skipVel=%d/skipShard=%d/budget=%d/debrisOrder=%d).",
        static_cast<bool>(*g_targetSlotUpdateHook) ? 1 : 0,
        static_cast<bool>(*g_uiCursorMidHook) ? 1 : 0,
        static_cast<bool>(*g_uiCursorAccelMidHook) ? 1 : 0,
        static_cast<bool>(*g_uiCursorIntegrateMidHook) ? 1 : 0,
        static_cast<bool>(*g_uiMapZoomMidHook) ? 1 : 0,
        static_cast<bool>(*g_uiMapPanMidHook) ? 1 : 0,
        static_cast<bool>(*g_hudBarRenderMidHook) ? 1 : 0,
        static_cast<bool>(*g_hudMeterRenderMidHook) ? 1 : 0,
        static_cast<bool>(*g_hudTexBarClipMidHook) ? 1 : 0,
        static_cast<bool>(*g_rigidMeshProcAnimMidHook) ? 1 : 0,
        static_cast<bool>(*g_rigidMeshProcAnimSimpleMidHook) ? 1 : 0,
        static_cast<bool>(*g_compositeMeshProcAnimMidHook) ? 1 : 0,
        static_cast<bool>(*g_compositeMeshProcAnimSimpleMidHook) ? 1 : 0,
        static_cast<bool>(*g_staticMeshProcAnimMidHook) ? 1 : 0,
        static_cast<bool>(*g_staticMeshProcAnimSimpleMidHook) ? 1 : 0,
        static_cast<bool>(*g_procAnimWindHelperHook) ? 1 : 0,
        static_cast<bool>(*g_breakableLaunchClampMidHook) ? 1 : 0,
        static_cast<bool>(*g_breakableSkipVelMidHook) ? 1 : 0,
        static_cast<bool>(*g_breakableSkipShardMidHook) ? 1 : 0,
        static_cast<bool>(*g_debrisActivateBudgetMidHook) ? 1 : 0,
        static_cast<bool>(*g_debrisManagerUpdateMidHook) ? 1 : 0);
}

} // namespace ru::interp
