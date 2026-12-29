// SPDX-License-Identifier: MIT
#include "display/FsrDx12Bridge.h"
#include "display/FsrDx12BridgeInternal.h"

#include "core/Config.h"
#include "core/RuntimeState.h"
#include "core/Time.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace ru::display::fsr_detail {

ru::NoDestruct<FsrBridgeState> g_bridge{};

} // namespace ru::display::fsr_detail

namespace ru::display {

using namespace fsr_detail;

namespace {

// ============================================================================
// FidelityFX Public C API ABI & Struct Layouts
// ============================================================================

constexpr uint64_t kMaxEnumVersions = 16u;

constexpr uint64_t kFfxApiCreateContextDescTypeBackendDx12 = 0x2ULL;
constexpr uint64_t kFfxApiQueryDescTypeGetVersions         = 4ULL;
constexpr uint64_t kFfxApiDescTypeOverrideVersion          = 5ULL;
constexpr uint64_t kFfxApiCreateContextDescTypeUpscale     = 0x10000ULL;
constexpr uint64_t kFfxApiDispatchDescTypeUpscale          = 0x10001ULL;
constexpr uint64_t kFfxApiQueryDescTypeGetJitterPhaseCount = 0x10004ULL;

constexpr uint32_t kFfxUpscaleEnableHighDynamicRange   = 1u << 0;
constexpr uint32_t kFfxUpscaleEnableAutoExposure       = 1u << 5;
constexpr uint32_t kFfxUpscaleEnableDebugChecking      = 1u << 7;
constexpr uint32_t kFfxUpscaleEnableDebugVisualization = 1u << 9;

constexpr uint32_t kFfxUpscaleFlagDrawDebugView = 1u << 0;

constexpr uint32_t kFfxResourceTypeTexture2D = 2u;

constexpr uint32_t kFfxSurfaceFormatR16G16B16A16Float = 4u;
constexpr uint32_t kFfxSurfaceFormatR11G11B10Float    = 16u;
constexpr uint32_t kFfxSurfaceFormatR16G16Float       = 18u;
constexpr uint32_t kFfxSurfaceFormatR32Float          = 28u;
constexpr uint32_t kFfxSurfaceFormatR8Unorm           = 25u;

constexpr uint32_t kFfxResourceStateUnorderedAccess = 1u << 1;
constexpr uint32_t kFfxResourceStateComputeRead     = 1u << 2;

struct FfxQueryDescGetVersions {
    FfxApiHeader header{};
    uint64_t     createDescType = 0ULL;
    void*        device         = nullptr;
    uint64_t*    outputCount    = nullptr;
    uint64_t*    versionIds     = nullptr;
    const char** versionNames   = nullptr;
};
static_assert(sizeof(FfxQueryDescGetVersions) == 0x38, "FfxQueryDescGetVersions size mismatch");

struct FfxOverrideVersion {
    FfxApiHeader header{};
    uint64_t     versionId = 0ULL;
};
static_assert(sizeof(FfxOverrideVersion) == 0x18, "FfxOverrideVersion size mismatch");

struct FfxDimensions2D {
    uint32_t width  = 0u;
    uint32_t height = 0u;
};

struct FfxFloatCoords2D {
    float x = 0.0f;
    float y = 0.0f;
};

struct FfxCreateBackendDx12Desc {
    FfxApiHeader  header{};
    ID3D12Device* device = nullptr;
};

struct FfxCreateContextDescUpscale {
    FfxApiHeader    header{};
    uint32_t        flags = 0u;
    FfxDimensions2D maxRenderSize{};
    FfxDimensions2D maxUpscaleSize{};
    void*           fpMessage = nullptr;
};

struct FfxQueryDescUpscaleGetJitterPhaseCount {
    FfxApiHeader header{};
    uint32_t     renderWidth   = 0u;
    uint32_t     displayWidth  = 0u;
    int32_t*     outPhaseCount = nullptr;
};
static_assert(offsetof(FfxQueryDescUpscaleGetJitterPhaseCount, renderWidth) == 0x10,
              "FfxQueryDescUpscaleGetJitterPhaseCount renderWidth offset mismatch");
static_assert(offsetof(FfxQueryDescUpscaleGetJitterPhaseCount, displayWidth) == 0x14,
              "FfxQueryDescUpscaleGetJitterPhaseCount displayWidth offset mismatch");
static_assert(offsetof(FfxQueryDescUpscaleGetJitterPhaseCount, outPhaseCount) == 0x18,
              "FfxQueryDescUpscaleGetJitterPhaseCount outPhaseCount offset mismatch");
static_assert(sizeof(FfxQueryDescUpscaleGetJitterPhaseCount) == 0x20,
              "FfxQueryDescUpscaleGetJitterPhaseCount size mismatch");

struct FfxApiResourceDescription {
    uint32_t type     = 0u;
    uint32_t format   = 0u;
    uint32_t width    = 0u;
    uint32_t height   = 0u;
    uint32_t depth    = 0u;
    uint32_t mipCount = 0u;
    uint32_t flags    = 0u;
    uint32_t usage    = 0u;
};

struct FfxApiResource {
    void*                     resource = nullptr;
    FfxApiResourceDescription description{};
    uint32_t                  state = 0u;
    uint32_t                  pad   = 0u;
};
static_assert(sizeof(FfxApiResource) == 0x30, "FfxApiResource size mismatch");

struct FfxDispatchDescUpscale {
    FfxApiHeader     header{};
    void*            commandList = nullptr;
    FfxApiResource   color{};
    FfxApiResource   depth{};
    FfxApiResource   motionVectors{};
    FfxApiResource   exposure{};
    FfxApiResource   reactive{};
    FfxApiResource   transparencyAndComposition{};
    FfxApiResource   output{};
    FfxFloatCoords2D jitterOffset{};
    FfxFloatCoords2D motionVectorScale{};
    FfxDimensions2D  renderSize{};
    FfxDimensions2D  upscaleSize{};
    bool             enableSharpening = false;
    uint8_t          pad0[3]{};
    float            sharpness = 0.0f;
    float            frameTimeDelta = 16.6667f;
    float            preExposure = 1.0f;
    bool             reset = false;
    uint8_t          pad1[3]{};
    float            cameraNear = 0.1f;
    float            cameraFar = 1000.0f;
    float            cameraFovAngleVertical = 1.04719755f;
    float            viewSpaceToMetersFactor = 1.0f;
    uint32_t         flags = 0u;
    uint32_t         pad2 = 0u;
};
static_assert(sizeof(FfxDispatchDescUpscale) == 0x1B8, "FfxDispatchDescUpscale size mismatch");

// ============================================================================
// Bridge State
// ============================================================================

FsrDx12CapabilityReport MakeInitialCapabilityReport(const char* reason) noexcept {
    FsrDx12CapabilityReport r{};
    std::snprintf(r.fsr3.displayName, sizeof(r.fsr3.displayName), "FSR 3.1");
    std::snprintf(r.fsr4.displayName, sizeof(r.fsr4.displayName), "FSR 4");
    if (reason != nullptr) {
        _snprintf_s(r.reason, sizeof(r.reason), _TRUNCATE, "%s", reason);
    }
    return r;
}

// Leaf lock protecting *g_cachedCap; lock order is strictly g_bridge->lock -> g_capLock.
SRWLOCK                                 g_capLock = SRWLOCK_INIT;
ru::NoDestruct<FsrDx12CapabilityReport> g_cachedCap{ MakeInitialCapabilityReport("Not probed") };
ru::NoDestruct<FsrDx12CapabilityReport> g_unprobedCap{ MakeInitialCapabilityReport("D3D11 device unavailable") };
std::atomic<bool>                       g_capProbed{false};
std::atomic<ID3D11Device*>              g_probedDevice{nullptr};

FsrDx12CapabilityReport ReadCachedCapabilitySnapshot() noexcept {
    AcquireSRWLockShared(&g_capLock);
    const FsrDx12CapabilityReport snap = *g_cachedCap;
    ReleaseSRWLockShared(&g_capLock);
    return snap;
}
SRWLOCK                                 g_asyncProbeLock = SRWLOCK_INIT;
CONDITION_VARIABLE                      g_asyncProbeCv   = CONDITION_VARIABLE_INIT;
HANDLE                                  g_asyncProbeThread = nullptr;
std::atomic<DWORD>                      g_asyncProbeThreadId{0u};
std::atomic<bool>                       g_asyncProbeInFlight{false};
SRWLOCK                                 g_lastDispatchLock = SRWLOCK_INIT;
LastFsrDispatchSnapshot                 g_lastDispatchCopy{};
std::atomic<bool>                       g_probeCompletionDirty{false};
std::atomic<bool>                       g_bridgeShuttingDown{false};
std::atomic<bool>                       g_fsr3Failed{false};
std::atomic<bool>                       g_fsr4Failed{false};
std::atomic<bool>                       g_bridgeFailed{false};
std::atomic<bool>                       g_fsrDebugViewActive{false};
std::atomic<uint32_t>                   g_ffxMsgCount{0u};

constexpr uint32_t kMaxFfxMessagesPerContext = 64u;

constexpr char kHlslFsrPrep[] = R"HLSL(
Texture2D<float4> g_srcHdr       : register(t0);
Texture2D<float>  g_depthTex     : register(t1);
#if !SHARED_MV
Texture2D<float2> g_mvTex        : register(t2);
#endif
#if !SHARED_REACTIVE
Texture2D<float>  g_reactiveTex  : register(t3);
#if FUSE_STAGE24
Texture2D<float4> g_stage24PreTm : register(t4);
#endif
#endif

#if USE_R11G11B10_OUT
RWTexture2D<float3>      g_outColor    : register(u0);
#else
RWTexture2D<float4>      g_outColor    : register(u0);
#endif
RWTexture2D<float>       g_outDepth    : register(u1);
#if !SHARED_MV
RWTexture2D<float2>      g_outMv       : register(u2);
#endif
#if !SHARED_REACTIVE
RWTexture2D<unorm float> g_outReactive : register(u3);
#endif

SamplerState g_linearClamp : register(s0);
SamplerState g_pointClamp  : register(s1);

cbuffer FsrPrepParams : register(b0)
{
    uint2  g_internalDims;
    float2 g_rcpInternal;
    float  g_nearPlane;
    float  g_farPlane;
    uint   g_hasReactive;
    uint   g_stage24HalfRes;
    float  g_stage24DiffGain;
    float  g_stage24DiffThreshold;
    float  g_stage24MaxClamp;
    uint   g_pad0;
};

float3 SanitizeHdr(float3 c)
{
#if USE_R11G11B10_OUT
    const float kMaxHdr = 64000.0f;
#else
    const float kMaxHdr = 65504.0f;
#endif
    return RuSanitizeHdr(c, kMaxHdr);
}

#if !DEPTH_IS_RAW
float LinearToNdcDepth(float z)
{
    if (isfinite(z) && z < g_farPlane)
    {
        float denom = max(z, g_nearPlane) * max(g_farPlane - g_nearPlane, 1e-4f);
        return saturate((g_farPlane * (z - g_nearPlane)) / denom);
    }
    return 1.0f;
}
#endif

#if !SHARED_MV
float2 SanitizeMv(float2 mv)
{
    return all(isfinite(mv)) ? clamp(mv, -8.0f, 8.0f) : float2(0.0f, 0.0f);
}
#endif

#if !SHARED_REACTIVE && FUSE_STAGE24
float EvalStage24Diff(float3 preTm, float3 postHdr)
{
    float  peak   = max(postHdr.r, max(postHdr.g, postHdr.b));
    float3 postTm = postHdr * rcp(1.0f + peak);
    float3 diff   = abs(postTm - preTm);
    float  mag    = max(diff.r, max(diff.g, diff.b)) + dot(diff, float3(0.299f, 0.587f, 0.114f)) * 0.5f;
    float  r      = saturate((mag - g_stage24DiffThreshold) * g_stage24DiffGain);
    return min(r, g_stage24MaxClamp);
}
#endif

void WriteColor(int2 px, float3 hdr)
{
#if USE_R11G11B10_OUT
    g_outColor[px] = hdr;
#else
    g_outColor[px] = float4(hdr, 1.0f);
#endif
}

[numthreads(8, 8, 1)]
void CS_FsrPrep(uint3 dtid : SV_DispatchThreadID)
{
    int2 maxPx = int2((int)g_internalDims.x - 1, (int)g_internalDims.y - 1);
    int2 px00  = int2(dtid.xy * 2u);
    if (px00.x > maxPx.x || px00.y > maxPx.y)
    {
        return;
    }

    int2 px10 = int2(min(px00.x + 1, maxPx.x), px00.y);
    int2 px01 = int2(px00.x, min(px00.y + 1, maxPx.y));
    int2 px11 = int2(min(px00.x + 1, maxPx.x), min(px00.y + 1, maxPx.y));
    bool v10  = (px00.x + 1 <= maxPx.x);
    bool v01  = (px00.y + 1 <= maxPx.y);
    bool v11  = v10 && v01;

    float3 c00 = SanitizeHdr(g_srcHdr.Load(int3(px00, 0)).rgb);
    float3 c10 = v10 ? SanitizeHdr(g_srcHdr.Load(int3(px10, 0)).rgb) : c00;
    float3 c01 = v01 ? SanitizeHdr(g_srcHdr.Load(int3(px01, 0)).rgb) : c00;
    float3 c11 = v11 ? SanitizeHdr(g_srcHdr.Load(int3(px11, 0)).rgb) : (v10 ? c10 : c01);

    WriteColor(px00, c00);
    if (v10) WriteColor(px10, c10);
    if (v01) WriteColor(px01, c01);
    if (v11) WriteColor(px11, c11);

#if DEPTH_IS_RAW
    float2 gatherUv = (float2(px00) + 1.0f) * g_rcpInternal;
    float4 d4       = g_depthTex.GatherRed(g_pointClamp, gatherUv);
    // Gather order: w=(0,0), z=(1,0), x=(0,1), y=(1,1)
    g_outDepth[px00] = isfinite(d4.w) ? saturate(d4.w) : 1.0f;
    if (v10) g_outDepth[px10] = isfinite(d4.z) ? saturate(d4.z) : 1.0f;
    if (v01) g_outDepth[px01] = isfinite(d4.x) ? saturate(d4.x) : 1.0f;
    if (v11) g_outDepth[px11] = isfinite(d4.y) ? saturate(d4.y) : 1.0f;
#else
    g_outDepth[px00] = LinearToNdcDepth(g_depthTex.Load(int3(px00, 0)));
    if (v10) g_outDepth[px10] = LinearToNdcDepth(g_depthTex.Load(int3(px10, 0)));
    if (v01) g_outDepth[px01] = LinearToNdcDepth(g_depthTex.Load(int3(px01, 0)));
    if (v11) g_outDepth[px11] = LinearToNdcDepth(g_depthTex.Load(int3(px11, 0)));
#endif

#if !SHARED_MV
    g_outMv[px00] = SanitizeMv(g_mvTex.Load(int3(px00, 0)));
    if (v10) g_outMv[px10] = SanitizeMv(g_mvTex.Load(int3(px10, 0)));
    if (v01) g_outMv[px01] = SanitizeMv(g_mvTex.Load(int3(px01, 0)));
    if (v11) g_outMv[px11] = SanitizeMv(g_mvTex.Load(int3(px11, 0)));
#endif

#if !SHARED_REACTIVE
    float r00 = 0.0f;
    float r10 = 0.0f;
    float r01 = 0.0f;
    float r11 = 0.0f;
    if (g_hasReactive != 0u)
    {
        r00 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px00) + 0.5f) * g_rcpInternal, 0.0f));
        if (v10) r10 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px10) + 0.5f) * g_rcpInternal, 0.0f));
        if (v01) r01 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px01) + 0.5f) * g_rcpInternal, 0.0f));
        if (v11) r11 = saturate(g_reactiveTex.SampleLevel(g_linearClamp, (float2(px11) + 0.5f) * g_rcpInternal, 0.0f));
    }
