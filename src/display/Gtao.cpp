// SPDX-License-Identifier: MIT
#include "display/Gtao.h"
#include "display/D3d11Helpers.h"
#include "display/GtaoShaders.h"
#include "display/MotionVectors.h"
#include "display/TemporalAa.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/RendererLayout.h"
#include "frostbite/Types.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <d3d11.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// ============================================================================
// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000) Addresses & Offsets
// ============================================================================

// WorldRenderer::drawView right before HbaoSystem::drawHbaoThunk call (0x1406E0A50):
//   0x1406E0A40: 4C 8D 85 E0 01 00 00   lea r8, [rbp + 0x1e0]            ; &HbaoDrawParams
//   0x1406E0A47: 8B 96 60 05 00 00      mov edx, dword ptr [rsi + 0x560] ; viewIndex (rsi = WorldRendererView*)
//   0x1406E0A4D: 49 8B CE               mov rcx, r14                     ; Dx11RenderContext*
//   0x1406E0A50: E8 EB 8B ED FF         call 0x1405b9640                 ; HbaoSystem::drawHbaoThunk
constexpr uintptr_t kAddrDrawViewRoot       = 0x1406DF0C0ULL;
constexpr uintptr_t kAddrDrawViewEnd        = 0x1406E2B9CULL;
constexpr uintptr_t kAddrDrawViewHbaoMid    = 0x1406E0A47ULL;

constexpr uint8_t kSigDrawViewHbaoMid[14] = {
    0x8B, 0x96, 0x60, 0x05, 0x00, 0x00, // mov edx, dword ptr [rsi + 0x560]
    0x49, 0x8B, 0xCE,                   // mov rcx, r14
    0xE8, 0xEB, 0x8B, 0xED, 0xFF,       // call 0x1405b9640
};

// HbaoSystem::drawHbao (.pdata 0x1405C07E0..0x1405C0995)
//   void __fastcall drawHbao(void* hbaoSystem, void* dx11RenderCtx, uint32_t viewIndex, const void* hbaoDrawParams)
constexpr uintptr_t kAddrDrawHbao    = 0x1405C07E0ULL;
constexpr uintptr_t kAddrDrawHbaoEnd = 0x1405C0995ULL;

constexpr uint8_t kSigDrawHbao[16] = {
    0x48, 0x8B, 0xC4,       // mov rax, rsp
    0x48, 0x89, 0x58, 0x10, // mov qword ptr [rax + 0x10], rbx
    0x48, 0x89, 0x70, 0x18, // mov qword ptr [rax + 0x18], rsi
    0x48, 0x89, 0x78, 0x20, // mov qword ptr [rax + 0x20], rdi
    0x55,                   // push rbp
};

// HbaoSystem::init (.pdata 0x1405B9660..0x1405B9726) & HbaoSystem::destroy (.pdata 0x1405B9730..0x1405B9792):
//   g_hbaoSystem (*0x141D36088) is ONLY referenced by drawHbaoThunk (0x1405B9640), init, and destroy.
//   Deferring HbaoSystem::init while GTAO is active avoids allocating 24 B/px (47.46 MiB @ 1080p /
//   189.84 MiB @ 4K) of unused stock HBAO render targets, lazily constructing them on demand if
//   the user switches back to stock HBAO at runtime.
constexpr uintptr_t kAddrHbaoInit       = 0x1405B9660ULL;
constexpr uintptr_t kAddrHbaoInitEnd    = 0x1405B9726ULL;
constexpr uintptr_t kAddrHbaoDestroy    = 0x1405B9730ULL;
constexpr uintptr_t kAddrHbaoDestroyEnd = 0x1405B9792ULL;
constexpr uintptr_t kAddrAssetRelease   = 0x14015CD50ULL;
constexpr uintptr_t kGlobalHbaoSystem   = 0x141D36088ULL;

constexpr uint8_t kSigHbaoInit[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x41,
    0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44,
};
constexpr uint8_t kSigHbaoDestroy[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
constexpr uint8_t kSigAssetRelease[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0x83, 0xC8, 0xFF, 0xF0, 0x0F, 0xC1, 0x41,
};

struct HbaoViewSize {
    uint32_t width  = 0u;
    uint32_t height = 0u;
};
static_assert(sizeof(HbaoViewSize) == 8u);

constexpr uint32_t kMaxSavedHbaoViews = 8u;
using FnAssetRelease = void(__fastcall*)(void*);

// Verified Frostbite WorldRendererView / Dx11RenderContext / Dx11RenderTarget / Dx11Texture offsets:
constexpr uintptr_t kOffViewGB0Tex          = 0x0150ULL; // Dx11Texture* (world normal .xyz, smoothness .w)
constexpr uintptr_t kOffViewGB1Tex          = 0x0158ULL; // Dx11Texture* (sqrt diffuse albedo .xyz, spec .w)
constexpr uintptr_t kOffViewIndex           = ru::frostbite::render::kOffViewIndex; // uint32_t viewIndex

constexpr uintptr_t kOffDx11CtxD3dContext   = ru::frostbite::render::kOffDx11CtxD3dContext; // ID3D11DeviceContext*
constexpr uintptr_t kOffDx11RtRtv0          = ru::frostbite::render::kOffDx11RtRtv0; // ID3D11RenderTargetView* m_rtv[0]
constexpr uintptr_t kOffDx11TextureSrv      = ru::frostbite::render::kOffDx11TextureSrv; // ID3D11ShaderResourceView* primary m_srv

// Verified HbaoDrawParams offsets (0x180 B, populated in WorldRenderer::drawView 0x1406E0456..0x1406E0A40):
constexpr uintptr_t kOffHbaoTargetRt        = 0x0000ULL; // Dx11RenderTarget* (m_hdrSceneRt)
constexpr uintptr_t kOffHbaoFullLinDepthTex = 0x0010ULL; // Dx11Texture* (full-res R32F linear depth)
constexpr uintptr_t kOffHbaoViewMatrix      = 0x0040ULL; // float[16] (row-vector world -> RH view matrix)
constexpr uintptr_t kOffHbaoFovY            = 0x0154ULL; // float (vertical FOV in radians)
constexpr uintptr_t kOffHbaoMultiplyBlend   = 0x0158ULL; // uint8_t (0 = opaque WorldViewMode_DynamicAO)
constexpr uintptr_t kOffHbaoRadius          = 0x015CULL; // float (DynamicAOState.hbaoRadius)
constexpr uintptr_t kOffHbaoContrast        = 0x0168ULL; // float (DynamicAOState.hbaoContrast)
constexpr uintptr_t kOffHbaoPowerExponent   = 0x0170ULL; // float (DynamicAOState.hbaoPowerExponent)

constexpr uint32_t kDepthPyramidMips  = 4U; // half-res mips 0..3 (1/2, 1/4, 1/8, 1/16)
constexpr uint32_t kPrefilterUavCount = kDepthPyramidMips;
constexpr uint32_t kUpsampleSrvCount  = 2U;

// ============================================================================
// Constant Buffers
// ============================================================================

struct alignas(16) PrefilterCB {
    uint32_t fullRes[2]{};
    float    invFullRes[2]{};
};
static_assert(sizeof(PrefilterCB) == 16, "PrefilterCB size mismatch");

struct alignas(16) GtaoCB {
    float focalLen[2]{};
    float invFocalLen[2]{};

    float resolution[2]{};
    float invResolution[2]{};

    float aoResolution[2]{};
    float invAoResolution[2]{};

    float viewAxisX[4]{};
    float viewAxisY[4]{};
    float viewAxisZ[4]{};

    float effectRadius        = 1.0f;
    float maxScreenRadiusPx   = 307.2f;
    float thickness           = 0.25f;
    float thicknessDistScale  = 0.015f;

    float normalBias          = 0.0022f;
    float powerExponent       = 1.0f;
    float contrast            = 1.25f;
    float multiBounceStrength = 0.85f;

    float mipBias             = 0.5f;
    float depthSharpness      = 12.0f;
    uint32_t fullResInt[2]{};

    uint32_t aoResInt[2]{};
    float maxThickness        = 0.55f;
    uint32_t discardSky       = 1u;

    uint32_t temporalActive     = 0u;
    uint32_t temporalFrameIndex = 0u;
    uint32_t temporalReset      = 0u;
    float    temporalPad        = 0.0f;
};
static_assert(sizeof(GtaoCB) == 176, "GtaoCB size mismatch");

// ============================================================================
// State & Hook Storage (Zero thread_local, Trivially Destructible Statics)
// ============================================================================

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);

ru::NoDestruct<SafetyHookMid>    g_drawViewHbaoMidHook{};
ru::NoDestruct<SafetyHookInline> g_drawHbaoHook{};
ru::NoDestruct<SafetyHookInline> g_hbaoInitHook{};
ru::NoDestruct<SafetyHookInline> g_hbaoDestroyHook{};

