// SPDX-License-Identifier: MIT
#include "profiler/EngineProbes.h"
#include "profiler/BootLoadProfiler.h"
#include "profiler/ProfilerCommon.h"
#include "profiler/ProfilerCore.h"
#include "profiler/ProfilerHostClient.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/Time.h"

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#pragma warning(pop)

#include <array>
#include <atomic>
#include <cstdint>
#include <type_traits>

namespace ru::profiler {
namespace {

#define PROF_ZONE(name) ZoneNamedN(___tracy_prof_zone, name, tracy::IsProfilerStarted())

std::atomic<uint32_t> g_mainTid{0};
std::atomic<uint32_t> g_serverTid{0};
std::atomic<uint32_t> g_renderTid{0};

std::atomic<uint32_t> g_wakeupCount{0};
std::atomic<uint32_t> g_primaryIslands{0};
std::atomic<uint32_t> g_effectIslands{0};
std::atomic<uint32_t> g_toiQueueCount{0};

void PublishHavokCounts() noexcept {
    SetHavokCounts(
        g_wakeupCount.load(std::memory_order_relaxed),
        g_primaryIslands.load(std::memory_order_relaxed),
        g_effectIslands.load(std::memory_order_relaxed),
        g_toiQueueCount.load(std::memory_order_relaxed));
}

void RecordThreadNameOnce(std::atomic<uint32_t>& slot, const char* name) noexcept {
    const uint32_t tid = GetCurrentThreadId();
    uint32_t expected = 0;
    if (slot.compare_exchange_strong(expected, tid, std::memory_order_relaxed) && tracy::IsProfilerStarted()) {
        tracy::SetThreadName(name);
    }
}

enum class TimingKind : uint8_t {
    None = 0,
    Subsystem,
    LockWait,
};

enum class ProbeId : size_t {
    MainUpdate = 0,
    MainWaitServer,
    ServerJob,
    GameTimeTick,
    ClientUpdate,
    ClientRender,
    JoinRenderJob,
    GameRendererRender,
    RenderDispatchJob,
    DxBeginFrame,
    DxPresentScreens,
    SetThreadName,

    HavokStep,
    HavokWakeup,
    HavokPrimary,
    HavokEffect,
    HavokAsync,
    HavokToi,
    HavokRecollide,
    DebrisUpdate,

    CasBundleUpdate,
    TerrainChunkUpdate,
    VisualTerrainJobs,
    TexPollUploads,
    DxTexUpload,
    MeshPollReads,
    MeshFlushReads,
    MeshCreateBuffers,
    ShaderUpdateSolutions,
    AsyncIoService,
    DeferredCreate,
    DeferredDestroy,
    EnlightenUpdate,
    EnlightenSyncRadiosity,
    SoundUpdate,
    DacMixTick,
    SoundStreamPoolUpdate,
    AudioCoreLock,
    ClientInstallPending,
    EntityWorldPreFrame,
    ClientUpdateInput,
    ClientStepSimTicks,
    ClientLevelPostFrame,
    AcquireDxLock,
    GeneralAlloc,

