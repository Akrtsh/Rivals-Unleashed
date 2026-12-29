// SPDX-License-Identifier: MIT
#include "core/ProfilerBridge.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/RuntimeState.h"
#include "display/lighting/DynamicEnvmapOpt.h"
#include "display/rhi/FsrDx12Bridge.h"
#include "display/temporal/JitterController.h"
#include "display/passes/MotionBlur.h"
#include "display/temporal/MotionVectors.h"
#include "display/temporal/TemporalAa.h"
#include "display/temporal/Upscaler.h"
#include "display/passes/Gtao.h"

#include <d3d11.h>
#include <windows.h>

#include <atomic>
#include <cstdio>

namespace ru {
namespace {

static_assert(static_cast<uint8_t>(RuProfilerAaMode::None)       == static_cast<uint8_t>(AntiAliasingMode::None));
static_assert(static_cast<uint8_t>(RuProfilerAaMode::FxaaLow)    == static_cast<uint8_t>(AntiAliasingMode::FxaaLow));
static_assert(static_cast<uint8_t>(RuProfilerAaMode::FxaaMedium) == static_cast<uint8_t>(AntiAliasingMode::FxaaMedium));
static_assert(static_cast<uint8_t>(RuProfilerAaMode::Fxaa)       == static_cast<uint8_t>(AntiAliasingMode::Fxaa));
static_assert(static_cast<uint8_t>(RuProfilerAaMode::Smaa)       == static_cast<uint8_t>(AntiAliasingMode::Smaa));
static_assert(static_cast<uint8_t>(RuProfilerAaMode::SmaaT2x)    == static_cast<uint8_t>(AntiAliasingMode::SmaaT2x));
static_assert(static_cast<uint8_t>(RuProfilerAaMode::Fsr3)       == static_cast<uint8_t>(AntiAliasingMode::Fsr3));
static_assert(static_cast<uint8_t>(RuProfilerAaMode::Fsr4)       == static_cast<uint8_t>(AntiAliasingMode::Fsr4));

static_assert(static_cast<uint8_t>(RuProfilerJitterMode::Off)           == static_cast<uint8_t>(display::JitterMode::Off));
static_assert(static_cast<uint8_t>(RuProfilerJitterMode::SmaaT2x2Point) == static_cast<uint8_t>(display::JitterMode::SmaaT2x2Point));
static_assert(static_cast<uint8_t>(RuProfilerJitterMode::Halton23)      == static_cast<uint8_t>(display::JitterMode::Halton23));

static_assert(static_cast<uint32_t>(RuProfilerMvConsumer::SmaaT2x)        == static_cast<uint32_t>(display::MvConsumer::SmaaT2x));
static_assert(static_cast<uint32_t>(RuProfilerMvConsumer::ProfilerViewer) == static_cast<uint32_t>(display::MvConsumer::ProfilerViewer));
static_assert(static_cast<uint32_t>(RuProfilerMvConsumer::HaltonTest)     == static_cast<uint32_t>(display::MvConsumer::HaltonTest));
static_assert(static_cast<uint32_t>(RuProfilerMvConsumer::MotionBlurV2)   == static_cast<uint32_t>(display::MvConsumer::MotionBlurV2));
static_assert(static_cast<uint32_t>(RuProfilerMvConsumer::Upscaler)       == static_cast<uint32_t>(display::MvConsumer::Upscaler));

std::atomic<RuProfilerWndProcObserver> g_wndProcBridgeTarget{nullptr};
std::atomic<RuProfilerStageBTagHook>   g_stageBTagBridgeTarget{nullptr};

events::WndProcResult WndProcBridgeThunk(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept {
    events::WndProcResult out{};
    const auto fn = g_wndProcBridgeTarget.load(std::memory_order_acquire);
    if (fn == nullptr) {
        return out;
    }
    const RuProfilerWndProcResult r = fn(hwnd, msg, wParam, lParam);
    out.handled = r.handled;
    out.lresult = r.lresult;
    return out;
}

void HostRegisterWndProcObserver(RuProfilerWndProcObserver fn) noexcept {
    const auto prev = g_wndProcBridgeTarget.exchange(fn, std::memory_order_acq_rel);
    if (fn != nullptr && prev == nullptr) {
        events::RegisterWndProcObserver(&WndProcBridgeThunk);
    }
}

void HostLogMessage(uint8_t level, const char* text) noexcept {
    log::WriteMessage(static_cast<log::LogLevel>(level), text);
}

display::StageBTagDebugTargets StageBTagBridgeThunk(
    void* d3dDevice, uint32_t width, uint32_t height) noexcept {
    display::StageBTagDebugTargets out{};
    const auto fn = g_stageBTagBridgeTarget.load(std::memory_order_acquire);
    if (fn == nullptr) {
        return out;
    }
    const RuProfilerStageBTagTargets r = fn(d3dDevice, width, height);
    if (r.structSize < sizeof(RuProfilerStageBTagTargets)) {
        return out;
    }
    out.tagRtv   = static_cast<ID3D11RenderTargetView*>(r.tagRtv);
    out.psOpaque = static_cast<ID3D11PixelShader*>(r.psOpaque);
    out.psShell  = static_cast<ID3D11PixelShader*>(r.psShell);
    out.active   = r.active;
    return out;
}

void HostSetStageBTagDebugHook(RuProfilerStageBTagHook hook) noexcept {
    g_stageBTagBridgeTarget.store(hook, std::memory_order_release);
    display::SetStageBTagDebugHook(hook != nullptr ? &StageBTagBridgeThunk : nullptr);
}

void HostSetMvConsumerActive(uint32_t consumerMask, bool active) noexcept {
    display::SetMvConsumerActive(static_cast<display::MvConsumer>(consumerMask), active);
}

void HostSetJitterModeOverride(uint8_t mode) noexcept {
    display::SetJitterModeOverride(static_cast<display::JitterMode>(mode));
}

void HostGetJitterViewState(uint32_t viewIndex, RuProfilerJitterViewState* out) noexcept {
    if (!out || out->structSize < sizeof(RuProfilerJitterViewState)) {
        return;
    }
    const display::JitterViewState src = display::GetJitterViewState(viewIndex);
    out->jitterPxX  = src.jitterPxX;
    out->jitterPxY  = src.jitterPxY;
    out->width      = src.width;
    out->height     = src.height;
    out->phaseIndex = src.phaseIndex;
    out->period     = src.period;
    out->mode       = static_cast<uint8_t>(src.mode);
}

void HostGetLastRenderedJitterPx(float* outJx, float* outJy) noexcept {
    float jx = 0.0f;
    float jy = 0.0f;
    display::GetLastRenderedJitterPx(jx, jy);
    if (outJx) *outJx = jx;
    if (outJy) *outJy = jy;
}

void HostGetMotionVectorViewResources(uint32_t viewIndex, RuProfilerMvResources* out) noexcept {
    if (!out || out->structSize < sizeof(RuProfilerMvResources)) {
        return;
    }
    display::MotionVectorViewResources src = display::GetMotionVectorViewResources(viewIndex);
    out->mvSrv               = src.mvSrv;
    out->motionBlurMvSrv     = src.motionBlurMvSrv;
    out->linearDepthSrv      = src.linearDepthSrv;
    out->reactiveSrv         = src.reactiveSrv;
    out->width               = src.width;
    out->height              = src.height;
    out->historyReset        = src.historyReset;
    out->isStaticCamera      = src.isStaticCamera;
    out->pausedMbActive      = src.pausedMbActive;
    out->pausedMbCameraMoved = src.pausedMbCameraMoved;
    out->valid               = src.valid;
    // Release fields not transferred across RuProfilerMvResources.
    src.mvSrv           = nullptr;
    src.motionBlurMvSrv = nullptr;
    src.linearDepthSrv  = nullptr;
    src.reactiveSrv     = nullptr;
    display::ReleaseMotionVectorViewResources(src);
}

void HostReleaseMotionVectorViewResources(RuProfilerMvResources* res) noexcept {
    if (!res || res->structSize < sizeof(RuProfilerMvResources)) {
        return;
    }
    display::MotionVectorViewResources tmp{};
    tmp.mvSrv           = static_cast<ID3D11ShaderResourceView*>(res->mvSrv);
    tmp.motionBlurMvSrv = static_cast<ID3D11ShaderResourceView*>(res->motionBlurMvSrv);
    tmp.linearDepthSrv  = static_cast<ID3D11ShaderResourceView*>(res->linearDepthSrv);
    tmp.reactiveSrv     = static_cast<ID3D11ShaderResourceView*>(res->reactiveSrv);
    display::ReleaseMotionVectorViewResources(tmp);
    *res = RuProfilerMvResources{};
}

void HostGetViewDebugSrvs(uint32_t viewIndex, RuProfilerDebugBuffers* out) noexcept {
    if (!out || out->structSize < sizeof(RuProfilerDebugBuffers)) {
        return;
    }
    const display::DebugBufferSrvs src = display::GetViewDebugSrvs(viewIndex);
    out->linearDepthSrv = src.linearDepthSrv;
    out->rawDepthSrv    = src.rawDepthSrv;
    for (int i = 0; i < 4; ++i) {
        out->gbufferSrvs[i] = src.gbufferSrvs[i];
    }
    out->width  = src.width;
    out->height = src.height;
    out->valid  = src.valid;
}

void HostReleaseViewDebugSrvs(RuProfilerDebugBuffers* srvs) noexcept {
    if (!srvs || srvs->structSize < sizeof(RuProfilerDebugBuffers)) {
        return;
    }
    display::DebugBufferSrvs tmp{};
    tmp.linearDepthSrv = static_cast<ID3D11ShaderResourceView*>(srvs->linearDepthSrv);
    tmp.rawDepthSrv    = static_cast<ID3D11ShaderResourceView*>(srvs->rawDepthSrv);
    for (int i = 0; i < 4; ++i) {
        tmp.gbufferSrvs[i] = static_cast<ID3D11ShaderResourceView*>(srvs->gbufferSrvs[i]);
    }
    display::ReleaseViewDebugSrvs(tmp);
    *srvs = RuProfilerDebugBuffers{};
}

void HostGetGtaoDebugSrv(RuProfilerGtaoDebug* out) noexcept {
    if (!out || out->structSize < sizeof(RuProfilerGtaoDebug)) {
        return;
    }
    const display::GtaoDebugSrv src = display::GetGtaoDebugSrv();
    out->aoSrv  = src.aoSrv;
    out->width  = src.width;
    out->height = src.height;
    out->valid  = src.valid;
}

void HostReleaseGtaoDebugSrv(RuProfilerGtaoDebug* dbg) noexcept {
    if (!dbg || dbg->structSize < sizeof(RuProfilerGtaoDebug)) {
        return;
    }
    auto* srv = static_cast<ID3D11ShaderResourceView*>(dbg->aoSrv);
    ru::mem::SafeRelease(srv);
    const uint32_t sz = dbg->structSize;
    *dbg = RuProfilerGtaoDebug{};
    dbg->structSize = sz;
}

void HostGetMotionBlurTileSnapshot(uint32_t viewIndex, RuProfilerMbTileSnapshot* out) noexcept {
    if (!out || out->structSize < sizeof(RuProfilerMbTileSnapshot)) {
        return;
    }
    const display::MotionBlurTileSnapshot src = display::GetMotionBlurTileSnapshot(viewIndex);
    for (int i = 0; i < 9; ++i) {
        out->tileListSrv[i] = src.tileListSrv[i];
    }
    out->tileArgsBuf = src.tileArgsBuf;
    out->width       = src.width;
    out->height      = src.height;
    out->tileW       = src.tileW;
    out->tileH       = src.tileH;
    out->valid       = src.valid;
}

void HostReleaseMotionBlurTileSnapshot(RuProfilerMbTileSnapshot* snap) noexcept {
    if (!snap || snap->structSize < sizeof(RuProfilerMbTileSnapshot)) {
        return;
    }
    auto* argsBuf = static_cast<ID3D11Buffer*>(snap->tileArgsBuf);
    ru::mem::SafeRelease(argsBuf);
    for (void*& srvPtr : snap->tileListSrv) {
        auto* srv = static_cast<ID3D11ShaderResourceView*>(srvPtr);
        ru::mem::SafeRelease(srv);
    }
    const uint32_t sz = snap->structSize;
    *snap = RuProfilerMbTileSnapshot{};
    snap->structSize = sz;
}

bool HostGetUpscaledDisplayLdrInfo(
    uint32_t viewIndex,
    void** outSrv,
    void** outTex,
    uint32_t* outWidth,
    uint32_t* outHeight) noexcept {
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11Texture2D* tex = nullptr;
    uint32_t w = 0u;
    uint32_t h = 0u;
    const bool ok = display::GetUpscaledDisplayLdrInfo(
        viewIndex,
        outSrv ? &srv : nullptr,
        outTex ? &tex : nullptr,
        w,
        h);
    if (outSrv) *outSrv = srv;
    if (outTex) *outTex = tex;
    if (outWidth) *outWidth = w;
    if (outHeight) *outHeight = h;
    return ok;
}

void HostReleaseUpscaledDisplayLdrInfo(void** srv, void** tex) noexcept {
    if (srv != nullptr && *srv != nullptr) {
        auto* s = static_cast<ID3D11ShaderResourceView*>(*srv);
        ru::mem::SafeRelease(s);
        *srv = nullptr;
    }
    if (tex != nullptr && *tex != nullptr) {
        auto* t = static_cast<ID3D11Texture2D*>(*tex);
        ru::mem::SafeRelease(t);
        *tex = nullptr;
    }
}

bool HostGetUpscalerDebugSrvs(RuProfilerUpscalerDebugSrvs* out) noexcept {
    if (!out || out->structSize < sizeof(RuProfilerUpscalerDebugSrvs)) {
        return false;
    }
    display::UpscalerDebugSrvs src{};
    const bool ok = display::GetUpscalerDebugSrvs(src);
    out->currHdrSrv     = src.currHdrSrv;
    out->upscaledHdrSrv = src.upscaledHdrSrv;
    out->fsr1InputSrv   = src.fsr1InputSrv;
    out->fsr1OutputSrv  = src.fsr1OutputSrv;
    out->renderWidth    = src.renderWidth;
    out->renderHeight   = src.renderHeight;
    return ok;
}

void HostReleaseUpscalerDebugSrvs(RuProfilerUpscalerDebugSrvs* srvs) noexcept {
    if (!srvs || srvs->structSize < sizeof(RuProfilerUpscalerDebugSrvs)) {
        return;
    }
    display::UpscalerDebugSrvs tmp{};
    tmp.currHdrSrv     = static_cast<ID3D11ShaderResourceView*>(srvs->currHdrSrv);
    tmp.upscaledHdrSrv = static_cast<ID3D11ShaderResourceView*>(srvs->upscaledHdrSrv);
    tmp.fsr1InputSrv   = static_cast<ID3D11ShaderResourceView*>(srvs->fsr1InputSrv);
    tmp.fsr1OutputSrv  = static_cast<ID3D11ShaderResourceView*>(srvs->fsr1OutputSrv);
    tmp.renderWidth    = srvs->renderWidth;
    tmp.renderHeight   = srvs->renderHeight;
    display::ReleaseUpscalerDebugSrvs(tmp);
    *srvs = RuProfilerUpscalerDebugSrvs{};
}

void HostGetUpscalerTelemetry(RuProfilerUpscalerTelemetry* out) noexcept {
    if (!out || out->structSize < sizeof(RuProfilerUpscalerTelemetry)) {
        return;
    }
    const uint32_t callerSize = out->structSize;
    *out = RuProfilerUpscalerTelemetry{};
    out->structSize = callerSize;
    const display::DisplayUpscalerTelemetry src = display::GetDisplayUpscalerTelemetry();
    const display::TemporalAaKind taaKind = display::GetActiveTemporalAaKind();

    out->valid                   = true;
    out->temporalKind            = static_cast<uint8_t>(taaKind);
    out->requestedAa             = static_cast<uint8_t>(src.requestedAa);
    out->effectiveAa             = static_cast<uint8_t>(src.effectiveAa);
    out->preset                  = static_cast<uint8_t>(src.preset);
    std::snprintf(out->fsr3DisplayName, sizeof(out->fsr3DisplayName), "%s",
                  display::GetFsrDisplayName(AntiAliasingMode::Fsr3));
    std::snprintf(out->fsr4DisplayName, sizeof(out->fsr4DisplayName), "%s",
                  display::GetFsrDisplayName(AntiAliasingMode::Fsr4));
    out->fsr3Supported           = src.fsr3Supported;
    out->fsr4Supported           = src.fsr4Supported;
    out->fsr1ConditionalActive   = src.fsr1ConditionalActive;
    out->renderWidth             = src.renderWidth;
    out->renderHeight            = src.renderHeight;
    out->displayWidth            = src.displayWidth;
    out->displayHeight           = src.displayHeight;
    out->effectiveScaleFactor    = src.effectiveScaleFactor;
    out->mipBiasApplied          = src.mipBiasApplied;
    out->builtInSharpeningActive = src.builtInSharpeningActive;
    out->userSharpness           = src.userSharpness;

    if (src.displayWidth == 0u) {
        const Config cfg = Config::Get();
        const AntiAliasingMode eff = ResolveEffectiveAntiAliasingMode(cfg);
        const float scale = GetEffectiveRenderScale(cfg);
        const auto& fsrCap = display::GetCachedFsrDx12Capability();
        const auto preset = NormalizeFidelityFxPreset(cfg.upscalerPreset);
        out->requestedAa             = static_cast<uint8_t>(cfg.antiAliasing);
        out->effectiveAa             = static_cast<uint8_t>(eff);
        out->fsr3Supported           = fsrCap.fsr3.supported;
        out->fsr4Supported           = fsrCap.fsr4.supported;
        out->fsr1ConditionalActive   = IsConditionalFsr1Mode(eff) && (scale < (1.0f - 1e-4f));
        out->preset                  = static_cast<uint8_t>(preset);
        out->effectiveScaleFactor    = scale;
        out->mipBiasApplied          = display::GetAppliedMipmapBias();
        out->userSharpness           = GetEffectiveSharpness(cfg);
        out->builtInSharpeningActive =
            (IsFidelityFxTemporalUpscaler(eff) || out->fsr1ConditionalActive) &&
            (out->userSharpness > 0.001f);
    }
}

const char* HostGetFsrDisplayName(uint8_t aaMode) noexcept {
    return display::GetFsrDisplayName(static_cast<AntiAliasingMode>(aaMode));
}

constexpr RuProfilerHostApi kHostApi = {
    kProfilerBridgeAbiVersion,
    static_cast<uint32_t>(sizeof(RuProfilerHostApi)),
    &events::RegisterSubsystemPreInit,
    &events::RegisterSubsystemPostInit,
    &events::RegisterOnCleanExit,
    &events::RegisterPresentSwapChainObserver,
    &HostRegisterWndProcObserver,
    &events::SetMidHookWrapCallback,
    &events::SetHookRecordCallback,
    &events::SetAntiLagWaitWrapCallback,
    &state::IsPhotoModeActive,
    &state::IsInGarageOrHideout,
    &state::IsSimulationPaused,
    &state::IsGameWindowForeground,
    &HostLogMessage,
    &log::Flush,
    &log::WriteCrashLine,
    &display::SetMvGpuPassHook,
    &display::SetTemporalGpuPassHook,
    &HostSetStageBTagDebugHook,
    &display::SetDebugSrvsCaptureActive,
    &display::SetTemporalDebugSrvsCaptureActive,
    &display::SetFsrDebugViewActive,
    &HostSetMvConsumerActive,
    &HostSetJitterModeOverride,
    &display::ClearJitterModeOverride,
    &HostGetJitterViewState,
    &HostGetLastRenderedJitterPx,
    &HostGetMotionVectorViewResources,
    &HostGetViewDebugSrvs,
    &HostGetGtaoDebugSrv,
    &HostGetMotionBlurTileSnapshot,
    &HostGetUpscaledDisplayLdrInfo,
    &HostGetUpscalerDebugSrvs,
    &HostReleaseUpscalerDebugSrvs,
    &HostGetUpscalerTelemetry,
    &HostGetFsrDisplayName,
    &display::SetEnvmapGpuPassHook,
    &HostReleaseMotionVectorViewResources,
    &HostReleaseViewDebugSrvs,
    &HostReleaseGtaoDebugSrv,
    &HostReleaseMotionBlurTileSnapshot,
    &HostReleaseUpscaledDisplayLdrInfo,
};

} // namespace

void AttachProfilerIfLoaded(const wchar_t* exeDir) noexcept {
    HMODULE profMod = GetModuleHandleW(L"RivalsProfiler.asi");
    if (profMod == nullptr) {
        return;
    }
    const auto attachFn = reinterpret_cast<FnRuProfilerAttachHost>(
        GetProcAddress(profMod, "RuProfilerAttachHost"));
    if (attachFn == nullptr) {
        log::Warn("ProfilerBridge: RivalsProfiler.asi is loaded but missing RuProfilerAttachHost export.");
        return;
    }
    const bool ok = attachFn(&kHostApi, exeDir);
    if (ok) {
        log::Info("ProfilerBridge: attached RivalsProfiler.asi (ABI v%u).", kProfilerBridgeAbiVersion);
    } else {
        log::Warn("ProfilerBridge: RivalsProfiler.asi rejected host attach (ABI v%u).", kProfilerBridgeAbiVersion);
    }
}

} // namespace ru

extern "C" __declspec(dllexport) const ru::RuProfilerHostApi* __cdecl RuGetProfilerHostApi(uint32_t expectedAbiVersion) noexcept {
    if (expectedAbiVersion != ru::kProfilerBridgeAbiVersion) {
        return nullptr;
    }
    return &ru::kHostApi;
}
