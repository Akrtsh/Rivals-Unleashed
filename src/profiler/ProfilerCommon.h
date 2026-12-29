// SPDX-License-Identifier: MIT
#pragma once

#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/ProfilerBridge.h"
#include "core/Time.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ru::profiler {

enum class SubsystemId : uint8_t {
    Main = 0,
    ServerJob,
    GameTime,
    Client,
    RenderJob,
    Gpu,
    Havok,
    HavokPrimary,
    HavokEffect,
    HavokToi,
    Streaming,
    TerrainChunk,
    VisualTerrain,
    TexUpload,
    MeshRead,
    AsyncIo,
    DeferredCreate,
    DeferredDestroy,
    Enlighten,
    Audio,
    Ui,
    LockWait,
    Count
};

inline constexpr std::array<const char*, static_cast<size_t>(SubsystemId::Count)> kSubsystemLabels = {{
    "Main",
    "ServerJob",
    "GameTime",
    "Client",
    "RenderJob",
    "GPU",
    "Havok",
    "HavokPrimary",
    "HavokEffect",
    "HavokTOI",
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
    "UI",
    "LockWait",
}};

inline const char* SubsystemName(SubsystemId id) noexcept {
    const size_t idx = static_cast<size_t>(id);
    return (idx < kSubsystemLabels.size()) ? kSubsystemLabels[idx] : "Other";
}

enum FrameFlags : uint32_t {
    kFrameFlagHitch       = 1u << 0,
    kFrameFlagGpuValid    = 1u << 1,
    kFrameFlagInGarage    = 1u << 2,
    kFrameFlagPhotoMode   = 1u << 3,
    kFrameFlagSimPaused   = 1u << 4,
    kFrameFlagBgThrottled = 1u << 5,
};

enum GpuPassId : size_t {
    GpuPass_SkyEnvmap = 0,
    GpuPass_DynEnvShadow,
    GpuPass_PlanarRefl,
    GpuPass_DynEnvmap,
    GpuPass_DynEnvGeom,
    GpuPass_DynEnvSky,
    GpuPass_DynEnvMips,
    GpuPass_GBuffer,
    GpuPass_OutdoorShadow,
    GpuPass_SpotShadow,
    GpuPass_DeferredLight,
    GpuPass_TiledLights,
    GpuPass_SpotLights,
    GpuPass_OutdoorLight,
    GpuPass_SSAO,
    GpuPass_HBAO,
    GpuPass_Sky,
    GpuPass_DoF,
    GpuPass_FinalPost,
    GpuPass_Bloom,
    GpuPass_Tonemap,
    GpuPass_SMAA,
    GpuPass_FXAA,
    GpuPass_Resample,
    GpuPass_Scaleform,
    GpuPass_Count
};

inline constexpr const char* kGpuPassCsvNames[GpuPass_Count] = {
    "gpu_sky_envmap_ms",
    "gpu_dyn_env_shadow_ms",
    "gpu_planar_refl_ms",
    "gpu_dyn_envmap_ms",
    "gpu_dyn_env_geom_ms",
    "gpu_dyn_env_sky_ms",
    "gpu_dyn_env_mips_ms",
    "gpu_gbuffer_ms",
    "gpu_outdoor_shadow_ms",
    "gpu_spot_shadow_ms",
    "gpu_deferred_light_ms",
    "gpu_tiled_lights_ms",
    "gpu_spot_lights_ms",
    "gpu_outdoor_light_ms",
    "gpu_ssao_ms",
    "gpu_hbao_ms",
    "gpu_sky_ms",
    "gpu_dof_ms",
    "gpu_final_post_ms",
    "gpu_bloom_ms",
    "gpu_tonemap_ms",
    "gpu_smaa_ms",
    "gpu_fxaa_ms",
    "gpu_resample_ms",
    "gpu_scaleform_ms",
};

inline constexpr const char* kGpuPassShortNames[GpuPass_Count] = {
    "SkyEnv",
    "DynEnvSh",
    "Planar",
    "DynEnv",
    "EnvGeom",
    "EnvSky",
    "EnvMips",
    "GBuf",
    "SunSh",
    "SpotSh",
    "DefLight",
    "TiledL",
    "SpotL",
    "OutdoorL",
    "SSAO",
    "HBAO",
    "Sky",
    "DoF",
    "FinalPost",
    "Bloom",
    "Tonemap",
    "SMAA",
    "FXAA",
    "Resample",
    "Scaleform",
};

