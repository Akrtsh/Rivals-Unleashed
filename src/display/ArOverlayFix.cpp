// SPDX-License-Identifier: MIT
#include "display/ArOverlayFix.h"
#include "display/D3d11Helpers.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/RendererLayout.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <d3d11.h>
#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace ru::display {
namespace {

constexpr uintptr_t kExeScanStart = ru::frostbite::kExeBase;
constexpr uintptr_t kRdataStart   = ru::frostbite::kRdataStart;
constexpr uintptr_t kRdataEnd     = ru::frostbite::kRdataEnd;

// Verified RacingFeatures post-tonemap AR road overlay pass (.pdata + prologue):
// - 0x1406A3980..0x1406A39F6: RacingFeatures::drawAROverlays (called from WorldRenderer::drawView @ 0x1406E2714
//   after resampling into the unscaled output RenderTarget [wrView+0x329C0] with viewport [wrView+0x329D0]).
//   Vanilla RacingFeatures::ctor (0x1406984EF..0x1406984FB) mistakenly copied the ResolutionScale-multiplied
//   G-Buffer viewport [rf+0x40] into [rf+0x50], causing drawJumpArcs (0x1406A4528), drawJunctionDirections
//   (0x1406A4A7C / 0x1406A4D18), and drawStartRegions (0x1406A5E8D -> startRegionVolume 0x1406A57F0) to bind
//   a scaled RSSetViewports (0x14060A25F) against an unscaled RenderTarget & cb2[1] screenSize (0x140609A90).
constexpr uintptr_t kAddrRacingFeaturesDrawArOverlays    = 0x1406A3980ULL;
constexpr uintptr_t kAddrRacingFeaturesDrawArOverlaysEnd = 0x1406A39F6ULL;

// Verified ClientUIScreenRenderEntity::update billboard transform chunk (.pdata 0x14039DEE0..0x14039E64C):
// Two unguarded `1.0f / sqrt(lenSq)` normalizations for UIScreenViewMode == 2 (world-space camera-facing billboards):
// - 0x14039E12D: dir = normalize(camPos - screenPos) in xmm12 (divides by 0 when camPos == screenPos)
// - 0x14039E1C0: right = normalize(cross(dir, up)) in xmm3 (divides by 0 when camera is directly above/below screen, e.g. PhotoMode)
constexpr uintptr_t kAddrUiScreenBillboardBegin     = 0x14039DEE0ULL;
constexpr uintptr_t kAddrUiScreenBillboardEnd       = 0x14039E64CULL;
constexpr uintptr_t kAddrUiScreenBillboardDirNorm   = 0x14039E12DULL;
constexpr uintptr_t kAddrUiScreenBillboardRightNorm = 0x14039E1C0ULL;

// Verified RenderView jitter & matrix refresh routines for post-SMAA-T2x AR overlay de-jitter:
// - 0x1405AF660: RenderView::setJitterOffset (37-byte leaf: writes float2 [rcx+0x40], sets [rcx+0x90] |= 9)
// - 0x1405B22C0..0x1405B278E: RenderView::updateMatrices (rebuilds projection/viewProj matrices from [rcx+0x40])
constexpr uintptr_t kAddrRenderViewSetJitterOffset       = ru::frostbite::render::kAddrRenderViewSetViewportOffset;
constexpr uintptr_t kAddrRenderViewUpdateMatrices        = ru::frostbite::render::kAddrRenderViewUpdateMatrices;
constexpr uintptr_t kAddrRenderViewUpdateMatricesEnd     = 0x1405B278EULL;
constexpr size_t    kOffRenderViewJitterOffset           = ru::frostbite::render::kOffRenderViewViewportOff;
constexpr size_t    kOffRenderViewDirtyFlags             = ru::frostbite::render::kOffRenderViewDirtyFlags;

// Verified RacingFeatures / Dx11RenderContext / Dx11RenderTarget / Dx11Texture offsets for
// on-demand de-jittered SV_Depth resampling when ResolutionScale != 100% detaches scene depth
// ([wrView+0xE8/+0x508], W_int x H_int) from SwapChain default depth ([outputRT+0x68], W_out x H_out):
constexpr uintptr_t kRacingFeaturesViewStride            = 0x37070ULL;
constexpr uintptr_t kOffRfJumpArcsBegin                  = 0x4180ULL;  // +0x00 begin, +0x08 end (0x1406A4499)
constexpr uintptr_t kOffRfJunctionSignsBegin             = 0x4520ULL;  // +0x00 begin, +0x08 end (0x1406A49E3)
constexpr uintptr_t kOffRfJunctionFloorsBegin            = 0x4AC0ULL;  // +0x00 begin, +0x08 end (0x1406A4C89)
constexpr uintptr_t kOffRfStartRegionsBegin              = 0x370A0ULL; // +0x00 begin, +0x08 end (0x1406A5DF2)
constexpr uintptr_t kOffRenderCtxD3dContext              = ru::frostbite::render::kOffDx11CtxD3dContext;    // ID3D11DeviceContext* (0x1405F66D4)
constexpr uintptr_t kOffRenderCtxActiveRt                = ru::frostbite::render::kOffDx11CtxCurrentRt;     // Dx11RenderTarget* (0x1405F668F)
constexpr uintptr_t kOffRenderTargetDsv                  = ru::frostbite::render::kOffDx11RtDsv;    // ID3D11DepthStencilView* (0x14001FBF0)
constexpr uintptr_t kOffDx11TextureSrv                   = ru::frostbite::render::kOffDx11TextureSrv;    // ID3D11ShaderResourceView* (0x1405F649D)

// Frostbite 3 16-byte ShaderViewport ("shaderState/viewport", verified @ 0x14060A1F2..0x14060A254):
struct FrostbiteShaderViewport {
    uint16_t x;      // +0x00
    uint16_t y;      // +0x02
    uint16_t width;  // +0x04
    uint16_t height; // +0x06
    float    minZ;   // +0x08
    float    maxZ;   // +0x0C
};
static_assert(sizeof(FrostbiteShaderViewport) == 0x10, "Wrong FrostbiteShaderViewport size!");

struct SavedArOverlayJitter {
    bool  modified;
    float x;
    float y;
};

struct alignas(16) ArDepthResampleCb {
    float   invOutSize[2];    // (1.0f / W_out, 1.0f / H_out)
    float   srcSize[2];       // (float(W_int), float(H_int))
    float   uvJitterDelta[2]; // (-savedJitter.x, +savedJitter.y)
    int32_t maxSrcTexel[2];   // (int(W_int) - 1, int(H_int) - 1)
};
static_assert(sizeof(ArDepthResampleCb) == 32, "Wrong ArDepthResampleCb size!");

struct ArDepthResampleTargets {
    ID3D11DeviceContext*      d3dCtx;
    ID3D11DepthStencilView*   outDsv;
    ID3D11ShaderResourceView* srcSrv;
};

struct ArDepthResampleResources {
    ID3D11Device*            device  = nullptr; // non-owning identity key
    ID3D11VertexShader*      vs      = nullptr;
    ID3D11PixelShader*       ps      = nullptr;
    ID3D11Buffer*            cb      = nullptr;
    ID3D11DepthStencilState* dsState = nullptr;
    ID3D11RasterizerState*   rsState = nullptr;