#if FUSE_STAGE24
    if (g_stage24HalfRes != 0u)
    {
        float3 preTm = g_stage24PreTm.Load(int3(int2(dtid.xy), 0)).rgb;
        float3 avgH  = 0.25f * (c00 + c10 + c01 + c11);
        float  curR  = EvalStage24Diff(preTm, avgH);
        r00 = max(r00, curR);
        r10 = max(r10, curR);
        r01 = max(r01, curR);
        r11 = max(r11, curR);
    }
    else
    {
        r00 = max(r00, EvalStage24Diff(g_stage24PreTm.Load(int3(px00, 0)).rgb, c00));
        if (v10) r10 = max(r10, EvalStage24Diff(g_stage24PreTm.Load(int3(px10, 0)).rgb, c10));
        if (v01) r01 = max(r01, EvalStage24Diff(g_stage24PreTm.Load(int3(px01, 0)).rgb, c01));
        if (v11) r11 = max(r11, EvalStage24Diff(g_stage24PreTm.Load(int3(px11, 0)).rgb, c11));
    }
#endif
    g_outReactive[px00] = r00;
    if (v10) g_outReactive[px10] = r10;
    if (v01) g_outReactive[px01] = r01;
    if (v11) g_outReactive[px11] = r11;
#endif
}
)HLSL";

uint32_t FsrPrepVariantIndex(
    bool useR11G11B10,
    bool sharedMv,
    bool sharedReactive,
    bool depthIsRawNdc,
    bool fuseStage24) noexcept {
    if (sharedReactive) {
        fuseStage24 = false;
    }
    return (useR11G11B10 ? 1u : 0u) |
           (sharedMv ? 2u : 0u) |
           (sharedReactive ? 4u : 0u) |
           (depthIsRawNdc ? 8u : 0u) |
           (fuseStage24 ? 16u : 0u);
}

bool EnsureFsrPrepObjects(
    ID3D11Device*   dev,
    const char*     logTag,
    FsrPrepObjects& objs,
    bool            useR11G11B10   = true,
    bool            sharedMv       = false,
    bool            sharedReactive = false,
    bool            depthIsRawNdc  = true,
    bool            fuseStage24    = false) noexcept {
    if (sharedReactive) {
        fuseStage24 = false;
    }
    const uint32_t idx = FsrPrepVariantIndex(useR11G11B10, sharedMv, sharedReactive, depthIsRawNdc, fuseStage24);
    ID3D11ComputeShader*& targetCs = objs.csVariants[idx];
    if (targetCs != nullptr && objs.cb != nullptr && objs.sampLinear != nullptr && objs.sampPoint != nullptr) {
        return true;
    }

    if (objs.cb == nullptr && !CreateDynamicConstantBuffer(dev, sizeof(FsrPrepCB), objs.cb)) {
        objs.Release();
        return false;
    }
    if (objs.sampLinear == nullptr && !CreateClampSampler(dev, true, objs.sampLinear)) {
        objs.Release();
        return false;
    }
    if (objs.sampPoint == nullptr && !CreateClampSampler(dev, false, objs.sampPoint)) {
        objs.Release();
        return false;
    }
    if (targetCs == nullptr) {
        const D3D_SHADER_MACRO macros[] = {
            {"USE_R11G11B10_OUT", useR11G11B10 ? "1" : "0"},
            {"SHARED_MV",         sharedMv ? "1" : "0"},
            {"SHARED_REACTIVE",   sharedReactive ? "1" : "0"},
            {"DEPTH_IS_RAW",      depthIsRawNdc ? "1" : "0"},
            {"FUSE_STAGE24",      fuseStage24 ? "1" : "0"},
            {nullptr, nullptr},
        };
        if (!CompileAndCreateComputeShaderWithPrefix(
                dev, logTag,
                kHlslSanitizeHdr, sizeof(kHlslSanitizeHdr) - 1u,
                kHlslFsrPrep, sizeof(kHlslFsrPrep) - 1u,
                "FsrPrep.hlsl", "CS_FsrPrep", targetCs, macros)) {
            SafeRelease(targetCs);
            return false;
        }
    }
    return true;
}

void DispatchFsrPrepPass(
    ID3D11DeviceContext*       ctx,
    FsrPrepObjects&            objs,
    ID3D11ShaderResourceView*  hdrSrv,
    ID3D11ShaderResourceView*  depthSrv,
    bool                       depthIsRawNdc,
    ID3D11ShaderResourceView*  mvSrv,
    ID3D11ShaderResourceView*  reactiveSrv,
    ID3D11ShaderResourceView*  stage24PreTmSrv,
    bool                       stage24HalfRes,
    uint32_t                   renderWidth,
    uint32_t                   renderHeight,
    float                      nearPlane,
    float                      farPlane,
    ID3D11UnorderedAccessView* const outUavs[4],
    bool                       useR11G11B10   = true,
    bool                       sharedMv       = false,
    bool                       sharedReactive = false) noexcept {
    const bool fuseStage24 = (!sharedReactive) && (stage24PreTmSrv != nullptr);
    const uint32_t idx = FsrPrepVariantIndex(useR11G11B10, sharedMv, sharedReactive, depthIsRawNdc, fuseStage24);
    ID3D11ComputeShader* cs = objs.csVariants[idx];
    if (cs == nullptr || objs.cb == nullptr || objs.sampLinear == nullptr || objs.sampPoint == nullptr) {
        return;
    }

    SavedCsState<5u, 4u, 2u, 1u, 2u> saved{};
    saved.Save(ctx);

    FsrPrepCB cb{};
    cb.internalDims[0]      = renderWidth;
    cb.internalDims[1]      = renderHeight;
    cb.rcpInternal[0]       = 1.0f / static_cast<float>(renderWidth);
    cb.rcpInternal[1]       = 1.0f / static_cast<float>(renderHeight);
    cb.nearPlane            = nearPlane;
    cb.farPlane             = farPlane;
    cb.hasReactive          = (reactiveSrv != nullptr) ? 1u : 0u;
    cb.stage24HalfRes       = stage24HalfRes ? 1u : 0u;
    cb.stage24DiffGain      = stage24HalfRes ? 5.0f : 4.0f;
    cb.stage24DiffThreshold = stage24HalfRes ? 0.015f : 0.02f;
    cb.stage24MaxClamp      = 1.0f;
    if (!objs.hasLastCb || std::memcmp(&objs.lastCb, &cb, sizeof(cb)) != 0) {
        if (UpdateDynamicConstantBuffer(ctx, objs.cb, cb)) {
            objs.lastCb    = cb;
            objs.hasLastCb = true;
        }
    }

    ID3D11ShaderResourceView* srvs[5] = {
        hdrSrv,
        depthSrv,
        sharedMv ? nullptr : mvSrv,
        sharedReactive ? nullptr : reactiveSrv,
        fuseStage24 ? stage24PreTmSrv : nullptr,
    };
    ID3D11SamplerState* samps[2] = { objs.sampLinear, objs.sampPoint };
    ID3D11UnorderedAccessView* uavs[4] = {
        outUavs[0],
        outUavs[1],
        sharedMv ? nullptr : outUavs[2],
        sharedReactive ? nullptr : outUavs[3],
    };
    ctx->CSSetShader(cs, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &objs.cb);
    ctx->CSSetSamplers(0u, 2u, samps);
    ctx->CSSetShaderResources(0u, 5u, srvs);
    ctx->CSSetUnorderedAccessViews(0u, 4u, uavs, nullptr);
    ctx->Dispatch((renderWidth + 15u) / 16u, (renderHeight + 15u) / 16u, 1u);

    saved.Restore(ctx);
}

float MeasureQpcDeltaMs(int64_t& lastQpc, bool& hasLastQpc) noexcept {
    float dtMs = 16.6667f;
    const int64_t nowQpc = ru::time::NowQpc();
    if (hasLastQpc && nowQpc > lastQpc) {
        const double ms = ru::time::QpcToMs(nowQpc - lastQpc);
        if (std::isfinite(ms) && ms > 0.1) {
            dtMs = std::clamp(static_cast<float>(ms), 1.0f, 250.0f);
        }
    }
    lastQpc    = nowQpc;
    hasLastQpc = true;
    return dtMs;
}

void __cdecl FfxDebugMessageCallback(uint32_t type, const wchar_t* message) noexcept {
    if (message == nullptr || message[0] == L'\0') {
        return;
    }
    const uint32_t count = g_ffxMsgCount.fetch_add(1u, std::memory_order_relaxed);
    if (count < kMaxFfxMessagesPerContext) {
        log::Debug("FsrDx12Bridge [FFX %s]: %ls", (type == 0u) ? "ERR" : "WARN", message);
    }
}

char                     g_fsr3LabelSlots[2][24] = { "FSR 3.1", "FSR 3.1" };
uint32_t                 g_fsr3LabelIdx          = 0u;
std::atomic<const char*> g_fsr3DisplayName{ g_fsr3LabelSlots[0] };

