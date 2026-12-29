// SPDX-License-Identifier: MIT
#include "display/rhi/D3d11Helpers.h"

#include "core/Callbacks.h"
#include "core/Logger.h"
#include "core/NoDestruct.h"
#include "shaders/CommonShaders.h"

#include <windows.h>

#include <cmath>
#include <cstring>

namespace ru::display {

namespace {

template <typename ShaderT, typename CreateFn>
bool CreateShaderImpl(
    ID3D11Device* dev,
    const char* logTag,
    const char* debugName,
    ShaderBytecode bytecode,
    ShaderT*& outShader,
    CreateFn&& createFn) noexcept {
    outShader = nullptr;
    if (dev == nullptr || !bytecode.Valid()) {
        return false;
    }
    const HRESULT hr = createFn(dev, bytecode.data, bytecode.size, &outShader);
    if (FAILED(hr) || outShader == nullptr) {
        SafeRelease(outShader);
        log::Error("%s: failed to create shader '%s' (hr=0x%08lX).",
                   logTag != nullptr ? logTag : "D3d11Helpers",
                   debugName != nullptr ? debugName : "<unnamed>",
                   static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool CreateTex2dWithFlags(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    UINT bindFlags,
    ID3D11Texture2D*& outTex) noexcept {
    outTex = nullptr;
    if (dev == nullptr || width == 0u || height == 0u) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = format;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = bindFlags;
    return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &outTex)) && (outTex != nullptr);
}

} // namespace

bool CreateVertexShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* debugName,
    ShaderBytecode bytecode,
    ID3D11VertexShader*& outVs) noexcept {
    return CreateShaderImpl(
        dev, logTag, debugName, bytecode, outVs,
        [](ID3D11Device* d, const void* bc, SIZE_T sz, ID3D11VertexShader** out) {
            return d->CreateVertexShader(bc, sz, nullptr, out);
        });
}

bool CreatePixelShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* debugName,
    ShaderBytecode bytecode,
    ID3D11PixelShader*& outPs) noexcept {
    return CreateShaderImpl(
        dev, logTag, debugName, bytecode, outPs,
        [](ID3D11Device* d, const void* bc, SIZE_T sz, ID3D11PixelShader** out) {
            return d->CreatePixelShader(bc, sz, nullptr, out);
        });
}

bool CreateComputeShader(
    ID3D11Device* dev,
    const char* logTag,
    const char* debugName,
    ShaderBytecode bytecode,
    ID3D11ComputeShader*& outCs) noexcept {
    return CreateShaderImpl(
        dev, logTag, debugName, bytecode, outCs,
        [](ID3D11Device* d, const void* bc, SIZE_T sz, ID3D11ComputeShader** out) {
            return d->CreateComputeShader(bc, sz, nullptr, out);
        });
}

bool CreateDynamicConstantBuffer(
    ID3D11Device* dev,
    uint32_t byteWidth,
    ID3D11Buffer*& outBuf) noexcept {
    outBuf = nullptr;
    if (dev == nullptr || byteWidth == 0u) {
        return false;
    }
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth      = (byteWidth + 15u) & ~15u;
    desc.Usage          = D3D11_USAGE_DYNAMIC;
    desc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&desc, nullptr, &outBuf)) && (outBuf != nullptr);
}

bool CreateTex2dRtSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11RenderTargetView*& outRtv,
    ID3D11ShaderResourceView*& outSrv,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* srvDesc) noexcept {
    outRtv = nullptr;
    outSrv = nullptr;
    if (!CreateTex2dWithFlags(dev, width, height, format, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, outTex) ||
        FAILED(dev->CreateRenderTargetView(outTex, nullptr, &outRtv)) ||
        FAILED(dev->CreateShaderResourceView(outTex, srvDesc, &outSrv))) {
        SafeRelease(outSrv);
        SafeRelease(outRtv);
        SafeRelease(outTex);
        return false;
    }
    return true;
}

