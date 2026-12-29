// SPDX-License-Identifier: MIT
#include "profiler/GpuProfiler.h"
#include "profiler/ProfilerCommon.h"
#include "profiler/ProfilerCore.h"
#include "profiler/ProfilerHostClient.h"

#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/Time.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <psapi.h>

#pragma warning(push, 0)
#include <tracy/Tracy.hpp>
#include <tracy/TracyD3D11.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace ru::profiler {
namespace {

#define PROF_ZONE(name) ZoneNamedN(___tracy_prof_zone, name, tracy::IsProfilerStarted())

using ru::mem::SafeRelease;

constexpr size_t kQuerySlots            = 4u;
constexpr size_t kMaxLocalPasses        = 64u;
constexpr size_t kMvPassKindCount       = 4u;
constexpr size_t kTemporalPassKindCount = 3u;
constexpr size_t kEnvmapPassKindCount   = 2u;
constexpr size_t kMaxPassSpans          = 8u;

enum LocalGpuPassId : size_t {
    Pass_SkyEnvmap = GpuPass_SkyEnvmap,
    Pass_DynEnvShadow = GpuPass_DynEnvShadow,
    Pass_PlanarRefl = GpuPass_PlanarRefl,
    Pass_DynEnvmap = GpuPass_DynEnvmap,
    Pass_DynEnvGeom = GpuPass_DynEnvGeom,
    Pass_DynEnvSky = GpuPass_DynEnvSky,
    Pass_DynEnvMips = GpuPass_DynEnvMips,
    Pass_GBuffer = GpuPass_GBuffer,
    Pass_OutdoorShadow = GpuPass_OutdoorShadow,
    Pass_SpotShadow = GpuPass_SpotShadow,
    Pass_DeferredLight = GpuPass_DeferredLight,
    Pass_TiledLights = GpuPass_TiledLights,
    Pass_SpotLights = GpuPass_SpotLights,
    Pass_OutdoorLight = GpuPass_OutdoorLight,
    Pass_SSAO = GpuPass_SSAO,
    Pass_HBAO = GpuPass_HBAO,
    Pass_Sky = GpuPass_Sky,
    Pass_DoF = GpuPass_DoF,
    Pass_FinalPost = GpuPass_FinalPost,
    Pass_Bloom = GpuPass_Bloom,
    Pass_Tonemap = GpuPass_Tonemap,
    Pass_SMAA = GpuPass_SMAA,
    Pass_FXAA = GpuPass_FXAA,
    Pass_Resample = GpuPass_Resample,
    Pass_Scaleform = GpuPass_Scaleform,
    Pass_LocalTimedCount = GpuPass_Count,
    Pass_MvCamera = GpuPass_Count,
    Pass_MvDynamic,
    Pass_ReactiveMask,
    Pass_MotionBlur,
    Pass_Fsr1Easu,
    Pass_Fsr3,
    Pass_Fsr4,
    Pass_EnvCopy,
    Pass_EnvReproj,
    Pass_Count
};
static_assert(static_cast<size_t>(Pass_LocalTimedCount) == static_cast<size_t>(GpuPass_Count));
static_assert(Pass_Count <= kMaxLocalPasses);

struct SpanQueries {
    ID3D11Query* begin[kMaxPassSpans]{};
    ID3D11Query* end[kMaxPassSpans]{};
    uint32_t     spanCount = 0u;
    bool         inSpan    = false;

    void Reset() noexcept {
        spanCount = 0u;
        inSpan    = false;
    }

    void Release() noexcept {
        for (size_t j = 0; j < kMaxPassSpans; ++j) {
            SafeRelease(begin[j]);
            SafeRelease(end[j]);
        }
        Reset();
    }

