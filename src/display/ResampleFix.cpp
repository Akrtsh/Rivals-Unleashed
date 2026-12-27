// SPDX-License-Identifier: MIT
#include "display/ResampleFix.h"
#include "display/D3d11Helpers.h"
#include "display/JitterController.h"
#include "display/RenderPipeline.h"
#include "display/TemporalAa.h"
#include "display/Upscaler.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/RendererLayout.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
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

// PostProcessSystem::drawRenderScaleResampleLanczos (0x1405C9690..0x1405C972F)
//   void __fastcall drawRenderScaleResampleLanczos(void* ppDrawCtx, void* srcTex, void* lutTex)
constexpr uintptr_t kAddrDrawRenderScaleResampleLanczos    = 0x1405C9690ULL;
constexpr uintptr_t kAddrDrawRenderScaleResampleLanczosEnd = 0x1405C972FULL;

constexpr uint8_t kSigDrawRenderScaleLanczos[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, // mov qword ptr [rsp+0x08], rbx
    0x48, 0x89, 0x74, 0x24, 0x10, // mov qword ptr [rsp+0x10], rsi
    0x57,                         // push rdi
    0x48, 0x83, 0xEC, 0x50,       // sub rsp, 0x50
};

// WorldRenderer::drawRootView (0x1406DF0C0..0x1406E2B9C) Stage 28.5 / Stage 29 sites:
constexpr uintptr_t kAddrDrawRootViewStart     = ru::frostbite::render::kAddrDrawRootViewBegin;
constexpr uintptr_t kAddrDrawRootViewEnd       = ru::frostbite::render::kAddrDrawRootViewEnd;
constexpr uintptr_t kAddrStage28_5Converged    = 0x1406E2565ULL;
constexpr uintptr_t kAddrStage29ResampleEntry  = 0x1406E258EULL;
constexpr uintptr_t kAddrStage29ResampleDone   = 0x1406E264AULL;

constexpr uint8_t kSigStage28_5Converged[7] = {
    0x80, 0xBE, 0xA5, 0x27, 0x03, 0x00, 0x00, // cmp byte ptr [rsi + 0x327A5], 0
};
constexpr uint8_t kSigStage29ResampleEntry[9] = {
    0xBA, 0x0F, 0x00, 0x00, 0x00,       // mov edx, 0xF
    0x48, 0x8D, 0x4D, 0xF0,             // lea rcx, [rbp - 0x10]
};

// Verified Frostbite struct offsets (matched in SmaaT2xFix, DiaphragmDof, and ArOverlayFix):
constexpr uintptr_t kOffPpDrawCtxRenderContext     = ru::frostbite::render::kOffPpDrawCtxRenderContext; // Dx11RenderContext*
constexpr uintptr_t kOffDx11CtxD3dContext          = ru::frostbite::render::kOffDx11CtxD3dContext; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCurrentRt           = 0x0028ULL; // Dx11RenderTarget*
constexpr uintptr_t kOffDx11RtRtv0                 = ru::frostbite::render::kOffDx11RtRtv0; // ID3D11RenderTargetView* rtv[0]
constexpr uintptr_t kOffDx11TextureD3dTex          = ru::frostbite::render::kOffDx11TextureD3dRes; // ID3D11Texture2D* m_texture
constexpr uintptr_t kOffDx11TextureSrv             = ru::frostbite::render::kOffDx11TextureSrv; // ID3D11ShaderResourceView* m_srv
constexpr uintptr_t kOffViewLdrTextureArray        = 0x00A0ULL; // Dx11Texture* ldrTex[3] (+0xA0, +0xA8, +0xB0)
constexpr uintptr_t kOffViewIndex                  = ru::frostbite::render::kOffViewIndex; // uint32_t viewIndex
constexpr uintptr_t kOffViewWorldViewMode          = 0x0588ULL; // uint32_t worldViewMode
constexpr uintptr_t kOffViewUseRenderScaleResample = 0x327A5ULL; // uint8_t useRenderScaleResample
constexpr uintptr_t kOffViewInternalWidth          = ru::frostbite::render::kOffViewInternalWidth; // uint32_t W_int
constexpr uintptr_t kOffViewInternalHeight         = ru::frostbite::render::kOffViewInternalHeight; // uint32_t H_int
constexpr uintptr_t kOffViewOutputRenderTarget     = 0x329C0ULL; // Dx11RenderTarget*
constexpr uintptr_t kOffViewOutputViewport         = 0x329D0ULL; // uint16_t[4] viewport

constexpr uint32_t kMinTextureDim = 16U;
constexpr uint32_t kMaxTextureDim = 16384U;
constexpr uint32_t kLutPhases     = 257U; // 0..256 inclusive for exact [0, 1] endpoints

// ============================================================================
// Constant Buffer & HLSL Shaders (1-Pass Same-Sign Bilinear Scaled Sinc)
// ============================================================================

struct ResampleCB {
    float rcpSrcWidth  = 1.0f;
    float rcpSrcHeight = 1.0f;
    float srcPerDstX   = 1.0f;
    float srcPerDstY   = 1.0f;
};
static_assert(sizeof(ResampleCB) == 16, "ResampleCB size mismatch");

constexpr char kResampleHlsl[] = R"HLSL(
Texture2D<float4> gSrcTex : register(t0);
Texture2D<float4> gLutTex : register(t1);
SamplerState      gLinearClamp : register(s0);

