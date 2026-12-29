// SPDX-License-Identifier: MIT
#include "display/TemporalAa.h"

#include "display/D3d11Helpers.h"
#include "display/DiaphragmDof.h"
#include "display/JitterController.h"
#include "display/MotionBlur.h"
#include "display/MotionVectors.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/RendererLayout.h"
#include "frostbite/Singletons.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11_1.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

using ru::mem::SafeRelease;

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

constexpr uintptr_t kAddrDrawRootView    = ru::frostbite::render::kAddrDrawRootViewBegin;
constexpr uintptr_t kAddrDrawRootViewEnd = ru::frostbite::render::kAddrDrawRootViewEnd;
constexpr uint8_t   kSigDrawRootView[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24,
};

constexpr uintptr_t kAddrDrawFinalPost    = ru::frostbite::render::kAddrDrawFinalPostBegin;
constexpr uintptr_t kAddrDrawFinalPostEnd = ru::frostbite::render::kAddrDrawFinalPostEnd;
constexpr uint8_t   kSigDrawFinalPost[16] = {
    0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D,
};

constexpr uintptr_t kAddrWorldOverlayMid = 0x1406E20EEULL;
constexpr uint8_t   kSigWorldOverlayMid[12] = {
    0x49, 0x83, 0xBC, 0x24, 0x80, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x84, 0x96,
};

constexpr size_t kOffViewHdr0Rts               = 0x0000ULL;
constexpr size_t kOffViewHdr0Tex               = ru::frostbite::render::kOffViewHdr0Tex;
constexpr size_t kOffViewIndex                 = ru::frostbite::render::kOffViewIndex;
constexpr size_t kOffViewWorldViewMode         = ru::frostbite::render::kOffViewWorldViewMode;
constexpr size_t kOffViewCurrRenderView        = ru::frostbite::render::kOffViewCurrRenderView;
constexpr size_t kOffViewIsCameraCut           = ru::frostbite::render::kOffViewIsCameraCut;
constexpr size_t kOffViewMotionBlurEnabled     = 0x3279FULL;
constexpr size_t kOffViewSpriteDofEnabled      = 0x327A0ULL;
constexpr size_t kOffViewFinalPostEnable       = 0x327A8ULL;
constexpr size_t kOffViewInternalWidth         = ru::frostbite::render::kOffViewInternalWidth;
constexpr size_t kOffViewInternalHeight        = ru::frostbite::render::kOffViewInternalHeight;
constexpr size_t kOffViewOutputRenderTarget    = ru::frostbite::render::kOffViewOutputRenderTarget;
constexpr size_t kOffViewOutputViewport        = ru::frostbite::render::kOffViewOutputViewport;

constexpr size_t kOffRenderViewViewportOffset  = ru::frostbite::render::kOffRenderViewViewportOff;
constexpr size_t kOffRenderViewNearPlane       = ru::frostbite::render::kOffRenderViewNearPlane;
constexpr size_t kOffRenderViewFarPlane        = 0x0070ULL;
constexpr size_t kOffRenderViewProjMatrix      = ru::frostbite::render::kOffRenderViewProjMatrix;

constexpr size_t kOffFinalPostSrcHdrTex        = 0x0030ULL;
constexpr size_t kOffFinalPostLinearDepthTex   = 0x0058ULL;
constexpr size_t kOffFinalPostViewport         = 0x0090ULL;
constexpr size_t kOffFinalPostDstLdrRt         = 0x00A0ULL;
constexpr size_t kOffFinalPostDstLdrTex        = 0x00A8ULL;

constexpr size_t kOffDx11CtxD3dContext         = ru::frostbite::render::kOffDx11CtxD3dContext;

constexpr size_t kOffDx11RefCount              = 0x0008ULL;
constexpr size_t kDx11TextureCopyBytes         = 0x00C0ULL;
constexpr size_t kDx11TextureProxyBytes        = 0x0100ULL;
constexpr size_t kOffDx11TextureWidth          = 0x0030ULL;
constexpr size_t kOffDx11TextureHeight         = 0x0034ULL;
constexpr size_t kOffDx11TextureFormat         = 0x0048ULL;
constexpr size_t kOffDx11TextureD3dRes         = ru::frostbite::render::kOffDx11TextureD3dRes;
constexpr size_t kOffDx11TextureSrvLinear      = ru::frostbite::render::kOffDx11TextureSrvLinear;
constexpr size_t kOffDx11TextureSrv            = ru::frostbite::render::kOffDx11TextureSrv;

constexpr size_t    kDx11RenderTargetBytes     = 0x0128ULL;
constexpr size_t    kDx11RenderTargetSetBytes  = 0x0180ULL;
constexpr size_t    kDx11RtSetInnerOffset      = 0x0010ULL;
constexpr uintptr_t kVtblDx11RenderTarget      = ru::frostbite::render::kVtblDx11RenderTarget;
constexpr uintptr_t kVtblDxRenderTargetSet     = ru::frostbite::render::kVtblDxRenderTargetSet;
constexpr size_t    kOffDx11RtWidth            = 0x0014ULL;
constexpr size_t    kOffDx11RtHeight           = 0x0018ULL;
constexpr size_t    kOffDx11RtRtvCount         = 0x0020ULL;
constexpr size_t    kOffDx11RtRtv0             = ru::frostbite::render::kOffDx11RtRtv0;
constexpr size_t    kOffDx11RtDsv              = ru::frostbite::render::kOffDx11RtDsv;
constexpr size_t    kOffDx11RtSetColorTex0     = 0x0138ULL;
constexpr size_t    kOffDx11RtSetDepthTex      = 0x0178ULL;

constexpr size_t kOffDispatchListRts           = 0x0020ULL;
constexpr size_t kOffDispatchListIsDeferred    = 0x0090ULL;
constexpr size_t kOffDispatchListStateRts      = 0x0098ULL;
constexpr size_t kOffDispatchListShaderState   = 0x00C8ULL;
constexpr size_t kOffDispatchListChunkCount    = 0x0128ULL;
constexpr size_t kOffDispatchListChunksPtr     = 0x0130ULL;
constexpr size_t kDispatchChunkStride          = 0x0080ULL;
constexpr size_t kOffDispatchChunkBlockCount   = 0x0010ULL;
constexpr size_t kOffShaderStateViewportPtr    = 0x0048ULL;
constexpr size_t kOffDrawViewOutFgTransparent  = 0x00F0ULL;
constexpr size_t kDxShaderSystemExecuteSlot    = 14u; // DxShaderSystem::executeDispatchList (+0x70)

constexpr uint32_t kFbTextureFormatArgb8888    = 0x0Bu;
constexpr uint32_t kFbTextureFormatAbgr16f     = 0x0Fu;
constexpr uint32_t kFbTextureFormatR11G11B10F  = 0x24u;

constexpr uint32_t kMaxViews                   = static_cast<uint32_t>(ru::frostbite::render::kMaxViews);

// ============================================================================
// Embedded HLSL Shaders
// ============================================================================

constexpr char kHlslCopyPs[] = R"HLSL(
Texture2D<float4> g_srcTex : register(t0);
SamplerState g_linearClamp : register(s0);

struct CopyPsIn
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float4 PS_Copy(CopyPsIn input) : SV_Target0
{
    return g_srcTex.SampleLevel(g_linearClamp, input.uv, 0.0f);
}
)HLSL";

// ============================================================================
// State & D3D11 Resources (Zero TLS, Zero Dynamic Global Destructors)
// ============================================================================

struct alignas(16) TextureProxyBuffer {
    uint8_t data[kDx11TextureProxyBytes]{};
};

struct alignas(16) RenderTargetProxyBuffer {
    uint8_t data[kDx11RenderTargetSetBytes]{};
};

inline void ResolveRenderTargetLayoutUnchecked(
    uintptr_t rtObj,
    size_t&   outInnerOff,
    size_t&   outCopyBytes) noexcept {
    const uintptr_t vtbl0 = *reinterpret_cast<const uintptr_t*>(rtObj);
    if (vtbl0 == kVtblDxRenderTargetSet) {
        outInnerOff  = kDx11RtSetInnerOffset;
        outCopyBytes = kDx11RenderTargetSetBytes;
        return;
    }
    if (vtbl0 == kVtblDx11RenderTarget) {
        outInnerOff  = 0ULL;
        outCopyBytes = kDx11RenderTargetBytes;
        return;
    }
    const uintptr_t vtbl10 = *reinterpret_cast<const uintptr_t*>(rtObj + kDx11RtSetInnerOffset);
    if (vtbl10 == kVtblDx11RenderTarget) {
        outInnerOff  = kDx11RtSetInnerOffset;
        outCopyBytes = kDx11RenderTargetSetBytes;
        return;
    }
    outInnerOff  = 0ULL;
    outCopyBytes = kDx11RenderTargetBytes;
}

struct DisplayLdrTargets {
    ID3D11Device*             dev              = nullptr;
    uint32_t                  width            = 0u;
    uint32_t                  height           = 0u;
    ID3D11Texture2D*          tex              = nullptr;
    ID3D11RenderTargetView*   rtv              = nullptr;
    ID3D11ShaderResourceView* srv              = nullptr;

    ID3D11Texture2D*          depthTex         = nullptr;
    ID3D11DepthStencilView*   dsv              = nullptr;

    ID3D11ShaderResourceView* activeUpHdrSrv   = nullptr;
    ID3D11Texture2D*          activeUpHdrTex   = nullptr;
    bool                      valid            = false;
};

struct PostAaColorTarget {
    ID3D11Device*             dev    = nullptr;
    uint32_t                  width  = 0u;
    uint32_t                  height = 0u;
    DXGI_FORMAT               format = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D*          tex    = nullptr;
    ID3D11RenderTargetView*   rtv    = nullptr;
    ID3D11ShaderResourceView* srv    = nullptr;

    void Release() noexcept {
        SafeRelease(srv);
        SafeRelease(rtv);
        SafeRelease(tex);
        SafeRelease(dev);
        width  = 0u;
        height = 0u;
        format = DXGI_FORMAT_UNKNOWN;
    }
};

struct BlitResources {
    ID3D11Device*             dev              = nullptr;
    ID3D11VertexShader*       vs               = nullptr;
    ID3D11PixelShader*        psCopy           = nullptr;
    ID3D11SamplerState*       sampLinear       = nullptr;
    FullscreenPassStates      passStates{};
    bool                      compileFailed    = false;
};

struct ActiveRootViewContext {
    bool      active                 = false;
    uintptr_t viewAddr               = 0ULL;
    uint32_t  viewIndex              = 0u;
    uint32_t worldViewMode          = 0u;
    uint32_t internalWidth          = 0u;
    uint32_t internalHeight         = 0u;
    uint32_t displayWidth           = 0u;
    uint32_t displayHeight          = 0u;
    float    nearPlane              = 0.1f;
    float    farPlane               = 1000.0f;
    float    cameraFovAngleVertical = 1.04719755f;
    float    jitterUvX              = 0.0f;
    float    jitterUvY              = 0.0f;
    bool     hasViewJitter          = false;
    bool     isCameraCut            = false;
    bool     photoModeSsaa          = false;

    // WorldOverlay temporary RT patch state restored on drawRootView exit.
    uintptr_t patchedDispatchList = 0ULL;
    uintptr_t origDispatchRts20   = 0ULL;
    uintptr_t origDispatchRts98   = 0ULL;

