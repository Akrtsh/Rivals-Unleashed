// SPDX-License-Identifier: MIT
#include "display/passes/Tonemapper.h"
#include "display/rhi/D3d11Helpers.h"
#include "display/world/HudScalingFix.h"
#include "shaders/CommonShaders.h"
#include "shaders/PassShaders.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/RendererLayout.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <d3d11.h>
#include <intrin.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

constexpr uintptr_t kRdataStart = ru::frostbite::kRdataStart;
constexpr uintptr_t kRdataEnd   = ru::frostbite::kRdataEnd;

// PostProcessSystem::drawTonemap (0x1405CE8B0..0x1405CF21A)
//   void __fastcall drawTonemap(void* ppDrawCtx, const void* tonemapParams)
constexpr uintptr_t kAddrDrawTonemap             = ru::frostbite::render::kAddrDrawTonemapBegin;
constexpr uintptr_t kAddrDrawTonemapEnd          = ru::frostbite::render::kAddrDrawTonemapEnd;
constexpr uintptr_t kAddrDrawFinalPostTonemapRet = 0x1405C4F45ULL;

constexpr uint8_t kSigDrawTonemap[16] = {
    0x48, 0x8B, 0xC4,       // mov rax, rsp
    0x48, 0x89, 0x58, 0x18, // mov qword ptr [rax + 0x18], rbx
    0x55,                   // push rbp
    0x56,                   // push rsi
    0x57,                   // push rdi
    0x41, 0x56,             // push r14
    0x41, 0x57,             // push r15
    0x48, 0x8D,             // lea rbp, [rax - 0x168] (first 2 bytes)
};

// Verified Frostbite PostProcessDrawContext / Dx11RenderContext / Dx11Texture offsets:
constexpr uintptr_t kOffPpDrawCtxInvWidth      = 0x0010ULL; // float 1/W
constexpr uintptr_t kOffPpDrawCtxViewport      = 0x0020ULL; // float[4]: x, y, w, h
constexpr uintptr_t kOffPpDrawCtxRenderContext = ru::frostbite::render::kOffPpDrawCtxRenderContext; // Dx11RenderContext*
constexpr uintptr_t kOffDx11CtxD3dContext      = ru::frostbite::render::kOffDx11CtxD3dContext; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCurrentRt       = ru::frostbite::render::kOffDx11CtxCurrentRt; // Dx11RenderTarget*
constexpr uintptr_t kOffDx11RtRtv0             = ru::frostbite::render::kOffDx11RtRtv0; // ID3D11RenderTargetView* rtv[0]
constexpr uintptr_t kOffDx11TextureSrv         = ru::frostbite::render::kOffDx11TextureSrv; // ID3D11ShaderResourceView* m_srv

// Verified TonemapParams offsets (0x140 bytes, ctor 0x1405B71F0, consumer 0x1405CE8B0):
constexpr uintptr_t kOffTmMainTexture          = 0x0000ULL; // Dx11Texture*
constexpr uintptr_t kOffTmBloomTexture         = 0x0008ULL; // Dx11Texture*
constexpr uintptr_t kOffTmBloomScale           = 0x0010ULL; // float[3]
constexpr uintptr_t kOffTmColorScale           = 0x0030ULL; // float
constexpr uintptr_t kOffTmVignetteScale        = 0x0034ULL; // float[2]
constexpr uintptr_t kOffTmVignetteExponent     = 0x003CULL; // float
constexpr uintptr_t kOffTmVignetteOpacity      = 0x004CULL; // float (vignetteColor.w)
constexpr uintptr_t kOffTmTonemapMethod        = 0x0090ULL; // int32_t (0=Linear,1=Filmic,2=FilmicNeutral)
constexpr uintptr_t kOffTmChromoScale          = 0x0094ULL; // float
constexpr uintptr_t kOffTmChromoOffset         = 0x0098ULL; // float
constexpr uintptr_t kOffTmFilmGrainTexture     = 0x00D0ULL; // Dx11Texture*
constexpr uintptr_t kOffTmColorGradingTexture  = 0x00D8ULL; // Dx11Texture* (32^3 3D LUT)
constexpr uintptr_t kOffTmFilmGrainColorScale  = 0x00E0ULL; // float[3]
constexpr uintptr_t kOffTmFilmGrainScaleOffset = 0x00F0ULL; // float[4]
constexpr uintptr_t kOffTmFilmGrainLinear      = 0x0100ULL; // uint8_t
constexpr uintptr_t kOffTmDistortionTexture    = 0x0108ULL; // Dx11Texture*
constexpr uintptr_t kOffTmDistortionScaleOff   = 0x0110ULL; // float[4]
constexpr uintptr_t kOffTmIronsightsDofEnable  = 0x0128ULL; // uint8_t
constexpr uintptr_t kOffTmIronsightsDofTex     = 0x0130ULL; // Dx11Texture*
constexpr uintptr_t kOffTmIronsightsDofFade    = 0x0138ULL; // float
constexpr uintptr_t kOffTmIronsightsHdrComp    = 0x013CULL; // float

