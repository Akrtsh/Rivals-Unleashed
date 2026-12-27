// SPDX-License-Identifier: MIT
#include "profiler/BootLoadProfiler.h"
#include "profiler/ProfilerCommon.h"

#include "core/Logger.h"
#include "core/NoDestruct.h"

#include <windows.h>
#include <intrin.h>

#pragma intrinsic(_ReturnAddress)

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <ostream>
#include <utility>

namespace ru::profiler {
namespace {

enum class BootPhase : uint8_t {
    PreMainInit = 0,
    MainInit,
    PostMainToServer,
    FrontEndLoad,
    Hp2LevelLoad,
    Hp2PostFinalize,
    PostHideout,
    Count
};

constexpr size_t kPhaseCount = static_cast<size_t>(BootPhase::Count);

constexpr std::array<const char*, kPhaseCount> kPhaseNames = {{
    "PreMainInit",
    "MainInit",
    "PostMainToServer",
    "FrontEndLoad",
    "Hp2LevelLoad",
    "Hp2PostFinalize",
    "PostHideout",
}};

constexpr std::array<const char*, static_cast<size_t>(SubsystemId::Count)> kSubsystemLabels = {{
    "Main",
    "ServerJob",
    "GameTime",
    "Client",
    "RenderJob",
    "Gpu",
    "Havok",
    "HavokPrimary",
    "HavokEffect",
    "HavokToi",
    "Streaming",
    "TerrainChunk",
    "VisualTerrain",
    "TexUpload",
    "MeshRead",
    "AsyncIo",
    "DeferredCreate",
    "DeferredDestroy",
    "Enlighten",
    "Audio",
    "Ui",
    "LockWait",
}};

enum class BootProbeId : size_t {
    // Pass 1 probes (39)
    MainInit = 0,
    MainInitFileSystem,
    MainInitSettings,
    MainBaseInitSettings,
    DxCreateAdapter,
    DxDeviceInit,
    DxCreateDevice,
    DxInitAmdAdl,
    DxInitAmdDxExt,
    DxInitNvApi,
    DxCreateDefaultTextures,
    DxCreateSwapChain,
    DxDetectMultiGpu,
    GameRendererInit,
    GameRendererPostLoadInit,
    ClientCtor,
    ServerCtor,
    OnlineRootInit,
    OriginSdkStartup,
    NfsUiInitSubsystems,
    ShaderProgDbLoad,
    ShaderDbLoad,
    ShaderDbLoadVs,
    ShaderDbLoadPs,
    ShaderDbCreateNative,
    ShaderWaitJobs,
    EbxPartitionProcess,
    CasBundleSynth,
    CasDecompressRunSync,
    ClientLevelUpdateLoad,
    ClientLevelInit,
    ClientLevelFinalize,
    ServerLevelUpdateLoad,
    ServerLevelInit,
    TerrainStepSyncLoads,
    SubLevelTrackerUpdate,
    UiLoadingShow,
    UiLoadingHide,
    RaceStreamComplete,
    // Pass 2 standard 4-GPR probes (21)
    MainCreateWindow,
    RaceClientCtor,
    ProfileOptionsCtor,
    Win32InputCreateSingleton,
    InputManagerInit,
    InputManagerCreateDevices,
    DxFindOutputMonitor,
    SoundManagerInit,
    AudioCoreManagerCtor,
    NfsUiInit,
    UiSystemInit,
    UiSystemInitRenderBackend,
    UiSystemInitFontLib,
    SuperBundleMount,
    ClientSubLevelCreateEntities,
    SubLevelManagerLoad,
    LevelLoadBpBundles,
    BpBundleStartLoadSubLevel,
    GfxCreateInstance,
    UiBundleLoadedMsg,
    UiBundleUpdate,
    StandardCount
};

enum class CustomProbeId : size_t {
    ClientEnterState = 0,
    LuaOptionSetCtor,
    DxFindClosestMode,
    MountBundlesAsync,
    ThreadSleep,
    ClientSubLevelSpawn,
    SwfMovieInit,
    SubLevelMgrUpdate,
    Count
};

constexpr size_t kStandardProbeCount = static_cast<size_t>(BootProbeId::StandardCount);
constexpr size_t kCustomProbeCount   = static_cast<size_t>(CustomProbeId::Count);
constexpr size_t kTotalProbeCount    = kStandardProbeCount + kCustomProbeCount;
constexpr size_t kMaxMilestones      = 384u;
constexpr size_t kMaxSleepCallers    = 32u;

struct BootProbeDesc {
    uintptr_t   start;
    uintptr_t   end;
    const char* label;
    bool        milestone;
};

constexpr std::array<BootProbeDesc, kStandardProbeCount> kStandardProbes = {{
    { 0x1400091E0ULL, 0x1400097E6ULL, "Main::init",                                             true  },
    { 0x14000A350ULL, 0x14000A82CULL, "Main::initFileSystem",                                   true  },
    { 0x14000BD70ULL, 0x14000BDF1ULL, "Main::initSettings",                                     true  },
    { 0x14000AF30ULL, 0x14000BD6FULL, "MainBase::initSettings",                                 true  },
    { 0x1405E8E20ULL, 0x1405E951AULL, "DxRenderer::createAdapter",                              true  },
    { 0x1405F0A10ULL, 0x1405F0F31ULL, "Dx11RenderDevice::init",                                 true  },
    { 0x1405E99C0ULL, 0x1405EA699ULL, "DxRenderer::createDevice",                               true  },
    { 0x1405F0430ULL, 0x1405F047FULL, "Dx11RenderDevice::initAmdAdl",                           true  },
    { 0x1405F0630ULL, 0x1405F066AULL, "Dx11RenderDevice::initAmdDxExt",                         true  },
    { 0x1405F0750ULL, 0x1405F07AAULL, "Dx11RenderDevice::initNvApi",                            true  },
    { 0x1405E9730ULL, 0x1405E97DDULL, "Dx11RenderDevice::createAllDefaultTextures",             true  },
    { 0x1405EB0F0ULL, 0x1405EB5D7ULL, "DxRenderer::createSwapChain",                            true  },
    { 0x1405EB6F0ULL, 0x1405EB736ULL, "Dx11RenderDevice::detectMultiGpuTopology",               true  },
    { 0x1402A2430ULL, 0x1402A29BBULL, "GameRenderer::init",                                     true  },
    { 0x1402A51D0ULL, 0x1402A5294ULL, "GameRenderer::postLoadInit",                             true  },
    { 0x1402752B0ULL, 0x140275E16ULL, "Client::Client",                                         true  },
    { 0x1403EC260ULL, 0x1403ECB14ULL, "Server::Server",                                         true  },
    { 0x1407940E0ULL, 0x140794732ULL, "OnlineRoot::init",                                       true  },
    { 0x140EC0600ULL, 0x140EC06B9ULL, "OriginSDK::Startup",                                     true  },
    { 0x1407B13D0ULL, 0x1407B14F2ULL, "NFSUISystem::initSubsystems",                            true  },
    { 0x1405F2E00ULL, 0x1405F3AC6ULL, "DxShaderProgramDatabase::load",                          true  },
    { 0x140605150ULL, 0x140605279ULL, "DxShaderDatabase::load",                                 true  },
    { 0x1406063E0ULL, 0x140606B5CULL, "DxShaderDatabase::loadVertexShaders",                    true  },
    { 0x140605E40ULL, 0x140605FA3ULL, "DxShaderDatabase::loadPixelShaders",                     true  },
    { 0x140601690ULL, 0x140601B2DULL, "DxShaderDatabase::createNativeShaders",                  true  },
    { 0x140604FF0ULL, 0x140605144ULL, "ShaderSystem::waitAllDatabaseShaderCreateJobs",          false },
    { 0x1401A11F0ULL, 0x1401A1660ULL, "StreamingPartitionReader::process",                      false },
    { 0x14018B850ULL, 0x14018BF17ULL, "CasBundleCache::getOrSynthesizeBundle",                  false },
    { 0x14012A6E0ULL, 0x14012A76DULL, "CasDecompressJob::runSync",                              false },
    { 0x140282020ULL, 0x1402821F8ULL, "ClientLevel::updateLoad",                                false },
    { 0x14027C740ULL, 0x14027CB6FULL, "ClientLevel::initialize",                                true  },
    { 0x14027B570ULL, 0x14027B680ULL, "ClientLevel::finalize",                                  true  },
    { 0x1403F71C0ULL, 0x1403F732EULL, "ServerLevel::updateLoad",                                false },
    { 0x1403F0320ULL, 0x1403F0A5FULL, "ServerLevel::initialize",                                true  },
    { 0x14061E8D0ULL, 0x14061E91DULL, "TerrainStreamingManager::stepSyncLoads",                 false },
    { 0x1403B2D70ULL, 0x1403B36AEULL, "SubLevelBundleTracker::update",                          false },
    { 0x1407AD390ULL, 0x1407AD47CULL, "UiLoadingScreen::show",                                  true  },
    { 0x1407AE6B0ULL, 0x1407AE79CULL, "UiLoadingScreen::hide",                                  true  },
    { 0x1407E6100ULL, 0x1407E6166ULL, "ClientRaceStreamControlEntity::notifyStreamingComplete", true  },
    // Pass 2 standard 4-GPR probes
    { 0x140007430ULL, 0x140007536ULL, "Main::createWindow",                                     true  },
    { 0x1407546D0ULL, 0x14075471DULL, "RaceClient::RaceClient",                                 true  },
    { 0x140294400ULL, 0x1402945C3ULL, "ProfileOptionsManager::ctor",                            true  },
    { 0x140343AA0ULL, 0x140343B5EULL, "Win32InputDeviceManager::createSingleton",               true  },
    { 0x14028B1E0ULL, 0x14028B21EULL, "InputManager::init",                                     true  },
    { 0x14028B220ULL, 0x14028B5B3ULL, "InputManager::createDevices",                            true  },
    { 0x1405EE5A0ULL, 0x1405EE662ULL, "Dx11RenderDevice::findOutputMonitorForScreen",           true  },
    { 0x140346090ULL, 0x14034626AULL, "SoundManager::init",                                     true  },
    { 0x141069610ULL, 0x14106A04FULL, "AudioCoreManager::ctor",                                 true  },
    { 0x1407AE7A0ULL, 0x1407AE7B9ULL, "NFSUISystem::init",                                      true  },
    { 0x1403544D0ULL, 0x1403546B2ULL, "UISystem::init",                                         true  },
    { 0x1403529E0ULL, 0x140352AEAULL, "UISystem::initRenderBackend",                            true  },
    { 0x140354F20ULL, 0x140354FD8ULL, "UISystem::initFontLib",                                  true  },
    { 0x14018DB90ULL, 0x14018E5BBULL, "SuperBundleBackend::mountSuperBundle",                   true  },
    { 0x14027CC20ULL, 0x14027CC3FULL, "ClientSubLevelManager::internalCreateEntities",          false },
    { 0x1403AC9F0ULL, 0x1403ACD8EULL, "SubLevelManager::load",                                  false },
    { 0x1403ACD90ULL, 0x1403ACEC6ULL, "Level::loadBlueprintBundleResources",                    true  },
    { 0x140A5D8B0ULL, 0x140A5D97BULL, "BlueprintBundleStreamer::startLoadSubLevel",             false },
    { 0x140C00BF0ULL, 0x140C00D3CULL, "GFxMovieDefImpl::CreateInstance",                        false },
    { 0x14036B7F0ULL, 0x14036B8B1ULL, "UIBundleManager::sendBundleLoadedMessage",               true  },
    { 0x14037CE50ULL, 0x14037D060ULL, "UIBundleManager::update",                                false },
}};

constexpr std::array<BootProbeDesc, kCustomProbeCount> kCustomProbes = {{
    { 0x14027AC90ULL, 0x14027B124ULL, "Client::enterState",                                     true  },
    { 0x1402764E0ULL, 0x14027706EULL, "LuaOptionSetManager::ctor",                              true  },
    { 0x1405E4730ULL, 0x1405E4761ULL, "Dx11Screen::findClosestDisplayMode",                     true  },
    { 0x140178AA0ULL, 0x140178AF9ULL, "ResourceManager::mountBundlesAsync",                     false },
    { 0x1401B4060ULL, 0x1401B407BULL, "EA::Thread::ThreadSleep",                                false },
    { 0x14027A030ULL, 0x14027A1DDULL, "ClientSubLevelManager::spawnSubLevelFromGhost",          false },
    { 0x1406674D0ULL, 0x140667563ULL, "UIScaleformMovieDef::initFromSwfMovie",                  false },
    { 0x1403B36B0ULL, 0x1403B3719ULL, "SubLevelManager::update",                                false },
}};

constexpr size_t CustomStatIdx(CustomProbeId id) noexcept {
    return kStandardProbeCount + static_cast<size_t>(id);
}

const char* GetProbeLabel(size_t statIdx) noexcept {
    if (statIdx < kStandardProbeCount) {
        return kStandardProbes[statIdx].label;
    }
    return kCustomProbes[statIdx - kStandardProbeCount].label;
}

struct ProbeStats {
    std::atomic<uint64_t> calls{0};
    std::atomic<int64_t>  totalTicks{0};
    std::atomic<int64_t>  maxTicks{0};
    std::atomic<int64_t>  firstStartQpc{0};
    std::atomic<int64_t>  lastEndQpc{0};
};

struct PhaseStats {
    std::atomic<int64_t>  startQpc{0};
    std::atomic<int64_t>  endQpc{0};
    std::atomic<uint64_t> mainTicks{0};
    std::atomic<uint64_t> simSteps{0};
    std::atomic<uint64_t> presentFrames{0};
    std::atomic<int64_t>  lastPresentQpc{0};
    std::atomic<int64_t>  presentDtSumTicks{0};
    std::atomic<int64_t>  presentDtMinTicks{0};
    std::atomic<int64_t>  presentDtMaxTicks{0};
    std::atomic<uint64_t> presentDtSamples{0};
    std::atomic<uint64_t> presentDropsOver50ms{0};
    std::atomic<uint64_t> sleepCalls{0};
    std::atomic<int64_t>  sleepTicks{0};
    std::atomic<uint64_t> subLevelUpdates{0};
    std::atomic<int64_t>  casDecompTicks{0};
    std::atomic<int64_t>  subsystemTicks[static_cast<size_t>(SubsystemId::Count)]{};
};

struct SleepCallerBucket {
    std::atomic<uintptr_t> addr{0};
    std::atomic<uint64_t>  calls{0};
    std::atomic<uint64_t>  reqMs{0};
    std::atomic<int64_t>   actualTicks{0};
    std::atomic<uint32_t>  phaseMask{0};
};

struct MilestoneRecord {
    std::atomic<bool> ready{false};
    int64_t           startQpc  = 0;
    int64_t           endQpc    = 0;
    DWORD             tid       = 0;
    int32_t           detail    = 0;
    bool              hasDetail = false;
    const char*       label     = "";
};

ru::NoDestruct<SafetyHookInline> g_stdHooks[kStandardProbeCount]{};
ru::NoDestruct<SafetyHookInline> g_customHooks[kCustomProbeCount]{};
ProbeStats                       g_stats[kTotalProbeCount]{};
PhaseStats                       g_phaseStats[kPhaseCount]{};
SleepCallerBucket                g_sleepCallers[kMaxSleepCallers]{};
MilestoneRecord                  g_milestones[kMaxMilestones]{};

std::atomic<uint8_t>  g_currentPhase{0};
std::atomic<size_t>   g_milestoneWrite{0};
std::atomic<int64_t>  g_originQpc{0};
std::atomic<int64_t>  g_firstPresentQpc{0};
std::atomic<bool>     g_firstPresentRecorded{false};
std::atomic<uint32_t> g_hideCount{0};
std::atomic<uint32_t> g_finalizeCount{0};
std::atomic<bool>     g_installed{false};

void AtomicStoreMinNonZero(std::atomic<int64_t>& target, int64_t value) noexcept {
    int64_t cur = target.load(std::memory_order_relaxed);
    while (cur == 0 || value < cur) {
        if (target.compare_exchange_weak(cur, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return;
        }
    }
}

void AtomicStoreMax(std::atomic<int64_t>& target, int64_t value) noexcept {
    int64_t cur = target.load(std::memory_order_relaxed);
    while (value > cur) {
        if (target.compare_exchange_weak(cur, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return;
        }
    }
}

size_t CurrentPhaseIdx() noexcept {
    const uint8_t p = g_currentPhase.load(std::memory_order_acquire);
    return (p < static_cast<uint8_t>(kPhaseCount)) ? static_cast<size_t>(p) : (kPhaseCount - 1u);
}

void AdvanceBootPhase(BootPhase nextPhase, int64_t nowQpc) noexcept {
    uint8_t cur = g_currentPhase.load(std::memory_order_acquire);
    const uint8_t target = static_cast<uint8_t>(nextPhase);
    while (cur < target) {
        if (g_currentPhase.compare_exchange_weak(cur, target, std::memory_order_acq_rel, std::memory_order_acquire)) {
            for (uint8_t p = cur; p < target; ++p) {
                int64_t endZero = 0;
                g_phaseStats[p].endQpc.compare_exchange_strong(
                    endZero, nowQpc, std::memory_order_release, std::memory_order_relaxed);
                if (p + 1u < static_cast<uint8_t>(kPhaseCount)) {
                    int64_t startZero = 0;
                    g_phaseStats[p + 1u].startQpc.compare_exchange_strong(
                        startZero, nowQpc, std::memory_order_release, std::memory_order_relaxed);
                }
            }
            return;
        }
    }
}

void RecordMilestone(const char* label, int64_t startQpc, int64_t endQpc, DWORD tid, bool hasDetail = false, int32_t detail = 0) noexcept {
    const size_t slot = g_milestoneWrite.fetch_add(1u, std::memory_order_acq_rel);
    if (slot >= kMaxMilestones) {
        return;
    }
    MilestoneRecord& m = g_milestones[slot];
    m.startQpc  = startQpc;
    m.endQpc    = endQpc;
    m.tid       = tid;
    m.hasDetail = hasDetail;
    m.detail    = detail;
    m.label     = label;
    m.ready.store(true, std::memory_order_release);
}

void RecordSampleStats(size_t statIdx, int64_t startQpc, int64_t endQpc) noexcept {
    const int64_t dt = (endQpc >= startQpc) ? (endQpc - startQpc) : 0;
    ProbeStats& s = g_stats[statIdx];
    s.calls.fetch_add(1u, std::memory_order_relaxed);
    s.totalTicks.fetch_add(dt, std::memory_order_relaxed);
    AtomicStoreMax(s.maxTicks, dt);
    AtomicStoreMinNonZero(s.firstStartQpc, startQpc);
    AtomicStoreMax(s.lastEndQpc, endQpc);
}

void RecordSleepCaller(uintptr_t retAddr, uint32_t reqMs, int64_t dt, size_t phaseIdx) noexcept {
    if (phaseIdx >= static_cast<size_t>(BootPhase::PostHideout) || retAddr == 0u) {
        return;
    }
    const uint32_t bit = 1u << static_cast<uint32_t>(phaseIdx);
    for (size_t i = 0; i < kMaxSleepCallers; ++i) {
        SleepCallerBucket& b = g_sleepCallers[i];
        uintptr_t cur = b.addr.load(std::memory_order_acquire);
        if (cur == retAddr) {
            b.calls.fetch_add(1u, std::memory_order_relaxed);
            b.reqMs.fetch_add(reqMs, std::memory_order_relaxed);
            b.actualTicks.fetch_add(dt, std::memory_order_relaxed);
            b.phaseMask.fetch_or(bit, std::memory_order_relaxed);
            return;
        }
        if (cur == 0u) {
            if (b.addr.compare_exchange_strong(cur, retAddr, std::memory_order_acq_rel, std::memory_order_acquire) ||
                cur == retAddr) {
                b.calls.fetch_add(1u, std::memory_order_relaxed);
                b.reqMs.fetch_add(reqMs, std::memory_order_relaxed);
                b.actualTicks.fetch_add(dt, std::memory_order_relaxed);
                b.phaseMask.fetch_or(bit, std::memory_order_relaxed);
                return;
            }
        }
    }
}

template <BootProbeId Id>
uint64_t BootProbeDetour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    constexpr size_t kIdx = static_cast<size_t>(Id);
    const int64_t t0 = QueryQpcNow();
    if constexpr (Id == BootProbeId::MainInit) {
        AdvanceBootPhase(BootPhase::MainInit, t0);
    } else if constexpr (Id == BootProbeId::ServerCtor) {
        AdvanceBootPhase(BootPhase::FrontEndLoad, t0);
    }

    const uint64_t ret = g_stdHooks[kIdx]->call<uint64_t>(a1, a2, a3, a4);
    const int64_t t1 = QueryQpcNow();
    const int64_t dt = (t1 >= t0) ? (t1 - t0) : 0;

    RecordSampleStats(kIdx, t0, t1);
    if constexpr (Id == BootProbeId::CasDecompressRunSync) {
        g_phaseStats[CurrentPhaseIdx()].casDecompTicks.fetch_add(dt, std::memory_order_relaxed);
    }

    if constexpr (Id == BootProbeId::MainInit) {
        AdvanceBootPhase(BootPhase::PostMainToServer, t1);
    } else if constexpr (Id == BootProbeId::ClientLevelFinalize) {
        if (g_finalizeCount.fetch_add(1u, std::memory_order_relaxed) + 1u == 2u) {
            AdvanceBootPhase(BootPhase::Hp2PostFinalize, t1);
        }
    }

    if constexpr (Id == BootProbeId::UiLoadingShow || Id == BootProbeId::UiLoadingHide) {
        RecordMilestone(kStandardProbes[kIdx].label, t0, t1, GetCurrentThreadId(), true, static_cast<int32_t>(a2 & 1u));
    } else if constexpr (kStandardProbes[kIdx].milestone) {
        RecordMilestone(kStandardProbes[kIdx].label, t0, t1, GetCurrentThreadId());
    }

    if constexpr (Id == BootProbeId::UiLoadingHide) {
        const uint32_t seq = g_hideCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (seq == 1u) {
            AdvanceBootPhase(BootPhase::Hp2LevelLoad, t1);
        } else if (seq == 2u) {
            AdvanceBootPhase(BootPhase::PostHideout, t1);
        }
        if (seq <= 2u) {
            char reason[64]{};
            std::snprintf(reason, sizeof(reason), "UiLoadingScreen::hide #%u", seq);
            LogBootLoadSummary(reason);
        }
    }
    return ret;
}

using BootProbeDetourFn = uint64_t(*)(uint64_t, uint64_t, uint64_t, uint64_t);

template <size_t... Is>
constexpr auto MakeDetourTable(std::index_sequence<Is...>) noexcept {
    return std::array<BootProbeDetourFn, sizeof...(Is)>{{
        &BootProbeDetour<static_cast<BootProbeId>(Is)>...
    }};
}

constexpr auto kStandardDetours = MakeDetourTable(std::make_index_sequence<kStandardProbeCount>{});

// Custom-ABI detours preserving exact register/XMM/stack layouts.
void Detour_ClientEnterState(void* self, int32_t state) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::ClientEnterState);
    const int64_t t0 = QueryQpcNow();
    g_customHooks[kCustomIdx]->call<void>(self, state);
    const int64_t t1 = QueryQpcNow();
    RecordSampleStats(CustomStatIdx(CustomProbeId::ClientEnterState), t0, t1);
    RecordMilestone(kCustomProbes[kCustomIdx].label, t0, t1, GetCurrentThreadId(), true, state);
}

void* Detour_LuaOptionSetCtor(
    void* self,
    uint64_t a2,
    uint64_t a3,
    float a4,
    uint64_t a5,
    uint64_t a6,
    uint64_t a7,
    uint64_t a8,
    uint64_t a9,
    uint64_t a10) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::LuaOptionSetCtor);
    const int64_t t0 = QueryQpcNow();
    void* ret = g_customHooks[kCustomIdx]->call<void*>(self, a2, a3, a4, a5, a6, a7, a8, a9, a10);
    const int64_t t1 = QueryQpcNow();
    RecordSampleStats(CustomStatIdx(CustomProbeId::LuaOptionSetCtor), t0, t1);
    RecordMilestone(kCustomProbes[kCustomIdx].label, t0, t1, GetCurrentThreadId());
    return ret;
}