    Count
};

constexpr size_t kProbeCount = static_cast<size_t>(ProbeId::Count);

struct ProbeDesc {
    uintptr_t   start;
    uintptr_t   end;
    const char* label;
    bool        exactEnd;
    TimingKind  timing;
    SubsystemId subsystem;
};

constexpr std::array<ProbeDesc, kProbeCount> kProbes = {{
    // Frame and thread orchestration.
    { 0x14000C380ULL, 0x14000CAB1ULL, "Main::update",                               true,  TimingKind::Subsystem, SubsystemId::Main            },
    { 0x14000CB70ULL, 0x14000CBD4ULL, "Main::waitForServerJob",                     true,  TimingKind::LockWait,  SubsystemId::LockWait        },
    { 0x14000E520ULL, 0x14000E5AAULL, "Main::serverJobEntry",                       true,  TimingKind::Subsystem, SubsystemId::ServerJob       },
    { 0x1403B7230ULL, 0x1403B78B5ULL, "GameTime::tick",                             true,  TimingKind::Subsystem, SubsystemId::GameTime        },
    { 0x140281470ULL, 0x140281D07ULL, "Client::update",                             true,  TimingKind::Subsystem, SubsystemId::Client          },
    { 0x140282380ULL, 0x140282C70ULL, "Client::render",                             true,  TimingKind::None,      SubsystemId::Main            },
    { 0x1402A2C40ULL, 0x1402A2C4DULL, "GameRenderer::joinUpdateJob",                true,  TimingKind::LockWait,  SubsystemId::LockWait        },
    { 0x1402A6B70ULL, 0x1402A72BEULL, "GameRenderer::render",                       true,  TimingKind::Subsystem, SubsystemId::RenderJob       },
    { 0x1402A72C0ULL, 0x1402A72F5ULL, "GameRenderer::renderDispatchJobEntry",       true,  TimingKind::None,      SubsystemId::Main            },
    { 0x1405E5360ULL, 0x1405E53A1ULL, "Dx11RenderDevice::beginFrameAndWaitGpuFence",true,  TimingKind::LockWait,  SubsystemId::LockWait        },
    { 0x1405EC9D0ULL, 0x1405ECFA2ULL, "Dx11RenderDevice::presentScreens",           true,  TimingKind::None,      SubsystemId::Main            },
    { 0x1401B3CD0ULL, 0x1401B3D44ULL, "SetThreadName",                              true,  TimingKind::None,      SubsystemId::Main            },

    // Havok physics.
    { 0x1405308B0ULL, 0x140530BB7ULL, "HavokPhysicsManager::step",                  true,  TimingKind::Subsystem, SubsystemId::Havok           },
    { 0x14052D750ULL, 0x14052D7B0ULL, "Havok::processDelayedWakeup",                true,  TimingKind::None,      SubsystemId::Main            },
    { 0x140531E50ULL, 0x140531EE3ULL, "Havok::stepPrimaryWorld",                    true,  TimingKind::Subsystem, SubsystemId::HavokPrimary    },
    { 0x140531A90ULL, 0x140531B0EULL, "Havok::stepEffectWorld",                     true,  TimingKind::Subsystem, SubsystemId::HavokEffect     },
    { 0x140530BC0ULL, 0x140530E94ULL, "HavokJobRunner::stepMultithreaded",          true,  TimingKind::None,      SubsystemId::Main            },
    { 0x140E04A90ULL, 0x140E04E1CULL, "Havok::advanceToiEvents",                    true,  TimingKind::Subsystem, SubsystemId::HavokToi        },
    { 0x140DFD660ULL, 0x140DFD67CULL, "Havok::recollideAfterToi",                   false, TimingKind::None,      SubsystemId::Main            },
    { 0x1401D1FD0ULL, 0x1401D207EULL, "DebrisManager::update",                      true,  TimingKind::None,      SubsystemId::Main            },

    // Streaming, world, audio, locks, allocator.
    { 0x14017E920ULL, 0x14017E9E7ULL, "CasBundleReadManager::update",               true,  TimingKind::Subsystem, SubsystemId::Streaming       },
    { 0x14060F000ULL, 0x14060F4D9ULL, "TerrainChunkStreamer::update",               true,  TimingKind::Subsystem, SubsystemId::TerrainChunk    },
    { 0x140628600ULL, 0x140628FA7ULL, "VisualTerrain::createUpdateJobs",            true,  TimingKind::Subsystem, SubsystemId::VisualTerrain   },
    { 0x1405B2050ULL, 0x1405B22B3ULL, "TextureStreaming::pollCompletedUploads",     true,  TimingKind::Subsystem, SubsystemId::TexUpload       },
    { 0x1405F7D40ULL, 0x1405F8124ULL, "DxTextureUploader::processPendingUploads",   true,  TimingKind::Subsystem, SubsystemId::TexUpload       },
    { 0x1405DB360ULL, 0x1405DB37CULL, "MeshStreaming::pollCompletedReads",          true,  TimingKind::Subsystem, SubsystemId::MeshRead        },
    { 0x1405BD1B0ULL, 0x1405BD4D3ULL, "MeshStreaming::flushPendingMeshReads",       true,  TimingKind::Subsystem, SubsystemId::MeshRead        },
    { 0x1405D5120ULL, 0x1405D528FULL, "MeshLod::createBuffers",                     true,  TimingKind::Subsystem, SubsystemId::MeshRead        },
    { 0x14060B010ULL, 0x14060B0B5ULL, "ShaderSystem::updateSurfaceSolutions",       true,  TimingKind::Subsystem, SubsystemId::Streaming       },
    { 0x140124150ULL, 0x140124183ULL, "AsyncIoManager::serviceChannel",             true,  TimingKind::Subsystem, SubsystemId::AsyncIo         },
    { 0x140271930ULL, 0x140271A27ULL, "DeferredMemberCreator::update",              true,  TimingKind::Subsystem, SubsystemId::DeferredCreate  },
    { 0x140271A30ULL, 0x140271A4CULL, "DeferredMemberDestroyer::update",            true,  TimingKind::Subsystem, SubsystemId::DeferredDestroy },
    { 0x14068E3A0ULL, 0x14068EF04ULL, "EnlightenRenderer::drawUpdate",              true,  TimingKind::Subsystem, SubsystemId::Enlighten       },
    // Runs inside EnlightenRenderer::drawUpdate, which already records inclusive Enlighten ticks.
    { 0x140696840ULL, 0x14069686BULL, "EnlightenRuntime::syncRadiosityModifiers",   true,  TimingKind::None,      SubsystemId::Main            },
    { 0x14034B630ULL, 0x14034B662ULL, "SoundManager::update",                       false, TimingKind::Subsystem, SubsystemId::Audio           },
    // Skip Tracy zone emission on RT audio mix thread (Dac::mixTick) to keep audio callbacks wait-free.
    { 0x14101A450ULL, 0x14101A47FULL, "Dac::mixTick",                               true,  TimingKind::None,      SubsystemId::Main            },
    { 0x14108EA90ULL, 0x14108EAE2ULL, "SoundStreamPoolManager::update",             true,  TimingKind::None,      SubsystemId::Main            },
    { 0x140FF3380ULL, 0x0ULL,         "AudioCore::System::lock",                    false, TimingKind::None,      SubsystemId::LockWait        },
    { 0x140282200ULL, 0x140282280ULL, "Client::installPendingLevel",                true,  TimingKind::None,      SubsystemId::Main            },
    { 0x1403AE810ULL, 0x1403AE868ULL, "EntityWorld::preFrameUpdate",                true,  TimingKind::None,      SubsystemId::Main            },
    { 0x14027C3B0ULL, 0x14027C49CULL, "Client::updateInput",                        true,  TimingKind::None,      SubsystemId::Main            },
    { 0x140282C70ULL, 0x140282DA2ULL, "Client::stepSimulationTicks",                true,  TimingKind::None,      SubsystemId::Main            },
    { 0x14027EB90ULL, 0x14027EC69ULL, "ClientLevel::postFrameUpdate",               true,  TimingKind::None,      SubsystemId::Main            },
    { 0x1405E4A40ULL, 0x1405E4A6DULL, "Dx11RenderDevice::acquireThreadOwnership",   true,  TimingKind::None,      SubsystemId::LockWait        },
    { 0x14074B4B0ULL, 0x14074B559ULL, "GeneralAllocator::alloc",                    true,  TimingKind::None,      SubsystemId::Main            },
}};

ru::NoDestruct<SafetyHookInline> g_hooks[kProbeCount]{};

template <ProbeId Id>
ru::NoDestruct<SafetyHookInline>& HookSlot() noexcept {
    return g_hooks[static_cast<size_t>(Id)];
}

template <ProbeId Id, typename R, typename... Args>
R ProbeDetour(Args... args) {
    constexpr size_t kIdx = static_cast<size_t>(Id);
    constexpr const ProbeDesc& desc = kProbes[kIdx];
    static constexpr tracy::SourceLocationData s_loc{
        desc.label, __FUNCTION__, __FILE__, __LINE__, 0
    };
    constexpr bool kEmitTracy = (Id != ProbeId::DacMixTick);
    const int64_t t0 = (desc.timing != TimingKind::None) ? ru::time::NowQpc() : 0;
    if constexpr (std::is_void_v<R>) {
        if constexpr (kEmitTracy) {
            tracy::ScopedZone ___tracy_prof_zone(&s_loc, 0, tracy::IsProfilerStarted());
            g_hooks[kIdx]->call<void>(args...);
        } else {
            g_hooks[kIdx]->call<void>(args...);
        }
        if constexpr (desc.timing == TimingKind::Subsystem) {
            AddSubsystemTicks(desc.subsystem, ru::time::NowQpc() - t0);
        } else if constexpr (desc.timing == TimingKind::LockWait) {
            AddLockWaitTicks(ru::time::NowQpc() - t0);
        }
    } else {
        R ret{};
        if constexpr (kEmitTracy) {
            tracy::ScopedZone ___tracy_prof_zone(&s_loc, 0, tracy::IsProfilerStarted());
            ret = g_hooks[kIdx]->call<R>(args...);
        } else {
            ret = g_hooks[kIdx]->call<R>(args...);
        }
        if constexpr (desc.timing == TimingKind::Subsystem) {
            AddSubsystemTicks(desc.subsystem, ru::time::NowQpc() - t0);
        } else if constexpr (desc.timing == TimingKind::LockWait) {
            AddLockWaitTicks(ru::time::NowQpc() - t0);
        }
        return ret;
    }
}

bool Hooked_MainUpdate(void* self) {
    RecordThreadNameOnce(g_mainTid, "Main");
    const int64_t t0 = ru::time::NowQpc();
    RecordBootLoadMainTick();
    bool r = true;
    {
        PROF_ZONE("Main::update");
        r = HookSlot<ProbeId::MainUpdate>()->call<bool>(self);
    }
    AddSubsystemTicks(SubsystemId::Main, ru::time::NowQpc() - t0);
    return r;
}

void Hooked_ServerJobEntry(void* self, uint64_t a2, uint64_t a3, uint64_t a4) {
    RecordThreadNameOnce(g_serverTid, "ServerJob");
    const int64_t t0 = ru::time::NowQpc();
    {
        PROF_ZONE("Main::serverJobEntry");
        HookSlot<ProbeId::ServerJob>()->call<void>(self, a2, a3, a4);
    }
    AddSubsystemTicks(SubsystemId::ServerJob, ru::time::NowQpc() - t0);
}

void Hooked_GameRendererRender(void* self) {
    RecordThreadNameOnce(g_renderTid, "RenderJob");
    const int64_t t0 = ru::time::NowQpc();
    {
        PROF_ZONE("GameRenderer::render");
        HookSlot<ProbeId::GameRendererRender>()->call<void>(self);
    }
    AddSubsystemTicks(SubsystemId::RenderJob, ru::time::NowQpc() - t0);
}

void Hooked_RenderDispatchJob() {
    RecordThreadNameOnce(g_renderTid, "RenderJob");
    PROF_ZONE("GameRenderer::renderDispatchJobEntry");
    HookSlot<ProbeId::RenderDispatchJob>()->call<void>();
}

bool SafeCopyCStrDirect(const char* src, char* dst, size_t dstSize) noexcept {
    if (dst == nullptr || dstSize == 0u) {
        return false;
    }
    dst[0] = '\0';
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(src))) {
        return false;
    }
    __try {
        for (size_t i = 0u; i + 1u < dstSize; ++i) {
            const char c = src[i];
            dst[i] = c;
            if (c == '\0') {
                return i > 0u;
            }
        }
        dst[dstSize - 1u] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dst[0] = '\0';
        return false;
    }
}