    // Deferred Stage 24 (worldFgTransparent) state replayed after post-AA MB/DoF on FSR HDR.
    bool                    deferredFgValid        = false;
    uintptr_t               deferredFgDispatchList = 0ULL;
    uintptr_t               deferredFgOrigRts20    = 0ULL;
    uintptr_t               deferredFgOrigRts98    = 0ULL;
    ID3D11DepthStencilView* deferredFgOrigDsv      = nullptr;
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional 16-byte alignment on embedded proxy buffers
#endif
struct TemporalAaState {
    SRWLOCK                   lock{};
    DisplayLdrTargets         dispLdr{};
    PostAaColorTarget         postHdrA{};
    PostAaColorTarget         postHdrB{};
    PostAaColorTarget         hdrSrcCopy{};
    BlitResources             blit{};
    TextureProxyBuffer        upscaledHdrProxy{};
    TextureProxyBuffer        dispLdrTexProxy{};
    RenderTargetProxyBuffer   dispLdrRtProxy{};
    TextureProxyBuffer        fgHdrTexProxy{};
    RenderTargetProxyBuffer   fgHdrRtProxy{};
    ActiveRootViewContext     curRootView{};
    TemporalAaKind            lastTaaKind              = TemporalAaKind::Off;
    float                     lastRenderedJitterPxX    = 0.0f;
    float                     lastRenderedJitterPxY    = 0.0f;
    bool                      hasLastRenderedJitter    = false;
    uint32_t                  pausedStaticFrames       = 0u;
    uint64_t                  lastPausedRevision       = 0ULL;
    AntiAliasingMode          lastPausedAa             = AntiAliasingMode::None;
    float                     lastPausedSharpness      = -1.0f;
    uint32_t                  lastPausedIntW           = 0u;
    uint32_t                  lastPausedIntH           = 0u;
    uint32_t                  lastPausedDspW           = 0u;
    uint32_t                  lastPausedDspH           = 0u;
    bool                      bypassedForOpaqueLoading = false;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

ru::NoDestruct<TemporalAaState>  g_state{};
ru::NoDestruct<SafetyHookInline> g_drawRootViewHook{};
ru::NoDestruct<SafetyHookInline> g_drawFinalPostHook{};
ru::NoDestruct<SafetyHookMid>    g_worldOverlayMidHook{};

std::atomic<bool>                  g_installed{ false };
std::atomic<bool>                  g_shuttingDown{ false };
std::atomic<uint32_t>              g_activeCalls{ 0u };
std::atomic<bool>                  g_captureDebugSrvs{ false };
std::atomic<TemporalGpuPassHookFn> g_gpuPassHook{ nullptr };
std::atomic<const UpscalerDelegate*> g_upscalerDelegate{ nullptr };

std::atomic<bool>                  g_viewProducedDisplayResInFinalPost[kMaxViews]{};
std::atomic<uint32_t>              g_temporalFrameIndex{ 0u };
std::atomic<bool>                  g_pausedTemporalFrozen{ false };
std::atomic<uint32_t>              g_settledFrames{ 0u };
std::atomic<bool>                  g_hasSettledHistory{ false };
std::atomic<bool>                  g_hasLastRenderedJitterAtomic{ false };
std::atomic<bool>                  g_probedCapabilitiesInFinalPost{ false };
std::atomic<bool>                  g_deferStage24FgForView0{ false };

ru::seh::FaultSite g_sehFault{"TemporalAa::MemoryAccess"};

void ReleaseDisplayLdrLocked(DisplayLdrTargets& d) noexcept {
    SafeRelease(d.activeUpHdrTex);
    SafeRelease(d.activeUpHdrSrv);
    SafeRelease(d.dsv);
    SafeRelease(d.depthTex);
    SafeRelease(d.srv);
    SafeRelease(d.rtv);
    SafeRelease(d.tex);
    SafeRelease(d.dev);
    d.width  = 0u;
    d.height = 0u;
    d.valid  = false;
}

void ReleaseBlitLocked(BlitResources& r) noexcept {
    r.passStates.Release();
    SafeRelease(r.sampLinear);
    SafeRelease(r.psCopy);
    SafeRelease(r.vs);
    SafeRelease(r.dev);
    r.compileFailed = false;
}

bool EnsureDisplayLdrTargetsLocked(
    DisplayLdrTargets& d,
    ID3D11Device*      dev,
    uint32_t           width,
    uint32_t           height,
    bool               needDepthStencil) noexcept {
    if (dev == nullptr || width < 16u || height < 16u || width > 16384u || height > 16384u) {
        return false;
    }

    if (d.dev != dev || d.width != width || d.height != height ||
        d.tex == nullptr || d.rtv == nullptr || d.srv == nullptr) {
        ReleaseDisplayLdrLocked(d);
        dev->AddRef();
        d.dev    = dev;
        d.width  = width;
        d.height = height;

        if (!CreateTex2dRtSrv(dev, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, d.tex, d.rtv, d.srv)) {
            ReleaseDisplayLdrLocked(d);
            return false;
        }
    }

    if (needDepthStencil && d.dsv == nullptr) {
        D3D11_TEXTURE2D_DESC dtd{};
        dtd.Width            = width;
        dtd.Height           = height;
        dtd.MipLevels        = 1u;
        dtd.ArraySize        = 1u;
        dtd.Format           = DXGI_FORMAT_R24G8_TYPELESS;
        dtd.SampleDesc.Count = 1u;
        dtd.Usage            = D3D11_USAGE_DEFAULT;
        dtd.BindFlags        = D3D11_BIND_DEPTH_STENCIL;

        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format        = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;

        if (FAILED(dev->CreateTexture2D(&dtd, nullptr, &d.depthTex)) ||
            FAILED(dev->CreateDepthStencilView(d.depthTex, &dsvd, &d.dsv))) {
            SafeRelease(d.dsv);
            SafeRelease(d.depthTex);
            return false;
        }
    }

    return true;
}

bool EnsurePostAaColorTargetLocked(
    PostAaColorTarget& t,
    ID3D11Device*      dev,
    uint32_t           width,
    uint32_t           height,
    DXGI_FORMAT        format,
    bool               needRtv,
    bool               needSrv) noexcept {
    if (dev == nullptr || width < 16u || height < 16u || width > 16384u || height > 16384u) {
        return false;
    }

    const bool hasRtv = !needRtv || (t.rtv != nullptr);
    const bool hasSrv = !needSrv || (t.srv != nullptr);
    if (t.dev == dev && t.width == width && t.height == height &&
        t.format == format && t.tex != nullptr && hasRtv && hasSrv) {
        return true;
    }

    t.Release();
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = format;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = (needRtv ? D3D11_BIND_RENDER_TARGET : 0u) |
                          (needSrv ? D3D11_BIND_SHADER_RESOURCE : 0u);

    if (FAILED(dev->CreateTexture2D(&td, nullptr, &t.tex)) || t.tex == nullptr) {
        t.Release();
        return false;
    }
    if (needRtv && FAILED(dev->CreateRenderTargetView(t.tex, nullptr, &t.rtv))) {
        t.Release();
        return false;
    }
    if (needSrv && FAILED(dev->CreateShaderResourceView(t.tex, nullptr, &t.srv))) {
        t.Release();
        return false;
    }
    dev->AddRef();
    t.dev    = dev;
    t.width  = width;
    t.height = height;
    t.format = format;
    return true;
}

bool EnsurePostAaHdrTargetLocked(
    PostAaColorTarget& t,
    ID3D11Device*      dev,
    uint32_t           width,
    uint32_t           height) noexcept {
    if (EnsurePostAaColorTargetLocked(t, dev, width, height, DXGI_FORMAT_R11G11B10_FLOAT, true, true)) {
        return true;
    }
    return EnsurePostAaColorTargetLocked(t, dev, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, true, true);
}

bool RunPostAaDofAndMotionBlurHdr(
    ID3D11Device*              dev,
    ID3D11DeviceContext*       d3dCtx,
    ID3D11Resource*            srcHdrRes,
    ID3D11ShaderResourceView*  srcHdrSrv,
    uint32_t                   width,
    uint32_t                   height,
    ID3D11Resource*&           outRes,
    ID3D11ShaderResourceView*& outSrv,
    ID3D11RenderTargetView*&   outRtv,
    bool&                      outOwned) noexcept {
    outRes   = srcHdrRes;
    outSrv   = srcHdrSrv;
    outRtv   = nullptr;
    outOwned = false;

    const bool wantDof = PrepareDeferredDof(d3dCtx, width, height);
    const bool wantMb  = HasPendingDeferredMotionBlur(0u);
    if (!wantDof && !wantMb) {
        ResetDeferredDof(0u);
        ResetDeferredMotionBlur(0u);
        return false;
    }

    ID3D11Texture2D*          aTex = nullptr;
    ID3D11RenderTargetView*   aRtv = nullptr;
    ID3D11ShaderResourceView* aSrv = nullptr;
    ID3D11Texture2D*          bTex = nullptr;
    ID3D11RenderTargetView*   bRtv = nullptr;
    ID3D11ShaderResourceView* bSrv = nullptr;

    AcquireSRWLockExclusive(&g_state->lock);
    bool okTargets = EnsurePostAaHdrTargetLocked(g_state->postHdrA, dev, width, height);
    if (okTargets) {
        aTex = g_state->postHdrA.tex; aTex->AddRef();
        aRtv = g_state->postHdrA.rtv; aRtv->AddRef();
        aSrv = g_state->postHdrA.srv; aSrv->AddRef();
    }
    if (okTargets && wantDof && wantMb) {
        okTargets = EnsurePostAaHdrTargetLocked(g_state->postHdrB, dev, width, height);
        if (okTargets) {
            bTex = g_state->postHdrB.tex; bTex->AddRef();
            bRtv = g_state->postHdrB.rtv; bRtv->AddRef();
            bSrv = g_state->postHdrB.srv; bSrv->AddRef();
        }
    }
    ReleaseSRWLockExclusive(&g_state->lock);

    if (!okTargets) {
        ResetDeferredDof(0u);
        ResetDeferredMotionBlur(0u);
        SafeRelease(bSrv); SafeRelease(bRtv); SafeRelease(bTex);
        SafeRelease(aSrv); SafeRelease(aRtv); SafeRelease(aTex);
        return false;
    }

    ID3D11Resource*           curRes = srcHdrRes;
    ID3D11ShaderResourceView* curSrv = srcHdrSrv;
    ID3D11RenderTargetView*   curRtv = nullptr;
    bool ranMb = false;
    if (wantMb) {
        ranMb = ExecuteDeferredMotionBlur(d3dCtx, 0u, curSrv, aRtv, width, height, true);
        if (ranMb) {
            curRes = aTex;
            curSrv = aSrv;
            curRtv = aRtv;
        }
    }

    bool ranDof = false;
    if (wantDof) {
        ID3D11Texture2D*          dstTex = (ranMb && bTex != nullptr) ? bTex : aTex;
        ID3D11RenderTargetView*   dstRtv = (ranMb && bRtv != nullptr) ? bRtv : aRtv;
        ID3D11ShaderResourceView* dstSrv = (ranMb && bSrv != nullptr) ? bSrv : aSrv;
        if (!ranMb || dstRtv != aRtv) {
            ranDof = ExecuteDeferredDof(d3dCtx, curSrv, dstRtv);
            if (ranDof) {
                curRes = dstTex;
                curSrv = dstSrv;
                curRtv = dstRtv;
            }
        }
    }

    ResetDeferredDof(0u);
    ResetDeferredMotionBlur(0u);

    if (curRes != srcHdrRes && curSrv != srcHdrSrv && curRtv != nullptr) {
        curRes->AddRef();
        curSrv->AddRef();
        curRtv->AddRef();
        outRes   = curRes;
        outSrv   = curSrv;
        outRtv   = curRtv;
        outOwned = true;
    }

    SafeRelease(bSrv); SafeRelease(bRtv); SafeRelease(bTex);
    SafeRelease(aSrv); SafeRelease(aRtv); SafeRelease(aTex);
    return ranDof || ranMb;
}

bool EnsureBlitResourcesLocked(ID3D11Device* dev, BlitResources& r) noexcept {
    if (dev == nullptr) {
        return false;
    }
    if (r.dev == dev && r.vs != nullptr && r.psCopy != nullptr &&
        r.sampLinear != nullptr &&
        r.passStates.rs != nullptr && r.passStates.dss != nullptr && r.passStates.bs != nullptr) {
        return true;
    }
    if (r.dev == dev && r.compileFailed) {
        return false;
    }

    ReleaseBlitLocked(r);
    dev->AddRef();
    r.dev = dev;

    if (!CompileAndCreateVertexShader(
            dev, "TemporalAa", kHlslFullscreenTriangleUvVs, sizeof(kHlslFullscreenTriangleUvVs) - 1u,
            "FullscreenTriangleUv.hlsl", "VS_FullscreenTriangleUv", r.vs) ||
        !CompileAndCreatePixelShader(
            dev, "TemporalAa", kHlslCopyPs, sizeof(kHlslCopyPs) - 1u,
            "Copy.hlsl", "PS_Copy", r.psCopy)) {
        ReleaseBlitLocked(r);
        dev->AddRef();
        r.dev           = dev;
        r.compileFailed = true;
        return false;
    }

    if (!CreateClampSampler(dev, true, r.sampLinear) ||
        !r.passStates.Create(dev, false)) {
        ReleaseBlitLocked(r);
        return false;
    }

    return true;
}

// ============================================================================
// Frostbite Proxy Builders & SEH Readers
// ============================================================================

struct RootViewInfo {
    uint32_t rawViewIndex           = 0u;
    uint32_t worldViewMode          = 0u;
    uint32_t internalWidth          = 0u;
    uint32_t internalHeight         = 0u;
    uint32_t displayWidth           = 0u;
    uint32_t displayHeight          = 0u;
    float    nearPlane              = 0.1f;
    float    farPlane               = 1000.0f;
    float    cameraFovAngleVertical = 1.04719755f;
    float    jitterUvX              = 0.0f;
    float    jitterUvY              = 0.0f;
    bool     hasViewJitter          = false;
    bool     isCameraCut            = false;
    bool     finalPostEnable        = true;
};

bool ReadRootViewInfoSeh(uintptr_t viewAddr, RootViewInfo& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        out.rawViewIndex    = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.worldViewMode   = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewWorldViewMode);
        out.internalWidth   = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalWidth);
        out.internalHeight  = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalHeight);
        out.isCameraCut     = (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut) != 0u);
        out.finalPostEnable = (*reinterpret_cast<const uint8_t*>(viewAddr + kOffViewFinalPostEnable) != 0u);

        const auto* vp = reinterpret_cast<const uint16_t*>(viewAddr + kOffViewOutputViewport);
        uint32_t dspW = vp[2];
        uint32_t dspH = vp[3];
        if (dspW == 0u || dspH == 0u) {
            const uintptr_t outRt = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewOutputRenderTarget);
            if (ru::seh::IsPlausibleUserPtr(outRt)) {
                size_t innerOff = 0ULL;
                size_t copyBytes = 0ULL;
                ResolveRenderTargetLayoutUnchecked(outRt, innerOff, copyBytes);
                dspW = *reinterpret_cast<const uint32_t*>(outRt + innerOff + kOffDx11RtWidth);
                dspH = *reinterpret_cast<const uint32_t*>(outRt + innerOff + kOffDx11RtHeight);
            }
        }
        if (dspW == 0u || dspH == 0u) {
            dspW = out.internalWidth;
            dspH = out.internalHeight;
        }
        out.displayWidth  = dspW;
        out.displayHeight = dspH;

        const uintptr_t currRv = viewAddr + kOffViewCurrRenderView;
        const float jxUv = *reinterpret_cast<const float*>(currRv + kOffRenderViewViewportOffset);
        const float jyUv = *reinterpret_cast<const float*>(currRv + kOffRenderViewViewportOffset + sizeof(float));
        if (std::isfinite(jxUv) && std::isfinite(jyUv)) {
            out.jitterUvX     = jxUv;
            out.jitterUvY     = jyUv;
            out.hasViewJitter = true;
        }
        const float n = *reinterpret_cast<const float*>(currRv + kOffRenderViewNearPlane);
        const float f = *reinterpret_cast<const float*>(currRv + kOffRenderViewFarPlane);
        out.nearPlane = (std::isfinite(n) && n > 0.001f) ? std::clamp(n, 0.001f, 100.0f) : 0.1f;
        out.farPlane  = (std::isfinite(f) && f > out.nearPlane + 1.0f) ? f : (std::max)(out.nearPlane + 100.0f, 1000.0f);
        const float m11 = *reinterpret_cast<const float*>(currRv + kOffRenderViewProjMatrix + 5u * sizeof(float));
        float fovY = 1.04719755f;
        if (std::isfinite(m11) && m11 > 0.01f) {
            const float computed = 2.0f * std::atan(1.0f / (std::max)(m11, 0.01f));
            if (std::isfinite(computed) && computed >= 0.05f && computed <= 3.05f) {
                fovY = computed;
            }
        }
        out.cameraFovAngleVertical = fovY;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