std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_shuttingDown{false};
std::atomic<bool>     g_gtaoEnabled{false};
std::atomic<bool>     g_lazyHbaoArmed{false};
std::atomic<uint32_t> g_activeHookCalls{0};
std::atomic<int>      g_lastLoggedState{-1}; // -1=unlogged, 0=stock, 1=gtao

struct DeferredHbaoInitState {
    bool                                    valid     = false;
    void*                                   arena     = nullptr;
    void*                                   assetPtr  = nullptr;
    uint32_t                                viewCount = 0u;
    std::array<HbaoViewSize, kMaxSavedHbaoViews> sizes{};
};

SRWLOCK               g_deferredHbaoLock = SRWLOCK_INIT;
SRWLOCK               g_hbaoSystemLock   = SRWLOCK_INIT;
DeferredHbaoInitState g_deferredHbao{};

ru::seh::FaultSite g_gtaoSehFault{"Gtao::MemoryAccess"};

struct CapturedViewGBuffer {
    bool valid = false;
    uint32_t viewIndex = 0;
    const void* gb0Tex = nullptr;
    const void* gb1Tex = nullptr;
};

SRWLOCK g_captureLock = SRWLOCK_INIT;
CapturedViewGBuffer g_capturedView{};

struct GtaoD3DResources {
    ID3D11Device*             device            = nullptr;
    ID3D11VertexShader*       vs                = nullptr;
    ID3D11ComputeShader*      csPrefilter       = nullptr;
    ID3D11ComputeShader*      csMain            = nullptr;
    ID3D11ComputeShader*      csMainTemporal    = nullptr;
    ID3D11ComputeShader*      csDenoise         = nullptr;
    ID3D11ComputeShader*      csDenoiseTemporal = nullptr;
    ID3D11PixelShader*        psComposite       = nullptr;
    ID3D11Buffer*             cbPrefilter       = nullptr;
    ID3D11Buffer*             cbGtao            = nullptr;
    ID3D11SamplerState*       pointClamp        = nullptr;
    ID3D11SamplerState*       linearClamp       = nullptr;
    ID3D11RasterizerState*    rs                = nullptr;
    ID3D11DepthStencilState*  ds                = nullptr;
    ID3D11BlendState*         bsMultiply        = nullptr;
    ID3D11BlendState*         bsOpaque          = nullptr;
    ID3D11Texture2D*          blackTex          = nullptr;
    ID3D11ShaderResourceView* blackSrv          = nullptr;
    ID3D11Texture2D*          hilbertLutTex     = nullptr;
    ID3D11ShaderResourceView* hilbertLutSrv     = nullptr;

    uint32_t                  width                = 0;
    uint32_t                  height               = 0;
    uint32_t                  aoWidth              = 0;
    uint32_t                  aoHeight             = 0;
    ID3D11Texture2D*          depthPyrTex          = nullptr;
    ID3D11ShaderResourceView* depthPyrSrv          = nullptr;
    ID3D11UnorderedAccessView* depthPyrUav[kDepthPyramidMips]{};
    ID3D11Texture2D*          aoRawTex             = nullptr;
    ID3D11ShaderResourceView* aoRawSrv             = nullptr;
    ID3D11UnorderedAccessView* aoRawUav            = nullptr;
    ID3D11Texture2D*          aoDenTex             = nullptr;
    ID3D11ShaderResourceView* aoDenSrv             = nullptr;
    ID3D11UnorderedAccessView* aoDenUav            = nullptr;

    ID3D11Texture2D*           prevAoTex[2]{};
    ID3D11ShaderResourceView*  prevAoSrv[2]{};
    ID3D11UnorderedAccessView* prevAoUav[2]{};
    ID3D11Texture2D*           prevGuideTex[2]{};
    ID3D11ShaderResourceView*  prevGuideSrv[2]{};
    ID3D11UnorderedAccessView* prevGuideUav[2]{};
    uint32_t                   temporalCurrIdx     = 0u;
    bool                       temporalHistoryValid = false;
    int32_t                    lastDebugAoIdx      = -1;
};

SRWLOCK g_d3dLock = SRWLOCK_INIT;
GtaoD3DResources g_d3d{};
bool g_compileFailed = false;
const ID3D11Device* g_failedDevice = nullptr;

void ReleaseResolutionTargetsLocked() noexcept {
    for (uint32_t i = 0; i < 2u; ++i) {
        SafeRelease(g_d3d.prevGuideUav[i]);
        SafeRelease(g_d3d.prevGuideSrv[i]);
        SafeRelease(g_d3d.prevGuideTex[i]);
        SafeRelease(g_d3d.prevAoUav[i]);
        SafeRelease(g_d3d.prevAoSrv[i]);
        SafeRelease(g_d3d.prevAoTex[i]);
    }
    g_d3d.temporalCurrIdx      = 0u;
    g_d3d.temporalHistoryValid = false;
    g_d3d.lastDebugAoIdx       = -1;

    for (uint32_t i = 0; i < kDepthPyramidMips; ++i) {
        SafeRelease(g_d3d.depthPyrUav[i]);
    }
    SafeRelease(g_d3d.depthPyrSrv);
    SafeRelease(g_d3d.depthPyrTex);

    SafeRelease(g_d3d.aoRawUav);
    SafeRelease(g_d3d.aoRawSrv);
    SafeRelease(g_d3d.aoRawTex);

    SafeRelease(g_d3d.aoDenUav);
    SafeRelease(g_d3d.aoDenSrv);
    SafeRelease(g_d3d.aoDenTex);

    g_d3d.width    = 0;
    g_d3d.height   = 0;
    g_d3d.aoWidth  = 0;
    g_d3d.aoHeight = 0;
}

void ReleaseAllD3DResourcesLocked() noexcept {
    ReleaseResolutionTargetsLocked();
    SafeRelease(g_d3d.hilbertLutSrv);
    SafeRelease(g_d3d.hilbertLutTex);
    SafeRelease(g_d3d.blackSrv);
    SafeRelease(g_d3d.blackTex);
    SafeRelease(g_d3d.bsOpaque);
    SafeRelease(g_d3d.bsMultiply);
    SafeRelease(g_d3d.ds);
    SafeRelease(g_d3d.rs);
    SafeRelease(g_d3d.linearClamp);
    SafeRelease(g_d3d.pointClamp);
    SafeRelease(g_d3d.cbGtao);
    SafeRelease(g_d3d.cbPrefilter);
    SafeRelease(g_d3d.psComposite);
    SafeRelease(g_d3d.csDenoiseTemporal);
    SafeRelease(g_d3d.csDenoise);
    SafeRelease(g_d3d.csMainTemporal);
    SafeRelease(g_d3d.csMain);
    SafeRelease(g_d3d.csPrefilter);
    SafeRelease(g_d3d.vs);
    SafeRelease(g_d3d.device);
}

constexpr D3D_SHADER_MACRO kMacrosGtaoStatic[] = {
    { "RU_GTAO_TEMPORAL", "0" },
    { nullptr, nullptr },
};
constexpr D3D_SHADER_MACRO kMacrosGtaoTemporal[] = {
    { "RU_GTAO_TEMPORAL", "1" },
    { nullptr, nullptr },
};