bool CreateTex2dUavSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11UnorderedAccessView*& outUav,
    ID3D11ShaderResourceView*& outSrv,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* srvDesc,
    const D3D11_UNORDERED_ACCESS_VIEW_DESC* uavDesc) noexcept {
    outUav = nullptr;
    outSrv = nullptr;
    if (!CreateTex2dWithFlags(dev, width, height, format, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, outTex) ||
        FAILED(dev->CreateUnorderedAccessView(outTex, uavDesc, &outUav)) ||
        FAILED(dev->CreateShaderResourceView(outTex, srvDesc, &outSrv))) {
        SafeRelease(outSrv);
        SafeRelease(outUav);
        SafeRelease(outTex);
        return false;
    }
    return true;
}

bool CreateTex2dSrv(
    ID3D11Device* dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ID3D11Texture2D*& outTex,
    ID3D11ShaderResourceView*& outSrv) noexcept {
    outSrv = nullptr;
    if (!CreateTex2dWithFlags(dev, width, height, format, D3D11_BIND_SHADER_RESOURCE, outTex) ||
        FAILED(dev->CreateShaderResourceView(outTex, nullptr, &outSrv))) {
        SafeRelease(outSrv);
        SafeRelease(outTex);
        return false;
    }
    return true;
}

bool QueryTexture2DDesc(ID3D11Resource* res, D3D11_TEXTURE2D_DESC& outDesc) noexcept {
    outDesc = D3D11_TEXTURE2D_DESC{};
    if (res == nullptr) {
        return false;
    }
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        return false;
    }
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) || tex == nullptr) {
        SafeRelease(tex);
        return false;
    }
    tex->GetDesc(&outDesc);
    tex->Release();
    return true;
}

bool QueryViewTexture2DDesc(ID3D11View* view, D3D11_TEXTURE2D_DESC& outDesc) noexcept {
    outDesc = D3D11_TEXTURE2D_DESC{};
    if (view == nullptr) {
        return false;
    }
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (res == nullptr) {
        return false;
    }
    const bool ok = QueryTexture2DDesc(res, outDesc);
    res->Release();
    return ok;
}

bool CreateStructuredBuffer(
    ID3D11Device* dev,
    uint32_t elemStride,
    uint32_t elemCount,
    bool withUav,
    bool withSrv,
    ID3D11Buffer*& outBuf,
    ID3D11UnorderedAccessView** outUav,
    ID3D11ShaderResourceView** outSrv) noexcept {
    outBuf = nullptr;
    if (outUav != nullptr) {
        *outUav = nullptr;
    }
    if (outSrv != nullptr) {
        *outSrv = nullptr;
    }
    if (dev == nullptr || elemStride == 0u || elemCount == 0u) {
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth           = elemStride * elemCount;
    bd.Usage               = D3D11_USAGE_DEFAULT;
    bd.BindFlags           = (withSrv ? D3D11_BIND_SHADER_RESOURCE : 0u) |
                             (withUav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    bd.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = elemStride;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &outBuf)) || outBuf == nullptr) {
        return false;
    }
    if (withUav && outUav != nullptr) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format              = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements  = elemCount;
        if (FAILED(dev->CreateUnorderedAccessView(outBuf, &ud, outUav)) || *outUav == nullptr) {
            SafeRelease(outBuf);
            return false;
        }
    }
    if (withSrv && outSrv != nullptr) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format              = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension       = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements  = elemCount;
        if (FAILED(dev->CreateShaderResourceView(outBuf, &sd, outSrv)) || *outSrv == nullptr) {
            if (outUav != nullptr) {
                SafeRelease(*outUav);
            }
            SafeRelease(outBuf);
            return false;
        }
    }
    return true;
}

bool CreateIndirectArgsBuffer(
    ID3D11Device* dev,
    uint32_t uintCount,
    const uint32_t* initialData,
    ID3D11Buffer*& outBuf,
    ID3D11UnorderedAccessView** outUav) noexcept {
    outBuf = nullptr;
    if (outUav != nullptr) {
        *outUav = nullptr;
    }
    if (dev == nullptr || uintCount == 0u) {
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = uintCount * sizeof(uint32_t);
    bd.Usage     = D3D11_USAGE_DEFAULT;
    bd.BindFlags = (outUav != nullptr) ? D3D11_BIND_UNORDERED_ACCESS : 0u;
    bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = initialData;
    if (FAILED(dev->CreateBuffer(&bd, initialData ? &init : nullptr, &outBuf)) || outBuf == nullptr) {
        return false;
    }
    if (outUav != nullptr) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format             = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension      = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = uintCount;
        if (FAILED(dev->CreateUnorderedAccessView(outBuf, &ud, outUav)) || *outUav == nullptr) {
            SafeRelease(outBuf);
            return false;
        }
    }
    return true;
}