uint64_t Detour_DxFindClosestMode(uint64_t a1, uint64_t a2, uint64_t a3, float a4, uint64_t a5, uint64_t a6) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::DxFindClosestMode);
    const int64_t t0 = QueryQpcNow();
    const uint64_t ret = g_customHooks[kCustomIdx]->call<uint64_t>(a1, a2, a3, a4, a5, a6);
    const int64_t t1 = QueryQpcNow();
    RecordSampleStats(CustomStatIdx(CustomProbeId::DxFindClosestMode), t0, t1);
    RecordMilestone(kCustomProbes[kCustomIdx].label, t0, t1, GetCurrentThreadId());
    return ret;
}

uint64_t Detour_MountBundlesAsync(
    uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
    uint64_t a5, uint64_t a6, uint64_t a7) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::MountBundlesAsync);
    const int64_t t0 = QueryQpcNow();
    const uint64_t ret = g_customHooks[kCustomIdx]->call<uint64_t>(a1, a2, a3, a4, a5, a6, a7);
    const int64_t t1 = QueryQpcNow();
    RecordSampleStats(CustomStatIdx(CustomProbeId::MountBundlesAsync), t0, t1);
    return ret;
}

constexpr uint8_t kSigEaThreadSleep[9] = {
    0x48, 0x83, 0x39, 0x00, 0x75, 0x07, 0x48, 0xFF, 0x25,
};

