// SPDX-License-Identifier: MIT
#include "display/MotionBlur.h"
#include "display/D3d11Helpers.h"
#include "display/MotionBlurShaders.h"
#include "display/MotionVectors.h"

#include "core/Callbacks.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/RendererLayout.h"

#include <windows.h>
#include <d3d11_1.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

using namespace ru::display::mb_detail;
using ru::mem::SafeRelease;

// Verified engine structure offsets.
constexpr size_t kOffWorldRendererSettings      = ru::frostbite::render::kOffWorldRendererSettings;
constexpr size_t kOffWorldRendererGameDeltaTime = ru::frostbite::render::kOffWorldRendererDeltaTime;
constexpr size_t kOffWorldRendererRealDeltaTime = 0x0210ULL;

constexpr size_t kOffWrsMotionBlurScale         = 0x0078ULL;
constexpr size_t kOffWrsMotionBlurMax           = 0x0080ULL;
constexpr size_t kOffWrsMotionBlurMaxFrameTime  = 0x0094ULL;
constexpr size_t kOffWrsMotionBlurEnable        = 0x0106ULL;

constexpr size_t kOffViewIndex                  = ru::frostbite::render::kOffViewIndex;
constexpr size_t kOffViewIsCameraCut            = ru::frostbite::render::kOffViewIsCameraCut;
constexpr size_t kOffViewVemMotionBlurScale     = 0x324D8ULL;
constexpr size_t kOffViewVemMotionBlurMax       = 0x324DCULL;
constexpr size_t kOffViewVemRadialBlurCenter    = 0x324E4ULL;
constexpr size_t kOffViewVemRadialBlurOffset    = 0x324ECULL;
constexpr size_t kOffViewVemRadialBlurScale     = 0x324F0ULL;
constexpr size_t kOffViewVemMotionBlurEnable    = 0x324F4ULL;
constexpr size_t kOffViewVemMotionBlurCentered  = 0x324F5ULL;
constexpr size_t kOffViewVemRadialBlurEnable    = 0x324F6ULL;

constexpr uint32_t kMaxViews                    = 2u;
constexpr uint32_t kTileSize                    = 16u;
constexpr uint32_t kTileBucketCount             = 9u; // 0: Tier0 Copy, 1..4: Tier1 2/4/6/8p, 5..8: Tier2 2/4/6/8p
constexpr uint32_t kMvPassKindMotionBlur        = 3u;
constexpr float    kReferenceShutterTime        = 1.0f / 30.0f;
constexpr float    kPairThresh2Frac             = 0.0021f;  // ~4 px @ 1080p, ~8 px @ 4K.
constexpr float    kPairThresh4Frac             = 0.00625f; // ~12 px @ 1080p, ~24 px @ 4K.
constexpr float    kPairThresh6Frac             = 0.0146f;  // ~28 px @ 1080p, ~56 px @ 4K.

// ---------------------------------------------------------------------------
// Constant Buffer & State Structs
// ---------------------------------------------------------------------------

struct alignas(16) MotionBlurCB {
    uint32_t frameDims[2]{};
    uint32_t tileDims[2]{};
    float    rcpFrame[2]{};
    float    velScalePx[2]{};
    float    maxBlurPx          = 57.6f;
    float    centerBias         = 0.0f;
    float    ignTimeOffset      = 0.0f;
    uint32_t maxTiles           = 0u;
    float    radialParams[4]{};
    float    radialOffsetScaled = 0.0f;
    float    pairThresh2Px      = 4.0f;
    float    pairThresh4Px      = 12.0f;
    float    pairThresh6Px      = 28.0f;
    uint32_t colorFlags         = 0u;
    uint32_t padColor[3]{};
};
static_assert(sizeof(MotionBlurCB) == 96u && (sizeof(MotionBlurCB) % 16u == 0u), "MotionBlurCB layout mismatch");

struct ShaderAssets {
    ID3D11Device*            dev                = nullptr;
    ID3D11ComputeShader*     csTileMinMax[4]{}; // 0: rad0/m0, 1: rad1/m0, 2: rad0/m1 (1:1 Gather), 3: rad0/m2 (2:1 Load)
    ID3D11VertexShader*      vsScatter          = nullptr;
    ID3D11PixelShader*       psScatter          = nullptr;
    ID3D11ComputeShader*     csTileClassify     = nullptr;
    ID3D11VertexShader*      vsTileQuad         = nullptr;
    ID3D11VertexShader*      vsTileQuadVel      = nullptr;
    ID3D11PixelShader*       psTier0Copy[2]{};  // [srgb 0/1]
    ID3D11PixelShader*       psTier1[4][2][2]{};    // [pairIdx 0..3][rad 0/1][srgb 0/1]
    ID3D11PixelShader*       psTier2[4][2][2][2]{}; // [pairIdx 0..3][rad 0/1][srgb 0/1][trailing 0/1]
    ID3D11Buffer*            cbParams           = nullptr;
    ID3D11Buffer*            tileArgsInitBuf    = nullptr;
    ID3D11SamplerState*      sampLinearClamp    = nullptr;
    ID3D11SamplerState*      sampPointClamp     = nullptr;
    ID3D11RasterizerState*   rsCullNone         = nullptr;
    ID3D11DepthStencilState* dssDisabled        = nullptr;
    ID3D11DepthStencilState* dssScatterLess     = nullptr;
    ID3D11BlendState*        bsOpaque           = nullptr;
    bool                     compiled           = false;
};

struct PerViewResources {
    ID3D11Device*             dev               = nullptr;
    uint32_t                  width             = 0u;
    uint32_t                  height            = 0u;
    uint32_t                  tileW             = 0u;
    uint32_t                  tileH             = 0u;

    ID3D11Texture2D*          tileMaxTex        = nullptr;
    ID3D11UnorderedAccessView* tileMaxUav       = nullptr;
    ID3D11ShaderResourceView* tileMaxSrv        = nullptr;

    ID3D11Texture2D*          tileBoundsTex     = nullptr;
    ID3D11UnorderedAccessView* tileBoundsUav    = nullptr;
    ID3D11ShaderResourceView* tileBoundsSrv     = nullptr;

    ID3D11Texture2D*          halfVelDepthTex   = nullptr;
    ID3D11UnorderedAccessView* halfVelDepthUav  = nullptr;
    ID3D11ShaderResourceView* halfVelDepthSrv   = nullptr;

    ID3D11Texture2D*          scatterMaxTex     = nullptr;
    ID3D11RenderTargetView*   scatterMaxRtv     = nullptr;
    ID3D11ShaderResourceView* scatterMaxSrv     = nullptr;

    ID3D11Texture2D*          scatterDepthTex   = nullptr;
    ID3D11DepthStencilView*   scatterDepthDsv   = nullptr;

    ID3D11Buffer*             tileListBuf       = nullptr;
    ID3D11UnorderedAccessView* tileListUav      = nullptr;
    ID3D11ShaderResourceView* tileListSrv[kTileBucketCount]{};

    ID3D11Buffer*             tileArgsBuf       = nullptr;
    ID3D11UnorderedAccessView* tileArgsUav      = nullptr;

    struct PendingMotionBlur {
        bool                      valid           = false;
        bool                      useRadial       = false;
        float                     velScaleUv      = 0.0f;
        float                     maxBlurUv       = 0.0f;
        float                     centerBias      = 0.0f;
        float                     radialCenter[2] = { 0.5f, 0.5f };
        float                     radialOffset    = 0.3f;
        float                     radialScale     = 0.1f;
        ID3D11ShaderResourceView* mvSrv           = nullptr;
        ID3D11ShaderResourceView* linearDepthSrv  = nullptr;
    } pending{};

    bool                      hasFrozenParams       = false;
    struct MotionBlurFrameParams {
        float   realDt          = 0.0f;
        float   wrsScale        = 0.1f;
        float   vemScale        = 1.0f;
        float   maxBlurUv       = 0.03f;
        uint8_t vemCentered     = 1u;
        uint8_t useRadial       = 0u;
        float   radialCenter[2] = { 0.5f, 0.5f };
        float   radialOffset    = 0.3f;
        float   radialScale     = 0.1f;
    } frozenParams{};
};

