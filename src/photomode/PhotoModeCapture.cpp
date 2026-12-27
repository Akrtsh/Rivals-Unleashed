// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeCapture.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "frostbite/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "display/RenderPipeline.h"
#include "display/SmaaT2xFix.h"
#include "display/TemporalAa.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <objbase.h>
#include <shlobj.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <string>
#include <type_traits>
#include <vector>

namespace ru::photomode {
namespace {

// Verified Frostbite 3 WorldRenderer / WorldRendererView / Dx11RenderContext / Dx11RenderTarget / Dx11Texture offsets:
constexpr uintptr_t kOffWorldRendererSettings      = 0x00C8ULL;  // WorldRenderSettings*
constexpr uintptr_t kOffWorldRendererFrameCount    = 0x0200ULL;  // uint32_t frameCount
constexpr uintptr_t kOffWrsPostProcessAaMode       = 0x0244ULL;  // int32_t PostProcessAntialiasingMode (0..5)

constexpr uintptr_t kOffViewLdrTextureArray        = 0x00A0ULL;  // Dx11Texture* ldrTex[3] (+0xA0, +0xA8, +0xB0)
constexpr uintptr_t kOffViewIndex                  = 0x0560ULL;  // uint32_t viewIndex (0 = Main, 1 = RearView mirror)
constexpr uintptr_t kOffViewUseRenderScaleResample = 0x327A5ULL; // uint8_t useRenderScaleResample
constexpr uintptr_t kOffViewInternalWidth          = 0x329B0ULL; // uint32_t W_int
constexpr uintptr_t kOffViewInternalHeight         = 0x329B4ULL; // uint32_t H_int
constexpr uintptr_t kOffViewOutputRenderTarget     = 0x329C0ULL; // Dx11RenderTarget* SwapChain output RT

constexpr uintptr_t kOffDx11CtxD3dContext          = 0x0018ULL;  // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxActiveRt            = 0x0028ULL;  // Dx11RenderTarget* currently bound RT
constexpr uintptr_t kOffDx11RtRtv0                 = 0x0028ULL;  // ID3D11RenderTargetView* rtv[0]
constexpr uintptr_t kOffDx11TextureD3dTex          = 0x0098ULL;  // ID3D11Texture2D* m_texture
constexpr uintptr_t kOffDx11TextureSrv             = 0x00B0ULL;  // ID3D11ShaderResourceView* m_srv

constexpr uint32_t kMaxD3d11TextureDim      = 16384U;
constexpr uint32_t kMinCaptureDim           = 64U;
constexpr uint32_t kMaxScaleBumpWaitFrames  = 10U;
constexpr uint32_t kMaxT2xConvergeFrames    = 6U;
constexpr uint32_t kMaxTemporalConvergeFrames = 24U;
constexpr size_t   kMaxQueuedEncodeJobs     = 2U;

// Inline verified Windows SDK GUIDs (eliminates any static windowscodecs.lib / uuid.lib link requirement):
constexpr GUID kClsidWicImagingFactory1 = {
    0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}
};
constexpr GUID kGuidContainerFormatPng = {
    0x1b7cfaf4, 0x713f, 0x473c, {0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf}
};
constexpr GUID kGuidWicPixelFormat24bppBGR = {
    0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c}
};
constexpr GUID kFolderIdDocuments = {
    0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7}
};

enum class CapturePhase : uint32_t {
    Idle = 0,
    Armed,
    WaitingScaleBump,
    WaitingT2xConverge,
    WaitingSettle,
};

struct DrawViewFrameInfo {
    uint32_t viewIndex = 0xFFFFFFFFU;
    uint32_t wInt = 0;
    uint32_t hInt = 0;
    uint32_t frameCount = 0;
    int32_t aaMode = -1;
    uint8_t useResample = 0;
    ID3D11DeviceContext* d3dCtx = nullptr;
    uintptr_t fbTexAddr = 0;
    uintptr_t outputRtAddr = 0;
    uintptr_t activeRtAddr = 0;
};

struct EncodeJob {
    std::vector<uint8_t> rawPixels;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    float cropAspect = 0.0f;
    SYSTEMTIME captureTime{};
    void (*onComplete)(bool ok, const wchar_t* path, uint32_t w, uint32_t h) = nullptr;
};

std::atomic<bool> g_installed{false};
std::atomic<bool> g_shuttingDown{false};
std::atomic<uint32_t> g_activeHookCalls{0};

// Render-thread capture state machine (protected by g_stateLock; fast-path phase read via g_phaseAtomic):
SRWLOCK g_stateLock = SRWLOCK_INIT;
std::atomic<uint32_t> g_phaseAtomic{static_cast<uint32_t>(CapturePhase::Idle)};
CapturePhase g_phase = CapturePhase::Idle;
CaptureRequest g_activeReq{};
uint32_t g_targetW = 0;
uint32_t g_targetH = 0;
uint32_t g_phaseFramesElapsed = 0;
uint32_t g_warmupStartFrameCount = 0;
uint32_t g_t2xMinAdvanceFrames = 1U;
bool g_scaleBumpApplied = false;

// Background Win32 PNG encoder worker (strictly zero thread_local / zero .tls):
SRWLOCK g_queueLock = SRWLOCK_INIT;
ru::NoDestruct<std::deque<EncodeJob>> g_encodeQueue{};
std::atomic<size_t> g_pendingEncodeCount{0};
std::atomic<bool> g_workerStop{false};
HANDLE g_workerWakeEvent = nullptr;
HANDLE g_workerThread = nullptr;

// Exact Frostbite 3 GameRenderer::buildViews (0x1402A89A9..0x1402A89FD) scaling math:
void ComputeFrostbiteScaledDimensions(
    uint32_t vpW,
    uint32_t vpH,
    float scale,
    uint32_t& outW,
    uint32_t& outH) noexcept {
    int w = static_cast<int>(static_cast<float>(vpW) * scale);
    int h = static_cast<int>(static_cast<float>(vpH) * scale);
    if (std::fabs(scale - 1.0f) > 0.0001f) {
        w = (w + 3) & ~3;
        h = (h + 3) & ~3;
    }
    outW = (w > 0) ? static_cast<uint32_t>(w) : 0U;
    outH = (h > 0) ? static_cast<uint32_t>(h) : 0U;
}

SRWLOCK g_scaleOverrideLock = SRWLOCK_INIT;