char                     g_fsr4LabelSlots[2][24] = { "FSR 4", "FSR 4" };
uint32_t                 g_fsr4LabelIdx          = 0u;
std::atomic<const char*> g_fsr4DisplayName{ g_fsr4LabelSlots[0] };

void SetCapReason(FsrDx12CapabilityReport& report, const char* fmt, ...) noexcept {
    va_list args;
    va_start(args, fmt);
    _vsnprintf_s(report.reason, sizeof(report.reason), _TRUNCATE, fmt, args);
    va_end(args);
}

void FormatFsrVersionLabel(const char* providerName, const char* fallback, char (&outBuf)[24]) noexcept {
    if (providerName == nullptr) {
        std::snprintf(outBuf, sizeof(outBuf), "%s", fallback);
        return;
    }
    const char* p = providerName;
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    char ver[16]{};
    size_t n = 0u;
    bool hasDot = false;
    while (n + 1u < sizeof(ver) && ((*p >= '0' && *p <= '9') || *p == '.')) {
        if (*p == '.') {
            hasDot = true;
        }
        ver[n++] = *p++;
    }
    while (n > 0u && ver[n - 1u] == '.') {
        --n;
    }
    ver[n] = '\0';
    if (n == 0u || !hasDot) {
        std::snprintf(outBuf, sizeof(outBuf), "%s", fallback);
        return;
    }
    std::snprintf(outBuf, sizeof(outBuf), "FSR %s", ver);
}

void ParseVersionTuple(
    const char* versionName,
    uint64_t versionId,
    uint32_t& outMajor,
    uint32_t& outMinor,
    uint32_t& outPatch) noexcept {
    outMajor = 0u;
    outMinor = 0u;
    outPatch = 0u;
    if (versionName != nullptr) {
        const char* p = versionName;
        while (*p == ' ' || *p == '\t') {
            ++p;
        }
        uint32_t parts[3]{};
        size_t partCount = 0u;
        while (partCount < 3u && *p >= '0' && *p <= '9') {
            uint32_t val = 0u;
            while (*p >= '0' && *p <= '9') {
                val = val * 10u + static_cast<uint32_t>(*p - '0');
                ++p;
            }
            parts[partCount++] = val;
            if (*p == '.') {
                ++p;
            } else {
                break;
            }
        }
        if (partCount > 0u && parts[0] > 0u) {
            outMajor = parts[0];
            outMinor = parts[1];
            outPatch = parts[2];
            return;
        }
    }
    const uint64_t packed = versionId & 0x7FFFFFFFULL;
    outMajor = static_cast<uint32_t>(packed >> 22u);
    outMinor = static_cast<uint32_t>((packed >> 12u) & 0x3FFULL);
    outPatch = static_cast<uint32_t>(packed & 0xFFFULL);
}

bool IsNewerVersionTuple(
    uint32_t candMinor,
    uint32_t candPatch,
    uint64_t candId,
    bool hasBest,
    uint32_t bestMinor,
    uint32_t bestPatch,
    uint64_t bestId) noexcept {
    if (!hasBest) {
        return true;
    }
    if (candMinor != bestMinor) {
        return candMinor > bestMinor;
    }
    if (candPatch != bestPatch) {
        return candPatch > bestPatch;
    }
    return candId > bestId;
}

void PublishDisplayNameLocked(
    char (&slots)[2][24],
    uint32_t& idx,
    std::atomic<const char*>& atom,
    const char* label) noexcept {
    const uint32_t nextIdx = idx ^ 1u;
    std::snprintf(slots[nextIdx], sizeof(slots[nextIdx]), "%s", label);
    idx = nextIdx;
    atom.store(slots[nextIdx], std::memory_order_release);
}

bool LoadFidelityFxApiLocked(FsrBridgeState& b, const char*& outErr) noexcept {
    if (b.pfnCreateContext != nullptr &&
        b.pfnDestroyContext != nullptr &&
        b.pfnConfigure != nullptr &&
        b.pfnQuery != nullptr &&
        b.pfnDispatch != nullptr) {
        return true;
    }

    (void)FindAndLoadFidelityFxDllLocked(L"amd_fidelityfx_loader_dx12.dll");
    if (b.hUpscalerDll == nullptr) {
        b.hUpscalerDll = FindAndLoadFidelityFxDllLocked(L"amd_fidelityfx_upscaler_dx12.dll");
        if (b.hUpscalerDll != nullptr) {
            wchar_t loadedPath[MAX_PATH * 4]{};
            const DWORD pathLen = GetModuleFileNameW(
                b.hUpscalerDll, loadedPath, static_cast<DWORD>(_countof(loadedPath)));
            if (pathLen > 0u && pathLen < _countof(loadedPath)) {
                log::Debug(
                    "FsrDx12Bridge: loaded %s.",
                    ru::mem::WideToUtf8(std::wstring_view(loadedPath, pathLen)).c_str());
            }
        }
    }
    if (b.hUpscalerDll == nullptr) {
        outErr = "amd_fidelityfx_upscaler_dx12.dll not found next to RivalsUnleashed.asi";
        return false;
    }

    b.pfnCreateContext  = reinterpret_cast<FnFfxCreateContext>(GetProcAddress(b.hUpscalerDll, "ffxCreateContext"));
    b.pfnDestroyContext = reinterpret_cast<FnFfxDestroyContext>(GetProcAddress(b.hUpscalerDll, "ffxDestroyContext"));
    b.pfnConfigure      = reinterpret_cast<FnFfxConfigure>(GetProcAddress(b.hUpscalerDll, "ffxConfigure"));
    b.pfnQuery          = reinterpret_cast<FnFfxQuery>(GetProcAddress(b.hUpscalerDll, "ffxQuery"));
    b.pfnDispatch       = reinterpret_cast<FnFfxDispatch>(GetProcAddress(b.hUpscalerDll, "ffxDispatch"));

    if (b.pfnCreateContext == nullptr ||
        b.pfnDestroyContext == nullptr ||
        b.pfnConfigure == nullptr ||
        b.pfnQuery == nullptr ||
        b.pfnDispatch == nullptr) {
        b.pfnCreateContext  = nullptr;
        b.pfnDestroyContext = nullptr;
        b.pfnConfigure      = nullptr;
        b.pfnQuery          = nullptr;
        b.pfnDispatch       = nullptr;
        outErr = "amd_fidelityfx_upscaler_dx12.dll missing required ffx* exports";
        return false;
    }
    return true;
}

bool EnsureD3d12CreateLoadedLocked(FsrBridgeState& b) noexcept {
    if (b.pfnD3d12Create != nullptr) {
        return true;
    }
    if (b.hD3d12Dll == nullptr) {
        b.hD3d12Dll = LoadLibraryW(L"d3d12.dll");
    }
    if (b.hD3d12Dll != nullptr) {
        b.pfnD3d12Create = reinterpret_cast<FnD3D12CreateDevice>(
            GetProcAddress(b.hD3d12Dll, "D3D12CreateDevice"));
        b.pfnD3d12GetInterface = reinterpret_cast<FnD3D12GetInterface>(
            GetProcAddress(b.hD3d12Dll, "D3D12GetInterface"));
    }
    return b.pfnD3d12Create != nullptr;
}

bool QueryDxgiAdapterForD3d11Device(
    ID3D11Device* d3d11Dev,
    DXGI_ADAPTER_DESC& outDesc,
    IDXGIAdapter*& outAdapter,
    IDXGIAdapter1*& outMatchedAdapter) noexcept {
    outAdapter = nullptr;
    outMatchedAdapter = nullptr;
    std::memset(&outDesc, 0, sizeof(outDesc));

    IDXGIDevice* dxgiDev = nullptr;
    if (FAILED(d3d11Dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) ||
        dxgiDev == nullptr) {
        return false;
    }
    const HRESULT hrAdapter = dxgiDev->GetAdapter(&outAdapter);
    dxgiDev->Release();
    if (FAILED(hrAdapter) || outAdapter == nullptr) {
        SafeRelease(outAdapter);
        return false;
    }
    if (FAILED(outAdapter->GetDesc(&outDesc))) {
        SafeRelease(outAdapter);
        return false;
    }

    IDXGIFactory4* dxgiFactory = nullptr;
    if (SUCCEEDED(outAdapter->GetParent(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&dxgiFactory))) &&
        dxgiFactory != nullptr) {
        (void)dxgiFactory->EnumAdapterByLuid(
            outDesc.AdapterLuid,
            __uuidof(IDXGIAdapter1),
            reinterpret_cast<void**>(&outMatchedAdapter));
        dxgiFactory->Release();
    }
    return true;
}

// ============================================================================
// Resource Helpers
// ============================================================================

bool WaitForD3d12FenceCpu(FsrBridgeState& b, uint64_t target) noexcept {
    if (target == 0ULL) {
        return true;
    }
    if (b.d3d12Fence == nullptr) {
        return false;
    }
    uint64_t completed = b.d3d12Fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
        return false;
    }
    if (completed >= target) {
        return true;
    }
    if (b.fenceEvent != nullptr) {
        if (SUCCEEDED(b.d3d12Fence->SetEventOnCompletion(target, b.fenceEvent))) {
            (void)WaitForSingleObject(b.fenceEvent, 2000u);
            completed = b.d3d12Fence->GetCompletedValue();
            return (completed != UINT64_MAX) && (completed >= target);
        }
    }
    for (uint32_t i = 0u; i < 2000u; ++i) {
        completed = b.d3d12Fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            return false;
        }
        if (completed >= target) {
            return true;
        }
        Sleep(1u);
    }
    return false;
}

void ReleaseSharedPair(SharedTexPair& p) noexcept {
    SafeRelease(p.d3d12Res);
    SafeRelease(p.d3d11Uav);
    SafeRelease(p.d3d11Srv);
    SafeRelease(p.d3d11Tex);
}

void DestroyFfxContextLocked(FsrBridgeState& b) noexcept {
    if (b.ffxContext != nullptr && b.pfnDestroyContext != nullptr) {
        (void)b.pfnDestroyContext(&b.ffxContext, nullptr);
    }
    b.ffxContext           = nullptr;
    b.activeVersionId      = 0ULL;
    b.contextHasDebugViz   = false;
    b.contextHasDebugCheck = false;
}

void ReleaseExternalSharedCacheLocked(FsrBridgeState& b) noexcept {
    for (auto& e : b.extCache) {
        SafeRelease(e.d3d12Res);
        SafeRelease(e.d3d11Tex);
        e = ExternalSharedTexEntry{};
    }
    b.extCacheCursor = 0u;
}

void ReleaseContextAndTexturesLocked(FsrBridgeState& b) noexcept {
    (void)WaitForD3d12FenceCpu(b, b.fenceValue);
    DestroyFfxContextLocked(b);
    ReleaseExternalSharedCacheLocked(b);
    ReleaseSharedPair(b.outColor);
    ReleaseSharedPair(b.inReactive);
    ReleaseSharedPair(b.inMv);
    ReleaseSharedPair(b.inDepth);
    ReleaseSharedPair(b.inColor);
    b.intW = 0u;
    b.intH = 0u;
    b.dspW = 0u;
    b.dspH = 0u;
}

void ReleaseAllDeviceObjectsLocked(FsrBridgeState& b) noexcept {
    ReleaseContextAndTexturesLocked(b);

    if (b.fenceEvent != nullptr) {
        CloseHandle(b.fenceEvent);
        b.fenceEvent = nullptr;
    }
    SafeRelease(b.d3d12Fence);
    SafeRelease(b.d3d11Fence);
    b.fenceValue = 0ULL;

    SafeRelease(b.d3d12CmdList);
    for (uint32_t i = 0u; i < kAllocatorSlots; ++i) {
        SafeRelease(b.d3d12Allocs[i]);
        b.allocFenceValues[i] = 0ULL;
    }
    b.allocIndex = 0u;
    SafeRelease(b.d3d12Queue);
    SafeRelease(b.d3d12Dev);

    b.prep.Release();
    SafeRelease(b.cachedProbeD3d12Dev);
    b.cachedProbeD3d11Dev = nullptr;
    SafeRelease(b.cachedCtx4);
    b.cachedCtxKey = nullptr;
    SafeRelease(b.d3d11Dev5);
    SafeRelease(b.d3d11Dev);
    b.useR11G11B10       = true;
    b.colorFmtChecked    = false;
    b.r11TestedForCtx    = false;
    b.lastQpc            = 0;
    b.hasLastQpc         = false;
    b.loggedZeroCopyMv   = false;
    b.loggedZeroCopyReact = false;
    b.loggedFusedStage24 = false;
}