    ~ArDepthResampleResources() noexcept {
        SafeRelease(rsState);
        SafeRelease(dsState);
        SafeRelease(cb);
        SafeRelease(ps);
        SafeRelease(vs);
    }

    ArDepthResampleResources() = default;
    ArDepthResampleResources(const ArDepthResampleResources&) = delete;
    ArDepthResampleResources& operator=(const ArDepthResampleResources&) = delete;
};

using FnRenderContextGetViewport     = const FrostbiteShaderViewport*(__fastcall*)(void* renderCtx);
using FnRenderViewSetJitterOffset    = void(__fastcall*)(void* renderView, const float* jitterXY);
using FnRenderViewUpdateMatrices     = void(__fastcall*)(void* renderView);

constexpr const char kArDepthResamplePsHlsl[] = R"HLSL(
cbuffer ArDepthResampleCb : register(b0) {
    float2 invOutSize;
    float2 srcSize;
    float2 uvJitterDelta;
    int2   maxSrcTexel;
};
Texture2D<float> srcDepthTex : register(t0);
float main(float4 pos : SV_Position) : SV_Depth {
    float2 uv = pos.xy * invOutSize + uvJitterDelta;
    int2 tc = clamp(int2(uv * srcSize), int2(0, 0), maxSrcTexel);
    return srcDepthTex.Load(int3(tc, 0));
}
)HLSL";

ru::NoDestruct<SafetyHookInline> g_drawArOverlaysHook{};
ru::NoDestruct<SafetyHookMid>    g_uiBillboardDirNormHook{};
ru::NoDestruct<SafetyHookMid>    g_uiBillboardRightNormHook{};
std::atomic<bool>              g_canCallRenderViewUpdateMatrices{false};
std::atomic<bool>              g_canCallRenderViewSetJitterOffset{false};

SRWLOCK                                                     g_arDepthD3dLock    = SRWLOCK_INIT;
ID3D11Device*                                               g_arDepthDevice     = nullptr;
ru::NoDestruct<std::shared_ptr<const ArDepthResampleResources>> g_arDepthRes{};
bool                                                        g_arDepthInitFailed = false;
std::atomic<uint32_t>          g_activeArOverlayHookCalls{0};
std::atomic<bool>              g_installed{false};
std::atomic<bool>              g_shuttingDownArOverlay{false};
std::atomic<bool>              g_loggedFirstArDepthResample{false};