int64_t SafeReadSleepMsSeh(const int64_t* ptr) noexcept {
    if (ptr == nullptr) {
        return 0;
    }
    __try {
        return *ptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void Detour_ThreadSleep(const int64_t* timeRelative) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::ThreadSleep);
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int64_t relMs = SafeReadSleepMsSeh(timeRelative);
    const size_t phaseIdx = CurrentPhaseIdx();
    const int64_t t0 = QueryQpcNow();
    g_customHooks[kCustomIdx]->call<void>(timeRelative);
    if (relMs > 0) {
        const int64_t t1 = QueryQpcNow();
        const int64_t dt = (t1 >= t0) ? (t1 - t0) : 0;
        const uint32_t reqMs = (relMs > 0xFFFFFFFFLL) ? 0xFFFFFFFFu : static_cast<uint32_t>(relMs);
        RecordSampleStats(CustomStatIdx(CustomProbeId::ThreadSleep), t0, t1);
        PhaseStats& ps = g_phaseStats[phaseIdx];
        ps.sleepCalls.fetch_add(1u, std::memory_order_relaxed);
        ps.sleepTicks.fetch_add(dt, std::memory_order_relaxed);
        RecordSleepCaller(retAddr, reqMs, dt, phaseIdx);
    }
}

uint64_t Detour_ClientSubLevelSpawn(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::ClientSubLevelSpawn);
    const int64_t t0 = QueryQpcNow();
    const uint64_t ret = g_customHooks[kCustomIdx]->call<uint64_t>(a1, a2, a3, a4, a5);
    const int64_t t1 = QueryQpcNow();
    RecordSampleStats(CustomStatIdx(CustomProbeId::ClientSubLevelSpawn), t0, t1);
    return ret;
}