cbuffer ResampleParams : register(b0)
{
    float rcpSrcWidth;
    float rcpSrcHeight;
    float srcPerDstX;
    float srcPerDstY;
};

float4 PS_Resample4x4(float4 pos : SV_Position) : SV_Target
{
    float cx = pos.x * srcPerDstX - 0.5;
    float cy = pos.y * srcPerDstY - 0.5;
    float bx = floor(cx);
    float by = floor(cy);

    int ix = clamp((int)floor((cx - bx) * 256.0 + 0.5), 0, 256);
    int iy = clamp((int)floor((cy - by) * 256.0 + 0.5), 0, 256);

    float4 ox = gLutTex.Load(int3(ix, 0, 0));
    float4 wx = gLutTex.Load(int3(ix, 1, 0));
    float4 oy = gLutTex.Load(int3(iy, 2, 0));
    float4 wy = gLutTex.Load(int3(iy, 3, 0));

    float4 ux = (bx + ox + 0.5) * rcpSrcWidth;
    float4 uy = (by + oy + 0.5) * rcpSrcHeight;

    float3 row0 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.x), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.x), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.x), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.x), 0).rgb * wx.w;

    float3 row1 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.y), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.y), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.y), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.y), 0).rgb * wx.w;

    float3 row2 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.z), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.z), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.z), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.z), 0).rgb * wx.w;

    float3 row3 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.w), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.w), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.w), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.w), 0).rgb * wx.w;

    float3 acc = row0 * wy.x + row1 * wy.y + row2 * wy.z + row3 * wy.w;
    return float4(saturate(acc), 1.0);
}

float4 PS_Resample3x3(float4 pos : SV_Position) : SV_Target
{
    float cx = pos.x * srcPerDstX - 0.5;
    float cy = pos.y * srcPerDstY - 0.5;
    float bx = floor(cx);
    float by = floor(cy);

    int ix = clamp((int)floor((cx - bx) * 256.0 + 0.5), 0, 256);
    int iy = clamp((int)floor((cy - by) * 256.0 + 0.5), 0, 256);

    float3 ox = gLutTex.Load(int3(ix, 0, 0)).xyz;
    float3 wx = gLutTex.Load(int3(ix, 1, 0)).xyz;
    float3 oy = gLutTex.Load(int3(iy, 2, 0)).xyz;
    float3 wy = gLutTex.Load(int3(iy, 3, 0)).xyz;

    float3 ux = (bx + ox + 0.5) * rcpSrcWidth;
    float3 uy = (by + oy + 0.5) * rcpSrcHeight;

    float3 row0 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.x), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.x), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.x), 0).rgb * wx.z;

    float3 row1 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.y), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.y), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.y), 0).rgb * wx.z;

    float3 row2 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.z), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.z), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.z), 0).rgb * wx.z;

    float3 acc = row0 * wy.x + row1 * wy.y + row2 * wy.z;
    return float4(saturate(acc), 1.0);
}
)HLSL";

// ============================================================================
// CPU Same-Sign Bilinear-Paired Scaled Windowed-Sinc LUT Builder
// ============================================================================

struct RawTap {
    int   idx = 0;
    float w   = 0.0f;
};

struct BilinTap {
    float coord = 0.0f;
    float w     = 0.0f;
};

float EvalScaledWindowedSinc(float x, float windowPower) noexcept {
    const float ax = std::fabs(x);
    if (ax < 1e-6f) {
        return 1.0f;
    }
    if (ax >= 2.0f) {
        return 0.0f;
    }
    constexpr float kPi = 3.14159265358979323846f;
    const float pix     = kPi * ax;
    const float pixHalf = 0.5f * pix;
    const float sincMain = std::sin(pix) / pix;
    const float sincWin  = (std::max)(0.0f, std::sin(pixHalf) / pixHalf);
    return sincMain * std::pow(sincWin, windowPower);
}