ru::seh::FaultSite g_syncViewportFault{"ArOverlayFix::SyncViewport"};
ru::seh::FaultSite g_hasOverlaysFault{"ArOverlayFix::HasVisibleOverlays"};
ru::seh::FaultSite g_extractTargetsFault{"ArOverlayFix::ExtractDepthTargets"};
ru::seh::FaultSite g_readJitterFault{"ArOverlayFix::ReadJitter"};
ru::seh::FaultSite g_clearJitterFault{"ArOverlayFix::ClearJitter"};
ru::seh::FaultSite g_restoreJitterFault{"ArOverlayFix::RestoreJitter"};

void SyncRacingFeaturesOverlayViewportSeh(void* racingFeatures, void* renderCtx) noexcept {
    const auto rfAddr  = reinterpret_cast<uintptr_t>(racingFeatures);
    const auto ctxAddr = reinterpret_cast<uintptr_t>(renderCtx);
    if (!ru::seh::IsPlausibleUserPtr(rfAddr) || !ru::seh::IsPlausibleUserPtr(ctxAddr)) {
        return;
    }

    __try {
        // Verify IRenderContext vtable in .rdata (Dx11RenderContext @ 0x1414E51B0, vt[+0x38] = 0x140666DF0 getViewport,
        // same virtual call WorldRenderer::drawDecalVolumes uses @ 0x1406D91A0).
        const uintptr_t ctxVft = *reinterpret_cast<const uintptr_t*>(ctxAddr);
        if (!mem::IsRangeWithin(ctxVft, 0x40ULL, kRdataStart, kRdataEnd)) {
            return;
        }
        const uintptr_t fnGetVpAddr = *reinterpret_cast<const uintptr_t*>(ctxVft + 0x38ULL);
        if (!mem::IsRangeWithin(fnGetVpAddr, 1ULL, kExeScanStart, kRdataStart)) {
            return;
        }

        const FrostbiteShaderViewport* activeVp =
            reinterpret_cast<FnRenderContextGetViewport>(fnGetVpAddr)(renderCtx);
        const auto vpAddr = reinterpret_cast<uintptr_t>(activeVp);
        if (!ru::seh::IsPlausibleUserPtr(vpAddr) ||
            activeVp->width == 0 || activeVp->height == 0) {
            return;
        }

        // Keep [RacingFeatures+0x40] untouched for G-Buffer decalRibbon (0x1406A3B4E), and synchronize
        // [RacingFeatures+0x50] to the unscaled output viewport bound on renderCtx ([wrView+0x329D0]) so
        // RSSetViewports (0x14060A25F) matches the bound output RenderTarget & cb2[1] screenSize (0x140609A90)
        // across all ResolutionScale steps (50%..150%).
        auto* overlayVp = reinterpret_cast<FrostbiteShaderViewport*>(rfAddr + 0x50ULL);
        if (std::memcmp(overlayVp, activeVp, sizeof(FrostbiteShaderViewport)) != 0) {
            std::memcpy(overlayVp, activeVp, sizeof(FrostbiteShaderViewport));
        }
    } __except (ru::seh::RecordFaultFilter(g_syncViewportFault, GetExceptionCode())) {
    }
}

bool HasAnyVisibleArOverlaysSeh(void* racingFeatures, uint32_t viewIndex) noexcept {
    if (viewIndex >= 2U) {
        return true; // Safe fallback for unexpected view index
    }
    const auto rfAddr = reinterpret_cast<uintptr_t>(racingFeatures);
    if (!ru::seh::IsPlausibleUserPtr(rfAddr)) {
        return true;
    }

    __try {
        const uintptr_t viewBase = rfAddr + static_cast<uintptr_t>(viewIndex) * kRacingFeaturesViewStride;
        static constexpr uintptr_t kVectorOffsets[4] = {
            kOffRfJumpArcsBegin,
            kOffRfJunctionSignsBegin,
            kOffRfJunctionFloorsBegin,
            kOffRfStartRegionsBegin,
        };
        for (const uintptr_t off : kVectorOffsets) {
            const uintptr_t vecBegin = *reinterpret_cast<const uintptr_t*>(viewBase + off);
            const uintptr_t vecEnd   = *reinterpret_cast<const uintptr_t*>(viewBase + off + sizeof(uintptr_t));
            if (vecBegin != vecEnd) {
                return true;
            }
        }
        return false;
    } __except (ru::seh::RecordFaultFilter(g_hasOverlaysFault, GetExceptionCode())) {
        return true; // Safe fallback on SEH fault
    }
}