uint64_t Detour_SwfMovieInit(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::SwfMovieInit);
    const int64_t t0 = QueryQpcNow();
    const uint64_t ret = g_customHooks[kCustomIdx]->call<uint64_t>(a1, a2, a3, a4, a5);
    const int64_t t1 = QueryQpcNow();
    RecordSampleStats(CustomStatIdx(CustomProbeId::SwfMovieInit), t0, t1);
    return ret;
}

void Detour_SubLevelMgrUpdate(void* self, float dt) {
    constexpr size_t kCustomIdx = static_cast<size_t>(CustomProbeId::SubLevelMgrUpdate);
    const int64_t t0 = QueryQpcNow();
    g_customHooks[kCustomIdx]->call<void>(self, dt);
    const int64_t t1 = QueryQpcNow();
    RecordSampleStats(CustomStatIdx(CustomProbeId::SubLevelMgrUpdate), t0, t1);
    g_phaseStats[CurrentPhaseIdx()].subLevelUpdates.fetch_add(1u, std::memory_order_relaxed);
}

const std::array<void*, kCustomProbeCount> kCustomDetours = {{
    reinterpret_cast<void*>(&Detour_ClientEnterState),
    reinterpret_cast<void*>(&Detour_LuaOptionSetCtor),
    reinterpret_cast<void*>(&Detour_DxFindClosestMode),
    reinterpret_cast<void*>(&Detour_MountBundlesAsync),
    reinterpret_cast<void*>(&Detour_ThreadSleep),
    reinterpret_cast<void*>(&Detour_ClientSubLevelSpawn),
    reinterpret_cast<void*>(&Detour_SwfMovieInit),
    reinterpret_cast<void*>(&Detour_SubLevelMgrUpdate),
}};