bool CreateStagingBuffer(
    ID3D11Device* dev,
    uint32_t byteWidth,
    ID3D11Buffer*& outBuf) noexcept {
    outBuf = nullptr;
    if (dev == nullptr || byteWidth == 0u) {
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth      = byteWidth;
    bd.Usage          = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &outBuf)) && (outBuf != nullptr);
}

bool CreateSampler(
    ID3D11Device* dev,
    bool linear,
    D3D11_TEXTURE_ADDRESS_MODE addressMode,
    ID3D11SamplerState*& outSamp) noexcept {
    outSamp = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = addressMode;
    sd.AddressV       = addressMode;
    sd.AddressW       = addressMode;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    return SUCCEEDED(dev->CreateSamplerState(&sd, &outSamp)) && (outSamp != nullptr);
}

bool CreateClampSampler(
    ID3D11Device* dev,
    bool linear,
    ID3D11SamplerState*& outSamp) noexcept {
    return CreateSampler(dev, linear, D3D11_TEXTURE_ADDRESS_CLAMP, outSamp);
}

bool CreateDepthStencilState(
    ID3D11Device* dev,
    bool depthEnable,
    D3D11_DEPTH_WRITE_MASK writeMask,
    D3D11_COMPARISON_FUNC func,
    ID3D11DepthStencilState*& outDss) noexcept {
    outDss = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable    = depthEnable ? TRUE : FALSE;
    dd.DepthWriteMask = writeMask;
    dd.DepthFunc      = func;
    return SUCCEEDED(dev->CreateDepthStencilState(&dd, &outDss)) && (outDss != nullptr);
}

bool CreateOpaqueBlendState(
    ID3D11Device* dev,
    ID3D11BlendState*& outBs,
    uint32_t rtCount) noexcept {
    outBs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_BLEND_DESC bd{};
    const uint32_t count = (rtCount > 8u) ? 8u : rtCount;
    for (uint32_t i = 0u; i < count; ++i) {
        bd.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    }
    return SUCCEEDED(dev->CreateBlendState(&bd, &outBs)) && (outBs != nullptr);
}

bool CreateCullNoneRasterizerState(
    ID3D11Device* dev,
    bool depthClipEnable,
    ID3D11RasterizerState*& outRs,
    int depthBias,
    float depthBiasClamp,
    float slopeScaledDepthBias) noexcept {
    outRs = nullptr;
    if (dev == nullptr) {
        return false;
    }
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode             = D3D11_FILL_SOLID;
    rd.CullMode             = D3D11_CULL_NONE;
    rd.DepthBias            = depthBias;
    rd.DepthBiasClamp       = depthBiasClamp;
    rd.SlopeScaledDepthBias = slopeScaledDepthBias;
    rd.DepthClipEnable      = depthClipEnable ? TRUE : FALSE;
    return SUCCEEDED(dev->CreateRasterizerState(&rd, &outRs)) && (outRs != nullptr);
}

bool FullscreenPassStates::Create(ID3D11Device* dev, bool depthClipEnable) noexcept {
    Release();
    if (!CreateCullNoneRasterizerState(dev, depthClipEnable, rs) ||
        !CreateDepthStencilState(dev, false, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS, dss) ||
        !CreateOpaqueBlendState(dev, bs, 1u)) {
        Release();
        return false;
    }
    return true;
}

void FullscreenPassStates::Release() noexcept {
    SafeRelease(bs);
    SafeRelease(dss);
    SafeRelease(rs);
}

void MulMat4d(const double A[4][4], const double B[4][4], double C[4][4]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            C[r][c] = A[r][0] * B[0][c] +
                      A[r][1] * B[1][c] +
                      A[r][2] * B[2][c] +
                      A[r][3] * B[3][c];
        }
    }
}