bool ExtractArDepthResampleTargetsSeh(
    void* renderCtx,
    void* depthTexture,
    ArDepthResampleTargets* outTargets) noexcept {
    outTargets->d3dCtx = nullptr;
    outTargets->outDsv = nullptr;
    outTargets->srcSrv = nullptr;

    const auto ctxAddr = reinterpret_cast<uintptr_t>(renderCtx);
    const auto texAddr = reinterpret_cast<uintptr_t>(depthTexture);
    if (!ru::seh::IsPlausibleUserPtr(ctxAddr) || !ru::seh::IsPlausibleUserPtr(texAddr)) {
        return false;
    }

    __try {
        const uintptr_t ctxVft = *reinterpret_cast<const uintptr_t*>(ctxAddr);
        if (!mem::IsRangeWithin(ctxVft, 0x40ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffRenderCtxD3dContext);
        const uintptr_t outRtAddr = *reinterpret_cast<const uintptr_t*>(ctxAddr + kOffRenderCtxActiveRt);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) ||
            !ru::seh::IsPlausibleUserPtr(outRtAddr)) {
            return false;
        }

        const uintptr_t outRtVft = *reinterpret_cast<const uintptr_t*>(outRtAddr);
        if (!mem::IsRangeWithin(outRtVft, 0x30ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* outDsv = *reinterpret_cast<ID3D11DepthStencilView* const*>(outRtAddr + kOffRenderTargetDsv);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(outDsv))) {
            return false;
        }

        const uintptr_t texVft = *reinterpret_cast<const uintptr_t*>(texAddr);
        if (!mem::IsRangeWithin(texVft, 0x30ULL, kRdataStart, kRdataEnd)) {
            return false;
        }

        auto* srcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(texAddr + kOffDx11TextureSrv);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcSrv))) {
            return false;
        }

        outTargets->d3dCtx = d3dCtx;
        outTargets->outDsv = outDsv;
        outTargets->srcSrv = srcSrv;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_extractTargetsFault, GetExceptionCode())) {
        outTargets->d3dCtx = nullptr;
        outTargets->outDsv = nullptr;
        outTargets->srcSrv = nullptr;
        return false;
    }
}

std::shared_ptr<const ArDepthResampleResources> AcquireArDepthResampleResources(ID3D11Device* device) noexcept {
    if (!device || g_shuttingDownArOverlay.load(std::memory_order_acquire)) {
        return nullptr;
    }

    {
        ru::SrwSharedLock lock(g_arDepthD3dLock);
        if (g_arDepthDevice == device) {
            return *g_arDepthRes;
        }
    }

    std::shared_ptr<const ArDepthResampleResources> stale;
    ru::SrwExclusiveLock lock(g_arDepthD3dLock);
    if (g_shuttingDownArOverlay.load(std::memory_order_acquire)) {
        return nullptr;
    }
    if (g_arDepthDevice == device && *g_arDepthRes) {
        return *g_arDepthRes;
    }
    if (g_arDepthInitFailed && g_arDepthDevice == device) {
        return nullptr;
    }

    stale = std::move(*g_arDepthRes);
    g_arDepthDevice     = device;
    g_arDepthInitFailed = false;

    auto res = std::make_shared<ArDepthResampleResources>();
    res->device = device;
    const bool ok =
        CompileAndCreateVertexShader(
            device, "ArOverlayFix",
            kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1u,
            "FullscreenTriangle.hlsl", "VS_FullscreenTriangle",
            res->vs) &&
        CompileAndCreatePixelShader(
            device, "ArOverlayFix",
            kArDepthResamplePsHlsl, sizeof(kArDepthResamplePsHlsl) - 1u,
            "ArDepthResamplePS.hlsl", "main",
            res->ps) &&
        CreateDynamicConstantBuffer(device, sizeof(ArDepthResampleCb), res->cb) &&
        CreateDepthStencilState(device, true, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_ALWAYS, res->dsState) &&
        CreateCullNoneRasterizerState(device, true, res->rsState);

    if (!ok) {
        g_arDepthInitFailed = true;
        return nullptr;
    }

    *g_arDepthRes = res;
    log::Debug("ArOverlayFix: compiled on-demand de-jittered AR SV_Depth resample shaders (vs_5_0 + ps_5_0).");
    return res;
}