void PublishFsrSupportStateLocked() noexcept {
    char fsr3Name[24]{};
    char fsr4Name[24]{};
    AcquireSRWLockShared(&g_capLock);
    const bool fsr3Cap = g_cachedCap->fsr3.supported;
    const bool fsr4Cap = g_cachedCap->fsr4.supported;
    std::memcpy(fsr3Name, g_cachedCap->fsr3.displayName, sizeof(fsr3Name));
    std::memcpy(fsr4Name, g_cachedCap->fsr4.displayName, sizeof(fsr4Name));
    ReleaseSRWLockShared(&g_capLock);
    fsr3Name[sizeof(fsr3Name) - 1u] = '\0';
    fsr4Name[sizeof(fsr4Name) - 1u] = '\0';
    ru::state::SetFsr3DisplayName(fsr3Name);
    ru::state::SetFsr4DisplayName(fsr4Name);
    const bool bridgeDead = g_bridgeFailed.load(std::memory_order_acquire);
    ru::state::SetFsr3Supported(
        !bridgeDead && fsr3Cap && !g_fsr3Failed.load(std::memory_order_acquire));
    ru::state::SetFsr4Supported(
        !bridgeDead && fsr4Cap && !g_fsr4Failed.load(std::memory_order_acquire));
}

void LatchBridgeFailureLocked(FsrBridgeState& b, const char* reason, HRESULT hr = S_OK) noexcept {
    ReleaseAllDeviceObjectsLocked(b);
    b.bridgeDead = true;
    g_bridgeFailed.store(true, std::memory_order_release);
    PublishFsrSupportStateLocked();
    if (!b.loggedDeviceFail) {
        b.loggedDeviceFail = true;
        if (hr != S_OK) {
            log::Warn("FsrDx12Bridge: %s (hr=0x%08lX); disabling DX12 FSR bridge.",
                      reason, static_cast<unsigned long>(hr));
        } else {
            log::Warn("FsrDx12Bridge: %s; disabling DX12 FSR bridge.", reason);
        }
    }
}

void LatchFamilyFailureLocked(FsrBridgeState& b, AntiAliasingMode mode, const char* reason, HRESULT hr = S_OK) noexcept {
    DestroyFfxContextLocked(b);
    if (mode == AntiAliasingMode::Fsr4) {
        g_fsr4Failed.store(true, std::memory_order_release);
    } else if (mode == AntiAliasingMode::Fsr3) {
        g_fsr3Failed.store(true, std::memory_order_release);
    }
    PublishFsrSupportStateLocked();
    if (hr != S_OK) {
        log::Warn("FsrDx12Bridge: %s for %s (hr=0x%08lX); disabling this version.",
                  reason, GetFsrDisplayName(mode), static_cast<unsigned long>(hr));
    } else {
        log::Warn("FsrDx12Bridge: %s for %s; disabling this version.",
                  reason, GetFsrDisplayName(mode));
    }
}

bool InitializeBridgeDeviceLocked(FsrBridgeState& b, ID3D11Device* d3d11Dev) noexcept {
    if (b.bridgeDead) {
        return false;
    }

    const char* errMsg = nullptr;
    if (!LoadFidelityFxApiLocked(b, errMsg)) {
        LatchBridgeFailureLocked(b, errMsg != nullptr ? errMsg : "FidelityFX DLL unavailable");
        return false;
    }

    IDXGIAdapter* dxgiAdapter = nullptr;
    IDXGIAdapter1* matchedAdapter = nullptr;
    DXGI_ADAPTER_DESC adapterDesc{};
    if (!QueryDxgiAdapterForD3d11Device(d3d11Dev, adapterDesc, dxgiAdapter, matchedAdapter)) {
        LatchBridgeFailureLocked(b, "DXGI adapter query failed");
        return false;
    }

    auto failWithAdapters = [&](const char* reason, HRESULT hr = S_OK) noexcept -> bool {
        SafeRelease(matchedAdapter);
        SafeRelease(dxgiAdapter);
        LatchBridgeFailureLocked(b, reason, hr);
        return false;
    };

    if (b.cachedProbeD3d12Dev != nullptr && b.cachedProbeD3d11Dev == d3d11Dev) {
        b.d3d12Dev            = b.cachedProbeD3d12Dev;
        b.cachedProbeD3d12Dev = nullptr;
        b.cachedProbeD3d11Dev = nullptr;
        SafeRelease(matchedAdapter);
        SafeRelease(dxgiAdapter);
    } else {
        SafeRelease(b.cachedProbeD3d12Dev);
        b.cachedProbeD3d11Dev = nullptr;

        if (!EnsureD3d12CreateLoadedLocked(b)) {
            return failWithAdapters("d3d12.dll or D3D12CreateDevice unavailable");
        }
        EnableD3d12DredLocked(b);

        IUnknown* adapterForCreate = (matchedAdapter != nullptr)
            ? static_cast<IUnknown*>(matchedAdapter)
            : static_cast<IUnknown*>(dxgiAdapter);

        HRESULT hrCreate = b.pfnD3d12Create(
            adapterForCreate,
            D3D_FEATURE_LEVEL_12_0,
            __uuidof(ID3D12Device),
            reinterpret_cast<void**>(&b.d3d12Dev));
        SafeRelease(matchedAdapter);
        SafeRelease(dxgiAdapter);
        if (FAILED(hrCreate) || b.d3d12Dev == nullptr) {
            LatchBridgeFailureLocked(b, "D3D12CreateDevice failed", hrCreate);
            return false;
        }
    }

    TryArmAmdDriverBypassIfAmdLocked(b, adapterDesc.VendorId);

    HRESULT hr = d3d11Dev->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&b.d3d11Dev5));
    if (FAILED(hr) || b.d3d11Dev5 == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D11Device5 unavailable", hr);
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = b.d3d12Dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&b.d3d12Queue));
    if (FAILED(hr) || b.d3d12Queue == nullptr) {
        LatchBridgeFailureLocked(b, "CreateCommandQueue failed", hr);
        return false;
    }
    (void)b.d3d12Queue->SetName(L"RU_FsrDx12Queue");

    for (uint32_t i = 0u; i < kAllocatorSlots; ++i) {
        hr = b.d3d12Dev->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(&b.d3d12Allocs[i]));
        if (FAILED(hr) || b.d3d12Allocs[i] == nullptr) {
            LatchBridgeFailureLocked(b, "CreateCommandAllocator failed", hr);
            return false;
        }
        wchar_t allocName[32]{};
        _snwprintf_s(allocName, _countof(allocName), _TRUNCATE, L"RU_FsrDx12Alloc%u", i);
        (void)b.d3d12Allocs[i]->SetName(allocName);
        b.allocFenceValues[i] = 0ULL;
    }
    b.allocIndex = 0u;

    hr = b.d3d12Dev->CreateCommandList(
        0u,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        b.d3d12Allocs[0],
        nullptr,
        __uuidof(ID3D12GraphicsCommandList),
        reinterpret_cast<void**>(&b.d3d12CmdList));
    if (FAILED(hr) || b.d3d12CmdList == nullptr) {
        LatchBridgeFailureLocked(b, "CreateCommandList failed", hr);
        return false;
    }
    (void)b.d3d12CmdList->SetName(L"RU_FsrDx12CmdList");
    (void)b.d3d12CmdList->Close();

    b.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (b.fenceEvent == nullptr) {
        LatchBridgeFailureLocked(b, "CreateEventW failed");
        return false;
    }

    hr = b.d3d11Dev5->CreateFence(0ULL, D3D11_FENCE_FLAG_SHARED,
                                  __uuidof(ID3D11Fence), reinterpret_cast<void**>(&b.d3d11Fence));
    if (FAILED(hr) || b.d3d11Fence == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D11Device5::CreateFence(SHARED) failed", hr);
        return false;
    }

    HANDLE fenceHandle = nullptr;
    hr = b.d3d11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle);
    if (FAILED(hr) || fenceHandle == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D11Fence::CreateSharedHandle failed", hr);
        return false;
    }

    hr = b.d3d12Dev->OpenSharedHandle(fenceHandle, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&b.d3d12Fence));
    CloseHandle(fenceHandle);
    if (FAILED(hr) || b.d3d12Fence == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D12Device::OpenSharedHandle(Fence) failed", hr);
        return false;
    }
    (void)b.d3d12Fence->SetName(L"RU_FsrDx12Fence");

    b.colorFmtChecked = true;
    b.useR11G11B10 = false;
    UINT fmtSupport = 0u;
    if (SUCCEEDED(d3d11Dev->CheckFormatSupport(DXGI_FORMAT_R11G11B10_FLOAT, &fmtSupport))) {
        constexpr UINT kReqFlags =
            D3D11_FORMAT_SUPPORT_TEXTURE2D |
            D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
            D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
        if ((fmtSupport & kReqFlags) == kReqFlags) {
            b.useR11G11B10 = true;
        }
    }

    d3d11Dev->AddRef();
    b.d3d11Dev   = d3d11Dev;
    b.fenceValue = 0ULL;

    if (!b.loggedActive) {
        b.loggedActive = true;
        log::Debug("FsrDx12Bridge: initialized D3D11/D3D12 interop bridge on %ls (vendor=0x%04X, colorFmt=%s).",
                  adapterDesc.Description, adapterDesc.VendorId,
                  b.useR11G11B10 ? "R11G11B10_FLOAT" : "RGBA16F");
    }
    return true;
}

bool CreateSharedTexPair(
    ID3D11Device* d3d11Dev,
    ID3D12Device* d3d12Dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT fmt,
    UINT bindFlags,
    bool createUav,
    bool createSrv,
    SharedTexPair& out,
    const wchar_t* debugName = nullptr) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = bindFlags;
    td.MiscFlags        = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

    if (FAILED(d3d11Dev->CreateTexture2D(&td, nullptr, &out.d3d11Tex)) || out.d3d11Tex == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }
    if (createSrv) {
        if (FAILED(d3d11Dev->CreateShaderResourceView(out.d3d11Tex, nullptr, &out.d3d11Srv)) || out.d3d11Srv == nullptr) {
            ReleaseSharedPair(out);
            return false;
        }
    }
    if (createUav) {
        if (FAILED(d3d11Dev->CreateUnorderedAccessView(out.d3d11Tex, nullptr, &out.d3d11Uav)) || out.d3d11Uav == nullptr) {
            ReleaseSharedPair(out);
            return false;
        }
    }

    IDXGIResource1* dxgiRes = nullptr;
    if (FAILED(out.d3d11Tex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&dxgiRes))) ||
        dxgiRes == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }

    HANDLE sharedHandle = nullptr;
    const HRESULT hrHandle = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    dxgiRes->Release();
    if (FAILED(hrHandle) || sharedHandle == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }

    const HRESULT hrOpen = d3d12Dev->OpenSharedHandle(sharedHandle, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&out.d3d12Res));
    CloseHandle(sharedHandle);
    if (FAILED(hrOpen) || out.d3d12Res == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }
    if (debugName != nullptr) {
        (void)out.d3d12Res->SetName(debugName);
    }
    return true;
}