constexpr uint32_t kFlagBloom         = 1U << 0;
constexpr uint32_t kFlagColorGrading  = 1U << 1;
constexpr uint32_t kFlagFilmGrain     = 1U << 2;
constexpr uint32_t kFlagChromo        = 1U << 3;
constexpr uint32_t kFlagDistortion    = 1U << 4;
constexpr uint32_t kFlagIronsightsDof = 1U << 5;

// Fused 64x64x64 3D LUT dimensions and log2 shaper parameters.
// Exact analytic GT7 / AgX + Frostbite's 32^3 color grading LUT are fused in a CS pass
// (~7-8 us on rebuild, 0 us cached), leaving the fullscreen PS at ~25 DXBC slots and 3 SFU ops.
constexpr uint32_t kFusedLutDim  = 64U;
constexpr float    kGt7ShaperEps = 0.0025f;
constexpr float    kAgxShaperEps = 0.0020f;
constexpr float    kShaperHMax   = 16.0f;

// ============================================================================
// Constant Buffers & HLSL Shaders (Fused 64^3 3D LUT GT7 / AgX Combine Pass)
// ============================================================================

struct alignas(16) TonemapCombineCB {
    float    bloomScale[3]{};
    float    colorScale = 1.0f;

    float    vignetteScaleOffset[4]{};

    float    shaperParams[4]{}; // x = eps, y = hMax, z = coordScale, w = coordBias

    float    vignetteInvExp = 1.0f;
    float    chromoScale    = 0.0f;
    float    chromoOffsetU  = 0.0f;
    uint32_t flags          = 0U;

    float    distortionScaleOffset[4]{};

    float    ironsightsFade       = 0.0f;
    float    ironsightsInvHdrComp = 1.0f;
    float    pad0                 = 0.0f;
    float    pad1                 = 0.0f;

    float    filmGrainColorScale[3]{};
    float    pad2 = 0.0f;

    float    filmGrainScaleOffset[4]{};
};
static_assert(sizeof(TonemapCombineCB) == 128, "TonemapCombineCB size mismatch");

struct alignas(16) TonemapBakeCB {
    uint32_t lutDim          = kFusedLutDim;
    uint32_t useColorGrading = 1U;
    float    shaperEps       = kGt7ShaperEps;
    float    logLo           = 0.0f;

    float    logSpan = 1.0f;
    float    pad[3]{};
};
static_assert(sizeof(TonemapBakeCB) == 32, "TonemapBakeCB size mismatch");

// ============================================================================
// Persistent Hook & D3D11 State (Zero thread_local, Zero std::mutex)
// ============================================================================

ru::NoDestruct<SafetyHookInline> g_drawTonemapHook{};
std::atomic<bool>                g_installed{false};
std::atomic<bool>                g_shuttingDown{false};
std::atomic<uint32_t>            g_activeHookCalls{0};

std::atomic<int>      g_globalMode{static_cast<int>(TonemapperMode::Default)};
std::atomic<int>      g_photoModeOverride{static_cast<int>(TonemapperOverride::None)};
std::atomic<bool>     g_colorGradingTrackerActive{false};
std::atomic<uint64_t> g_colorGradingLutGen{1ULL};

ru::seh::FaultSite g_sehFaultSite{"Tonemapper::ExtractInputs"};

struct TonemapPipeline {
    uint64_t                   epoch         = 0ULL;
    DXGI_FORMAT                fusedLutFmt   = DXGI_FORMAT_UNKNOWN;
    ID3D11VertexShader*        vs            = nullptr;
    ID3D11ComputeShader*       csBakeGt7     = nullptr;
    ID3D11ComputeShader*       csBakeAgx     = nullptr;
    ID3D11PixelShader*         psFusedFast07 = nullptr;
    ID3D11PixelShader*         psFusedUber   = nullptr;
    ID3D11Buffer*              cb0           = nullptr;
    ID3D11Buffer*              cbBake        = nullptr;
    ID3D11Texture3D*           fusedLutTex   = nullptr;
    ID3D11ShaderResourceView*  fusedLutSrv   = nullptr;
    ID3D11UnorderedAccessView* fusedLutUav   = nullptr;
    ID3D11SamplerState*        pointClamp    = nullptr;
    ID3D11SamplerState*        linearClamp   = nullptr;
    ID3D11SamplerState*        pointWrap     = nullptr;
    ID3D11SamplerState*        linearWrap    = nullptr;
    FullscreenPassStates       passStates{};

    ~TonemapPipeline() noexcept {
        passStates.Release();
        SafeRelease(linearWrap);
        SafeRelease(pointWrap);
        SafeRelease(linearClamp);
        SafeRelease(pointClamp);
        SafeRelease(fusedLutUav);
        SafeRelease(fusedLutSrv);
        SafeRelease(fusedLutTex);
        SafeRelease(cbBake);
        SafeRelease(cb0);
        SafeRelease(psFusedUber);
        SafeRelease(psFusedFast07);
        SafeRelease(csBakeAgx);
        SafeRelease(csBakeGt7);
        SafeRelease(vs);
    }