void ResampleArDepthBuffer(
    void* renderCtx,
    void* depthTexture,
    const SavedArOverlayJitter& savedJitter,
    bool allowSameSizeJitterResample) noexcept {
    if (g_shuttingDownArOverlay.load(std::memory_order_acquire)) {
        return;
    }

    ArDepthResampleTargets targets{};
    if (!ExtractArDepthResampleTargetsSeh(renderCtx, depthTexture, &targets)) {
        return;
    }

    ID3D11Resource* dstRes = nullptr;
    ID3D11Resource* srcRes = nullptr;
    targets.outDsv->GetResource(&dstRes);
    targets.srcSrv->GetResource(&srcRes);

    // Early-out if either resource is missing or aliased (zero simultaneous SRV+DSV hazard;
    // also handles ResolutionScale == 100% with ReadOnlyDepthEnable != 0).
    if (!dstRes || !srcRes || dstRes == srcRes) {
        SafeRelease(dstRes);
        SafeRelease(srcRes);
        return;
    }

    D3D11_TEXTURE2D_DESC dstDesc{};
    D3D11_TEXTURE2D_DESC srcDesc{};
    const bool gotDescs = QueryTexture2DDesc(dstRes, dstDesc) && QueryTexture2DDesc(srcRes, srcDesc);
    dstRes->Release();
    srcRes->Release();
    if (!gotDescs) {
        return;
    }

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    targets.outDsv->GetDesc(&dsvDesc);

    const uint32_t dstW = dstDesc.Width;
    const uint32_t dstH = dstDesc.Height;
    const uint32_t srcW = srcDesc.Width;
    const uint32_t srcH = srcDesc.Height;

    if (dstW == 0U || dstH == 0U || srcW == 0U || srcH == 0U ||
        srcDesc.SampleDesc.Count != 1U || dstDesc.SampleDesc.Count != 1U ||
        (dsvDesc.Flags & D3D11_DSV_READ_ONLY_DEPTH) != 0U ||
        (srcW == dstW && srcH == dstH && (!allowSameSizeJitterResample || !savedJitter.modified))) {
        return;
    }

    ID3D11DeviceContext* d3dCtx = targets.d3dCtx;
    ID3D11Device* d3dDev = nullptr;
    d3dCtx->GetDevice(&d3dDev);
    if (!d3dDev) {
        return;
    }

    const std::shared_ptr<const ArDepthResampleResources> res = AcquireArDepthResampleResources(d3dDev);
    d3dDev->Release();
    if (!res) {
        return;
    }

    // Upload cb0 before touching any D3D11 pipeline state so a failed Map leaves context untouched.
    ArDepthResampleCb cbData{};
    cbData.invOutSize[0]    = 1.0f / static_cast<float>(dstW);
    cbData.invOutSize[1]    = 1.0f / static_cast<float>(dstH);
    cbData.srcSize[0]       = static_cast<float>(srcW);
    cbData.srcSize[1]       = static_cast<float>(srcH);
    cbData.uvJitterDelta[0] = savedJitter.modified ? -savedJitter.x : 0.0f;
    cbData.uvJitterDelta[1] = savedJitter.modified ? +savedJitter.y : 0.0f;
    cbData.maxSrcTexel[0]   = static_cast<int32_t>(srcW) - 1;
    cbData.maxSrcTexel[1]   = static_cast<int32_t>(srcH) - 1;
    if (!UpdateDynamicConstantBuffer(d3dCtx, res->cb, cbData)) {
        return;
    }

    {
        ScopedD3dState<SavedGraphicsState<D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, 16u, 0u, 1u>> saved(d3dCtx);

        // Clear all 16 PS SRV slots before binding outDsv to eliminate any DSV/SRV hazard.
        ID3D11ShaderResourceView* const nullSrvs[16]{};
        d3dCtx->PSSetShaderResources(0, 16, nullSrvs);
        d3dCtx->OMSetRenderTargets(0, nullptr, targets.outDsv);
        d3dCtx->OMSetDepthStencilState(res->dsState, 0U);
        d3dCtx->RSSetState(res->rsState);

        const D3D11_VIEWPORT dstFullVp = MakeViewport(dstW, dstH);
        d3dCtx->RSSetViewports(1, &dstFullVp);
        d3dCtx->IASetInputLayout(nullptr);
        d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3dCtx->VSSetShader(res->vs, nullptr, 0);
        d3dCtx->PSSetShader(res->ps, nullptr, 0);
        d3dCtx->GSSetShader(nullptr, nullptr, 0);
        d3dCtx->HSSetShader(nullptr, nullptr, 0);
        d3dCtx->DSSetShader(nullptr, nullptr, 0);
        d3dCtx->PSSetConstantBuffers(0, 1, &res->cb);
        d3dCtx->PSSetShaderResources(0, 1, &targets.srcSrv);

        d3dCtx->Draw(3, 0);
    }

    if (!g_loggedFirstArDepthResample.exchange(true, std::memory_order_relaxed)) {
        log::Debug(
            "ArOverlayFix: AR SV_Depth resample pass active (%ux%u -> %ux%u, jitter=%d).",
            srcW,
            srcH,
            dstW,
            dstH,
            savedJitter.modified ? 1 : 0);
    }
}