    double ResolveMs(ID3D11DeviceContext* ctx, double invFreqMs, bool& anySpan) const noexcept {
        if (spanCount == 0u) {
            return 0.0;
        }
        anySpan = true;
        double ms = 0.0;
        for (uint32_t j = 0; j < spanCount; ++j) {
            if (begin[j] == nullptr || end[j] == nullptr) {
                continue;
            }
            UINT64 b = 0, e = 0;
            if (ctx->GetData(begin[j], &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                ctx->GetData(end[j], &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                e >= b) {
                ms += static_cast<double>(e - b) * invFreqMs;
            }
        }
        return ms;
    }
};

struct FrameQuerySlot {
    ID3D11Query* disjoint    = nullptr;
    ID3D11Query* begin       = nullptr;
    ID3D11Query* end         = nullptr;
    uint64_t     passBegMask = 0;
    bool         issued      = false;
    SpanQueries  spans[Pass_Count]{};

    void ResetSpans() noexcept {
        for (SpanQueries& q : spans) {
            q.Reset();
        }
    }

    void EndOpenSpans() noexcept {
        for (SpanQueries& q : spans) {
            q.inSpan = false;
        }
    }

    void Release() noexcept {
        SafeRelease(disjoint);
        SafeRelease(begin);
        SafeRelease(end);
        issued      = false;
        passBegMask = 0;
        for (SpanQueries& q : spans) {
            q.Release();
        }
    }
};

TracyD3D11Ctx         g_tracyD3d = nullptr;
ID3D11Device*         g_gpuDev   = nullptr;
ID3D11DeviceContext*  g_gpuCtx   = nullptr;
ShutdownGate          g_gpuGate{};
std::atomic<uint32_t> g_gpuOwnerTid{0};

FrameQuerySlot     g_slots[kQuerySlots]{};
size_t             g_writeSlot = 0;
bool               g_inFrame   = false;
SRWLOCK            g_timingsLock = SRWLOCK_INIT;
GpuPassTimings     g_passTimings{};
MvGpuTimings       g_mvTimings{};
TemporalGpuTimings g_temporalTimings{};
EnvmapGpuTimings   g_envmapTimings{};

int64_t g_lastMemPollQpc = 0;

struct TracyMidZoneSlot {
    alignas(tracy::D3D11ZoneScope) uint8_t storage[sizeof(tracy::D3D11ZoneScope)]{};
    bool active = false;
};

TracyMidZoneSlot g_midZones[Pass_Count]{};

void ResetMidZones() noexcept {
    for (size_t i = 0; i < Pass_Count; ++i) {
        if (g_midZones[i].active) {
            reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[i].storage)->~D3D11ZoneScope();
            g_midZones[i].active = false;
        }
    }
}

void BeginSpanAndZone(SpanQueries& q, size_t passId, const tracy::SourceLocationData* srcLoc) noexcept {
    if (g_gpuCtx != nullptr && !q.inSpan && q.spanCount < kMaxPassSpans && q.begin[q.spanCount] != nullptr) {
        g_gpuCtx->End(q.begin[q.spanCount]);
        q.inSpan = true;
    }
    if (g_tracyD3d != nullptr && srcLoc != nullptr && !g_midZones[passId].active && tracy::IsProfilerStarted()) {
        new (g_midZones[passId].storage) tracy::D3D11ZoneScope(g_tracyD3d, srcLoc, true);
        g_midZones[passId].active = true;
    }
}

void EndSpanAndZone(SpanQueries& q, size_t passId) noexcept {
    if (g_midZones[passId].active) {
        reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[passId].storage)->~D3D11ZoneScope();
        g_midZones[passId].active = false;
    }
    if (g_gpuCtx != nullptr && q.inSpan) {
        if (q.spanCount < kMaxPassSpans && q.end[q.spanCount] != nullptr) {
            g_gpuCtx->End(q.end[q.spanCount]);
            ++q.spanCount;
        }
        q.inSpan = false;
    }
}

void BeginLocalPass(size_t id, const tracy::SourceLocationData* srcLoc) noexcept {
    if (id >= Pass_Count) {
        return;
    }
    ShutdownGate::Guard guard(g_gpuGate);
    if (!guard.entered || !g_inFrame || g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    FrameQuerySlot& s = g_slots[g_writeSlot];
    s.passBegMask |= (1ULL << static_cast<uint32_t>(id));
    if (id < GpuPass_Count) {
        BeginSpanAndZone(s.spans[id], id, srcLoc);
    } else if (g_tracyD3d != nullptr && srcLoc != nullptr && !g_midZones[id].active && tracy::IsProfilerStarted()) {
        new (g_midZones[id].storage) tracy::D3D11ZoneScope(g_tracyD3d, srcLoc, true);
        g_midZones[id].active = true;
    }
}

void EndLocalPass(size_t id) noexcept {
    if (id >= Pass_Count) {
        return;
    }
    ShutdownGate::Guard guard(g_gpuGate);
    if (!guard.entered || !g_inFrame || g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    const uint64_t bit = (1ULL << static_cast<uint32_t>(id));
    FrameQuerySlot& s = g_slots[g_writeSlot];
    if ((s.passBegMask & bit) == 0u) {
        return;
    }
    s.passBegMask &= ~bit;
    if (id < GpuPass_Count) {
        EndSpanAndZone(s.spans[id], id);
    } else if (g_midZones[id].active) {
        reinterpret_cast<tracy::D3D11ZoneScope*>(g_midZones[id].storage)->~D3D11ZoneScope();
        g_midZones[id].active = false;
    }
}

void RecordExternalGpuPass(void* d3dCtx, size_t passId, const tracy::SourceLocationData* loc, bool begin) noexcept {
    ShutdownGate::Guard guard(g_gpuGate);
    if (!guard.entered || !g_inFrame || g_gpuCtx == nullptr ||
        g_gpuOwnerTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
        return;
    }
    if (d3dCtx != nullptr && d3dCtx != g_gpuCtx) {
        return;
    }
    SpanQueries& q = g_slots[g_writeSlot].spans[passId];
    if (begin) {
        BeginSpanAndZone(q, passId, loc);
    } else {
        EndSpanAndZone(q, passId);
    }
}

bool EnsureGpuContext(void* swapChainPtr) noexcept {
    if (swapChainPtr == nullptr || g_gpuGate.IsShuttingDown()) {
        return false;
    }
    const uint32_t tid = GetCurrentThreadId();
    if (g_gpuDev != nullptr) {
        return g_gpuOwnerTid.load(std::memory_order_acquire) == tid;
    }
    auto* sc = static_cast<IDXGISwapChain*>(swapChainPtr);
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
        return false;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (ctx == nullptr) {
        SafeRelease(dev);
        return false;
    }

    g_gpuDev = dev;
    g_gpuCtx = ctx;

    D3D11_QUERY_DESC dd{};
    dd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    D3D11_QUERY_DESC td{};
    td.Query = D3D11_QUERY_TIMESTAMP;

    for (FrameQuerySlot& slot : g_slots) {
        dev->CreateQuery(&dd, &slot.disjoint);
        dev->CreateQuery(&td, &slot.begin);
        dev->CreateQuery(&td, &slot.end);
        for (SpanQueries& q : slot.spans) {
            for (size_t j = 0; j < kMaxPassSpans; ++j) {
                dev->CreateQuery(&td, &q.begin[j]);
                dev->CreateQuery(&td, &q.end[j]);
            }
        }
    }

    if (tracy::IsProfilerStarted()) {
        g_tracyD3d = TracyD3D11Context(dev, ctx);
        if (g_tracyD3d != nullptr) {
            const char* name = "NFS14 DX11";
            TracyD3D11ContextName(g_tracyD3d, name, static_cast<uint16_t>(std::strlen(name)));
        }
    }
    g_gpuOwnerTid.store(tid, std::memory_order_release);
    ru::log::Debug("Profiler: initialized D3D11 GPU profiler on thread %u.", tid);
    return true;
}

void PollMemoryStats(void* swapChainPtr) noexcept {
    const int64_t now = ru::time::NowQpc();
    if (g_lastMemPollQpc > 0 && ru::time::QpcToMs(now - g_lastMemPollQpc) < 250.0) {
        return;
    }
    g_lastMemPollQpc = now;

    double vramUsedMb = 0.0;
    double vramBudgetMb = 0.0;
    double ramMb = 0.0;

    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        ramMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }

    if (swapChainPtr != nullptr) {
        auto* sc = static_cast<IDXGISwapChain*>(swapChainPtr);
        IDXGIDevice* dxgiDev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev != nullptr) {
            IDXGIAdapter* adapter = nullptr;
            if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter != nullptr) {
                IDXGIAdapter3* adapter3 = nullptr;
                if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3 != nullptr) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                        vramUsedMb   = static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
                        vramBudgetMb = static_cast<double>(info.Budget) / (1024.0 * 1024.0);
                    }
                    adapter3->Release();
                }
                adapter->Release();
            }
            dxgiDev->Release();
        }
    }

    SetMemoryStats(vramUsedMb, vramBudgetMb, ramMb);
}