    TonemapPipeline() = default;
    TonemapPipeline(const TonemapPipeline&) = delete;
    TonemapPipeline& operator=(const TonemapPipeline&) = delete;
};

SRWLOCK                                          g_d3dLock       = SRWLOCK_INIT;
ID3D11Device*                                    g_device        = nullptr;
bool                                             g_compileFailed = false;
uint64_t                                         g_resourceEpoch = 0ULL;
ru::NoDestruct<std::shared_ptr<const TonemapPipeline>> g_pipeline{};

// Protected by g_d3dLock: tracks what is currently baked into g_pipeline->fusedLutTex.
bool                      g_cachedLutValid    = false;
TonemapperMode            g_cachedLutMode     = TonemapperMode::Default;
ID3D11ShaderResourceView* g_cachedColorLutSrv = nullptr;
uint64_t                  g_cachedColorLutGen = 0ULL;

std::atomic<int> g_lastLoggedActiveMode{-1};

void InvalidatePipelineLocked(std::shared_ptr<const TonemapPipeline>& outStale) noexcept {
    outStale = std::move(*g_pipeline);
    g_device            = nullptr;
    g_cachedLutValid    = false;
    g_cachedLutMode     = TonemapperMode::Default;
    g_cachedColorLutSrv = nullptr;
    g_cachedColorLutGen = 0ULL;
    ++g_resourceEpoch;
}

bool TryCreateFusedLut3D(ID3D11Device* device, DXGI_FORMAT fmt, TonemapPipeline& p) noexcept {
    D3D11_TEXTURE3D_DESC td{};
    td.Width     = kFusedLutDim;
    td.Height    = kFusedLutDim;
    td.Depth     = kFusedLutDim;
    td.MipLevels = 1;
    td.Format    = fmt;
    td.Usage     = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    ID3D11Texture3D* tex = nullptr;
    if (FAILED(device->CreateTexture3D(&td, nullptr, &tex)) || !tex) {
        return false;
    }
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(device->CreateShaderResourceView(tex, nullptr, &srv)) || !srv) {
        SafeRelease(tex);
        return false;
    }
    ID3D11UnorderedAccessView* uav = nullptr;
    if (FAILED(device->CreateUnorderedAccessView(tex, nullptr, &uav)) || !uav) {
        SafeRelease(srv);
        SafeRelease(tex);
        return false;
    }
    p.fusedLutTex = tex;
    p.fusedLutSrv = srv;
    p.fusedLutUav = uav;
    p.fusedLutFmt = fmt;
    return true;
}

bool CreateWrapSampler(ID3D11Device* device, bool linear, ID3D11SamplerState*& out) noexcept {
    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD         = 0.0f;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    return SUCCEEDED(device->CreateSamplerState(&sd, &out)) && out != nullptr;
}

std::shared_ptr<const TonemapPipeline> AcquirePipelineSnapshot(
    ID3D11Device* device,
    TonemapperMode mode,
    ID3D11ShaderResourceView* colorLutSrv,
    uint64_t colorLutGen,
    bool trackerActive,
    bool& outNeedsBake) noexcept {
    outNeedsBake = true;
    if (!device || g_shuttingDown.load(std::memory_order_acquire)) {
        return nullptr;
    }

    std::shared_ptr<const TonemapPipeline> stale;
    ru::SrwExclusiveLock lock(g_d3dLock);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return nullptr;
    }

    if (g_device != device || !*g_pipeline) {
        if (g_compileFailed && g_device == device) {
            return nullptr;
        }
        InvalidatePipelineLocked(stale);
        g_device        = device;
        g_compileFailed = false;

        auto p = std::make_shared<TonemapPipeline>();
        p->epoch = g_resourceEpoch;

        const bool ok =
            CreateVertexShader(device, "Tonemapper", "VS_FullscreenTriangleUv", shaders::kFullscreenTriangleUvVs, p->vs) &&
            CreateComputeShader(device, "Tonemapper", "CS_BakeGt7Lut", shaders::kTonemapBakeGt7Cs, p->csBakeGt7) &&
            CreateComputeShader(device, "Tonemapper", "CS_BakeAgxLut", shaders::kTonemapBakeAgxCs, p->csBakeAgx) &&
            CreatePixelShader(device, "Tonemapper", "PS_TonemapFusedFast07", shaders::kTonemapFusedFast07Ps, p->psFusedFast07) &&
            CreatePixelShader(device, "Tonemapper", "PS_TonemapFusedUber", shaders::kTonemapFusedUberPs, p->psFusedUber) &&
            CreateDynamicConstantBuffer(device, sizeof(TonemapCombineCB), p->cb0) &&
            CreateDynamicConstantBuffer(device, sizeof(TonemapBakeCB), p->cbBake) &&
            (TryCreateFusedLut3D(device, DXGI_FORMAT_R10G10B10A2_UNORM, *p) ||
             TryCreateFusedLut3D(device, DXGI_FORMAT_R8G8B8A8_UNORM, *p)) &&
            CreateClampSampler(device, false, p->pointClamp) &&
            CreateClampSampler(device, true, p->linearClamp) &&
            CreateWrapSampler(device, false, p->pointWrap) &&
            CreateWrapSampler(device, true, p->linearWrap) &&
            p->passStates.Create(device, false);

        if (!ok) {
            log::Error("Tonemapper: failed to create fused 64^3 3D LUT DX11 Combine pipeline.");
            g_compileFailed = true;
            return nullptr;
        }

        *g_pipeline = p;
        log::Debug("Tonemapper: compiled fused 64^3 3D LUT (%s) GT7 / AgX DX11 Combine pipeline.",
                  (p->fusedLutFmt == DXGI_FORMAT_R10G10B10A2_UNORM) ? "R10G10B10A2" : "RGBA8");
    }

    // Skip re-baking when the exact (mode, Frostbite LUT SRV, ColorGradingUpdater generation)
    // is already baked into fusedLutTex. If the ColorGradingUpdater hook is inactive
    // (e.g. PhotoMode disabled), always re-bake (~7 us) so zone transitions stay live.
    const bool cacheHit =
        trackerActive &&
        g_cachedLutValid &&
        (g_cachedLutMode == mode) &&
        (g_cachedColorLutSrv == colorLutSrv) &&
        (g_cachedColorLutGen == colorLutGen);
    outNeedsBake = !cacheHit;
    return *g_pipeline;
}