bool ReadDrawViewContextSeh(
    uintptr_t rsi,
    uintptr_t r15,
    uintptr_t r14,
    uint32_t ldrIdxIn,
    DrawViewFrameInfo& outInfo) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(rsi) || !ru::seh::IsPlausibleUserPtr(r15) || !ru::seh::IsPlausibleUserPtr(r14)) {
        return false;
    }

    __try {
        outInfo.viewIndex = *reinterpret_cast<const uint32_t*>(rsi + kOffViewIndex);
        if (outInfo.viewIndex != 0U) {
            return false;
        }

        outInfo.useResample  = *reinterpret_cast<const uint8_t*>(rsi + kOffViewUseRenderScaleResample);
        outInfo.wInt         = *reinterpret_cast<const uint32_t*>(rsi + kOffViewInternalWidth);
        outInfo.hInt         = *reinterpret_cast<const uint32_t*>(rsi + kOffViewInternalHeight);
        outInfo.frameCount   = *reinterpret_cast<const uint32_t*>(r15 + kOffWorldRendererFrameCount);
        outInfo.outputRtAddr = *reinterpret_cast<const uintptr_t*>(rsi + kOffViewOutputRenderTarget);
        outInfo.activeRtAddr = *reinterpret_cast<const uintptr_t*>(r14 + kOffDx11CtxActiveRt);
        outInfo.d3dCtx       = *reinterpret_cast<ID3D11DeviceContext* const*>(r14 + kOffDx11CtxD3dContext);

        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(r15 + kOffWorldRendererSettings);
        if (ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            outInfo.aaMode = *reinterpret_cast<const int32_t*>(wrsAddr + kOffWrsPostProcessAaMode);
        } else {
            outInfo.aaMode = -1;
        }

        if (outInfo.useResample != 0U) {
            const uintptr_t ldrIdx = static_cast<uintptr_t>(ldrIdxIn & 1U);
            outInfo.fbTexAddr = *reinterpret_cast<const uintptr_t*>(rsi + ldrIdx * sizeof(uintptr_t) + kOffViewLdrTextureArray);
        } else {
            outInfo.fbTexAddr = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outInfo.d3dCtx)) &&
           outInfo.wInt >= kMinCaptureDim &&
           outInfo.hInt >= kMinCaptureDim &&
           outInfo.wInt <= kMaxD3d11TextureDim &&
           outInfo.hInt <= kMaxD3d11TextureDim;
}

bool ReadDx11TexturePointersSeh(
    uintptr_t fbTexAddr,
    ID3D11ShaderResourceView*& outSrv,
    ID3D11Texture2D*& outTex) noexcept {
    outSrv = nullptr;
    outTex = nullptr;
    if (!ru::seh::IsPlausibleUserPtr(fbTexAddr)) {
        return false;
    }
    __try {
        outSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(fbTexAddr + kOffDx11TextureSrv);
        outTex = *reinterpret_cast<ID3D11Texture2D* const*>(fbTexAddr + kOffDx11TextureD3dTex);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outSrv = nullptr;
        outTex = nullptr;
        return false;
    }
}

bool ReadDx11RenderTargetRtv0Seh(uintptr_t rtAddr, ID3D11RenderTargetView*& outRtv0) noexcept {
    outRtv0 = nullptr;
    if (!ru::seh::IsPlausibleUserPtr(rtAddr)) {
        return false;
    }
    __try {
        outRtv0 = *reinterpret_cast<ID3D11RenderTargetView* const*>(rtAddr + kOffDx11RtRtv0);
        return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outRtv0));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outRtv0 = nullptr;
        return false;
    }
}

bool QueryTexture2DFromViewSeh(ID3D11View* view, ID3D11Texture2D*& outTex2d) noexcept {
    outTex2d = nullptr;
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(view))) {
        return false;
    }
    ID3D11Resource* res = nullptr;
    __try {
        view->GetResource(&res);
        if (res) {
            const HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&outTex2d));
            ID3D11Resource* toRelease = res;
            res = nullptr;
            toRelease->Release();
            if (FAILED(hr)) {
                outTex2d = nullptr;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outTex2d = nullptr;
        return false;
    }
    return outTex2d != nullptr;
}

bool AddRefTexture2DSeh(ID3D11Texture2D* rawTex, ID3D11Texture2D*& outTex2d) noexcept {
    outTex2d = nullptr;
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(rawTex))) {
        return false;
    }
    __try {
        rawTex->AddRef();
        outTex2d = rawTex;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outTex2d = nullptr;
        return false;
    }
}

bool QueryOutputViewportDimensions(
    const DrawViewFrameInfo& info,
    uint32_t& outVpW,
    uint32_t& outVpH) noexcept {
    outVpW = 0;
    outVpH = 0;

    // 1. Prefer the SwapChain output RT ([rsi + 0x329C0] -> rtv[0]) texture dimensions.
    ID3D11RenderTargetView* outRtv = nullptr;
    if (ReadDx11RenderTargetRtv0Seh(info.outputRtAddr, outRtv)) {
        ID3D11Texture2D* outTex = nullptr;
        if (QueryTexture2DFromViewSeh(outRtv, outTex)) {
            D3D11_TEXTURE2D_DESC desc{};
            outTex->GetDesc(&desc);
            outTex->Release();
            if (desc.Width >= kMinCaptureDim && desc.Height >= kMinCaptureDim &&
                desc.Width <= kMaxD3d11TextureDim && desc.Height <= kMaxD3d11TextureDim) {
                outVpW = desc.Width;
                outVpH = desc.Height;
                return true;
            }
        }
    }

    // 2. When unscaled (100%), W_int x H_int is already the exact output viewport.
    if (info.useResample == 0U) {
        outVpW = info.wInt;
        outVpH = info.hInt;
        return true;
    }

    // 3. Fallback: derive from currently active resolution scale.
    const float activeTemp = ru::frostbite::GetTemporaryResolutionScaleOverride();
    const float currentScale = (activeTemp > 0.0f)
        ? std::clamp(activeTemp, 0.33f, 2.00f)
        : std::clamp(GetEffectiveRenderScale(Config::Get()), 0.33f, 1.50f);
    if (currentScale > 0.01f) {
        outVpW = static_cast<uint32_t>(std::llround(static_cast<double>(info.wInt) / static_cast<double>(currentScale)));
        outVpH = static_cast<uint32_t>(std::llround(static_cast<double>(info.hInt) / static_cast<double>(currentScale)));
        return outVpW >= kMinCaptureDim && outVpH >= kMinCaptureDim;
    }
    return false;
}

// 12-case post-AA surface acquisition (all 6 AA modes x scaled/unscaled, plus FinalPost display-res upscaler):
// - Display-res FinalPost: read [rsi+0x329C0] (outputRenderTarget) -> rtv[0] -> GetResource (W_dsp x H_dsp).
// - Scaled   ([rsi+0x327A5] != 0): read Dx11Texture* at [rsi + (ebx&1)*8 + 0xA0] -> m_srv (+0xB0) -> GetResource.
// - Unscaled ([rsi+0x327A5] == 0): read active RT via OMGetRenderTargets(1, &rtv0, nullptr) -> GetResource
//   (NEVER read [rsi+0xA8] at 100% scale, as that is the SMAA edge map).
bool AcquirePostAaSurface(
    const DrawViewFrameInfo& info,
    ID3D11Texture2D*& outSrcTex,
    D3D11_TEXTURE2D_DESC& outDesc) noexcept {
    outSrcTex = nullptr;
    outDesc = D3D11_TEXTURE2D_DESC{};

    const bool displayResFinalPost = ru::display::HasViewProducedDisplayResInFinalPost(0U);
    uint32_t expectedW = info.wInt;
    uint32_t expectedH = info.hInt;

    if (displayResFinalPost) {
        ID3D11RenderTargetView* outRtv = nullptr;
        if (ReadDx11RenderTargetRtv0Seh(info.outputRtAddr, outRtv)) {
            QueryTexture2DFromViewSeh(outRtv, outSrcTex);
        }
        uint32_t vpW = info.wInt;
        uint32_t vpH = info.hInt;
        if (QueryOutputViewportDimensions(info, vpW, vpH)) {
            expectedW = vpW;
            expectedH = vpH;
        }
    } else if (info.useResample != 0U) {
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11Texture2D* rawTex = nullptr;
        if (ReadDx11TexturePointersSeh(info.fbTexAddr, srv, rawTex)) {
            if (!QueryTexture2DFromViewSeh(srv, outSrcTex)) {
                AddRefTexture2DSeh(rawTex, outSrcTex);
            }
        }
    } else {
        ID3D11RenderTargetView* rtv0 = nullptr;
        info.d3dCtx->OMGetRenderTargets(1U, &rtv0, nullptr);
        if (rtv0) {
            QueryTexture2DFromViewSeh(rtv0, outSrcTex);
            rtv0->Release();
        }
        if (!outSrcTex) {
            ID3D11RenderTargetView* fallbackRtv = nullptr;
            if (ReadDx11RenderTargetRtv0Seh(info.activeRtAddr, fallbackRtv)) {
                QueryTexture2DFromViewSeh(fallbackRtv, outSrcTex);
            }
        }
    }

    if (!outSrcTex) {
        log::Warn("PhotoModeCapture: failed to acquire post-AA surface (useResample=%u, dispFinal=%d, aa=%d, W=%u, H=%u).",
                  static_cast<unsigned>(info.useResample), displayResFinalPost ? 1 : 0, info.aaMode, info.wInt, info.hInt);
        return false;
    }

    outSrcTex->GetDesc(&outDesc);
    if (outDesc.Width != expectedW || outDesc.Height != expectedH || outDesc.SampleDesc.Count != 1U) {
        log::Warn("PhotoModeCapture: surface mismatch (got %ux%u MSAA=%u, expected %ux%u MSAA=1, useResample=%u, dispFinal=%d, aa=%d).",
                  outDesc.Width, outDesc.Height, outDesc.SampleDesc.Count,
                  expectedW, expectedH, static_cast<unsigned>(info.useResample), displayResFinalPost ? 1 : 0, info.aaMode);
        outSrcTex->Release();
        outSrcTex = nullptr;
        return false;
    }

    return true;
}