struct FinalPostInputs {
    ID3D11DeviceContext*      d3dCtx            = nullptr;
    uintptr_t                 srcHdrTexObj      = 0ULL;
    ID3D11ShaderResourceView* srcHdrSrv         = nullptr;
    uint32_t                  srcWidth          = 0u;
    uint32_t                  srcHeight         = 0u;
    uintptr_t                 dstLdrRtObj       = 0ULL;
    uintptr_t                 dstLdrTexObj      = 0ULL;
    ID3D11DepthStencilView*   origDstDsv        = nullptr;
    ID3D11ShaderResourceView* fallbackDepthSrv  = nullptr;
    uint16_t                  origViewport[4]{};
};

bool ReadFinalPostInputsSeh(
    uintptr_t dx11RenderCtxAddr,
    uintptr_t finalPostParamsAddr,
    FinalPostInputs& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(dx11RenderCtxAddr) ||
        !ru::seh::IsPlausibleUserPtr(finalPostParamsAddr)) {
        return false;
    }
    __try {
        out.d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(dx11RenderCtxAddr + kOffDx11CtxD3dContext);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.d3dCtx))) {
            return false;
        }

        out.srcHdrTexObj = *reinterpret_cast<const uintptr_t*>(finalPostParamsAddr + kOffFinalPostSrcHdrTex);
        if (!ru::seh::IsPlausibleUserPtr(out.srcHdrTexObj)) {
            return false;
        }
        out.srcHdrSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(out.srcHdrTexObj + kOffDx11TextureSrv);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.srcHdrSrv))) {
            return false;
        }
        out.srcWidth  = *reinterpret_cast<const uint32_t*>(out.srcHdrTexObj + kOffDx11TextureWidth);
        out.srcHeight = *reinterpret_cast<const uint32_t*>(out.srcHdrTexObj + kOffDx11TextureHeight);

        out.dstLdrRtObj  = *reinterpret_cast<const uintptr_t*>(finalPostParamsAddr + kOffFinalPostDstLdrRt);
        out.dstLdrTexObj = *reinterpret_cast<const uintptr_t*>(finalPostParamsAddr + kOffFinalPostDstLdrTex);
        if (ru::seh::IsPlausibleUserPtr(out.dstLdrRtObj)) {
            size_t innerOff = 0ULL;
            size_t copyBytes = 0ULL;
            ResolveRenderTargetLayoutUnchecked(out.dstLdrRtObj, innerOff, copyBytes);
            out.origDstDsv = *reinterpret_cast<ID3D11DepthStencilView* const*>(out.dstLdrRtObj + innerOff + kOffDx11RtDsv);
        }

        const uintptr_t linDepthObj = *reinterpret_cast<const uintptr_t*>(finalPostParamsAddr + kOffFinalPostLinearDepthTex);
        if (ru::seh::IsPlausibleUserPtr(linDepthObj)) {
            out.fallbackDepthSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(linDepthObj + kOffDx11TextureSrv);
        }

        std::memcpy(out.origViewport, reinterpret_cast<const void*>(finalPostParamsAddr + kOffFinalPostViewport), sizeof(out.origViewport));
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