void CommitFusedLutCache(
    uint64_t expectedEpoch,
    TonemapperMode mode,
    ID3D11ShaderResourceView* colorLutSrv,
    uint64_t colorLutGen) noexcept {
    ru::SrwExclusiveLock lock(g_d3dLock);
    if (g_resourceEpoch == expectedEpoch) {
        g_cachedLutValid    = true;
        g_cachedLutMode     = mode;
        g_cachedColorLutSrv = colorLutSrv;
        g_cachedColorLutGen = colorLutGen;
    }
}

// POD struct extracted under SEH (zero non-trivial destructors inside __try).
struct TonemapInputs {
    ID3D11DeviceContext*      d3dCtx = nullptr;
    ID3D11RenderTargetView*   dstRtv = nullptr;

    ID3D11ShaderResourceView* mainSrv       = nullptr;
    ID3D11ShaderResourceView* bloomSrv      = nullptr;
    ID3D11ShaderResourceView* colorLutSrv   = nullptr;
    ID3D11ShaderResourceView* filmGrainSrv  = nullptr;
    ID3D11ShaderResourceView* distortionSrv = nullptr;
    ID3D11ShaderResourceView* ironsightsSrv = nullptr;

    float    invWidth = 0.0f;
    float    vp[4]{};

    float    bloomScale[3]{};
    float    colorScale       = 1.0f;
    float    vignetteScale[2]{};
    float    vignetteExponent = 1.0f;
    float    vignetteOpacity  = 0.0f;
    int32_t  tonemapMethod    = 2;
    float    chromoScale      = 0.0f;
    float    chromoOffset     = 0.0f;
    float    filmGrainColorScale[3]{};
    float    filmGrainScaleOffset[4]{};
    uint8_t  filmGrainLinear  = 0;
    float    distortionScaleOffset[4]{};
    uint8_t  ironsightsEnable = 0;
    float    ironsightsFade   = 0.0f;
    float    ironsightsHdrComp = 1.0f;
};

ID3D11ShaderResourceView* ReadTextureSrvUnchecked(uintptr_t dx11TexAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(dx11TexAddr)) {
        return nullptr;
    }
    auto* srv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(dx11TexAddr + kOffDx11TextureSrv);
    return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srv)) ? srv : nullptr;
}