ID3D12Resource* TryOpenExternalSharedD3d12Locked(
    FsrBridgeState&           b,
    ID3D11ShaderResourceView* srv,
    uint32_t                  expectedW,
    uint32_t                  expectedH,
    DXGI_FORMAT               expectedFmt,
    const wchar_t*            debugName = nullptr) noexcept {
    if (srv == nullptr || b.d3d12Dev == nullptr) {
        return nullptr;
    }

    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (res == nullptr) {
        return nullptr;
    }

    ID3D11Texture2D* tex = nullptr;
    const HRESULT hrQi = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
    res->Release();
    if (FAILED(hrQi) || tex == nullptr) {
        return nullptr;
    }

    for (const auto& e : b.extCache) {
        if (e.d3d11Tex == tex && e.w == expectedW && e.h == expectedH && e.fmt == expectedFmt) {
            tex->Release();
            return e.failed ? nullptr : e.d3d12Res;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    const bool shareable =
        (td.Width == expectedW) &&
        (td.Height == expectedH) &&
        (td.Format == expectedFmt) &&
        ((td.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) != 0u);

    uint32_t slot = 0u;
    bool foundEmpty = false;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (b.extCache[i].d3d11Tex == nullptr) {
            slot = i;
            foundEmpty = true;
            break;
        }
    }
    if (!foundEmpty) {
        slot = b.extCacheCursor & 3u;
        b.extCacheCursor = (slot + 1u) & 3u;
        if (b.extCache[slot].d3d12Res != nullptr) {
            (void)WaitForD3d12FenceCpu(b, b.fenceValue);
        }
        SafeRelease(b.extCache[slot].d3d12Res);
        SafeRelease(b.extCache[slot].d3d11Tex);
    }

    ExternalSharedTexEntry& entry = b.extCache[slot];
    entry = ExternalSharedTexEntry{};
    entry.d3d11Tex = tex;
    entry.w        = expectedW;
    entry.h        = expectedH;
    entry.fmt      = expectedFmt;
    entry.failed   = true;

    if (!shareable) {
        return nullptr;
    }

    IDXGIResource1* dxgiRes = nullptr;
    if (FAILED(tex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&dxgiRes))) ||
        dxgiRes == nullptr) {
        return nullptr;
    }

    HANDLE sharedHandle = nullptr;
    const HRESULT hrHandle = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    dxgiRes->Release();
    if (FAILED(hrHandle) || sharedHandle == nullptr) {
        return nullptr;
    }

    ID3D12Resource* d3d12Res = nullptr;
    const HRESULT hrOpen = b.d3d12Dev->OpenSharedHandle(
        sharedHandle, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&d3d12Res));
    CloseHandle(sharedHandle);
    if (FAILED(hrOpen) || d3d12Res == nullptr) {
        return nullptr;
    }
    if (debugName != nullptr) {
        (void)d3d12Res->SetName(debugName);
    }

    entry.d3d12Res = d3d12Res;
    entry.failed   = false;
    return d3d12Res;
}

bool EnsureContextAndResourcesLocked(
    FsrBridgeState& b,
    AntiAliasingMode mode,
    uint64_t targetVersionId,
    uint32_t intW,
    uint32_t intH,
    uint32_t dspW,
    uint32_t dspH,
    bool wantDebugViz,
    bool wantDebugCheck,
    bool& outSwitchedContext) noexcept {
    outSwitchedContext = false;
    if (b.ffxContext != nullptr &&
        b.activeVersionId == targetVersionId &&
        b.intW == intW && b.intH == intH &&
        b.dspW == dspW && b.dspH == dspH &&
        b.contextHasDebugViz == wantDebugViz &&
        b.contextHasDebugCheck == wantDebugCheck &&
        b.outColor.d3d11Srv != nullptr) {
        return true;
    }

    outSwitchedContext = true;
    const DXGI_FORMAT colorDxgiFmt = b.useR11G11B10
        ? DXGI_FORMAT_R11G11B10_FLOAT
        : DXGI_FORMAT_R16G16B16A16_FLOAT;

    D3D11_TEXTURE2D_DESC existingColorDesc{};
    const bool colorFmtMatches =
        (b.inColor.d3d11Tex != nullptr) &&
        QueryTexture2DDesc(b.inColor.d3d11Tex, existingColorDesc) &&
        (existingColorDesc.Format == colorDxgiFmt);

    const bool dimsMatch =
        (b.intW == intW && b.intH == intH &&
         b.dspW == dspW && b.dspH == dspH &&
         colorFmtMatches &&
         b.inColor.d3d12Res != nullptr &&
         b.inDepth.d3d12Res != nullptr &&
         b.outColor.d3d11Srv != nullptr &&
         b.outColor.d3d12Res != nullptr);

    if (!dimsMatch) {
        ReleaseContextAndTexturesLocked(b);

        const DXGI_FORMAT allocColorFmt = b.useR11G11B10
            ? DXGI_FORMAT_R11G11B10_FLOAT
            : DXGI_FORMAT_R16G16B16A16_FLOAT;

        const UINT inBind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        bool colorOk =
            CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, intW, intH, allocColorFmt, inBind, true, false, b.inColor, L"RU_FsrInColor") &&
            CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, dspW, dspH, allocColorFmt, inBind, false, true, b.outColor, L"RU_FsrOutColor");
        if (!colorOk && b.useR11G11B10) {
            ReleaseSharedPair(b.outColor);
            ReleaseSharedPair(b.inColor);
            b.useR11G11B10 = false;
            log::Warn("FsrDx12Bridge: R11G11B10_FLOAT shared texture creation failed; falling back to RGBA16F.");
            colorOk =
                CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, intW, intH, DXGI_FORMAT_R16G16B16A16_FLOAT, inBind, true, false, b.inColor, L"RU_FsrInColor") &&
                CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, dspW, dspH, DXGI_FORMAT_R16G16B16A16_FLOAT, inBind, false, true, b.outColor, L"RU_FsrOutColor");
        }

        if (!colorOk ||
            !CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, intW, intH, DXGI_FORMAT_R32_FLOAT, inBind, true, false, b.inDepth, L"RU_FsrInDepth")) {
            LatchBridgeFailureLocked(b, "shared D3D11/D3D12 texture allocation failed");
            return false;
        }
    } else {
        (void)WaitForD3d12FenceCpu(b, b.fenceValue);
        DestroyFfxContextLocked(b);
    }

    FfxCreateBackendDx12Desc backendDesc{};
    backendDesc.header.type  = kFfxApiCreateContextDescTypeBackendDx12;
    backendDesc.header.pNext = nullptr;
    backendDesc.device       = b.d3d12Dev;

    FfxOverrideVersion overrideVer{};
    overrideVer.header.type  = kFfxApiDescTypeOverrideVersion;
    overrideVer.header.pNext = &backendDesc.header;
    overrideVer.versionId    = targetVersionId;

    uint32_t createFlags = kFfxUpscaleEnableHighDynamicRange | kFfxUpscaleEnableAutoExposure;
    if (wantDebugCheck) {
        createFlags |= kFfxUpscaleEnableDebugChecking;
    }
    if (wantDebugViz) {
        createFlags |= kFfxUpscaleEnableDebugVisualization;
    }

    g_ffxMsgCount.store(0u, std::memory_order_release);

    FfxCreateContextDescUpscale createDesc{};
    createDesc.header.type           = kFfxApiCreateContextDescTypeUpscale;
    createDesc.header.pNext          = &overrideVer.header;
    createDesc.flags                 = createFlags;
    createDesc.maxRenderSize.width   = intW;
    createDesc.maxRenderSize.height  = intH;
    createDesc.maxUpscaleSize.width  = dspW;
    createDesc.maxUpscaleSize.height = dspH;
    createDesc.fpMessage             = wantDebugCheck ? reinterpret_cast<void*>(&FfxDebugMessageCallback) : nullptr;

    uint32_t rc = 0u;
    {
        ScopedAmdxcBypassArm bypassArm{};
        rc = b.pfnCreateContext(&b.ffxContext, &createDesc.header, nullptr);
    }
    if (rc != 0u || b.ffxContext == nullptr) {
        LatchFamilyFailureLocked(b, mode, "ffxCreateContext failed", static_cast<HRESULT>(rc));
        return false;
    }

    b.activeVersionId      = targetVersionId;
    b.intW                 = intW;
    b.intH                 = intH;
    b.dspW                 = dspW;
    b.dspH                 = dspH;
    b.contextHasDebugViz   = wantDebugViz;
    b.contextHasDebugCheck = wantDebugCheck;
    b.r11TestedForCtx      = !b.useR11G11B10;

    log::Info("FsrDx12Bridge: %s active (%ux%u -> %ux%u, %s).",
              GetFsrDisplayName(mode),
              intW, intH, dspW, dspH,
              b.useR11G11B10 ? "R11G11B10_FLOAT" : "RGBA16F");
    return true;
}

FfxApiResource MakeFfxResource(
    ID3D12Resource* res,
    uint32_t ffxFormat,
    uint32_t w,
    uint32_t h,
    uint32_t state) noexcept {
    FfxApiResource r{};
    r.resource             = res;
    r.description.type     = kFfxResourceTypeTexture2D;
    r.description.format   = ffxFormat;
    r.description.width    = w;
    r.description.height   = h;
    r.description.depth    = 1u;
    r.description.mipCount = 1u;
    r.state                = state;
    return r;
}

D3D12_RESOURCE_BARRIER MakeTransitionBarrier(
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource   = res;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter  = after;
    return barrier;
}

void TransitionSharedInputs(
    FsrBridgeState& b,
    ID3D12Resource* mvRes,
    ID3D12Resource* reactRes,
    bool            toShaderUse) noexcept {
    const D3D12_RESOURCE_STATES inBefore = toShaderUse
        ? D3D12_RESOURCE_STATE_COMMON
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES inAfter = toShaderUse
        ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        : D3D12_RESOURCE_STATE_COMMON;
    const D3D12_RESOURCE_STATES outBefore = toShaderUse
        ? D3D12_RESOURCE_STATE_COMMON
        : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES outAfter = toShaderUse
        ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        : D3D12_RESOURCE_STATE_COMMON;

    D3D12_RESOURCE_BARRIER barriers[5]{};
    UINT count = 0u;
    barriers[count++] = MakeTransitionBarrier(b.inColor.d3d12Res, inBefore, inAfter);
    barriers[count++] = MakeTransitionBarrier(b.inDepth.d3d12Res, inBefore, inAfter);
    if (mvRes != nullptr) {
        barriers[count++] = MakeTransitionBarrier(mvRes, inBefore, inAfter);
    }
    if (reactRes != nullptr) {
        barriers[count++] = MakeTransitionBarrier(reactRes, inBefore, inAfter);
    }
    barriers[count++] = MakeTransitionBarrier(b.outColor.d3d12Res, outBefore, outAfter);
    b.d3d12CmdList->ResourceBarrier(count, barriers);
}

uint64_t GetVersionIdForModeLocked(AntiAliasingMode mode) noexcept {
    AcquireSRWLockShared(&g_capLock);
    uint64_t versionId = 0ULL;
    if (mode == AntiAliasingMode::Fsr3 && g_cachedCap->fsr3.supported) {
        versionId = g_cachedCap->fsr3.versionId;
    } else if (mode == AntiAliasingMode::Fsr4 && g_cachedCap->fsr4.supported) {
        versionId = g_cachedCap->fsr4.versionId;
    }
    ReleaseSRWLockShared(&g_capLock);
    return versionId;
}