bool InvertMat4d(const double inM[4][4], double outInv[4][4]) noexcept {
    double aug[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            aug[r][c]     = inM[r][c];
            aug[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }

    for (int col = 0; col < 4; ++col) {
        int pivotRow = col;
        double maxAbs = std::fabs(aug[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            const double v = std::fabs(aug[r][col]);
            if (v > maxAbs) {
                maxAbs = v;
                pivotRow = r;
            }
        }
        if (!(maxAbs > 1e-12) || !std::isfinite(maxAbs)) {
            return false;
        }
        if (pivotRow != col) {
            for (int c = 0; c < 8; ++c) {
                std::swap(aug[col][c], aug[pivotRow][c]);
            }
        }
        const double invPivot = 1.0 / aug[col][col];
        for (int c = 0; c < 8; ++c) {
            aug[col][c] *= invPivot;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == col) {
                continue;
            }
            const double factor = aug[r][col];
            if (factor != 0.0) {
                for (int c = 0; c < 8; ++c) {
                    aug[r][c] -= factor * aug[col][c];
                }
            }
        }
    }

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (!std::isfinite(aug[r][c + 4])) {
                return false;
            }
            outInv[r][c] = aug[r][c + 4];
        }
    }
    return true;
}

void BakeUvToPrevReprojRows(
    const double currToPrev[4][4],
    float outX[4],
    float outY[4],
    float outZ[4],
    float outW[4]) noexcept {
    static constexpr double kUvToNdc[4][4] = {
        { 2.0,  0.0, 0.0, 0.0},
        { 0.0, -2.0, 0.0, 0.0},
        { 0.0,  0.0, 1.0, 0.0},
        {-1.0,  1.0, 0.0, 1.0},
    };
    static constexpr double kClipToUvW[4][4] = {
        {0.5,  0.0, 0.0, 0.0},
        {0.0, -0.5, 0.0, 0.0},
        {0.0,  0.0, 0.0, 0.0},
        {0.5,  0.5, 1.0, 0.0},
    };
    double uvTmp[4][4]{};
    double uvToPrev[4][4]{};
    MulMat4d(kUvToNdc, currToPrev, uvTmp);
    MulMat4d(uvTmp, kClipToUvW, uvToPrev);
    for (int c = 0; c < 3; ++c) {
        outX[c] = static_cast<float>(uvToPrev[0][c]);
        outY[c] = static_cast<float>(uvToPrev[1][c]);
        outZ[c] = static_cast<float>(uvToPrev[2][c]);
        outW[c] = static_cast<float>(uvToPrev[3][c]);
    }
    outX[3] = 0.0f;
    outY[3] = 0.0f;
    outZ[3] = 0.0f;
    outW[3] = 0.0f;
}

namespace {

struct SharedBlitResources {
    SRWLOCK              lock          = SRWLOCK_INIT;
    ID3D11Device*        dev           = nullptr;
    ID3D11VertexShader*  vs            = nullptr;
    ID3D11PixelShader*   psCopy        = nullptr;
    ID3D11SamplerState*  sampLinear    = nullptr;
    FullscreenPassStates passStates{};
    bool                 compileFailed = false;
    bool                 cleanExitReg  = false;
};

ru::NoDestruct<SharedBlitResources> g_sharedBlit{};
std::atomic<bool>                   g_sharedBlitShuttingDown{false};

void ReleaseSharedBlitLocked(SharedBlitResources& r) noexcept {
    r.passStates.Release();
    SafeRelease(r.sampLinear);
    SafeRelease(r.psCopy);
    SafeRelease(r.vs);
    SafeRelease(r.dev);
    r.compileFailed = false;
}

void ShutdownSharedBlit() noexcept {
    g_sharedBlitShuttingDown.store(true, std::memory_order_release);
    AcquireSRWLockExclusive(&g_sharedBlit->lock);
    ReleaseSharedBlitLocked(*g_sharedBlit);
    ReleaseSRWLockExclusive(&g_sharedBlit->lock);
}

bool EnsureSharedBlitLocked(ID3D11Device* dev, SharedBlitResources& r) noexcept {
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

    ReleaseSharedBlitLocked(r);
    dev->AddRef();
    r.dev = dev;

    if (!CreateVertexShader(dev, "D3d11Helpers", "VS_FullscreenTriangleUv", shaders::kFullscreenTriangleUvVs, r.vs) ||
        !CreatePixelShader(dev, "D3d11Helpers", "PS_Copy", shaders::kBlitCopyPs, r.psCopy) ||
        !CreateClampSampler(dev, true, r.sampLinear) ||
        !r.passStates.Create(dev, false)) {
        ReleaseSharedBlitLocked(r);
        r.dev = dev;
        dev->AddRef();
        r.compileFailed = true;
        return false;
    }

    if (!r.cleanExitReg) {
        r.cleanExitReg = true;
        ru::events::RegisterOnCleanExit(&ShutdownSharedBlit);
    }
    return true;
}

} // namespace