bool ExtractTonemapInputsSeh(void* ppDrawCtx, const void* tonemapParams, TonemapInputs& out) noexcept {
    const auto ppAddr = reinterpret_cast<uintptr_t>(ppDrawCtx);
    const auto tmAddr = reinterpret_cast<uintptr_t>(tonemapParams);
    if (!ru::seh::IsPlausibleUserPtr(ppAddr) || !ru::seh::IsPlausibleUserPtr(tmAddr)) {
        return false;
    }

    bool ok = false;
    __try {
        const auto renderCtxAddr = *reinterpret_cast<const uintptr_t*>(ppAddr + kOffPpDrawCtxRenderContext);
        if (ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            const auto renderCtxVft = *reinterpret_cast<const uintptr_t*>(renderCtxAddr);
            if (renderCtxVft >= kRdataStart && renderCtxVft < kRdataEnd) {
                auto* d3dCtx     = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
                const auto dstRt = *reinterpret_cast<const uintptr_t*>(renderCtxAddr + kOffDx11CtxCurrentRt);
                if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) &&
                    ru::seh::IsPlausibleUserPtr(dstRt)) {
                    auto* dstRtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(dstRt + kOffDx11RtRtv0);
                    const auto mainTexAddr = *reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmMainTexture);
                    auto* mainSrv = ReadTextureSrvUnchecked(mainTexAddr);
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dstRtv)) && mainSrv != nullptr) {
                        out.d3dCtx   = d3dCtx;
                        out.dstRtv   = dstRtv;
                        out.mainSrv  = mainSrv;
                        out.invWidth = *reinterpret_cast<const float*>(ppAddr + kOffPpDrawCtxInvWidth);
                        std::memcpy(out.vp, reinterpret_cast<const void*>(ppAddr + kOffPpDrawCtxViewport), sizeof(out.vp));

                        out.bloomSrv      = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmBloomTexture));
                        out.colorLutSrv   = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmColorGradingTexture));
                        out.filmGrainSrv  = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmFilmGrainTexture));
                        out.distortionSrv = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmDistortionTexture));
                        out.ironsightsEnable = *reinterpret_cast<const uint8_t*>(tmAddr + kOffTmIronsightsDofEnable);
                        if (out.ironsightsEnable != 0u) {
                            out.ironsightsSrv = ReadTextureSrvUnchecked(*reinterpret_cast<const uintptr_t*>(tmAddr + kOffTmIronsightsDofTex));
                        }

                        std::memcpy(out.bloomScale, reinterpret_cast<const void*>(tmAddr + kOffTmBloomScale), sizeof(out.bloomScale));
                        out.colorScale       = *reinterpret_cast<const float*>(tmAddr + kOffTmColorScale);
                        std::memcpy(out.vignetteScale, reinterpret_cast<const void*>(tmAddr + kOffTmVignetteScale), sizeof(out.vignetteScale));
                        out.vignetteExponent = *reinterpret_cast<const float*>(tmAddr + kOffTmVignetteExponent);
                        out.vignetteOpacity  = *reinterpret_cast<const float*>(tmAddr + kOffTmVignetteOpacity);
                        out.tonemapMethod    = *reinterpret_cast<const int32_t*>(tmAddr + kOffTmTonemapMethod);
                        out.chromoScale      = *reinterpret_cast<const float*>(tmAddr + kOffTmChromoScale);
                        out.chromoOffset     = *reinterpret_cast<const float*>(tmAddr + kOffTmChromoOffset);
                        std::memcpy(out.filmGrainColorScale, reinterpret_cast<const void*>(tmAddr + kOffTmFilmGrainColorScale), sizeof(out.filmGrainColorScale));
                        std::memcpy(out.filmGrainScaleOffset, reinterpret_cast<const void*>(tmAddr + kOffTmFilmGrainScaleOffset), sizeof(out.filmGrainScaleOffset));
                        out.filmGrainLinear  = *reinterpret_cast<const uint8_t*>(tmAddr + kOffTmFilmGrainLinear);
                        std::memcpy(out.distortionScaleOffset, reinterpret_cast<const void*>(tmAddr + kOffTmDistortionScaleOff), sizeof(out.distortionScaleOffset));
                        out.ironsightsFade    = *reinterpret_cast<const float*>(tmAddr + kOffTmIronsightsDofFade);
                        out.ironsightsHdrComp = *reinterpret_cast<const float*>(tmAddr + kOffTmIronsightsHdrComp);
                        ok = true;
                    }
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_sehFaultSite, GetExceptionCode())) {
        ok = false;
    }
    ru::seh::ReportFaultOnce(g_sehFaultSite);
    return ok;
}

bool HasRtvAlias(ID3D11RenderTargetView* dstRtv, ID3D11ShaderResourceView* const* srvs, size_t count) noexcept {
    ID3D11Resource* dstRes = nullptr;
    dstRtv->GetResource(&dstRes);
    if (!dstRes) {
        return true;
    }
    bool aliased = false;
    for (size_t i = 0; i < count; ++i) {
        if (!srvs[i]) {
            continue;
        }
        ID3D11Resource* srcRes = nullptr;
        srvs[i]->GetResource(&srcRes);
        if (srcRes) {
            if (srcRes == dstRes) {
                aliased = true;
            }
            srcRes->Release();
            if (aliased) {
                break;
            }
        }
    }
    dstRes->Release();
    return aliased;
}