using MotionBlurFrameParams = PerViewResources::MotionBlurFrameParams;

struct RuntimeState {
    SRWLOCK          lock = SRWLOCK_INIT;
    ShaderAssets     shaders{};
    PerViewResources views[kMaxViews]{};
};

ru::NoDestruct<RuntimeState> g_mb{};
ru::seh::FaultSite           g_mbFault{"MotionBlur::MemoryAccess"};

std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_shuttingDown{false};
std::atomic<bool>     g_precompileStarted{false};
std::atomic<bool>     g_loggedFirstDraw{false};
std::atomic<uint32_t> g_activeCalls{0u};
SRWLOCK                   g_pmMbLock = SRWLOCK_INIT;
PhotoModeMotionBlurParams g_pmMbParams{};

// ---------------------------------------------------------------------------
// Shader Precompilation & Resource Lifecycle
// ---------------------------------------------------------------------------

constexpr D3D_SHADER_MACRO kMacrosTileM0R0[] = { {"RADIAL_BLUR", "0"}, {"MV_RES_MODE", "0"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTileM0R1[] = { {"RADIAL_BLUR", "1"}, {"MV_RES_MODE", "0"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTileM1R0[] = { {"RADIAL_BLUR", "0"}, {"MV_RES_MODE", "1"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTileM2R0[] = { {"RADIAL_BLUR", "0"}, {"MV_RES_MODE", "2"}, {nullptr, nullptr} };
constexpr const D3D_SHADER_MACRO* kTileMinMaxMacros[4] = {
    kMacrosTileM0R0, kMacrosTileM0R1, kMacrosTileM1R0, kMacrosTileM2R0
};
constexpr const char* kTileMinMaxNames[4] = {
    "MB_TileMinMax_R0_M0", "MB_TileMinMax_R1_M0", "MB_TileMinMax_R0_M1", "MB_TileMinMax_R0_M2"
};
constexpr D3D_SHADER_MACRO kMacrosTier0S0[] = { {"RADIAL_BLUR", "0"}, {"SRGB_MODE", "0"}, {"TRAILING_SHUTTER", "0"}, {nullptr, nullptr} };
constexpr D3D_SHADER_MACRO kMacrosTier0S1[] = { {"RADIAL_BLUR", "0"}, {"SRGB_MODE", "1"}, {"TRAILING_SHUTTER", "0"}, {nullptr, nullptr} };

constexpr const char* kPairCountStrs[4] = { "2u", "4u", "6u", "8u" };
constexpr const char* kTier1Names[4][2][2] = {
    { { "MB_Tier1_P2_R0_S0", "MB_Tier1_P2_R0_S1" }, { "MB_Tier1_P2_R1_S0", "MB_Tier1_P2_R1_S1" } },
    { { "MB_Tier1_P4_R0_S0", "MB_Tier1_P4_R0_S1" }, { "MB_Tier1_P4_R1_S0", "MB_Tier1_P4_R1_S1" } },
    { { "MB_Tier1_P6_R0_S0", "MB_Tier1_P6_R0_S1" }, { "MB_Tier1_P6_R1_S0", "MB_Tier1_P6_R1_S1" } },
    { { "MB_Tier1_P8_R0_S0", "MB_Tier1_P8_R0_S1" }, { "MB_Tier1_P8_R1_S0", "MB_Tier1_P8_R1_S1" } },
};
constexpr const char* kTier2Names[4][2][2][2] = {
    {
        { { "MB_Tier2_P2_R0_S0_T0", "MB_Tier2_P2_R0_S0_T1" }, { "MB_Tier2_P2_R0_S1_T0", "MB_Tier2_P2_R0_S1_T1" } },
        { { "MB_Tier2_P2_R1_S0_T0", "MB_Tier2_P2_R1_S0_T1" }, { "MB_Tier2_P2_R1_S1_T0", "MB_Tier2_P2_R1_S1_T1" } },
    },
    {
        { { "MB_Tier2_P4_R0_S0_T0", "MB_Tier2_P4_R0_S0_T1" }, { "MB_Tier2_P4_R0_S1_T0", "MB_Tier2_P4_R0_S1_T1" } },
        { { "MB_Tier2_P4_R1_S0_T0", "MB_Tier2_P4_R1_S0_T1" }, { "MB_Tier2_P4_R1_S1_T0", "MB_Tier2_P4_R1_S1_T1" } },
    },
    {
        { { "MB_Tier2_P6_R0_S0_T0", "MB_Tier2_P6_R0_S0_T1" }, { "MB_Tier2_P6_R0_S1_T0", "MB_Tier2_P6_R0_S1_T1" } },
        { { "MB_Tier2_P6_R1_S0_T0", "MB_Tier2_P6_R1_S0_T1" }, { "MB_Tier2_P6_R1_S1_T0", "MB_Tier2_P6_R1_S1_T1" } },
    },
    {
        { { "MB_Tier2_P8_R0_S0_T0", "MB_Tier2_P8_R0_S0_T1" }, { "MB_Tier2_P8_R0_S1_T0", "MB_Tier2_P8_R0_S1_T1" } },
        { { "MB_Tier2_P8_R1_S0_T0", "MB_Tier2_P8_R1_S0_T1" }, { "MB_Tier2_P8_R1_S1_T0", "MB_Tier2_P8_R1_S1_T1" } },
    },
};

void FillFilterMacros(size_t pairIdx, size_t radIdx, size_t srgbIdx, size_t trailIdx, D3D_SHADER_MACRO out[5]) noexcept {
    out[0] = { "RADIAL_BLUR",      radIdx   ? "1" : "0" };
    out[1] = { "PAIR_COUNT",       kPairCountStrs[pairIdx] };
    out[2] = { "SRGB_MODE",        srgbIdx  ? "1" : "0" };
    out[3] = { "TRAILING_SHUTTER", trailIdx ? "1" : "0" };
    out[4] = { nullptr, nullptr };
}

void StartAsyncShaderPrecompile() noexcept {
    bool expected = false;
    if (!g_precompileStarted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    auto pre = [](const char* src, size_t len, const char* name, const char* ep,
                  const char* tgt, const D3D_SHADER_MACRO* defs, bool high) noexcept {
        PrecompileHlslShaderWithPrefixAsync(
            "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
            src, len, name, ep, tgt, defs, kD3dCompileOptLevel3, high);
    };

    pre(kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u, kTileMinMaxNames[0], "CS_TileMinMax", "cs_5_0", kTileMinMaxMacros[0], true);
    pre(kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u, kTileMinMaxNames[2], "CS_TileMinMax", "cs_5_0", kTileMinMaxMacros[2], true);
    pre(kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u, kTileMinMaxNames[3], "CS_TileMinMax", "cs_5_0", kTileMinMaxMacros[3], true);
    pre(kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u, "MB_ScatterVS", "VS_VelocityScatter", "vs_5_0", nullptr, true);
    pre(kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u, "MB_ScatterPS", "PS_VelocityScatter", "ps_5_0", nullptr, true);
    pre(kHlslMotionBlurTileClassifyCs, sizeof(kHlslMotionBlurTileClassifyCs) - 1u, "MB_TileClassify", "CS_TileClassify", "cs_5_0", nullptr, true);
    pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVS", "VS_TileQuad", "vs_5_0", kMacrosTier0S0, true);
    pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVelVS", "VS_TileQuadVel", "vs_5_0", kMacrosTier0S0, true);
    pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_Tier0_Copy_S0", "PS_Tier0_Copy", "ps_5_0", kMacrosTier0S0, true);

    D3D_SHADER_MACRO defs[5]{};
    for (size_t p = 0u; p < 4u; ++p) {
        FillFilterMacros(p, 0u, 0u, 0u, defs);
        pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, kTier1Names[p][0][0], "PS_Tier1_Uniform", "ps_5_0", defs, true);
        pre(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, kTier2Names[p][0][0][0], "PS_Tier2_Boundary", "ps_5_0", defs, true);
    }
}

void ReleaseShaderAssetsLocked(ShaderAssets& s) noexcept {
    for (auto*& cs : s.csTileMinMax) SafeRelease(cs);
    SafeRelease(s.vsScatter);
    SafeRelease(s.psScatter);
    SafeRelease(s.csTileClassify);
    SafeRelease(s.vsTileQuad);
    SafeRelease(s.vsTileQuadVel);
    for (auto*& ps : s.psTier0Copy) SafeRelease(ps);
    for (size_t p = 0u; p < 4u; ++p) {
        for (size_t r = 0u; r < 2u; ++r) {
            for (size_t sr = 0u; sr < 2u; ++sr) {
                SafeRelease(s.psTier1[p][r][sr]);
                for (size_t tr = 0u; tr < 2u; ++tr) {
                    SafeRelease(s.psTier2[p][r][sr][tr]);
                }
            }
        }
    }
    SafeRelease(s.cbParams);
    SafeRelease(s.tileArgsInitBuf);
    SafeRelease(s.sampLinearClamp);
    SafeRelease(s.sampPointClamp);
    SafeRelease(s.rsCullNone);
    SafeRelease(s.dssDisabled);
    SafeRelease(s.dssScatterLess);
    SafeRelease(s.bsOpaque);
    SafeRelease(s.dev);
    s.compiled = false;
}

void ReleasePendingMotionBlurLocked(PerViewResources& v) noexcept {
    SafeRelease(v.pending.mvSrv);
    SafeRelease(v.pending.linearDepthSrv);
    v.pending.valid = false;
}

void ReleaseViewResourcesLocked(PerViewResources& v, bool clearFrozen = true, bool clearPending = true) noexcept {
    SafeRelease(v.tileMaxSrv);
    SafeRelease(v.tileMaxUav);
    SafeRelease(v.tileMaxTex);
    SafeRelease(v.tileBoundsSrv);
    SafeRelease(v.tileBoundsUav);
    SafeRelease(v.tileBoundsTex);
    SafeRelease(v.halfVelDepthSrv);
    SafeRelease(v.halfVelDepthUav);
    SafeRelease(v.halfVelDepthTex);
    SafeRelease(v.scatterMaxSrv);
    SafeRelease(v.scatterMaxRtv);
    SafeRelease(v.scatterMaxTex);
    SafeRelease(v.scatterDepthDsv);
    SafeRelease(v.scatterDepthTex);
    for (auto*& srv : v.tileListSrv) SafeRelease(srv);
    SafeRelease(v.tileListUav);
    SafeRelease(v.tileListBuf);
    SafeRelease(v.tileArgsUav);
    SafeRelease(v.tileArgsBuf);
    SafeRelease(v.dev);
    v.width  = 0u;
    v.height = 0u;
    v.tileW  = 0u;
    v.tileH  = 0u;
    if (clearFrozen) {
        v.hasFrozenParams = false;
    }
    if (clearPending) {
        ReleasePendingMotionBlurLocked(v);
    }
}

bool EnsureVariantShadersLocked(
    ID3D11Device* dev,
    ShaderAssets& s,
    size_t        tileCsIdx,
    size_t        radIdx,
    size_t        srgbIdx,
    size_t        trailIdx) noexcept {
    if (s.csTileMinMax[tileCsIdx] == nullptr) {
        if (!CompileAndCreateComputeShaderWithPrefix(
                dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                kHlslMotionBlurTileMinMaxCs, sizeof(kHlslMotionBlurTileMinMaxCs) - 1u,
                kTileMinMaxNames[tileCsIdx], "CS_TileMinMax", s.csTileMinMax[tileCsIdx], kTileMinMaxMacros[tileCsIdx])) {
            return false;
        }
    }
    if (s.psTier0Copy[srgbIdx] == nullptr) {
        if (!CompileAndCreatePixelShaderWithPrefix(
                dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u,
                srgbIdx ? "MB_Tier0_Copy_S1" : "MB_Tier0_Copy_S0", "PS_Tier0_Copy",
                s.psTier0Copy[srgbIdx], srgbIdx ? kMacrosTier0S1 : kMacrosTier0S0)) {
            return false;
        }
    }
    D3D_SHADER_MACRO defs[5]{};
    for (size_t p = 0u; p < 4u; ++p) {
        if (s.psTier1[p][radIdx][srgbIdx] == nullptr) {
            FillFilterMacros(p, radIdx, srgbIdx, 0u, defs);
            if (!CompileAndCreatePixelShaderWithPrefix(
                    dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                    kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u,
                    kTier1Names[p][radIdx][srgbIdx], "PS_Tier1_Uniform",
                    s.psTier1[p][radIdx][srgbIdx], defs)) {
                return false;
            }
        }
        if (s.psTier2[p][radIdx][srgbIdx][trailIdx] == nullptr) {
            FillFilterMacros(p, radIdx, srgbIdx, trailIdx, defs);
            if (!CompileAndCreatePixelShaderWithPrefix(
                    dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
                    kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u,
                    kTier2Names[p][radIdx][srgbIdx][trailIdx], "PS_Tier2_Boundary",
                    s.psTier2[p][radIdx][srgbIdx][trailIdx], defs)) {
                return false;
            }
        }
    }
    return true;
}

bool EnsureShadersReadyLocked(
    ID3D11Device* dev,
    ShaderAssets& s,
    size_t        tileCsIdx,
    size_t        radIdx,
    size_t        srgbIdx,
    size_t        trailIdx) noexcept {
    if (s.compiled && s.dev == dev) {
        return EnsureVariantShadersLocked(dev, s, tileCsIdx, radIdx, srgbIdx, trailIdx);
    }

    ReleaseShaderAssetsLocked(s);
    if (dev == nullptr) {
        return false;
    }

    auto cs = [&](const char* src, size_t len, const char* name, const char* ep,
                  const D3D_SHADER_MACRO* defs, ID3D11ComputeShader*& out) noexcept {
        return CompileAndCreateComputeShaderWithPrefix(
            dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
            src, len, name, ep, out, defs);
    };
    auto vs = [&](const char* src, size_t len, const char* name, const char* ep,
                  const D3D_SHADER_MACRO* defs, ID3D11VertexShader*& out) noexcept {
        return CompileAndCreateVertexShaderWithPrefix(
            dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
            src, len, name, ep, out, nullptr, defs);
    };

    bool ok = true;
    ok = ok && vs(kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u, "MB_ScatterVS", "VS_VelocityScatter", nullptr, s.vsScatter);
    ok = ok && CompileAndCreatePixelShaderWithPrefix(
        dev, "MotionBlur", kHlslMotionBlurCommon, sizeof(kHlslMotionBlurCommon) - 1u,
        kHlslMotionBlurScatter, sizeof(kHlslMotionBlurScatter) - 1u,
        "MB_ScatterPS", "PS_VelocityScatter", s.psScatter, nullptr);
    ok = ok && cs(kHlslMotionBlurTileClassifyCs, sizeof(kHlslMotionBlurTileClassifyCs) - 1u, "MB_TileClassify", "CS_TileClassify", nullptr, s.csTileClassify);
    ok = ok && vs(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVS", "VS_TileQuad", kMacrosTier0S0, s.vsTileQuad);
    ok = ok && vs(kHlslMotionBlurFilter, sizeof(kHlslMotionBlurFilter) - 1u, "MB_TileQuadVelVS", "VS_TileQuadVel", kMacrosTier0S0, s.vsTileQuadVel);
    ok = ok && EnsureVariantShadersLocked(dev, s, tileCsIdx, radIdx, srgbIdx, trailIdx);

    ok = ok && CreateDynamicConstantBuffer(dev, sizeof(MotionBlurCB), s.cbParams);
    if (ok) {
        uint32_t initArgs[kTileBucketCount * 4u]{};
        for (uint32_t b = 0u; b < kTileBucketCount; ++b) {
            initArgs[b * 4u + 0u] = 4u; // VertexCountPerInstance (TRIANGLESTRIP quad).
        }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(initArgs);
        bd.Usage     = D3D11_USAGE_IMMUTABLE;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initData{ initArgs, 0u, 0u };
        ok = SUCCEEDED(dev->CreateBuffer(&bd, &initData, &s.tileArgsInitBuf));
    }

    ok = ok && CreateClampSampler(dev, true, s.sampLinearClamp);
    ok = ok && CreateClampSampler(dev, false, s.sampPointClamp);
    ok = ok && CreateCullNoneRasterizerState(dev, true, s.rsCullNone);
    ok = ok && CreateDepthStencilState(dev, false, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS, s.dssDisabled);
    ok = ok && CreateDepthStencilState(dev, true, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS, s.dssScatterLess);
    ok = ok && CreateOpaqueBlendState(dev, s.bsOpaque, 1u);

    if (!ok) {
        ReleaseShaderAssetsLocked(s);
        return false;
    }

    dev->AddRef();
    s.dev      = dev;
    s.compiled = true;
    return true;
}

bool EnsureTileTargetsLocked(
    PerViewResources& v,
    ID3D11Device*     dev,
    uint32_t          width,
    uint32_t          height) noexcept {
    const uint32_t tileW = (width + kTileSize - 1u) / kTileSize;
    const uint32_t tileH = (height + kTileSize - 1u) / kTileSize;

    if (v.dev == dev && v.width == width && v.height == height &&
        v.tileW == tileW && v.tileH == tileH &&
        v.tileMaxTex != nullptr && v.tileBoundsTex != nullptr &&
        v.halfVelDepthTex != nullptr &&
        v.scatterMaxTex != nullptr && v.scatterDepthTex != nullptr &&
        v.tileListBuf != nullptr && v.tileArgsBuf != nullptr) {
        return true;
    }

    // Preserve frozen shutter/scale scalars and active pending state across same-device resizes.
    const bool deviceChanged = (v.dev != dev);
    ReleaseViewResourcesLocked(v, deviceChanged, deviceChanged);
    dev->AddRef();
    v.dev    = dev;
    v.width  = width;
    v.height = height;
    v.tileW  = tileW;
    v.tileH  = tileH;

    bool ok = true;
    ok = ok && CreateTex2dUavSrv(dev, tileW, tileH, DXGI_FORMAT_R16G16_FLOAT, v.tileMaxTex, v.tileMaxUav, v.tileMaxSrv);
    ok = ok && CreateTex2dUavSrv(dev, tileW, tileH, DXGI_FORMAT_R16G16B16A16_FLOAT, v.tileBoundsTex, v.tileBoundsUav, v.tileBoundsSrv);
    ok = ok && CreateTex2dUavSrv(dev, (width + 1u) / 2u, (height + 1u) / 2u, DXGI_FORMAT_R16G16B16A16_FLOAT, v.halfVelDepthTex, v.halfVelDepthUav, v.halfVelDepthSrv);
    ok = ok && CreateTex2dRtSrv(dev, tileW, tileH, DXGI_FORMAT_R16G16_FLOAT, v.scatterMaxTex, v.scatterMaxRtv, v.scatterMaxSrv);

    if (ok) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = tileW;
        td.Height           = tileH;
        td.MipLevels        = 1u;
        td.ArraySize        = 1u;
        td.Format           = DXGI_FORMAT_D16_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_DEPTH_STENCIL;
        ok = SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &v.scatterDepthTex)) &&
             SUCCEEDED(dev->CreateDepthStencilView(v.scatterDepthTex, nullptr, &v.scatterDepthDsv));
    }

    if (ok) {
        const uint32_t maxTiles = tileW * tileH;
        const uint32_t totalElems = kTileBucketCount * maxTiles;

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = totalElems * sizeof(uint32_t);
        bd.Usage     = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        ok = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &v.tileListBuf));

        if (ok) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format              = DXGI_FORMAT_R32_UINT;
            ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0u;
            ud.Buffer.NumElements  = totalElems;
            ok = SUCCEEDED(dev->CreateUnorderedAccessView(v.tileListBuf, &ud, &v.tileListUav));
        }

        for (uint32_t b = 0u; b < kTileBucketCount && ok; ++b) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format              = DXGI_FORMAT_R32_UINT;
            sd.ViewDimension       = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement = b * maxTiles;
            sd.Buffer.NumElements  = maxTiles;
            ok = SUCCEEDED(dev->CreateShaderResourceView(v.tileListBuf, &sd, &v.tileListSrv[b]));
        }
    }

    if (ok) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = kTileBucketCount * 16u;
        bd.Usage     = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        ok = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &v.tileArgsBuf));

        if (ok) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format              = DXGI_FORMAT_R32_UINT;
            ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0u;
            ud.Buffer.NumElements  = kTileBucketCount * 4u;
            ok = SUCCEEDED(dev->CreateUnorderedAccessView(v.tileArgsBuf, &ud, &v.tileArgsUav));
        }
    }

    if (!ok) {
        ReleaseViewResourcesLocked(v, deviceChanged, deviceChanged);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// D3D11 State Guard & SEH Frame Input Reader
// ---------------------------------------------------------------------------

using SavedMotionBlurState = SavedCombinedD3dState<2u, 5u, 2u, 1u, 2u, 3u, 1u, 1u, 1u, 2u>;

struct MotionBlurFrameInputs {
    uint8_t  wrsEnable       = 0u;
    uint8_t  vemEnable       = 0u;
    uint8_t  vemCentered     = 1u;
    uint8_t  vemRadialEnable = 0u;
    uint8_t  isCameraCut     = 0u;
    uint32_t viewIdx         = 0u;
    float    wrsScale        = 0.1f;
    float    wrsMax          = 0.03f;
    float    wrsMaxFrameTime = 0.1f;
    float    gameDt          = 0.0f;
    float    realDt          = 0.0f;
    float    vemScale        = 1.0f;
    float    vemMax          = 0.0f;
    float    radialCenter[2] = { 0.5f, 0.5f };
    float    radialOffset    = 0.3f;
    float    radialScale     = 0.1f;
};

bool ReadMotionBlurInputsSeh(
    uintptr_t              wrAddr,
    uintptr_t              viewAddr,
    uintptr_t              renderCtxAddr,
    MotionBlurFrameInputs& out) noexcept {
    __try {
        if (!ru::seh::IsPlausibleUserPtr(wrAddr) ||
            !ru::seh::IsPlausibleUserPtr(viewAddr) ||
            !ru::seh::IsPlausibleUserPtr(renderCtxAddr)) {
            return false;
        }
        const uintptr_t wrsAddr = *reinterpret_cast<const uintptr_t*>(wrAddr + kOffWorldRendererSettings);
        if (!ru::seh::IsPlausibleUserPtr(wrsAddr)) {
            return false;
        }

        out.wrsEnable       = *reinterpret_cast<const uint8_t*>(wrsAddr + kOffWrsMotionBlurEnable);
        out.wrsScale        = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurScale);
        out.wrsMax          = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurMax);
        out.wrsMaxFrameTime = *reinterpret_cast<const float*>(wrsAddr + kOffWrsMotionBlurMaxFrameTime);

        if (out.wrsEnable == 0u) {
            return true;
        }

        out.gameDt          = *reinterpret_cast<const float*>(wrAddr + kOffWorldRendererGameDeltaTime);
        out.realDt          = *reinterpret_cast<const float*>(wrAddr + kOffWorldRendererRealDeltaTime);

        const uint32_t rawIdx = *reinterpret_cast<const uint32_t*>(viewAddr + kOffViewIndex);
        if (rawIdx >= kMaxViews) {
            return false;
        }
        out.viewIdx         = rawIdx;
        out.isCameraCut     = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewIsCameraCut);
        out.vemEnable       = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemMotionBlurEnable);
        out.vemCentered     = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemMotionBlurCentered);
        out.vemRadialEnable = *reinterpret_cast<const uint8_t*>(viewAddr + kOffViewVemRadialBlurEnable);
        out.vemScale        = *reinterpret_cast<const float*>(viewAddr + kOffViewVemMotionBlurScale);
        out.vemMax          = *reinterpret_cast<const float*>(viewAddr + kOffViewVemMotionBlurMax);
        out.radialCenter[0] = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurCenter);
        out.radialCenter[1] = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurCenter + 4u);
        out.radialOffset    = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurOffset);
        out.radialScale     = *reinterpret_cast<const float*>(viewAddr + kOffViewVemRadialBlurScale);
        return true;
    } __except (ru::seh::RecordFaultFilter(g_mbFault, GetExceptionCode())) {
        return false;
    }
}