bool BuildAxisBilinearLut(
    float srcPerDst,
    float* outOffsets4,
    float* outWeights4,
    uint32_t& outMaxTaps,
    float& outScale,
    float& outWindowPower) noexcept {
    const float scale = std::clamp((std::max)(1.0f, srcPerDst), 1.0f, 2.0f);
    const float rampT = std::clamp((scale - 1.0f) / 0.25f, 0.0f, 1.0f);
    const float winPow = 1.0f - 0.55f * rampT; // 1.0 upscaling/native -> 0.45 downscaling (>=125%)

    outScale       = scale;
    outWindowPower = winPow;
    outMaxTaps     = 0;

    const float radius = 2.0f * scale;

    for (uint32_t phIdx = 0; phIdx < kLutPhases; ++phIdx) {
        const float ph = static_cast<float>(phIdx) / 256.0f;
        const int firstTap = static_cast<int>(std::ceil(ph - radius));
        const int lastTap  = static_cast<int>(std::floor(ph + radius));

        RawTap rawTaps[16]{};
        size_t rawCount = 0;
        float wSum = 0.0f;

        for (int t = firstTap; t <= lastTap; ++t) {
            const float w = EvalScaledWindowedSinc((static_cast<float>(t) - ph) / scale, winPow);
            if (std::fabs(w) <= 1e-7f) {
                continue;
            }
            if (rawCount >= 16U) {
                return false;
            }
            rawTaps[rawCount++] = RawTap{t, w};
            wSum += w;
        }

        if (rawCount == 0U || std::fabs(wSum) <= 1e-6f) {
            for (int c = 0; c < 4; ++c) {
                outOffsets4[phIdx * 4U + c] = 0.0f;
                outWeights4[phIdx * 4U + c] = (c == 0) ? 1.0f : 0.0f;
            }
            outMaxTaps = (std::max)(outMaxTaps, 1U);
            continue;
        }

        const float invSum = 1.0f / wSum;
        for (size_t i = 0; i < rawCount; ++i) {
            rawTaps[i].w *= invSum;
        }

        BilinTap bTaps[8]{};
        size_t bCount = 0;
        for (size_t i = 0; i < rawCount;) {
            if (bCount >= 8U) {
                return false;
            }
            const RawTap& a = rawTaps[i];
            if (i + 1U < rawCount) {
                const RawTap& b = rawTaps[i + 1U];
                if ((a.w * b.w) > 0.0f && b.idx == (a.idx + 1)) {
                    const float ws = a.w + b.w;
                    bTaps[bCount++] = BilinTap{
                        static_cast<float>(a.idx) + (b.w / ws),
                        ws,
                    };
                    i += 2U;
                    continue;
                }
            }
            bTaps[bCount++] = BilinTap{static_cast<float>(a.idx), a.w};
            i += 1U;
        }

        if (bCount > 4U) {
            return false;
        }
        outMaxTaps = (std::max)(outMaxTaps, static_cast<uint32_t>(bCount));

        for (size_t c = 0; c < 4U; ++c) {
            if (c < bCount) {
                outOffsets4[phIdx * 4U + c] = bTaps[c].coord;
                outWeights4[phIdx * 4U + c] = bTaps[c].w;
            } else {
                outOffsets4[phIdx * 4U + c] = 0.0f;
                outWeights4[phIdx * 4U + c] = 0.0f;
            }
        }
    }

    return true;
}

// ============================================================================
// Hook & D3D11 State (Zero thread_local, Zero std::mutex)
// ============================================================================

ru::NoDestruct<SafetyHookInline> g_drawLanczosHook;
ru::NoDestruct<SafetyHookMid>    g_stage28_5ConvergedHook;
ru::NoDestruct<SafetyHookMid>    g_stage29BypassHook;
std::atomic<bool>                g_installed{false};
std::atomic<bool>                g_shuttingDown{false};
std::atomic<bool>                g_lanczosResampleObserved{false};
std::atomic<uint32_t>            g_activeHookCalls{0};

ru::seh::FaultSite g_sehFaultSite{"ResampleFix::ExtractInputs"};

struct ResampleShaderSpec {
    const char* src;
    size_t      srcLen;
    const char* sourceName;
    const char* entryPoint;
    const char* profile;
    size_t      slot; // 0 = vs, 1 = ps4x4, 2 = ps3x3
};

constexpr ResampleShaderSpec kResampleShaders[3] = {
    {kHlslFullscreenTriangleVs, sizeof(kHlslFullscreenTriangleVs) - 1, "FullscreenTriangle.hlsl",     "VS_FullscreenTriangle", "vs_5_0", 0u},
    {kResampleHlsl,             sizeof(kResampleHlsl) - 1,             "ResampleFixSignedBilin.hlsl", "PS_Resample4x4",        "ps_5_0", 1u},
    {kResampleHlsl,             sizeof(kResampleHlsl) - 1,             "ResampleFixSignedBilin.hlsl", "PS_Resample3x3",        "ps_5_0", 2u},
};

struct ResampleStaticResources {
    ID3D11VertexShader*  vs          = nullptr;
    ID3D11PixelShader*   ps4x4       = nullptr;
    ID3D11PixelShader*   ps3x3       = nullptr;
    ID3D11Buffer*        cb0         = nullptr;
    ID3D11SamplerState*  linearClamp = nullptr;
    FullscreenPassStates passStates{};

    ~ResampleStaticResources() noexcept {
        passStates.Release();
        SafeRelease(linearClamp);
        SafeRelease(cb0);
        SafeRelease(ps3x3);
        SafeRelease(ps4x4);
        SafeRelease(vs);
    }
};

struct ResampleLutResources {
    ID3D11Texture2D*          tex      = nullptr;
    ID3D11ShaderResourceView* srv      = nullptr;
    uint32_t                  srcW     = 0;
    uint32_t                  srcH     = 0;
    uint32_t                  dstW     = 0;
    uint32_t                  dstH     = 0;
    uint32_t                  maxTapsX = 4;
    uint32_t                  maxTapsY = 4;
    float                     scaleX   = 1.0f;
    float                     scaleY   = 1.0f;
    float                     powX     = 1.0f;
    float                     powY     = 1.0f;

    ~ResampleLutResources() noexcept {
        SafeRelease(srv);
        SafeRelease(tex);
    }
};

struct ResampleD3dState {
    ID3D11Device*                                  device        = nullptr;
    bool                                           compileFailed = false;
    ResampleCB                                     lastCb{};
    bool                                           hasLastCb     = false;
    std::shared_ptr<const ResampleStaticResources> stat{};
    std::shared_ptr<const ResampleLutResources>    lut{};
};

SRWLOCK                          g_d3dLock = SRWLOCK_INIT;
ru::NoDestruct<ResampleD3dState> g_d3d{};