bool RenderTonemapCombine(const TonemapInputs& in, TonemapperMode mode) noexcept {
    if (!in.d3dCtx || !in.dstRtv || !in.mainSrv || mode == TonemapperMode::Default) {
        return false;
    }
    if (!std::isfinite(in.vp[0]) || !std::isfinite(in.vp[1]) ||
        !std::isfinite(in.vp[2]) || !std::isfinite(in.vp[3]) ||
        in.vp[2] < 16.0f || in.vp[3] < 16.0f ||
        in.vp[2] > 16384.0f || in.vp[3] > 16384.0f) {
        return false;
    }

    bool colorLutIs3d = false;
    if (in.colorLutSrv != nullptr) {
        D3D11_SHADER_RESOURCE_VIEW_DESC lutDesc{};
        in.colorLutSrv->GetDesc(&lutDesc);
        colorLutIs3d = (lutDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D);
    }
    ID3D11ShaderResourceView* const gameLutSrv = colorLutIs3d ? in.colorLutSrv : nullptr;

    ID3D11ShaderResourceView* const aliasCheckSrvs[6] = {
        in.mainSrv,
        in.bloomSrv,
        gameLutSrv,
        in.filmGrainSrv,
        in.distortionSrv,
        (in.ironsightsEnable != 0u) ? in.ironsightsSrv : nullptr,
    };
    if (HasRtvAlias(in.dstRtv, aliasCheckSrvs, 6)) {
        return false;
    }

    ID3D11Device* device = nullptr;
    in.d3dCtx->GetDevice(&device);
    if (!device) {
        return false;
    }

    const uint64_t lutGen        = g_colorGradingLutGen.load(std::memory_order_acquire);
    const bool     trackerActive = g_colorGradingTrackerActive.load(std::memory_order_acquire);

    bool needsBake = true;
    const std::shared_ptr<const TonemapPipeline> snap =
        AcquirePipelineSnapshot(device, mode, gameLutSrv, lutGen, trackerActive, needsBake);
    device->Release();
    if (!snap) {
        return false;
    }

    const bool  useAgx   = (mode == TonemapperMode::AgX);
    const float eps      = useAgx ? kAgxShaperEps : kGt7ShaperEps;
    const float logLo    = std::log2(eps);
    const float logHi    = std::log2(kShaperHMax + eps);
    const float logSpan  = logHi - logLo;
    const float lutScale = static_cast<float>(kFusedLutDim - 1U) / static_cast<float>(kFusedLutDim);
    const float lutBias  = 0.5f / static_cast<float>(kFusedLutDim);

    TonemapCombineCB cb{};
    uint32_t flags = 0U;

    const float b0 = fb::SanitizeFinite(in.bloomScale[0], 0.0f);
    const float b1 = fb::SanitizeFinite(in.bloomScale[1], 0.0f);
    const float b2 = fb::SanitizeFinite(in.bloomScale[2], 0.0f);
    if (in.bloomSrv != nullptr && (std::fabs(b0) > 1e-6f || std::fabs(b1) > 1e-6f || std::fabs(b2) > 1e-6f)) {
        flags |= kFlagBloom;
        cb.bloomScale[0] = b0;
        cb.bloomScale[1] = b1;
        cb.bloomScale[2] = b2;
    }

    cb.colorScale = fb::SanitizeFinite(in.colorScale, 1.0f);

    const float vigOp  = (std::max)(fb::SanitizeFinite(in.vignetteOpacity, 0.0f), 0.0f);
    const float sqrtOp = std::sqrt(vigOp);
    const float vigSx  = fb::SanitizeFinite(in.vignetteScale[0], 2.0f);
    const float vigSy  = fb::SanitizeFinite(in.vignetteScale[1], 2.0f);
    const float vigExp = fb::SanitizeFinite(in.vignetteExponent, 1.0f);
    cb.vignetteScaleOffset[0] = vigSx * sqrtOp;
    cb.vignetteScaleOffset[1] = vigSy * sqrtOp;
    cb.vignetteScaleOffset[2] = -0.5f * vigSx * sqrtOp;
    cb.vignetteScaleOffset[3] = -0.5f * vigSy * sqrtOp;
    cb.vignetteInvExp         = (std::fabs(vigExp) > 1e-6f) ? (1.0f / vigExp) : 1.0f;

    cb.shaperParams[0] = eps;
    cb.shaperParams[1] = kShaperHMax;
    cb.shaperParams[2] = lutScale / logSpan;
    cb.shaperParams[3] = (-logLo / logSpan) * lutScale + lutBias;

    const float chromoScale = fb::SanitizeFinite(in.chromoScale, 0.0f);
    if (chromoScale > 0.0f) {
        float rawOff = fb::SanitizeFinite(in.chromoOffset, 0.0f);
        const float invW = fb::SanitizeFinite(in.invWidth, 0.0f);
        if (rawOff != 0.0f && invW > 1e-6f && invW < 0.05f) {
            // Match HudScalingFix's 1920px-baseline resolution-invariant CA scaling.
            const float wInt = 1.0f / invW;
            rawOff *= ComputeChromostereopsisScale(wInt);
        }
        flags |= kFlagChromo;
        cb.chromoScale   = chromoScale;
        cb.chromoOffsetU = rawOff * ((invW > 0.0f) ? invW : (1.0f / in.vp[2]));
    }

    if (in.distortionSrv != nullptr) {
        flags |= kFlagDistortion;
        for (int i = 0; i < 4; ++i) {
            cb.distortionScaleOffset[i] = fb::SanitizeFinite(in.distortionScaleOffset[i], 0.0f);
        }
    }

    if (in.ironsightsEnable != 0u && in.ironsightsSrv != nullptr) {
        flags |= kFlagIronsightsDof;
        const float hdrComp = fb::SanitizeFinite(in.ironsightsHdrComp, 1.0f);
        cb.ironsightsFade       = fb::SanitizeFinite(in.ironsightsFade, 0.0f);
        cb.ironsightsInvHdrComp = (std::fabs(hdrComp) > 1e-6f) ? (1.0f / hdrComp) : 1.0f;
    }

    if (colorLutIs3d) {
        flags |= kFlagColorGrading;
    }

    if (in.filmGrainSrv != nullptr) {
        flags |= kFlagFilmGrain;
        for (int i = 0; i < 3; ++i) {
            cb.filmGrainColorScale[i] = fb::SanitizeFinite(in.filmGrainColorScale[i], 0.0f);
        }
        for (int i = 0; i < 4; ++i) {
            cb.filmGrainScaleOffset[i] = fb::SanitizeFinite(in.filmGrainScaleOffset[i], 0.0f);
        }
    }

    cb.flags = flags;

    if (!UpdateDynamicConstantBuffer(in.d3dCtx, snap->cb0, cb)) {
        return false;
    }

    if (needsBake) {
        TonemapBakeCB bakeCb{};
        bakeCb.lutDim          = kFusedLutDim;
        bakeCb.useColorGrading = colorLutIs3d ? 1U : 0U;
        bakeCb.shaperEps       = eps;
        bakeCb.logLo           = logLo;
        bakeCb.logSpan         = logSpan;

        if (!UpdateDynamicConstantBuffer(in.d3dCtx, snap->cbBake, bakeCb)) {
            return false;
        }
    }

    ID3D11DeviceContext1* ctx1 = nullptr;
    if (FAILED(in.d3dCtx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                         reinterpret_cast<void**>(&ctx1)))) {
        ctx1 = nullptr;
    }

    SavedGraphicsState<1u, 6u, 3u, 1u> savedState{};
    savedState.Save(in.d3dCtx, ctx1);

    // Unbind PS SRVs first so g_fusedLutTex cannot be bound as an SRV during the optional CS bake.
    ID3D11ShaderResourceView* const nullSrvs[6]{};
    in.d3dCtx->PSSetShaderResources(0, 6, nullSrvs);

    if (needsBake) {
        {
            SavedCsState<3u, 1u, 2u, 2u> savedCs{};
            savedCs.Save(in.d3dCtx, ctx1);
            in.d3dCtx->CSSetShader(useAgx ? snap->csBakeAgx : snap->csBakeGt7, nullptr, 0);
            in.d3dCtx->CSSetConstantBuffers(1, 1, &snap->cbBake);
            in.d3dCtx->CSSetShaderResources(2, 1, &gameLutSrv);
            in.d3dCtx->CSSetSamplers(1, 1, &snap->linearClamp);
            constexpr UINT kKeepCount = ~0U;
            in.d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap->fusedLutUav, &kKeepCount);

            constexpr UINT kGroups = (kFusedLutDim + 3U) / 4U;
            in.d3dCtx->Dispatch(kGroups, kGroups, kGroups);
            savedCs.Restore(in.d3dCtx, ctx1);
        }

        CommitFusedLutCache(snap->epoch, mode, gameLutSrv, lutGen);
    }

    ID3D11RenderTargetView* dst = in.dstRtv;
    in.d3dCtx->OMSetRenderTargets(1, &dst, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = in.vp[0];
    vp.TopLeftY = in.vp[1];
    vp.Width    = in.vp[2];
    vp.Height   = in.vp[3];
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    in.d3dCtx->RSSetViewports(1, &vp);

    in.d3dCtx->GSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->HSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->DSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->IASetInputLayout(nullptr);
    in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    in.d3dCtx->RSSetState(snap->passStates.rs);
    in.d3dCtx->OMSetDepthStencilState(snap->passStates.dss, 0);
    constexpr float kBlendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    in.d3dCtx->OMSetBlendState(snap->passStates.bs, kBlendFactor, 0xFFFFFFFFU);

    // Color grading is already fused into snap->fusedLutSrv, so 0x05 and 0x07 both take the zero-branch fast path.
    const bool useFast07 = ((flags & ~kFlagColorGrading) == (kFlagBloom | kFlagFilmGrain));
    in.d3dCtx->VSSetShader(snap->vs, nullptr, 0);
    in.d3dCtx->PSSetShader(useFast07 ? snap->psFusedFast07 : snap->psFusedUber, nullptr, 0);
    in.d3dCtx->PSSetConstantBuffers(0, 1, &snap->cb0);

    const bool mainNeedsLinear = ((flags & (kFlagDistortion | kFlagChromo)) != 0U);
    ID3D11SamplerState* const samplers[3] = {
        mainNeedsLinear ? snap->linearClamp : snap->pointClamp,
        snap->linearClamp,
        (in.filmGrainLinear != 0u) ? snap->linearWrap : snap->pointWrap,
    };
    in.d3dCtx->PSSetSamplers(0, 3, samplers);

    ID3D11ShaderResourceView* const psSrvs[6] = {
        in.mainSrv,
        in.bloomSrv,
        snap->fusedLutSrv,
        in.filmGrainSrv,
        in.distortionSrv,
        (in.ironsightsEnable != 0u) ? in.ironsightsSrv : nullptr,
    };
    in.d3dCtx->PSSetShaderResources(0, 6, psSrvs);

    in.d3dCtx->Draw(3, 0);

    savedState.Restore(in.d3dCtx, ctx1);
    SafeRelease(ctx1);

    const int modeTag = static_cast<int>(mode);
    const int prevLogged = g_lastLoggedActiveMode.exchange(modeTag, std::memory_order_acq_rel);
    if (prevLogged != modeTag) {
        log::Info("Tonemapper: %s active (%.0fx%.0f).",
                  useAgx ? "AgX" : "GT7",
                  vp.Width,
                  vp.Height);
    }
    return true;
}