uint32_t GetSupportedBytesPerPixel(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return 4U;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return 8U;
        default:
            return 0U;
    }
}

// Queries DXGI local VRAM budget/usage (IDXGIAdapter3::QueryVideoMemoryInfo with DXGI_ADAPTER_DESC fallback)
// to prevent Frostbite's Dx11Texture_create int3 crash on D3D11 CreateTexture2D E_OUTOFMEMORY / >16384px.
bool CheckVramBudgetForTarget(
    ID3D11DeviceContext* d3dCtx,
    uint32_t candW,
    uint32_t candH,
    uint32_t curW,
    uint32_t curH,
    uint64_t& outEstMb,
    uint64_t& outAvailMb,
    const char*& outReason) noexcept {
    outEstMb = 0;
    outAvailMb = 0;
    outReason = "";

    if (candW < kMinCaptureDim || candH < kMinCaptureDim ||
        candW > kMaxD3d11TextureDim || candH > kMaxD3d11TextureDim) {
        outReason = "exceeds D3D11 16384px texture limit";
        return false;
    }

    const uint64_t candPx = static_cast<uint64_t>(candW) * static_cast<uint64_t>(candH);
    const uint64_t curPx  = static_cast<uint64_t>(curW) * static_cast<uint64_t>(curH);
    // ~104 B/px covers ~25 Frostbite full/half-res RTs + DiaphragmDof FP16 pyramid/scratch targets + capture staging.
    const uint64_t estBytes = candPx * 104ULL;
    outEstMb = estBytes / (1024ULL * 1024ULL);

    if (candPx <= curPx) {
        return true;
    }

    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        outReason = "ID3D11Device unavailable";
        return false;
    }

    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* dxgiAdapter = nullptr;
    bool ok = false;

    if (SUCCEEDED(d3dDev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) && dxgiDev) {
        if (SUCCEEDED(dxgiDev->GetAdapter(&dxgiAdapter)) && dxgiAdapter) {
            constexpr uint64_t kTransientSafetyMargin = 128ULL * 1024ULL * 1024ULL;

            IDXGIAdapter3* adapter3 = nullptr;
            if (SUCCEEDED(dxgiAdapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0U, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo)) &&
                    memInfo.Budget > 0ULL) {
                    const uint64_t headroom = (memInfo.Budget > memInfo.CurrentUsage)
                        ? (memInfo.Budget - memInfo.CurrentUsage)
                        : 0ULL;
                    outAvailMb = headroom / (1024ULL * 1024ULL);
                    if (headroom >= estBytes + kTransientSafetyMargin) {
                        ok = true;
                    } else {
                        outReason = "insufficient DXGI local VRAM headroom";
                    }
                }
                adapter3->Release();
            }

            if (!ok && outReason[0] == '\0') {
                DXGI_ADAPTER_DESC desc{};
                if (SUCCEEDED(dxgiAdapter->GetDesc(&desc)) && desc.DedicatedVideoMemory > 0) {
                    const uint64_t dedicated = static_cast<uint64_t>(desc.DedicatedVideoMemory);
                    const uint64_t conservativeCap = (dedicated * 60ULL) / 100ULL;
                    outAvailMb = dedicated / (1024ULL * 1024ULL);
                    if ((estBytes + 256ULL * 1024ULL * 1024ULL) <= dedicated && estBytes <= conservativeCap) {
                        ok = true;
                    } else {
                        outReason = "exceeds conservative DedicatedVideoMemory cap";
                    }
                } else {
                    outReason = "DXGI adapter VRAM query unavailable";
                }
            }

            dxgiAdapter->Release();
        } else {
            outReason = "IDXGIAdapter unavailable";
        }
        dxgiDev->Release();
    } else {
        outReason = "IDXGIDevice unavailable";
    }

    d3dDev->Release();
    return ok;
}

// Selects the highest safe temporary resolution scale <= requestedScale (stepping 2.0 -> 1.5 -> current scale on VRAM/dim limits).
float SelectSafeTemporaryScale(
    const DrawViewFrameInfo& info,
    float requestedScale,
    uint32_t vpW,
    uint32_t vpH,
    uint32_t& outTargetW,
    uint32_t& outTargetH) noexcept {
    outTargetW = info.wInt;
    outTargetH = info.hInt;

    if (!std::isfinite(requestedScale) || requestedScale <= 0.0f) {
        return 0.0f;
    }

    const float clampedReq = std::clamp(requestedScale, 0.33f, 2.00f);
    float candidates[2] = {clampedReq, 0.0f};
    size_t candCount = 1U;
    if (clampedReq > 1.501f) {
        candidates[1] = 1.50f;
        candCount = 2U;
    }

    for (size_t i = 0; i < candCount; ++i) {
        const float candScale = candidates[i];
        uint32_t candW = 0;
        uint32_t candH = 0;
        ComputeFrostbiteScaledDimensions(vpW, vpH, candScale, candW, candH);
        if (candW == info.wInt && candH == info.hInt) {
            // Already at this exact internal resolution; no resize required.
            return 0.0f;
        }

        uint64_t estMb = 0;
        uint64_t availMb = 0;
        const char* reason = "";
        if (CheckVramBudgetForTarget(info.d3dCtx, candW, candH, info.wInt, info.hInt, estMb, availMb, reason)) {
            if (i > 0U) {
                log::Warn("PhotoModeCapture: stepped down shutter capture scale to %.0f%% (%ux%u, est ~%llu MB / avail %llu MB).",
                          candScale * 100.0f, candW, candH,
                          static_cast<unsigned long long>(estMb),
                          static_cast<unsigned long long>(availMb));
            }
            outTargetW = candW;
            outTargetH = candH;
            return candScale;
        }

        log::Warn("PhotoModeCapture: rejected %.0f%% shutter scale (%ux%u, est ~%llu MB, avail %llu MB): %s.",
                  candScale * 100.0f, candW, candH,
                  static_cast<unsigned long long>(estMb),
                  static_cast<unsigned long long>(availMb),
                  reason);
    }

    log::Warn("PhotoModeCapture: falling back to current internal render resolution (%ux%u).", info.wInt, info.hInt);
    return 0.0f;
}