template <typename T>
T* RetainCom(T* ptr) noexcept {
    if (ptr != nullptr) {
        ptr->AddRef();
    }
    return ptr;
}

struct MotionBlurDispatchSnapshot {
    ID3D11ComputeShader*       csTileMinMax    = nullptr;
    ID3D11VertexShader*        vsScatter       = nullptr;
    ID3D11PixelShader*         psScatter       = nullptr;
    ID3D11ComputeShader*       csTileClassify  = nullptr;
    ID3D11VertexShader*        vsTileQuad      = nullptr;
    ID3D11VertexShader*        vsTileQuadVel   = nullptr;
    ID3D11PixelShader*         psTier0Copy     = nullptr;
    ID3D11PixelShader*         psTier1[4]{};
    ID3D11PixelShader*         psTier2[4]{};
    ID3D11Buffer*              cbParams        = nullptr;
    ID3D11Buffer*              tileArgsInitBuf = nullptr;
    ID3D11SamplerState*        sampLinearClamp = nullptr;
    ID3D11SamplerState*        sampPointClamp  = nullptr;
    ID3D11RasterizerState*     rsCullNone      = nullptr;
    ID3D11DepthStencilState*   dssDisabled     = nullptr;
    ID3D11DepthStencilState*   dssScatterLess  = nullptr;
    ID3D11BlendState*          bsOpaque        = nullptr;