struct SortedProbeRow {
    const char* label;
    uint64_t    calls;
    double      totalMs;
    double      maxMs;
    double      firstMs;
    double      lastMs;
};

struct SortedSleepRow {
    uintptr_t addr;
    uint64_t  calls;
    uint64_t  reqMs;
    double    actualMs;
    uint32_t  phaseMask;
};

struct PhaseSnapshot {
    const char* name;
    bool        active;
    double      startMs;
    double      endMs;
    double      wallMs;
    uint64_t    mainTicks;
    uint64_t    simSteps;
    uint64_t    presentFrames;
    uint64_t    presentDtSamples;
    double      presentDtAvgMs;
    double      presentDtMinMs;
    double      presentDtMaxMs;
    uint64_t    presentDropsOver50ms;
    uint64_t    sleepCalls;
    double      sleepMs;
    uint64_t    subLevelUpdates;
    double      casDecompMs;
    double      subsystemMs[static_cast<size_t>(SubsystemId::Count)];
};

struct SnapshotStats {
    double         qpcToMs        = 0.0;
    int64_t        originQpc      = 0;
    double         elapsedMs      = 0.0;
    double         firstPresentMs = -1.0;
    PhaseSnapshot  phases[kPhaseCount]{};
    size_t         sleepCount     = 0;
    SortedSleepRow sleepRows[kMaxSleepCallers]{};
    size_t         rowCount       = 0;
    SortedProbeRow rows[kTotalProbeCount]{};
    size_t         milestoneCount = 0;
    size_t         milestoneIdx[kMaxMilestones]{};
};