bool IsFsrFamilySupported(AntiAliasingMode mode) noexcept {
    if (g_bridgeFailed.load(std::memory_order_acquire)) {
        return false;
    }
    if (mode == AntiAliasingMode::Fsr3) {
        return !g_fsr3Failed.load(std::memory_order_acquire) &&
               ReadCachedCapabilitySnapshot().fsr3.supported;
    }
    if (mode == AntiAliasingMode::Fsr4) {
        return !g_fsr4Failed.load(std::memory_order_acquire) &&
               ReadCachedCapabilitySnapshot().fsr4.supported;
    }
    return false;
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

void WaitForPendingAsyncProbe(DWORD timeoutMs) noexcept {
    if (!g_asyncProbeInFlight.load(std::memory_order_acquire)) {
        return;
    }
    if (GetCurrentThreadId() == g_asyncProbeThreadId.load(std::memory_order_acquire)) {
        return;
    }
    const ULONGLONG deadlineMs = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    AcquireSRWLockExclusive(&g_asyncProbeLock);
    while (g_asyncProbeInFlight.load(std::memory_order_acquire)) {
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs >= deadlineMs) {
            break;
        }
        const DWORD remMs = static_cast<DWORD>(deadlineMs - nowMs);
        if (!SleepConditionVariableSRW(&g_asyncProbeCv, &g_asyncProbeLock, remMs, 0u)) {
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_asyncProbeLock);
}

FsrDx12CapabilityReport ProbeFsrDx12SupportImpl(ID3D11Device* dx11Device) noexcept {
    if (dx11Device == nullptr || g_bridgeShuttingDown.load(std::memory_order_acquire)) {
        return *g_unprobedCap;
    }

    if (g_capProbed.load(std::memory_order_acquire) &&
        g_probedDevice.load(std::memory_order_acquire) == dx11Device) {
        return ReadCachedCapabilitySnapshot();
    }

    AcquireSRWLockExclusive(&g_bridge->lock);
    if (g_bridgeShuttingDown.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return *g_unprobedCap;
    }
    if (g_capProbed.load(std::memory_order_relaxed) &&
        g_probedDevice.load(std::memory_order_relaxed) == dx11Device) {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return ReadCachedCapabilitySnapshot();
    }

    FsrBridgeState& b = *g_bridge;
    FsrDx12CapabilityReport report = MakeInitialCapabilityReport("No supported FSR version found");

    IDXGIAdapter* dxgiAdapter = nullptr;
    IDXGIAdapter1* matchedAdapter = nullptr;
    DXGI_ADAPTER_DESC adapterDesc{};
    const char* errMsg = nullptr;

    if (!QueryDxgiAdapterForD3d11Device(dx11Device, adapterDesc, dxgiAdapter, matchedAdapter)) {
        SetCapReason(report, "DXGI adapter query failed");
    } else if (!LoadFidelityFxApiLocked(b, errMsg)) {
        SetCapReason(report, "%s", errMsg != nullptr ? errMsg : "amd_fidelityfx_upscaler_dx12.dll unavailable");
    } else {
        ID3D12Device* probeD3d12Dev = nullptr;
        bool ownsProbeDev = false;
        if (b.d3d11Dev == dx11Device && b.d3d12Dev != nullptr) {
            probeD3d12Dev = b.d3d12Dev;
        } else if (b.cachedProbeD3d12Dev != nullptr && b.cachedProbeD3d11Dev == dx11Device) {
            probeD3d12Dev = b.cachedProbeD3d12Dev;
        } else if (EnsureD3d12CreateLoadedLocked(b)) {
            EnableD3d12DredLocked(b);
            IUnknown* adapterForCreate = (matchedAdapter != nullptr)
                ? static_cast<IUnknown*>(matchedAdapter)
                : static_cast<IUnknown*>(dxgiAdapter);
            if (SUCCEEDED(b.pfnD3d12Create(
                    adapterForCreate,
                    D3D_FEATURE_LEVEL_12_0,
                    __uuidof(ID3D12Device),
                    reinterpret_cast<void**>(&probeD3d12Dev))) &&
                probeD3d12Dev != nullptr) {
                ownsProbeDev = true;
            } else {
                SafeRelease(probeD3d12Dev);
            }
        }

        if (probeD3d12Dev == nullptr) {
            SetCapReason(report, "D3D12CreateDevice failed");
        } else {
            TryArmAmdDriverBypassIfAmdLocked(b, adapterDesc.VendorId);

            uint64_t count = 0u;
            FfxQueryDescGetVersions qCount{};
            qCount.header.type    = kFfxApiQueryDescTypeGetVersions;
            qCount.header.pNext   = nullptr;
            qCount.createDescType = kFfxApiCreateContextDescTypeUpscale;
            qCount.device         = probeD3d12Dev;
            qCount.outputCount    = &count;
            qCount.versionIds     = nullptr;
            qCount.versionNames   = nullptr;

            uint32_t rcCount = 1u;
            {
                ScopedAmdxcBypassArm bypassArm{};
                rcCount = b.pfnQuery(nullptr, &qCount.header);
            }

            if (rcCount != 0u || count == 0u) {
                SetCapReason(report, "ffxQuery(GET_VERSIONS) returned rc=%u count=%llu",
                             rcCount, static_cast<unsigned long long>(count));
            } else {
                uint64_t queryCap = std::min<uint64_t>(count, kMaxEnumVersions);
                uint64_t versionIds[kMaxEnumVersions]{};
                const char* versionNames[kMaxEnumVersions]{};

                FfxQueryDescGetVersions qList{};
                qList.header.type    = kFfxApiQueryDescTypeGetVersions;
                qList.header.pNext   = nullptr;
                qList.createDescType = kFfxApiCreateContextDescTypeUpscale;
                qList.device         = probeD3d12Dev;
                qList.outputCount    = &queryCap;
                qList.versionIds     = versionIds;
                qList.versionNames   = versionNames;

                uint32_t rcList = 1u;
                {
                    ScopedAmdxcBypassArm bypassArm{};
                    rcList = b.pfnQuery(nullptr, &qList.header);
                }

                if (rcList != 0u || queryCap == 0u) {
                    SetCapReason(report, "ffxQuery(GET_VERSIONS list) failed (rc=%u)", rcList);
                } else {
                    uint32_t bestFsr3Minor = 0u;
                    uint32_t bestFsr3Patch = 0u;
                    uint32_t bestFsr4Minor = 0u;
                    uint32_t bestFsr4Patch = 0u;

                    for (uint64_t i = 0u; i < queryCap; ++i) {
                        const char* rawName = (versionNames[i] != nullptr) ? versionNames[i] : "";
                        uint32_t major = 0u;
                        uint32_t minor = 0u;
                        uint32_t patch = 0u;
                        ParseVersionTuple(rawName, versionIds[i], major, minor, patch);
                        log::Debug("FsrDx12Bridge: enumerated provider[%llu]: id=0x%llX name='%s' (major=%u, minor=%u, patch=%u).",
                                  static_cast<unsigned long long>(i),
                                  static_cast<unsigned long long>(versionIds[i]),
                                  rawName,
                                  major,
                                  minor,
                                  patch);

                        if (major == 3u &&
                            IsNewerVersionTuple(minor, patch, versionIds[i],
                                                report.fsr3.supported, bestFsr3Minor, bestFsr3Patch, report.fsr3.versionId)) {
                            report.fsr3.supported = true;
                            report.fsr3.versionId = versionIds[i];
                            bestFsr3Minor         = minor;
                            bestFsr3Patch         = patch;
                            FormatFsrVersionLabel(rawName, "FSR 3.1", report.fsr3.displayName);
                        } else if (major == 4u &&
                                   IsNewerVersionTuple(minor, patch, versionIds[i],
                                                       report.fsr4.supported, bestFsr4Minor, bestFsr4Patch, report.fsr4.versionId)) {
                            report.fsr4.supported = true;
                            report.fsr4.versionId = versionIds[i];
                            bestFsr4Minor         = minor;
                            bestFsr4Patch         = patch;
                            FormatFsrVersionLabel(rawName, "FSR 4", report.fsr4.displayName);
                        }
                    }

                    if (report.fsr3.supported) {
                        PublishDisplayNameLocked(g_fsr3LabelSlots, g_fsr3LabelIdx, g_fsr3DisplayName,
                                                 report.fsr3.displayName);
                    }
                    if (report.fsr4.supported) {
                        PublishDisplayNameLocked(g_fsr4LabelSlots, g_fsr4LabelIdx, g_fsr4DisplayName,
                                                 report.fsr4.displayName);
                    }

                    if (report.fsr3.supported || report.fsr4.supported) {
                        SetCapReason(report, "fsr3=%s fsr4=%s on %ls",
                                     report.fsr3.supported ? report.fsr3.displayName : "none",
                                     report.fsr4.supported ? report.fsr4.displayName : "none",
                                     adapterDesc.Description);
                    } else {
                        SetCapReason(report, "no FSR 3.x or 4.x provider matched (%llu enumerated)",
                                     static_cast<unsigned long long>(queryCap));
                    }
                }
            }

            if (ownsProbeDev && probeD3d12Dev != nullptr) {
                SafeRelease(b.cachedProbeD3d12Dev);
                b.cachedProbeD3d12Dev = probeD3d12Dev;
                b.cachedProbeD3d11Dev = dx11Device;
            }
        }
    }

    SafeRelease(matchedAdapter);
    SafeRelease(dxgiAdapter);

    AcquireSRWLockExclusive(&g_capLock);
    *g_cachedCap = report;
    ReleaseSRWLockExclusive(&g_capLock);
    PublishFsrSupportStateLocked();
    g_probedDevice.store(dx11Device, std::memory_order_release);
    g_capProbed.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_bridge->lock);

    log::Info("FsrDx12Bridge: probe complete (%s).", report.reason);
    return report;
}

DWORD WINAPI FsrProbeWorkerProc(LPVOID param) noexcept {
    auto* dev = static_cast<ID3D11Device*>(param);
    g_asyncProbeThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    if (dev != nullptr) {
        if (!g_bridgeShuttingDown.load(std::memory_order_acquire)) {
            (void)ProbeFsrDx12SupportImpl(dev);
            g_probeCompletionDirty.store(true, std::memory_order_release);
        }
        dev->Release();
    }
    AcquireSRWLockExclusive(&g_asyncProbeLock);
    g_asyncProbeThreadId.store(0u, std::memory_order_release);
    g_asyncProbeInFlight.store(false, std::memory_order_release);
    WakeAllConditionVariable(&g_asyncProbeCv);
    ReleaseSRWLockExclusive(&g_asyncProbeLock);
    return 0u;
}

FsrDx12CapabilityReport ProbeFsrDx12Support(ID3D11Device* dx11Device) noexcept {
    WaitForPendingAsyncProbe(5000u);
    return ProbeFsrDx12SupportImpl(dx11Device);
}