    ID3D11UnorderedAccessView* tileMaxUav      = nullptr;
    ID3D11ShaderResourceView*  tileMaxSrv      = nullptr;
    ID3D11UnorderedAccessView* tileBoundsUav   = nullptr;
    ID3D11ShaderResourceView*  tileBoundsSrv   = nullptr;
    ID3D11UnorderedAccessView* halfVelDepthUav = nullptr;
    ID3D11ShaderResourceView*  halfVelDepthSrv = nullptr;
    ID3D11RenderTargetView*    scatterMaxRtv   = nullptr;
    ID3D11ShaderResourceView*  scatterMaxSrv   = nullptr;
    ID3D11DepthStencilView*    scatterDepthDsv = nullptr;
    ID3D11UnorderedAccessView* tileListUav     = nullptr;
    ID3D11ShaderResourceView*  tileListSrv[kTileBucketCount]{};
    ID3D11Buffer*              tileArgsBuf     = nullptr;
    ID3D11UnorderedAccessView* tileArgsUav     = nullptr;

    ID3D11ShaderResourceView*  mvSrv           = nullptr;
    ID3D11ShaderResourceView*  linearDepthSrv  = nullptr;

    uint32_t                   tileW           = 0u;
    uint32_t                   tileH           = 0u;

    void Release() noexcept {
        SafeRelease(linearDepthSrv);
        SafeRelease(mvSrv);
        SafeRelease(tileArgsUav);
        SafeRelease(tileArgsBuf);
        for (auto*& srv : tileListSrv) SafeRelease(srv);
        SafeRelease(tileListUav);
        SafeRelease(scatterDepthDsv);
        SafeRelease(scatterMaxSrv);
        SafeRelease(scatterMaxRtv);
        SafeRelease(halfVelDepthSrv);
        SafeRelease(halfVelDepthUav);
        SafeRelease(tileBoundsSrv);
        SafeRelease(tileBoundsUav);
        SafeRelease(tileMaxSrv);
        SafeRelease(tileMaxUav);
        SafeRelease(bsOpaque);
        SafeRelease(dssScatterLess);
        SafeRelease(dssDisabled);
        SafeRelease(rsCullNone);
        SafeRelease(sampPointClamp);
        SafeRelease(sampLinearClamp);
        SafeRelease(tileArgsInitBuf);
        SafeRelease(cbParams);
        for (auto*& ps : psTier2) SafeRelease(ps);
        for (auto*& ps : psTier1) SafeRelease(ps);
        SafeRelease(psTier0Copy);
        SafeRelease(vsTileQuadVel);
        SafeRelease(vsTileQuad);
        SafeRelease(csTileClassify);
        SafeRelease(psScatter);
        SafeRelease(vsScatter);
        SafeRelease(csTileMinMax);
        tileW = 0u;
        tileH = 0u;
    }
};
static_assert(std::is_trivially_destructible_v<MotionBlurDispatchSnapshot>);

