// SPDX-License-Identifier: MIT
#include "display/UnleashedShadows.h"
#include "display/UnleashedShadowsShaders.h"
#include "display/D3d11Helpers.h"
#include "display/TemporalAa.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Callbacks.h"
#include "core/Memory.h"
#include "frostbite/RendererLayout.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
#include <d3d11_1.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace ru::display {
namespace {

using shadows_detail::kPcssCommonHlsl;
using shadows_detail::kPcssHalfCsHlsl;
using shadows_detail::kPcssPixelShadersHlsl;
using shadows_detail::kPcssSolidBorderCsHlsl;
using shadows_detail::kPcssTileCsHlsl;
using shadows_detail::kStockTentFastHlsl;

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

constexpr uintptr_t kRdataStart = ru::frostbite::kRdataStart;
constexpr uintptr_t kRdataEnd   = ru::frostbite::kRdataEnd;

// LightRenderer::drawShadowAccumSlice (function entry 0x1406E2BA0; chained .pdata chunk
// containing the tail draw submission is 0x1406E3B8D..0x1406E3D84).
// Straight-line tail draw submission (zero incoming branch targets in 0x1406E3D12..0x1406E3D83):
//   0x1406E3D59: 48 8B 07              mov rax, qword ptr [rdi]
//   0x1406E3D5C: FF 90 E0 00 00 00     call qword ptr [rax + 0xe0] ; Dx11RenderContext::drawImmediate
//   0x1406E3D62: 48 8B 07              mov rax, qword ptr [rdi]
//   0x1406E3D65: 48 8B CF              mov rcx, rdi
//   0x1406E3D68: FF 50 48              call qword ptr [rax + 0x48] ; Dx11RenderContext::clearShaderResources
//   0x1406E3D6B: 44 0F 28 94 24 40 15 00 00  movaps xmm10, [rsp+0x1540] (epilogue)
constexpr uintptr_t kAddrDrawShadowAccumChunkBegin = 0x1406E3B8DULL;
constexpr uintptr_t kAddrDrawShadowAccumChunkEnd   = 0x1406E3D84ULL;
constexpr uintptr_t kAddrDrawShadowAccumMid        = 0x1406E3D59ULL;
constexpr uintptr_t kAddrDrawShadowAccumResume     = 0x1406E3D6BULL;

constexpr uint8_t kSigDrawShadowAccumMid[18] = {
    0x48, 0x8B, 0x07,                   // mov rax, qword ptr [rdi]
    0xFF, 0x90, 0xE0, 0x00, 0x00, 0x00, // call qword ptr [rax + 0xe0]
    0x48, 0x8B, 0x07,                   // mov rax, qword ptr [rdi]
    0x48, 0x8B, 0xCF,                   // mov rcx, rdi
    0xFF, 0x50, 0x48,                   // call qword ptr [rax + 0x48]
};

// Dx11RenderContext::flushState (primary prologue .pdata chunk 0x1405EE0D0..0x1405EE0DA).
// Idempotent: flushes pending CB0..CB3 (including ring-buffer PSSetConstantBuffers1) and
// RS/DS/BS state into ID3D11DeviceContext, then clears all dirty flags. Calling this before
// Cascade 0's compute pipeline guarantees live FrostbiteGlobals cb0 is bound to PS b0.
constexpr uintptr_t kAddrFlushState    = 0x1405EE0D0ULL;
constexpr uintptr_t kAddrFlushStateEnd = 0x1405EE0DAULL;

constexpr uint8_t kSigFlushState[10] = {
    0x40, 0x55,             // push rbp
    0x57,                   // push rdi
    0x48, 0x8B, 0xEC,       // mov rbp, rsp
    0x48, 0x83, 0xEC, 0x68, // sub rsp, 0x68
};

// Verified Frostbite LightRenderer / WorldRenderSettings / Dx11RenderContext offsets:
constexpr uintptr_t kOffLightRendererSettings     = 0x0218ULL; // WorldRenderSettings*
constexpr uintptr_t kOffWrsShadowmapQuality       = 0x0054ULL; // uint32_t (1 = Pcf4x4, 352-byte cb0)
constexpr uintptr_t kOffWrsMultisampleCount       = 0x00A0ULL; // uint32_t (1 on Win32)
constexpr uintptr_t kOffWrsTransShadowmapsEnable  = 0x00F1ULL; // uint8_t

using ru::hooks::kSafetyHookMidRspShift;
constexpr uintptr_t kOffStackUseTransitionBlend   = 0x0030ULL; // [rsp + 0x30] uint8_t
constexpr uintptr_t kOffFrameTransTex             = 0x0050ULL; // [rbp + 0x50] Dx11Texture*
constexpr uintptr_t kOffFrameSliceIndex           = 0x1518ULL; // [rbp + 0x1518] uint32_t param_8
constexpr uintptr_t kOffFrameSliceCount           = 0x1520ULL; // [rbp + 0x1520] uint32_t param_9

constexpr uintptr_t kOffDx11CtxD3dContext         = ru::frostbite::render::kOffDx11CtxD3dContext; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11CtxCachedPS           = 0x1D00ULL; // cached Dx11PixelShader*
constexpr uintptr_t kOffDx11CtxCachedCS           = 0x1D18ULL; // cached Dx11ComputeShader*
constexpr uintptr_t kOffDx11CtxVtblClearSrvs      = 0x0048ULL; // Dx11RenderContext::clearShaderResources
constexpr uintptr_t kOffDx11CtxVtblDrawImmediate  = 0x00E0ULL; // Dx11RenderContext::drawImmediate

constexpr uint32_t kFlagSampleTrans = 1U << 0;
constexpr uint32_t kFlagTemporalTaa = 1U << 1;

// Real astronomical solar angular diameter = 0.533 deg -> tan(0.2665 deg) = 0.0046513
// (matches nighttime lunar disc ~0.52 deg as well).
// kMaxFilterPx is defined at 4096 and auto-scaled in HLSL by shadowRes / 4096 (18 px at 3072).
constexpr float kTanHalfSunAngle = 0.0046513f;
constexpr float kMaxBlockerDistM = 30.0f;
constexpr float kMaxFilterPx     = 24.0f;
constexpr float kMinFilterPx     = 0.85f;

constexpr uint32_t kMinTargetDim = 64u;
constexpr uint32_t kMaxTargetDim = 16384u;

using FnDrawImmediate        = void(__fastcall*)(void* renderCtx, void* drawParams);
using FnClearShaderResources = void(__fastcall*)(void* renderCtx);
using FnFlushState           = uint64_t(__fastcall*)(void* renderCtx);

// ============================================================================
// Constant Buffer (Slot b4 -- outside Frostbite flushState's b0..b3 range)
// ============================================================================

struct alignas(16) PcssParamsCB {
    uint32_t sliceIndex      = 0U;
    uint32_t sliceCount      = 4U;
    uint32_t flags           = 0U;
    float    tanHalfSunAngle = kTanHalfSunAngle;

    float    maxBlockerDistM = kMaxBlockerDistM;
    float    maxFilterPx     = kMaxFilterPx;
    float    minFilterPx     = kMinFilterPx;
    uint32_t temporalPhase   = 0U;
};
static_assert(sizeof(PcssParamsCB) == 32, "PcssParamsCB size mismatch");

// ============================================================================
// Global Hook & D3D11 Resource State (SRWLOCK + Zero TLS)
// ============================================================================

ru::NoDestruct<SafetyHookMid> g_drawShadowAccumMidHook;
std::atomic<bool>             g_installed{false};
std::atomic<bool>             g_enabled{false};
std::atomic<bool>             g_shuttingDown{false};
std::atomic<bool>             g_flushStateVerified{false};
std::atomic<uint32_t>         g_activeHookCalls{0};
std::atomic<int>              g_lastLoggedState{-1}; // -1=init, 0=stock, 1=pcss_tiered, 2=pcss_fallback

SRWLOCK             g_d3dLock           = SRWLOCK_INIT;
bool                g_compileFailed     = false;
bool                g_pcssCompileFailed = false;
const ID3D11Device* g_failedDevice      = nullptr;

struct ShadowD3dState {
    ID3D11Device* device = nullptr;