void StartAsyncProbeFsrDx12Support(ID3D11Device* dx11Device) noexcept {
    if (dx11Device == nullptr || g_bridgeShuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    if (g_capProbed.load(std::memory_order_acquire) &&
        g_probedDevice.load(std::memory_order_acquire) == dx11Device) {
        return;
    }

    AcquireSRWLockExclusive(&g_asyncProbeLock);
    if (g_bridgeShuttingDown.load(std::memory_order_relaxed) ||
        (g_capProbed.load(std::memory_order_relaxed) &&
         g_probedDevice.load(std::memory_order_relaxed) == dx11Device) ||
        g_asyncProbeInFlight.load(std::memory_order_relaxed)) {
        ReleaseSRWLockExclusive(&g_asyncProbeLock);
        return;
    }

    if (g_asyncProbeThread != nullptr) {
        if (WaitForSingleObject(g_asyncProbeThread, 0u) == WAIT_OBJECT_0) {
            CloseHandle(g_asyncProbeThread);
            g_asyncProbeThread = nullptr;
        } else {
            ReleaseSRWLockExclusive(&g_asyncProbeLock);
            return;
        }
    }

    dx11Device->AddRef();
    g_asyncProbeInFlight.store(true, std::memory_order_release);
    HANDLE hThread = CreateThread(nullptr, 0, &FsrProbeWorkerProc, dx11Device, 0, nullptr);
    if (hThread != nullptr) {
        g_asyncProbeThread = hThread;
        ReleaseSRWLockExclusive(&g_asyncProbeLock);
        return;
    }

    g_asyncProbeInFlight.store(false, std::memory_order_release);
    WakeAllConditionVariable(&g_asyncProbeCv);
    ReleaseSRWLockExclusive(&g_asyncProbeLock);

    (void)ProbeFsrDx12SupportImpl(dx11Device);
    g_probeCompletionDirty.store(true, std::memory_order_release);
    dx11Device->Release();
}

bool ConsumeFsrProbeCompletionDirty() noexcept {
    return g_probeCompletionDirty.exchange(false, std::memory_order_acq_rel);
}

FsrDx12CapabilityReport GetCachedFsrDx12Capability() noexcept {
    return ReadCachedCapabilitySnapshot();
}

const char* GetFsrDisplayName(AntiAliasingMode mode) noexcept {
    if (mode == AntiAliasingMode::Fsr3) {
        const char* name = g_fsr3DisplayName.load(std::memory_order_acquire);
        return (name != nullptr && name[0] != '\0') ? name : "FSR 3.1";
    }
    if (mode == AntiAliasingMode::Fsr4) {
        const char* name = g_fsr4DisplayName.load(std::memory_order_acquire);
        return (name != nullptr && name[0] != '\0') ? name : "FSR 4";
    }
    return "";
}

bool QueryFsrJitterPhaseCount(
    AntiAliasingMode mode,
    uint32_t renderWidth,
    uint32_t displayWidth,
    uint32_t& outPhaseCount) noexcept {
    outPhaseCount = 0u;
    if (!IsFidelityFxTemporalUpscaler(mode) || renderWidth == 0u || displayWidth == 0u) {
        return false;
    }
    WaitForPendingAsyncProbe(5000u);

    const uint32_t queryRenderW = (std::min)(renderWidth, displayWidth);
    uint32_t rc = 1u;
    int32_t phaseCount = 0;

    AcquireSRWLockExclusive(&g_bridge->lock);
    FsrBridgeState& b = *g_bridge;
    const uint64_t versionId = GetVersionIdForModeLocked(mode);
    if (b.bridgeDead || versionId == 0ULL || b.pfnQuery == nullptr) {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return false;
    }

    FfxQueryDescUpscaleGetJitterPhaseCount jitterQuery{};
    jitterQuery.header.type   = kFfxApiQueryDescTypeGetJitterPhaseCount;
    jitterQuery.header.pNext  = nullptr;
    jitterQuery.renderWidth   = queryRenderW;
    jitterQuery.displayWidth  = displayWidth;
    jitterQuery.outPhaseCount = &phaseCount;

    if (b.ffxContext != nullptr && b.activeVersionId == versionId) {
        ScopedAmdxcBypassArm bypassArm{};
        rc = b.pfnQuery(&b.ffxContext, &jitterQuery.header);
    } else {
        FfxOverrideVersion overrideVer{};
        overrideVer.header.type  = kFfxApiDescTypeOverrideVersion;
        overrideVer.header.pNext = nullptr;
        overrideVer.versionId    = versionId;
        jitterQuery.header.pNext = &overrideVer.header;
        ScopedAmdxcBypassArm bypassArm{};
        rc = b.pfnQuery(nullptr, &jitterQuery.header);
    }
    ReleaseSRWLockExclusive(&g_bridge->lock);

    if (rc == 0u && phaseCount > 0) {
        outPhaseCount = static_cast<uint32_t>(phaseCount);
        return true;
    }
    return false;
}

bool TryDispatchFsrDx12(
    AntiAliasingMode mode,
    const UpscalerFinalPostInput& input,
    UpscalerFinalPostOutput& output,
    bool enableSharpening,
    float sharpness,
    float cameraFovAngleVertical) noexcept {
    output = UpscalerFinalPostOutput{};

    const bool hasDepth = (input.rawDepthSrv != nullptr || input.linearDepthSrv != nullptr);
    if (g_bridgeShuttingDown.load(std::memory_order_acquire) ||
        !IsFidelityFxTemporalUpscaler(mode) ||
        input.d3dDev == nullptr || input.d3dCtx == nullptr ||
        input.srcHdrSrv == nullptr || input.mvSrv == nullptr || !hasDepth ||
        input.internalWidth < 320u || input.internalHeight < 180u ||
        input.internalWidth > input.displayWidth || input.internalHeight > input.displayHeight) {
        return false;
    }

    WaitForPendingAsyncProbe(5000u);

    if (g_bridgeShuttingDown.load(std::memory_order_acquire) || !IsFsrFamilySupported(mode)) {
        return false;
    }

    const bool wantDebugView  = g_fsrDebugViewActive.load(std::memory_order_acquire);
    const bool wantDebugViz   = (mode == AntiAliasingMode::Fsr4) && wantDebugView;
    const bool wantDebugCheck = (Config::Get().logLevel == LogLevel::Debug) || wantDebugView;

    AcquireSRWLockExclusive(&g_bridge->lock);
    if (g_bridgeShuttingDown.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return false;
    }
    FsrBridgeState& b = *g_bridge;

    auto exitLocked = [&]() noexcept -> bool {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return false;
    };
    auto failBridgeLocked = [&](const char* reason, HRESULT hr = S_OK) noexcept -> bool {
        LatchBridgeFailureLocked(b, reason, hr);
        return exitLocked();
    };
    auto failFamilyLocked = [&](const char* reason, HRESULT hr = S_OK) noexcept -> bool {
        LatchFamilyFailureLocked(b, mode, reason, hr);
        return exitLocked();
    };

    const uint64_t targetVersionId = GetVersionIdForModeLocked(mode);
    if (b.bridgeDead || targetVersionId == 0ULL) {
        return exitLocked();
    }

    if (b.d3d11Dev != nullptr && b.d3d11Dev != input.d3dDev) {
        ReleaseAllDeviceObjectsLocked(b);
    }

    if (b.cachedCtx4 == nullptr || b.cachedCtxKey != input.d3dCtx) {
        SafeRelease(b.cachedCtx4);
        b.cachedCtxKey = nullptr;
        if (FAILED(input.d3dCtx->QueryInterface(__uuidof(ID3D11DeviceContext4),
                                                reinterpret_cast<void**>(&b.cachedCtx4))) ||
            b.cachedCtx4 == nullptr) {
            SafeRelease(b.cachedCtx4);
            return failBridgeLocked("ID3D11DeviceContext4 unavailable");
        }
        b.cachedCtxKey = input.d3dCtx;
    }
    ID3D11DeviceContext4* ctx4 = b.cachedCtx4;

    if (b.d3d12Dev == nullptr) {
        if (!InitializeBridgeDeviceLocked(b, input.d3dDev)) {
            return exitLocked();
        }
    }

    bool switchedContext = false;
    if (!EnsureContextAndResourcesLocked(
            b, mode, targetVersionId,
            input.internalWidth, input.internalHeight,
            input.displayWidth, input.displayHeight,
            wantDebugViz, wantDebugCheck,
            switchedContext)) {
        return exitLocked();
    }

    // 1..3. Prep D3D11 -> DX12 queue wait -> record DX12 barriers + FfxDispatchDescUpscale.
    // Retries once with RGBA16F if the first dispatch on an R11G11B10_FLOAT context fails.
    ID3D11ShaderResourceView* depthSrv = (input.rawDepthSrv != nullptr) ? input.rawDepthSrv : input.linearDepthSrv;
    const bool depthIsRawNdc = (input.rawDepthSrv != nullptr);
    const float dtMs = MeasureQpcDeltaMs(b.lastQpc, b.hasLastQpc);
    const float clampedSharpness = std::isfinite(sharpness)
        ? std::clamp(sharpness, 0.0f, 1.0f)
        : 0.0f;
    constexpr float kDefaultFovY = 1.04719755f;
    const float safeNear = (std::isfinite(input.nearPlane) && input.nearPlane > 1e-4f)
        ? std::clamp(input.nearPlane, 1e-3f, 100.0f)
        : 0.1f;
    const float safeFar = (std::isfinite(input.farPlane) && input.farPlane > safeNear + 1.0f)
        ? std::clamp(input.farPlane, safeNear + 1.0f, 100000.0f)
        : (std::max)(safeNear + 100.0f, 1000.0f);
    const float safeFovY = (std::isfinite(cameraFovAngleVertical) &&
                            cameraFovAngleVertical >= 0.05f &&
                            cameraFovAngleVertical <= 3.05f)
        ? cameraFovAngleVertical
        : kDefaultFovY;
    const float safeJitterX = std::isfinite(input.jitterPxX)
        ? std::clamp(input.jitterPxX, -0.5f, 0.5f)
        : 0.0f;
    const float safeJitterY = std::isfinite(input.jitterPxY)
        ? std::clamp(input.jitterPxY, -0.5f, 0.5f)
        : 0.0f;

    bool dispatchEnableSharpening = enableSharpening && (clampedSharpness > 0.0f);
    const bool fuseStage24 =
        (input.stage24PreTmSrv != nullptr) &&
        (input.stage24ExpectedHdrToken == reinterpret_cast<uintptr_t>(input.srcHdrSrv));
    ID3D12Resource* activeMvD3d12    = nullptr;
    ID3D12Resource* activeReactD3d12 = nullptr;
    bool            usedSharedMv     = false;
    bool            usedSharedReact  = false;
    uint64_t        signalD3d11      = 0ULL;
    uint32_t        slot             = 0u;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ID3D12Resource* extMvD3d12 = TryOpenExternalSharedD3d12Locked(
            b, input.mvSrv, input.internalWidth, input.internalHeight, DXGI_FORMAT_R16G16_FLOAT, L"RU_FsrExtMv");
        const bool sharedMv = (extMvD3d12 != nullptr);

        ID3D12Resource* extReactD3d12 = (!fuseStage24 && input.reactiveSrv != nullptr)
            ? TryOpenExternalSharedD3d12Locked(
                b, input.reactiveSrv, input.internalWidth, input.internalHeight, DXGI_FORMAT_R8_UNORM, L"RU_FsrExtReactive")
            : nullptr;
        const bool sharedReact = (extReactD3d12 != nullptr);

        const UINT inBind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (!sharedMv && b.inMv.d3d12Res == nullptr) {
            if (!CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, input.internalWidth, input.internalHeight,
                                     DXGI_FORMAT_R16G16_FLOAT, inBind, true, false, b.inMv, L"RU_FsrInMv")) {
                return failBridgeLocked("shared MV fallback texture allocation failed");
            }
        }
        if (!sharedReact && b.inReactive.d3d12Res == nullptr) {
            if (!CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, input.internalWidth, input.internalHeight,
                                     DXGI_FORMAT_R8_UNORM, inBind, true, false, b.inReactive, L"RU_FsrInReactive")) {
                return failBridgeLocked("shared reactive fallback texture allocation failed");
            }
        }

        activeMvD3d12    = sharedMv ? extMvD3d12 : b.inMv.d3d12Res;
        activeReactD3d12 = sharedReact ? extReactD3d12 : b.inReactive.d3d12Res;
        usedSharedMv     = sharedMv;
        usedSharedReact  = sharedReact;

        if (sharedMv && !b.loggedZeroCopyMv) {
            b.loggedZeroCopyMv = true;
            log::Debug("FsrDx12Bridge: zero-copy shared MV active (%ux%u R16G16_FLOAT).",
                      input.internalWidth, input.internalHeight);
        }
        if (sharedReact && !b.loggedZeroCopyReact) {
            b.loggedZeroCopyReact = true;
            log::Debug("FsrDx12Bridge: zero-copy shared reactive mask active (%ux%u R8_UNORM).",
                      input.internalWidth, input.internalHeight);
        }
        if (fuseStage24 && !b.loggedFusedStage24) {
            b.loggedFusedStage24 = true;
            log::Debug("FsrDx12Bridge: fused Stage 24 reactive accum into CS_FsrPrep (halfRes=%d).",
                      input.stage24HalfRes ? 1 : 0);
        }

        if (!EnsureFsrPrepObjects(b.d3d11Dev, "FsrDx12Bridge", b.prep,
                                  b.useR11G11B10, sharedMv, sharedReact, depthIsRawNdc, fuseStage24)) {
            if (b.useR11G11B10 && attempt == 0) {
                b.useR11G11B10 = false;
                if (!EnsureContextAndResourcesLocked(
                        b, mode, targetVersionId,
                        input.internalWidth, input.internalHeight,
                        input.displayWidth, input.displayHeight,
                        wantDebugViz, wantDebugCheck,
                        switchedContext)) {
                    return exitLocked();
                }
                continue;
            }
            return failBridgeLocked("D3D11 prep shader compilation failed");
        }

        ID3D11UnorderedAccessView* const prepUavs[4] = {
            b.inColor.d3d11Uav,
            b.inDepth.d3d11Uav,
            sharedMv ? nullptr : b.inMv.d3d11Uav,
            sharedReact ? nullptr : b.inReactive.d3d11Uav,
        };
        DispatchFsrPrepPass(
            input.d3dCtx, b.prep,
            input.srcHdrSrv, depthSrv, depthIsRawNdc, input.mvSrv, input.reactiveSrv,
            fuseStage24 ? input.stage24PreTmSrv : nullptr, input.stage24HalfRes,
            input.internalWidth, input.internalHeight, safeNear, safeFar,
            prepUavs, b.useR11G11B10, sharedMv, sharedReact);

        signalD3d11 = ++b.fenceValue;
        HRESULT hr = ctx4->Signal(b.d3d11Fence, signalD3d11);
        if (FAILED(hr)) {
            const HRESULT hrDev = (b.d3d12Dev != nullptr) ? b.d3d12Dev->GetDeviceRemovedReason() : S_OK;
            if (FAILED(hrDev) ||
                hr == DXGI_ERROR_DEVICE_REMOVED ||
                hr == DXGI_ERROR_DEVICE_RESET ||
                hr == DXGI_ERROR_DEVICE_HUNG) {
                LogDredReportSehLocked(b, "FsrDx12Bridge::D3D11Signal", hr);
            }
            return failBridgeLocked("D3D11 fence Signal failed", hr);
        }
        // Submit the D3D11 prep + Signal before D3D12 waits on it so Signal and the post-FSR
        // D3D11 Wait are never batched in the same unflushed D3D11 command buffer.
        input.d3dCtx->Flush();

        slot = b.allocIndex % kAllocatorSlots;
        if (!WaitForD3d12FenceCpu(b, b.allocFenceValues[slot])) {
            const HRESULT hrDev = (b.d3d12Dev != nullptr) ? b.d3d12Dev->GetDeviceRemovedReason() : S_OK;
            LogDredReportSehLocked(b, "FsrDx12Bridge::FenceWaitTimeout", S_OK);
            return failBridgeLocked("D3D12 command allocator fence wait failed or timed out", hrDev);
        }

        hr = b.d3d12Queue->Wait(b.d3d12Fence, signalD3d11);
        if (FAILED(hr)) {
            LogDredReportSehLocked(b, "FsrDx12Bridge::D3D12QueueWait", hr);
            return failBridgeLocked("D3D12 queue Wait failed", hr);
        }

        ID3D12CommandAllocator* curAlloc = b.d3d12Allocs[slot];

        hr = curAlloc->Reset();
        if (SUCCEEDED(hr)) {
            hr = b.d3d12CmdList->Reset(curAlloc, nullptr);
        }
        if (FAILED(hr)) {
            LogDredReportSehLocked(b, "FsrDx12Bridge::CmdListReset", hr);
            return failBridgeLocked("D3D12 command list Reset failed", hr);
        }

        TransitionSharedInputs(b, activeMvD3d12, activeReactD3d12, true);

        const uint32_t colorFfxFmt = b.useR11G11B10
            ? kFfxSurfaceFormatR11G11B10Float
            : kFfxSurfaceFormatR16G16B16A16Float;

        FfxDispatchDescUpscale dd{};
        dd.header.type  = kFfxApiDispatchDescTypeUpscale;
        dd.header.pNext = nullptr;
        dd.commandList  = b.d3d12CmdList;
        dd.color = MakeFfxResource(
            b.inColor.d3d12Res, colorFfxFmt,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.depth = MakeFfxResource(
            b.inDepth.d3d12Res, kFfxSurfaceFormatR32Float,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.motionVectors = MakeFfxResource(
            activeMvD3d12, kFfxSurfaceFormatR16G16Float,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.reactive = MakeFfxResource(
            activeReactD3d12, kFfxSurfaceFormatR8Unorm,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.output = MakeFfxResource(
            b.outColor.d3d12Res, colorFfxFmt,
            input.displayWidth, input.displayHeight, kFfxResourceStateUnorderedAccess);

        dispatchEnableSharpening   = enableSharpening && (clampedSharpness > 0.0f);
        dd.jitterOffset.x          = -safeJitterX;
        dd.jitterOffset.y          = +safeJitterY;
        dd.motionVectorScale.x     = static_cast<float>(input.internalWidth);
        dd.motionVectorScale.y     = static_cast<float>(input.internalHeight);
        dd.renderSize.width        = input.internalWidth;
        dd.renderSize.height       = input.internalHeight;
        dd.upscaleSize.width       = input.displayWidth;
        dd.upscaleSize.height      = input.displayHeight;
        dd.enableSharpening        = dispatchEnableSharpening;
        dd.sharpness               = clampedSharpness;
        dd.frameTimeDelta          = dtMs;
        dd.preExposure             = 1.0f;
        dd.reset                   = input.historyReset || switchedContext;
        dd.cameraNear              = safeNear;
        dd.cameraFar               = safeFar;
        dd.cameraFovAngleVertical  = safeFovY;
        dd.viewSpaceToMetersFactor = 1.0f;
        dd.flags                   = wantDebugView ? kFfxUpscaleFlagDrawDebugView : 0u;

        const uint32_t rcDispatch = b.pfnDispatch(&b.ffxContext, &dd.header);
        if (rcDispatch != 0u) {
            (void)b.d3d12CmdList->Close();
            if (b.useR11G11B10 && !b.r11TestedForCtx && attempt == 0) {
                log::Warn("FsrDx12Bridge: ffxDispatch failed with R11G11B10_FLOAT (rc=%u); retrying with RGBA16F.", rcDispatch);
                b.useR11G11B10 = false;
                if (!EnsureContextAndResourcesLocked(
                        b, mode, targetVersionId,
                        input.internalWidth, input.internalHeight,
                        input.displayWidth, input.displayHeight,
                        wantDebugViz, wantDebugCheck,
                        switchedContext)) {
                    return exitLocked();
                }
                continue;
            }
            return failFamilyLocked("ffxDispatch failed", static_cast<HRESULT>(rcDispatch));
        }

        b.r11TestedForCtx = true;
        break;
    }

    TransitionSharedInputs(b, activeMvD3d12, activeReactD3d12, false);

    HRESULT hr = b.d3d12CmdList->Close();
    if (FAILED(hr)) {
        LogDredReportSehLocked(b, "FsrDx12Bridge::CmdListClose", hr);
        return failBridgeLocked("D3D12 command list Close failed", hr);
    }

    b.lastDispatch.dispatchSeq      = b.lastDispatch.dispatchSeq + 1ULL;
    b.lastDispatch.mode             = mode;
    b.lastDispatch.versionId        = targetVersionId;
    b.lastDispatch.intW             = input.internalWidth;
    b.lastDispatch.intH             = input.internalHeight;
    b.lastDispatch.dspW             = input.displayWidth;
    b.lastDispatch.dspH             = input.displayHeight;
    b.lastDispatch.useR11G11B10     = b.useR11G11B10;
    b.lastDispatch.sharedMv         = usedSharedMv;
    b.lastDispatch.sharedReact      = usedSharedReact;
    b.lastDispatch.fuseStage24      = fuseStage24;
    b.lastDispatch.depthIsRawNdc    = depthIsRawNdc;
    b.lastDispatch.enableSharpening = dispatchEnableSharpening;
    b.lastDispatch.reset            = input.historyReset || switchedContext;
    b.lastDispatch.jitterX          = safeJitterX;
    b.lastDispatch.jitterY          = safeJitterY;
    b.lastDispatch.dtMs             = dtMs;
    b.lastDispatch.nearPlane        = safeNear;
    b.lastDispatch.farPlane         = safeFar;
    b.lastDispatch.fovY             = safeFovY;
    b.lastDispatch.sharpness        = clampedSharpness;
    b.lastDispatch.flags            = wantDebugView ? kFfxUpscaleFlagDrawDebugView : 0u;
    b.lastDispatch.signalD3d11      = signalD3d11;
    b.lastDispatch.signalD3d12      = 0ULL;

    ID3D12CommandList* cmdLists[1] = { b.d3d12CmdList };
    b.d3d12Queue->ExecuteCommandLists(1u, cmdLists);

    const uint64_t signalD3d12 = ++b.fenceValue;
    hr = b.d3d12Queue->Signal(b.d3d12Fence, signalD3d12);
    if (FAILED(hr)) {
        LogDredReportSehLocked(b, "FsrDx12Bridge::D3D12QueueSignal", hr);
        return failBridgeLocked("D3D12 queue Signal failed", hr);
    }
    b.lastDispatch.signalD3d12 = signalD3d12;
    AcquireSRWLockExclusive(&g_lastDispatchLock);
    g_lastDispatchCopy = b.lastDispatch;
    ReleaseSRWLockExclusive(&g_lastDispatchLock);
    b.allocFenceValues[slot] = signalD3d12;
    b.allocIndex = (slot + 1u) % kAllocatorSlots;
    hr = ctx4->Wait(b.d3d11Fence, signalD3d12);
    if (FAILED(hr)) {
        LogDredReportSehLocked(b, "FsrDx12Bridge::D3D11Wait", hr);
        return failBridgeLocked("D3D11 context Wait failed", hr);
    }

    const HRESULT hrDev = b.d3d12Dev->GetDeviceRemovedReason();
    if (FAILED(hrDev)) {
        LogDredReportSehLocked(b, "FsrDx12Bridge::PostDispatchRemoved", hrDev);
        return failBridgeLocked("D3D12 device removed", hrDev);
    }

    b.outColor.d3d11Srv->AddRef();
    output.upscaledHdrSrv           = b.outColor.d3d11Srv;
    output.builtInSharpeningApplied = dispatchEnableSharpening;
    ReleaseSRWLockExclusive(&g_bridge->lock);
    return true;
}

void SetFsrDebugViewActive(bool active) noexcept {
    const bool prev = g_fsrDebugViewActive.exchange(active, std::memory_order_acq_rel);
    if (prev != active) {
        ru::state::NotifyPausedSceneDirty();
    }
}

bool IsFsrDebugViewActive() noexcept {
    return g_fsrDebugViewActive.load(std::memory_order_acquire);
}

void LogFsrDx12DeviceRemovedDiagnostics(const char* sourceTag, long d3d11Reason) noexcept {
    if (TryAcquireSRWLockShared(&g_bridge->lock) != 0) {
        LogDredReportSehLocked(*g_bridge, sourceTag, static_cast<HRESULT>(d3d11Reason));
        ReleaseSRWLockShared(&g_bridge->lock);
    } else if (!g_loggedDredReport.exchange(true, std::memory_order_acq_rel)) {
        LastFsrDispatchSnapshot snap{};
        AcquireSRWLockShared(&g_lastDispatchLock);
        snap = g_lastDispatchCopy;
        ReleaseSRWLockShared(&g_lastDispatchLock);
        log::Error(
            "FsrDx12Bridge [DRED] source='%s' d3d11Reason=0x%08lX (bridge lock contended; "
            "lastSeq=%llu mode=%u int=%ux%u dsp=%ux%u sig11=%llu sig12=%llu).",
            sourceTag != nullptr ? sourceTag : "<unknown>",
            static_cast<unsigned long>(d3d11Reason),
            static_cast<unsigned long long>(snap.dispatchSeq),
            static_cast<unsigned>(snap.mode),
            snap.intW,
            snap.intH,
            snap.dspW,
            snap.dspH,
            static_cast<unsigned long long>(snap.signalD3d11),
            static_cast<unsigned long long>(snap.signalD3d12));
        log::Flush();
    }
}

void ShutdownFsrDx12Bridge() noexcept {
    g_bridgeShuttingDown.store(true, std::memory_order_release);
    g_fsrDebugViewActive.store(false, std::memory_order_release);

    HANDLE hThread = nullptr;
    AcquireSRWLockExclusive(&g_asyncProbeLock);
    hThread = g_asyncProbeThread;
    g_asyncProbeThread = nullptr;
    ReleaseSRWLockExclusive(&g_asyncProbeLock);

    bool threadExited = true;
    if (hThread != nullptr) {
        threadExited = (WaitForSingleObject(hThread, 5000u) == WAIT_OBJECT_0);
        CloseHandle(hThread);
    } else {
        WaitForPendingAsyncProbe(5000u);
        threadExited = !g_asyncProbeInFlight.load(std::memory_order_acquire);
    }

    if (!threadExited) {
        log::Warn("FsrDx12Bridge: async probe worker did not exit within 5000 ms; skipping bridge teardown.");
        return;
    }

    AcquireSRWLockExclusive(&g_asyncProbeLock);
    g_asyncProbeInFlight.store(false, std::memory_order_release);
    g_asyncProbeThreadId.store(0u, std::memory_order_release);
    WakeAllConditionVariable(&g_asyncProbeCv);
    ReleaseSRWLockExclusive(&g_asyncProbeLock);
    g_probeCompletionDirty.store(false, std::memory_order_release);

    AcquireSRWLockExclusive(&g_bridge->lock);
    ReleaseAllDeviceObjectsLocked(*g_bridge);
    g_bridge->pfnCreateContext  = nullptr;
    g_bridge->pfnDestroyContext = nullptr;
    g_bridge->pfnConfigure      = nullptr;
    g_bridge->pfnQuery          = nullptr;
    g_bridge->pfnDispatch       = nullptr;
    g_bridge->pfnD3d12GetInterface = nullptr;
    g_bridge->bridgeDead        = false;
    g_bridge->loggedDeviceFail  = false;
    g_bridge->dredAttempted     = false;
    g_bridge->dredEnabled       = false;
    g_bridge->lastDispatch      = LastFsrDispatchSnapshot{};
    AcquireSRWLockExclusive(&g_lastDispatchLock);
    g_lastDispatchCopy = LastFsrDispatchSnapshot{};
    ReleaseSRWLockExclusive(&g_lastDispatchLock);
    g_loggedDredReport.store(false, std::memory_order_release);
    g_bridgeFailed.store(false, std::memory_order_release);
    g_fsr3Failed.store(false, std::memory_order_release);
    g_fsr4Failed.store(false, std::memory_order_release);
    g_capProbed.store(false, std::memory_order_release);
    g_probedDevice.store(nullptr, std::memory_order_release);
    PublishFsrSupportStateLocked();
    ResetAmdxcVerifyBypassLocked();
    ReleaseSRWLockExclusive(&g_bridge->lock);
}

} // namespace ru::display