TonemapperMode ResolveActiveTonemapMode() noexcept {
    switch (static_cast<TonemapperOverride>(g_photoModeOverride.load(std::memory_order_acquire))) {
    case TonemapperOverride::Default: return TonemapperMode::Default;
    case TonemapperOverride::AgX:     return TonemapperMode::AgX;
    case TonemapperOverride::GT7:     return TonemapperMode::GT7;
    case TonemapperOverride::None:
    default:                          break;
    }
    const auto globalMode = static_cast<TonemapperMode>(g_globalMode.load(std::memory_order_acquire));
    if (globalMode == TonemapperMode::AgX || globalMode == TonemapperMode::GT7) {
        return globalMode;
    }
    return TonemapperMode::Default;
}

void __fastcall Hooked_DrawTonemap(void* ppDrawCtx, const void* tonemapParams) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        const TonemapperMode activeMode = ResolveActiveTonemapMode();
        if (activeMode != TonemapperMode::Default) {
            const auto retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
            TonemapInputs inputs{};
            if (ExtractTonemapInputsSeh(ppDrawCtx, tonemapParams, inputs)) {
                // Skip WorldRenderer::drawView Path B debug raw-gamma calls (Linear, no LUT, return != drawFinalPost).
                const bool isMainScenePass =
                    (retAddr == kAddrDrawFinalPostTonemapRet) ||
                    (inputs.tonemapMethod != 0) ||
                    (inputs.colorLutSrv != nullptr);
                if (isMainScenePass && RenderTonemapCombine(inputs, activeMode)) {
                    return;
                }
            }
        } else {
            const int prevLogged = g_lastLoggedActiveMode.exchange(0, std::memory_order_acq_rel);
            if (prevLogged > 0) {
                log::Info("Tonemapper: switched back to default Frostbite tonemapper.");
            }
        }
    }

    if (*g_drawTonemapHook) {
        g_drawTonemapHook->call<void>(ppDrawCtx, tonemapParams);
    }
}