bool EnsureStaticResourcesLocked(ID3D11Device* dev) noexcept {
    if (g_d3d.device == dev && g_d3d.psComposite != nullptr) {
        return true;
    }
    if ((g_d3d.device != nullptr && g_d3d.device != dev) ||
        (g_failedDevice != nullptr && g_failedDevice != dev)) {
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = false;
        g_failedDevice  = nullptr;
    }
    if (g_compileFailed) {
        return false;
    }

    ID3DBlob* vsBlob       = nullptr;
    ID3DBlob* prefBlob     = nullptr;
    ID3DBlob* mainBlob     = nullptr;
    ID3DBlob* mainTempBlob = nullptr;
    ID3DBlob* denBlob      = nullptr;
    ID3DBlob* denTempBlob  = nullptr;
    ID3DBlob* compBlob     = nullptr;

    const bool compiled =
        CompileHlslShader("Gtao", gtao_detail::kHlslGtaoVs, sizeof(gtao_detail::kHlslGtaoVs) - 1,
                          "VS_GtaoFullscreen", "VS_GtaoFullscreen", "vs_5_0", vsBlob) &&
        CompileHlslShader("Gtao", gtao_detail::kHlslGtaoPrefilterCs, sizeof(gtao_detail::kHlslGtaoPrefilterCs) - 1,
                          "CS_GtaoPrefilterDepth", "CS_GtaoPrefilterDepth", "cs_5_0", prefBlob) &&
        CompileHlslShader("Gtao", gtao_detail::kHlslGtaoMainCs, sizeof(gtao_detail::kHlslGtaoMainCs) - 1,
                          "CS_GtaoMain_Static", "CS_GtaoMain", "cs_5_0", mainBlob, kMacrosGtaoStatic) &&
        CompileHlslShader("Gtao", gtao_detail::kHlslGtaoMainCs, sizeof(gtao_detail::kHlslGtaoMainCs) - 1,
                          "CS_GtaoMain_Temporal", "CS_GtaoMain", "cs_5_0", mainTempBlob, kMacrosGtaoTemporal) &&
        CompileHlslShader("Gtao", gtao_detail::kHlslGtaoDenoiseCs, sizeof(gtao_detail::kHlslGtaoDenoiseCs) - 1,
                          "CS_GtaoDenoise_Static", "CS_GtaoDenoise", "cs_5_0", denBlob, kMacrosGtaoStatic) &&
        CompileHlslShader("Gtao", gtao_detail::kHlslGtaoDenoiseCs, sizeof(gtao_detail::kHlslGtaoDenoiseCs) - 1,
                          "CS_GtaoDenoise_Temporal", "CS_GtaoDenoise", "cs_5_0", denTempBlob, kMacrosGtaoTemporal) &&
        CompileHlslShader("Gtao", gtao_detail::kHlslGtaoCompositePs, sizeof(gtao_detail::kHlslGtaoCompositePs) - 1,
                          "PS_GtaoComposite", "PS_GtaoComposite", "ps_5_0", compBlob);

    if (!compiled) {
        SafeRelease(vsBlob);
        SafeRelease(prefBlob);
        SafeRelease(mainBlob);
        SafeRelease(mainTempBlob);
        SafeRelease(denBlob);
        SafeRelease(denTempBlob);
        SafeRelease(compBlob);
        g_compileFailed = true;
        g_failedDevice  = dev;
        return false;
    }

    bool ok = true;
    ok = ok && SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_d3d.vs));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(prefBlob->GetBufferPointer(), prefBlob->GetBufferSize(), nullptr, &g_d3d.csPrefilter));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(mainBlob->GetBufferPointer(), mainBlob->GetBufferSize(), nullptr, &g_d3d.csMain));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(mainTempBlob->GetBufferPointer(), mainTempBlob->GetBufferSize(), nullptr, &g_d3d.csMainTemporal));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(denBlob->GetBufferPointer(), denBlob->GetBufferSize(), nullptr, &g_d3d.csDenoise));
    ok = ok && SUCCEEDED(dev->CreateComputeShader(denTempBlob->GetBufferPointer(), denTempBlob->GetBufferSize(), nullptr, &g_d3d.csDenoiseTemporal));
    ok = ok && SUCCEEDED(dev->CreatePixelShader(compBlob->GetBufferPointer(), compBlob->GetBufferSize(), nullptr, &g_d3d.psComposite));

    SafeRelease(vsBlob);
    SafeRelease(prefBlob);
    SafeRelease(mainBlob);
    SafeRelease(mainTempBlob);
    SafeRelease(denBlob);
    SafeRelease(denTempBlob);
    SafeRelease(compBlob);

    if (ok) {
        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        cbDesc.ByteWidth = sizeof(PrefilterCB);
        ok = ok && SUCCEEDED(dev->CreateBuffer(&cbDesc, nullptr, &g_d3d.cbPrefilter));

        cbDesc.ByteWidth = sizeof(GtaoCB);
        ok = ok && SUCCEEDED(dev->CreateBuffer(&cbDesc, nullptr, &g_d3d.cbGtao));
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

        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        ok = ok && SUCCEEDED(dev->CreateSamplerState(&sd, &g_d3d.linearClamp));
    }

    if (ok) {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode        = D3D11_FILL_SOLID;
        rd.CullMode        = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ok = ok && SUCCEEDED(dev->CreateRasterizerState(&rd, &g_d3d.rs));

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable    = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.StencilEnable  = FALSE;
        ok = ok && SUCCEEDED(dev->CreateDepthStencilState(&dsd, &g_d3d.ds));

        // Hardware multiplicative composite onto m_hdrSceneRt (DestColor * SrcColor, preserving DestAlpha)
        D3D11_BLEND_DESC bdMul{};
        bdMul.RenderTarget[0].BlendEnable           = TRUE;
        bdMul.RenderTarget[0].SrcBlend              = D3D11_BLEND_DEST_COLOR;
        bdMul.RenderTarget[0].DestBlend             = D3D11_BLEND_ZERO;
        bdMul.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
        bdMul.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ZERO;
        bdMul.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ONE;
        bdMul.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
        bdMul.RenderTarget[0].RenderTargetWriteMask =
            D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        ok = ok && SUCCEEDED(dev->CreateBlendState(&bdMul, &g_d3d.bsMultiply));

        // Opaque blend for WorldViewMode_DynamicAO (0x14) debug view
        D3D11_BLEND_DESC bdOpq{};
        bdOpq.RenderTarget[0].BlendEnable           = FALSE;
        bdOpq.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok = ok && SUCCEEDED(dev->CreateBlendState(&bdOpq, &g_d3d.bsOpaque));
    }

    if (ok) {
        const uint32_t zeroPx = 0U;
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = 1;
        td.Height           = 1;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_IMMUTABLE;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initData{&zeroPx, 4, 0};
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, &initData, &g_d3d.blackTex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.blackTex, nullptr, &g_d3d.blackSrv));
    }

    if (ok) {
        auto hilbertIndex64 = [](uint32_t x, uint32_t y) noexcept -> uint16_t {
            uint32_t idx = 0u;
            for (uint32_t curLevel = 32u; curLevel > 0u; curLevel >>= 1u) {
                const uint32_t rx = (x & curLevel) ? 1u : 0u;
                const uint32_t ry = (y & curLevel) ? 1u : 0u;
                idx += curLevel * curLevel * ((3u * rx) ^ ry);
                if (ry == 0u) {
                    if (rx == 1u) {
                        x = 63u - x;
                        y = 63u - y;
                    }
                    const uint32_t t = x;
                    x = y;
                    y = t;
                }
            }
            return static_cast<uint16_t>(idx);
        };
        uint16_t hilbertData[64u * 64u]{};
        for (uint32_t y = 0u; y < 64u; ++y) {
            for (uint32_t x = 0u; x < 64u; ++x) {
                hilbertData[y * 64u + x] = hilbertIndex64(x, y);
            }
        }
        D3D11_TEXTURE2D_DESC htd{};
        htd.Width            = 64u;
        htd.Height           = 64u;
        htd.MipLevels        = 1u;
        htd.ArraySize        = 1u;
        htd.Format           = DXGI_FORMAT_R16_UINT;
        htd.SampleDesc.Count = 1u;
        htd.Usage            = D3D11_USAGE_IMMUTABLE;
        htd.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA hInit{hilbertData, 64u * sizeof(uint16_t), 0u};
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&htd, &hInit, &g_d3d.hilbertLutTex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.hilbertLutTex, nullptr, &g_d3d.hilbertLutSrv));
    }

    if (!ok) {
        log::Error("Gtao: failed to create static D3D11 shaders/states.");
        ReleaseAllD3DResourcesLocked();
        g_compileFailed = true;
        g_failedDevice  = dev;
        return false;
    }

    dev->AddRef();
    g_d3d.device   = dev;
    g_failedDevice = nullptr;
    return true;
}