void BuildSnapshot(SnapshotStats& out) noexcept {
    out = SnapshotStats{};
    out.qpcToMs   = QueryQpcFrequencyInvMs();
    out.originQpc = g_originQpc.load(std::memory_order_acquire);
    if (out.originQpc <= 0 || out.qpcToMs <= 0.0) {
        return;
    }

    const int64_t nowQpc = QueryQpcNow();
    out.elapsedMs = static_cast<double>(nowQpc - out.originQpc) * out.qpcToMs;

    const int64_t fpQpc = g_firstPresentQpc.load(std::memory_order_acquire);
    if (fpQpc > 0) {
        out.firstPresentMs = static_cast<double>(fpQpc - out.originQpc) * out.qpcToMs;
    }

    for (size_t p = 0; p < kPhaseCount; ++p) {
        const PhaseStats& ps = g_phaseStats[p];
        PhaseSnapshot& dst = out.phases[p];
        dst.name = kPhaseNames[p];
        const int64_t sQpc = ps.startQpc.load(std::memory_order_acquire);
        if (sQpc <= 0) {
            continue;
        }
        const int64_t eQpc = ps.endQpc.load(std::memory_order_acquire);
        const int64_t effEnd = (eQpc > 0) ? eQpc : nowQpc;
        dst.active          = true;
        dst.startMs         = static_cast<double>(sQpc - out.originQpc) * out.qpcToMs;
        dst.endMs           = static_cast<double>(effEnd - out.originQpc) * out.qpcToMs;
        dst.wallMs          = (effEnd >= sQpc) ? (static_cast<double>(effEnd - sQpc) * out.qpcToMs) : 0.0;
        dst.mainTicks       = ps.mainTicks.load(std::memory_order_relaxed);
        dst.simSteps        = ps.simSteps.load(std::memory_order_relaxed);
        dst.presentFrames   = ps.presentFrames.load(std::memory_order_relaxed);
        dst.presentDtSamples = ps.presentDtSamples.load(std::memory_order_relaxed);
        if (dst.presentDtSamples > 0u) {
            dst.presentDtAvgMs =
                (static_cast<double>(ps.presentDtSumTicks.load(std::memory_order_relaxed)) * out.qpcToMs) /
                static_cast<double>(dst.presentDtSamples);
            dst.presentDtMinMs =
                static_cast<double>(ps.presentDtMinTicks.load(std::memory_order_relaxed)) * out.qpcToMs;
            dst.presentDtMaxMs =
                static_cast<double>(ps.presentDtMaxTicks.load(std::memory_order_relaxed)) * out.qpcToMs;
        }
        dst.presentDropsOver50ms = ps.presentDropsOver50ms.load(std::memory_order_relaxed);
        dst.sleepCalls      = ps.sleepCalls.load(std::memory_order_relaxed);
        dst.sleepMs         = static_cast<double>(ps.sleepTicks.load(std::memory_order_relaxed)) * out.qpcToMs;
        dst.subLevelUpdates = ps.subLevelUpdates.load(std::memory_order_relaxed);
        dst.casDecompMs     = static_cast<double>(ps.casDecompTicks.load(std::memory_order_relaxed)) * out.qpcToMs;
        for (size_t s = 0; s < static_cast<size_t>(SubsystemId::Count); ++s) {
            dst.subsystemMs[s] = static_cast<double>(ps.subsystemTicks[s].load(std::memory_order_relaxed)) * out.qpcToMs;
        }
    }

    for (size_t i = 0; i < kMaxSleepCallers; ++i) {
        const uintptr_t addr = g_sleepCallers[i].addr.load(std::memory_order_acquire);
        if (addr == 0u) {
            continue;
        }
        out.sleepRows[out.sleepCount++] = SortedSleepRow{
            addr,
            g_sleepCallers[i].calls.load(std::memory_order_relaxed),
            g_sleepCallers[i].reqMs.load(std::memory_order_relaxed),
            static_cast<double>(g_sleepCallers[i].actualTicks.load(std::memory_order_relaxed)) * out.qpcToMs,
            g_sleepCallers[i].phaseMask.load(std::memory_order_relaxed),
        };
    }
    std::sort(out.sleepRows, out.sleepRows + out.sleepCount, [](const SortedSleepRow& a, const SortedSleepRow& b) {
        return a.actualMs > b.actualMs;
    });

    for (size_t i = 0; i < kTotalProbeCount; ++i) {
        const uint64_t calls = g_stats[i].calls.load(std::memory_order_relaxed);
        if (calls == 0u) {
            continue;
        }
        const int64_t totalTicks = g_stats[i].totalTicks.load(std::memory_order_relaxed);
        const int64_t maxTicks   = g_stats[i].maxTicks.load(std::memory_order_relaxed);
        const int64_t firstQpc   = g_stats[i].firstStartQpc.load(std::memory_order_relaxed);
        const int64_t lastQpc    = g_stats[i].lastEndQpc.load(std::memory_order_relaxed);
        out.rows[out.rowCount++] = SortedProbeRow{
            GetProbeLabel(i),
            calls,
            static_cast<double>(totalTicks) * out.qpcToMs,
            static_cast<double>(maxTicks) * out.qpcToMs,
            (firstQpc > 0) ? (static_cast<double>(firstQpc - out.originQpc) * out.qpcToMs) : 0.0,
            (lastQpc > 0) ? (static_cast<double>(lastQpc - out.originQpc) * out.qpcToMs) : 0.0,
        };
    }

    std::sort(out.rows, out.rows + out.rowCount, [](const SortedProbeRow& a, const SortedProbeRow& b) {
        if (a.totalMs != b.totalMs) {
            return a.totalMs > b.totalMs;
        }
        return a.firstMs < b.firstMs;
    });

    const size_t published = (std::min)(g_milestoneWrite.load(std::memory_order_acquire), kMaxMilestones);
    for (size_t i = 0; i < published; ++i) {
        if (g_milestones[i].ready.load(std::memory_order_acquire)) {
            out.milestoneIdx[out.milestoneCount++] = i;
        }
    }
    std::sort(out.milestoneIdx, out.milestoneIdx + out.milestoneCount, [](size_t a, size_t b) {
        if (g_milestones[a].startQpc != g_milestones[b].startQpc) {
            return g_milestones[a].startQpc < g_milestones[b].startQpc;
        }
        return g_milestones[a].endQpc < g_milestones[b].endQpc;
    });
}

void FormatPhaseSubsystems(const PhaseSnapshot& ps, char* buf, size_t bufSize) noexcept {
    if (bufSize == 0u) {
        return;
    }
    buf[0] = '\0';
    size_t pos = 0u;
    for (size_t s = 0; s < static_cast<size_t>(SubsystemId::Count); ++s) {
        if (ps.subsystemMs[s] < 0.01) {
            continue;
        }
        const int n = std::snprintf(
            buf + pos,
            bufSize - pos,
            "%s%s=%.2f",
            (pos > 0u) ? " " : "",
            kSubsystemLabels[s],
            ps.subsystemMs[s]);
        if (n <= 0 || static_cast<size_t>(n) >= bufSize - pos) {
            break;
        }
        pos += static_cast<size_t>(n);
    }
}

} // namespace