std::atomic<bool> g_hasCachedLut{false};

uint32_t g_lastLoggedSrcW = 0;
uint32_t g_lastLoggedSrcH = 0;
uint32_t g_lastLoggedDstW = 0;
uint32_t g_lastLoggedDstH = 0;

std::shared_ptr<ResampleStaticResources> CreateStaticResources(ID3D11Device* device) noexcept {
    auto s = std::make_shared<ResampleStaticResources>();
    for (const auto& spec : kResampleShaders) {
        const bool ok = (spec.slot == 0u)
            ? CompileAndCreateVertexShader(
                  device, "ResampleFix", spec.src, spec.srcLen,
                  spec.sourceName, spec.entryPoint, s->vs)
            : CompileAndCreatePixelShader(
                  device, "ResampleFix", spec.src, spec.srcLen,
                  spec.sourceName, spec.entryPoint,
                  (spec.slot == 1u) ? s->ps4x4 : s->ps3x3);
        if (!ok) {
            return nullptr;
        }
    }
    if (!CreateDynamicConstantBuffer(device, sizeof(ResampleCB), s->cb0) ||
        !CreateClampSampler(device, true, s->linearClamp) ||
        !s->passStates.Create(device, false)) {
        return nullptr;
    }

    log::Debug("ResampleFix: compiled 1-pass same-sign bilinear shaders (vs_5_0 + ps_5_0 3x3/4x4).");
    return s;
}

bool EnsureStaticResourcesLocked(
    ID3D11Device* device,
    std::shared_ptr<const ResampleStaticResources>& outStaleStat,
    std::shared_ptr<const ResampleLutResources>& outStaleLut) noexcept {
    if (!device) {
        return false;
    }
    if (g_d3d->device == device && g_d3d->stat) {
        return true;
    }
    if (g_d3d->compileFailed && g_d3d->device == device) {
        return false;
    }

    outStaleLut          = std::move(g_d3d->lut);
    outStaleStat         = std::move(g_d3d->stat);
    g_hasCachedLut.store(false, std::memory_order_release);
    g_d3d->device        = device;
    g_d3d->compileFailed = false;
    g_d3d->lastCb        = ResampleCB{};
    g_d3d->hasLastCb     = false;

    auto created = CreateStaticResources(device);
    if (!created) {
        g_d3d->compileFailed = true;
        return false;
    }
    g_d3d->stat = std::move(created);
    return true;
}