bool BuildDx11TextureProxySeh(
    TextureProxyBuffer&       proxy,
    uintptr_t                 templateTexObj,
    uint32_t                  width,
    uint32_t                  height,
    uint32_t                  fbFormat,
    ID3D11Resource*           d3dRes,
    ID3D11ShaderResourceView* srv) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(templateTexObj) || srv == nullptr) {
        return false;
    }
    __try {
        std::memset(proxy.data, 0, sizeof(proxy.data));
        std::memcpy(proxy.data, reinterpret_cast<const void*>(templateTexObj), kDx11TextureCopyBytes);
        *reinterpret_cast<int32_t*>(proxy.data + kOffDx11RefCount)                 = 0x10000000;
        *reinterpret_cast<uint32_t*>(proxy.data + kOffDx11TextureWidth)            = width;
        *reinterpret_cast<uint32_t*>(proxy.data + kOffDx11TextureHeight)           = height;
        *reinterpret_cast<uint32_t*>(proxy.data + kOffDx11TextureFormat)           = fbFormat;
        *reinterpret_cast<ID3D11Resource**>(proxy.data + kOffDx11TextureD3dRes)          = d3dRes;
        *reinterpret_cast<ID3D11ShaderResourceView**>(proxy.data + kOffDx11TextureSrvLinear) = srv;
        *reinterpret_cast<ID3D11ShaderResourceView**>(proxy.data + kOffDx11TextureSrv)       = srv;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

bool BuildDx11RenderTargetProxySeh(
    RenderTargetProxyBuffer& proxy,
    uintptr_t                templateRtObj,
    uint32_t                 width,
    uint32_t                 height,
    ID3D11RenderTargetView*  rtv0,
    ID3D11DepthStencilView*  dsv,
    void*                    colorTex0Proxy) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(templateRtObj) || rtv0 == nullptr) {
        return false;
    }
    __try {
        size_t innerOff = 0ULL;
        size_t copyBytes = kDx11RenderTargetBytes;
        ResolveRenderTargetLayoutUnchecked(templateRtObj, innerOff, copyBytes);
        std::memset(proxy.data, 0, sizeof(proxy.data));
        std::memcpy(proxy.data, reinterpret_cast<const void*>(templateRtObj), copyBytes);
        *reinterpret_cast<int32_t*>(proxy.data + kOffDx11RefCount) = 0x10000000;
        if (innerOff != 0ULL) {
            *reinterpret_cast<int32_t*>(proxy.data + innerOff + kOffDx11RefCount) = 0x10000000;
        }
        *reinterpret_cast<uint32_t*>(proxy.data + innerOff + kOffDx11RtWidth)    = width;
        *reinterpret_cast<uint32_t*>(proxy.data + innerOff + kOffDx11RtHeight)   = height;
        *reinterpret_cast<uint32_t*>(proxy.data + innerOff + kOffDx11RtRtvCount) = 1u;
        for (size_t i = 0u; i < 8u; ++i) {
            *reinterpret_cast<ID3D11RenderTargetView**>(proxy.data + innerOff + kOffDx11RtRtv0 + i * 8u) =
                (i == 0u) ? rtv0 : nullptr;
        }
        *reinterpret_cast<ID3D11DepthStencilView**>(proxy.data + innerOff + kOffDx11RtDsv) = dsv;
        if (innerOff != 0ULL) {
            for (size_t i = 0u; i < 8u; ++i) {
                *reinterpret_cast<void**>(proxy.data + kOffDx11RtSetColorTex0 + i * 8u) =
                    (i == 0u) ? colorTex0Proxy : nullptr;
            }
            *reinterpret_cast<void**>(proxy.data + kOffDx11RtSetDepthTex) = nullptr;
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

void UpdateRenderTargetProxyDsvSeh(
    RenderTargetProxyBuffer& proxy,
    ID3D11DepthStencilView*  dsv) noexcept {
    __try {
        size_t innerOff = 0ULL;
        size_t copyBytes = kDx11RenderTargetBytes;
        ResolveRenderTargetLayoutUnchecked(reinterpret_cast<uintptr_t>(proxy.data), innerOff, copyBytes);
        *reinterpret_cast<ID3D11DepthStencilView**>(proxy.data + innerOff + kOffDx11RtDsv) = dsv;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
    }
}

bool WriteFinalPostParamsPtrSeh(uintptr_t paramsAddr, size_t offset, void* ptr) noexcept {
    __try {
        *reinterpret_cast<void**>(paramsAddr + offset) = ptr;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

bool WriteFinalPostViewportSeh(uintptr_t paramsAddr, uint16_t x, uint16_t y, uint16_t w, uint16_t h) noexcept {
    __try {
        auto* vp = reinterpret_cast<uint16_t*>(paramsAddr + kOffFinalPostViewport);
        vp[0] = x;
        vp[1] = y;
        vp[2] = w;
        vp[3] = h;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

// ============================================================================
// Mode Evaluation & Hooks
// ============================================================================

TemporalAaKind EvaluateTemporalAaKind(uint32_t worldViewMode) noexcept {
    if (worldViewMode != 0u) {
        return TemporalAaKind::Off;
    }

    const EffectiveAaScaleState aa = ResolveEffectiveAaScaleState();

    if (IsFidelityFxTemporalUpscaler(aa.effectiveAa) &&
        !aa.photoModeSsaa &&
        aa.effectiveScale <= 1.001f &&
        g_upscalerDelegate.load(std::memory_order_acquire) != nullptr) {
        return TemporalAaKind::Fsr;
    }

    if (aa.effectiveAa == AntiAliasingMode::SmaaT2x) {
        return TemporalAaKind::SmaaT2x;
    }
    return TemporalAaKind::Off;
}

void RestorePatchedWorldOverlaySeh(ActiveRootViewContext& rootCtx) noexcept {
    if (rootCtx.patchedDispatchList == 0ULL) {
        return;
    }
    __try {
        *reinterpret_cast<uintptr_t*>(rootCtx.patchedDispatchList + kOffDispatchListRts) = rootCtx.origDispatchRts20;
        *reinterpret_cast<uintptr_t*>(rootCtx.patchedDispatchList + kOffDispatchListStateRts) = rootCtx.origDispatchRts98;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
    }
    rootCtx.patchedDispatchList = 0ULL;
    rootCtx.origDispatchRts20   = 0ULL;
    rootCtx.origDispatchRts98   = 0ULL;
}

void __fastcall Hooked_DrawRootView(void* wr, void* view, void* drawViewOutput) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);

    RootViewInfo info{};
    bool gotInfo = false;
    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        gotInfo = ReadRootViewInfoSeh(reinterpret_cast<uintptr_t>(view), info);
    }

    if (gotInfo && info.rawViewIndex < kMaxViews) {
        g_viewProducedDisplayResInFinalPost[info.rawViewIndex].store(false, std::memory_order_release);
    }

    const UpscalerDelegate* del = nullptr;
    if (gotInfo && info.rawViewIndex == 0u) {
        const float tempOverride = ru::frostbite::GetTemporaryResolutionScaleOverride();
        const bool photoModeSsaa = std::isfinite(tempOverride) && (tempOverride > 1.001f);

        AcquireSRWLockExclusive(&g_state->lock);
        g_state->curRootView.active                 = true;
        g_state->curRootView.viewAddr               = reinterpret_cast<uintptr_t>(view);
        g_state->curRootView.viewIndex              = 0u;
        g_state->curRootView.worldViewMode          = info.worldViewMode;
        g_state->curRootView.internalWidth          = info.internalWidth;
        g_state->curRootView.internalHeight         = info.internalHeight;
        g_state->curRootView.displayWidth           = info.displayWidth;
        g_state->curRootView.displayHeight          = info.displayHeight;
        g_state->curRootView.nearPlane              = info.nearPlane;
        g_state->curRootView.farPlane               = info.farPlane;
        g_state->curRootView.cameraFovAngleVertical = info.cameraFovAngleVertical;
        g_state->curRootView.jitterUvX              = info.jitterUvX;
        g_state->curRootView.jitterUvY              = info.jitterUvY;
        g_state->curRootView.hasViewJitter          = info.hasViewJitter;
        g_state->curRootView.isCameraCut            = info.isCameraCut;
        g_state->curRootView.photoModeSsaa          = photoModeSsaa;
        g_state->curRootView.patchedDispatchList    = 0ULL;
        g_state->curRootView.origDispatchRts20      = 0ULL;
        g_state->curRootView.origDispatchRts98      = 0ULL;
        g_state->curRootView.deferredFgValid        = false;
        g_state->curRootView.deferredFgDispatchList = 0ULL;
        g_state->curRootView.deferredFgOrigRts20    = 0ULL;
        g_state->curRootView.deferredFgOrigRts98    = 0ULL;
        g_state->curRootView.deferredFgOrigDsv      = nullptr;

        const TemporalAaKind kind = EvaluateTemporalAaKind(info.worldViewMode);
        const bool deferStage24Fg =
            (kind == TemporalAaKind::Fsr) &&
            info.finalPostEnable &&
            !photoModeSsaa &&
            !ru::state::IsOpaqueLoadingOverlayActive();
        g_deferStage24FgForView0.store(deferStage24Fg, std::memory_order_release);
        if (kind != TemporalAaKind::Fsr) {
            if (g_state->dispLdr.tex != nullptr) {
                ReleaseDisplayLdrLocked(g_state->dispLdr);
            }
            if (g_state->postHdrB.tex != nullptr) {
                g_state->postHdrB.Release();
            }
        } else {
            if (g_state->hdrSrcCopy.tex != nullptr) {
                g_state->hdrSrcCopy.Release();
            }
        }
        if (kind == TemporalAaKind::SmaaT2x) {
            if (g_state->lastTaaKind != TemporalAaKind::SmaaT2x || info.isCameraCut) {
                g_settledFrames.store(0u, std::memory_order_release);
                g_hasSettledHistory.store(false, std::memory_order_release);
            } else {
                const uint32_t s = g_settledFrames.load(std::memory_order_acquire);
                g_settledFrames.store((std::min)(s + 1u, 10000u), std::memory_order_release);
                g_hasSettledHistory.store(true, std::memory_order_release);
            }
            g_state->lastTaaKind = kind;
            g_temporalFrameIndex.fetch_add(1u, std::memory_order_acq_rel);
        } else if (kind == TemporalAaKind::Off) {
            g_settledFrames.store(0u, std::memory_order_release);
            g_hasSettledHistory.store(false, std::memory_order_release);
            g_pausedTemporalFrozen.store(false, std::memory_order_release);
            g_state->pausedStaticFrames = 0u;
            g_state->lastTaaKind = kind;
        }
        ReleaseSRWLockExclusive(&g_state->lock);

        del = g_upscalerDelegate.load(std::memory_order_acquire);
        if (del != nullptr && del->onBeginRootView != nullptr) {
            del->onBeginRootView(
                0u,
                info.internalWidth,
                info.internalHeight,
                info.displayWidth,
                info.displayHeight);
        }
    } else if (gotInfo && info.rawViewIndex < kMaxViews) {
        del = g_upscalerDelegate.load(std::memory_order_acquire);
        if (del != nullptr && del->onBeginRootView != nullptr) {
            del->onBeginRootView(
                info.rawViewIndex,
                info.internalWidth,
                info.internalHeight,
                info.displayWidth,
                info.displayHeight);
        }
    }

    if (gotInfo && info.rawViewIndex == 0u) {
        ResetDeferredDof(0u);
        ResetDeferredMotionBlur(0u);
    }

    if (*g_drawRootViewHook) {
        g_drawRootViewHook->call<void>(wr, view, drawViewOutput);
    }

    if (gotInfo && info.rawViewIndex == 0u) {
        g_deferStage24FgForView0.store(false, std::memory_order_release);
        ResetDeferredDof(0u);
        ResetDeferredMotionBlur(0u);
        AcquireSRWLockExclusive(&g_state->lock);
        RestorePatchedWorldOverlaySeh(g_state->curRootView);
        g_state->curRootView.deferredFgValid        = false;
        g_state->curRootView.deferredFgDispatchList = 0ULL;
        g_state->curRootView.deferredFgOrigRts20    = 0ULL;
        g_state->curRootView.deferredFgOrigRts98    = 0ULL;
        g_state->curRootView.deferredFgOrigDsv      = nullptr;
        g_state->curRootView.viewAddr               = 0ULL;
        g_state->curRootView.active                 = false;
        ReleaseSRWLockExclusive(&g_state->lock);
    }
}

bool ReadWorldOverlayDispatchListSeh(
    uintptr_t  outPtr,
    uintptr_t& outDispatchList,
    uintptr_t& outOrigRts20,
    uintptr_t& outOrigRts98) noexcept {
    __try {
        outDispatchList = *reinterpret_cast<const uintptr_t*>(outPtr + 0x80ULL);
        if (!ru::seh::IsPlausibleUserPtr(outDispatchList)) {
            return false;
        }
        outOrigRts20 = *reinterpret_cast<const uintptr_t*>(outDispatchList + kOffDispatchListRts);
        outOrigRts98 = *reinterpret_cast<const uintptr_t*>(outDispatchList + kOffDispatchListStateRts);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

void PatchWorldOverlayAndSetRtSeh(
    uintptr_t dispatchList,
    uintptr_t renderCtxPtr,
    void*     dispRtProxy) noexcept {
    __try {
        *reinterpret_cast<void**>(dispatchList + kOffDispatchListRts)      = dispRtProxy;
        *reinterpret_cast<void**>(dispatchList + kOffDispatchListStateRts) = dispRtProxy;

        using FnSetRenderTarget = void(__fastcall*)(void* renderCtx, void* rt);
        auto** vtbl = *reinterpret_cast<void***>(renderCtxPtr);
        if (vtbl != nullptr) {
            auto setRt = reinterpret_cast<FnSetRenderTarget>(vtbl[2]);
            setRt(reinterpret_cast<void*>(renderCtxPtr), dispRtProxy);
        }
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
    }
}

void OnWorldOverlayMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    if (!g_viewProducedDisplayResInFinalPost[0].load(std::memory_order_acquire)) {
        return;
    }

    const uintptr_t outPtr = ctx.r12;
    const uintptr_t renderCtxPtr = ctx.r14;
    if (!ru::seh::IsPlausibleUserPtr(outPtr) || !ru::seh::IsPlausibleUserPtr(renderCtxPtr)) {
        return;
    }

    uintptr_t dispatchList = 0ULL;
    uintptr_t origRts20 = 0ULL;
    uintptr_t origRts98 = 0ULL;
    if (!ReadWorldOverlayDispatchListSeh(outPtr, dispatchList, origRts20, origRts98) ||
        dispatchList == 0ULL) {
        return;
    }

    AcquireSRWLockExclusive(&g_state->lock);
    if (!g_state->curRootView.active ||
        g_state->curRootView.viewIndex != 0u ||
        !g_state->dispLdr.valid ||
        g_state->dispLdr.dev == nullptr) {
        ReleaseSRWLockExclusive(&g_state->lock);
        return;
    }

    const uint32_t w = g_state->dispLdr.width;
    const uint32_t h = g_state->dispLdr.height;
    if (!EnsureDisplayLdrTargetsLocked(g_state->dispLdr, g_state->dispLdr.dev, w, h, true)) {
        ReleaseSRWLockExclusive(&g_state->lock);
        return;
    }

    UpdateRenderTargetProxyDsvSeh(g_state->dispLdrRtProxy, g_state->dispLdr.dsv);
    void* dispRtProxy = g_state->dispLdrRtProxy.data;
    g_state->curRootView.patchedDispatchList = dispatchList;
    g_state->curRootView.origDispatchRts20   = origRts20;
    g_state->curRootView.origDispatchRts98   = origRts98;
    ReleaseSRWLockExclusive(&g_state->lock);

    PatchWorldOverlayAndSetRtSeh(dispatchList, renderCtxPtr, dispRtProxy);
}

struct DeferredFgDispatchInfo {
    uintptr_t               dispatchList = 0ULL;
    uintptr_t               origRts20    = 0ULL;
    uintptr_t               origRts98    = 0ULL;
    ID3D11DepthStencilView* origDsv      = nullptr;
};

bool ReadDeferredFgDispatchInfoSeh(
    uintptr_t               viewAddr,
    uintptr_t               drawViewOutAddr,
    DeferredFgDispatchInfo& out) noexcept {
    out = DeferredFgDispatchInfo{};
    if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(drawViewOutAddr)) {
        return false;
    }
    __try {
        const uint32_t rawViewIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        if (rawViewIdx != 0u) {
            return false;
        }
        const uintptr_t disp = *reinterpret_cast<const uintptr_t*>(drawViewOutAddr + kOffDrawViewOutFgTransparent);
        if (!ru::seh::IsPlausibleUserPtr(disp)) {
            return false;
        }
        // Only defer synchronous immediate-context dispatch lists so we can cleanly retarget RTS and viewport.
        if (*reinterpret_cast<const uint8_t*>(disp + kOffDispatchListIsDeferred) != 0u) {
            return false;
        }
        const uint32_t chunkCount = *reinterpret_cast<const uint32_t*>(disp + kOffDispatchListChunkCount);
        if (chunkCount == 0u || chunkCount > 256u) {
            return false;
        }
        const uintptr_t chunksPtr = *reinterpret_cast<const uintptr_t*>(disp + kOffDispatchListChunksPtr);
        if (!ru::seh::IsPlausibleUserPtr(chunksPtr)) {
            return false;
        }
        uint32_t totalBlocks = 0u;
        for (uint32_t c = 0u; c < chunkCount; ++c) {
            totalBlocks += *reinterpret_cast<const uint32_t*>(
                chunksPtr + static_cast<size_t>(c) * kDispatchChunkStride + kOffDispatchChunkBlockCount);
        }
        if (totalBlocks == 0u) {
            return false;
        }
        const uintptr_t origRts20 = *reinterpret_cast<const uintptr_t*>(disp + kOffDispatchListRts);
        const uintptr_t origRts98 = *reinterpret_cast<const uintptr_t*>(disp + kOffDispatchListStateRts);
        ID3D11DepthStencilView* origDsv = nullptr;
        if (ru::seh::IsPlausibleUserPtr(origRts98)) {
            size_t innerOff = 0ULL;
            size_t copyBytes = 0ULL;
            ResolveRenderTargetLayoutUnchecked(origRts98, innerOff, copyBytes);
            origDsv = *reinterpret_cast<ID3D11DepthStencilView* const*>(origRts98 + innerOff + kOffDx11RtDsv);
        }
        out.dispatchList = disp;
        out.origRts20    = origRts20;
        out.origRts98    = origRts98;
        out.origDsv      = origDsv;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

void ExecuteDeferredFgDispatchListSeh(
    uintptr_t dispatchList,
    void*     dx11RenderCtx,
    void*     targetRtProxy,
    uint32_t  dspW,
    uint32_t  dspH,
    uintptr_t origRts20,
    uintptr_t origRts98) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(dispatchList) || dx11RenderCtx == nullptr || targetRtProxy == nullptr) {
        return;
    }
    uint16_t* vpPtr = nullptr;
    uint16_t  origVp[4]{};
    bool      patchedVp = false;
    bool      patchedRts = false;
    __try {
        void* shaderSys = *reinterpret_cast<void* const*>(ru::frostbite::kGlobalDxShaderSystem);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(shaderSys))) {
            return;
        }
        auto** vtbl = *reinterpret_cast<void***>(shaderSys);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vtbl))) {
            return;
        }
        using FnExecuteDispatchList = void(__fastcall*)(void* shaderSystem, void* renderCtx, void* dispatchList);
        auto fnExec = reinterpret_cast<FnExecuteDispatchList>(vtbl[kDxShaderSystemExecuteSlot]);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(fnExec))) {
            return;
        }

        const uintptr_t shaderState = *reinterpret_cast<const uintptr_t*>(dispatchList + kOffDispatchListShaderState);
        if (ru::seh::IsPlausibleUserPtr(shaderState)) {
            const uintptr_t vpAddr = *reinterpret_cast<const uintptr_t*>(shaderState + kOffShaderStateViewportPtr);
            if (ru::seh::IsPlausibleUserPtr(vpAddr)) {
                vpPtr = reinterpret_cast<uint16_t*>(vpAddr);
                std::memcpy(origVp, vpPtr, sizeof(origVp));
                vpPtr[0] = 0u;
                vpPtr[1] = 0u;
                vpPtr[2] = static_cast<uint16_t>(dspW);
                vpPtr[3] = static_cast<uint16_t>(dspH);
                patchedVp = true;
            }
        }

        *reinterpret_cast<void**>(dispatchList + kOffDispatchListRts)      = targetRtProxy;
        *reinterpret_cast<void**>(dispatchList + kOffDispatchListStateRts) = targetRtProxy;
        patchedRts = true;

        fnExec(shaderSys, dx11RenderCtx, reinterpret_cast<void*>(dispatchList));

        *reinterpret_cast<uintptr_t*>(dispatchList + kOffDispatchListRts)      = origRts20;
        *reinterpret_cast<uintptr_t*>(dispatchList + kOffDispatchListStateRts) = origRts98;
        patchedRts = false;
        if (patchedVp && vpPtr != nullptr) {
            std::memcpy(vpPtr, origVp, sizeof(origVp));
            patchedVp = false;
        }
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        if (patchedRts) {
            *reinterpret_cast<uintptr_t*>(dispatchList + kOffDispatchListRts)      = origRts20;
            *reinterpret_cast<uintptr_t*>(dispatchList + kOffDispatchListStateRts) = origRts98;
        }
        if (patchedVp && vpPtr != nullptr) {
            std::memcpy(vpPtr, origVp, sizeof(origVp));
        }
    }
}

void ExecuteDeferredFgOnOrigTargetSeh(
    uintptr_t dispatchList,
    void*     dx11RenderCtx) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(dispatchList) || dx11RenderCtx == nullptr) {
        return;
    }
    __try {
        void* shaderSys = *reinterpret_cast<void* const*>(ru::frostbite::kGlobalDxShaderSystem);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(shaderSys))) {
            return;
        }
        auto** vtbl = *reinterpret_cast<void***>(shaderSys);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(vtbl))) {
            return;
        }
        using FnExecuteDispatchList = void(__fastcall*)(void* shaderSystem, void* renderCtx, void* dispatchList);
        auto fnExec = reinterpret_cast<FnExecuteDispatchList>(vtbl[kDxShaderSystemExecuteSlot]);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(fnExec))) {
            return;
        }
        // Synchronous dispatch lists bind dispatchList->m_targetRenderTargetSet (+0x98) directly
        // on ID3D11DeviceContext without touching Dx11RenderContext's cached RT/viewport state.
        fnExec(shaderSys, dx11RenderCtx, reinterpret_cast<void*>(dispatchList));
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
    }
}