    // Indexed by [transEnable ? 1 : 0] (and [temporalTaa ? 1 : 0] where temporal-coupled)
    ID3D11PixelShader*   psFastC3[2]{};
    ID3D11PixelShader*   psFastC2[2][2]{};
    ID3D11PixelShader*   psFastC1[2][2]{};
    ID3D11PixelShader*   psReconstruct[2][2]{};
    ID3D11PixelShader*   psStockFast[2]{};
    ID3D11ComputeShader* csClassify[2]{};
    ID3D11ComputeShader* csHalfPcss[2][2]{};

    // Trans-independent compute shaders
    ID3D11ComputeShader* csDilate       = nullptr;
    ID3D11ComputeShader* csSolidBorder  = nullptr;
    ID3D11ComputeShader* csHalfBilat[2]{};

    ID3D11Buffer*       cbParams   = nullptr;
    ID3D11SamplerState* pointClamp = nullptr;

    // Resolution-matched Cascade 0 intermediate buffers (resized lazily on render-scale/resolution change)
    uint32_t targetW = 0u;
    uint32_t targetH = 0u;
    uint32_t tileW   = 0u;
    uint32_t tileH   = 0u;

    ID3D11Texture2D*           tileTexA = nullptr;
    ID3D11ShaderResourceView*  tileSrvA = nullptr;
    ID3D11UnorderedAccessView* tileUavA = nullptr;
    ID3D11Texture2D*           tileTexB = nullptr;
    ID3D11ShaderResourceView*  tileSrvB = nullptr;
    ID3D11UnorderedAccessView* tileUavB = nullptr;

    ID3D11Texture2D*           halfTexA = nullptr;
    ID3D11ShaderResourceView*  halfSrvA = nullptr;
    ID3D11UnorderedAccessView* halfUavA = nullptr;
    ID3D11Texture2D*           halfTexB = nullptr;
    ID3D11ShaderResourceView*  halfSrvB = nullptr;
    ID3D11UnorderedAccessView* halfUavB = nullptr;

    ID3D11Texture2D*           halfDTex = nullptr;
    ID3D11ShaderResourceView*  halfDSrv = nullptr;
    ID3D11UnorderedAccessView* halfDUav = nullptr;

    ID3D11Buffer*              penumbraTileBuf     = nullptr;
    ID3D11ShaderResourceView*  penumbraTileSrv     = nullptr;
    ID3D11UnorderedAccessView* penumbraTileUav     = nullptr;
    ID3D11Buffer*              solidTileBuf        = nullptr;
    ID3D11ShaderResourceView*  solidTileSrv        = nullptr;
    ID3D11UnorderedAccessView* solidTileUav        = nullptr;
    ID3D11Buffer*              indirectArgsBuf     = nullptr;
    ID3D11UnorderedAccessView* indirectArgsUav     = nullptr;
    ID3D11Buffer*              indirectArgsInitBuf = nullptr;
};

ShadowD3dState g_d3d{};

struct ShadowD3dSnapshot {
    ID3D11PixelShader*         ps                  = nullptr;
    ID3D11PixelShader*         psFallbackC1        = nullptr;
    ID3D11ComputeShader*       csClassify          = nullptr;
    ID3D11ComputeShader*       csDilate            = nullptr;
    ID3D11ComputeShader*       csSolidBorder       = nullptr;
    ID3D11ComputeShader*       csHalfPcss          = nullptr;
    ID3D11ComputeShader*       csHalfBilat         = nullptr;
    ID3D11Buffer*              cbParams            = nullptr;
    ID3D11SamplerState*        pointClamp          = nullptr;
    ID3D11ShaderResourceView*  tileSrvA            = nullptr;
    ID3D11UnorderedAccessView* tileUavA            = nullptr;
    ID3D11ShaderResourceView*  tileSrvB            = nullptr;
    ID3D11UnorderedAccessView* tileUavB            = nullptr;
    ID3D11ShaderResourceView*  halfSrvA            = nullptr;
    ID3D11UnorderedAccessView* halfUavA            = nullptr;
    ID3D11ShaderResourceView*  halfSrvB            = nullptr;
    ID3D11UnorderedAccessView* halfUavB            = nullptr;
    ID3D11ShaderResourceView*  halfDSrv            = nullptr;
    ID3D11UnorderedAccessView* halfDUav            = nullptr;
    ID3D11ShaderResourceView*  penumbraTileSrv     = nullptr;
    ID3D11UnorderedAccessView* penumbraTileUav     = nullptr;
    ID3D11ShaderResourceView*  solidTileSrv        = nullptr;
    ID3D11UnorderedAccessView* solidTileUav        = nullptr;
    ID3D11Buffer*              indirectArgsBuf     = nullptr;
    ID3D11UnorderedAccessView* indirectArgsUav     = nullptr;
    ID3D11Buffer*              indirectArgsInitBuf = nullptr;
    uint32_t                   tileW               = 0u;
    uint32_t                   tileH               = 0u;
    bool                       hasC0Targets        = false;

    void Release() noexcept {
        SafeRelease(indirectArgsInitBuf);
        SafeRelease(indirectArgsUav);
        SafeRelease(indirectArgsBuf);
        SafeRelease(solidTileUav);
        SafeRelease(solidTileSrv);
        SafeRelease(penumbraTileUav);
        SafeRelease(penumbraTileSrv);
        SafeRelease(halfDUav);
        SafeRelease(halfDSrv);
        SafeRelease(halfUavB);
        SafeRelease(halfSrvB);
        SafeRelease(halfUavA);
        SafeRelease(halfSrvA);
        SafeRelease(tileUavB);
        SafeRelease(tileSrvB);
        SafeRelease(tileUavA);
        SafeRelease(tileSrvA);
        SafeRelease(pointClamp);
        SafeRelease(cbParams);
        SafeRelease(csHalfBilat);
        SafeRelease(csHalfPcss);
        SafeRelease(csSolidBorder);
        SafeRelease(csDilate);
        SafeRelease(csClassify);
        SafeRelease(psFallbackC1);
        SafeRelease(ps);
        tileW        = 0u;
        tileH        = 0u;
        hasC0Targets = false;
    }
};

void ReleaseIntermediateTargetsLocked() noexcept {
    SafeRelease(g_d3d.indirectArgsInitBuf);
    SafeRelease(g_d3d.indirectArgsUav);
    SafeRelease(g_d3d.indirectArgsBuf);
    SafeRelease(g_d3d.solidTileUav);
    SafeRelease(g_d3d.solidTileSrv);
    SafeRelease(g_d3d.solidTileBuf);
    SafeRelease(g_d3d.penumbraTileUav);
    SafeRelease(g_d3d.penumbraTileSrv);
    SafeRelease(g_d3d.penumbraTileBuf);
    SafeRelease(g_d3d.halfDUav);
    SafeRelease(g_d3d.halfDSrv);
    SafeRelease(g_d3d.halfDTex);
    SafeRelease(g_d3d.halfUavB);
    SafeRelease(g_d3d.halfSrvB);
    SafeRelease(g_d3d.halfTexB);
    SafeRelease(g_d3d.halfUavA);
    SafeRelease(g_d3d.halfSrvA);
    SafeRelease(g_d3d.halfTexA);
    SafeRelease(g_d3d.tileUavB);
    SafeRelease(g_d3d.tileSrvB);
    SafeRelease(g_d3d.tileTexB);
    SafeRelease(g_d3d.tileUavA);
    SafeRelease(g_d3d.tileSrvA);
    SafeRelease(g_d3d.tileTexA);
    g_d3d.targetW = 0u;
    g_d3d.targetH = 0u;
    g_d3d.tileW   = 0u;
    g_d3d.tileH   = 0u;
}

void ReleasePcssShadersLocked() noexcept {
    ReleaseIntermediateTargetsLocked();
    SafeRelease(g_d3d.csHalfBilat[0]);
    SafeRelease(g_d3d.csHalfBilat[1]);
    SafeRelease(g_d3d.csSolidBorder);
    SafeRelease(g_d3d.csDilate);
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            SafeRelease(g_d3d.csHalfPcss[i][j]);
            SafeRelease(g_d3d.psReconstruct[i][j]);
            SafeRelease(g_d3d.psFastC1[i][j]);
            SafeRelease(g_d3d.psFastC2[i][j]);
        }
        SafeRelease(g_d3d.csClassify[i]);
        SafeRelease(g_d3d.psFastC3[i]);
    }
}

void ReleaseAllD3dResourcesLocked() noexcept {
    ReleasePcssShadersLocked();
    SafeRelease(g_d3d.pointClamp);
    SafeRelease(g_d3d.cbParams);
    for (int i = 0; i < 2; ++i) {
        SafeRelease(g_d3d.psStockFast[i]);
    }
    SafeRelease(g_d3d.device);
}