std::shared_ptr<ResampleLutResources> CreateLutResources(
    ID3D11Device* device,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH) noexcept {
    const float srcPerDstX = static_cast<float>(srcW) / static_cast<float>(dstW);
    const float srcPerDstY = static_cast<float>(srcH) / static_cast<float>(dstH);

    // 4 rows x 257 phases x 4 floats (row 0=ox, 1=wx, 2=oy, 3=wy) -> 16,448 bytes total
    float lutData[4U * kLutPhases * 4U]{};
    uint32_t maxTapsX = 0;
    uint32_t maxTapsY = 0;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float powX   = 1.0f;
    float powY   = 1.0f;

    if (!BuildAxisBilinearLut(
            srcPerDstX,
            &lutData[0U * kLutPhases * 4U],
            &lutData[1U * kLutPhases * 4U],
            maxTapsX,
            scaleX,
            powX) ||
        !BuildAxisBilinearLut(
            srcPerDstY,
            &lutData[2U * kLutPhases * 4U],
            &lutData[3U * kLutPhases * 4U],
            maxTapsY,
            scaleY,
            powY)) {
        log::Error("ResampleFix: failed to build bilinear LUT for %ux%u -> %ux%u.",
                   srcW, srcH, dstW, dstH);
        return nullptr;
    }

    auto lut = std::make_shared<ResampleLutResources>();

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width            = kLutPhases;
    texDesc.Height           = 4U;
    texDesc.MipLevels        = 1U;
    texDesc.ArraySize        = 1U;
    texDesc.Format           = DXGI_FORMAT_R32G32B32A32_FLOAT;
    texDesc.SampleDesc.Count = 1U;
    texDesc.Usage            = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem     = lutData;
    initData.SysMemPitch = kLutPhases * 4U * sizeof(float);

    const HRESULT hrTex = device->CreateTexture2D(&texDesc, &initData, &lut->tex);
    if (FAILED(hrTex) || !lut->tex) {
        log::Error("ResampleFix: CreateTexture2D(257x4, R32G32B32A32_FLOAT) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrTex));
        return nullptr;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format                    = texDesc.Format;
    srvDesc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels       = 1U;
    const HRESULT hrSrv = device->CreateShaderResourceView(lut->tex, &srvDesc, &lut->srv);
    if (FAILED(hrSrv) || !lut->srv) {
        log::Error("ResampleFix: CreateShaderResourceView(LUT) failed (hr=0x%08lX).",
                   static_cast<unsigned long>(hrSrv));
        return nullptr;
    }

    lut->srcW     = srcW;
    lut->srcH     = srcH;
    lut->dstW     = dstW;
    lut->dstH     = dstH;
    lut->maxTapsX = maxTapsX;
    lut->maxTapsY = maxTapsY;
    lut->scaleX   = scaleX;
    lut->scaleY   = scaleY;
    lut->powX     = powX;
    lut->powY     = powY;
    return lut;
}

bool EnsureLutLocked(
    ID3D11Device* device,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH,
    std::shared_ptr<const ResampleLutResources>& outStaleLut) noexcept {
    if (g_d3d->lut &&
        g_d3d->lut->srcW == srcW && g_d3d->lut->srcH == srcH &&
        g_d3d->lut->dstW == dstW && g_d3d->lut->dstH == dstH) {
        return true;
    }

    outStaleLut = std::move(g_d3d->lut);
    g_hasCachedLut.store(false, std::memory_order_release);

    auto created = CreateLutResources(device, srcW, srcH, dstW, dstH);
    if (!created) {
        return false;
    }
    g_d3d->lut = std::move(created);
    g_hasCachedLut.store(true, std::memory_order_release);
    return true;
}

struct PipelineSnapshot {
    std::shared_ptr<const ResampleStaticResources> stat{};
    std::shared_ptr<const ResampleLutResources>    lut{};
    bool                                           needCbUpload = true;
};

bool AcquirePipelineSnapshot(
    ID3D11Device* device,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH,
    const ResampleCB& cb,
    PipelineSnapshot& out) noexcept {
    std::shared_ptr<const ResampleStaticResources> staleStat;
    std::shared_ptr<const ResampleLutResources>    staleLut;
    bool ok = false;
    {
        ru::SrwExclusiveLock lock(g_d3dLock);
        if (EnsureStaticResourcesLocked(device, staleStat, staleLut) &&
            EnsureLutLocked(device, srcW, srcH, dstW, dstH, staleLut)) {
            out.stat = g_d3d->stat;
            out.lut  = g_d3d->lut;
            out.needCbUpload = !g_d3d->hasLastCb ||
                               std::memcmp(&g_d3d->lastCb, &cb, sizeof(cb)) != 0;
            if (out.needCbUpload) {
                g_d3d->lastCb    = cb;
                g_d3d->hasLastCb = true;
            }
            ok = true;
        }
    }
    return ok;
}

// POD input struct for SEH extraction (no destructors inside __try).
struct LanczosInputs {
    ID3D11DeviceContext*      d3dCtx = nullptr;
    ID3D11ShaderResourceView* srcSrv = nullptr;
    ID3D11RenderTargetView*   dstRtv = nullptr;
};

bool ExtractLanczosInputsSeh(void* ppDrawCtx, void* srcTex, LanczosInputs& out) noexcept {
    const auto ppAddr  = reinterpret_cast<uintptr_t>(ppDrawCtx);
    const auto srcAddr = reinterpret_cast<uintptr_t>(srcTex);
    if (!ru::seh::IsPlausibleUserPtr(ppAddr) || !ru::seh::IsPlausibleUserPtr(srcAddr)) {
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
                    auto* srcSrv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(srcAddr + kOffDx11TextureSrv);
                    if (ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dstRtv)) &&
                        ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srcSrv))) {
                        out.d3dCtx = d3dCtx;
                        out.dstRtv = dstRtv;
                        out.srcSrv = srcSrv;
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

bool ValidateResampleTargets(
    const LanczosInputs& in,
    uint32_t&            outSrcW,
    uint32_t&            outSrcH,
    uint32_t&            outDstW,
    uint32_t&            outDstH) noexcept {
    outSrcW = outSrcH = outDstW = outDstH = 0u;
    if (!in.d3dCtx || !in.srcSrv || !in.dstRtv) {
        return false;
    }

    ID3D11Resource* srcRes = nullptr;
    ID3D11Resource* dstRes = nullptr;
    in.srcSrv->GetResource(&srcRes);
    in.dstRtv->GetResource(&dstRes);

    D3D11_TEXTURE2D_DESC srcDesc{};
    D3D11_TEXTURE2D_DESC dstDesc{};
    const bool ok = srcRes && dstRes && srcRes != dstRes &&
                    QueryTexture2DDesc(srcRes, srcDesc) &&
                    QueryTexture2DDesc(dstRes, dstDesc);
    SafeRelease(srcRes);
    SafeRelease(dstRes);
    if (!ok || srcDesc.SampleDesc.Count != 1U || dstDesc.SampleDesc.Count != 1U) {
        return false;
    }

    ID3D11RenderTargetView* boundRtv0 = nullptr;
    in.d3dCtx->OMGetRenderTargets(1, &boundRtv0, nullptr);
    const bool rtvMatch = (boundRtv0 == in.dstRtv);
    SafeRelease(boundRtv0);
    if (!rtvMatch) {
        return false;
    }

    UINT numViewports = 1U;
    D3D11_VIEWPORT dstVp{};
    in.d3dCtx->RSGetViewports(&numViewports, &dstVp);
    if (numViewports < 1U ||
        dstVp.TopLeftX != 0.0f ||
        dstVp.TopLeftY != 0.0f ||
        dstVp.Width != static_cast<float>(dstDesc.Width) ||
        dstVp.Height != static_cast<float>(dstDesc.Height)) {
        return false;
    }

    outSrcW = srcDesc.Width;
    outSrcH = srcDesc.Height;
    outDstW = dstDesc.Width;
    outDstH = dstDesc.Height;
    return true;
}

bool RenderSignedBilinearSinc(
    const LanczosInputs& in,
    uint32_t             srcW,
    uint32_t             srcH,
    uint32_t             dstW,
    uint32_t             dstH) noexcept {
    if (srcW < kMinTextureDim || srcW > kMaxTextureDim ||
        srcH < kMinTextureDim || srcH > kMaxTextureDim ||
        dstW < kMinTextureDim || dstW > kMaxTextureDim ||
        dstH < kMinTextureDim || dstH > kMaxTextureDim) {
        return false;
    }
    if (srcW == dstW && srcH == dstH) {
        return false;
    }

    ID3D11Device* device = nullptr;
    in.d3dCtx->GetDevice(&device);
    if (!device) {
        return false;
    }

    ResampleCB cb{};
    cb.rcpSrcWidth  = 1.0f / static_cast<float>(srcW);
    cb.rcpSrcHeight = 1.0f / static_cast<float>(srcH);
    cb.srcPerDstX   = static_cast<float>(srcW) / static_cast<float>(dstW);
    cb.srcPerDstY   = static_cast<float>(srcH) / static_cast<float>(dstH);

    PipelineSnapshot snap;
    const bool acquired = AcquirePipelineSnapshot(device, srcW, srcH, dstW, dstH, cb, snap);
    device->Release();
    if (!acquired) {
        return false;
    }

    if (snap.needCbUpload && !UpdateDynamicConstantBuffer(in.d3dCtx, snap.stat->cb0, cb)) {
        ru::SrwExclusiveLock lock(g_d3dLock);
        g_d3d->hasLastCb = false;
        return false;
    }

    const bool use3x3 = (snap.lut->maxTapsX <= 3U && snap.lut->maxTapsY <= 3U);
    ID3D11PixelShader*  ps          = use3x3 ? snap.stat->ps3x3 : snap.stat->ps4x4;
    ID3D11Buffer*       cb0         = snap.stat->cb0;
    ID3D11SamplerState* linearClamp = snap.stat->linearClamp;

    SavedGraphicsState<0u, 2u, 1u, 1u, 0u, 0u, 0u, false, false, false> savedState{};
    savedState.Save(in.d3dCtx);

    in.d3dCtx->GSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->HSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->DSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->IASetInputLayout(nullptr);
    in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    in.d3dCtx->RSSetState(snap.stat->passStates.rs);
    in.d3dCtx->OMSetDepthStencilState(snap.stat->passStates.dss, 0);
    constexpr float kBlendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    in.d3dCtx->OMSetBlendState(snap.stat->passStates.bs, kBlendFactor, 0xFFFFFFFFU);
    in.d3dCtx->VSSetShader(snap.stat->vs, nullptr, 0);
    in.d3dCtx->PSSetShader(ps, nullptr, 0);
    in.d3dCtx->PSSetConstantBuffers(0, 1, &cb0);
    in.d3dCtx->PSSetSamplers(0, 1, &linearClamp);

    ID3D11ShaderResourceView* srvs[2] = {in.srcSrv, snap.lut->srv};
    in.d3dCtx->PSSetShaderResources(0, 2, srvs);
    in.d3dCtx->Draw(3, 0);

    savedState.Restore(in.d3dCtx);

    if (srcW != g_lastLoggedSrcW || srcH != g_lastLoggedSrcH ||
        dstW != g_lastLoggedDstW || dstH != g_lastLoggedDstH) {
        g_lastLoggedSrcW = srcW;
        g_lastLoggedSrcH = srcH;
        g_lastLoggedDstW = dstW;
        g_lastLoggedDstH = dstH;
        log::Debug("ResampleFix: active 1-pass Same-Sign Bilinear %s (%ux%u -> %ux%u, scale=%.2fx%.2f, p=%.2fx%.2f).",
                  use3x3 ? "3x3" : "4x4",
                  srcW, srcH, dstW, dstH,
                  snap.lut->scaleX, snap.lut->scaleY,
                  snap.lut->powX, snap.lut->powY);
    }
    return true;
}

void __fastcall Hooked_DrawRenderScaleResampleLanczos(
    void* ppDrawCtx,
    void* srcTex,
    void* lutTex) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        g_lanczosResampleObserved.store(true, std::memory_order_release);
        LanczosInputs inputs{};
        uint32_t srcW = 0u, srcH = 0u, dstW = 0u, dstH = 0u;
        if (ExtractLanczosInputsSeh(ppDrawCtx, srcTex, inputs) &&
            ValidateResampleTargets(inputs, srcW, srcH, dstW, dstH)) {
            ID3D11ShaderResourceView* postAaSrv = ConsumeDeferredPostAaResampleSrv(srcW, srcH);
            if (postAaSrv != nullptr) {
                inputs.srcSrv = postAaSrv;
            }

            const EffectiveAaScaleState aa = ResolveEffectiveAaScaleState();
            const bool fsr1ConditionalActive =
                IsConditionalFsr1Mode(aa.effectiveAa) && (aa.effectiveScale < (1.0f - 1e-4f));

            if (fsr1ConditionalActive &&
                srcW >= 320u && srcH >= 180u &&
                srcW < dstW && srcH < dstH &&
                DispatchFsr1Spatial(
                    inputs.d3dCtx, inputs.srcSrv, inputs.dstRtv,
                    srcW, srcH, dstW, dstH,
                    GetEffectiveSharpness(Config::Get()))) {
                SafeRelease(postAaSrv);
                return;
            }

            if (RenderSignedBilinearSinc(inputs, srcW, srcH, dstW, dstH)) {
                SafeRelease(postAaSrv);
                return;
            }
            SafeRelease(postAaSrv);
        }
    }

    if (*g_drawLanczosHook) {
        g_drawLanczosHook->call<void>(ppDrawCtx, srcTex, lutTex);
    }
}