void Hooked_SetThreadName(void* threadObj, const char* name) {
    HookSlot<ProbeId::SetThreadName>()->call<void>(threadObj, name);
    if (threadObj == nullptr || name == nullptr) {
        return;
    }
    uintptr_t dataPtr = 0;
    uint32_t tid = 0;
    char buf[64]{};
    if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(threadObj), dataPtr) &&
        dataPtr != 0 &&
        ru::seh::SafeReadU32(dataPtr + 0x8u, tid) &&
        tid == GetCurrentThreadId() &&
        tracy::IsProfilerStarted() &&
        SafeCopyCStrDirect(name, buf, sizeof(buf))) {
        tracy::SetThreadName(buf);
    }
}

void Hooked_HavokWakeup(void* self) {
    const auto base = reinterpret_cast<uintptr_t>(self);
    uint32_t q1 = 0, q2 = 0;
    ru::seh::SafeReadU32(base + 0x1E0u, q1);
    ru::seh::SafeReadU32(base + 0x200u, q2);
    g_wakeupCount.store(q1 + q2, std::memory_order_relaxed);
    PublishHavokCounts();
    PROF_ZONE("Havok::processDelayedWakeup");
    HookSlot<ProbeId::HavokWakeup>()->call<void>(self);
}

uint64_t Hooked_HavokPrimary(void* innerMgr, float dt) {
    uintptr_t world = 0;
    uint32_t islands = 0;
    if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(innerMgr) + 0x38u, world) && world != 0) {
        ru::seh::SafeReadU32(world + 0x48u, islands);
        g_primaryIslands.store(islands, std::memory_order_relaxed);
        PublishHavokCounts();
    }
    const int64_t t0 = ru::time::NowQpc();
    uint64_t r = 0;
    {
        PROF_ZONE("Havok::stepPrimaryWorld");
        r = HookSlot<ProbeId::HavokPrimary>()->call<uint64_t>(innerMgr, dt);
    }
    AddSubsystemTicks(SubsystemId::HavokPrimary, ru::time::NowQpc() - t0);
    return r;
}