bool EnsureResolutionTargetsLocked(ID3D11Device* dev, uint32_t w, uint32_t h) noexcept {
    if (w < 16U || h < 16U || w > 16384U || h > 16384U) {
        return false;
    }
    if (g_d3d.width == w && g_d3d.height == h && g_d3d.depthPyrTex != nullptr && g_d3d.aoDenTex != nullptr) {
        return true;
    }
    ReleaseResolutionTargetsLocked();

    const uint32_t aoW = w;
    const uint32_t aoH = h;

    bool ok = true;
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = (std::max)(w >> 1u, 1u);
        td.Height           = (std::max)(h >> 1u, 1u);
        td.MipLevels        = kDepthPyramidMips;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_d3d.depthPyrTex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.depthPyrTex, nullptr, &g_d3d.depthPyrSrv));
        for (uint32_t m = 0; ok && m < kDepthPyramidMips; ++m) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format             = DXGI_FORMAT_R32_FLOAT;
            ud.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = m;
            ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(g_d3d.depthPyrTex, &ud, &g_d3d.depthPyrUav[m]));
        }
    }

    auto createFullR8 = [&](ID3D11Texture2D*& tex, ID3D11ShaderResourceView*& srv, ID3D11UnorderedAccessView*& uav) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = aoW;
        td.Height           = aoH;
        td.MipLevels        = 1;
        td.ArraySize        = 1;
        td.Format           = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex));
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(tex, nullptr, &srv));
        ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(tex, nullptr, &uav));
    };

    if (ok) createFullR8(g_d3d.aoRawTex, g_d3d.aoRawSrv, g_d3d.aoRawUav);
    if (ok) createFullR8(g_d3d.aoDenTex, g_d3d.aoDenSrv, g_d3d.aoDenUav);

    for (uint32_t i = 0; i < 2u && ok; ++i) {
        createFullR8(g_d3d.prevAoTex[i], g_d3d.prevAoSrv[i], g_d3d.prevAoUav[i]);
        if (ok) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width            = aoW;
            td.Height           = aoH;
            td.MipLevels        = 1;
            td.ArraySize        = 1;
            td.Format           = DXGI_FORMAT_R32_UINT;
            td.SampleDesc.Count = 1;
            td.Usage            = D3D11_USAGE_DEFAULT;
            td.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            ok = ok && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_d3d.prevGuideTex[i]));
            ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g_d3d.prevGuideTex[i], nullptr, &g_d3d.prevGuideSrv[i]));
            ok = ok && SUCCEEDED(dev->CreateUnorderedAccessView(g_d3d.prevGuideTex[i], nullptr, &g_d3d.prevGuideUav[i]));
        }
    }

    if (!ok) {
        log::Error("Gtao: failed to allocate %ux%u full-res scratch targets.", w, h);
        ReleaseResolutionTargetsLocked();
        return false;
    }

    g_d3d.width    = w;
    g_d3d.height   = h;
    g_d3d.aoWidth  = aoW;
    g_d3d.aoHeight = aoH;
    return true;
}

// ============================================================================
// Complete D3D11 Immediate-Context State Guard (Graphics + Compute)
// ============================================================================

using ScopedD3D11State = ScopedD3dState<SavedCombinedD3dState<
    D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, kUpsampleSrvCount, 1u, 1u, 7u, kPrefilterUavCount, 2u, 1u, 0u, 0u, true, true>>;

// ============================================================================
// SEH Input Extraction from WorldRendererView & HbaoDrawParams
// ============================================================================

ID3D11ShaderResourceView* ReadTextureSrvSeh(const void* dx11Tex) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(dx11Tex);
    if (!ru::seh::IsPlausibleUserPtr(addr)) {
        return nullptr;
    }
    __try {
        auto* srv = *reinterpret_cast<ID3D11ShaderResourceView* const*>(addr + kOffDx11TextureSrv);
        return ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(srv)) ? srv : nullptr;
    } __except (ru::seh::RecordFaultFilter(g_gtaoSehFault, GetExceptionCode())) {
        return nullptr;
    }
}

bool CaptureViewGBuffersSeh(uintptr_t viewAddr, CapturedViewGBuffer& out) noexcept {
    out = {};
    if (!ru::seh::IsPlausibleUserPtr(viewAddr)) {
        return false;
    }
    __try {
        out.viewIndex = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        out.gb0Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB0Tex);
        out.gb1Tex    = *reinterpret_cast<const void* const*>(viewAddr + kOffViewGB1Tex);
        out.valid     = ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(out.gb0Tex));
        return out.valid;
    } __except (ru::seh::RecordFaultFilter(g_gtaoSehFault, GetExceptionCode())) {
        out = {};
        return false;
    }
}

struct GtaoDrawInputs {
    uint32_t                  viewIndex     = 0u;
    ID3D11DeviceContext*      d3dCtx       = nullptr;
    ID3D11RenderTargetView*   dstRtv       = nullptr;
    ID3D11ShaderResourceView* depthSrv     = nullptr;
    ID3D11ShaderResourceView* gb0Srv       = nullptr;
    ID3D11ShaderResourceView* gb1Srv       = nullptr;
    float                     viewMat[16]{};
    float                     fovY          = 1.0f;
    bool                      multiplyBlend = true;
    float                     hbaoRadius    = 1.0f;
    float                     hbaoContrast  = 1.4f;
    float                     hbaoPowerExp  = 1.0f;
};

bool ExtractGtaoInputsSeh(
    void* dx11RenderCtx,
    const void* hbaoDrawParams,
    const CapturedViewGBuffer& captured,
    GtaoDrawInputs& out) noexcept {
    out = {};
    const auto ctxAddr    = reinterpret_cast<uintptr_t>(dx11RenderCtx);
    const auto paramsAddr = reinterpret_cast<uintptr_t>(hbaoDrawParams);
    if (!ru::seh::IsPlausibleUserPtr(ctxAddr) || !ru::seh::IsPlausibleUserPtr(paramsAddr) || !captured.valid) {
        return false;
    }
    __try {
        const auto d3dCtx = *reinterpret_cast<ID3D11DeviceContext* const*>(ctxAddr + kOffDx11CtxD3dContext);
        const auto targetRt = *reinterpret_cast<const uintptr_t*>(paramsAddr + kOffHbaoTargetRt);
        const auto depthTex = *reinterpret_cast<const void* const*>(paramsAddr + kOffHbaoFullLinDepthTex);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(d3dCtx)) ||
            !ru::seh::IsPlausibleUserPtr(targetRt) ||
            !ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(depthTex))) {
            return false;
        }

        const auto dstRtv = *reinterpret_cast<ID3D11RenderTargetView* const*>(targetRt + kOffDx11RtRtv0);
        if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(dstRtv))) {
            return false;
        }

        auto* depthSrv = ReadTextureSrvSeh(depthTex);
        auto* gb0Srv   = ReadTextureSrvSeh(captured.gb0Tex);
        if (!depthSrv || !gb0Srv) {
            return false;
        }

        out.viewIndex     = captured.viewIndex;
        out.d3dCtx        = d3dCtx;
        out.dstRtv        = dstRtv;
        out.depthSrv      = depthSrv;
        out.gb0Srv        = gb0Srv;
        out.gb1Srv        = ReadTextureSrvSeh(captured.gb1Tex);
        std::memcpy(out.viewMat, reinterpret_cast<const void*>(paramsAddr + kOffHbaoViewMatrix), sizeof(out.viewMat));
        out.fovY          = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoFovY);
        out.multiplyBlend = (*reinterpret_cast<const uint8_t*>(paramsAddr + kOffHbaoMultiplyBlend) != 0U);
        out.hbaoRadius    = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoRadius);
        out.hbaoContrast  = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoContrast);
        out.hbaoPowerExp  = *reinterpret_cast<const float*>(paramsAddr + kOffHbaoPowerExponent);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_gtaoSehFault, GetExceptionCode())) {
        out = {};
        return false;
    }
}

bool QuerySrvDimensions(ID3D11ShaderResourceView* srv, uint32_t& outW, uint32_t& outH) noexcept {
    outW = 0U;
    outH = 0U;
    if (!srv) {
        return false;
    }
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (!res) {
        return false;
    }
    ID3D11Texture2D* tex2d = nullptr;
    const HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d));
    res->Release();
    if (FAILED(hr) || !tex2d) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex2d->GetDesc(&desc);
    tex2d->Release();
    if (desc.Width < 16U || desc.Height < 16U) {
        return false;
    }
    outW = desc.Width;
    outH = desc.Height;
    return true;
}

bool AcquireGtaoSnapshot(
    ID3D11Device* dev,
    uint32_t w,
    uint32_t h,
    bool runTemporalPass,
    bool historyReset,
    GtaoD3DResources& snap,
    uint32_t& outReadIdx,
    uint32_t& outWriteIdx,
    bool& outPrevHistoryValid) noexcept {
    snap = {};
    outReadIdx = 0u;
    outWriteIdx = 0u;
    outPrevHistoryValid = false;
    bool ready = false;
    AcquireSRWLockExclusive(&g_d3dLock);
    if (EnsureStaticResourcesLocked(dev) && EnsureResolutionTargetsLocked(dev, w, h)) {
        if (runTemporalPass) {
            outReadIdx = g_d3d.temporalCurrIdx & 1u;
            outWriteIdx = outReadIdx ^ 1u;
            outPrevHistoryValid = g_d3d.temporalHistoryValid && !historyReset;
            g_d3d.temporalCurrIdx = outWriteIdx;
            g_d3d.temporalHistoryValid = true;
            g_d3d.lastDebugAoIdx = static_cast<int32_t>(outWriteIdx);
        } else {
            g_d3d.temporalHistoryValid = false;
            g_d3d.lastDebugAoIdx = -1;
        }

        snap = g_d3d;
        snap.vs->AddRef();
        snap.csPrefilter->AddRef();
        snap.csMain->AddRef();
        snap.csMainTemporal->AddRef();
        snap.csDenoise->AddRef();
        snap.csDenoiseTemporal->AddRef();
        snap.psComposite->AddRef();
        snap.cbPrefilter->AddRef();
        snap.cbGtao->AddRef();
        snap.pointClamp->AddRef();
        snap.linearClamp->AddRef();
        snap.rs->AddRef();
        snap.ds->AddRef();
        snap.bsMultiply->AddRef();
        snap.bsOpaque->AddRef();
        snap.blackSrv->AddRef();
        snap.hilbertLutSrv->AddRef();
        snap.depthPyrSrv->AddRef();
        for (uint32_t m = 0; m < kDepthPyramidMips; ++m) {
            snap.depthPyrUav[m]->AddRef();
        }
        snap.aoRawSrv->AddRef();
        snap.aoRawUav->AddRef();
        snap.aoDenSrv->AddRef();
        snap.aoDenUav->AddRef();
        for (uint32_t i = 0; i < 2u; ++i) {
            snap.prevAoSrv[i]->AddRef();
            snap.prevAoUav[i]->AddRef();
            snap.prevGuideSrv[i]->AddRef();
            snap.prevGuideUav[i]->AddRef();
        }
        ready = true;
    }
    ReleaseSRWLockExclusive(&g_d3dLock);
    return ready;
}