bool AcquireMotionBlurSnapshot(
    ID3D11Device*                        dev,
    uint32_t                             viewIndex,
    uint32_t                             colorWidth,
    uint32_t                             colorHeight,
    bool                                 decodeSrgbInput,
    bool                                 encodeSrgbOutput,
    MotionBlurDispatchSnapshot&          outSnap,
    PerViewResources::PendingMotionBlur& outPending) noexcept {
    outSnap    = MotionBlurDispatchSnapshot{};
    outPending = PerViewResources::PendingMotionBlur{};

    AcquireSRWLockExclusive(&g_mb->lock);
    PerViewResources& v = g_mb->views[viewIndex];
    ShaderAssets&     s = g_mb->shaders;

    if (g_shuttingDown.load(std::memory_order_acquire)) {
        ReleasePendingMotionBlurLocked(v);
        ReleaseSRWLockExclusive(&g_mb->lock);
        return false;
    }

    PerViewResources::PendingMotionBlur p = v.pending;
    v.pending = PerViewResources::PendingMotionBlur{};

    if (!p.valid || p.mvSrv == nullptr || p.linearDepthSrv == nullptr) {
        SafeRelease(p.mvSrv);
        SafeRelease(p.linearDepthSrv);
        ReleaseSRWLockExclusive(&g_mb->lock);
        return false;
    }

    const size_t radIdx   = p.useRadial ? 1u : 0u;
    const size_t srgbIdx  = (decodeSrgbInput || encodeSrgbOutput) ? 1u : 0u;
    const size_t trailIdx = (p.centerBias > 0.25f) ? 1u : 0u;

    size_t tileCsIdx = radIdx;
    if (!p.useRadial) {
        D3D11_TEXTURE2D_DESC mvDesc{};
        D3D11_TEXTURE2D_DESC dpDesc{};
        ID3D11Resource* mvRes = nullptr;
        ID3D11Resource* dpRes = nullptr;
        p.mvSrv->GetResource(&mvRes);
        p.linearDepthSrv->GetResource(&dpRes);
        if (mvRes != nullptr && dpRes != nullptr &&
            QueryTexture2DDesc(mvRes, mvDesc) && QueryTexture2DDesc(dpRes, dpDesc) &&
            mvDesc.Width == dpDesc.Width && mvDesc.Height == dpDesc.Height) {
            if (mvDesc.Width == colorWidth && mvDesc.Height == colorHeight) {
                tileCsIdx = 2u;
            } else if (mvDesc.Width * 2u == colorWidth && mvDesc.Height * 2u == colorHeight) {
                tileCsIdx = 3u;
            }
        }
        SafeRelease(dpRes);
        SafeRelease(mvRes);
    }

    const bool ready =
        EnsureShadersReadyLocked(dev, s, tileCsIdx, radIdx, srgbIdx, trailIdx) &&
        EnsureTileTargetsLocked(v, dev, colorWidth, colorHeight);

    if (!ready) {
        SafeRelease(p.mvSrv);
        SafeRelease(p.linearDepthSrv);
        ReleaseSRWLockExclusive(&g_mb->lock);
        return false;
    }

    outSnap.csTileMinMax    = RetainCom(s.csTileMinMax[tileCsIdx]);
    outSnap.vsScatter       = RetainCom(s.vsScatter);
    outSnap.psScatter       = RetainCom(s.psScatter);
    outSnap.csTileClassify  = RetainCom(s.csTileClassify);
    outSnap.vsTileQuad      = RetainCom(s.vsTileQuad);
    outSnap.vsTileQuadVel   = RetainCom(s.vsTileQuadVel);
    outSnap.psTier0Copy     = RetainCom(s.psTier0Copy[srgbIdx]);
    for (uint32_t pair = 0u; pair < 4u; ++pair) {
        outSnap.psTier1[pair] = RetainCom(s.psTier1[pair][radIdx][srgbIdx]);
        outSnap.psTier2[pair] = RetainCom(s.psTier2[pair][radIdx][srgbIdx][trailIdx]);
    }
    outSnap.cbParams        = RetainCom(s.cbParams);
    outSnap.tileArgsInitBuf = RetainCom(s.tileArgsInitBuf);
    outSnap.sampLinearClamp = RetainCom(s.sampLinearClamp);
    outSnap.sampPointClamp  = RetainCom(s.sampPointClamp);
    outSnap.rsCullNone      = RetainCom(s.rsCullNone);
    outSnap.dssDisabled     = RetainCom(s.dssDisabled);
    outSnap.dssScatterLess  = RetainCom(s.dssScatterLess);
    outSnap.bsOpaque        = RetainCom(s.bsOpaque);

    outSnap.tileMaxUav      = RetainCom(v.tileMaxUav);
    outSnap.tileMaxSrv      = RetainCom(v.tileMaxSrv);
    outSnap.tileBoundsUav   = RetainCom(v.tileBoundsUav);
    outSnap.tileBoundsSrv   = RetainCom(v.tileBoundsSrv);
    outSnap.halfVelDepthUav = RetainCom(v.halfVelDepthUav);
    outSnap.halfVelDepthSrv = RetainCom(v.halfVelDepthSrv);
    outSnap.scatterMaxRtv   = RetainCom(v.scatterMaxRtv);
    outSnap.scatterMaxSrv   = RetainCom(v.scatterMaxSrv);
    outSnap.scatterDepthDsv = RetainCom(v.scatterDepthDsv);
    outSnap.tileListUav     = RetainCom(v.tileListUav);
    for (uint32_t b = 0u; b < kTileBucketCount; ++b) {
        outSnap.tileListSrv[b] = RetainCom(v.tileListSrv[b]);
    }
    outSnap.tileArgsBuf     = RetainCom(v.tileArgsBuf);
    outSnap.tileArgsUav     = RetainCom(v.tileArgsUav);
    outSnap.tileW           = v.tileW;
    outSnap.tileH           = v.tileH;

    // Transfer ownership of the AddRef'd pending SRVs into the snapshot.
    outSnap.mvSrv           = p.mvSrv;
    outSnap.linearDepthSrv  = p.linearDepthSrv;
    p.mvSrv                 = nullptr;
    p.linearDepthSrv        = nullptr;
    outPending              = p;

    ReleaseSRWLockExclusive(&g_mb->lock);
    return true;
}