void Hooked_HavokEffect(void* physMgr, float dt) {
    uintptr_t innerMgr = 0, wrapper = 0, world = 0;
    uint32_t islands = 0;
    if (ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(physMgr) + 0x50u, innerMgr) && innerMgr != 0 &&
        ru::seh::SafeReadPtr(innerMgr + 0xC8u, wrapper) && wrapper != 0 &&
        ru::seh::SafeReadPtr(wrapper, world) && world != 0) {
        ru::seh::SafeReadU32(world + 0x48u, islands);
        g_effectIslands.store(islands, std::memory_order_relaxed);
        PublishHavokCounts();
    }
    const int64_t t0 = ru::time::NowQpc();
    {
        PROF_ZONE("Havok::stepEffectWorld");
        HookSlot<ProbeId::HavokEffect>()->call<void>(physMgr, dt);
    }
    AddSubsystemTicks(SubsystemId::HavokEffect, ru::time::NowQpc() - t0);
}

uint32_t Hooked_HavokToi(void* sim, float dt) {
    uint32_t toiCount = 0;
    ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(sim) + 0x48u, toiCount);
    g_toiQueueCount.store(toiCount, std::memory_order_relaxed);
    PublishHavokCounts();
    const int64_t t0 = ru::time::NowQpc();
    uint32_t r = 0;
    {
        PROF_ZONE("Havok::advanceToiEvents");
        r = HookSlot<ProbeId::HavokToi>()->call<uint32_t>(sim, dt);
    }
    AddSubsystemTicks(SubsystemId::HavokToi, ru::time::NowQpc() - t0);
    return r;
}