bool CreateRwTextureLocked(
    ID3D11Device* dev,
    uint32_t w,
    uint32_t h,
    DXGI_FORMAT fmt,
    ID3D11Texture2D*& outTex,
    ID3D11ShaderResourceView*& outSrv,
    ID3D11UnorderedAccessView*& outUav) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = w;
    td.Height           = h;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) || !outTex) {
        return false;
    }
    if (FAILED(dev->CreateShaderResourceView(outTex, nullptr, &outSrv)) || !outSrv) {
        return false;
    }
    if (FAILED(dev->CreateUnorderedAccessView(outTex, nullptr, &outUav)) || !outUav) {
        return false;
    }
    return true;
}

bool CreateStructuredUintBufferLocked(
    ID3D11Device* dev,
    uint32_t elemCount,
    ID3D11Buffer*& outBuf,
    ID3D11ShaderResourceView*& outSrv,
    ID3D11UnorderedAccessView*& outUav) noexcept {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth           = elemCount * sizeof(uint32_t);
    bd.Usage               = D3D11_USAGE_DEFAULT;
    bd.BindFlags           = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(uint32_t);
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &outBuf)) || !outBuf) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format              = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension       = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0u;
    sd.Buffer.NumElements  = elemCount;
    if (FAILED(dev->CreateShaderResourceView(outBuf, &sd, &outSrv)) || !outSrv) {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format              = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.FirstElement = 0u;
    ud.Buffer.NumElements  = elemCount;
    if (FAILED(dev->CreateUnorderedAccessView(outBuf, &ud, &outUav)) || !outUav) {
        return false;
    }
    return true;
}

bool CreateIndirectArgsBuffersLocked(
    ID3D11Device* dev,
    ID3D11Buffer*& outBuf,
    ID3D11UnorderedAccessView*& outUav,
    ID3D11Buffer*& outInitBuf) noexcept {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 6u * sizeof(uint32_t);
    bd.Usage     = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &outBuf)) || !outBuf) {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format              = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.FirstElement = 0u;
    ud.Buffer.NumElements  = 6u;
    if (FAILED(dev->CreateUnorderedAccessView(outBuf, &ud, &outUav)) || !outUav) {
        return false;
    }

    static constexpr uint32_t kInitArgs[6] = { 0u, 1u, 1u, 0u, 1u, 1u };
    D3D11_BUFFER_DESC initBd{};
    initBd.ByteWidth = sizeof(kInitArgs);
    initBd.Usage     = D3D11_USAGE_DEFAULT;
    initBd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = kInitArgs;
    return SUCCEEDED(dev->CreateBuffer(&initBd, &initData, &outInitBuf)) && outInitBuf != nullptr;
}

bool EnsureIntermediateTargetsLocked(ID3D11Device* dev, uint32_t w, uint32_t h) noexcept {
    if (w < kMinTargetDim || h < kMinTargetDim || w > kMaxTargetDim || h > kMaxTargetDim) {
        return false;
    }
    if (g_d3d.targetW == w && g_d3d.targetH == h && g_d3d.tileSrvB != nullptr && g_d3d.halfSrvB != nullptr &&
        g_d3d.halfDSrv != nullptr && g_d3d.penumbraTileSrv != nullptr && g_d3d.solidTileSrv != nullptr &&
        g_d3d.indirectArgsUav != nullptr && g_d3d.indirectArgsInitBuf != nullptr) {
        return true;
    }

    ReleaseIntermediateTargetsLocked();

    const uint32_t tileW = (w + 15u) / 16u;
    const uint32_t tileH = (h + 15u) / 16u;
    const uint32_t halfW = (w + 1u) / 2u;
    const uint32_t halfH = (h + 1u) / 2u;
    const uint32_t maxTiles = tileW * tileH;

    const bool ok =
        CreateRwTextureLocked(dev, tileW, tileH, DXGI_FORMAT_R8_UINT, g_d3d.tileTexA, g_d3d.tileSrvA, g_d3d.tileUavA) &&
        CreateRwTextureLocked(dev, tileW, tileH, DXGI_FORMAT_R8_UINT, g_d3d.tileTexB, g_d3d.tileSrvB, g_d3d.tileUavB) &&
        CreateRwTextureLocked(dev, halfW, halfH, DXGI_FORMAT_R8G8_UNORM, g_d3d.halfTexA, g_d3d.halfSrvA, g_d3d.halfUavA) &&
        CreateRwTextureLocked(dev, halfW, halfH, DXGI_FORMAT_R8G8_UNORM, g_d3d.halfTexB, g_d3d.halfSrvB, g_d3d.halfUavB) &&
        CreateRwTextureLocked(dev, halfW, halfH, DXGI_FORMAT_R16_FLOAT, g_d3d.halfDTex, g_d3d.halfDSrv, g_d3d.halfDUav) &&
        CreateStructuredUintBufferLocked(dev, maxTiles, g_d3d.penumbraTileBuf, g_d3d.penumbraTileSrv, g_d3d.penumbraTileUav) &&
        CreateStructuredUintBufferLocked(dev, maxTiles, g_d3d.solidTileBuf, g_d3d.solidTileSrv, g_d3d.solidTileUav) &&
        CreateIndirectArgsBuffersLocked(dev, g_d3d.indirectArgsBuf, g_d3d.indirectArgsUav, g_d3d.indirectArgsInitBuf);

    if (!ok) {
        ReleaseIntermediateTargetsLocked();
        log::Warn("UnleashedShadows: failed to allocate C0 intermediate targets (%ux%u); using C1 fallback.", w, h);
        return false;
    }

    g_d3d.targetW = w;
    g_d3d.targetH = h;
    g_d3d.tileW   = tileW;
    g_d3d.tileH   = tileH;
    return true;
}

bool CompileShadowShaderLocked(
    const char* src,
    size_t srcLen,
    const char* entry,
    const char* target,
    bool hasTransSlot,
    bool temporalTaa,
    ID3DBlob*& outBlob) noexcept {
    const D3D_SHADER_MACRO defines[3] = {
        {"RU_HAS_TRANS_SLOT", hasTransSlot ? "1" : "0"},
        {"RU_TEMPORAL_TAA", temporalTaa ? "1" : "0"},
        {nullptr, nullptr},
    };
    return CompileHlslShader("UnleashedShadows", src, srcLen, entry, entry, target, outBlob, defines);
}

bool CreatePSLocked(
    ID3D11Device* dev,
    const std::string& src,
    const char* entry,
    bool hasTransSlot,
    bool temporalTaa,
    ID3D11PixelShader*& outPs) noexcept {
    ID3DBlob* blob = nullptr;
    if (!CompileShadowShaderLocked(src.data(), src.size(), entry, "ps_5_0", hasTransSlot, temporalTaa, blob)) {
        return false;
    }
    const HRESULT hr = dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outPs);
    SafeRelease(blob);
    return SUCCEEDED(hr) && outPs != nullptr;
}

bool CreateCSLocked(
    ID3D11Device* dev,
    const std::string& src,
    const char* entry,
    bool hasTransSlot,
    bool temporalTaa,
    ID3D11ComputeShader*& outCs) noexcept {
    ID3DBlob* blob = nullptr;
    if (!CompileShadowShaderLocked(src.data(), src.size(), entry, "cs_5_0", hasTransSlot, temporalTaa, blob)) {
        return false;
    }
    const HRESULT hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outCs);
    SafeRelease(blob);
    return SUCCEEDED(hr) && outCs != nullptr;
}

void PrecompileShadowShaderAsync(
    const char* src,
    size_t srcLen,
    const char* entry,
    const char* target,
    bool hasTransSlot,
    bool temporalTaa,
    bool highPriority) noexcept {
    const D3D_SHADER_MACRO defines[3] = {
        {"RU_HAS_TRANS_SLOT", hasTransSlot ? "1" : "0"},
        {"RU_TEMPORAL_TAA", temporalTaa ? "1" : "0"},
        {nullptr, nullptr},
    };
    PrecompileHlslShaderAsync("UnleashedShadows", src, srcLen, entry, entry, target, defines,
                              kD3dCompileOptLevel3, highPriority);
}