bool ConsumeDeferredFgLocked(ActiveRootViewContext& ctx, DeferredFgDispatchInfo& out) noexcept {
    if (!ctx.deferredFgValid || ctx.deferredFgDispatchList == 0ULL) {
        ctx.deferredFgValid = false;
        return false;
    }
    out.dispatchList           = ctx.deferredFgDispatchList;
    out.origRts20              = ctx.deferredFgOrigRts20;
    out.origRts98              = ctx.deferredFgOrigRts98;
    out.origDsv                = ctx.deferredFgOrigDsv;
    ctx.deferredFgValid        = false;
    ctx.deferredFgDispatchList = 0ULL;
    ctx.deferredFgOrigRts20    = 0ULL;
    ctx.deferredFgOrigRts98    = 0ULL;
    ctx.deferredFgOrigDsv      = nullptr;
    return true;
}

void FlushOrDiscardDeferredFgFallback(
    ID3D11DeviceContext* d3dCtx,
    void*                dx11RenderCtx,
    bool                 replayOnOrigTarget) noexcept {
    DeferredFgDispatchInfo fg{};
    AcquireSRWLockExclusive(&g_state->lock);
    const bool hasFg = ConsumeDeferredFgLocked(g_state->curRootView, fg);
    ReleaseSRWLockExclusive(&g_state->lock);

    if (!hasFg || !replayOnOrigTarget || d3dCtx == nullptr || dx11RenderCtx == nullptr) {
        return;
    }
    SavedGraphicsState<1u, 16u, 16u, 4u, 4u, 4u, 4u, true, true, true> saved{};
    saved.Save(d3dCtx);
    ID3D11ShaderResourceView* nullSrvs[8]{};
    d3dCtx->PSSetShaderResources(0u, 8u, nullSrvs);
    ID3D11RenderTargetView* nullRtv = nullptr;
    d3dCtx->OMSetRenderTargets(1u, &nullRtv, nullptr);
    ExecuteDeferredFgOnOrigTargetSeh(fg.dispatchList, dx11RenderCtx);
    saved.Restore(d3dCtx);
    // Invalidate Frostbite's CPU-side cached PS/CS shadow pointers after restoring raw D3D11 state.
    const auto ctxAddr = reinterpret_cast<uintptr_t>(dx11RenderCtx);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(ctxAddr + ru::frostbite::render::kOffDx11CtxCachedPS, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(ctxAddr + ru::frostbite::render::kOffDx11CtxCachedCS, 0ULL);
}

struct PreFinalPostHdrInputs {
    ID3D11DeviceContext*      d3dCtx = nullptr;
    ID3D11Resource*           hdrTex = nullptr;
    ID3D11ShaderResourceView* hdrSrv = nullptr;
    ID3D11RenderTargetView*   hdrRtv = nullptr;
    uint32_t                  width  = 0u;
    uint32_t                  height = 0u;
};

bool ReadPreFinalPostHdrInputsSeh(
    uintptr_t              viewAddr,
    uintptr_t              renderCtxAddr,
    PreFinalPostHdrInputs& out) noexcept {
    out = PreFinalPostHdrInputs{};
    if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
        return false;
    }
    __try {
        if (*reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex) != 0u ||
            *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewWorldViewMode) != 0u) {
            return false;
        }
        const uint32_t w = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalWidth);
        const uint32_t h = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewInternalHeight);
        if (w < 16u || h < 16u || w > 16384u || h > 16384u) {
            return false;
        }
        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return false;
        }
        const uint8_t mbEn  = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewMotionBlurEnabled);
        const uint8_t dofEn = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewSpriteDofEnabled);
        const size_t  idx   = (mbEn != dofEn) ? 1u : 0u;

        const uintptr_t hdrTexObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr0Tex + idx * 8u);
        const uintptr_t hdrRtObj  = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewHdr0Rts + idx * 8u);
        if (!ru::seh::IsPlausibleUserPtr(hdrTexObj) || !ru::seh::IsPlausibleUserPtr(hdrRtObj)) {
            return false;
        }
        auto* hdrTex = *reinterpret_cast<ID3D11Resource* const*>(hdrTexObj + kOffDx11TextureD3dRes);
        auto* hdrSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(hdrTexObj + kOffDx11TextureSrv);
        size_t innerOff = 0ULL;
        size_t copyBytes = 0ULL;
        ResolveRenderTargetLayoutUnchecked(hdrRtObj, innerOff, copyBytes);
        auto* hdrRtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(hdrRtObj + innerOff + kOffDx11RtRtv0);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(hdrTex)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(hdrSrv)) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(hdrRtv))) {
            return false;
        }
        out.d3dCtx = d3dCtx;
        out.hdrTex = hdrTex;
        out.hdrSrv = hdrSrv;
        out.hdrRtv = hdrRtv;
        out.width  = w;
        out.height = h;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFault, GetExceptionCode())) {
        return false;
    }
}

bool ExecutePreFinalPostHdrMbAndDofInternal(
    uintptr_t viewAddr,
    uintptr_t renderCtxAddr) noexcept {
    PreFinalPostHdrInputs in{};
    if (!ReadPreFinalPostHdrInputsSeh(viewAddr, renderCtxAddr, in)) {
        return false;
    }

    const bool wantMb  = HasPendingDeferredMotionBlur(0u);
    const bool wantDof = PrepareDeferredDof(in.d3dCtx, in.width, in.height);
    if (!wantMb && !wantDof) {
        ResetDeferredMotionBlur(0u);
        ResetDeferredDof(0u);
        return false;
    }

    ID3D11Device* dev = nullptr;
    in.d3dCtx->GetDevice(&dev);
    if (dev == nullptr) {
        ResetDeferredMotionBlur(0u);
        ResetDeferredDof(0u);
        return false;
    }

    D3D11_TEXTURE2D_DESC hdrDesc{};
    if (!QueryTexture2DDesc(in.hdrTex, hdrDesc) ||
        hdrDesc.SampleDesc.Count != 1u ||
        hdrDesc.Width != in.width ||
        hdrDesc.Height != in.height) {
        SafeRelease(dev);
        ResetDeferredMotionBlur(0u);
        ResetDeferredDof(0u);
        return false;
    }
    const bool canCopyHdr = (hdrDesc.MipLevels == 1u && hdrDesc.ArraySize == 1u);

    bool ranMb  = false;
    bool ranDof = false;

    if (wantMb && wantDof) {
        ID3D11RenderTargetView*   aRtv = nullptr;
        ID3D11ShaderResourceView* aSrv = nullptr;
        AcquireSRWLockExclusive(&g_state->lock);
        const bool okA = EnsurePostAaHdrTargetLocked(g_state->postHdrA, dev, in.width, in.height);
        if (okA) {
            aRtv = g_state->postHdrA.rtv; aRtv->AddRef();
            aSrv = g_state->postHdrA.srv; aSrv->AddRef();
        }
        ReleaseSRWLockExclusive(&g_state->lock);

        if (okA) {
            ranMb = ExecuteDeferredMotionBlur(in.d3dCtx, 0u, in.hdrSrv, aRtv, in.width, in.height, false);
            if (ranMb) {
                ranDof = ExecuteDeferredDof(in.d3dCtx, aSrv, in.hdrRtv);
                if (!ranDof) {
                    ranMb = BlitDisplayTexture(in.d3dCtx, aSrv, in.hdrRtv, in.width, in.height);
                }
            }
        }
        SafeRelease(aSrv);
        SafeRelease(aRtv);

        if (!ranMb) {
            ID3D11Texture2D*          copyTex = nullptr;
            ID3D11RenderTargetView*   copyRtv = nullptr;
            ID3D11ShaderResourceView* copySrv = nullptr;
            AcquireSRWLockExclusive(&g_state->lock);
            const bool okCopy = EnsurePostAaColorTargetLocked(
                g_state->hdrSrcCopy, dev, in.width, in.height, hdrDesc.Format, !canCopyHdr, true);
            if (okCopy) {
                copyTex = g_state->hdrSrcCopy.tex; copyTex->AddRef();
                copySrv = g_state->hdrSrcCopy.srv; copySrv->AddRef();
                if (!canCopyHdr && g_state->hdrSrcCopy.rtv != nullptr) {
                    copyRtv = g_state->hdrSrcCopy.rtv; copyRtv->AddRef();
                }
            }
            ReleaseSRWLockExclusive(&g_state->lock);
            bool copied = false;
            if (okCopy) {
                if (canCopyHdr) {
                    CopyResourceWithOmUnbind<1u>(in.d3dCtx, copyTex, in.hdrTex);
                    copied = true;
                } else if (copyRtv != nullptr) {
                    copied = BlitDisplayTexture(in.d3dCtx, in.hdrSrv, copyRtv, in.width, in.height);
                }
            }
            if (copied) {
                ranDof = ExecuteDeferredDof(in.d3dCtx, copySrv, in.hdrRtv);
            }
            SafeRelease(copyRtv);
            SafeRelease(copySrv);
            SafeRelease(copyTex);
        }
    } else {
        ID3D11Texture2D*          copyTex = nullptr;
        ID3D11RenderTargetView*   copyRtv = nullptr;
        ID3D11ShaderResourceView* copySrv = nullptr;
        AcquireSRWLockExclusive(&g_state->lock);
        const bool okCopy = EnsurePostAaColorTargetLocked(
            g_state->hdrSrcCopy, dev, in.width, in.height, hdrDesc.Format, !canCopyHdr, true);
        if (okCopy) {
            copyTex = g_state->hdrSrcCopy.tex; copyTex->AddRef();
            copySrv = g_state->hdrSrcCopy.srv; copySrv->AddRef();
            if (!canCopyHdr && g_state->hdrSrcCopy.rtv != nullptr) {
                copyRtv = g_state->hdrSrcCopy.rtv; copyRtv->AddRef();
            }
        }
        ReleaseSRWLockExclusive(&g_state->lock);

        bool copied = false;
        if (okCopy) {
            if (canCopyHdr) {
                CopyResourceWithOmUnbind<1u>(in.d3dCtx, copyTex, in.hdrTex);
                copied = true;
            } else if (copyRtv != nullptr) {
                copied = BlitDisplayTexture(in.d3dCtx, in.hdrSrv, copyRtv, in.width, in.height);
            }
        }
        if (copied) {
            if (wantMb) {
                ranMb = ExecuteDeferredMotionBlur(in.d3dCtx, 0u, copySrv, in.hdrRtv, in.width, in.height, false);
            } else {
                ranDof = ExecuteDeferredDof(in.d3dCtx, copySrv, in.hdrRtv);
            }
        }
        SafeRelease(copyRtv);
        SafeRelease(copySrv);
        SafeRelease(copyTex);
    }

    ResetDeferredMotionBlur(0u);
    ResetDeferredDof(0u);
    SafeRelease(dev);
    return ranMb || ranDof;
}