bool EnqueueReadbackJobOnRenderThread(
    const DrawViewFrameInfo& info,
    const CaptureRequest& req) noexcept {
    if (!info.d3dCtx || info.d3dCtx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        log::Error("PhotoModeCapture: cannot Map(D3D11_MAP_READ) staging texture on a deferred D3D11 context (AsyncCmdListExecutionEnable).");
        return false;
    }

    ID3D11Texture2D* srcTex = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    if (!AcquirePostAaSurface(info, srcTex, desc)) {
        return false;
    }

    const uint32_t bpp = GetSupportedBytesPerPixel(desc.Format);
    if (bpp == 0U) {
        log::Error("PhotoModeCapture: unsupported DXGI_FORMAT=%u for %ux%u capture.",
                   static_cast<unsigned>(desc.Format), desc.Width, desc.Height);
        srcTex->Release();
        return false;
    }

    ID3D11Device* d3dDev = nullptr;
    info.d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        srcTex->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC stagingDesc{};
    stagingDesc.Width              = desc.Width;
    stagingDesc.Height             = desc.Height;
    stagingDesc.MipLevels          = 1U;
    stagingDesc.ArraySize          = 1U;
    stagingDesc.Format             = desc.Format;
    stagingDesc.SampleDesc.Count   = 1U;
    stagingDesc.SampleDesc.Quality = 0U;
    stagingDesc.Usage              = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags          = 0U;
    stagingDesc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags          = 0U;

    ID3D11Texture2D* stagingTex = nullptr;
    const HRESULT hrCreate = d3dDev->CreateTexture2D(&stagingDesc, nullptr, &stagingTex);
    d3dDev->Release();
    if (FAILED(hrCreate) || !stagingTex) {
        log::Error("PhotoModeCapture: CreateTexture2D(STAGING %ux%u fmt=%u) failed (hr=0x%08lX).",
                   desc.Width, desc.Height, static_cast<unsigned>(desc.Format),
                   static_cast<unsigned long>(hrCreate));
        srcTex->Release();
        return false;
    }

    // Unbind active OM RTVs if srcTex is currently bound so AMD DX11 never executes CopyResource
    // from an actively bound render target before Map(READ), then restore OM immediately after.
    ID3D11RenderTargetView* savedRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* savedDsv = nullptr;
    info.d3dCtx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtvs, &savedDsv);
    bool srcWasBoundAsRtv = false;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (!savedRtvs[i]) continue;
        ID3D11Resource* rtvRes = nullptr;
        savedRtvs[i]->GetResource(&rtvRes);
        if (rtvRes == static_cast<ID3D11Resource*>(srcTex)) {
            srcWasBoundAsRtv = true;
        }
        if (rtvRes) rtvRes->Release();
        if (srcWasBoundAsRtv) break;
    }
    if (srcWasBoundAsRtv) {
        info.d3dCtx->OMSetRenderTargets(0, nullptr, nullptr);
    }

    if (desc.MipLevels == 1U && desc.ArraySize == 1U) {
        info.d3dCtx->CopyResource(stagingTex, srcTex);
    } else {
        info.d3dCtx->CopySubresourceRegion(stagingTex, 0U, 0U, 0U, 0U, srcTex, 0U, nullptr);
    }
    if (srcWasBoundAsRtv) {
        info.d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtvs, savedDsv);
    }
    if (savedDsv) savedDsv->Release();
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (savedRtvs[i]) {
            savedRtvs[i]->Release();
            savedRtvs[i] = nullptr;
        }
    }
    srcTex->Release();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hrMap = info.d3dCtx->Map(stagingTex, 0U, D3D11_MAP_READ, 0U, &mapped);
    if (FAILED(hrMap) || !mapped.pData) {
        log::Error("PhotoModeCapture: Map(STAGING) failed (hr=0x%08lX).", static_cast<unsigned long>(hrMap));
        stagingTex->Release();
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(desc.Width) * static_cast<size_t>(bpp);
    if (static_cast<size_t>(mapped.RowPitch) < rowBytes) {
        log::Error("PhotoModeCapture: mapped RowPitch (%u) < rowBytes (%zu).",
                   mapped.RowPitch, rowBytes);
        info.d3dCtx->Unmap(stagingTex, 0U);
        stagingTex->Release();
        return false;
    }
    const size_t totalBytes = rowBytes * static_cast<size_t>(desc.Height);

    bool ok = false;
    try {
        EncodeJob job{};
        job.rawPixels.resize(totalBytes);
        job.width      = desc.Width;
        job.height     = desc.Height;
        job.format     = desc.Format;
        job.cropAspect = req.cropAspect;
        GetLocalTime(&job.captureTime);
        job.onComplete = req.onComplete;

        const auto* srcBytes = static_cast<const uint8_t*>(mapped.pData);
        uint8_t* dstBytes    = job.rawPixels.data();
        for (uint32_t y = 0; y < desc.Height; ++y) {
            std::memcpy(
                dstBytes + static_cast<size_t>(y) * rowBytes,
                srcBytes + static_cast<size_t>(y) * static_cast<size_t>(mapped.RowPitch),
                rowBytes);
        }

        info.d3dCtx->Unmap(stagingTex, 0U);
        stagingTex->Release();
        stagingTex = nullptr;

        AcquireSRWLockExclusive(&g_queueLock);
        if (g_shuttingDown.load(std::memory_order_acquire) ||
            g_workerStop.load(std::memory_order_acquire) ||
            !g_workerWakeEvent) {
            ReleaseSRWLockExclusive(&g_queueLock);
            return false;
        }
        g_encodeQueue->push_back(std::move(job));
        g_pendingEncodeCount.fetch_add(1U, std::memory_order_release);
        HANDLE wakeEvent = g_workerWakeEvent;
        if (wakeEvent) {
            SetEvent(wakeEvent);
        }
        ReleaseSRWLockExclusive(&g_queueLock);
        ok = true;
    } catch (...) {
        if (stagingTex) {
            info.d3dCtx->Unmap(stagingTex, 0U);
            stagingTex->Release();
        }
        log::Error("PhotoModeCapture: out of host memory allocating %zu MB readback buffer.",
                   totalBytes / (1024U * 1024U));
        ok = false;
    }

    return ok;
}

float HalfToFloat(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000U) << 16U;
    uint32_t exp        = static_cast<uint32_t>((h >> 10U) & 0x1FU);
    uint32_t mant       = static_cast<uint32_t>(h & 0x03FFU);
    uint32_t bits       = 0U;

    if (exp == 0U) {
        if (mant == 0U) {
            bits = sign;
        } else {
            // Subnormal half-float
            exp = 127U - 14U;
            while ((mant & 0x0400U) == 0U) {
                mant <<= 1U;
                --exp;
            }
            mant &= 0x03FFU;
            bits = sign | (exp << 23U) | (mant << 13U);
        }
    } else if (exp == 31U) {
        bits = sign | 0x7F800000U | (mant << 13U);
    } else {
        bits = sign | ((exp + (127U - 15U)) << 23U) | (mant << 13U);
    }

    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint8_t LinearFloatToSrgb8(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) {
        return 0U;
    }
    if (v >= 1.0f) {
        return 255U;
    }
    const float srgb = (v <= 0.0031308f)
        ? (v * 12.92f)
        : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    const float scaled = std::clamp(srgb * 255.0f + 0.5f, 0.0f, 255.0f);
    return static_cast<uint8_t>(scaled);
}