void PrecompileStockShadowShadersAsync() noexcept {
    for (int t = 0; t < 2; ++t) {
        PrecompileShadowShaderAsync(
            kStockTentFastHlsl, sizeof(kStockTentFastHlsl) - 1,
            "PS_StockTentFast", "ps_5_0", t != 0, false, /*highPriority=*/true);
    }
}

void PrecompilePcssShadowShadersAsync() noexcept {
    std::string psSrc;
    psSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssPixelShadersHlsl));
    psSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    psSrc.append(kPcssPixelShadersHlsl, sizeof(kPcssPixelShadersHlsl) - 1);

    std::string tileCsSrc;
    tileCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssTileCsHlsl));
    tileCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    tileCsSrc.append(kPcssTileCsHlsl, sizeof(kPcssTileCsHlsl) - 1);

    std::string halfCsSrc;
    halfCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssHalfCsHlsl));
    halfCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    halfCsSrc.append(kPcssHalfCsHlsl, sizeof(kPcssHalfCsHlsl) - 1);

    for (int t = 0; t < 2; ++t) {
        const bool hasTrans = (t != 0);
        PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_FastC3_1Tap", "ps_5_0", hasTrans, false, true);
        PrecompileShadowShaderAsync(tileCsSrc.data(), tileCsSrc.size(), "CS_ClassifyQtr5_Core", "cs_5_0", hasTrans, false, true);
        for (int tm = 0; tm < 2; ++tm) {
            const bool temporalTaa = (tm != 0);
            PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_FastC2_4Tap", "ps_5_0", hasTrans, temporalTaa, true);
            PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_FastC1_GatePcss", "ps_5_0", hasTrans, temporalTaa, true);
            PrecompileShadowShaderAsync(psSrc.data(), psSrc.size(), "PS_C0_Reconstruct", "ps_5_0", hasTrans, temporalTaa, true);
            PrecompileShadowShaderAsync(halfCsSrc.data(), halfCsSrc.size(), "CS_C0_HalfPcss", "cs_5_0", hasTrans, temporalTaa, true);
        }
    }
    PrecompileShadowShaderAsync(tileCsSrc.data(), tileCsSrc.size(), "CS_DilateTile3x3_Core", "cs_5_0", false, false, true);
    std::string borderCsSrc;
    borderCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssSolidBorderCsHlsl));
    borderCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    borderCsSrc.append(kPcssSolidBorderCsHlsl, sizeof(kPcssSolidBorderCsHlsl) - 1);
    PrecompileShadowShaderAsync(borderCsSrc.data(), borderCsSrc.size(), "CS_C0_SolidBorder", "cs_5_0", false, false, true);
    PrecompileShadowShaderAsync(halfCsSrc.data(), halfCsSrc.size(), "CS_C0_HalfBilateral", "cs_5_0", false, false, true);
    PrecompileShadowShaderAsync(halfCsSrc.data(), halfCsSrc.size(), "CS_C0_HalfBilateral", "cs_5_0", false, true, true);
}

bool InitializeCoreShadersLocked(ID3D11Device* dev) noexcept {
    const std::string stockSrc(kStockTentFastHlsl, sizeof(kStockTentFastHlsl) - 1);

    bool ok = true;
    for (int t = 0; t < 2 && ok; ++t) {
        ok = ok && CreatePSLocked(dev, stockSrc, "PS_StockTentFast", t != 0, false, g_d3d.psStockFast[t]);
    }

    if (ok) {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth      = sizeof(PcssParamsCB);
        cbd.Usage          = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ok = ok && SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &g_d3d.cbParams));
    }

    if (ok) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD         = 0.0f;
        sd.MaxLOD         = D3D11_FLOAT32_MAX;
        ok = ok && SUCCEEDED(dev->CreateSamplerState(&sd, &g_d3d.pointClamp));
    }

    return ok;
}

bool InitializePcssShadersLocked(ID3D11Device* dev) noexcept {
    std::string psSrc;
    psSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssPixelShadersHlsl));
    psSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    psSrc.append(kPcssPixelShadersHlsl, sizeof(kPcssPixelShadersHlsl) - 1);

    std::string tileCsSrc;
    tileCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssTileCsHlsl));
    tileCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    tileCsSrc.append(kPcssTileCsHlsl, sizeof(kPcssTileCsHlsl) - 1);

    std::string halfCsSrc;
    halfCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssHalfCsHlsl));
    halfCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    halfCsSrc.append(kPcssHalfCsHlsl, sizeof(kPcssHalfCsHlsl) - 1);

    std::string borderCsSrc;
    borderCsSrc.reserve(sizeof(kPcssCommonHlsl) + sizeof(kPcssSolidBorderCsHlsl));
    borderCsSrc.append(kPcssCommonHlsl, sizeof(kPcssCommonHlsl) - 1);
    borderCsSrc.append(kPcssSolidBorderCsHlsl, sizeof(kPcssSolidBorderCsHlsl) - 1);

    bool ok = true;
    for (int t = 0; t < 2 && ok; ++t) {
        const bool hasTrans = (t != 0);
        ok = ok && CreatePSLocked(dev, psSrc, "PS_FastC3_1Tap", hasTrans, false, g_d3d.psFastC3[t]);
        ok = ok && CreateCSLocked(dev, tileCsSrc, "CS_ClassifyQtr5_Core", hasTrans, false, g_d3d.csClassify[t]);
        for (int tm = 0; tm < 2 && ok; ++tm) {
            const bool temporalTaa = (tm != 0);
            ok = ok && CreatePSLocked(dev, psSrc, "PS_FastC2_4Tap", hasTrans, temporalTaa, g_d3d.psFastC2[t][tm]);
            ok = ok && CreatePSLocked(dev, psSrc, "PS_FastC1_GatePcss", hasTrans, temporalTaa, g_d3d.psFastC1[t][tm]);
            ok = ok && CreatePSLocked(dev, psSrc, "PS_C0_Reconstruct", hasTrans, temporalTaa, g_d3d.psReconstruct[t][tm]);
            ok = ok && CreateCSLocked(dev, halfCsSrc, "CS_C0_HalfPcss", hasTrans, temporalTaa, g_d3d.csHalfPcss[t][tm]);
        }
    }
    ok = ok && CreateCSLocked(dev, tileCsSrc, "CS_DilateTile3x3_Core", false, false, g_d3d.csDilate);
    ok = ok && CreateCSLocked(dev, borderCsSrc, "CS_C0_SolidBorder", false, false, g_d3d.csSolidBorder);
    ok = ok && CreateCSLocked(dev, halfCsSrc, "CS_C0_HalfBilateral", false, false, g_d3d.csHalfBilat[0]);
    ok = ok && CreateCSLocked(dev, halfCsSrc, "CS_C0_HalfBilateral", false, true, g_d3d.csHalfBilat[1]);
    return ok;
}