void ReplayDeferredFgTransparentOnHdr(
    ID3D11Device*              dev,
    const FinalPostInputs&     fpIn,
    void*                      dx11RenderCtx,
    uint32_t                   intW,
    uint32_t                   intH,
    uint32_t                   dspW,
    uint32_t                   dspH,
    ID3D11Resource*&           finalRes,
    ID3D11ShaderResourceView*& finalSrv,
    ID3D11RenderTargetView*&   finalRtv,
    bool&                      finalOwned) noexcept {
    DeferredFgDispatchInfo fg{};
    AcquireSRWLockExclusive(&g_state->lock);
    const bool hasFg = ConsumeDeferredFgLocked(g_state->curRootView, fg);
    ReleaseSRWLockExclusive(&g_state->lock);

    if (!hasFg || dev == nullptr || fpIn.d3dCtx == nullptr || dx11RenderCtx == nullptr ||
        finalRes == nullptr || finalSrv == nullptr) {
        return;
    }

    // If neither DoF nor MB ran, copy into our RTV-capable HDR scratch so we never mutate
    // FSR's shared output or cached paused-freeze HDR buffer.
    if (finalRtv == nullptr) {
        ID3D11Texture2D*          aTex = nullptr;
        ID3D11RenderTargetView*   aRtv = nullptr;
        ID3D11ShaderResourceView* aSrv = nullptr;
        AcquireSRWLockExclusive(&g_state->lock);
        const bool okA = EnsurePostAaHdrTargetLocked(g_state->postHdrA, dev, dspW, dspH);
        if (okA) {
            aTex = g_state->postHdrA.tex; aTex->AddRef();
            aRtv = g_state->postHdrA.rtv; aRtv->AddRef();
            aSrv = g_state->postHdrA.srv; aSrv->AddRef();
        }
        ReleaseSRWLockExclusive(&g_state->lock);
        if (!okA) {
            return;
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        D3D11_TEXTURE2D_DESC dstDesc{};
        const bool canCopy =
            QueryTexture2DDesc(finalRes, srcDesc) &&
            QueryTexture2DDesc(aTex, dstDesc) &&
            srcDesc.Width == dstDesc.Width &&
            srcDesc.Height == dstDesc.Height &&
            srcDesc.Format == dstDesc.Format &&
            srcDesc.SampleDesc.Count == dstDesc.SampleDesc.Count &&
            srcDesc.MipLevels == dstDesc.MipLevels &&
            srcDesc.ArraySize == dstDesc.ArraySize;
        bool copied = false;
        if (canCopy) {
            CopyResourceWithOmUnbind(fpIn.d3dCtx, aTex, finalRes);
            copied = true;
        } else {
            copied = BlitDisplayTexture(fpIn.d3dCtx, finalSrv, aRtv, dspW, dspH);
        }
        if (!copied) {
            SafeRelease(aSrv);
            SafeRelease(aRtv);
            SafeRelease(aTex);
            return;
        }

        if (finalOwned) {
            SafeRelease(finalRtv);
            SafeRelease(finalSrv);
            SafeRelease(finalRes);
        }
        finalRes   = aTex;
        finalSrv   = aSrv;
        finalRtv   = aRtv;
        finalOwned = true;
    }

    D3D11_TEXTURE2D_DESC dstDesc{};
    const bool hasDstDesc = QueryTexture2DDesc(finalRes, dstDesc);
    const uint32_t fbHdrFmt = (hasDstDesc && dstDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT)
        ? kFbTextureFormatR11G11B10F
        : kFbTextureFormatAbgr16f;
    // Reuse the original scene DSV only when its backing texture dimensions and sample count
    // match finalRes; D3D11 rejects mismatched RTV/DSV attachments.
    ID3D11DepthStencilView* dsvForFg = nullptr;
    if (hasDstDesc && intW == dspW && intH == dspH && fg.origDsv != nullptr) {
        ID3D11Resource* dsvRes = nullptr;
        fg.origDsv->GetResource(&dsvRes);
        D3D11_TEXTURE2D_DESC dsvDesc{};
        if (dsvRes != nullptr && QueryTexture2DDesc(dsvRes, dsvDesc) &&
            dsvDesc.Width == dstDesc.Width &&
            dsvDesc.Height == dstDesc.Height &&
            dsvDesc.SampleDesc.Count == dstDesc.SampleDesc.Count) {
            dsvForFg = fg.origDsv;
        }
        SafeRelease(dsvRes);
    }
    const uintptr_t rtTemplate = ru::seh::IsPlausibleUserPtr(fg.origRts98) ? fg.origRts98 : fpIn.dstLdrRtObj;

    void* fgRtProxy = nullptr;
    AcquireSRWLockExclusive(&g_state->lock);
    const bool proxyOk =
        BuildDx11TextureProxySeh(
            g_state->fgHdrTexProxy,
            fpIn.srcHdrTexObj,
            dspW,
            dspH,
            fbHdrFmt,
            finalRes,
            finalSrv) &&
        BuildDx11RenderTargetProxySeh(
            g_state->fgHdrRtProxy,
            rtTemplate,
            dspW,
            dspH,
            finalRtv,
            dsvForFg,
            g_state->fgHdrTexProxy.data);
    if (proxyOk) {
        fgRtProxy = g_state->fgHdrRtProxy.data;
    }
    ReleaseSRWLockExclusive(&g_state->lock);
    if (!proxyOk || fgRtProxy == nullptr) {
        return;
    }

    SavedGraphicsState<1u, 16u, 16u, 4u, 4u, 4u, 4u, true, true, true> saved{};
    saved.Save(fpIn.d3dCtx);
    ID3D11ShaderResourceView* nullSrvs[8]{};
    fpIn.d3dCtx->PSSetShaderResources(0u, 8u, nullSrvs);
    ID3D11RenderTargetView* nullRtv = nullptr;
    fpIn.d3dCtx->OMSetRenderTargets(1u, &nullRtv, nullptr);

    ExecuteDeferredFgDispatchListSeh(
        fg.dispatchList,
        dx11RenderCtx,
        fgRtProxy,
        dspW,
        dspH,
        fg.origRts20,
        fg.origRts98);

    saved.Restore(fpIn.d3dCtx);
    // Invalidate Frostbite's CPU-side cached PS/CS shadow pointers after restoring raw D3D11 state.
    const auto ctxAddr = reinterpret_cast<uintptr_t>(dx11RenderCtx);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(ctxAddr + ru::frostbite::render::kOffDx11CtxCachedPS, 0ULL);
    (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(ctxAddr + ru::frostbite::render::kOffDx11CtxCachedCS, 0ULL);
}

void RunFinalPostWithDisplayLdrProxies(
    void*                  ppSystem,
    void*                  dx11RenderCtx,
    void*                  finalPostParams,
    uintptr_t              paramsAddr,
    const FinalPostInputs& fpIn,
    uint32_t               dspW,
    uint32_t               dspH) noexcept {
    WriteFinalPostParamsPtrSeh(paramsAddr, kOffFinalPostSrcHdrTex, g_state->upscaledHdrProxy.data);
    WriteFinalPostParamsPtrSeh(paramsAddr, kOffFinalPostDstLdrRt, g_state->dispLdrRtProxy.data);
    WriteFinalPostParamsPtrSeh(paramsAddr, kOffFinalPostDstLdrTex, g_state->dispLdrTexProxy.data);
    WriteFinalPostViewportSeh(
        paramsAddr,
        0u,
        0u,
        static_cast<uint16_t>(dspW),
        static_cast<uint16_t>(dspH));

    g_viewProducedDisplayResInFinalPost[0].store(true, std::memory_order_release);

    if (*g_drawFinalPostHook) {
        g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
    }

    WriteFinalPostParamsPtrSeh(paramsAddr, kOffFinalPostSrcHdrTex, reinterpret_cast<void*>(fpIn.srcHdrTexObj));
    WriteFinalPostParamsPtrSeh(paramsAddr, kOffFinalPostDstLdrRt, reinterpret_cast<void*>(fpIn.dstLdrRtObj));
    WriteFinalPostParamsPtrSeh(paramsAddr, kOffFinalPostDstLdrTex, reinterpret_cast<void*>(fpIn.dstLdrTexObj));
    WriteFinalPostViewportSeh(
        paramsAddr,
        fpIn.origViewport[0],
        fpIn.origViewport[1],
        fpIn.origViewport[2],
        fpIn.origViewport[3]);
}

bool BuildDisplayLdrProxiesLocked(
    ID3D11Device*             dev,
    const FinalPostInputs&    fpIn,
    uint32_t                  dspW,
    uint32_t                  dspH,
    ID3D11Resource*           upRes,
    ID3D11ShaderResourceView* upSrv) noexcept {
    const bool needDsv = (fpIn.origDstDsv != nullptr);
    D3D11_TEXTURE2D_DESC upDesc{};
    const uint32_t fbUpFmt = (upRes != nullptr && QueryTexture2DDesc(upRes, upDesc) &&
                              upDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT)
        ? kFbTextureFormatR11G11B10F
        : kFbTextureFormatAbgr16f;
    return EnsureDisplayLdrTargetsLocked(g_state->dispLdr, dev, dspW, dspH, needDsv) &&
           BuildDx11TextureProxySeh(
               g_state->upscaledHdrProxy,
               fpIn.srcHdrTexObj,
               dspW,
               dspH,
               fbUpFmt,
               upRes,
               upSrv) &&
           BuildDx11TextureProxySeh(
               g_state->dispLdrTexProxy,
               fpIn.dstLdrTexObj != 0ULL ? fpIn.dstLdrTexObj : fpIn.srcHdrTexObj,
               dspW,
               dspH,
               kFbTextureFormatArgb8888,
               g_state->dispLdr.tex,
               g_state->dispLdr.srv) &&
           BuildDx11RenderTargetProxySeh(
               g_state->dispLdrRtProxy,
               fpIn.dstLdrRtObj,
               dspW,
               dspH,
               g_state->dispLdr.rtv,
               needDsv ? g_state->dispLdr.dsv : nullptr,
               g_state->dispLdrTexProxy.data);
}

void __fastcall Hooked_DrawFinalPost(void* ppSystem, void* dx11RenderCtx, void* finalPostParams) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);

    if (g_shuttingDown.load(std::memory_order_acquire) ||
        ppSystem == nullptr || dx11RenderCtx == nullptr || finalPostParams == nullptr) {
        if (*g_drawFinalPostHook) {
            g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
        }
        return;
    }

    // Check active root-view context: only process main view (viewIndex == 0) in Normal mode.
    ActiveRootViewContext rootCtx{};
    AcquireSRWLockShared(&g_state->lock);
    rootCtx = g_state->curRootView;
    ReleaseSRWLockShared(&g_state->lock);

    if (!rootCtx.active || rootCtx.viewIndex != 0u || rootCtx.worldViewMode != 0u || rootCtx.photoModeSsaa) {
        if (*g_drawFinalPostHook) {
            g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
        }
        return;
    }

    FinalPostInputs fpIn{};
    const uintptr_t paramsAddr = reinterpret_cast<uintptr_t>(finalPostParams);
    if (!ReadFinalPostInputsSeh(reinterpret_cast<uintptr_t>(dx11RenderCtx), paramsAddr, fpIn) ||
        fpIn.srcWidth < 16u || fpIn.srcHeight < 16u) {
        if (*g_drawFinalPostHook) {
            g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
        }
        return;
    }

    ID3D11Device* dev = nullptr;
    fpIn.d3dCtx->GetDevice(&dev);
    if (dev == nullptr) {
        if (*g_drawFinalPostHook) {
            g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
        }
        return;
    }

    const bool opaqueOverlayBypass = ru::state::IsOpaqueLoadingOverlayActive();
    if (opaqueOverlayBypass) {
        {
            ru::SrwExclusiveLock lock(g_state->lock);
            g_state->bypassedForOpaqueLoading = true;
            g_state->pausedStaticFrames       = 0u;
            g_state->lastRenderedJitterPxX    = 0.0f;
            g_state->lastRenderedJitterPxY    = 0.0f;
            g_state->hasLastRenderedJitter    = false;
        }
        g_hasLastRenderedJitterAtomic.store(false, std::memory_order_release);
        g_pausedTemporalFrozen.store(false, std::memory_order_release);

        if (IsStage24FgDeferralActive() && rootCtx.viewAddr != 0ULL) {
            (void)ExecutePreFinalPostHdrMbAndDofInternal(
                rootCtx.viewAddr, reinterpret_cast<uintptr_t>(dx11RenderCtx));
        }
        FlushOrDiscardDeferredFgFallback(fpIn.d3dCtx, dx11RenderCtx, true);
        SafeRelease(dev);
        if (*g_drawFinalPostHook) {
            g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
        }
        return;
    }

    const UpscalerDelegate* del = g_upscalerDelegate.load(std::memory_order_acquire);
    if (del != nullptr && !g_probedCapabilitiesInFinalPost.exchange(true, std::memory_order_acq_rel)) {
        if (IsFidelityFxTemporalUpscaler(Config::Get().antiAliasing)) {
            if (del->probeSupport != nullptr) {
                del->probeSupport(dev);
            }
        } else if (del->startAsyncProbe != nullptr) {
            del->startAsyncProbe(dev);
        }
    }

    const EffectiveAaScaleState aa = ResolveEffectiveAaScaleState();
    if (del == nullptr || del->tryRunTemporalUpscale == nullptr ||
        !IsFidelityFxTemporalUpscaler(aa.effectiveAa) || aa.effectiveScale > 1.001f) {
        if (g_hasLastRenderedJitterAtomic.exchange(false, std::memory_order_acq_rel)) {
            ru::SrwExclusiveLock lock(g_state->lock);
            g_state->lastRenderedJitterPxX = 0.0f;
            g_state->lastRenderedJitterPxY = 0.0f;
            g_state->hasLastRenderedJitter = false;
        }
        if (IsStage24FgDeferralActive() && rootCtx.viewAddr != 0ULL) {
            (void)ExecutePreFinalPostHdrMbAndDofInternal(
                rootCtx.viewAddr, reinterpret_cast<uintptr_t>(dx11RenderCtx));
        }
        FlushOrDiscardDeferredFgFallback(fpIn.d3dCtx, dx11RenderCtx, true);
        SafeRelease(dev);
        if (*g_drawFinalPostHook) {
            g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
        }
        return;
    }
    const ScopedMotionVectorViewResources mvGuard{ GetMotionVectorViewResources(0u) };
    const MotionVectorViewResources& mvRes = mvGuard.res;
    const JitterViewState jit = GetJitterViewState(0u);
    float frameJxPx = jit.jitterPxX;
    float frameJyPx = jit.jitterPxY;
    if (rootCtx.hasViewJitter) {
        frameJxPx = std::clamp(rootCtx.jitterUvX * static_cast<float>(fpIn.srcWidth), -1.0f, 1.0f);
        frameJyPx = std::clamp(rootCtx.jitterUvY * static_cast<float>(fpIn.srcHeight), -1.0f, 1.0f);
    }
    const uint32_t dspW = (rootCtx.displayWidth >= 16u) ? rootCtx.displayWidth : fpIn.srcWidth;
    const uint32_t dspH = (rootCtx.displayHeight >= 16u) ? rootCtx.displayHeight : fpIn.srcHeight;
    const bool captureDbg = g_captureDebugSrvs.load(std::memory_order_acquire);
    const bool simPaused = ru::state::IsSimulationPaused();
    const bool photoCaptureBusy = ru::state::IsPhotoModeCaptureBusy();
    const uint64_t curPausedRev = ru::state::GetPausedSceneRevision();
    const float curSharpness = GetEffectiveSharpness(Config::Get());
    const uint32_t convergeTarget = std::clamp(jit.period, 16u, 36u);
    const bool pausedStaticBase =
        simPaused && !photoCaptureBusy &&
        mvRes.valid && mvRes.isStaticCamera &&
        !mvRes.historyReset && !rootCtx.isCameraCut;

    bool wantPausedFreeze = false;
    bool resetAfterLoading = false;
    AcquireSRWLockExclusive(&g_state->lock);
    resetAfterLoading = g_state->bypassedForOpaqueLoading;
    const bool canAccumStaticPaused =
        pausedStaticBase &&
        !resetAfterLoading &&
        (curPausedRev == g_state->lastPausedRevision) &&
        (aa.effectiveAa == g_state->lastPausedAa) &&
        (std::fabs(curSharpness - g_state->lastPausedSharpness) <= 1e-4f) &&
        (fpIn.srcWidth == g_state->lastPausedIntW) &&
        (fpIn.srcHeight == g_state->lastPausedIntH) &&
        (dspW == g_state->lastPausedDspW) &&
        (dspH == g_state->lastPausedDspH);
    if (!canAccumStaticPaused) {
        g_state->pausedStaticFrames  = 0u;
        g_state->lastPausedRevision  = curPausedRev;
        g_state->lastPausedAa        = aa.effectiveAa;
        g_state->lastPausedSharpness = curSharpness;
        g_state->lastPausedIntW      = fpIn.srcWidth;
        g_state->lastPausedIntH      = fpIn.srcHeight;
        g_state->lastPausedDspW      = dspW;
        g_state->lastPausedDspH      = dspH;
        g_pausedTemporalFrozen.store(false, std::memory_order_release);
    } else if (g_state->pausedStaticFrames >= convergeTarget) {
        wantPausedFreeze = true;
    }
    ReleaseSRWLockExclusive(&g_state->lock);

    // Path: Registered DX12 FidelityFX Upscaler Delegate (FSR 3.x / FSR 4.x).
    const bool useTemporalUpscalerPath =
        (del != nullptr && del->tryRunTemporalUpscale != nullptr &&
         IsFidelityFxTemporalUpscaler(aa.effectiveAa) && aa.effectiveScale <= 1.001f);
    if (useTemporalUpscalerPath) {
        if (resetAfterLoading) {
            AcquireSRWLockExclusive(&g_state->lock);
            g_state->bypassedForOpaqueLoading = false;
            ReleaseSRWLockExclusive(&g_state->lock);
        }
        if (wantPausedFreeze) {
            ID3D11Texture2D*          cleanTex = nullptr;
            ID3D11ShaderResourceView* cleanSrv = nullptr;
            AcquireSRWLockShared(&g_state->lock);
            if (g_state->dispLdr.valid &&
                g_state->dispLdr.activeUpHdrSrv != nullptr &&
                g_state->dispLdr.activeUpHdrTex != nullptr &&
                g_state->dispLdr.width == dspW &&
                g_state->dispLdr.height == dspH) {
                cleanTex = g_state->dispLdr.activeUpHdrTex;
                cleanSrv = g_state->dispLdr.activeUpHdrSrv;
                cleanTex->AddRef();
                cleanSrv->AddRef();
            }
            ReleaseSRWLockShared(&g_state->lock);

            if (cleanTex != nullptr && cleanSrv != nullptr) {
                AcquireSRWLockExclusive(&g_state->lock);
                const bool dispTargetReady = EnsureDisplayLdrTargetsLocked(
                    g_state->dispLdr, dev, dspW, dspH, fpIn.origDstDsv != nullptr);
                ReleaseSRWLockExclusive(&g_state->lock);

                if (dispTargetReady) {
                    ID3D11Resource*           finalRes   = cleanTex;
                    ID3D11ShaderResourceView* finalSrv   = cleanSrv;
                    ID3D11RenderTargetView*   finalRtv   = nullptr;
                    bool                      finalOwned = false;
                    const bool fsrDebugView = (del->isDebugViewActive != nullptr) && del->isDebugViewActive();
                    if (!fsrDebugView) {
                        (void)RunPostAaDofAndMotionBlurHdr(
                            dev, fpIn.d3dCtx, cleanTex, cleanSrv, dspW, dspH,
                            finalRes, finalSrv, finalRtv, finalOwned);
                        ReplayDeferredFgTransparentOnHdr(
                            dev, fpIn, dx11RenderCtx, fpIn.srcWidth, fpIn.srcHeight, dspW, dspH,
                            finalRes, finalSrv, finalRtv, finalOwned);
                    } else {
                        ResetDeferredDof(0u);
                        ResetDeferredMotionBlur(0u);
                        FlushOrDiscardDeferredFgFallback(fpIn.d3dCtx, dx11RenderCtx, false);
                    }

                    AcquireSRWLockExclusive(&g_state->lock);
                    const bool proxiesReady = BuildDisplayLdrProxiesLocked(
                        dev, fpIn, dspW, dspH, finalRes, finalSrv);
                    if (proxiesReady) {
                        g_pausedTemporalFrozen.store(true, std::memory_order_release);
                    }
                    ReleaseSRWLockExclusive(&g_state->lock);

                    if (proxiesReady) {
                        RunFinalPostWithDisplayLdrProxies(
                            ppSystem, dx11RenderCtx, finalPostParams, paramsAddr, fpIn, dspW, dspH);
                        if (finalOwned) {
                            SafeRelease(finalRtv);
                            SafeRelease(finalSrv);
                            SafeRelease(finalRes);
                        }
                        SafeRelease(cleanSrv);
                        SafeRelease(cleanTex);
                        SafeRelease(dev);
                        return;
                    }
                    if (finalOwned) {
                        SafeRelease(finalRtv);
                        SafeRelease(finalSrv);
                        SafeRelease(finalRes);
                    }
                }
                SafeRelease(cleanSrv);
                SafeRelease(cleanTex);
            }
        }
        UpscalerFinalPostInput upIn{};
        upIn.d3dDev                 = dev;
        upIn.d3dCtx                 = fpIn.d3dCtx;
        upIn.viewIndex              = 0u;
        upIn.internalWidth          = fpIn.srcWidth;
        upIn.internalHeight         = fpIn.srcHeight;
        upIn.displayWidth           = dspW;
        upIn.displayHeight          = dspH;
        upIn.srcHdrSrv              = fpIn.srcHdrSrv;
        upIn.mvSrv                  = mvRes.mvSrv;
        upIn.linearDepthSrv         = (mvRes.linearDepthSrv != nullptr) ? mvRes.linearDepthSrv : fpIn.fallbackDepthSrv;
        upIn.rawDepthSrv            = mvRes.rawDepthSrv;
        upIn.reactiveSrv            = mvRes.reactiveSrv;
        upIn.stage24PreTmSrv         = mvRes.stage24PreTmSrv;
        upIn.stage24ExpectedHdrToken = mvRes.stage24ExpectedHdrToken;
        upIn.stage24HalfRes         = mvRes.stage24HalfRes;
        upIn.jitterPxX              = frameJxPx;
        upIn.jitterPxY              = frameJyPx;
        upIn.nearPlane              = rootCtx.nearPlane;
        upIn.farPlane               = rootCtx.farPlane;
        upIn.historyReset           = mvRes.historyReset || rootCtx.isCameraCut || resetAfterLoading;
        upIn.captureDebug           = captureDbg;
        upIn.cameraFovAngleVertical = rootCtx.cameraFovAngleVertical;

        // DispatchFsrPrepPass saves, unbinds, and restores OM RTVs 0..1 and all touched CS state.
        UpscalerFinalPostOutput upOut{};
        const bool handled = del->tryRunTemporalUpscale(upIn, upOut);

        if (handled && upOut.upscaledHdrSrv != nullptr) {
            ID3D11Resource* upRes = nullptr;
            ID3D11Texture2D* upTex = nullptr;
            upOut.upscaledHdrSrv->GetResource(&upRes);
            if (upRes != nullptr) {
                (void)upRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&upTex));
            }

            AcquireSRWLockExclusive(&g_state->lock);
            const bool dispTargetReady = EnsureDisplayLdrTargetsLocked(
                g_state->dispLdr, dev, dspW, dspH, fpIn.origDstDsv != nullptr);
            ReleaseSRWLockExclusive(&g_state->lock);

            if (dispTargetReady) {
                ID3D11Resource*           finalRes   = upRes;
                ID3D11ShaderResourceView* finalSrv   = upOut.upscaledHdrSrv;
                ID3D11RenderTargetView*   finalRtv   = nullptr;
                bool                      finalOwned = false;
                const bool fsrDebugView = (del->isDebugViewActive != nullptr) && del->isDebugViewActive();
                if (!fsrDebugView && upRes != nullptr) {
                    (void)RunPostAaDofAndMotionBlurHdr(
                        dev, fpIn.d3dCtx, upRes, upOut.upscaledHdrSrv, dspW, dspH,
                        finalRes, finalSrv, finalRtv, finalOwned);
                    ReplayDeferredFgTransparentOnHdr(
                        dev, fpIn, dx11RenderCtx, fpIn.srcWidth, fpIn.srcHeight, dspW, dspH,
                        finalRes, finalSrv, finalRtv, finalOwned);
                } else {
                    ResetDeferredDof(0u);
                    ResetDeferredMotionBlur(0u);
                    FlushOrDiscardDeferredFgFallback(fpIn.d3dCtx, dx11RenderCtx, false);
                }

                AcquireSRWLockExclusive(&g_state->lock);
                const bool proxiesReady = BuildDisplayLdrProxiesLocked(
                    dev, fpIn, dspW, dspH, finalRes, finalSrv);
                if (proxiesReady) {
                    SafeRelease(g_state->dispLdr.activeUpHdrSrv);
                    SafeRelease(g_state->dispLdr.activeUpHdrTex);
                    g_state->dispLdr.activeUpHdrSrv = upOut.upscaledHdrSrv;
                    g_state->dispLdr.activeUpHdrTex = upTex;
                    g_state->dispLdr.valid = true;

                    if (g_state->lastTaaKind != TemporalAaKind::Fsr || upIn.historyReset) {
                        g_settledFrames.store(0u, std::memory_order_release);
                    } else {
                        const uint32_t s = g_settledFrames.load(std::memory_order_acquire);
                        g_settledFrames.store((std::min)(s + 1u, 10000u), std::memory_order_release);
                    }
                    g_hasSettledHistory.store(true, std::memory_order_release);
                    g_state->lastTaaKind              = TemporalAaKind::Fsr;
                    g_state->lastRenderedJitterPxX    = frameJxPx;
                    g_state->lastRenderedJitterPxY    = frameJyPx;
                    g_state->hasLastRenderedJitter    = true;
                    g_hasLastRenderedJitterAtomic.store(true, std::memory_order_release);
                    if (pausedStaticBase) {
                        g_state->pausedStaticFrames = (std::min)(g_state->pausedStaticFrames + 1u, 1000u);
                    }
                    g_temporalFrameIndex.fetch_add(1u, std::memory_order_acq_rel);
                }
                ReleaseSRWLockExclusive(&g_state->lock);
                SafeRelease(upRes);

                if (proxiesReady) {
                    RunFinalPostWithDisplayLdrProxies(
                        ppSystem, dx11RenderCtx, finalPostParams, paramsAddr, fpIn, dspW, dspH);
                    if (finalOwned) {
                        SafeRelease(finalRtv);
                        SafeRelease(finalSrv);
                        SafeRelease(finalRes);
                    }
                    SafeRelease(dev);
                    return;
                }

                if (finalOwned) {
                    SafeRelease(finalRtv);
                    SafeRelease(finalSrv);
                    SafeRelease(finalRes);
                }
            } else {
                SafeRelease(upRes);
            }
            SafeRelease(upTex);
            SafeRelease(upOut.upscaledHdrSrv);
        } else {
            SafeRelease(upOut.upscaledHdrSrv);
        }
    }

    {
        ru::SrwExclusiveLock lock(g_state->lock);
        g_state->lastRenderedJitterPxX = 0.0f;
        g_state->lastRenderedJitterPxY = 0.0f;
        g_state->hasLastRenderedJitter = false;
    }
    g_hasLastRenderedJitterAtomic.store(false, std::memory_order_release);

    if (IsStage24FgDeferralActive() && rootCtx.viewAddr != 0ULL) {
        (void)ExecutePreFinalPostHdrMbAndDofInternal(
            rootCtx.viewAddr, reinterpret_cast<uintptr_t>(dx11RenderCtx));
    }
    FlushOrDiscardDeferredFgFallback(fpIn.d3dCtx, dx11RenderCtx, true);
    SafeRelease(dev);
    if (*g_drawFinalPostHook) {
        g_drawFinalPostHook->call<void>(ppSystem, dx11RenderCtx, finalPostParams);
    }
}