struct GtaoSnapshotGuard {
    GtaoD3DResources& s;
    ~GtaoSnapshotGuard() noexcept {
        for (uint32_t i = 0; i < 2u; ++i) {
            SafeRelease(s.prevGuideUav[i]);
            SafeRelease(s.prevGuideSrv[i]);
            SafeRelease(s.prevAoUav[i]);
            SafeRelease(s.prevAoSrv[i]);
        }
        SafeRelease(s.aoDenUav);
        SafeRelease(s.aoDenSrv);
        SafeRelease(s.aoRawUav);
        SafeRelease(s.aoRawSrv);
        for (uint32_t m = 0; m < kDepthPyramidMips; ++m) {
            SafeRelease(s.depthPyrUav[m]);
        }
        SafeRelease(s.depthPyrSrv);
        SafeRelease(s.hilbertLutSrv);
        SafeRelease(s.blackSrv);
        SafeRelease(s.bsOpaque);
        SafeRelease(s.bsMultiply);
        SafeRelease(s.ds);
        SafeRelease(s.rs);
        SafeRelease(s.linearClamp);
        SafeRelease(s.pointClamp);
        SafeRelease(s.cbGtao);
        SafeRelease(s.cbPrefilter);
        SafeRelease(s.psComposite);
        SafeRelease(s.csDenoiseTemporal);
        SafeRelease(s.csDenoise);
        SafeRelease(s.csMainTemporal);
        SafeRelease(s.csMain);
        SafeRelease(s.csPrefilter);
        SafeRelease(s.vs);
    }
};

bool BuildGtaoConstantBuffers(
    uint32_t w,
    uint32_t h,
    uint32_t aoW,
    uint32_t aoH,
    const GtaoDrawInputs& in,
    bool multiFrameTaa,
    uint32_t temporalFrameIdx,
    bool temporalReset,
    PrefilterCB& prefCb,
    GtaoCB& gtaoCb) noexcept {
    const float fovY = std::clamp(fb::SanitizeFinite(in.fovY, 1.0f), 0.05f, 3.0f);
    const float focalLenY = 1.0f / std::tan(fovY * 0.5f);
    const float focalLenX = focalLenY * (static_cast<float>(h) / static_cast<float>(w));
    if (!std::isfinite(focalLenX) || !std::isfinite(focalLenY) || focalLenX <= 1e-4f || focalLenY <= 1e-4f) {
        return false;
    }

    const float rawRadius   = fb::SanitizeFinite(in.hbaoRadius, 1.0f);
    const float rawContrast = fb::SanitizeFinite(in.hbaoContrast, 1.4f);
    const float rawPower    = fb::SanitizeFinite(in.hbaoPowerExp, 1.0f);

    prefCb = {};
    prefCb.fullRes[0]    = w;
    prefCb.fullRes[1]    = h;
    prefCb.invFullRes[0] = 1.0f / static_cast<float>(w);
    prefCb.invFullRes[1] = 1.0f / static_cast<float>(h);

    gtaoCb = {};
    gtaoCb.focalLen[0]        = focalLenX;
    gtaoCb.focalLen[1]        = focalLenY;
    gtaoCb.invFocalLen[0]     = 1.0f / focalLenX;
    gtaoCb.invFocalLen[1]     = 1.0f / focalLenY;
    gtaoCb.resolution[0]      = static_cast<float>(w);
    gtaoCb.resolution[1]      = static_cast<float>(h);
    gtaoCb.invResolution[0]   = 1.0f / static_cast<float>(w);
    gtaoCb.invResolution[1]   = 1.0f / static_cast<float>(h);
    gtaoCb.aoResolution[0]    = static_cast<float>(aoW);
    gtaoCb.aoResolution[1]    = static_cast<float>(aoH);
    gtaoCb.invAoResolution[0] = 1.0f / static_cast<float>(aoW);
    gtaoCb.invAoResolution[1] = 1.0f / static_cast<float>(aoH);

    // Frostbite's HbaoDrawParams::viewMatrix transforms world vectors via col-dot (row-vector mul(N, M)).
    gtaoCb.viewAxisX[0] = in.viewMat[0]; gtaoCb.viewAxisX[1] = in.viewMat[4]; gtaoCb.viewAxisX[2] = in.viewMat[8];  gtaoCb.viewAxisX[3] = 0.0f;
    gtaoCb.viewAxisY[0] = in.viewMat[1]; gtaoCb.viewAxisY[1] = in.viewMat[5]; gtaoCb.viewAxisY[2] = in.viewMat[9];  gtaoCb.viewAxisY[3] = 0.0f;
    gtaoCb.viewAxisZ[0] = in.viewMat[2]; gtaoCb.viewAxisZ[1] = in.viewMat[6]; gtaoCb.viewAxisZ[2] = in.viewMat[10]; gtaoCb.viewAxisZ[3] = 0.0f;

    gtaoCb.effectRadius        = std::clamp(rawRadius * 0.78f, 0.65f, 1.25f);
    gtaoCb.maxScreenRadiusPx   = static_cast<float>(w) * 0.045f;
    gtaoCb.thickness           = 0.65f; // XeGTAO foreground thinOccluderCompensation (D.z > 0)
    gtaoCb.thicknessDistScale  = 0.78f; // XeGTAO falloffRange ratio of effectRadius
    gtaoCb.maxThickness        = 0.0f;  // Unused; kept to preserve GtaoCB layout
    gtaoCb.normalBias          = 0.0010f;
    // Fold Frostbite's HbaoContrast + HbaoPowerExponent into a monotonic power curve (never linear
    // subtraction 1 - (1 - vis) * contrast, which clips valid cosine-weighted crevices to 0.0).
    const float normContrast   = std::clamp(rawContrast * 0.82f, 0.9f, 1.6f);
    const float clampedPower   = std::clamp(rawPower, 0.85f, 1.6f);
    gtaoCb.powerExponent       = std::clamp(clampedPower * (0.42f + 0.45f * normContrast), 0.85f, 1.02f);
    gtaoCb.contrast            = normContrast;
    gtaoCb.multiBounceStrength = (in.gb1Srv != nullptr) ? 0.85f : 0.0f;
    gtaoCb.mipBias             = 0.5f;
    gtaoCb.depthSharpness      = 12.0f;
    gtaoCb.fullResInt[0]        = w;
    gtaoCb.fullResInt[1]        = h;
    gtaoCb.aoResInt[0]          = aoW;
    gtaoCb.aoResInt[1]          = aoH;
    gtaoCb.discardSky           = in.multiplyBlend ? 1u : 0u;
    gtaoCb.temporalActive       = multiFrameTaa ? 1u : 0u;
    gtaoCb.temporalFrameIndex   = multiFrameTaa ? (temporalFrameIdx & 63u) : 0u;
    gtaoCb.temporalReset        = temporalReset ? 1u : 0u;
    gtaoCb.temporalPad          = 0.0f;
    return true;
}