struct Stage28_5Context {
    uint32_t                  viewIndex    = 0xFFFFFFFFu;
    uint32_t                  worldViewMode = 0xFFFFFFFFu;
    uint8_t                   useResample  = 0u;
    uintptr_t                 outputRtAddr = 0ULL;
    uintptr_t                 viewportAddr = 0ULL;
    ID3D11DeviceContext*      d3dCtx       = nullptr;
    ID3D11RenderTargetView*   outputRtv    = nullptr;
    ID3D11Texture2D*          ldrD3dTex    = nullptr;
    ID3D11ShaderResourceView* ldrSrv       = nullptr;
};

bool ReadStage28_5ContextSeh(uintptr_t viewAddr, uintptr_t renderCtxAddr, uintptr_t rbx, Stage28_5Context& out) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(viewAddr) || !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
        return false;
    }
    __try {
        out.viewIndex     = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.worldViewMode = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewWorldViewMode);
        out.useResample   = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewUseRenderScaleResample);
        out.outputRtAddr  = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewOutputRenderTarget);
        out.viewportAddr  = viewAddr + kOffViewOutputViewport;
        out.d3dCtx        = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!ru::seh::IsPlausibleUserPtr(out.outputRtAddr) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.d3dCtx))) {
            return false;
        }
        out.outputRtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(out.outputRtAddr + kOffDx11RtRtv0);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.outputRtv))) {
            return false;
        }
        if (out.useResample != 0u) {
            const uintptr_t ldrIdx    = static_cast<uintptr_t>(rbx & 1ULL);
            const uintptr_t ldrTexObj = *reinterpret_cast<const uintptr_t*>(viewAddr + kOffViewLdrTextureArray + ldrIdx * sizeof(uintptr_t));
            if (ru::seh::IsPlausibleUserPtr(ldrTexObj)) {
                out.ldrD3dTex = *reinterpret_cast<ID3D11Texture2D* const*>(ldrTexObj + kOffDx11TextureD3dTex);
                out.ldrSrv    = *reinterpret_cast<ID3D11ShaderResourceView* const*>(ldrTexObj + kOffDx11TextureSrv);
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFaultSite, GetExceptionCode())) {
        return false;
    }
}