void ShutdownTemporalAa() noexcept {
    if (g_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (g_installed.exchange(false, std::memory_order_acq_rel)) {
        g_worldOverlayMidHook->reset();
        g_drawFinalPostHook->reset();
        g_drawRootViewHook->reset();
        ru::hooks::DrainActiveCalls(g_activeCalls, 200);
    }

    const UpscalerDelegate* del = g_upscalerDelegate.exchange(nullptr, std::memory_order_acq_rel);
    if (del != nullptr && del->onShutdown != nullptr) {
        del->onShutdown();
    }

    AcquireSRWLockExclusive(&g_state->lock);
    for (uint32_t i = 0u; i < kMaxViews; ++i) {
        g_viewProducedDisplayResInFinalPost[i].store(false, std::memory_order_release);
    }
    ReleaseDisplayLdrLocked(g_state->dispLdr);
    g_state->postHdrA.Release();
    g_state->postHdrB.Release();
    g_state->hdrSrcCopy.Release();
    ReleaseBlitLocked(g_state->blit);
    g_state->curRootView.active    = false;
    g_state->curRootView.deferredFgValid        = false;
    g_state->curRootView.deferredFgDispatchList = 0ULL;
    g_state->curRootView.deferredFgOrigRts20    = 0ULL;
    g_state->curRootView.deferredFgOrigRts98    = 0ULL;
    g_state->curRootView.deferredFgOrigDsv      = nullptr;
    g_state->lastRenderedJitterPxX = 0.0f;
    g_state->lastRenderedJitterPxY = 0.0f;
    g_state->hasLastRenderedJitter = false;
    g_state->pausedStaticFrames    = 0u;
    ReleaseSRWLockExclusive(&g_state->lock);

    g_deferStage24FgForView0.store(false, std::memory_order_release);
    g_settledFrames.store(0u, std::memory_order_release);
    g_hasSettledHistory.store(false, std::memory_order_release);
    g_hasLastRenderedJitterAtomic.store(false, std::memory_order_release);
    g_pausedTemporalFrozen.store(false, std::memory_order_release);
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

bool BlitDisplayTexture(
    ID3D11DeviceContext* d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView* dstRtv,
    uint32_t width,
    uint32_t height) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        d3dCtx == nullptr || srcSrv == nullptr || dstRtv == nullptr ||
        width < 16u || height < 16u) {
        return false;
    }

    ID3D11Resource* srcRes = nullptr;
    ID3D11Resource* dstRes = nullptr;
    srcSrv->GetResource(&srcRes);
    dstRtv->GetResource(&dstRes);
    if (srcRes == nullptr || dstRes == nullptr) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    const bool sameResource = (srcRes == dstRes);
    if (sameResource) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return true;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    D3D11_TEXTURE2D_DESC dstDesc{};
    const bool gotSrc2d = QueryTexture2DDesc(srcRes, srcDesc);
    const bool gotDst2d = QueryTexture2DDesc(dstRes, dstDesc);

    if (gotSrc2d && gotDst2d &&
        srcDesc.Width == dstDesc.Width &&
        srcDesc.Height == dstDesc.Height &&
        srcDesc.Format == dstDesc.Format &&
        srcDesc.SampleDesc.Count == dstDesc.SampleDesc.Count &&
        srcDesc.MipLevels == dstDesc.MipLevels &&
        srcDesc.ArraySize == dstDesc.ArraySize) {
        d3dCtx->CopyResource(dstRes, srcRes);
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return true;
    }

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (dev == nullptr) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    ID3D11VertexShader*      vs      = nullptr;
    ID3D11PixelShader*       ps      = nullptr;
    ID3D11SamplerState*      sampLin = nullptr;
    ID3D11RasterizerState*   rs      = nullptr;
    ID3D11DepthStencilState* dss     = nullptr;
    ID3D11BlendState*        bs      = nullptr;
    bool shadersReady = false;
    {
        ru::SrwExclusiveLock lock(g_state->lock);
        shadersReady = EnsureBlitResourcesLocked(dev, g_state->blit);
        if (shadersReady) {
            vs      = g_state->blit.vs;
            ps      = g_state->blit.psCopy;
            sampLin = g_state->blit.sampLinear;
            rs      = g_state->blit.passStates.rs;
            dss     = g_state->blit.passStates.dss;
            bs      = g_state->blit.passStates.bs;

            vs->AddRef();
            ps->AddRef();
            sampLin->AddRef();
            rs->AddRef();
            dss->AddRef();
            bs->AddRef();
        }
    }
    SafeRelease(dev);
    if (!shadersReady) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    SavedGraphicsState<1u, 1u, 1u, 0u> saved{};
    saved.Save(d3dCtx);

    const D3D11_VIEWPORT vp = MakeViewport(width, height);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);

    const float blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    d3dCtx->OMSetRenderTargets(1u, &dstRtv, nullptr);
    d3dCtx->RSSetViewports(1u, &vp);
    d3dCtx->RSSetState(rs);
    d3dCtx->OMSetDepthStencilState(dss, 0u);
    d3dCtx->OMSetBlendState(bs, blendFactor, 0xFFFFFFFFu);
    d3dCtx->IASetInputLayout(nullptr);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d3dCtx->GSSetShader(nullptr, nullptr, 0u);
    d3dCtx->HSSetShader(nullptr, nullptr, 0u);
    d3dCtx->DSSetShader(nullptr, nullptr, 0u);
    d3dCtx->VSSetShader(vs, nullptr, 0u);
    d3dCtx->PSSetShader(ps, nullptr, 0u);
    d3dCtx->PSSetSamplers(0u, 1u, &sampLin);
    d3dCtx->PSSetShaderResources(0u, 1u, &srcSrv);
    d3dCtx->Draw(3u, 0u);

    saved.Restore(d3dCtx);

    SafeRelease(bs);
    SafeRelease(dss);
    SafeRelease(rs);
    SafeRelease(sampLin);
    SafeRelease(ps);
    SafeRelease(vs);
    SafeRelease(srcRes);
    SafeRelease(dstRes);
    return true;
}