ID3D11ShaderResourceView* DispatchGtaoComputePasses(
    ID3D11DeviceContext* d3dCtx,
    const GtaoD3DResources& snap,
    uint32_t w,
    uint32_t h,
    ID3D11ShaderResourceView* depthSrv,
    ID3D11ShaderResourceView* gb0Srv,
    bool runTemporalPass,
    ID3D11ShaderResourceView* mvSrv,
    uint32_t readIdx,
    uint32_t writeIdx) noexcept {
    ID3D11ShaderResourceView*  const nullSrvs[7]{};
    ID3D11UnorderedAccessView* const nullUavs[kPrefilterUavCount]{};
    ID3D11Buffer*              const nullCb[1]    = {nullptr};
    ID3D11SamplerState*        const nullSamps[2]{};
    UINT keepCounts[kPrefilterUavCount];
    for (UINT& kc : keepCounts) kc = ~0u;

    // Pass 1 (CS): 1-Dispatch 4-Mip Half-Res Linear Depth Pyramid (1/2..1/16)
    ID3D11UnorderedAccessView* prefUavs[kPrefilterUavCount] = {
        snap.depthPyrUav[0],
        snap.depthPyrUav[1],
        snap.depthPyrUav[2],
        snap.depthPyrUav[3],
    };
    d3dCtx->CSSetShader(snap.csPrefilter, nullptr, 0);
    d3dCtx->CSSetConstantBuffers(0, 1, &snap.cbPrefilter);
    d3dCtx->CSSetSamplers(0, 1, &snap.pointClamp);
    d3dCtx->CSSetShaderResources(0, 1, &depthSrv);
    d3dCtx->CSSetUnorderedAccessViews(0, kPrefilterUavCount, prefUavs, keepCounts);
    d3dCtx->Dispatch((w + 15U) / 16U, (h + 15U) / 16U, 1U);

    // Pass 2 (CS): Full-Res XeGTAO Horizon Integration (3x4 temporal, 4x4 static)
    d3dCtx->CSSetUnorderedAccessViews(0, kPrefilterUavCount, nullUavs, keepCounts);
    d3dCtx->CSSetShader(runTemporalPass ? snap.csMainTemporal : snap.csMain, nullptr, 0);
    d3dCtx->CSSetConstantBuffers(0, 1, &snap.cbGtao);
    d3dCtx->CSSetSamplers(0, 1, &snap.pointClamp);
    ID3D11ShaderResourceView* mainSrvs[4] = {
        depthSrv,
        snap.depthPyrSrv,
        gb0Srv,
        snap.hilbertLutSrv,
    };
    d3dCtx->CSSetShaderResources(0, 4, mainSrvs);
    d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap.aoRawUav, keepCounts);
    d3dCtx->Dispatch((snap.aoWidth + 15U) / 16U, (snap.aoHeight + 15U) / 16U, 1U);

    // Pass 3 (CS): Full-Res LDS Bilateral Denoise (fused with temporal accumulation when active)
    d3dCtx->CSSetUnorderedAccessViews(0, 1, nullUavs, keepCounts);
    ID3D11ShaderResourceView* finalAoSrv = snap.aoDenSrv;
    if (runTemporalPass && mvSrv != nullptr) {
        d3dCtx->CSSetShader(snap.csDenoiseTemporal, nullptr, 0);
        ID3D11SamplerState* denSamps[2] = { snap.linearClamp, snap.pointClamp };
        d3dCtx->CSSetSamplers(0, 2, denSamps);
        ID3D11ShaderResourceView* denTempSrvs[7] = {
            snap.aoRawSrv,
            depthSrv,
            gb0Srv,
            snap.depthPyrSrv,
            mvSrv,
            snap.prevAoSrv[readIdx],
            snap.prevGuideSrv[readIdx],
        };
        ID3D11UnorderedAccessView* denTempUavs[2] = {
            snap.prevAoUav[writeIdx],
            snap.prevGuideUav[writeIdx],
        };
        d3dCtx->CSSetShaderResources(0, 7, denTempSrvs);
        d3dCtx->CSSetUnorderedAccessViews(0, 2, denTempUavs, keepCounts);
        d3dCtx->Dispatch((snap.aoWidth + 15U) / 16U, (snap.aoHeight + 15U) / 16U, 1U);
        finalAoSrv = snap.prevAoSrv[writeIdx];
    } else {
        d3dCtx->CSSetShader(snap.csDenoise, nullptr, 0);
        ID3D11ShaderResourceView* denSrvs[4] = {
            snap.aoRawSrv,
            depthSrv,
            gb0Srv,
            snap.depthPyrSrv,
        };
        d3dCtx->CSSetShaderResources(0, 4, denSrvs);
        d3dCtx->CSSetUnorderedAccessViews(0, 1, &snap.aoDenUav, keepCounts);
        d3dCtx->Dispatch((snap.aoWidth + 15U) / 16U, (snap.aoHeight + 15U) / 16U, 1U);
    }

    // Cleanly unbind all CS state before single CS -> PS transition
    d3dCtx->CSSetUnorderedAccessViews(0, 2, nullUavs, keepCounts);
    d3dCtx->CSSetShaderResources(0, 7, nullSrvs);
    d3dCtx->CSSetConstantBuffers(0, 1, nullCb);
    d3dCtx->CSSetSamplers(0, 2, nullSamps);
    d3dCtx->CSSetShader(nullptr, nullptr, 0);
    return finalAoSrv;
}

bool RenderGtao(const GtaoDrawInputs& in) noexcept {
    // Query exact view dimensions from Frostbite's full-res linear depth texture.
    uint32_t w = 0U;
    uint32_t h = 0U;
    if (!QuerySrvDimensions(in.depthSrv, w, h)) {
        return false;
    }

    const bool multiFrameTaa = (in.viewIndex == 0u) && ru::display::IsMultiFrameTaaActive();
    const ScopedMotionVectorViewResources mvGuard{
        multiFrameTaa ? ru::display::GetMotionVectorViewResources(0u) : MotionVectorViewResources{}
    };
    const MotionVectorViewResources& mvRes = mvGuard.res;
    const bool runTemporalPass =
        multiFrameTaa && mvRes.valid && (mvRes.mvSrv != nullptr) &&
        (mvRes.width == w) && (mvRes.height == h);
    const uint32_t temporalFrameIdx = multiFrameTaa ? (ru::display::GetTemporalFrameIndex() & 63u) : 0u;

    ID3D11Device* dev = nullptr;
    in.d3dCtx->GetDevice(&dev);
    if (!dev) {
        return false;
    }

    GtaoD3DResources snap{};
    uint32_t readIdx = 0u;
    uint32_t writeIdx = 0u;
    bool prevHistoryValid = false;
    const bool ready = AcquireGtaoSnapshot(
        dev, w, h, runTemporalPass, mvRes.historyReset,
        snap, readIdx, writeIdx, prevHistoryValid);
    dev->Release();
    if (!ready) {
        return false;
    }
    GtaoSnapshotGuard snapGuard{snap};

    const bool temporalReset = !runTemporalPass || !prevHistoryValid || mvRes.historyReset;
    PrefilterCB prefCb{};
    GtaoCB      gtaoCb{};
    if (!BuildGtaoConstantBuffers(
            w, h, snap.aoWidth, snap.aoHeight, in,
            runTemporalPass, temporalFrameIdx, temporalReset, prefCb, gtaoCb)) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(in.d3dCtx->Map(snap.cbPrefilter, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    std::memcpy(mapped.pData, &prefCb, sizeof(prefCb));
    in.d3dCtx->Unmap(snap.cbPrefilter, 0);

    if (FAILED(in.d3dCtx->Map(snap.cbGtao, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    std::memcpy(mapped.pData, &gtaoCb, sizeof(gtaoCb));
    in.d3dCtx->Unmap(snap.cbGtao, 0);

    ScopedD3D11State savedState(in.d3dCtx);

    // Unbind OM targets and PS SRVs so linear depth (just written by linearizeDepth) has zero RTV/SRV hazards.
    ID3D11RenderTargetView*   nullRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11ShaderResourceView* nullSrvs[kUpsampleSrvCount]{};
    in.d3dCtx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);
    in.d3dCtx->PSSetShaderResources(0, kUpsampleSrvCount, nullSrvs);

    ID3D11ShaderResourceView* const finalAoSrv = DispatchGtaoComputePasses(
        in.d3dCtx, snap, w, h, in.depthSrv, in.gb0Srv,
        runTemporalPass, mvRes.mvSrv, readIdx, writeIdx);

    // ------------------------------------------------------------------------
    // Pass 4 (PS): Full-Res Jimenez Multi-Bounce Composite
    // ------------------------------------------------------------------------
    ID3D11RenderTargetView* dstRtv = in.dstRtv;
    in.d3dCtx->OMSetRenderTargets(1, &dstRtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width    = static_cast<float>(w);
    vp.Height   = static_cast<float>(h);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    in.d3dCtx->RSSetViewports(1, &vp);

    in.d3dCtx->GSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->HSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->DSSetShader(nullptr, nullptr, 0);
    in.d3dCtx->IASetInputLayout(nullptr);
    in.d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    in.d3dCtx->RSSetState(snap.rs);
    in.d3dCtx->OMSetDepthStencilState(snap.ds, 0);
    constexpr float kBlendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    in.d3dCtx->OMSetBlendState(in.multiplyBlend ? snap.bsMultiply : snap.bsOpaque, kBlendFactor, 0xFFFFFFFFU);

    in.d3dCtx->VSSetShader(snap.vs, nullptr, 0);
    in.d3dCtx->PSSetShader(snap.psComposite, nullptr, 0);
    in.d3dCtx->PSSetConstantBuffers(0, 1, &snap.cbGtao);
    ID3D11ShaderResourceView* upsSrvs[kUpsampleSrvCount] = {
        finalAoSrv,
        in.gb1Srv ? in.gb1Srv : snap.blackSrv,
    };
    in.d3dCtx->PSSetShaderResources(0, kUpsampleSrvCount, upsSrvs);
    in.d3dCtx->Draw(3, 0);

    const int prevLogged = g_lastLoggedState.exchange(1, std::memory_order_acq_rel);
    if (prevLogged != 1) {
        log::Info("Gtao: active (%ux%u, %s, multi-bounce=%s).",
                  w, h,
                  runTemporalPass ? "temporal" : "static",
                  (in.gb1Srv != nullptr) ? "on" : "off");
    }
    return true;
}

// ============================================================================
// Hooks
// ============================================================================

void OnDrawViewBeforeHbao(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) || !g_gtaoEnabled.load(std::memory_order_acquire)) {
        return;
    }

    CapturedViewGBuffer cap{};
    if (CaptureViewGBuffersSeh(static_cast<uintptr_t>(ctx.rsi), cap)) {
        AcquireSRWLockExclusive(&g_captureLock);
        g_capturedView = cap;
        ReleaseSRWLockExclusive(&g_captureLock);
    }
}

void AddRefHbaoAsset(void* assetPtr) noexcept {
    if (assetPtr && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(assetPtr))) {
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(reinterpret_cast<uintptr_t>(assetPtr) + 0x08ULL));
    }
}

void ReleaseHbaoAsset(void* assetPtr) noexcept {
    if (assetPtr && ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(assetPtr))) {
        reinterpret_cast<FnAssetRelease>(kAddrAssetRelease)(assetPtr);
    }
}