void ShutdownTonemapper() noexcept {
    if (g_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        log::Warn("Tonemapper: active hook calls did not drain within 200 ms; retaining D3D11 resources.");
        return;
    }
    std::shared_ptr<const TonemapPipeline> stale;
    {
        ru::SrwExclusiveLock lock(g_d3dLock);
        InvalidatePipelineLocked(stale);
        g_compileFailed = false;
    }
}

void SetTonemapperMode(TonemapperMode mode) noexcept {
    g_globalMode.store(static_cast<int>(mode), std::memory_order_release);
}

} // namespace

void SetPhotoModeTonemapperOverride(TonemapperOverride overrideMode) noexcept {
    g_photoModeOverride.store(static_cast<int>(overrideMode), std::memory_order_release);
}

void SetColorGradingTrackerActive(bool active) noexcept {
    g_colorGradingTrackerActive.store(active, std::memory_order_release);
    g_colorGradingLutGen.fetch_add(1ULL, std::memory_order_release);
}

void NotifyColorGradingLutUpdated() noexcept {
    g_colorGradingLutGen.fetch_add(1ULL, std::memory_order_release);
}

void InstallTonemapper() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_globalMode.store(static_cast<int>(Config::Get().tonemapper), std::memory_order_release);
    g_photoModeOverride.store(static_cast<int>(TonemapperOverride::None), std::memory_order_release);
    ru::events::RegisterOnConfigChanged([](const Config& cfg) {
        SetTonemapperMode(cfg.tonemapper);
    });

    if (!ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawTonemap,
            kAddrDrawTonemapEnd,
            kSigDrawTonemap,
            sizeof(kSigDrawTonemap),
            "PostProcessSystem::drawTonemap",
            true)) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);
    if (!ru::hooks::InstallInlineHook(
            g_drawTonemapHook,
            kAddrDrawTonemap,
            reinterpret_cast<void*>(&Hooked_DrawTonemap),
            "drawTonemap")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    ru::events::RegisterOnCleanExit(&ShutdownTonemapper);

    const char* modeName = "Default";
    const TonemapperMode curMode = Config::Get().tonemapper;
    if (curMode == TonemapperMode::AgX) {
        modeName = "AgX";
    } else if (curMode == TonemapperMode::GT7) {
        modeName = "GT7";
    }

    log::Debug("Tonemapper: hooked PostProcessSystem::drawTonemap @ 0x%llX (mode=%s).",
              static_cast<unsigned long long>(kAddrDrawTonemap), modeName);
}

} // namespace ru::display