void Hooked_AudioCoreLock(void* self) {
    const int64_t t0 = ru::time::NowQpc();
    {
        PROF_ZONE("AudioCore::System::lock");
        HookSlot<ProbeId::AudioCoreLock>()->call<void>(self);
    }
    const int64_t dt = ru::time::NowQpc() - t0;
    if (ru::time::QpcToMs(dt) > 0.05) {
        AddLockWaitTicks(dt);
    }
}

uint64_t Hooked_ClientStepSimTicks(void* self, void* a2, void* a3, uint64_t a4, uint64_t a5) {
    PROF_ZONE("Client::stepSimulationTicks");
    RecordBootLoadSimStep();
    return HookSlot<ProbeId::ClientStepSimTicks>()->call<uint64_t>(self, a2, a3, a4, a5);
}

void Hooked_AcquireDxLock(void* self) {
    const int64_t t0 = ru::time::NowQpc();
    HookSlot<ProbeId::AcquireDxLock>()->call<void>(self);
    const int64_t dt = ru::time::NowQpc() - t0;
    if (ru::time::QpcToMs(dt) > 0.05) {
        AddLockWaitTicks(dt);
    }
}

void* Hooked_GeneralAlloc(void* self, uint64_t size, uint64_t a3, uint64_t a4, uint32_t a5) {
    AddAllocStat(size);
    return HookSlot<ProbeId::GeneralAlloc>()->call<void*>(self, size, a3, a4, a5);
}

void WrapAntiLagWait(void (*fn)(void*), void* ctx) noexcept {
    PROF_ZONE("AntiLag2::wait");
    if (fn != nullptr) {
        fn(ctx);
    }
}

bool InstallLeafInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label,
    const uint8_t* expectedBytes,
    size_t expectedSize) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    const size_t checkLen = (expectedSize > 16u) ? expectedSize : 16u;
    if (!ru::mem::IsMemoryReadable(target, checkLen)) {
        ru::log::Warn("Profiler: leaf target unreadable for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    if (expectedBytes != nullptr && expectedSize > 0u) {
        if (IsJmpStub(target)) {
            if (!IsRuHookedTarget(target)) {
                ru::log::Warn("Profiler: unexpected jump stub at leaf %s @ 0x%llX; skipping.",
                              label ? label : "<unnamed>",
                              static_cast<unsigned long long>(target));
                return false;
            }
        } else if (!ru::hooks::VerifyPrologueBytes(target, expectedBytes, expectedSize, label)) {
            return false;
        }
    }
    return CreateAndEnableProfilerInlineHook(slot, target, detour, label);
}