void ReleaseMotionBlurResources() noexcept {
    AcquireSRWLockExclusive(&g_mb->lock);
    for (uint32_t i = 0u; i < kMaxViews; ++i) {
        ReleaseViewResourcesLocked(g_mb->views[i]);
    }
    ReleaseShaderAssetsLocked(g_mb->shaders);
    ReleaseSRWLockExclusive(&g_mb->lock);
}

void OnCleanExitMotionBlur() noexcept {
    if (g_shuttingDown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!ru::hooks::DrainActiveCalls(g_activeCalls, 200)) {
        log::Warn("MotionBlur: active calls did not drain within 200 ms; skipping resource release.");
        return;
    }
    ReleaseMotionBlurResources();
}

} // namespace

// ---------------------------------------------------------------------------
// Public Interface
// ---------------------------------------------------------------------------

void InstallMotionBlur() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    StartAsyncShaderPrecompile();
    ru::events::RegisterOnCleanExit(&OnCleanExitMotionBlur);
    log::Debug("MotionBlur: installed post-AA tile motion blur hooks.");
}

void SetPhotoModeMotionBlurParams(const PhotoModeMotionBlurParams& params) noexcept {
    AcquireSRWLockExclusive(&g_pmMbLock);
    g_pmMbParams = params;
    ReleaseSRWLockExclusive(&g_pmMbLock);
}

MotionBlurTileSnapshot GetMotionBlurTileSnapshot(uint32_t viewIndex) noexcept {
    MotionBlurTileSnapshot out{};
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) || viewIndex >= kMaxViews) {
        return out;
    }
    AcquireSRWLockShared(&g_mb->lock);
    const PerViewResources& v = g_mb->views[viewIndex];
    bool hasAll = (v.tileArgsBuf != nullptr && v.tileW > 0u && v.tileH > 0u && v.width > 0u && v.height > 0u);
    for (uint32_t b = 0u; b < kTileBucketCount && hasAll; ++b) {
        hasAll = (v.tileListSrv[b] != nullptr);
    }
    if (hasAll) {
        for (uint32_t b = 0u; b < kTileBucketCount; ++b) {
            v.tileListSrv[b]->AddRef();
            out.tileListSrv[b] = v.tileListSrv[b];
        }
        v.tileArgsBuf->AddRef();
        out.tileArgsBuf = v.tileArgsBuf;
        out.width       = v.width;
        out.height      = v.height;
        out.tileW       = v.tileW;
        out.tileH       = v.tileH;
        out.valid       = true;
    }
    ReleaseSRWLockShared(&g_mb->lock);
    return out;
}

void ResetDeferredMotionBlur(uint32_t viewIndex) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (viewIndex >= kMaxViews) {
        return;
    }
    AcquireSRWLockExclusive(&g_mb->lock);
    ReleasePendingMotionBlurLocked(g_mb->views[viewIndex]);
    ReleaseSRWLockExclusive(&g_mb->lock);
}