void ReadArOverlayJitterSeh(void* renderView, SavedArOverlayJitter* outSaved) noexcept {
    outSaved->modified = false;
    outSaved->x        = 0.0f;
    outSaved->y        = 0.0f;

    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (!ru::seh::IsPlausibleUserPtr(rvAddr)) {
        return;
    }

    __try {
        const float jx = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset);
        const float jy = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float));
        if ((jx == jx && jy == jy) && (jx != 0.0f || jy != 0.0f)) {
            outSaved->x        = jx;
            outSaved->y        = jy;
            outSaved->modified = true;
        }
    } __except (ru::seh::RecordFaultFilter(g_readJitterFault, GetExceptionCode())) {
    }
}

void ClearArOverlayJitterSeh(void* renderView, SavedArOverlayJitter* outSaved) noexcept {
    outSaved->modified = false;
    outSaved->x        = 0.0f;
    outSaved->y        = 0.0f;

    if (!g_canCallRenderViewUpdateMatrices.load(std::memory_order_acquire)) {
        return;
    }
    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (!ru::seh::IsPlausibleUserPtr(rvAddr)) {
        return;
    }

    __try {
        const float savedX = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset);
        const float savedY = *reinterpret_cast<const float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float));
        if (savedX == 0.0f && savedY == 0.0f) {
            return;
        }

        outSaved->x = savedX;
        outSaved->y = savedY;

        const float zeroJitter[2] = {0.0f, 0.0f};
        if (g_canCallRenderViewSetJitterOffset.load(std::memory_order_acquire)) {
            reinterpret_cast<FnRenderViewSetJitterOffset>(kAddrRenderViewSetJitterOffset)(renderView, zeroJitter);
        } else {
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset)                 = 0.0f;
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float)) = 0.0f;
            *reinterpret_cast<uint32_t*>(rvAddr + kOffRenderViewDirtyFlags) |= 9U;
        }
        reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices)(renderView);
        outSaved->modified = true;
    } __except (ru::seh::RecordFaultFilter(g_clearJitterFault, GetExceptionCode())) {
    }
}

void RestoreArOverlayJitterSeh(void* renderView, const SavedArOverlayJitter* saved) noexcept {
    if (!saved || !saved->modified ||
        !g_canCallRenderViewUpdateMatrices.load(std::memory_order_acquire)) {
        return;
    }
    const auto rvAddr = reinterpret_cast<uintptr_t>(renderView);
    if (!ru::seh::IsPlausibleUserPtr(rvAddr)) {
        return;
    }

    __try {
        const float origJitter[2] = {saved->x, saved->y};
        if (g_canCallRenderViewSetJitterOffset.load(std::memory_order_acquire)) {
            reinterpret_cast<FnRenderViewSetJitterOffset>(kAddrRenderViewSetJitterOffset)(renderView, origJitter);
        } else {
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset)                 = saved->x;
            *reinterpret_cast<float*>(rvAddr + kOffRenderViewJitterOffset + sizeof(float)) = saved->y;
            *reinterpret_cast<uint32_t*>(rvAddr + kOffRenderViewDirtyFlags) |= 9U;
        }
        reinterpret_cast<FnRenderViewUpdateMatrices>(kAddrRenderViewUpdateMatrices)(renderView);
    } __except (ru::seh::RecordFaultFilter(g_restoreJitterFault, GetExceptionCode())) {
    }
}

void __fastcall Hooked_RacingFeaturesDrawArOverlays(
    void* self,
    void* renderCtx,
    uint32_t viewIndex,
    void* renderView,
    void* depthTexture) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeArOverlayHookCalls);

    if (ru::state::IsPhotoModeActive()) {
        return;
    }

    // Step 1: Keep [RacingFeatures+0x50] synchronized with the output viewport on renderCtx.
    SyncRacingFeaturesOverlayViewportSeh(self, renderCtx);

    // Step 2: Check whether any RacingFeatures road AR overlays are queued for this view.
    const bool hasVisibleAr = HasAnyVisibleArOverlaysSeh(self, viewIndex);
    if (!hasVisibleAr) {
        // Even with 0 RacingFeatures road overlays, UISystem::render (slot 3 at 0x1402A6E00)
        // depth-tests 3D native UICppScreen/RaceUIScreen AR HUD widgets (enemy health bars, heat tags,
        // CHECKPOINT markers) against main view's [outputRT+0x68] ([screen+0xC0]). Keep it live every
        // main-view frame whenever ResolutionScale != 100% without rebuilding currView matrices.
        if (viewIndex == 0U) {
            SavedArOverlayJitter readOnlyJitter{false, 0.0f, 0.0f};
            ReadArOverlayJitterSeh(renderView, &readOnlyJitter);
            ResampleArDepthBuffer(renderCtx, depthTexture, readOnlyJitter, /*allowSameSizeJitterResample=*/false);
        }
        if (*g_drawArOverlaysHook) {
            g_drawArOverlaysHook->call<void>(
                self, renderCtx, viewIndex, renderView, depthTexture);
        }
        return;
    }

    // Step 3: Temporarily clear SMAA T2x sub-pixel jitter on currView so 3D AR overlays do not jitter.
    SavedArOverlayJitter savedJitter{false, 0.0f, 0.0f};
    ClearArOverlayJitterSeh(renderView, &savedJitter);

    // Step 4-6: Populate [outputRT+0x68] (W_out x H_out DSV) with live de-jittered scene depth from
    // depthTexture (W_int x H_int) whenever ResolutionScale != 100% detached scene depth (or T2x jitter).
    ResampleArDepthBuffer(renderCtx, depthTexture, savedJitter, /*allowSameSizeJitterResample=*/true);

    // Step 7: Execute original AR overlay pass and restore currView jitter.
    if (*g_drawArOverlaysHook) {
        g_drawArOverlaysHook->call<void>(
            self, renderCtx, viewIndex, renderView, depthTexture);
    }
    if (savedJitter.modified) {
        RestoreArOverlayJitterSeh(renderView, &savedJitter);
    }
}

void OnUiBillboardDirNormMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeArOverlayHookCalls);
    const float lenSq = ctx.xmm2.f32[0];
    if (!(lenSq > 1e-12f)) {
        ctx.xmm12.f32[0] = 0.0f;
        ctx.xmm12.f32[1] = 0.0f;
        ctx.xmm12.f32[2] = 1.0f;
        ctx.xmm12.f32[3] = 0.0f;
        ctx.xmm2.f32[0]  = 1.0f;
    }
}

void OnUiBillboardRightNormMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeArOverlayHookCalls);
    const float lenSq = ctx.xmm2.f32[0];
    if (!(lenSq > 1e-12f)) {
        ctx.xmm3.f32[0] = 1.0f;
        ctx.xmm3.f32[1] = 0.0f;
        ctx.xmm3.f32[2] = 0.0f;
        ctx.xmm3.f32[3] = 0.0f;
        ctx.xmm2.f32[0] = 1.0f;
    }
}

void InstallUiBillboardNanGuard() {
    static constexpr uint8_t kSigDirNorm[18] = {
        0xF3, 0x0F, 0x51, 0xC2,                         // sqrtss xmm0, xmm2
        0xF3, 0x0F, 0x10, 0x54, 0x24, 0x30,             // movss xmm2, [rsp+0x30]
        0xC7, 0x44, 0x24, 0x30, 0x00, 0x00, 0x00, 0x00, // mov dword ptr [rsp+0x30], 0
    };
    static constexpr uint8_t kSigRightNorm[15] = {
        0xF3, 0x0F, 0x51, 0xC2,                         // sqrtss xmm0, xmm2
        0x66, 0x0F, 0x70, 0xD6, 0x51,                   // pshufd xmm2, xmm6, 0x51
        0x66, 0x44, 0x0F, 0x70, 0xD2, 0x55,             // pshufd xmm10, xmm2, 0x55
    };

    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrUiScreenBillboardDirNorm,
            kAddrUiScreenBillboardBegin,
            kAddrUiScreenBillboardEnd,
            "ClientUIScreenRenderEntity::update",
            true)) {
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeArOverlayHookCalls, 200);
    if (tx.AddMidVerified(
            g_uiBillboardDirNormHook,
            kAddrUiScreenBillboardDirNorm,
            kSigDirNorm,
            sizeof(kSigDirNorm),
            &OnUiBillboardDirNormMid,
            "ClientUIScreenRenderEntity::billboardDirNorm") &&
        tx.AddMidVerified(
            g_uiBillboardRightNormHook,
            kAddrUiScreenBillboardRightNorm,
            kSigRightNorm,
            sizeof(kSigRightNorm),
            &OnUiBillboardRightNormMid,
            "ClientUIScreenRenderEntity::billboardRightNorm")) {
        tx.Commit();
        log::Debug("ArOverlayFix: ClientUIScreenRenderEntity 3D billboard 1/sqrt(0) NaN guards installed.");
    } else {
        tx.Rollback();
        log::Warn("ArOverlayFix: ClientUIScreenRenderEntity billboard NaN guard verification failed; rolled back.");
    }
}