void ClearDeferredHbaoInit() noexcept {
    void* oldAsset = nullptr;
    AcquireSRWLockExclusive(&g_deferredHbaoLock);
    oldAsset = g_deferredHbao.assetPtr;
    g_deferredHbao = {};
    ReleaseSRWLockExclusive(&g_deferredHbaoLock);
    ReleaseHbaoAsset(oldAsset);
}

void __fastcall Hooked_HbaoSystemInit(void* arena, void* assetPtr, uint32_t viewCount, const HbaoViewSize* sizes) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    bool validDims = (arena != nullptr && assetPtr != nullptr &&
                      viewCount >= 1u && viewCount <= kMaxSavedHbaoViews && sizes != nullptr);
    if (validDims) {
        for (uint32_t i = 0u; i < viewCount; ++i) {
            if (sizes[i].width < 16u || sizes[i].width > 16384u ||
                sizes[i].height < 16u || sizes[i].height > 16384u) {
                validDims = false;
                break;
            }
        }
    }
    const bool canDefer = validDims;
    void* oldAsset = nullptr;
    if (canDefer) {
        AddRefHbaoAsset(assetPtr);
        AcquireSRWLockExclusive(&g_deferredHbaoLock);
        oldAsset                 = g_deferredHbao.assetPtr;
        g_deferredHbao.valid     = true;
        g_deferredHbao.arena     = arena;
        g_deferredHbao.assetPtr  = assetPtr;
        g_deferredHbao.viewCount = viewCount;
        for (uint32_t i = 0u; i < viewCount; ++i) {
            g_deferredHbao.sizes[i] = sizes[i];
        }
        ReleaseSRWLockExclusive(&g_deferredHbaoLock);
        ReleaseHbaoAsset(oldAsset);
    } else {
        ClearDeferredHbaoInit();
    }

    if (canDefer &&
        !g_shuttingDown.load(std::memory_order_acquire) &&
        g_gtaoEnabled.load(std::memory_order_acquire) &&
        *g_hbaoDestroyHook) {
        AcquireSRWLockExclusive(&g_hbaoSystemLock);
        g_hbaoDestroyHook->call<void>();
        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
        log::Debug("Gtao: deferred stock HbaoSystem render targets (%ux%u, %u view(s)) while GTAO is active.",
                  sizes[0].width, sizes[0].height, viewCount);
        return;
    }

    if (*g_hbaoInitHook) {
        AcquireSRWLockExclusive(&g_hbaoSystemLock);
        g_hbaoInitHook->call<void>(arena, assetPtr, viewCount, sizes);
        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
    }
}

void __fastcall Hooked_HbaoSystemDestroy() {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    ClearDeferredHbaoInit();
    if (*g_hbaoDestroyHook) {
        AcquireSRWLockExclusive(&g_hbaoSystemLock);
        g_hbaoDestroyHook->call<void>();
        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
    }
}

void* EnsureStockHbaoSystemAllocated() noexcept {
    uintptr_t existing = 0;
    if (ru::seh::SafeReadPtr(kGlobalHbaoSystem, existing) && existing != 0) {
        return reinterpret_cast<void*>(existing);
    }
    if (!*g_hbaoInitHook) {
        return nullptr;
    }

    DeferredHbaoInitState copy{};
    AcquireSRWLockShared(&g_deferredHbaoLock);
    copy = g_deferredHbao;
    if (copy.valid) {
        AddRefHbaoAsset(copy.assetPtr);
    }
    ReleaseSRWLockShared(&g_deferredHbaoLock);

    if (!copy.valid || copy.arena == nullptr || copy.assetPtr == nullptr ||
        copy.viewCount == 0u || copy.viewCount > kMaxSavedHbaoViews) {
        if (copy.valid) {
            ReleaseHbaoAsset(copy.assetPtr);
        }
        return nullptr;
    }

    AcquireSRWLockExclusive(&g_hbaoSystemLock);
    g_hbaoInitHook->call<void>(copy.arena, copy.assetPtr, copy.viewCount, copy.sizes.data());
    ReleaseSRWLockExclusive(&g_hbaoSystemLock);
    ReleaseHbaoAsset(copy.assetPtr);

    uintptr_t created = 0;
    if (ru::seh::SafeReadPtr(kGlobalHbaoSystem, created) && created != 0) {
        log::Debug("Gtao: lazily allocated stock HbaoSystem render targets (%ux%u, %u view(s)) for stock HBAO.",
                  copy.sizes[0].width, copy.sizes[0].height, copy.viewCount);
        return reinterpret_cast<void*>(created);
    }
    return nullptr;
}

void __fastcall Hooked_DrawHbao(void* hbaoSystem, void* dx11RenderCtx, uint32_t viewIndex, const void* hbaoDrawParams) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    if (!g_shuttingDown.load(std::memory_order_acquire)) {
        if (g_gtaoEnabled.load(std::memory_order_acquire)) {
            CapturedViewGBuffer captured{};
            AcquireSRWLockExclusive(&g_captureLock);
            if (g_capturedView.valid && g_capturedView.viewIndex == viewIndex) {
                captured = g_capturedView;
            }
            g_capturedView = {};
            ReleaseSRWLockExclusive(&g_captureLock);

            GtaoDrawInputs inputs{};
            if (ExtractGtaoInputsSeh(dx11RenderCtx, hbaoDrawParams, captured, inputs) && RenderGtao(inputs)) {
                if (hbaoSystem != nullptr &&
                    g_lazyHbaoArmed.load(std::memory_order_acquire) &&
                    *g_hbaoDestroyHook) {
                    bool hasSavedInit = false;
                    AcquireSRWLockShared(&g_deferredHbaoLock);
                    hasSavedInit = g_deferredHbao.valid;
                    ReleaseSRWLockShared(&g_deferredHbaoLock);
                    if (hasSavedInit) {
                        AcquireSRWLockExclusive(&g_hbaoSystemLock);
                        g_hbaoDestroyHook->call<void>();
                        ReleaseSRWLockExclusive(&g_hbaoSystemLock);
                        log::Debug("Gtao: released stock HbaoSystem render targets after switching to GTAO.");
                    }
                }
                return;
            }
        } else {
            const int prevLogged = g_lastLoggedState.exchange(0, std::memory_order_acq_rel);
            if (prevLogged == 1) {
                log::Info("Gtao: switched back to Frostbite HBAO.");
                AcquireSRWLockExclusive(&g_captureLock);
                g_capturedView = {};
                ReleaseSRWLockExclusive(&g_captureLock);
                AcquireSRWLockExclusive(&g_d3dLock);
                ReleaseResolutionTargetsLocked();
                ReleaseSRWLockExclusive(&g_d3dLock);
            }
        }
    }

    if (hbaoSystem == nullptr &&
        !g_shuttingDown.load(std::memory_order_acquire) &&
        !g_gtaoEnabled.load(std::memory_order_acquire) &&
        g_lazyHbaoArmed.load(std::memory_order_acquire)) {
        hbaoSystem = EnsureStockHbaoSystemAllocated();
    }
    if (hbaoSystem != nullptr && *g_drawHbaoHook) {
        g_drawHbaoHook->call<void>(hbaoSystem, dx11RenderCtx, viewIndex, hbaoDrawParams);
    }
}