void CaptureMotionBlurForView(
    void* worldRenderer,
    void* view,
    void* renderCtx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        worldRenderer == nullptr || view == nullptr || renderCtx == nullptr) {
        return;
    }

    MotionBlurFrameInputs in{};
    if (!ReadMotionBlurInputsSeh(
            reinterpret_cast<uintptr_t>(worldRenderer),
            reinterpret_cast<uintptr_t>(view),
            reinterpret_cast<uintptr_t>(renderCtx),
            in)) {
        return;
    }

    if (in.wrsEnable == 0u) {
        if (g_mb->shaders.compiled) {
            ReleaseMotionBlurResources();
        } else {
            ResetDeferredMotionBlur(0u);
        }
        return;
    }

    if (in.viewIdx != 0u) {
        return;
    }

    ResetDeferredMotionBlur(0u);

    // Use render-thread gameDeltaTime so pause transitions stay synchronized with MotionVectors.
    const bool simPaused = !std::isfinite(in.gameDt) || in.gameDt <= 1e-6f;

    PhotoModeMotionBlurParams pmMb{};
    AcquireSRWLockShared(&g_pmMbLock);
    pmMb = g_pmMbParams;
    ReleaseSRWLockShared(&g_pmMbLock);
    if (pmMb.active && (!std::isfinite(pmMb.blurScale) || pmMb.blurScale <= 1e-5f)) {
        return;
    }

    const ScopedMotionVectorViewResources mvGuard{ GetMotionVectorViewResources(in.viewIdx) };
    const MotionVectorViewResources& mvRes = mvGuard.res;
    ID3D11ShaderResourceView* activeMvSrv = nullptr;
    MotionBlurFrameParams eff{};

    if (!simPaused) {
        if (in.vemEnable == 0u || in.isCameraCut != 0u ||
            !std::isfinite(in.wrsMaxFrameTime) || in.gameDt > in.wrsMaxFrameTime ||
            !std::isfinite(in.realDt) || in.realDt <= 1e-5f) {
            if (in.vemEnable == 0u || in.isCameraCut != 0u) {
                AcquireSRWLockExclusive(&g_mb->lock);
                g_mb->views[in.viewIdx].hasFrozenParams = false;
                ReleaseSRWLockExclusive(&g_mb->lock);
            }
            return;
        }
        if (!mvRes.valid || mvRes.mvSrv == nullptr || mvRes.linearDepthSrv == nullptr ||
            mvRes.width < 4u || mvRes.height < 4u) {
            return;
        }

        activeMvSrv          = mvRes.mvSrv;
        eff.realDt           = in.realDt;
        eff.wrsScale         = std::isfinite(in.wrsScale) ? std::max(0.0f, in.wrsScale) : 0.1f;
        eff.vemScale         = std::isfinite(in.vemScale) ? std::max(0.0f, in.vemScale) : 1.0f;
        const float wrsMaxUv = (std::isfinite(in.wrsMax) && in.wrsMax > 0.0f) ? in.wrsMax : 0.03f;
        eff.maxBlurUv        = (std::isfinite(in.vemMax) && in.vemMax > 0.0f) ? in.vemMax : wrsMaxUv;
        eff.vemCentered      = in.vemCentered;
        eff.useRadial        = ((in.vemRadialEnable != 0u) &&
                                std::isfinite(in.radialScale) && std::fabs(in.radialScale) > 1e-5f) ? 1u : 0u;
        eff.radialCenter[0]  = std::isfinite(in.radialCenter[0]) ? in.radialCenter[0] : 0.5f;
        eff.radialCenter[1]  = std::isfinite(in.radialCenter[1]) ? in.radialCenter[1] : 0.5f;
        eff.radialOffset     = std::isfinite(in.radialOffset) ? in.radialOffset : 0.3f;
        eff.radialScale      = in.radialScale;

        AcquireSRWLockExclusive(&g_mb->lock);
        PerViewResources& fv = g_mb->views[in.viewIdx];
        fv.hasFrozenParams = true;
        fv.frozenParams    = eff;
        ReleaseSRWLockExclusive(&g_mb->lock);
    } else {
        if (in.vemEnable == 0u || !mvRes.valid || !mvRes.pausedMbActive ||
            mvRes.motionBlurMvSrv == nullptr || mvRes.linearDepthSrv == nullptr ||
            mvRes.width < 4u || mvRes.height < 4u) {
            return;
        }
        AcquireSRWLockShared(&g_mb->lock);
        const PerViewResources& fv = g_mb->views[in.viewIdx];
        const bool haveFrozen = fv.hasFrozenParams;
        if (haveFrozen) {
            eff = fv.frozenParams;
        }
        ReleaseSRWLockShared(&g_mb->lock);
        if (!haveFrozen || !std::isfinite(eff.realDt) || eff.realDt <= 1e-5f) {
            return;
        }
        if (mvRes.pausedMbCameraMoved) {
            eff.useRadial = 0u;
        }
        activeMvSrv = mvRes.motionBlurMvSrv;
    }

    if (pmMb.active && simPaused) {
        eff.useRadial = 0u;
    }
    const bool useRadial = (eff.useRadial != 0u);

    const float shutterRatio = std::clamp(kReferenceShutterTime / eff.realDt, 0.25f, 16.0f);
    float velScaleUv = 2.0f * eff.wrsScale * eff.vemScale * shutterRatio;
    float maxBlurUv  = eff.maxBlurUv;
    if (pmMb.active) {
        velScaleUv *= std::clamp(pmMb.blurScale, 0.0f, 8.0f);
        maxBlurUv  *= std::clamp(pmMb.maxBlurScale, 1.0f, 4.0f);
    }

    if (velScaleUv <= 1e-5f && !useRadial) {
        return;
    }

    AcquireSRWLockExclusive(&g_mb->lock);
    PerViewResources& pv = g_mb->views[in.viewIdx];
    ReleasePendingMotionBlurLocked(pv);
    pv.pending.valid           = true;
    pv.pending.useRadial       = useRadial;
    pv.pending.velScaleUv      = velScaleUv;
    pv.pending.maxBlurUv       = maxBlurUv;
    pv.pending.centerBias      = (eff.vemCentered != 0u) ? 0.0f : 0.5f;
    pv.pending.radialCenter[0] = eff.radialCenter[0];
    pv.pending.radialCenter[1] = eff.radialCenter[1];
    pv.pending.radialOffset    = eff.radialOffset;
    pv.pending.radialScale     = eff.radialScale;
    pv.pending.mvSrv           = activeMvSrv;
    pv.pending.linearDepthSrv  = mvRes.linearDepthSrv;
    pv.pending.mvSrv->AddRef();
    pv.pending.linearDepthSrv->AddRef();
    ReleaseSRWLockExclusive(&g_mb->lock);
}

bool HasPendingDeferredMotionBlur(uint32_t viewIndex) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire) || viewIndex >= kMaxViews) {
        return false;
    }
    AcquireSRWLockShared(&g_mb->lock);
    const PerViewResources& pv = g_mb->views[viewIndex];
    const bool ready = pv.pending.valid && pv.pending.mvSrv != nullptr && pv.pending.linearDepthSrv != nullptr;
    ReleaseSRWLockShared(&g_mb->lock);
    return ready;
}