bool BlitDisplayTexture(
    ID3D11DeviceContext* d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView* dstRtv,
    uint32_t width,
    uint32_t height) noexcept {
    if (g_sharedBlitShuttingDown.load(std::memory_order_acquire) ||
        d3dCtx == nullptr || srcSrv == nullptr || dstRtv == nullptr) {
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

    if (srcRes == dstRes) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return true;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    D3D11_TEXTURE2D_DESC dstDesc{};
    const bool gotSrc2d = QueryTexture2DDesc(srcRes, srcDesc);
    const bool gotDst2d = QueryTexture2DDesc(dstRes, dstDesc);

    if (gotSrc2d && gotDst2d && CanCopyTexture2D(srcDesc, dstDesc)) {
        CopyResourceWithOmUnbind<3u>(d3dCtx, dstRes, srcRes);
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return true;
    }

    const uint32_t vpW = (gotDst2d && dstDesc.Width >= 16u && dstDesc.Height >= 16u) ? dstDesc.Width : width;
    const uint32_t vpH = (gotDst2d && dstDesc.Width >= 16u && dstDesc.Height >= 16u) ? dstDesc.Height : height;
    if (vpW < 16u || vpH < 16u) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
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
        AcquireSRWLockExclusive(&g_sharedBlit->lock);
        if (!g_sharedBlitShuttingDown.load(std::memory_order_acquire)) {
            shadersReady = EnsureSharedBlitLocked(dev, *g_sharedBlit);
            if (shadersReady) {
                vs      = g_sharedBlit->vs;
                ps      = g_sharedBlit->psCopy;
                sampLin = g_sharedBlit->sampLinear;
                rs      = g_sharedBlit->passStates.rs;
                dss     = g_sharedBlit->passStates.dss;
                bs      = g_sharedBlit->passStates.bs;

                vs->AddRef();
                ps->AddRef();
                sampLin->AddRef();
                rs->AddRef();
                dss->AddRef();
                bs->AddRef();
            }
        }
        ReleaseSRWLockExclusive(&g_sharedBlit->lock);
    }
    SafeRelease(dev);
    if (!shadersReady) {
        SafeRelease(srcRes);
        SafeRelease(dstRes);
        return false;
    }

    SavedGraphicsState<3u, 1u, 1u, 0u> saved{};
    saved.Save(d3dCtx);

    const D3D11_VIEWPORT vp = MakeViewport(vpW, vpH);
    ID3D11RenderTargetView* const nullRtvs[3]{};
    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->OMSetRenderTargets(3u, nullRtvs, nullptr);
    d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);

    d3dCtx->OMSetRenderTargets(1u, &dstRtv, nullptr);
    d3dCtx->RSSetViewports(1u, &vp);
    BeginFullscreenPipeline(d3dCtx, vs, rs, dss, bs);
    d3dCtx->PSSetShader(ps, nullptr, 0u);
    d3dCtx->PSSetSamplers(0u, 1u, &sampLin);
    d3dCtx->PSSetShaderResources(0u, 1u, &srcSrv);
    d3dCtx->Draw(3u, 0u);
    d3dCtx->PSSetShaderResources(0u, 1u, &nullSrv);
    d3dCtx->OMSetRenderTargets(3u, nullRtvs, nullptr);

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

} // namespace ru::display