void ShutdownArOverlayFix() noexcept {
    if (g_shuttingDownArOverlay.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!ru::hooks::DrainActiveCalls(g_activeArOverlayHookCalls, 200)) {
        log::Warn("ArOverlayFix: active hook calls did not drain within 200 ms; retaining D3D11 resources.");
        return;
    }
    std::shared_ptr<const ArDepthResampleResources> stale;
    {
        ru::SrwExclusiveLock lock(g_arDepthD3dLock);
        stale = std::move(*g_arDepthRes);
        g_arDepthDevice     = nullptr;
        g_arDepthInitFailed = false;
    }
}

} // namespace

void InstallArOverlayFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    // Verified 16-byte prologue of RenderView::updateMatrices (0x1405B22C0..0x1405B278E, matching SmaaT2xFix.cpp):
    static constexpr uint8_t kSigRenderViewUpdateMatrices[16] = {
        0x48, 0x8B, 0xC4,                         // mov rax, rsp
        0x53,                                     // push rbx
        0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, // sub rsp, 0x130
        0x0F, 0x29, 0x70, 0xE8,                   // movaps [rax-0x18], xmm6
        0x0F,                                     // movaps [rax-0x28], xmm7 (prefix)
    };
    const bool okUpdateMatrices = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrRenderViewUpdateMatrices,
        kAddrRenderViewUpdateMatricesEnd,
        kSigRenderViewUpdateMatrices,
        sizeof(kSigRenderViewUpdateMatrices),
        "ArOverlayFix::RenderViewUpdateMatrices",
        true);
    g_canCallRenderViewUpdateMatrices.store(okUpdateMatrices, std::memory_order_release);

    const bool okSetJitterOffset = ru::hooks::VerifyPrologueBytes(
        kAddrRenderViewSetJitterOffset,
        ru::frostbite::render::kSigRenderViewSetViewportOffset,
        sizeof(ru::frostbite::render::kSigRenderViewSetViewportOffset),
        "ArOverlayFix::RenderViewSetJitterOffset");
    g_canCallRenderViewSetJitterOffset.store(okSetJitterOffset, std::memory_order_release);

    // Verified 20-byte prologue at 0x1406A3980..0x1406A3994:
    //   48 89 5C 24 08  mov [rsp+0x08], rbx
    //   48 89 6C 24 10  mov [rsp+0x10], rbp
    //   48 89 74 24 18  mov [rsp+0x18], rsi
    //   48 89 7C 24 20  mov [rsp+0x20], rdi
    static constexpr uint8_t kSigRacingFeaturesDrawArOverlays[20] = {
        0x48, 0x89, 0x5C, 0x24, 0x08,
        0x48, 0x89, 0x6C, 0x24, 0x10,
        0x48, 0x89, 0x74, 0x24, 0x18,
        0x48, 0x89, 0x7C, 0x24, 0x20,
    };

    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrRacingFeaturesDrawArOverlays,
            kAddrRacingFeaturesDrawArOverlaysEnd,
            kSigRacingFeaturesDrawArOverlays,
            sizeof(kSigRacingFeaturesDrawArOverlays),
            "ArOverlayFix::RacingFeaturesDrawArOverlays",
            true)) {
        log::Warn("ArOverlayFix: .pdata or prologue mismatch on RacingFeatures::drawAROverlays (0x%llX); skipping hook.",
                  static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays));
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDownArOverlay.store(false, std::memory_order_release);
    if (!ru::hooks::InstallInlineHook(
            g_drawArOverlaysHook,
            kAddrRacingFeaturesDrawArOverlays,
            reinterpret_cast<void*>(&Hooked_RacingFeaturesDrawArOverlays),
            "RacingFeatures::drawAROverlays")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    ru::events::RegisterOnCleanExit(&ShutdownArOverlayFix);

    log::Debug(
        "ArOverlayFix: armed RacingFeatures::drawAROverlays viewport sync, AR de-jitter & SV_Depth resample hook @ 0x%llX..0x%llX (updateMatrices=%d, setJitterOffset=%d).",
        static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlays),
        static_cast<unsigned long long>(kAddrRacingFeaturesDrawArOverlaysEnd),
        okUpdateMatrices ? 1 : 0,
        okSetJitterOffset ? 1 : 0);

    const Config& cfg = Config::Get();
    const bool arHighPrio = (cfg.resolutionScale != 100 || cfg.antiAliasing == AntiAliasingMode::SmaaT2x);
    PrecompileHlslShaderAsync("ArOverlayFix", kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1u,
                              "FullscreenTriangle.hlsl", "VS_FullscreenTriangle", "vs_5_0", nullptr, kD3dCompileOptLevel3, arHighPrio);
    PrecompileHlslShaderAsync("ArOverlayFix", kArDepthResamplePsHlsl, sizeof(kArDepthResamplePsHlsl) - 1,
                              "ArDepthResamplePS.hlsl", "main", "ps_5_0", nullptr, kD3dCompileOptLevel3, arHighPrio);

    InstallUiBillboardNanGuard();
}

} // namespace ru::display