const std::array<void*, kProbeCount> kDetours = {{
    reinterpret_cast<void*>(&Hooked_MainUpdate),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::MainWaitServer,         void,     void*>),
    reinterpret_cast<void*>(&Hooked_ServerJobEntry),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::GameTimeTick,           void,     void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::ClientUpdate,           void,     void*, uint64_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::ClientRender,           uint8_t,  void*, void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::JoinRenderJob,          uint64_t, void*>),
    reinterpret_cast<void*>(&Hooked_GameRendererRender),
    reinterpret_cast<void*>(&Hooked_RenderDispatchJob),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::DxBeginFrame,           bool,     void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::DxPresentScreens,       void,     void*, uint64_t>),
    reinterpret_cast<void*>(&Hooked_SetThreadName),

    reinterpret_cast<void*>(&ProbeDetour<ProbeId::HavokStep,              void,     void*, float*, uint64_t, uint64_t>),
    reinterpret_cast<void*>(&Hooked_HavokWakeup),
    reinterpret_cast<void*>(&Hooked_HavokPrimary),
    reinterpret_cast<void*>(&Hooked_HavokEffect),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::HavokAsync,             void,     void*, float>),
    reinterpret_cast<void*>(&Hooked_HavokToi),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::HavokRecollide,         void,     void*, uint64_t, uint64_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::DebrisUpdate,           bool,     void*, float>),

    reinterpret_cast<void*>(&ProbeDetour<ProbeId::CasBundleUpdate,        uint64_t, void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::TerrainChunkUpdate,     uint64_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::VisualTerrainJobs,      void*,    void*, void*, uint32_t, void*, void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::TexPollUploads,         void,     void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::DxTexUpload,            void,     void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::MeshPollReads,          void,     void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::MeshFlushReads,         uint8_t,  void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::MeshCreateBuffers,      void,     void*, void*, uint64_t, uint64_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::ShaderUpdateSolutions,  void,     void*, uint64_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::AsyncIoService,         void,     void*, uint64_t, uint64_t, uint64_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::DeferredCreate,         void,     void*, const void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::DeferredDestroy,        uint64_t, void*, const void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::EnlightenUpdate,        void,     void*, void*, uint32_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::EnlightenSyncRadiosity, void,     void*, int8_t>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::SoundUpdate,            void,     void*, float, uint32_t, void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::DacMixTick,             void,     void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::SoundStreamPoolUpdate,  uint64_t, void*>),
    reinterpret_cast<void*>(&Hooked_AudioCoreLock),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::ClientInstallPending,   void,     void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::EntityWorldPreFrame,    void,     void*, void*>),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::ClientUpdateInput,      uint64_t, void*, float, uint64_t>),
    reinterpret_cast<void*>(&Hooked_ClientStepSimTicks),
    reinterpret_cast<void*>(&ProbeDetour<ProbeId::ClientLevelPostFrame,   uint64_t, void*, void*>),
    reinterpret_cast<void*>(&Hooked_AcquireDxLock),
    reinterpret_cast<void*>(&Hooked_GeneralAlloc),
}};

} // namespace

void InstallEngineProbes() noexcept {
    constexpr uint8_t kSigAudioCoreLock[16] = {
        0x48, 0x8B, 0x81, 0x00, 0x01, 0x00, 0x00, 0x48,
        0x85, 0xC0, 0x75, 0x0E, 0x48, 0x8B, 0x89, 0x18,
    };

    int ok = 0;
    for (size_t i = 0; i < kProbeCount; ++i) {
        const ProbeDesc& p = kProbes[i];
        if (i == static_cast<size_t>(ProbeId::AudioCoreLock)) {
            if (InstallLeafInlineHook(
                    g_hooks[i], p.start, kDetours[i], p.label,
                    kSigAudioCoreLock, sizeof(kSigAudioCoreLock))) {
                ++ok;
            }
            continue;
        }
        if (InstallChainedInlineHook(g_hooks[i], p.start, p.end, kDetours[i], p.label, p.exactEnd)) {
            ++ok;
        }
    }

    if (const auto* api = GetActiveProfilerHostApi(); api != nullptr && api->setAntiLagWaitWrapCallback != nullptr) {
        api->setAntiLagWaitWrapCallback(&WrapAntiLagWait);
    } else {
        ru::events::SetAntiLagWaitWrapCallback(&WrapAntiLagWait);
    }

    ru::log::Debug("Profiler: installed %d engine probe hook(s).", ok);
}

} // namespace ru::profiler