void ShutdownGtao() noexcept {
    g_shuttingDown.store(true, std::memory_order_release);
    if (!ru::hooks::DrainActiveCalls(g_activeHookCalls, 200)) {
        log::Warn("Gtao: active hook calls did not drain within 200 ms; skipping resource release.");
        return;
    }
    AcquireSRWLockExclusive(&g_captureLock);
    g_capturedView = {};
    ReleaseSRWLockExclusive(&g_captureLock);
    AcquireSRWLockExclusive(&g_d3dLock);
    ReleaseAllD3DResourcesLocked();
    ReleaseSRWLockExclusive(&g_d3dLock);
    ClearDeferredHbaoInit();
}

} // namespace

void SetGtaoEnabled(bool enabled) noexcept {
    const bool prev = g_gtaoEnabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled) {
        AcquireSRWLockExclusive(&g_d3dLock);
        g_d3d.temporalHistoryValid = false;
        g_d3d.lastDebugAoIdx       = -1;
        ReleaseSRWLockExclusive(&g_d3dLock);
    }
}

GtaoDebugSrv GetGtaoDebugSrv() noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    GtaoDebugSrv out{};
    if (g_shuttingDown.load(std::memory_order_acquire) || !g_gtaoEnabled.load(std::memory_order_acquire)) {
        return out;
    }
    AcquireSRWLockShared(&g_d3dLock);
    ID3D11ShaderResourceView* srv = g_d3d.aoDenSrv;
    if (g_d3d.lastDebugAoIdx == 0 || g_d3d.lastDebugAoIdx == 1) {
        ID3D11ShaderResourceView* tempSrv = g_d3d.prevAoSrv[g_d3d.lastDebugAoIdx];
        if (tempSrv != nullptr) {
            srv = tempSrv;
        }
    }
    if (srv != nullptr && g_d3d.aoWidth > 0u && g_d3d.aoHeight > 0u) {
        srv->AddRef();
        out.aoSrv  = srv;
        out.width  = g_d3d.aoWidth;
        out.height = g_d3d.aoHeight;
        out.valid  = true;
    }
    ReleaseSRWLockShared(&g_d3dLock);
    return out;
}

void InstallGtao() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ru::events::RegisterOnPostProcessAoSync(&SetGtaoEnabled);
    ru::events::RegisterOnConfigChanged([](const Config& cfg) {
        const bool want = (cfg.ambientOcclusion == AmbientOcclusionMode::Gtao);
        if (want != g_gtaoEnabled.load(std::memory_order_acquire)) {
            SetGtaoEnabled(want);
        }
    });
    ru::events::RegisterOnCleanExit(&ShutdownGtao);
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    const bool enabled = (Config::Get().ambientOcclusion == AmbientOcclusionMode::Gtao);
    g_gtaoEnabled.store(enabled, std::memory_order_release);

    const bool midOk =
        ru::hooks::VerifyFunctionPdataContaining(kAddrDrawViewHbaoMid, kAddrDrawViewRoot, kAddrDrawViewEnd, "WorldRenderer::drawView(HBAO)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrDrawViewHbaoMid, kSigDrawViewHbaoMid, sizeof(kSigDrawViewHbaoMid), "WorldRenderer::drawView(HBAO)");

    const bool drawOk =
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDrawHbao,
            kAddrDrawHbaoEnd,
            kSigDrawHbao,
            sizeof(kSigDrawHbao),
            "HbaoSystem::drawHbao",
            true);

    if (!midOk || !drawOk) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    g_shuttingDown.store(false, std::memory_order_release);

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    const bool hooksOk =
        tx.AddMid(g_drawViewHbaoMidHook, kAddrDrawViewHbaoMid, &OnDrawViewBeforeHbao, "WorldRenderer::drawView(HBAO)") &&
        tx.AddInline(g_drawHbaoHook, kAddrDrawHbao, reinterpret_cast<void*>(&Hooked_DrawHbao), "HbaoSystem::drawHbao");

    if (!hooksOk) {
        log::Error("Gtao: atomic hook installation failed.");
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    // Optionally hook HbaoSystem::init / ::destroy to lazily defer 24 B/px stock HBAO targets
    // when GTAO is active (reclaims 47.46 MiB @ 1080p / 189.84 MiB @ 4K dead VRAM).
    if (ru::hooks::VerifyPrologueBytes(kAddrAssetRelease, kSigAssetRelease, sizeof(kSigAssetRelease), "Gtao::AssetRelease")) {
        ru::hooks::HookTransaction lazyTx;
        lazyTx.SetDrainCounter(&g_activeHookCalls, 200);
        const bool lazyOk =
            lazyTx.AddInlineVerified(
                g_hbaoInitHook,
                kAddrHbaoInit,
                kAddrHbaoInitEnd,
                kSigHbaoInit,
                sizeof(kSigHbaoInit),
                reinterpret_cast<void*>(&Hooked_HbaoSystemInit),
                "HbaoSystem::init",
                true) &&
            lazyTx.AddInlineVerified(
                g_hbaoDestroyHook,
                kAddrHbaoDestroy,
                kAddrHbaoDestroyEnd,
                kSigHbaoDestroy,
                sizeof(kSigHbaoDestroy),
                reinterpret_cast<void*>(&Hooked_HbaoSystemDestroy),
                "HbaoSystem::destroy",
                true);
        if (lazyOk) {
            lazyTx.Commit();
            g_lazyHbaoArmed.store(true, std::memory_order_release);
            log::Debug("Gtao: lazy HbaoSystem RT deferral armed (init=0x%llX, destroy=0x%llX).",
                      static_cast<unsigned long long>(kAddrHbaoInit),
                      static_cast<unsigned long long>(kAddrHbaoDestroy));
        } else {
            lazyTx.Rollback();
            log::Warn("Gtao: lazy HbaoSystem deferral verification failed; stock targets will stay allocated.");
        }
    }

    PrecompileHlslShaderAsync("Gtao", gtao_detail::kHlslGtaoVs, sizeof(gtao_detail::kHlslGtaoVs) - 1,
                              "VS_GtaoFullscreen", "VS_GtaoFullscreen", "vs_5_0", nullptr, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Gtao", gtao_detail::kHlslGtaoPrefilterCs, sizeof(gtao_detail::kHlslGtaoPrefilterCs) - 1,
                              "CS_GtaoPrefilterDepth", "CS_GtaoPrefilterDepth", "cs_5_0", nullptr, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Gtao", gtao_detail::kHlslGtaoMainCs, sizeof(gtao_detail::kHlslGtaoMainCs) - 1,
                              "CS_GtaoMain_Static", "CS_GtaoMain", "cs_5_0", kMacrosGtaoStatic, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Gtao", gtao_detail::kHlslGtaoMainCs, sizeof(gtao_detail::kHlslGtaoMainCs) - 1,
                              "CS_GtaoMain_Temporal", "CS_GtaoMain", "cs_5_0", kMacrosGtaoTemporal, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Gtao", gtao_detail::kHlslGtaoDenoiseCs, sizeof(gtao_detail::kHlslGtaoDenoiseCs) - 1,
                              "CS_GtaoDenoise_Static", "CS_GtaoDenoise", "cs_5_0", kMacrosGtaoStatic, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Gtao", gtao_detail::kHlslGtaoDenoiseCs, sizeof(gtao_detail::kHlslGtaoDenoiseCs) - 1,
                              "CS_GtaoDenoise_Temporal", "CS_GtaoDenoise", "cs_5_0", kMacrosGtaoTemporal, kD3dCompileOptLevel3, enabled);
    PrecompileHlslShaderAsync("Gtao", gtao_detail::kHlslGtaoCompositePs, sizeof(gtao_detail::kHlslGtaoCompositePs) - 1,
                              "PS_GtaoComposite", "PS_GtaoComposite", "ps_5_0", nullptr, kD3dCompileOptLevel3, enabled);

    log::Debug("Gtao: hooked drawView(HBAO) @ 0x%llX, drawHbao @ 0x%llX (enabled=%d).",
              static_cast<unsigned long long>(kAddrDrawViewHbaoMid),
              static_cast<unsigned long long>(kAddrDrawHbao),
              enabled ? 1 : 0);
}

} // namespace ru::display