void ComputeCenterCropRect(
    uint32_t srcW,
    uint32_t srcH,
    float cropAspect,
    uint32_t& outX,
    uint32_t& outY,
    uint32_t& outW,
    uint32_t& outH) noexcept {
    outX = 0U;
    outY = 0U;
    outW = srcW;
    outH = srcH;

    if (!std::isfinite(cropAspect) || cropAspect < 0.1f || cropAspect > 10.0f || srcW == 0U || srcH == 0U) {
        return;
    }

    const double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
    const double dstAspect = static_cast<double>(cropAspect);

    if (dstAspect < srcAspect - 1e-4) {
        const uint32_t cropW = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::llround(static_cast<double>(srcH) * dstAspect)),
            1U,
            srcW);
        outX = (srcW - cropW) / 2U;
        outW = cropW;
    } else if (dstAspect > srcAspect + 1e-4) {
        const uint32_t cropH = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::llround(static_cast<double>(srcW) / dstAspect)),
            1U,
            srcH);
        outY = (srcH - cropH) / 2U;
        outH = cropH;
    }
}

template <size_t SrcPixelBytes, typename ConvertFn>
bool ConvertRowsToBgr24(
    const EncodeJob& job,
    uint32_t cropX,
    uint32_t cropY,
    uint32_t cropW,
    uint32_t cropH,
    std::vector<uint8_t>& outBgr,
    ConvertFn&& convertPixel) {
    const size_t dstStride = static_cast<size_t>(cropW) * 3U;
    const size_t srcStride = static_cast<size_t>(job.width) * SrcPixelBytes;
    outBgr.resize(dstStride * static_cast<size_t>(cropH));

    const uint8_t* srcBase = job.rawPixels.data();
    uint8_t* dstBase       = outBgr.data();
    for (uint32_t y = 0; y < cropH; ++y) {
        const uint8_t* srcRow = srcBase + static_cast<size_t>(cropY + y) * srcStride +
                                static_cast<size_t>(cropX) * SrcPixelBytes;
        uint8_t* dstRow       = dstBase + static_cast<size_t>(y) * dstStride;
        for (uint32_t x = 0; x < cropW; ++x) {
            convertPixel(srcRow + static_cast<size_t>(x) * SrcPixelBytes, dstRow + static_cast<size_t>(x) * 3U);
        }
    }
    return true;
}

bool ConvertToOpaque24bppBgr(
    const EncodeJob& job,
    uint32_t cropX,
    uint32_t cropY,
    uint32_t cropW,
    uint32_t cropH,
    std::vector<uint8_t>& outBgr) {
    const uint32_t bpp = GetSupportedBytesPerPixel(job.format);
    if (bpp == 0U || cropW == 0U || cropH == 0U ||
        cropX + cropW > job.width || cropY + cropH > job.height) {
        return false;
    }

    switch (job.format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            // Frostbite tonemapper outputs gamma-encoded sRGB directly with FXAA luma in .a:
            // strip alpha and swizzle R<->B into opaque 24bpp BGR without extra gamma.
            return ConvertRowsToBgr24<4U>(job, cropX, cropY, cropW, cropH, outBgr, [](const uint8_t* s, uint8_t* d) {
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
            });

        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return ConvertRowsToBgr24<4U>(job, cropX, cropY, cropW, cropH, outBgr, [](const uint8_t* s, uint8_t* d) {
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
            });

        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return ConvertRowsToBgr24<4U>(job, cropX, cropY, cropW, cropH, outBgr, [](const uint8_t* s, uint8_t* d) {
                uint32_t p = 0U;
                std::memcpy(&p, s, sizeof(p));
                d[0] = static_cast<uint8_t>((((p >> 20U) & 0x3FFU) * 255U + 511U) / 1023U);
                d[1] = static_cast<uint8_t>((((p >> 10U) & 0x3FFU) * 255U + 511U) / 1023U);
                d[2] = static_cast<uint8_t>(((p & 0x3FFU) * 255U + 511U) / 1023U);
            });

        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return ConvertRowsToBgr24<8U>(job, cropX, cropY, cropW, cropH, outBgr, [](const uint8_t* s, uint8_t* d) {
                uint16_t h[4]{};
                std::memcpy(h, s, sizeof(h));
                d[0] = LinearFloatToSrgb8(HalfToFloat(h[2]));
                d[1] = LinearFloatToSrgb8(HalfToFloat(h[1]));
                d[2] = LinearFloatToSrgb8(HalfToFloat(h[0]));
            });

        default:
            return false;
    }
}

std::wstring ResolveScreenshotOutputDir() {
    std::wstring baseDir;
    PWSTR knownDocuments = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(kFolderIdDocuments, KF_FLAG_CREATE, nullptr, &knownDocuments)) &&
        knownDocuments != nullptr && knownDocuments[0] != L'\0') {
        baseDir.assign(knownDocuments);
    }
    if (knownDocuments) {
        CoTaskMemFree(knownDocuments);
    }

    if (baseDir.empty()) {
        wchar_t userProfile[MAX_PATH]{};
        const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", userProfile, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            baseDir.assign(userProfile, len);
            baseDir += L"\\Documents";
        } else {
            wchar_t curDir[MAX_PATH]{};
            const DWORD cLen = GetCurrentDirectoryW(MAX_PATH, curDir);
            if (cLen > 0 && cLen < MAX_PATH) {
                baseDir.assign(curDir, cLen);
            } else {
                baseDir = L".";
            }
        }
    }

    if (!baseDir.empty() && baseDir.back() != L'\\' && baseDir.back() != L'/') {
        baseDir.push_back(L'\\');
    }
    baseDir += L"Ghost Games\\Need for Speed(TM) Rivals\\Screenshots";

    SHCreateDirectoryExW(nullptr, baseDir.c_str(), nullptr);
    return baseDir;
}

std::wstring BuildUniquePngPath(uint32_t w, uint32_t h, const SYSTEMTIME& st) {
    const std::wstring dir = ResolveScreenshotOutputDir();

    wchar_t stem[128]{};
    std::swprintf(
        stem,
        std::size(stem),
        L"NFSR_%04u%02u%02u_%02u%02u%02u_%ux%u",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        w,
        h);

    std::wstring candidate = dir + L"\\" + stem + L".png";
    if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return candidate;
    }

    for (unsigned suffix = 1U; suffix <= 99U; ++suffix) {
        wchar_t suffixBuf[16]{};
        std::swprintf(suffixBuf, std::size(suffixBuf), L"_%02u.png", suffix);
        candidate = dir + L"\\" + stem + suffixBuf;
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }

    wchar_t tickBuf[32]{};
    std::swprintf(tickBuf, std::size(tickBuf), L"_%llu.png", static_cast<unsigned long long>(GetTickCount64()));
    return dir + L"\\" + stem + tickBuf;
}