bool RunPreFinalPostHdrMbAndDof(
    uintptr_t viewAddr,
    uintptr_t renderCtxAddr) noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        IsStage24FgDeferralActive() ||
        ru::state::IsOpaqueLoadingOverlayActive()) {
        return false;
    }
    return ExecutePreFinalPostHdrMbAndDofInternal(viewAddr, renderCtxAddr);
}

TemporalAaKind GetActiveTemporalAaKind() noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return TemporalAaKind::Off;
    }
    return EvaluateTemporalAaKind(0u);
}

bool IsTemporalAccumulationActive() noexcept {
    const TemporalAaKind k = GetActiveTemporalAaKind();
    return k == TemporalAaKind::SmaaT2x ||
           k == TemporalAaKind::Fsr;
}

bool IsMultiFrameTaaActive() noexcept {
    return GetActiveTemporalAaKind() == TemporalAaKind::Fsr;
}

uint32_t GetTemporalFrameIndex() noexcept {
    return g_temporalFrameIndex.load(std::memory_order_acquire);
}

bool IsPausedTemporalFrozen() noexcept {
    return g_pausedTemporalFrozen.load(std::memory_order_acquire);
}

void SetPausedTemporalFrozen(bool frozen) noexcept {
    g_pausedTemporalFrozen.store(frozen, std::memory_order_release);
}

uint32_t GetTemporalPeriod() noexcept {
    const TemporalAaKind k = GetActiveTemporalAaKind();
    if (k == TemporalAaKind::SmaaT2x) {
        return 2u;
    }
    if (k == TemporalAaKind::Fsr) {
        const JitterViewState jit = GetJitterViewState(0u);
        return (jit.period > 0u) ? (std::clamp)(jit.period, 1u, 256u) : 8u;
    }
    return 1u;
}

void GetLastRenderedJitterPx(float& outJx, float& outJy) noexcept {
    AcquireSRWLockShared(&g_state->lock);
    if (g_state->hasLastRenderedJitter) {
        outJx = g_state->lastRenderedJitterPxX;
        outJy = g_state->lastRenderedJitterPxY;
    } else {
        outJx = 0.0f;
        outJy = 0.0f;
    }
    ReleaseSRWLockShared(&g_state->lock);
}

bool IsTemporalAaConverged(uint32_t minSettledFrames) noexcept {
    if (!IsTemporalAccumulationActive()) {
        return true;
    }
    if (!g_hasSettledHistory.load(std::memory_order_acquire)) {
        return false;
    }
    return g_settledFrames.load(std::memory_order_acquire) >= minSettledFrames;
}

void SetTemporalDebugSrvsCaptureActive(bool active) noexcept {
    g_captureDebugSrvs.store(active, std::memory_order_release);
}

bool IsTemporalDebugSrvsCaptureActive() noexcept {
    return g_captureDebugSrvs.load(std::memory_order_acquire);
}

void SetTemporalGpuPassHook(TemporalGpuPassHookFn fn) noexcept {
    g_gpuPassHook.store(fn, std::memory_order_release);
}

void NotifyTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    const TemporalGpuPassHookFn fn = g_gpuPassHook.load(std::memory_order_acquire);
    if (fn != nullptr) {
        fn(d3dCtx, passKind, begin);
    }
}

bool HasViewProducedDisplayResInFinalPost(uint32_t viewIndex) noexcept {
    if (viewIndex >= kMaxViews) {
        return false;
    }
    return g_viewProducedDisplayResInFinalPost[viewIndex].load(std::memory_order_acquire);
}

bool GetUpscaledDisplayLdrInfo(
    uint32_t viewIndex,
    ID3D11ShaderResourceView** outSrv,
    ID3D11Texture2D** outTex,
    uint32_t& outWidth,
    uint32_t& outHeight) noexcept {
    if (outSrv != nullptr) *outSrv = nullptr;
    if (outTex != nullptr) *outTex = nullptr;
    outWidth  = 0u;
    outHeight = 0u;

    if (viewIndex != 0u || !HasViewProducedDisplayResInFinalPost(viewIndex)) {
        return false;
    }

    bool ok = false;
    AcquireSRWLockShared(&g_state->lock);
    if (g_state->dispLdr.valid && g_state->dispLdr.srv != nullptr && g_state->dispLdr.tex != nullptr) {
        if (outSrv != nullptr) {
            g_state->dispLdr.srv->AddRef();
            *outSrv = g_state->dispLdr.srv;
        }
        if (outTex != nullptr) {
            g_state->dispLdr.tex->AddRef();
            *outTex = g_state->dispLdr.tex;
        }
        outWidth  = g_state->dispLdr.width;
        outHeight = g_state->dispLdr.height;
        ok = true;
    }
    ReleaseSRWLockShared(&g_state->lock);
    return ok;
}

void RegisterUpscalerDelegate(const UpscalerDelegate* delegate) noexcept {
    g_upscalerDelegate.store(delegate, std::memory_order_release);
}

bool IsStage24FgDeferralActive() noexcept {
    return g_deferStage24FgForView0.load(std::memory_order_acquire) &&
           !g_shuttingDown.load(std::memory_order_acquire);
}

bool TryDeferStage24FgTransparent(
    uintptr_t viewAddr,
    uintptr_t drawViewOutAddr) noexcept {
    if (!IsStage24FgDeferralActive()) {
        return false;
    }
    DeferredFgDispatchInfo info{};
    if (!ReadDeferredFgDispatchInfoSeh(viewAddr, drawViewOutAddr, info)) {
        return false;
    }
    AcquireSRWLockExclusive(&g_state->lock);
    const bool canDefer =
        g_state->curRootView.active &&
        g_state->curRootView.viewIndex == 0u &&
        g_state->curRootView.worldViewMode == 0u &&
        !g_state->curRootView.photoModeSsaa;
    if (canDefer) {
        g_state->curRootView.deferredFgValid        = true;
        g_state->curRootView.deferredFgDispatchList = info.dispatchList;
        g_state->curRootView.deferredFgOrigRts20    = info.origRts20;
        g_state->curRootView.deferredFgOrigRts98    = info.origRts98;
        g_state->curRootView.deferredFgOrigDsv      = info.origDsv;
    }
    ReleaseSRWLockExclusive(&g_state->lock);
    return canDefer;
}

void InitTemporalAa() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrWorldOverlayMid, kAddrDrawRootView, kAddrDrawRootViewEnd,
            "WorldRenderer::drawRootView(worldOverlay)", true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrWorldOverlayMid, kSigWorldOverlayMid, sizeof(kSigWorldOverlayMid),
            "WorldRenderer::drawRootView(worldOverlay)")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeCalls, 200);
    const bool okRoot = tx.AddInlineVerified(
        g_drawRootViewHook,
        kAddrDrawRootView,
        kAddrDrawRootViewEnd,
        kSigDrawRootView,
        sizeof(kSigDrawRootView),
        reinterpret_cast<void*>(&Hooked_DrawRootView),
        "TemporalAa::DrawRootView",
        true);
    const bool okFinal = tx.AddInlineVerified(
        g_drawFinalPostHook,
        kAddrDrawFinalPost,
        kAddrDrawFinalPostEnd,
        kSigDrawFinalPost,
        sizeof(kSigDrawFinalPost),
        reinterpret_cast<void*>(&Hooked_DrawFinalPost),
        "TemporalAa::DrawFinalPost",
        true);
    const bool okOverlay = tx.AddMidVerified(
        g_worldOverlayMidHook,
        kAddrWorldOverlayMid,
        kSigWorldOverlayMid,
        sizeof(kSigWorldOverlayMid),
        &OnWorldOverlayMid,
        "TemporalAa::WorldOverlay");

    if (!okRoot || !okFinal || !okOverlay) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    PrecompileHlslShaderAsync(
        "TemporalAa", kHlslFullscreenTriangleUvVs, sizeof(kHlslFullscreenTriangleUvVs) - 1u,
        "FullscreenTriangleUv.hlsl", "VS_FullscreenTriangleUv", "vs_5_0", nullptr, kD3dCompileOptLevel3, false);
    PrecompileHlslShaderAsync(
        "TemporalAa", kHlslCopyPs, sizeof(kHlslCopyPs) - 1u,
        "Copy.hlsl", "PS_Copy", "ps_5_0", nullptr, kD3dCompileOptLevel3, false);

    ru::events::RegisterOnCleanExit(&ShutdownTemporalAa);
    log::Debug("TemporalAa: armed drawRootView/drawFinalPost/worldOverlay hooks.");
}

} // namespace ru::display