bool AcquireD3dSnapshot(
    ID3D11Device* dev,
    bool pcssMode,
    bool transEnable,
    bool temporalTaa,
    uint32_t sliceIndex,
    bool wantC0Compute,
    uint32_t depthW,
    uint32_t depthH,
    ShadowD3dSnapshot& out) noexcept {
    if (!dev) {
        return false;
    }

    AcquireSRWLockExclusive(&g_d3dLock);
    if ((g_d3d.device != nullptr && g_d3d.device != dev) ||
        (g_failedDevice != nullptr && g_failedDevice != dev)) {
        ReleaseAllD3dResourcesLocked();
        g_compileFailed     = false;
        g_pcssCompileFailed = false;
        g_failedDevice      = nullptr;
    }

    bool ready = (g_d3d.device == dev && g_d3d.cbParams != nullptr && g_d3d.pointClamp != nullptr &&
                  g_d3d.psStockFast[0] != nullptr && g_d3d.psStockFast[1] != nullptr);

    if (!ready && !g_compileFailed) {
        if (InitializeCoreShadersLocked(dev)) {
            dev->AddRef();
            g_d3d.device   = dev;
            g_failedDevice = nullptr;
            ready = true;
        } else {
            ReleaseAllD3dResourcesLocked();
            g_compileFailed = true;
            g_failedDevice  = dev;
            log::Error("UnleashedShadows: failed to initialize core D3D11 shadow resources.");
        }
    }

    if (ready && pcssMode) {
        const bool pcssReady =
            (g_d3d.psReconstruct[0][0] != nullptr && g_d3d.psReconstruct[1][1] != nullptr &&
             g_d3d.psFastC1[0][0] != nullptr && g_d3d.psFastC1[1][1] != nullptr &&
             g_d3d.psFastC2[0][0] != nullptr && g_d3d.psFastC2[1][1] != nullptr &&
             g_d3d.psFastC3[0] != nullptr && g_d3d.psFastC3[1] != nullptr &&
             g_d3d.csClassify[0] != nullptr && g_d3d.csClassify[1] != nullptr &&
             g_d3d.csHalfPcss[0][0] != nullptr && g_d3d.csHalfPcss[1][1] != nullptr &&
             g_d3d.csDilate != nullptr && g_d3d.csSolidBorder != nullptr &&
             g_d3d.csHalfBilat[0] != nullptr && g_d3d.csHalfBilat[1] != nullptr);
        if (!pcssReady) {
            if (!g_pcssCompileFailed) {
                if (!InitializePcssShadersLocked(dev)) {
                    ReleasePcssShadersLocked();
                    g_pcssCompileFailed = true;
                    g_failedDevice      = dev;
                    ready               = false;
                    log::Error("UnleashedShadows: failed to initialize PCSS D3D11 shadow shaders.");
                }
            } else {
                ready = false;
            }
        }
    }

    if (ready) {
        const int t  = transEnable ? 1 : 0;
        const int tm = temporalTaa ? 1 : 0;
        if (!pcssMode) {
            out.ps = g_d3d.psStockFast[t];
        } else if (sliceIndex >= 3u) {
            out.ps = g_d3d.psFastC3[t];
        } else if (sliceIndex == 2u) {
            out.ps = g_d3d.psFastC2[t][tm];
        } else if (sliceIndex == 1u) {
            out.ps = g_d3d.psFastC1[t][tm];
        } else {
            out.ps           = g_d3d.psReconstruct[t][tm];
            out.psFallbackC1 = g_d3d.psFastC1[t][tm];
            out.psFallbackC1->AddRef();

            if (wantC0Compute && EnsureIntermediateTargetsLocked(dev, depthW, depthH)) {
                out.csClassify          = g_d3d.csClassify[t];
                out.csDilate            = g_d3d.csDilate;
                out.csSolidBorder       = g_d3d.csSolidBorder;
                out.csHalfPcss          = g_d3d.csHalfPcss[t][tm];
                out.csHalfBilat         = g_d3d.csHalfBilat[tm];
                out.tileSrvA            = g_d3d.tileSrvA;
                out.tileUavA            = g_d3d.tileUavA;
                out.tileSrvB            = g_d3d.tileSrvB;
                out.tileUavB            = g_d3d.tileUavB;
                out.halfSrvA            = g_d3d.halfSrvA;
                out.halfUavA            = g_d3d.halfUavA;
                out.halfSrvB            = g_d3d.halfSrvB;
                out.halfUavB            = g_d3d.halfUavB;
                out.halfDSrv            = g_d3d.halfDSrv;
                out.halfDUav            = g_d3d.halfDUav;
                out.penumbraTileSrv     = g_d3d.penumbraTileSrv;
                out.penumbraTileUav     = g_d3d.penumbraTileUav;
                out.solidTileSrv        = g_d3d.solidTileSrv;
                out.solidTileUav        = g_d3d.solidTileUav;
                out.indirectArgsBuf     = g_d3d.indirectArgsBuf;
                out.indirectArgsUav     = g_d3d.indirectArgsUav;
                out.indirectArgsInitBuf = g_d3d.indirectArgsInitBuf;
                out.tileW               = g_d3d.tileW;
                out.tileH               = g_d3d.tileH;
                out.hasC0Targets        = true;

                out.csClassify->AddRef();
                out.csDilate->AddRef();
                out.csSolidBorder->AddRef();
                out.csHalfPcss->AddRef();
                out.csHalfBilat->AddRef();
                out.tileSrvA->AddRef();
                out.tileUavA->AddRef();
                out.tileSrvB->AddRef();
                out.tileUavB->AddRef();
                out.halfSrvA->AddRef();
                out.halfUavA->AddRef();
                out.halfSrvB->AddRef();
                out.halfUavB->AddRef();
                out.halfDSrv->AddRef();
                out.halfDUav->AddRef();
                out.penumbraTileSrv->AddRef();
                out.penumbraTileUav->AddRef();
                out.solidTileSrv->AddRef();
                out.solidTileUav->AddRef();
                out.indirectArgsBuf->AddRef();
                out.indirectArgsUav->AddRef();
                out.indirectArgsInitBuf->AddRef();
            }
        }

        out.cbParams   = g_d3d.cbParams;
        out.pointClamp = g_d3d.pointClamp;
        out.ps->AddRef();
        out.cbParams->AddRef();
        out.pointClamp->AddRef();
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    return ready;
}

// ============================================================================
// SEH State Extraction & Tiered PCSS / C0 Half-Res Compute Submission
// ============================================================================

struct ShadowSliceContext {
    void*                  renderCtx        = nullptr;
    void*                  drawParams       = nullptr;
    ID3D11DeviceContext*   d3dCtx           = nullptr;
    FnDrawImmediate        fnDrawImmediate  = nullptr;
    FnClearShaderResources fnClearSrvs      = nullptr;
    uint32_t               sliceIndex       = 0U;
    uint32_t               sliceCount       = 4U;
    bool                   transEnable      = false;
    bool                   hasTransTex      = false;
};

ru::seh::FaultSite g_faultExtract{"UnleashedShadows::ExtractSliceContext"};
ru::seh::FaultSite g_faultDepthDim{"UnleashedShadows::QueryDepthDims"};
ru::seh::FaultSite g_faultDraw{"UnleashedShadows::ExecutePcssDraw"};

bool ExtractSliceContextSeh(const SafetyHookContext& ctx, ShadowSliceContext& out) noexcept {
    __try {
        const uintptr_t renderCtxAddr  = static_cast<uintptr_t>(ctx.rdi);
        const uintptr_t drawParamsAddr = static_cast<uintptr_t>(ctx.rdx);
        const uintptr_t lightRendAddr  = static_cast<uintptr_t>(ctx.rsi);
        const uintptr_t rspAddr        = static_cast<uintptr_t>(ctx.rsp) + kSafetyHookMidRspShift;
        const uintptr_t rbpAddr        = static_cast<uintptr_t>(ctx.rbp);

        if (!ru::seh::IsPlausibleUserPtr(renderCtxAddr) ||
            !ru::seh::IsPlausibleUserPtr(drawParamsAddr) ||
            !ru::seh::IsPlausibleUserPtr(lightRendAddr) ||
            !ru::seh::IsPlausibleUserPtr(rspAddr) ||
            !ru::seh::IsPlausibleUserPtr(rbpAddr) ||
            static_cast<uintptr_t>(ctx.rcx) != renderCtxAddr) {
            return false;
        }

        const uintptr_t settingsAddr = *reinterpret_cast<const uintptr_t*>(lightRendAddr + kOffLightRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(settingsAddr)) {
            return false;
        }

        const uint32_t shadowQuality      = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffWrsShadowmapQuality);
        const uint32_t msaaCount          = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffWrsMultisampleCount);
        const bool     transEnable        = (*reinterpret_cast<const uint8_t*>(settingsAddr + kOffWrsTransShadowmapsEnable) != 0U);
        const bool     useTransitionBlend = (*reinterpret_cast<const uint8_t*>(rspAddr + kOffStackUseTransitionBlend) != 0U);

        // Require standard 1x depth + 352-byte cb0 layout (transitionBlend=1, shadowQuality=1).
        if (msaaCount != 1U || !useTransitionBlend || shadowQuality != 1U) {
            return false;
        }

        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(renderCtxAddr);
        if (vtbl < kRdataStart || vtbl >= kRdataEnd) {
            return false;
        }

        auto fnDraw  = *reinterpret_cast<const FnDrawImmediate*>(vtbl + kOffDx11CtxVtblDrawImmediate);
        auto fnClear = *reinterpret_cast<const FnClearShaderResources*>(vtbl + kOffDx11CtxVtblClearSrvs);
        auto* d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(renderCtxAddr + kOffDx11CtxD3dContext);
        if (!fnDraw || !fnClear || !d3dCtx || !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx))) {
            return false;
        }

        const uintptr_t transTexAddr = *reinterpret_cast<const uintptr_t*>(rbpAddr + kOffFrameTransTex);
        out.renderCtx       = reinterpret_cast<void*>(renderCtxAddr);
        out.drawParams      = reinterpret_cast<void*>(drawParamsAddr);
        out.d3dCtx          = d3dCtx;
        out.fnDrawImmediate = fnDraw;
        out.fnClearSrvs     = fnClear;
        out.sliceIndex      = *reinterpret_cast<const uint32_t*>(rbpAddr + kOffFrameSliceIndex);
        out.sliceCount      = *reinterpret_cast<const uint32_t*>(rbpAddr + kOffFrameSliceCount);
        out.transEnable     = transEnable;
        out.hasTransTex     = transEnable && ru::seh::IsPlausibleUserPtr(transTexAddr);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_faultExtract, GetExceptionCode())) {
        return false;
    }
}