bool WriteLosslessPngWic(
    const std::wstring& outPath,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& bgrData) noexcept {
    if (width == 0U || height == 0U || bgrData.empty()) {
        return false;
    }
    const uint64_t stride64 = static_cast<uint64_t>(width) * 3ULL;
    const uint64_t total64  = stride64 * static_cast<uint64_t>(height);
    if (stride64 > 0xFFFFFFFFULL || total64 > 0xFFFFFFFFULL || bgrData.size() < total64) {
        return false;
    }

    std::wstring tmpPath;
    try {
        tmpPath = outPath + L".tmp";
    } catch (...) {
        return false;
    }

    IWICImagingFactory* factory = nullptr;
    IWICStream* wicStream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;

    HRESULT hr = CoCreateInstance(
        kClsidWicImagingFactory1,
        nullptr,
        CLSCTX_INPROC_SERVER,
        __uuidof(IWICImagingFactory),
        reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        log::Error("PhotoModeCapture: CoCreateInstance(WICImagingFactory) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hr));
        return false;
    }

    hr = factory->CreateStream(&wicStream);
    if (SUCCEEDED(hr) && wicStream) {
        hr = wicStream->InitializeFromFilename(tmpPath.c_str(), GENERIC_WRITE);
    }
    if (SUCCEEDED(hr) && wicStream) {
        hr = factory->CreateEncoder(kGuidContainerFormatPng, nullptr, &encoder);
    }
    if (SUCCEEDED(hr) && encoder) {
        hr = encoder->Initialize(wicStream, WICBitmapEncoderNoCache);
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->CreateNewFrame(&frame, nullptr);
    }
    if (SUCCEEDED(hr) && frame) {
        hr = frame->Initialize(nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = frame->SetSize(width, height);
    }
    if (SUCCEEDED(hr)) {
        WICPixelFormatGUID pixelFmt = kGuidWicPixelFormat24bppBGR;
        hr = frame->SetPixelFormat(&pixelFmt);
        if (SUCCEEDED(hr) && !IsEqualGUID(pixelFmt, kGuidWicPixelFormat24bppBGR)) {
            hr = E_FAIL;
        }
    }
    if (SUCCEEDED(hr)) {
        hr = frame->WritePixels(
            height,
            static_cast<UINT>(stride64),
            static_cast<UINT>(total64),
            bgrData.data());
    }
    if (SUCCEEDED(hr)) {
        hr = frame->Commit();
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Commit();
    }

    ru::mem::SafeRelease(frame);
    ru::mem::SafeRelease(encoder);
    ru::mem::SafeRelease(wicStream);
    ru::mem::SafeRelease(factory);
    bgrData.clear();
    bgrData.shrink_to_fit();

    if (FAILED(hr)) {
        log::Error("PhotoModeCapture: WIC PNG encode failed (hr=0x%08lX) for %ux%u.",
                   static_cast<unsigned long>(hr), width, height);
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        log::Error("PhotoModeCapture: atomic MoveFileExW failed (err=%lu).", GetLastError());
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    return true;
}

void ProcessEncodeJob(EncodeJob& job) noexcept {
    bool ok = false;
    std::wstring outPath;
    uint32_t outW = 0U;
    uint32_t outH = 0U;

    try {
        uint32_t cropX = 0U;
        uint32_t cropY = 0U;
        ComputeCenterCropRect(job.width, job.height, job.cropAspect, cropX, cropY, outW, outH);

        std::vector<uint8_t> bgrData;
        if (ConvertToOpaque24bppBgr(job, cropX, cropY, outW, outH, bgrData)) {
            // Free raw staging copy immediately before WIC deflate allocation.
            job.rawPixels.clear();
            job.rawPixels.shrink_to_fit();

            outPath = BuildUniquePngPath(outW, outH, job.captureTime);
            ok = WriteLosslessPngWic(outPath, outW, outH, bgrData);
            if (ok && !g_shuttingDown.load(std::memory_order_acquire)) {
                const std::string utf8Path = ru::mem::WideToUtf8(outPath);
                log::Info("PhotoModeCapture: saved PNG (%ux%u) -> %s",
                          outW, outH, utf8Path.empty() ? "<path>" : utf8Path.c_str());
            }
        } else if (!g_shuttingDown.load(std::memory_order_acquire)) {
            log::Error("PhotoModeCapture: pixel format conversion failed (fmt=%u, %ux%u).",
                       static_cast<unsigned>(job.format), job.width, job.height);
        }
    } catch (...) {
        if (!g_shuttingDown.load(std::memory_order_acquire)) {
            log::Error("PhotoModeCapture: unexpected exception while encoding PNG.");
        }
        ok = false;
    }

    if (job.onComplete && !g_shuttingDown.load(std::memory_order_acquire)) {
        job.onComplete(ok, ok ? outPath.c_str() : L"", ok ? outW : 0U, ok ? outH : 0U);
    }
}

DWORD WINAPI CaptureWorkerThreadProc(LPVOID /*param*/) {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInited = SUCCEEDED(hrCom);

    for (;;) {
        EncodeJob job{};
        bool haveJob = false;

        AcquireSRWLockExclusive(&g_queueLock);
        if (g_shuttingDown.load(std::memory_order_acquire)) {
            ReleaseSRWLockExclusive(&g_queueLock);
            break;
        }
        if (!g_encodeQueue->empty()) {
            job = std::move(g_encodeQueue->front());
            g_encodeQueue->pop_front();
            haveJob = true;
        }
        ReleaseSRWLockExclusive(&g_queueLock);

        if (haveJob) {
            ProcessEncodeJob(job);
            g_pendingEncodeCount.fetch_sub(1U, std::memory_order_release);
            continue;
        }

        if (g_workerStop.load(std::memory_order_acquire) ||
            g_shuttingDown.load(std::memory_order_acquire)) {
            break;
        }

        HANDLE wakeEvent = nullptr;
        AcquireSRWLockExclusive(&g_queueLock);
        if (g_workerStop.load(std::memory_order_acquire) ||
            g_shuttingDown.load(std::memory_order_acquire)) {
            ReleaseSRWLockExclusive(&g_queueLock);
            break;
        }
        wakeEvent = g_workerWakeEvent;
        ReleaseSRWLockExclusive(&g_queueLock);

        if (wakeEvent) {
            WaitForSingleObject(wakeEvent, 250U);
        } else {
            Sleep(10U);
        }
    }

    if (comInited) {
        CoUninitialize();
    }
    return 0;
}

void OnPreResampleCapture(
    uintptr_t viewAddr,
    uintptr_t worldRendererAddr,
    uintptr_t renderCtxAddr,
    uint32_t  ldrIdx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    // Fast path: zero lock/D3D overhead when no shutter capture is in flight.
    if (g_phaseAtomic.load(std::memory_order_acquire) == static_cast<uint32_t>(CapturePhase::Idle)) {
        return;
    }

    DrawViewFrameInfo info{};
    if (!ReadDrawViewContextSeh(viewAddr, worldRendererAddr, renderCtxAddr, ldrIdx, info)) {
        return;
    }

    bool shouldCaptureNow = false;
    bool shouldRestoreScale = false;
    float scaleToApply = 0.0f;
    CaptureRequest captureReq{};

    AcquireSRWLockExclusive(&g_stateLock);

    switch (g_phase) {
        case CapturePhase::Idle:
            break;

        case CapturePhase::Armed: {
            captureReq = g_activeReq;
            uint32_t vpW = info.wInt;
            uint32_t vpH = info.hInt;
            QueryOutputViewportDimensions(info, vpW, vpH);

            uint32_t targetW = info.wInt;
            uint32_t targetH = info.hInt;
            const float safeScale = SelectSafeTemporaryScale(info, g_activeReq.targetScale, vpW, vpH, targetW, targetH);

            if (safeScale > 0.0f && (targetW != info.wInt || targetH != info.hInt)) {
                scaleToApply = safeScale;
                g_targetW = targetW;
                g_targetH = targetH;
                g_scaleBumpApplied = true;
                g_phaseFramesElapsed = 0U;
                g_phase = CapturePhase::WaitingScaleBump;
                g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
                ru::state::SetPhotoModeCaptureBusy(true);
            } else if (ru::display::IsMultiFrameTaaActive()) {
                g_targetW = info.wInt;
                g_targetH = info.hInt;
                g_warmupStartFrameCount = info.frameCount;
                g_t2xMinAdvanceFrames = (std::clamp)(ru::display::GetTemporalPeriod(), 4U, 16U);
                g_phaseFramesElapsed = 0U;
                g_phase = CapturePhase::WaitingT2xConverge;
                g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
                ru::state::SetPhotoModeCaptureBusy(true);
            } else if (info.aaMode == 5) {
                // No resize + SMAA T2x: wait 2 frames so both RGSS halves share snapshot state
                // (Frame K+1 renders phase A with frozen camera, hidden HUD, and 6-ring captureBoost DoF;
                // Frame K+2 blends phase B 50/50 with Frame K+1 without pulling pre-freeze Frame K).
                g_targetW = info.wInt;
                g_targetH = info.hInt;
                g_warmupStartFrameCount = info.frameCount;
                g_t2xMinAdvanceFrames = 2U;
                g_phaseFramesElapsed = 0U;
                g_phase = CapturePhase::WaitingT2xConverge;
                g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
                ru::state::SetPhotoModeCaptureBusy(true);
            } else {
                // No resize + non-temporal AA: wait 1 full settled frame so Dx11Render sees
                // frozen camera, hidden HUD, shutter SFX, and DiaphragmDof 6-ring captureBoost.
                g_targetW = info.wInt;
                g_targetH = info.hInt;
                g_phaseFramesElapsed = 0U;
                g_phase = CapturePhase::WaitingSettle;
                g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::WaitingSettle), std::memory_order_release);
                ru::state::SetPhotoModeCaptureBusy(true);
            }
            break;
        }

        case CapturePhase::WaitingSettle: {
            captureReq = g_activeReq;
            shouldCaptureNow = true;
            shouldRestoreScale = g_scaleBumpApplied;
            g_scaleBumpApplied = false;
            g_phase = CapturePhase::Idle;
            g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
            ru::state::SetPhotoModeCaptureBusy(false);
            break;
        }

        case CapturePhase::WaitingScaleBump: {
            ++g_phaseFramesElapsed;
            const int dw = static_cast<int>(info.wInt) - static_cast<int>(g_targetW);
            const int dh = static_cast<int>(info.hInt) - static_cast<int>(g_targetH);
            const bool reachedTarget = (std::abs(dw) <= 4 && std::abs(dh) <= 4);
            const bool timedOut = (g_phaseFramesElapsed >= kMaxScaleBumpWaitFrames);

            if (reachedTarget || timedOut) {
                if (timedOut && !reachedTarget) {
                    log::Warn("PhotoModeCapture: scale bump wait timed out at %ux%u (expected %ux%u); capturing anyway.",
                              info.wInt, info.hInt, g_targetW, g_targetH);
                }
                if (ru::display::IsMultiFrameTaaActive()) {
                    g_targetW = info.wInt;
                    g_targetH = info.hInt;
                    g_warmupStartFrameCount = info.frameCount;
                    g_t2xMinAdvanceFrames = (std::clamp)(ru::display::GetTemporalPeriod(), 4U, 16U);
                    g_phaseFramesElapsed = 0U;
                    g_phase = CapturePhase::WaitingT2xConverge;
                    g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
                } else if (info.aaMode == 5) {
                    // Frame K at bumped scale has isCameraCut=1 in SmaaT2xFix -> wait for Frame K+1 (full 0.50/0.50 RGSS merge).
                    g_targetW = info.wInt;
                    g_targetH = info.hInt;
                    g_warmupStartFrameCount = info.frameCount;
                    g_t2xMinAdvanceFrames = 1U;
                    g_phaseFramesElapsed = 0U;
                    g_phase = CapturePhase::WaitingT2xConverge;
                    g_phaseAtomic.store(static_cast<uint32_t>(g_phase), std::memory_order_release);
                } else {
                    // Bumped scale + non-temporal AA: capture Frame K immediately, then restore scale.
                    captureReq = g_activeReq;
                    shouldCaptureNow = true;
                    shouldRestoreScale = g_scaleBumpApplied;
                    g_scaleBumpApplied = false;
                    g_phase = CapturePhase::Idle;
                    g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
                    ru::state::SetPhotoModeCaptureBusy(false);
                }
            }
            break;
        }

        case CapturePhase::WaitingT2xConverge: {
            ++g_phaseFramesElapsed;
            const bool multiFrameTaa = ru::display::IsMultiFrameTaaActive();
            if (!multiFrameTaa && info.aaMode != 5) {
                captureReq = g_activeReq;
                shouldCaptureNow = true;
                shouldRestoreScale = g_scaleBumpApplied;
                g_scaleBumpApplied = false;
                g_phase = CapturePhase::Idle;
                g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
                ru::state::SetPhotoModeCaptureBusy(false);
                break;
            }

            if (info.wInt != g_targetW || info.hInt != g_targetH) {
                g_targetW = info.wInt;
                g_targetH = info.hInt;
                g_warmupStartFrameCount = info.frameCount;
                g_t2xMinAdvanceFrames = multiFrameTaa
                    ? (std::clamp)(ru::display::GetTemporalPeriod(), 4U, 16U)
                    : 1U;
            }

            const uint32_t framesAdvanced = static_cast<uint32_t>(info.frameCount - g_warmupStartFrameCount);
            const bool advancedFrame =
                (framesAdvanced >= g_t2xMinAdvanceFrames) &&
                (g_phaseFramesElapsed >= g_t2xMinAdvanceFrames);

            if (multiFrameTaa) {
                const bool taaConverged =
                    advancedFrame &&
                    ru::display::IsTemporalAaConverged(g_t2xMinAdvanceFrames);
                const bool fallbackReady = (g_phaseFramesElapsed >= kMaxTemporalConvergeFrames);
                if (taaConverged || fallbackReady) {
                    if (!taaConverged) {
                        log::Debug("PhotoModeCapture: temporal AA convergence fallback after %u frames (period=%u).",
                                   g_phaseFramesElapsed, g_t2xMinAdvanceFrames);
                    }
                    captureReq = g_activeReq;
                    shouldCaptureNow = true;
                    shouldRestoreScale = g_scaleBumpApplied;
                    g_scaleBumpApplied = false;
                    g_phase = CapturePhase::Idle;
                    g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
                    ru::state::SetPhotoModeCaptureBusy(false);
                }
                break;
            }

            const ru::display::SmaaT2xViewStatus t2x = ru::display::GetSmaaT2xLastViewStatus(0U);
            const bool t2xConverged =
                advancedFrame &&
                t2x.active &&
                t2x.width == info.wInt &&
                t2x.height == info.hInt &&
                t2x.frameCount == info.frameCount &&
                !t2x.wasCameraCut;
            const bool fallbackReady =
                (g_phaseFramesElapsed >= kMaxT2xConvergeFrames) ||
                (!t2x.active && g_phaseFramesElapsed >= 2U);

            if (t2xConverged || fallbackReady) {
                if (!t2xConverged) {
                    log::Debug("PhotoModeCapture: T2x convergence fallback after %u frames (active=%d, cut=%d, fc=%u/%u).",
                               g_phaseFramesElapsed,
                               t2x.active ? 1 : 0,
                               t2x.wasCameraCut ? 1 : 0,
                               t2x.frameCount,
                               info.frameCount);
                }
                captureReq = g_activeReq;
                shouldCaptureNow = true;
                shouldRestoreScale = g_scaleBumpApplied;
                g_scaleBumpApplied = false;
                g_phase = CapturePhase::Idle;
                g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
                ru::state::SetPhotoModeCaptureBusy(false);
            }
            break;
        }
    }

    ReleaseSRWLockExclusive(&g_stateLock);

    if (scaleToApply > 0.0f) {
        AcquireSRWLockExclusive(&g_scaleOverrideLock);
        AcquireSRWLockShared(&g_stateLock);
        const bool stillBumped = !g_shuttingDown.load(std::memory_order_acquire) && g_scaleBumpApplied;
        ReleaseSRWLockShared(&g_stateLock);
        if (stillBumped) {
            ru::frostbite::SetTemporaryResolutionScaleOverride(scaleToApply);
        }
        ReleaseSRWLockExclusive(&g_scaleOverrideLock);
    }

    if (shouldCaptureNow) {
        const bool enqueued = EnqueueReadbackJobOnRenderThread(info, captureReq);
        if (shouldRestoreScale) {
            AcquireSRWLockExclusive(&g_scaleOverrideLock);
            ru::frostbite::SetTemporaryResolutionScaleOverride(0.0f);
            ReleaseSRWLockExclusive(&g_scaleOverrideLock);
        }
        if (!enqueued && captureReq.onComplete) {
            captureReq.onComplete(false, L"", 0U, 0U);
        }
    }
}

void ShutdownPhotoModeCapture() noexcept {
    g_shuttingDown.store(true, std::memory_order_release);
    ru::display::RegisterPreResampleCaptureCallback(nullptr);
    ru::hooks::DrainActiveCalls(g_activeHookCalls, 200);
    g_workerStop.store(true, std::memory_order_release);

    HANDLE workerThread = nullptr;
    AcquireSRWLockExclusive(&g_queueLock);
    workerThread = g_workerThread;
    g_workerThread = nullptr;
    HANDLE wakeEvent = g_workerWakeEvent;
    if (wakeEvent) {
        SetEvent(wakeEvent);
    }
    ReleaseSRWLockExclusive(&g_queueLock);

    if (workerThread == nullptr) {
        return;
    }

    if (GetThreadId(workerThread) == GetCurrentThreadId()) {
        AcquireSRWLockExclusive(&g_queueLock);
        g_workerThread = workerThread;
        ReleaseSRWLockExclusive(&g_queueLock);
        log::Warn("PhotoModeCapture: shutdown called on worker thread; skipping self-wait.");
        return;
    }

    const DWORD waitResult = WaitForSingleObject(workerThread, 2000U);
    if (waitResult == WAIT_OBJECT_0) {
        CloseHandle(workerThread);
        HANDLE eventToClose = nullptr;
        AcquireSRWLockExclusive(&g_queueLock);
        eventToClose = g_workerWakeEvent;
        g_workerWakeEvent = nullptr;
        g_encodeQueue->clear();
        g_pendingEncodeCount.store(0U, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_queueLock);
        if (eventToClose) {
            CloseHandle(eventToClose);
        }
    } else {
        AcquireSRWLockExclusive(&g_queueLock);
        g_workerThread = workerThread;
        ReleaseSRWLockExclusive(&g_queueLock);
        log::Warn("PhotoModeCapture: worker thread did not exit within 2000 ms (wait=0x%lX); retaining handles.",
                  static_cast<unsigned long>(waitResult));
    }
}

} // namespace