bool ExecuteDeferredMotionBlur(
    ID3D11DeviceContext*      d3dCtx,
    uint32_t                  viewIndex,
    ID3D11ShaderResourceView* srcColorSrv,
    ID3D11RenderTargetView*   dstColorRtv,
    uint32_t                  colorWidth,
    uint32_t                  colorHeight,
    bool                      decodeSrgbInput,
    bool                      encodeSrgbOutput) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    if (viewIndex >= kMaxViews ||
        d3dCtx == nullptr || srcColorSrv == nullptr || dstColorRtv == nullptr ||
        colorWidth < 16u || colorHeight < 16u) {
        ResetDeferredMotionBlur(viewIndex);
        return false;
    }

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (dev == nullptr) {
        ResetDeferredMotionBlur(viewIndex);
        return false;
    }

    MotionBlurDispatchSnapshot snap{};
    struct SnapshotGuard {
        MotionBlurDispatchSnapshot& s;
        ~SnapshotGuard() noexcept { s.Release(); }
    } snapGuard{snap};
    PerViewResources::PendingMotionBlur p{};

    const bool ready = AcquireMotionBlurSnapshot(
        dev, viewIndex, colorWidth, colorHeight, decodeSrgbInput, encodeSrgbOutput, snap, p);
    SafeRelease(dev);
    if (!ready) {
        return false;
    }

    const float frameWf   = static_cast<float>(colorWidth);
    const float frameHf   = static_cast<float>(colorHeight);
    const float maxBlurPx = std::clamp(p.maxBlurUv * frameWf, 4.0f, 384.0f);

    MotionBlurCB cb{};
    cb.frameDims[0]  = colorWidth;
    cb.frameDims[1]  = colorHeight;
    cb.tileDims[0]   = snap.tileW;
    cb.tileDims[1]   = snap.tileH;
    cb.rcpFrame[0]   = 1.0f / frameWf;
    cb.rcpFrame[1]   = 1.0f / frameHf;
    cb.velScalePx[0] = p.velScaleUv * frameWf;
    cb.velScalePx[1] = p.velScaleUv * frameHf;
    cb.maxBlurPx     = maxBlurPx;
    cb.centerBias    = p.centerBias;
    cb.ignTimeOffset = 0.0f;
    cb.maxTiles      = snap.tileW * snap.tileH;
    cb.pairThresh2Px = std::max(3.0f, kPairThresh2Frac * frameWf);
    cb.pairThresh4Px = std::max(6.0f, kPairThresh4Frac * frameWf);
    cb.pairThresh6Px = std::max(14.0f, kPairThresh6Frac * frameWf);
    cb.colorFlags    = (decodeSrgbInput ? 1u : 0u) | (encodeSrgbOutput ? 2u : 0u);
    if (p.useRadial) {
        const float aspectHOverW = frameHf / frameWf;
        cb.radialParams[0]    = p.radialCenter[0];
        cb.radialParams[1]    = p.radialCenter[1];
        cb.radialParams[2]    = p.radialScale;
        cb.radialParams[3]    = aspectHOverW * p.radialScale;
        cb.radialOffsetScaled = -(p.radialOffset * p.radialScale);
    }

    ID3D11DeviceContext* ctx = d3dCtx;

    NotifyMvGpuPass(ctx, kMvPassKindMotionBlur, true);

    SavedMotionBlurState saved{};
    saved.Save(ctx);

    UpdateDynamicConstantBuffer(ctx, snap.cbParams, cb);

    ID3D11RenderTargetView*    nullRtvs[2]{};
    ID3D11ShaderResourceView*  nullSrvs[5]{};
    ID3D11UnorderedAccessView* nullUavs[3]{};
    ID3D11SamplerState*        nullCsSamp = nullptr;
    const float                blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    ctx->OMSetRenderTargets(2u, nullRtvs, nullptr);
    ctx->GSSetShader(nullptr, nullptr, 0u);
    ctx->HSSetShader(nullptr, nullptr, 0u);
    ctx->DSSetShader(nullptr, nullptr, 0u);

    // Pass 1: CS_TileMinMax (16x16 tiles via 8x8 single-wave threadgroups, also packs half-res vel+Z).
    ctx->CSSetShader(snap.csTileMinMax, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &snap.cbParams);
    ctx->CSSetSamplers(0u, 1u, &snap.sampPointClamp);
    ID3D11ShaderResourceView*  p1Srvs[2] = { snap.mvSrv, snap.linearDepthSrv };
    ctx->CSSetShaderResources(0u, 2u, p1Srvs);
    ID3D11UnorderedAccessView* p1Uavs[3] = { snap.tileMaxUav, snap.tileBoundsUav, snap.halfVelDepthUav };
    ctx->CSSetUnorderedAccessViews(0u, 3u, p1Uavs, nullptr);
    ctx->Dispatch(snap.tileW, snap.tileH, 1u);
    ctx->CSSetUnorderedAccessViews(0u, 3u, nullUavs, nullptr);
    ctx->CSSetShaderResources(0u, 2u, nullSrvs);
    ctx->CSSetSamplers(0u, 1u, &nullCsSamp);

    // Pass 2: Hardware VS/PS_VelocityScatter into tile-resolution RG16F + D16.
    const float clearVel[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ctx->ClearRenderTargetView(snap.scatterMaxRtv, clearVel);
    ctx->ClearDepthStencilView(snap.scatterDepthDsv, D3D11_CLEAR_DEPTH, 1.0f, 0u);

    const D3D11_VIEWPORT tileVp = MakeViewport(snap.tileW, snap.tileH);

    ctx->OMSetRenderTargets(1u, &snap.scatterMaxRtv, snap.scatterDepthDsv);
    ctx->RSSetViewports(1u, &tileVp);
    ctx->RSSetState(snap.rsCullNone);
    ctx->OMSetDepthStencilState(snap.dssScatterLess, 0u);
    ctx->OMSetBlendState(snap.bsOpaque, blendFactor, 0xFFFFFFFFu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(snap.vsScatter, nullptr, 0u);
    ctx->PSSetShader(snap.psScatter, nullptr, 0u);
    ctx->VSSetConstantBuffers(0u, 1u, &snap.cbParams);
    ctx->VSSetShaderResources(0u, 1u, &snap.tileMaxSrv);
    ctx->DrawInstanced(4u, snap.tileW * snap.tileH, 0u, 0u);

    ctx->VSSetShaderResources(0u, 2u, nullSrvs);
    ctx->OMSetRenderTargets(1u, nullRtvs, nullptr);

    // Pass 2.5: CS_TileClassify (discontinuity DDA walk + group-compacted 9-bucket indirect tile lists).
    ctx->CopyResource(snap.tileArgsBuf, snap.tileArgsInitBuf);
    ID3D11ShaderResourceView*  p25Srvs[2] = { snap.scatterMaxSrv, snap.tileBoundsSrv };
    ID3D11UnorderedAccessView* p25Uavs[2] = { snap.tileListUav, snap.tileArgsUav };
    ctx->CSSetShader(snap.csTileClassify, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &snap.cbParams);
    ctx->CSSetShaderResources(0u, 2u, p25Srvs);
    ctx->CSSetUnorderedAccessViews(0u, 2u, p25Uavs, nullptr);
    ctx->Dispatch((snap.tileW + 7u) / 8u, (snap.tileH + 7u) / 8u, 1u);
    ctx->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
    ctx->CSSetShaderResources(0u, 2u, nullSrvs);
    ctx->CSSetShader(nullptr, nullptr, 0u);

    // Pass 3: 9-bucket DrawInstancedIndirect tile quads (srcColorSrv -> dstColorRtv, 1:1 coverage).
    const D3D11_VIEWPORT fullVp = MakeViewport(colorWidth, colorHeight);
    ID3D11SamplerState* p3Samps[2] = { snap.sampLinearClamp, snap.sampPointClamp };

    ctx->OMSetRenderTargets(1u, &dstColorRtv, nullptr);
    ctx->RSSetViewports(1u, &fullVp);
    ctx->RSSetState(snap.rsCullNone);
    ctx->OMSetDepthStencilState(snap.dssDisabled, 0u);
    ctx->OMSetBlendState(snap.bsOpaque, blendFactor, 0xFFFFFFFFu);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetConstantBuffers(0u, 1u, &snap.cbParams);
    ctx->PSSetConstantBuffers(0u, 1u, &snap.cbParams);
    ctx->PSSetSamplers(0u, 2u, p3Samps);

    // Bucket 0: Tier 0 static copy.
    ctx->VSSetShader(snap.vsTileQuad, nullptr, 0u);
    ctx->VSSetShaderResources(0u, 1u, &snap.tileListSrv[0]);
    ctx->PSSetShader(snap.psTier0Copy, nullptr, 0u);
    ctx->PSSetShaderResources(0u, 1u, &srcColorSrv);
    ctx->DrawInstancedIndirect(snap.tileArgsBuf, 0u);

    // Buckets 1..4: Tier 1 uniform unrolled 2/4/6/8-pair gather (color + MV only).
    ID3D11ShaderResourceView* t1Srvs[2] = { srcColorSrv, snap.mvSrv };
    ctx->PSSetShaderResources(0u, 2u, t1Srvs);
    for (uint32_t pair = 0u; pair < 4u; ++pair) {
        const uint32_t bucket = 1u + pair;
        ctx->VSSetShaderResources(0u, 1u, &snap.tileListSrv[bucket]);
        ctx->PSSetShader(snap.psTier1[pair], nullptr, 0u);
        ctx->DrawInstancedIndirect(snap.tileArgsBuf, bucket * 16u);
    }

    // Buckets 5..8: Tier 2 boundary 2/4/6/8-pair Soft-Z + Guertin dual-direction reconstruction.
    ID3D11ShaderResourceView* t2PsSrvs[5] = {
        srcColorSrv,
        snap.mvSrv,
        snap.linearDepthSrv,
        snap.scatterMaxSrv,
        snap.halfVelDepthSrv,
    };
    ctx->VSSetShader(snap.vsTileQuadVel, nullptr, 0u);
    ctx->VSSetShaderResources(1u, 1u, &snap.scatterMaxSrv);
    ctx->PSSetShaderResources(0u, 5u, t2PsSrvs);
    for (uint32_t pair = 0u; pair < 4u; ++pair) {
        const uint32_t bucket = 5u + pair;
        ctx->VSSetShaderResources(0u, 1u, &snap.tileListSrv[bucket]);
        ctx->PSSetShader(snap.psTier2[pair], nullptr, 0u);
        ctx->DrawInstancedIndirect(snap.tileArgsBuf, bucket * 16u);
    }

    ctx->VSSetShaderResources(0u, 2u, nullSrvs);
    ctx->PSSetShaderResources(0u, 5u, nullSrvs);
    ctx->OMSetRenderTargets(1u, nullRtvs, nullptr);

    saved.Restore(ctx);

    NotifyMvGpuPass(ctx, kMvPassKindMotionBlur, false);

    if (!g_loggedFirstDraw.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "MotionBlur: active (%ux%u, tiles=%ux%u, maxPx=%.1f).",
            colorWidth, colorHeight, snap.tileW, snap.tileH, maxBlurPx);
    }
    return true;
}

} // namespace ru::display