struct FrameSample {
    uint64_t frameIndex           = 0;
    double   frameMs              = 0.0;
    double   mainMs               = 0.0;
    double   serverJobMs          = 0.0;
    double   gameTimeMs           = 0.0;
    double   clientMs             = 0.0;
    double   renderJobMs          = 0.0;
    double   gpuMs                = 0.0;
    double   presentMs            = 0.0;
    double   lockWaitMs           = 0.0;
    double   havokMs              = 0.0;
    double   havokPrimaryMs       = 0.0;
    double   havokEffectMs        = 0.0;
    double   havokToiMs           = 0.0;
    double   streamingMs          = 0.0;
    double   enlightenMs          = 0.0;
    double   audioMs              = 0.0;
    double   uiMs                 = 0.0;
    double   ruMidHookMs          = 0.0;
    uint32_t ruMidHookCalls       = 0;
    uint32_t wakeupQueueCount     = 0;
    uint32_t primaryActiveIslands = 0;
    uint32_t effectActiveIslands  = 0;
    uint32_t toiQueueCount        = 0;
    uint32_t allocCount           = 0;
    uint64_t allocBytes           = 0;
    uint32_t lockWaitCount        = 0;
    uint32_t flags                = 0;
    double   mvCameraMs           = 0.0;
    double   mvDynamicMs          = 0.0;
    double   mvReactiveMs         = 0.0;
    double   mvMotionBlurMs       = 0.0;
    double   fsr1EasuMs           = 0.0;
    double   fsr3Ms               = 0.0;
    double   fsr4Ms               = 0.0;
    double   envCopyMs            = 0.0;
    double   envReprojMs          = 0.0;
    double   gpuPassMs[GpuPass_Count]{};
};

struct MidHookStatSnapshot {
    const char* label      = "";
    uintptr_t   target     = 0;
    uint64_t    totalCalls = 0;
    uint64_t    frameCalls = 0;
    double      frameMs    = 0.0;
    double      peakMs     = 0.0;
};

struct InstalledHookRecord {
    uint8_t     kind   = 0; // 0 = Inline, 1 = Mid, 2 = Vtable
    uintptr_t   target = 0;
    const char* label  = "";
};

inline bool IsTemporalUpscalerMode(uint8_t mode) noexcept {
    const auto aa = static_cast<ru::RuProfilerAaMode>(mode);
    return aa == ru::RuProfilerAaMode::Fsr3 || aa == ru::RuProfilerAaMode::Fsr4;
}

inline const char* AaModeShortName(
    uint8_t mode,
    const char* fsr3Name = nullptr,
    const char* fsr4Name = nullptr,
    const char* fsr3Fallback = "FSR 3.1") noexcept {
    switch (static_cast<ru::RuProfilerAaMode>(mode)) {
        case ru::RuProfilerAaMode::None:       return "OFF";
        case ru::RuProfilerAaMode::FxaaLow:    return "FXAA-L";
        case ru::RuProfilerAaMode::FxaaMedium: return "FXAA-M";
        case ru::RuProfilerAaMode::Fxaa:       return "FXAA";
        case ru::RuProfilerAaMode::Smaa:       return "SMAA";
        case ru::RuProfilerAaMode::SmaaT2x:    return "SMAA T2x";
        case ru::RuProfilerAaMode::Fsr3:
            return (fsr3Name != nullptr && fsr3Name[0] != '\0') ? fsr3Name : fsr3Fallback;
        case ru::RuProfilerAaMode::Fsr4:
            return (fsr4Name != nullptr && fsr4Name[0] != '\0') ? fsr4Name : "FSR 4";
        default:
            return "Unknown";
    }
}

inline const char* UpscalerPresetShortName(uint8_t preset) noexcept {
    switch (preset) {
        case 0u: return "NativeAA";
        case 1u: return "Quality";
        case 2u: return "Balanced";
        case 3u: return "Perf";
        case 4u: return "UltraPerf";
        default: return "Custom";
    }
}

inline double QpcInvFreqMs() noexcept {
    return 1000.0 / static_cast<double>(ru::time::QpcFreq());
}

// Shared/exclusive SRWLOCK gate ensuring active calls finish before teardown runs.
struct ShutdownGate {
    std::atomic<bool> shuttingDown{false};
    SRWLOCK           lock = SRWLOCK_INIT;

    struct Guard {
        ShutdownGate& gate;
        bool          entered = false;

        explicit Guard(ShutdownGate& g) noexcept : gate(g) {
            if (gate.shuttingDown.load(std::memory_order_acquire)) {
                return;
            }
            AcquireSRWLockShared(&gate.lock);
            if (gate.shuttingDown.load(std::memory_order_acquire)) {
                ReleaseSRWLockShared(&gate.lock);
                return;
            }
            entered = true;
        }

        ~Guard() noexcept {
            if (entered) {
                ReleaseSRWLockShared(&gate.lock);
            }
        }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };

    void BeginShutdown() noexcept {
        shuttingDown.store(true, std::memory_order_seq_cst);
    }

    bool IsShuttingDown() const noexcept {
        return shuttingDown.load(std::memory_order_acquire);
    }

    template <typename Fn>
    void Shutdown(Fn&& teardown) noexcept {
        BeginShutdown();
        AcquireSRWLockExclusive(&lock);
        teardown();
        ReleaseSRWLockExclusive(&lock);
    }
};