void InstallPhotoModeCapture() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    g_shuttingDown.store(false, std::memory_order_release);

    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_workerStop.store(false, std::memory_order_release);
    HANDLE wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wakeEvent) {
        log::Error("PhotoModeCapture: CreateEventW failed (err=%lu).", GetLastError());
        g_installed.store(false, std::memory_order_release);
        return;
    }
    AcquireSRWLockExclusive(&g_queueLock);
    g_workerWakeEvent = wakeEvent;
    ReleaseSRWLockExclusive(&g_queueLock);

    g_workerThread = CreateThread(nullptr, 0, &CaptureWorkerThreadProc, nullptr, 0, nullptr);
    if (!g_workerThread) {
        log::Error("PhotoModeCapture: CreateThread failed (err=%lu).", GetLastError());
        AcquireSRWLockExclusive(&g_queueLock);
        g_workerWakeEvent = nullptr;
        ReleaseSRWLockExclusive(&g_queueLock);
        CloseHandle(wakeEvent);
        g_installed.store(false, std::memory_order_release);
        return;
    }

    ru::display::RegisterPreResampleCaptureCallback(&OnPreResampleCapture);
    ru::events::RegisterOnCleanExit(&ShutdownPhotoModeCapture);

    log::Debug("PhotoModeCapture: registered Stage 28.5 pre-resample callback + WIC lossless PNG worker.");
}