void ResolveOldestSlot() noexcept {
    const size_t readSlot = (g_writeSlot + 1u) % kQuerySlots;
    FrameQuerySlot& s = g_slots[readSlot];
    if (!s.issued || s.disjoint == nullptr || s.begin == nullptr || s.end == nullptr) {
        return;
    }
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (g_gpuCtx->GetData(s.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        return;
    }
    if (dj.Disjoint || dj.Frequency == 0) {
        s.issued      = false;
        s.passBegMask = 0;
        s.ResetSpans();
        return;
    }
    UINT64 t0 = 0, t1 = 0;
    if (g_gpuCtx->GetData(s.begin, &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        g_gpuCtx->GetData(s.end, &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
        return;
    }

    const double invFreqMs = 1000.0 / static_cast<double>(dj.Frequency);
    const double frameGpuMs = (t1 >= t0) ? (static_cast<double>(t1 - t0) * invFreqMs) : 0.0;

    double passMs[GpuPass_Count]{};
    bool anyLocalSpan = false;
    for (size_t k = 0; k < GpuPass_Count; ++k) {
        passMs[k] = s.spans[k].ResolveMs(g_gpuCtx, invFreqMs, anyLocalSpan);
    }

    double mvMs[kMvPassKindCount]{};
    bool anyMvSpan = false;
    for (size_t k = 0; k < kMvPassKindCount; ++k) {
        mvMs[k] = s.spans[Pass_MvCamera + k].ResolveMs(g_gpuCtx, invFreqMs, anyMvSpan);
    }

    double tempMs[kTemporalPassKindCount]{};
    bool anyTempSpan = false;
    for (size_t k = 0; k < kTemporalPassKindCount; ++k) {
        tempMs[k] = s.spans[Pass_Fsr1Easu + k].ResolveMs(g_gpuCtx, invFreqMs, anyTempSpan);
    }

    double envMs[kEnvmapPassKindCount]{};
    bool anyEnvSpan = false;
    for (size_t k = 0; k < kEnvmapPassKindCount; ++k) {
        envMs[k] = s.spans[Pass_EnvCopy + k].ResolveMs(g_gpuCtx, invFreqMs, anyEnvSpan);
    }

    {
        ru::SrwExclusiveLock lock(g_timingsLock);
        std::memcpy(g_passTimings.passMs, passMs, sizeof(passMs));
        g_passTimings.valid = anyLocalSpan;

        g_mvTimings.mvCameraMs     = mvMs[0];
        g_mvTimings.mvDynamicMs    = mvMs[1];
        g_mvTimings.reactiveMaskMs = mvMs[2];
        g_mvTimings.motionBlurMs   = mvMs[3];
        g_mvTimings.valid          = anyMvSpan;

        g_temporalTimings.fsr1EasuMs = tempMs[0];
        g_temporalTimings.fsr3Ms     = tempMs[1];
        g_temporalTimings.fsr4Ms     = tempMs[2];
        g_temporalTimings.valid      = anyTempSpan;

        g_envmapTimings.envCopyMs   = envMs[0];
        g_envmapTimings.envReprojMs = envMs[1];
        g_envmapTimings.valid       = anyEnvSpan;
    }

    if (tracy::IsProfilerStarted()) {
        if (anyMvSpan) {
            TracyPlot("GPU MV_Camera ms", mvMs[0]);
            TracyPlot("GPU MV_Dynamic ms", mvMs[1]);
            TracyPlot("GPU ReactiveMask ms", mvMs[2]);
            TracyPlot("GPU MotionBlur ms", mvMs[3]);
        }
        if (anyTempSpan) {
            TracyPlot("GPU FSR1 EASU ms", tempMs[0]);
            TracyPlot("GPU FSR3 ms", tempMs[1]);
            TracyPlot("GPU FSR4 ms", tempMs[2]);
        }
        if (anyEnvSpan) {
            TracyPlot("GPU EnvCopy ms", envMs[0]);
            TracyPlot("GPU EnvReproj ms", envMs[1]);
        }
    }

    SetLastGpuFrame(
        frameGpuMs, true,
        mvMs[0], mvMs[1], mvMs[2], mvMs[3],
        tempMs[0], tempMs[1], tempMs[2],
        envMs[0], envMs[1],
        passMs);
    s.issued      = false;
    s.passBegMask = 0;
    s.ResetSpans();
}

// Inline hook slots for top-level render functions.
ru::NoDestruct<SafetyHookInline> g_hWorldDraw{};
ru::NoDestruct<SafetyHookInline> g_hBuildDrawPasses{};
ru::NoDestruct<SafetyHookInline> g_hDrawRootView{};
ru::NoDestruct<SafetyHookInline> g_hSkyEnvmap{};
ru::NoDestruct<SafetyHookInline> g_hTiledLights{};
ru::NoDestruct<SafetyHookInline> g_hHbao{};
ru::NoDestruct<SafetyHookInline> g_hTonemap{};
ru::NoDestruct<SafetyHookInline> g_hResample{};
ru::NoDestruct<SafetyHookInline> g_hUiRender{};

// Paired mid-hook slots for engine render passes.
struct PassMidPair {
    ru::NoDestruct<SafetyHookMid> begin{};
    ru::NoDestruct<SafetyHookMid> end{};
};
PassMidPair g_midPairs[19]{};

void Hooked_WorldDraw(void* self, void* ctx) {
    PROF_ZONE("WorldRenderer::draw");
    g_hWorldDraw->call<void>(self, ctx);
}

void Hooked_BuildDrawPasses(void* self) {
    PROF_ZONE("WorldRenderer::buildDrawPasses");
    g_hBuildDrawPasses->call<void>(self);
}

void Hooked_DrawRootView(void* self, void* view, void* drawParams) {
    PROF_ZONE("WorldRenderer::drawRootView");
    g_hDrawRootView->call<void>(self, view, drawParams);
}

void Hooked_SkyEnvmap(void* self, void* renderCtx, uint64_t a3) {
    static constexpr tracy::SourceLocationData s_loc{ "SkyEnvmap", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("SkyEnvmap::draw");
    BeginLocalPass(Pass_SkyEnvmap, &s_loc);
    g_hSkyEnvmap->call<void>(self, renderCtx, a3);
    EndLocalPass(Pass_SkyEnvmap);
}

void Hooked_TiledLights(void* self, void* ctx, uint64_t a3) {
    static constexpr tracy::SourceLocationData s_loc{ "TiledLights", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("LightRenderer::drawTiledLightsCs");
    BeginLocalPass(Pass_TiledLights, &s_loc);
    g_hTiledLights->call<void>(self, ctx, a3);
    EndLocalPass(Pass_TiledLights);
}

void Hooked_Hbao(void* self, void* ctx, uint32_t a3, uint64_t a4) {
    static constexpr tracy::SourceLocationData s_loc{ "HBAO", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("HbaoSystem::drawHbao");
    BeginLocalPass(Pass_HBAO, &s_loc);
    g_hHbao->call<void>(self, ctx, a3, a4);
    EndLocalPass(Pass_HBAO);
}

void Hooked_Tonemap(void* self, uint64_t a2) {
    static constexpr tracy::SourceLocationData s_loc{ "Tonemap", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("PostProcessSystem::drawTonemap");
    BeginLocalPass(Pass_Tonemap, &s_loc);
    g_hTonemap->call<void>(self, a2);
    EndLocalPass(Pass_Tonemap);
}

void Hooked_Resample(void* self, uint64_t a2, void* tex) {
    static constexpr tracy::SourceLocationData s_loc{ "Resample", __FUNCTION__, __FILE__, __LINE__, 0 };
    PROF_ZONE("drawRenderScaleResampleLanczos");
    BeginLocalPass(Pass_Resample, &s_loc);
    g_hResample->call<void>(self, a2, tex);
    EndLocalPass(Pass_Resample);
}

void Hooked_UiRender(void* self, uint64_t a2) {
    static constexpr tracy::SourceLocationData s_loc{ "Scaleform", __FUNCTION__, __FILE__, __LINE__, 0 };
    const int64_t t0 = ru::time::NowQpc();
    BeginLocalPass(Pass_Scaleform, &s_loc);
    {
        PROF_ZONE("UISystemRender::renderScreens");
        g_hUiRender->call<void>(self, a2);
    }
    EndLocalPass(Pass_Scaleform);
    AddSubsystemTicks(SubsystemId::Ui, ru::time::NowQpc() - t0);
}

#define DEFINE_PASS_MID(Id, Name)                                                                           \
    void OnBegin_##Id(SafetyHookContext&) {                                                                 \
        static constexpr tracy::SourceLocationData s_loc{ Name, __FUNCTION__, __FILE__, __LINE__, 0 };      \
        BeginLocalPass(Id, &s_loc);                                                                         \
    }                                                                                                       \
    void OnEnd_##Id(SafetyHookContext&) {                                                                   \
        EndLocalPass(Id);                                                                                   \
    }

DEFINE_PASS_MID(Pass_DynEnvShadow,  "DynEnvShadow")
DEFINE_PASS_MID(Pass_PlanarRefl,    "PlanarRefl")
DEFINE_PASS_MID(Pass_DynEnvmap,     "DynEnvmap")
DEFINE_PASS_MID(Pass_DynEnvGeom,    "DynEnvGeom")
DEFINE_PASS_MID(Pass_DynEnvSky,     "DynEnvSky")
DEFINE_PASS_MID(Pass_DynEnvMips,    "DynEnvMips")
DEFINE_PASS_MID(Pass_GBuffer,       "GBuffer")
DEFINE_PASS_MID(Pass_OutdoorShadow, "OutdoorShadow")
DEFINE_PASS_MID(Pass_SpotShadow,    "SpotShadow")
DEFINE_PASS_MID(Pass_DeferredLight, "DeferredLight")
DEFINE_PASS_MID(Pass_SpotLights,    "SpotLights")
DEFINE_PASS_MID(Pass_OutdoorLight,  "OutdoorLight")
DEFINE_PASS_MID(Pass_SSAO,          "SSAO")
DEFINE_PASS_MID(Pass_Sky,           "Sky")
DEFINE_PASS_MID(Pass_DoF,           "DoF")
DEFINE_PASS_MID(Pass_FinalPost,     "FinalPost")
DEFINE_PASS_MID(Pass_Bloom,         "Bloom")
DEFINE_PASS_MID(Pass_SMAA,          "SMAA")
DEFINE_PASS_MID(Pass_FXAA,          "FXAA")

#undef DEFINE_PASS_MID

} // namespace

void InstallGpuPassProbes() noexcept {
    int ok = 0;
    auto addInl = [&](ru::NoDestruct<SafetyHookInline>& slot, uintptr_t s, uintptr_t e, void* fn, const char* lbl) {
        if (InstallChainedInlineHook(slot, s, e, fn, lbl, true)) {
            ++ok;
        }
    };
    constexpr uintptr_t kRootBegin    = 0x1406DF0C0ULL;
    constexpr uintptr_t kRootEnd      = 0x1406E2B9CULL;
    addInl(g_hWorldDraw,       0x1406D60A0ULL, 0x1406D60D9ULL, reinterpret_cast<void*>(&Hooked_WorldDraw),       "WorldRenderer::draw");
    addInl(g_hBuildDrawPasses, 0x1406ED890ULL, 0x1406F11C6ULL, reinterpret_cast<void*>(&Hooked_BuildDrawPasses), "WorldRenderer::buildDrawPasses");
    addInl(g_hDrawRootView,    kRootBegin,     kRootEnd,       reinterpret_cast<void*>(&Hooked_DrawRootView),    "WorldRenderer::drawRootView");
    addInl(g_hSkyEnvmap,       0x1406E3F00ULL, 0x1406E3F88ULL, reinterpret_cast<void*>(&Hooked_SkyEnvmap),       "SkyEnvmap::draw");
    addInl(g_hTiledLights,     0x1406DD740ULL, 0x1406DD7B4ULL, reinterpret_cast<void*>(&Hooked_TiledLights),     "LightRenderer::drawTiledLightsCs");
    addInl(g_hHbao,            0x1405C07E0ULL, 0x1405C0995ULL, reinterpret_cast<void*>(&Hooked_Hbao),            "HbaoSystem::drawHbao");
    addInl(g_hTonemap,         0x1405CE8B0ULL, 0x1405CF21AULL, reinterpret_cast<void*>(&Hooked_Tonemap),         "PostProcessSystem::drawTonemap");
    addInl(g_hResample,        0x1405C9690ULL, 0x1405C972FULL, reinterpret_cast<void*>(&Hooked_Resample),        "drawRenderScaleResampleLanczos");
    addInl(g_hUiRender,        0x1406691A0ULL, 0x14066937FULL, reinterpret_cast<void*>(&Hooked_UiRender),        "UISystemRender::renderScreens");

    constexpr uintptr_t kLightBegin   = 0x1406DAE50ULL;
    constexpr uintptr_t kLightEnd     = 0x1406DB1A6ULL;
    constexpr uintptr_t kPostBegin    = 0x1405C38C0ULL;
    constexpr uintptr_t kPostEnd      = 0x1405C5513ULL;
    constexpr uintptr_t kEnvLoopBegin = 0x1406D94D6ULL;
    constexpr uintptr_t kEnvLoopEnd   = 0x1406D9622ULL;
    constexpr uintptr_t kEnvMipsBegin = 0x1406D963AULL;
    constexpr uintptr_t kEnvMipsEnd   = 0x1406D96B8ULL;
    struct MidSpec {
        size_t                idx;
        uintptr_t             beg;
        uintptr_t             end;
        uintptr_t             funcBegin;
        uintptr_t             funcEnd;
        safetyhook::MidHookFn fnBeg;
        safetyhook::MidHookFn fnEnd;
        const char*           name;
    };
    const MidSpec specs[] = {
        {  0, 0x1406DF1E9ULL, 0x1406DF1EEULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_DynEnvShadow,  &OnEnd_Pass_DynEnvShadow,  "GPU:DynEnvShadow" },
        {  1, 0x1406DF1FFULL, 0x1406DF204ULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_PlanarRefl,    &OnEnd_Pass_PlanarRefl,    "GPU:PlanarRefl" },
        {  2, 0x1406DF215ULL, 0x1406DF21AULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_DynEnvmap,     &OnEnd_Pass_DynEnvmap,     "GPU:DynEnvmap" },
        {  3, 0x1406DFE35ULL, 0x1406DFE3AULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_OutdoorShadow, &OnEnd_Pass_OutdoorShadow, "GPU:OutdoorShadow" },
        {  4, 0x1406DFE46ULL, 0x1406DFE4BULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_SpotShadow,    &OnEnd_Pass_SpotShadow,    "GPU:SpotShadow" },
        {  5, 0x1406E02EFULL, 0x1406E02F4ULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_DeferredLight, &OnEnd_Pass_DeferredLight, "GPU:DeferredLight" },
        {  6, 0x1406E0180ULL, 0x1406E0185ULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_SSAO,          &OnEnd_Pass_SSAO,          "GPU:SSAO" },
        {  7, 0x1406E1B08ULL, 0x1406E1B0DULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_DoF,           &OnEnd_Pass_DoF,           "GPU:DoF" },
        {  8, 0x1406E1F79ULL, 0x1406E1F7EULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_FinalPost,     &OnEnd_Pass_FinalPost,     "GPU:FinalPost" },
        {  9, 0x1406E2541ULL, 0x1406E2546ULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_SMAA,          &OnEnd_Pass_SMAA,          "GPU:SMAA" },
        { 10, 0x1406E22AAULL, 0x1406E22AFULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_FXAA,          &OnEnd_Pass_FXAA,          "GPU:FXAA" },
        { 11, 0x1406DF39FULL, 0x1406DF460ULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_GBuffer,       &OnEnd_Pass_GBuffer,       "GPU:GBuffer" },
        { 12, 0x1406DB0C0ULL, 0x1406DB0C5ULL, kLightBegin,   kLightEnd,   &OnBegin_Pass_SpotLights,    &OnEnd_Pass_SpotLights,    "GPU:SpotLights" },
        { 13, 0x1406DB17FULL, 0x1406DB184ULL, kLightBegin,   kLightEnd,   &OnBegin_Pass_OutdoorLight,  &OnEnd_Pass_OutdoorLight,  "GPU:OutdoorLight" },
        { 14, 0x1406E0E33ULL, 0x1406E0E38ULL, kRootBegin,    kRootEnd,    &OnBegin_Pass_Sky,           &OnEnd_Pass_Sky,           "GPU:Sky" },
        { 15, 0x1405C4041ULL, 0x1405C4799ULL, kPostBegin,    kPostEnd,    &OnBegin_Pass_Bloom,         &OnEnd_Pass_Bloom,         "GPU:Bloom" },
        { 16, 0x1406D9503ULL, 0x1406D953CULL, kEnvLoopBegin, kEnvLoopEnd, &OnBegin_Pass_DynEnvGeom,    &OnEnd_Pass_DynEnvGeom,    "GPU:DynEnvGeom" },
        { 17, 0x1406D95F7ULL, 0x1406D95FCULL, kEnvLoopBegin, kEnvLoopEnd, &OnBegin_Pass_DynEnvSky,     &OnEnd_Pass_DynEnvSky,     "GPU:DynEnvSky" },
        { 18, 0x1406D96A3ULL, 0x1406D96A8ULL, kEnvMipsBegin, kEnvMipsEnd, &OnBegin_Pass_DynEnvMips,    &OnEnd_Pass_DynEnvMips,    "GPU:DynEnvMips" },
    };
    const bool hostAttached = (GetActiveProfilerHostApi() != nullptr);
    for (const MidSpec& sp : specs) {
        // DynamicEnvmapOpt redirects ctx.rip directly to 0x1406D95FC (DynEnvSky end) and
        // 0x1406D96A8 (DynEnvMips end). Skip both pairs when attached to the mod host to
        // avoid mid-hook collisions; DynEnvMips compute dispatch is timed via OnEnvmapGpuPass.
        if (hostAttached && (sp.idx == 17u || sp.idx == 18u)) {
            continue;
        }
        if (InstallChainedMidHook(g_midPairs[sp.idx].begin, sp.beg, sp.funcBegin, sp.funcEnd, sp.fnBeg, sp.name, true) &&
            InstallChainedMidHook(g_midPairs[sp.idx].end,   sp.end, sp.funcBegin, sp.funcEnd, sp.fnEnd, sp.name, true)) {
            ++ok;
        }
    }

    ru::log::Debug("Profiler: installed %d GPU pass probe(s).", ok);
}

void OnGpuFrameBegin(void* swapChainPtr) noexcept {
    ShutdownGate::Guard guard(g_gpuGate);
    if (!guard.entered || !EnsureGpuContext(swapChainPtr)) {
        return;
    }
    ResolveOldestSlot();
    PollMemoryStats(swapChainPtr);

    FrameQuerySlot& s = g_slots[g_writeSlot];
    s.passBegMask = 0;
    s.issued      = false;
    s.ResetSpans();
    if (s.disjoint != nullptr && s.begin != nullptr) {
        g_gpuCtx->Begin(s.disjoint);
        g_gpuCtx->End(s.begin);
        g_inFrame = true;
    }
}

void OnGpuFrameEnd(void* swapChainPtr) noexcept {
    ShutdownGate::Guard guard(g_gpuGate);
    if (!guard.entered || !g_inFrame || !EnsureGpuContext(swapChainPtr)) {
        return;
    }
    ResetMidZones();
    FrameQuerySlot& s = g_slots[g_writeSlot];
    s.EndOpenSpans();
    if (s.disjoint != nullptr && s.end != nullptr) {
        g_gpuCtx->End(s.end);
        g_gpuCtx->End(s.disjoint);
        s.issued = true;
    }
    g_inFrame   = false;
    g_writeSlot = (g_writeSlot + 1u) % kQuerySlots;

    if (g_tracyD3d != nullptr && tracy::IsProfilerStarted()) {
        TracyD3D11Collect(g_tracyD3d);
    }
}

void OnMvGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    if (passKind >= kMvPassKindCount) {
        return;
    }
    static constexpr tracy::SourceLocationData kMvLocs[kMvPassKindCount] = {
        { "MV_Camera",    __FUNCTION__, __FILE__, __LINE__, 0 },
        { "MV_Dynamic",   __FUNCTION__, __FILE__, __LINE__, 0 },
        { "ReactiveMask", __FUNCTION__, __FILE__, __LINE__, 0 },
        { "MotionBlur",   __FUNCTION__, __FILE__, __LINE__, 0 },
    };
    RecordExternalGpuPass(d3dCtx, Pass_MvCamera + passKind, &kMvLocs[passKind], begin);
}

MvGpuTimings GetMvGpuTimings() noexcept {
    ru::SrwSharedLock lock(g_timingsLock);
    return g_mvTimings;
}

void OnTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    if (passKind >= kTemporalPassKindCount) {
        return;
    }
    static constexpr tracy::SourceLocationData kTemporalLocs[kTemporalPassKindCount] = {
        { "FSR1_EASU", __FUNCTION__, __FILE__, __LINE__, 0 },
        { "FSR3",      __FUNCTION__, __FILE__, __LINE__, 0 },
        { "FSR4",      __FUNCTION__, __FILE__, __LINE__, 0 },
    };
    RecordExternalGpuPass(d3dCtx, Pass_Fsr1Easu + passKind, &kTemporalLocs[passKind], begin);
}

TemporalGpuTimings GetTemporalGpuTimings() noexcept {
    ru::SrwSharedLock lock(g_timingsLock);
    return g_temporalTimings;
}

void OnEnvmapGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    if (passKind == 2u) {
        static constexpr tracy::SourceLocationData s_spdMipsLoc{ "DynEnvMips", __FUNCTION__, __FILE__, __LINE__, 0 };
        if (d3dCtx != nullptr) {
            ShutdownGate::Guard guard(g_gpuGate);
            if (!guard.entered || g_gpuCtx == nullptr || d3dCtx != g_gpuCtx) {
                return;
            }
        }
        if (begin) {
            BeginLocalPass(Pass_DynEnvMips, &s_spdMipsLoc);
        } else {
            EndLocalPass(Pass_DynEnvMips);
        }
        return;
    }
    if (passKind >= kEnvmapPassKindCount) {
        return;
    }
    static constexpr tracy::SourceLocationData kEnvmapLocs[kEnvmapPassKindCount] = {
        { "EnvCopy",   __FUNCTION__, __FILE__, __LINE__, 0 },
        { "EnvReproj", __FUNCTION__, __FILE__, __LINE__, 0 },
    };
    RecordExternalGpuPass(d3dCtx, Pass_EnvCopy + passKind, &kEnvmapLocs[passKind], begin);
}

EnvmapGpuTimings GetEnvmapGpuTimings() noexcept {
    ru::SrwSharedLock lock(g_timingsLock);
    return g_envmapTimings;
}

GpuPassTimings GetGpuPassTimings() noexcept {
    ru::SrwSharedLock lock(g_timingsLock);
    return g_passTimings;
}

void ShutdownGpuProfiler() noexcept {
    g_gpuGate.BeginShutdown();
    const uint32_t prevOwnerTid = g_gpuOwnerTid.exchange(0, std::memory_order_seq_cst);
    const bool onOwnerThread = (prevOwnerTid != 0u && GetCurrentThreadId() == prevOwnerTid);

    g_gpuGate.Shutdown([onOwnerThread]() noexcept {
        if (onOwnerThread) {
            ResetMidZones();
        } else {
            // Avoid calling ID3D11DeviceContext::End from a non-owner thread during teardown.
            for (TracyMidZoneSlot& z : g_midZones) {
                z.active = false;
            }
        }
        if (g_tracyD3d != nullptr) {
            if (!onOwnerThread) {
                g_tracyD3d->AbandonContext();
            }
            TracyD3D11Destroy(g_tracyD3d);
            g_tracyD3d = nullptr;
        }
        for (FrameQuerySlot& slot : g_slots) {
            slot.Release();
        }
        {
            ru::SrwExclusiveLock lock(g_timingsLock);
            g_passTimings     = GpuPassTimings{};
            g_mvTimings       = MvGpuTimings{};
            g_temporalTimings = TemporalGpuTimings{};
            g_envmapTimings   = EnvmapGpuTimings{};
        }
        SafeRelease(g_gpuCtx);
        SafeRelease(g_gpuDev);
        g_inFrame = false;
    });
}

} // namespace ru::profiler