// RAII wrapper for SwapChain -> Device, immediate context, backbuffer desc, and RTV.
struct AcquiredBackBuffer {
    ID3D11Device*           dev     = nullptr;
    ID3D11DeviceContext*    ctx     = nullptr;
    ID3D11Texture2D*        backbuf = nullptr;
    ID3D11RenderTargetView* rtv     = nullptr;
    D3D11_TEXTURE2D_DESC    desc{};

    AcquiredBackBuffer() noexcept = default;
    ~AcquiredBackBuffer() noexcept { Release(); }

    AcquiredBackBuffer(const AcquiredBackBuffer&) = delete;
    AcquiredBackBuffer& operator=(const AcquiredBackBuffer&) = delete;

    bool Acquire(void* swapChainPtr) noexcept {
        Release();
        if (swapChainPtr == nullptr) {
            return false;
        }
        auto* swapChain = static_cast<IDXGISwapChain*>(swapChainPtr);
        if (FAILED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || dev == nullptr) {
            Release();
            return false;
        }
        dev->GetImmediateContext(&ctx);
        if (ctx == nullptr) {
            Release();
            return false;
        }
        if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))) ||
            backbuf == nullptr) {
            Release();
            return false;
        }
        backbuf->GetDesc(&desc);
        if (desc.Width == 0u || desc.Height == 0u) {
            Release();
            return false;
        }
        return true;
    }

    bool CreateRtv() noexcept {
        if (dev == nullptr || backbuf == nullptr) {
            return false;
        }
        const HRESULT hr = dev->CreateRenderTargetView(backbuf, nullptr, &rtv);
        ru::mem::SafeRelease(backbuf);
        if (FAILED(hr) || rtv == nullptr) {
            ru::mem::SafeRelease(rtv);
            return false;
        }
        return true;
    }

    void Release() noexcept {
        ru::mem::SafeRelease(rtv);
        ru::mem::SafeRelease(backbuf);
        ru::mem::SafeRelease(ctx);
        ru::mem::SafeRelease(dev);
        desc = D3D11_TEXTURE2D_DESC{};
    }
};

inline bool IsJmpStub(uintptr_t addr) noexcept {
    if (!ru::mem::IsMemoryReadable(addr, 6)) {
        return false;
    }
    const auto* b = reinterpret_cast<const uint8_t*>(addr);
    if (b[0] == 0xE9) {
        return true;
    }
    if (b[0] == 0xFF && b[1] == 0x25) {
        return true;
    }
    if (ru::mem::IsMemoryReadable(addr, 12) &&
        b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0) {
        return true;
    }
    return false;
}

bool IsRuHookedTarget(uintptr_t target) noexcept;

// Creates and enables a SafetyHookInline without notifying HookProfiler's RU hook registry.
inline bool CreateAndEnableProfilerInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    auto res = safetyhook::InlineHook::create(
        reinterpret_cast<void*>(target), detour, safetyhook::InlineHook::StartDisabled);
    if (!res) {
        ru::log::Warn("Profiler: InlineHook create failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    slot = std::move(*res);
    if (const auto enableRes = slot->enable(); !enableRes) {
        slot->reset();
        ru::log::Warn("Profiler: InlineHook enable failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    return true;
}

// Installs a SafetyHookInline directly without notifying HookProfiler's RU hook registry.
// Accepts either a vanilla prologue or an already-installed jump stub when RU hooked the target.
inline bool InstallChainedInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    uintptr_t expectedEnd,
    void* detour,
    const char* label,
    bool exactEnd = false) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    if (!ru::hooks::VerifyFunctionPdata(target, expectedEnd, label, exactEnd)) {
        return false;
    }
    if (!ru::mem::IsMemoryReadable(target, 5)) {
        ru::log::Warn("Profiler: target unreadable for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    if (IsJmpStub(target) && !IsRuHookedTarget(target)) {
        ru::log::Warn("Profiler: unexpected pre-existing jump stub for %s @ 0x%llX; proceeding with chain.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
    }
    return CreateAndEnableProfilerInlineHook(slot, target, detour, label);
}

// Installs a SafetyHookMid directly without notifying HookProfiler's RU hook registry.
inline bool InstallChainedMidHook(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    safetyhook::MidHookFn detour,
    const char* label,
    bool exactEnd = false) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    if (!ru::hooks::VerifyFunctionPdataContaining(target, expectedBegin, expectedEnd, label, exactEnd)) {
        return false;
    }
    if (!ru::mem::IsMemoryReadable(target, 5)) {
        ru::log::Warn("Profiler: MidHook target unreadable for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    if (IsRuHookedTarget(target) || IsJmpStub(target)) {
        ru::log::Warn("Profiler: skipping MidHook for %s @ 0x%llX (existing hook or jump stub present).",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    auto res = safetyhook::MidHook::create(reinterpret_cast<void*>(target), detour);
    if (!res) {
        ru::log::Warn("Profiler: MidHook create failed for %s @ 0x%llX.",
                      label ? label : "<unnamed>",
                      static_cast<unsigned long long>(target));
        return false;
    }
    slot = std::move(*res);
    return true;
}

} // namespace ru::profiler