bool RequestCapture(const CaptureRequest& req) noexcept {
    if (!g_installed.load(std::memory_order_acquire) ||
        g_shuttingDown.load(std::memory_order_acquire)) {
        return false;
    }

    if (g_pendingEncodeCount.load(std::memory_order_acquire) >= kMaxQueuedEncodeJobs) {
        log::Warn("PhotoModeCapture: encode queue full (%zu pending); ignoring shutter request.",
                  kMaxQueuedEncodeJobs);
        return false;
    }

    AcquireSRWLockExclusive(&g_stateLock);
    if (g_phase != CapturePhase::Idle) {
        ReleaseSRWLockExclusive(&g_stateLock);
        return false;
    }

    g_activeReq = req;
    g_targetW = 0U;
    g_targetH = 0U;
    g_phaseFramesElapsed = 0U;
    g_warmupStartFrameCount = 0U;
    g_t2xMinAdvanceFrames = 1U;
    g_scaleBumpApplied = false;
    g_phase = CapturePhase::Armed;
    g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Armed), std::memory_order_release);
    ru::state::SetPhotoModeCaptureBusy(true);
    ru::state::NotifyPausedSceneDirty();
    ReleaseSRWLockExclusive(&g_stateLock);
    return true;
}

bool IsCaptureBusy() noexcept {
    return g_phaseAtomic.load(std::memory_order_acquire) != static_cast<uint32_t>(CapturePhase::Idle);
}

void CancelCapture() noexcept {
    bool restoreScale = false;
    AcquireSRWLockExclusive(&g_stateLock);
    if (g_phase != CapturePhase::Idle) {
        restoreScale = g_scaleBumpApplied;
        g_scaleBumpApplied = false;
        g_targetW = 0U;
        g_targetH = 0U;
        g_phaseFramesElapsed = 0U;
        g_warmupStartFrameCount = 0U;
        g_t2xMinAdvanceFrames = 1U;
        g_phase = CapturePhase::Idle;
        g_phaseAtomic.store(static_cast<uint32_t>(CapturePhase::Idle), std::memory_order_release);
        ru::state::SetPhotoModeCaptureBusy(false);
        ru::state::NotifyPausedSceneDirty();
        g_activeReq = CaptureRequest{};
    }
    ReleaseSRWLockExclusive(&g_stateLock);

    if (restoreScale) {
        AcquireSRWLockExclusive(&g_scaleOverrideLock);
        ru::frostbite::SetTemporaryResolutionScaleOverride(0.0f);
        ReleaseSRWLockExclusive(&g_scaleOverrideLock);
    }
}

} // namespace ru::photomode