void BindOutputRtAndViewportSeh(uintptr_t renderCtxAddr, uintptr_t outputRtAddr, uintptr_t viewportAddr) noexcept {
    __try {
        auto** vtbl = *reinterpret_cast<void***>(renderCtxAddr);
        if (vtbl != nullptr) {
            using FnSetRt = void(__fastcall*)(void* ctx, void* rt);
            using FnSetVp = void(__fastcall*)(void* ctx, void* vp);
            reinterpret_cast<FnSetRt>(vtbl[2])(
                reinterpret_cast<void*>(renderCtxAddr),
                reinterpret_cast<void*>(outputRtAddr));
            reinterpret_cast<FnSetVp>(vtbl[6])(
                reinterpret_cast<void*>(renderCtxAddr),
                reinterpret_cast<void*>(viewportAddr));
        }
    } __except (ru::seh::RecordFaultFilter(g_sehFaultSite, GetExceptionCode())) {
    }
}

void RunStage28_5PostAa(const SafetyHookContext& ctx) noexcept {
    Stage28_5Context s{};
    if (!ReadStage28_5ContextSeh(ctx.rsi, ctx.r14, ctx.rbx, s) ||
        s.viewIndex != 0u || s.worldViewMode != 0u) {
        return;
    }

    if (HasViewProducedDisplayResInFinalPost(0u)) {
        ID3D11ShaderResourceView* dispSrv = nullptr;
        ID3D11Texture2D*          dispTex = nullptr;
        uint32_t                  dspW    = 0u;
        uint32_t                  dspH    = 0u;
        if (GetUpscaledDisplayLdrInfo(0u, &dispSrv, &dispTex, dspW, dspH) && dispSrv != nullptr) {
            (void)BlitDisplayTexture(s.d3dCtx, dispSrv, s.outputRtv, dspW, dspH);
            BindOutputRtAndViewportSeh(ctx.r14, s.outputRtAddr, s.viewportAddr);
        }
        SafeRelease(dispTex);
        SafeRelease(dispSrv);
        return;
    }

    if (s.useResample != 0u) {
        if (s.ldrD3dTex != nullptr && s.ldrSrv != nullptr) {
            const bool allowHandoff =
                g_lanczosResampleObserved.load(std::memory_order_acquire) &&
                !ru::state::IsPhotoModeCaptureBusy();
            ExecuteDeferredPostAa(s.d3dCtx, s.ldrD3dTex, s.ldrSrv, nullptr, allowHandoff);
        }
    } else if (s.outputRtv != nullptr) {
        ID3D11Resource* outRes = nullptr;
        ID3D11Texture2D* outTex = nullptr;
        s.outputRtv->GetResource(&outRes);
        if (outRes != nullptr) {
            (void)outRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&outTex));
            outRes->Release();
        }
        if (outTex != nullptr) {
            ExecuteDeferredPostAa(s.d3dCtx, outTex, nullptr, s.outputRtv);
            outTex->Release();
        }
    }
}