bool QueryDepthDimensionsSeh(const ShadowSliceContext& sc, uint32_t& outW, uint32_t& outH) noexcept {
    outW = 0u;
    outH = 0u;
    ID3D11ShaderResourceView* depthSrv = nullptr;
    ID3D11Resource*           depthRes = nullptr;
    ID3D11Texture2D*          depthTex = nullptr;
    bool ok = false;

    __try {
        const UINT slot = sc.transEnable ? 2u : 1u;
        sc.d3dCtx->PSGetShaderResources(slot, 1u, &depthSrv);
        if (depthSrv != nullptr) {
            depthSrv->GetResource(&depthRes);
            if (depthRes != nullptr) {
                if (SUCCEEDED(depthRes->QueryInterface(__uuidof(ID3D11Texture2D),
                                                       reinterpret_cast<void**>(&depthTex))) &&
                    depthTex != nullptr) {
                    D3D11_TEXTURE2D_DESC td{};
                    depthTex->GetDesc(&td);
                    if (td.Width >= kMinTargetDim && td.Height >= kMinTargetDim &&
                        td.Width <= kMaxTargetDim && td.Height <= kMaxTargetDim) {
                        outW = td.Width;
                        outH = td.Height;
                        ok   = true;
                    }
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_faultDepthDim, GetExceptionCode())) {
        ok = false;
    }

    SafeRelease(depthTex);
    SafeRelease(depthRes);
    SafeRelease(depthSrv);
    return ok;
}

bool ExecuteSinglePassPcssDrawSeh(
    const ShadowSliceContext& sc,
    ID3D11PixelShader* ps,
    ID3D11Buffer* cbParams,
    ID3D11SamplerState* pointClamp,
    bool temporalTaa,
    uint32_t temporalPhase,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;

    SavedConstantBuffers<1> prevCb4{};
    ID3D11SamplerState*     prevS2     = nullptr;
    bool                swappedCb4 = false;
    bool                swappedS2  = false;
    bool                swappedPs  = false;
    bool                ok         = false;

    const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(sc.renderCtx);

    __try {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(sc.d3dCtx->Map(cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            PcssParamsCB cb{};
            cb.sliceIndex      = sc.sliceIndex;
            cb.sliceCount      = sc.sliceCount;
            cb.flags           = (sc.hasTransTex ? kFlagSampleTrans : 0U) | (temporalTaa ? kFlagTemporalTaa : 0U);
            cb.tanHalfSunAngle = kTanHalfSunAngle;
            cb.maxBlockerDistM = kMaxBlockerDistM;
            cb.maxFilterPx     = kMaxFilterPx;
            cb.minFilterPx     = kMinFilterPx;
            cb.temporalPhase   = temporalTaa ? (temporalPhase % 16u) : 0U;
            std::memcpy(mapped.pData, &cb, sizeof(cb));
            sc.d3dCtx->Unmap(cbParams, 0);

            prevCb4.SavePS(sc.d3dCtx, 4u);
            sc.d3dCtx->PSSetConstantBuffers(4, 1, &cbParams);
            swappedCb4 = true;

            sc.d3dCtx->PSGetSamplers(2, 1, &prevS2);
            sc.d3dCtx->PSSetSamplers(2, 1, &pointClamp);
            swappedS2 = true;

            // Frostbite's Dx11RenderContext::flushState (0x1405EE0D0) only flushes cb0..cb3
            // and never touches PSSetShader, b4, or s2.
            sc.d3dCtx->PSSetShader(ps, nullptr, 0);
            swappedPs = true;

            outDrawSubmitted = true;
            sc.fnDrawImmediate(sc.renderCtx, sc.drawParams);

            prevCb4.RestorePS(sc.d3dCtx, 4u);
            swappedCb4 = false;
            sc.d3dCtx->PSSetSamplers(2, 1, &prevS2);
            swappedS2 = false;
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
            swappedPs = false;

            sc.fnClearSrvs(sc.renderCtx);
            ok = true;
        }
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        ok = false;
    }

    if (swappedCb4) {
        __try {
            prevCb4.RestorePS(sc.d3dCtx, 4u);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedS2) {
        __try {
            sc.d3dCtx->PSSetSamplers(2, 1, &prevS2);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPs) {
        __try {
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    SafeRelease(prevS2);
    prevCb4.Release();
    return ok;
}

bool ExecuteC0TieredDrawSeh(
    const ShadowSliceContext& sc,
    const ShadowD3dSnapshot& snap,
    bool temporalTaa,
    uint32_t temporalPhase,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;

    ID3D11DeviceContext1*      d3dCtx1         = nullptr;
    ID3D11Buffer*              psCb0           = nullptr;
    ID3D11ShaderResourceView*  psSrvs[3]{};
    ID3D11SamplerState*        psSamps[2]{};
    ID3D11ComputeShader*       prevCs          = nullptr;
    SavedConstantBuffers<1>    prevCsCb0{};
    SavedConstantBuffers<1>    prevCsCb4{};
    ID3D11SamplerState*        prevCsSamps[3]{};
    ID3D11ShaderResourceView*  prevCsSrvs[7]{};
    ID3D11UnorderedAccessView* prevCsUavs[4]{};
    ID3D11ShaderResourceView*  prevPsSrvs35[3]{};
    SavedConstantBuffers<1>    prevCb4{};
    ID3D11SamplerState*        prevS2          = nullptr;
    bool                       swappedCs       = false;
    bool                       swappedPsSrvs35 = false;
    bool                       swappedCb4      = false;
    bool                       swappedS2       = false;
    bool                       swappedPs       = false;
    bool                       ok              = false;

    const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(sc.renderCtx);

    __try {
        if (SUCCEEDED(sc.d3dCtx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                                reinterpret_cast<void**>(&d3dCtx1))) &&
            d3dCtx1 != nullptr) {
            // Flush Frostbite's pending CB0 (ring-buffer slice) and RS/DS/BS into D3D11 now.
            // flushState clears all dirty bits so drawImmediate's subsequent call is a no-op.
            auto fnFlush = reinterpret_cast<FnFlushState>(kAddrFlushState);
            fnFlush(sc.renderCtx);

            UINT cb0FirstConst = 0u;
            UINT cb0NumConsts  = 0u;
            d3dCtx1->PSGetConstantBuffers1(0u, 1u, &psCb0, &cb0FirstConst, &cb0NumConsts);
            sc.d3dCtx->PSGetShaderResources(0u, 3u, psSrvs);
            sc.d3dCtx->PSGetSamplers(0u, 2u, psSamps);

            const UINT depthSlot = sc.transEnable ? 2u : 1u;
            if (psCb0 != nullptr && psSrvs[0] != nullptr && psSrvs[depthSlot] != nullptr && psSamps[0] != nullptr) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(sc.d3dCtx->Map(snap.cbParams, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) &&
                    mapped.pData != nullptr) {
                    PcssParamsCB cb{};
                    cb.sliceIndex      = sc.sliceIndex;
                    cb.sliceCount      = sc.sliceCount;
                    cb.flags           = (sc.hasTransTex ? kFlagSampleTrans : 0U) | (temporalTaa ? kFlagTemporalTaa : 0U);
                    cb.tanHalfSunAngle = kTanHalfSunAngle;
                    cb.maxBlockerDistM = kMaxBlockerDistM;
                    cb.maxFilterPx     = kMaxFilterPx;
                    cb.minFilterPx     = kMinFilterPx;
                    cb.temporalPhase   = temporalTaa ? (temporalPhase % 16u) : 0U;
                    std::memcpy(mapped.pData, &cb, sizeof(cb));
                    sc.d3dCtx->Unmap(snap.cbParams, 0u);

                    ID3D11UnorderedAccessView* const nullUavs4[4] = {nullptr, nullptr, nullptr, nullptr};

                    // Save raw D3D11 CS stage bindings around Passes 1-4 so Dx11RenderContext's CS
                    // shadow caches (SRVs/samplers/CBs/UAVs/CS) never drift after our compute work.
                    sc.d3dCtx->CSGetShader(&prevCs, nullptr, nullptr);
                    prevCsCb0.SaveCS(sc.d3dCtx, 0u, d3dCtx1);
                    prevCsCb4.SaveCS(sc.d3dCtx, 4u, d3dCtx1);
                    sc.d3dCtx->CSGetSamplers(0u, 3u, prevCsSamps);
                    sc.d3dCtx->CSGetShaderResources(0u, 7u, prevCsSrvs);
                    sc.d3dCtx->CSGetUnorderedAccessViews(0u, 4u, prevCsUavs);
                    swappedCs = true;

                    if (cb0FirstConst == 0u && (cb0NumConsts == 0u || cb0NumConsts >= 4096u)) {
                        sc.d3dCtx->CSSetConstantBuffers(0u, 1u, &psCb0);
                    } else {
                        d3dCtx1->CSSetConstantBuffers1(0u, 1u, &psCb0, &cb0FirstConst, &cb0NumConsts);
                    }
                    sc.d3dCtx->CSSetConstantBuffers(4u, 1u, &snap.cbParams);

                    ID3D11SamplerState* csSamps[3] = {
                        psSamps[0],
                        psSamps[1] != nullptr ? psSamps[1] : snap.pointClamp,
                        snap.pointClamp,
                    };
                    sc.d3dCtx->CSSetSamplers(0u, 3u, csSamps);

                    // Pass 1: Packed 2x2 tile quarter-res 5-tap 16x16 Core/Penumbra Tile Classifier
                    ID3D11ShaderResourceView* const nullSrv = nullptr;
                    sc.d3dCtx->CSSetShaderResources(6u, 1u, &nullSrv);
                    sc.d3dCtx->CSSetShaderResources(0u, 3u, psSrvs);
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &snap.tileUavA, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csClassify, nullptr, 0u);
                    sc.d3dCtx->Dispatch((snap.tileW + 1u) / 2u, (snap.tileH + 1u) / 2u, 1u);

                    // Pass 2: Conservative 3x3 Tile Dilation + DispatchIndirect Tile List Compaction
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CopyResource(snap.indirectArgsBuf, snap.indirectArgsInitBuf);
                    sc.d3dCtx->CSSetShaderResources(5u, 1u, &snap.tileSrvA);
                    ID3D11UnorderedAccessView* dilateUavs[4] = {
                        snap.tileUavB,
                        snap.penumbraTileUav,
                        snap.solidTileUav,
                        snap.indirectArgsUav,
                    };
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, dilateUavs, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csDilate, nullptr, 0u);
                    sc.d3dCtx->Dispatch((snap.tileW + 7u) / 8u, (snap.tileH + 7u) / 8u, 1u);

                    // Pass 3a: Solid C0 Tile Halo Border Fill (skips sky/out-of-cascade tiles)
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CSSetShaderResources(5u, 1u, &snap.tileSrvB);
                    sc.d3dCtx->CSSetShaderResources(6u, 1u, &snap.solidTileSrv);
                    ID3D11UnorderedAccessView* borderUavs[3] = {
                        snap.halfUavA,
                        snap.halfUavB,
                        snap.halfDUav,
                    };
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 3u, borderUavs, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csSolidBorder, nullptr, 0u);
                    sc.d3dCtx->DispatchIndirect(snap.indirectArgsBuf, 12u);

                    // Pass 3b: Indirect Penumbra-Only Half-Res TGSM PCSS + R16F Linear Camera Distance
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CSSetShaderResources(6u, 1u, &snap.penumbraTileSrv);
                    ID3D11UnorderedAccessView* halfUavs[2] = {snap.halfUavA, snap.halfDUav};
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 2u, halfUavs, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csHalfPcss, nullptr, 0u);
                    sc.d3dCtx->DispatchIndirect(snap.indirectArgsBuf, 0u);

                    // Pass 4: Indirect Penumbra-Only Half-Res Gather-LDS 5-Tap Cross Bilateral Denoise
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    ID3D11ShaderResourceView* bilatSrvs[2] = {snap.halfSrvA, snap.halfDSrv};
                    sc.d3dCtx->CSSetShaderResources(3u, 2u, bilatSrvs);
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 1u, &snap.halfUavB, nullptr);
                    sc.d3dCtx->CSSetShader(snap.csHalfBilat, nullptr, 0u);
                    sc.d3dCtx->DispatchIndirect(snap.indirectArgsBuf, 0u);

                    // Restore prior CS stage bindings (unbind our UAVs first to avoid SRV/UAV hazards)
                    // and invalidate Dx11RenderContext's cached CS pointer (+0x1D18).
                    const UINT kKeepUavCount[4] = {~0u, ~0u, ~0u, ~0u};
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
                    sc.d3dCtx->CSSetShaderResources(0u, 7u, prevCsSrvs);
                    sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, prevCsUavs, kKeepUavCount);
                    prevCsCb0.RestoreCS(sc.d3dCtx, 0u, d3dCtx1);
                    prevCsCb4.RestoreCS(sc.d3dCtx, 4u, d3dCtx1);
                    sc.d3dCtx->CSSetSamplers(0u, 3u, prevCsSamps);
                    sc.d3dCtx->CSSetShader(prevCs, nullptr, 0u);
                    *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedCS) = nullptr;
                    swappedCs = false;

                    // Pass 5: Full-Res Reconstruction + Contact Shadow Draw inside Frostbite's stencil pass
                    sc.d3dCtx->PSGetShaderResources(3u, 3u, prevPsSrvs35);
                    ID3D11ShaderResourceView* c0Srvs[3] = {snap.halfSrvB, snap.halfDSrv, snap.tileSrvB};
                    sc.d3dCtx->PSSetShaderResources(3u, 3u, c0Srvs);
                    swappedPsSrvs35 = true;

                    prevCb4.SavePS(sc.d3dCtx, 4u, d3dCtx1);
                    sc.d3dCtx->PSSetConstantBuffers(4u, 1u, &snap.cbParams);
                    swappedCb4 = true;

                    sc.d3dCtx->PSGetSamplers(2u, 1u, &prevS2);
                    sc.d3dCtx->PSSetSamplers(2u, 1u, &snap.pointClamp);
                    swappedS2 = true;

                    sc.d3dCtx->PSSetShader(snap.ps, nullptr, 0u);
                    swappedPs = true;

                    outDrawSubmitted = true;
                    sc.fnDrawImmediate(sc.renderCtx, sc.drawParams);

                    sc.d3dCtx->PSSetShaderResources(3u, 3u, prevPsSrvs35);
                    swappedPsSrvs35 = false;
                    prevCb4.RestorePS(sc.d3dCtx, 4u, d3dCtx1);
                    swappedCb4 = false;
                    sc.d3dCtx->PSSetSamplers(2u, 1u, &prevS2);
                    swappedS2 = false;
                    sc.d3dCtx->PSSetShader(nullptr, nullptr, 0u);
                    *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
                    swappedPs = false;

                    sc.fnClearSrvs(sc.renderCtx);
                    ok = true;
                }
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        ok = false;
    }

    if (swappedCs) {
        __try {
            ID3D11UnorderedAccessView* const nullUavs4[4] = {nullptr, nullptr, nullptr, nullptr};
            const UINT kKeepUavCount[4] = {~0u, ~0u, ~0u, ~0u};
            sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, nullUavs4, nullptr);
            sc.d3dCtx->CSSetShaderResources(0u, 7u, prevCsSrvs);
            sc.d3dCtx->CSSetUnorderedAccessViews(0u, 4u, prevCsUavs, kKeepUavCount);
            prevCsCb0.RestoreCS(sc.d3dCtx, 0u, d3dCtx1);
            prevCsCb4.RestoreCS(sc.d3dCtx, 4u, d3dCtx1);
            sc.d3dCtx->CSSetSamplers(0u, 3u, prevCsSamps);
            sc.d3dCtx->CSSetShader(prevCs, nullptr, 0u);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedCS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPsSrvs35) {
        __try {
            sc.d3dCtx->PSSetShaderResources(3u, 3u, prevPsSrvs35);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedCb4) {
        __try {
            prevCb4.RestorePS(sc.d3dCtx, 4u, d3dCtx1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedS2) {
        __try {
            sc.d3dCtx->PSSetSamplers(2u, 1u, &prevS2);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (swappedPs) {
        __try {
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0u);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    for (int i = 0; i < 4; ++i) {
        SafeRelease(prevCsUavs[i]);
    }
    for (int i = 0; i < 7; ++i) {
        SafeRelease(prevCsSrvs[i]);
    }
    for (int i = 0; i < 3; ++i) {
        SafeRelease(prevCsSamps[i]);
    }
    prevCsCb4.Release();
    prevCsCb0.Release();
    SafeRelease(prevCs);
    for (int i = 0; i < 3; ++i) {
        SafeRelease(prevPsSrvs35[i]);
        SafeRelease(psSrvs[i]);
    }
    for (int i = 0; i < 2; ++i) {
        SafeRelease(psSamps[i]);
    }
    SafeRelease(prevS2);
    prevCb4.Release();
    SafeRelease(psCb0);
    SafeRelease(d3dCtx1);
    return ok;
}

bool ExecuteStockFastDrawSeh(
    const ShadowSliceContext& sc,
    ID3D11PixelShader* ps,
    bool& outDrawSubmitted) noexcept {
    outDrawSubmitted = false;
    bool swappedPs = false;
    bool ok        = false;
    const uintptr_t renderCtxAddr = reinterpret_cast<uintptr_t>(sc.renderCtx);

    __try {
        sc.d3dCtx->PSSetShader(ps, nullptr, 0);
        swappedPs = true;

        outDrawSubmitted = true;
        sc.fnDrawImmediate(sc.renderCtx, sc.drawParams);

        sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
        *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        swappedPs = false;

        sc.fnClearSrvs(sc.renderCtx);
        ok = true;
    } __except (ru::seh::RecordFaultFilter(g_faultDraw, GetExceptionCode())) {
        ok = false;
    }

    if (swappedPs) {
        __try {
            sc.d3dCtx->PSSetShader(nullptr, nullptr, 0);
            *reinterpret_cast<void**>(renderCtxAddr + kOffDx11CtxCachedPS) = nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return ok;
}

void OnDrawShadowAccumSliceMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const bool pcssMode = g_enabled.load(std::memory_order_acquire);
    const bool temporalTaa = pcssMode && ru::display::IsMultiFrameTaaActive();
    const uint32_t temporalPhase = temporalTaa ? (ru::display::GetTemporalFrameIndex() % 16u) : 0u;

    ShadowSliceContext sc{};
    if (!ExtractSliceContextSeh(ctx, sc)) {
        return;
    }
    if (!pcssMode && sc.transEnable && !sc.hasTransTex) {
        return;
    }

    const bool wantC0Compute =
        pcssMode && sc.sliceIndex == 0u && g_flushStateVerified.load(std::memory_order_acquire);

    uint32_t depthW = 0u;
    uint32_t depthH = 0u;
    const bool haveDepthDims = wantC0Compute && QueryDepthDimensionsSeh(sc, depthW, depthH);

    ID3D11Device* dev = nullptr;
    sc.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return;
    }

    ShadowD3dSnapshot snap{};
    const bool ready = AcquireD3dSnapshot(
        dev, pcssMode, sc.transEnable, temporalTaa, sc.sliceIndex, haveDepthDims, depthW, depthH, snap);
    dev->Release();
    if (!ready) {
        return;
    }

    bool drawSubmitted = false;
    bool ok            = false;
    bool usedC0Tiered  = false;

    if (!pcssMode) {
        ok = ExecuteStockFastDrawSeh(sc, snap.ps, drawSubmitted);
    } else if (sc.sliceIndex == 0u) {
        if (snap.hasC0Targets) {
            ok           = ExecuteC0TieredDrawSeh(sc, snap, temporalTaa, temporalPhase, drawSubmitted);
            usedC0Tiered = ok;
        }
        if (!ok && !drawSubmitted && snap.psFallbackC1 != nullptr) {
            ok = ExecuteSinglePassPcssDrawSeh(
                sc, snap.psFallbackC1, snap.cbParams, snap.pointClamp, temporalTaa, temporalPhase, drawSubmitted);
        }
    } else {
        ok = ExecuteSinglePassPcssDrawSeh(
            sc, snap.ps, snap.cbParams, snap.pointClamp, temporalTaa, temporalPhase, drawSubmitted);
    }

    snap.Release();

    if (ok || drawSubmitted) {
        if (ok && (!pcssMode || sc.sliceIndex == 0u)) {
            const int wantState  = !pcssMode ? 0 : (usedC0Tiered ? 1 : 2);
            const int prevLogged = g_lastLoggedState.exchange(wantState, std::memory_order_acq_rel);
            if (prevLogged != wantState) {
                if (wantState == 1) {
                    log::Info(
                        "UnleashedShadows: active (%ux%u, %s, %u cascades).",
                        depthW, depthH,
                        temporalTaa ? "temporal" : "static",
                        sc.sliceCount);
                } else if (wantState == 2) {
                    log::Info(
                        "UnleashedShadows: active (single-pass fallback, %u cascades).",
                        sc.sliceCount);
                } else {
                    log::Debug(
                        "UnleashedShadows: active stock 5x5 tent shader (transSlot=%d).",
                        sc.transEnable ? 1 : 0);
                }
            }
        }
        // Skip stock drawImmediate + clearShaderResources (already executed cleanly above).
        ctx.rip = kAddrDrawShadowAccumResume;
    }
}

} // namespace

void SetUnleashedShadowsEnabled(bool enabled) noexcept {
    g_enabled.store(enabled, std::memory_order_release);
    if (enabled && g_installed.load(std::memory_order_acquire)) {
        PrecompilePcssShadowShadersAsync();
    }
}

void InstallUnleashedShadows() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnWorldRenderSettingsSync([](const ru::events::WorldRenderSyncEvent& evt) {
        SetUnleashedShadowsEnabled(evt.wantUnleashedShadows);
    });
    ru::events::RegisterOnConfigChanged([](const Config& cfg) {
        const bool want = (cfg.lightingQuality == LightingQualityMode::Unleashed);
        if (want != g_enabled.load(std::memory_order_acquire)) {
            SetUnleashedShadowsEnabled(want);
        }
    });
    ru::events::RegisterOnCleanExit([]() {
        g_shuttingDown.store(true, std::memory_order_release);
        if (!ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
            log::Warn("UnleashedShadows: active hook calls did not drain within 200 ms; skipping resource release.");
            return;
        }
        AcquireSRWLockExclusive(&g_d3dLock);
        ReleaseAllD3dResourcesLocked();
        ReleaseSRWLockExclusive(&g_d3dLock);
    });
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool enabled = (Config::Get().lightingQuality == LightingQualityMode::Unleashed);
    g_enabled.store(enabled, std::memory_order_release);

    const bool midOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDrawShadowAccumMid,
            kAddrDrawShadowAccumChunkBegin,
            kAddrDrawShadowAccumChunkEnd,
            "LightRenderer::drawShadowAccumSlice",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrDrawShadowAccumMid,
            kSigDrawShadowAccumMid,
            sizeof(kSigDrawShadowAccumMid),
            "LightRenderer::drawShadowAccumSlice");

    if (!midOk) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool flushOk = ru::hooks::VerifyFunctionPdataAndPrologue(
        kAddrFlushState,
        kAddrFlushStateEnd,
        kSigFlushState,
        sizeof(kSigFlushState),
        "Dx11RenderContext::flushState",
        true);
    g_flushStateVerified.store(flushOk, std::memory_order_release);
    if (!flushOk) {
        log::Warn("UnleashedShadows: Dx11RenderContext::flushState verification failed; C0 will use single-pass fallback.");
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddMid(g_drawShadowAccumMidHook, kAddrDrawShadowAccumMid, &OnDrawShadowAccumSliceMid,
                   "LightRenderer::drawShadowAccumSlice")) {
        log::Error("UnleashedShadows: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    PrecompileStockShadowShadersAsync();
    if (enabled) {
        PrecompilePcssShadowShadersAsync();
    }

    log::Debug("UnleashedShadows: hooked LightRenderer::drawShadowAccumSlice @ 0x%llX (enabled=%d, c0Compute=%d).",
              static_cast<unsigned long long>(kAddrDrawShadowAccumMid),
              enabled ? 1 : 0,
              flushOk ? 1 : 0);
}

} // namespace ru::display