void InstallBootLoadProbes() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const int64_t tStart = QueryQpcNow();
    g_originQpc.store(tStart, std::memory_order_release);
    g_phaseStats[0].startQpc.store(tStart, std::memory_order_release);

    int ok = 0;
    for (size_t i = 0; i < kStandardProbeCount; ++i) {
        const BootProbeDesc& p = kStandardProbes[i];
        if (InstallChainedInlineHook(g_stdHooks[i], p.start, p.end, reinterpret_cast<void*>(kStandardDetours[i]), p.label, true)) {
            ++ok;
        }
    }
    for (size_t i = 0; i < kCustomProbeCount; ++i) {
        const BootProbeDesc& p = kCustomProbes[i];
        if (i == static_cast<size_t>(CustomProbeId::ThreadSleep)) {
            if (ru::mem::IsMemoryReadable(p.start, sizeof(kSigEaThreadSleep)) &&
                std::memcmp(reinterpret_cast<const void*>(p.start), kSigEaThreadSleep, sizeof(kSigEaThreadSleep)) == 0) {
                auto res = safetyhook::InlineHook::create(
                    reinterpret_cast<void*>(p.start), kCustomDetours[i], safetyhook::InlineHook::StartDisabled);
                if (res) {
                    g_customHooks[i] = std::move(*res);
                    if (const auto enableRes = g_customHooks[i]->enable(); enableRes) {
                        ++ok;
                    } else {
                        g_customHooks[i]->reset();
                        ru::log::Warn("Profiler: InlineHook enable failed for %s @ 0x%llX.",
                                      p.label, static_cast<unsigned long long>(p.start));
                    }
                } else {
                    ru::log::Warn("Profiler: InlineHook create failed for %s @ 0x%llX.",
                                  p.label, static_cast<unsigned long long>(p.start));
                }
            } else {
                ru::log::Warn("Profiler: prologue mismatch for %s @ 0x%llX.",
                              p.label, static_cast<unsigned long long>(p.start));
            }
            continue;
        }
        if (InstallChainedInlineHook(g_customHooks[i], p.start, p.end, kCustomDetours[i], p.label, true)) {
            ++ok;
        }
    }

    const double installMs = static_cast<double>(QueryQpcNow() - tStart) * QueryQpcFrequencyInvMs();
    ru::log::Debug("Profiler: installed %d/%zu boot/load probes (install took %.1f ms).", ok, kTotalProbeCount, installMs);
}

void MarkBootLoadFirstPresent() noexcept {
    if (g_firstPresentRecorded.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const int64_t now = QueryQpcNow();
    g_firstPresentQpc.store(now, std::memory_order_release);
    RecordMilestone("FirstPresent", now, now, GetCurrentThreadId());
}

void RecordBootLoadSubsystemTicks(SubsystemId id, int64_t ticks) noexcept {
    if (!g_installed.load(std::memory_order_relaxed) || ticks <= 0) {
        return;
    }
    const size_t idx = static_cast<size_t>(id);
    if (idx < static_cast<size_t>(SubsystemId::Count)) {
        g_phaseStats[CurrentPhaseIdx()].subsystemTicks[idx].fetch_add(ticks, std::memory_order_relaxed);
    }
}

void RecordBootLoadMainTick() noexcept {
    if (!g_installed.load(std::memory_order_relaxed)) {
        return;
    }
    g_phaseStats[CurrentPhaseIdx()].mainTicks.fetch_add(1u, std::memory_order_relaxed);
}

void RecordBootLoadSimStep() noexcept {
    if (!g_installed.load(std::memory_order_relaxed)) {
        return;
    }
    g_phaseStats[CurrentPhaseIdx()].simSteps.fetch_add(1u, std::memory_order_relaxed);
}

void RecordBootLoadPresent() noexcept {
    if (!g_installed.load(std::memory_order_relaxed)) {
        return;
    }
    const int64_t nowQpc = QueryQpcNow();
    PhaseStats& ps = g_phaseStats[CurrentPhaseIdx()];
    ps.presentFrames.fetch_add(1u, std::memory_order_relaxed);
    const int64_t prevQpc = ps.lastPresentQpc.exchange(nowQpc, std::memory_order_acq_rel);
    if (prevQpc > 0 && nowQpc > prevQpc) {
        const int64_t dt = nowQpc - prevQpc;
        ps.presentDtSamples.fetch_add(1u, std::memory_order_relaxed);
        ps.presentDtSumTicks.fetch_add(dt, std::memory_order_relaxed);
        AtomicStoreMinNonZero(ps.presentDtMinTicks, dt);
        AtomicStoreMax(ps.presentDtMaxTicks, dt);
        if (static_cast<double>(dt) * QueryQpcFrequencyInvMs() > 50.0) {
            ps.presentDropsOver50ms.fetch_add(1u, std::memory_order_relaxed);
        }
    }
}

void LogBootLoadSummary(const char* reason) noexcept {
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }
    SnapshotStats snap{};
    BuildSnapshot(snap);
    if (snap.originQpc <= 0) {
        return;
    }

    ru::log::Info(
        "BootLoadProfiler: summary [%s]: elapsed=%.1f ms, firstPresent=%.1f ms, activeProbes=%zu, sleepCallers=%zu, milestones=%zu",
        reason ? reason : "manual",
        snap.elapsedMs,
        snap.firstPresentMs,
        snap.rowCount,
        snap.sleepCount,
        snap.milestoneCount);

    for (size_t p = 0; p < kPhaseCount; ++p) {
        const PhaseSnapshot& ps = snap.phases[p];
        if (!ps.active) {
            continue;
        }
        const double invSec = (ps.wallMs > 0.001) ? (1000.0 / ps.wallMs) : 0.0;
        char subBuf[512]{};
        FormatPhaseSubsystems(ps, subBuf, sizeof(subBuf));
        char cadenceBuf[128]{};
        if (ps.presentDtSamples > 0u) {
            std::snprintf(
                cadenceBuf,
                sizeof(cadenceBuf),
                " presDt=%.2f/%.2f/%.2f ms drop50=%llu",
                ps.presentDtAvgMs,
                ps.presentDtMinMs,
                ps.presentDtMaxMs,
                static_cast<unsigned long long>(ps.presentDropsOver50ms));
        }
        ru::log::Debug(
            "  BootLoad phase: %-16s [%.1f..%.1f] wall=%.1f ms | present=%llu (%.1f FPS)%s main=%llu (%.1f Hz) sim=%llu (%.1f Hz) subLvlUpd=%llu casDecomp=%.2f ms sleep=%llu/%.2f ms",
            ps.name,
            ps.startMs,
            ps.endMs,
            ps.wallMs,
            static_cast<unsigned long long>(ps.presentFrames),
            static_cast<double>(ps.presentFrames) * invSec,
            cadenceBuf,
            static_cast<unsigned long long>(ps.mainTicks),
            static_cast<double>(ps.mainTicks) * invSec,
            static_cast<unsigned long long>(ps.simSteps),
            static_cast<double>(ps.simSteps) * invSec,
            static_cast<unsigned long long>(ps.subLevelUpdates),
            ps.casDecompMs,
            static_cast<unsigned long long>(ps.sleepCalls),
            ps.sleepMs);
        if (subBuf[0] != '\0') {
            ru::log::Debug("    subsystems: %s", subBuf);
        }
    }

    for (size_t i = 0; i < snap.sleepCount; ++i) {
        const SortedSleepRow& sr = snap.sleepRows[i];
        ru::log::Debug(
            "  BootLoad sleep: ret=0x%llX calls=%llu reqMs=%llu actualMs=%.2f ms phases=0x%X",
            static_cast<unsigned long long>(sr.addr),
            static_cast<unsigned long long>(sr.calls),
            static_cast<unsigned long long>(sr.reqMs),
            sr.actualMs,
            sr.phaseMask);
    }

    for (size_t i = 0; i < snap.rowCount; ++i) {
        const SortedProbeRow& r = snap.rows[i];
        ru::log::Debug(
            "  BootLoad probe: %-54s calls=%6llu cum=%9.2f ms max=%8.2f ms window=[%8.1f..%8.1f]",
            r.label,
            static_cast<unsigned long long>(r.calls),
            r.totalMs,
            r.maxMs,
            r.firstMs,
            r.lastMs);
    }

    for (size_t i = 0; i < snap.milestoneCount; ++i) {
        const MilestoneRecord& m = g_milestones[snap.milestoneIdx[i]];
        const double startMs = static_cast<double>(m.startQpc - snap.originQpc) * snap.qpcToMs;
        const double endMs   = static_cast<double>(m.endQpc - snap.originQpc) * snap.qpcToMs;
        const double durMs   = static_cast<double>(m.endQpc - m.startQpc) * snap.qpcToMs;
        if (m.hasDetail) {
            ru::log::Debug(
                "  BootLoad ms: [%8.1f..%8.1f] (+%8.2f ms) tid=%5lu %s (arg=%d)",
                startMs,
                endMs,
                durMs,
                static_cast<unsigned long>(m.tid),
                m.label,
                m.detail);
        } else {
            ru::log::Debug(
                "  BootLoad ms: [%8.1f..%8.1f] (+%8.2f ms) tid=%5lu %s",
                startMs,
                endMs,
                durMs,
                static_cast<unsigned long>(m.tid),
                m.label);
        }
    }

    ru::log::Flush();
}