void OnStage28_5Converged(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    RunStage28_5PostAa(ctx);
    DispatchPreResampleCapture(
        ctx.rsi,
        ctx.r15,
        ctx.r14,
        static_cast<uint32_t>(ctx.rbx & 1ULL));
}

bool ReadViewIndexSeh(uintptr_t viewAddr, uint32_t& outViewIndex) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        outViewIndex = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_sehFaultSite, GetExceptionCode())) {
        return false;
    }
}

void OnStage29ResampleEntry(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    uint32_t viewIndex = 0xFFFFFFFFu;
    if (ReadViewIndexSeh(ctx.rsi, viewIndex) &&
        viewIndex == 0u &&
        HasViewProducedDisplayResInFinalPost(0u)) {
        ctx.rip = kAddrStage29ResampleDone;
    }
}

void ReleaseResampleCache() noexcept {
    if (!g_hasCachedLut.load(std::memory_order_acquire)) {
        return;
    }
    std::shared_ptr<const ResampleLutResources> staleLut;
    {
        ru::SrwExclusiveLock lock(g_d3dLock);
        staleLut = std::move(g_d3d->lut);
        g_hasCachedLut.store(false, std::memory_order_release);
    }
    if (staleLut) {
        log::Debug("ResampleFix: released cached bilinear LUT (%ux%u).", staleLut->srcW, staleLut->srcH);
    }
}

void ShutdownResampleFix() noexcept {
    if (g_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (g_installed.exchange(false, std::memory_order_acq_rel)) {
        g_stage29BypassHook->reset();
        g_stage28_5ConvergedHook->reset();
        g_drawLanczosHook->reset();
        ru::hooks::DrainActiveCalls(g_activeHookCalls, 200);
    }
    std::shared_ptr<const ResampleLutResources>    staleLut;
    std::shared_ptr<const ResampleStaticResources> staleStat;
    {
        ru::SrwExclusiveLock lock(g_d3dLock);
        staleLut  = std::move(g_d3d->lut);
        staleStat = std::move(g_d3d->stat);
        g_hasCachedLut.store(false, std::memory_order_release);
        g_d3d->device        = nullptr;
        g_d3d->compileFailed = false;
        g_d3d->lastCb        = ResampleCB{};
        g_d3d->hasLastCb     = false;
    }
}

} // namespace

void InstallResampleFix() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnWorldRenderSettingsSync([](const ru::events::WorldRenderSyncEvent& evt) {
        if (!evt.needResample) {
            ReleaseResampleCache();
        }
    });
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrStage28_5Converged, kAddrDrawRootViewStart, kAddrDrawRootViewEnd,
            "WorldRenderer::drawRootView(Stage28_5Converged)", true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrStage28_5Converged, kSigStage28_5Converged, sizeof(kSigStage28_5Converged),
            "WorldRenderer::drawRootView(Stage28_5Converged)") ||
        !ru::hooks::VerifyFunctionPdataContaining(
            kAddrStage29ResampleEntry, kAddrDrawRootViewStart, kAddrDrawRootViewEnd,
            "WorldRenderer::drawRootView(Stage29Bypass)", true) ||
        !ru::hooks::VerifyPrologueBytes(
            kAddrStage29ResampleEntry, kSigStage29ResampleEntry, sizeof(kSigStage29ResampleEntry),
            "WorldRenderer::drawRootView(Stage29Bypass)")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    const bool okLanczos = tx.AddInlineVerified(
        g_drawLanczosHook,
        kAddrDrawRenderScaleResampleLanczos,
        kAddrDrawRenderScaleResampleLanczosEnd,
        kSigDrawRenderScaleLanczos,
        sizeof(kSigDrawRenderScaleLanczos),
        reinterpret_cast<void*>(&Hooked_DrawRenderScaleResampleLanczos),
        "drawRenderScaleResampleLanczos",
        true);
    const bool ok285Converged = tx.AddMidVerified(
        g_stage28_5ConvergedHook,
        kAddrStage28_5Converged,
        kSigStage28_5Converged,
        sizeof(kSigStage28_5Converged),
        &OnStage28_5Converged,
        "WorldRenderer::drawRootView(Stage28_5Converged)");
    const bool ok29Bypass = tx.AddMidVerified(
        g_stage29BypassHook,
        kAddrStage29ResampleEntry,
        kSigStage29ResampleEntry,
        sizeof(kSigStage29ResampleEntry),
        &OnStage29ResampleEntry,
        "WorldRenderer::drawRootView(Stage29Bypass)");

    if (!okLanczos || !ok285Converged || !ok29Bypass) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    ru::events::RegisterOnCleanExit(&ShutdownResampleFix);

    const bool resHighPrio = (std::fabs(GetEffectiveRenderScale(Config::Get()) - 1.0f) > 0.001f);
    for (const auto& spec : kResampleShaders) {
        PrecompileHlslShaderAsync(
            "ResampleFix", spec.src, spec.srcLen,
            spec.sourceName, spec.entryPoint, spec.profile,
            nullptr, kD3dCompileOptLevel3, resHighPrio);
    }

    log::Debug("ResampleFix: hooked PostProcessSystem::drawRenderScaleResampleLanczos @ 0x%llX.",
              static_cast<unsigned long long>(kAddrDrawRenderScaleResampleLanczos));
}

} // namespace ru::display