void AppendBootLoadReport(std::ostream& os) noexcept {
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }
    SnapshotStats snap{};
    BuildSnapshot(snap);
    if (snap.originQpc <= 0) {
        return;
    }

    os << std::fixed << std::setprecision(2);
    os << "BootLoad Summary (elapsed=" << snap.elapsedMs << " ms, firstPresent="
       << snap.firstPresentMs << " ms, activeProbes=" << snap.rowCount
       << ", sleepCallers=" << snap.sleepCount
       << ", milestones=" << snap.milestoneCount << "):\n";

    os << "\nBootLoad Phases:\n";
    for (size_t p = 0; p < kPhaseCount; ++p) {
        const PhaseSnapshot& ps = snap.phases[p];
        if (!ps.active) {
            continue;
        }
        const double invSec = (ps.wallMs > 0.001) ? (1000.0 / ps.wallMs) : 0.0;
        char subBuf[512]{};
        FormatPhaseSubsystems(ps, subBuf, sizeof(subBuf));
        os << "  " << ps.name
           << " [" << ps.startMs << ".." << ps.endMs << "] wall=" << ps.wallMs << " ms"
           << " | present=" << ps.presentFrames << " (" << (static_cast<double>(ps.presentFrames) * invSec) << " FPS)";
        if (ps.presentDtSamples > 0u) {
            os << " presDt=" << ps.presentDtAvgMs << "/" << ps.presentDtMinMs << "/" << ps.presentDtMaxMs
               << " ms drop50=" << ps.presentDropsOver50ms;
        }
        os << " main=" << ps.mainTicks << " (" << (static_cast<double>(ps.mainTicks) * invSec) << " Hz)"
           << " sim=" << ps.simSteps << " (" << (static_cast<double>(ps.simSteps) * invSec) << " Hz)"
           << " subLvlUpd=" << ps.subLevelUpdates
           << " casDecomp=" << ps.casDecompMs << " ms"
           << " sleep=" << ps.sleepCalls << "/" << ps.sleepMs << " ms\n";
        if (subBuf[0] != '\0') {
            os << "    subsystems: " << subBuf << "\n";
        }
    }

    if (snap.sleepCount > 0u) {
        os << "\nBootLoad Thread::sleep Callers:\n";
        for (size_t i = 0; i < snap.sleepCount; ++i) {
            const SortedSleepRow& sr = snap.sleepRows[i];
            os << "  ret=0x" << std::hex << sr.addr << std::dec
               << " calls=" << sr.calls
               << " reqMs=" << sr.reqMs
               << " actualMs=" << sr.actualMs << " ms"
               << " phases=0x" << std::hex << sr.phaseMask << std::dec << "\n";
        }
    }

    os << "\nBootLoad Probes:\n";
    for (size_t i = 0; i < snap.rowCount; ++i) {
        const SortedProbeRow& r = snap.rows[i];
        os << "  " << r.label
           << " | calls=" << r.calls
           << " | cum=" << r.totalMs << " ms"
           << " | max=" << r.maxMs << " ms"
           << " | window=[" << r.firstMs << ".." << r.lastMs << "]\n";
    }

    if (snap.milestoneCount > 0u) {
        os << "\nBootLoad Milestones:\n";
        for (size_t i = 0; i < snap.milestoneCount; ++i) {
            const MilestoneRecord& m = g_milestones[snap.milestoneIdx[i]];
            const double startMs = static_cast<double>(m.startQpc - snap.originQpc) * snap.qpcToMs;
            const double endMs   = static_cast<double>(m.endQpc - snap.originQpc) * snap.qpcToMs;
            const double durMs   = static_cast<double>(m.endQpc - m.startQpc) * snap.qpcToMs;
            os << "  [" << startMs << ".." << endMs << "] (+" << durMs
               << " ms) tid=" << m.tid << " " << m.label;
            if (m.hasDetail) {
                os << " (arg=" << m.detail << ")";
            }
            os << "\n";
        }
    }
    os << "\n";
}

} // namespace ru::profiler
