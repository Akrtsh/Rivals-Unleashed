// SPDX-License-Identifier: MIT
#pragma once

#include "core/SehMemory.h"

#include <cstddef>
#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11ShaderResourceView;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;

namespace ru::frostbite::render {

// Verified NFS14.exe v1.4.0.0 x64 Frostbite DX11 / WorldRenderer layout constants.
inline constexpr uintptr_t kAddrRenderViewSetViewportOffset = 0x1405AF660ULL;
inline constexpr uintptr_t kAddrRenderViewUpdateMatrices    = 0x1405B22C0ULL;
inline constexpr uintptr_t kAddrDrawFinalPostBegin          = 0x1405C38C0ULL;
inline constexpr uintptr_t kAddrDrawFinalPostEnd            = 0x1405C5513ULL;
inline constexpr uintptr_t kAddrDrawTonemapBegin            = 0x1405CE8B0ULL;
inline constexpr uintptr_t kAddrDrawTonemapEnd              = 0x1405CF21AULL;
inline constexpr uintptr_t kAddrPresentScreensBegin         = 0x1405EC9D0ULL;
inline constexpr uintptr_t kAddrPresentScreensEnd           = 0x1405ECFA2ULL;
inline constexpr uintptr_t kAddrPrepareViewBegin            = 0x1406CA210ULL;
inline constexpr uintptr_t kAddrPrepareViewEnd              = 0x1406CD418ULL;
inline constexpr uintptr_t kAddrDrawRootViewBegin           = 0x1406DF0C0ULL;
inline constexpr uintptr_t kAddrDrawRootViewEnd             = 0x1406E2B9CULL;
inline constexpr uintptr_t kAddrBuildDrawPassesBegin        = 0x1406ED890ULL;
inline constexpr uintptr_t kAddrBuildDrawPassesEnd          = 0x1406F11C6ULL;
inline constexpr uint8_t   kSigRenderViewSetViewportOffset[37] = {
    0xF3, 0x0F, 0x10, 0x02, 0x0F, 0x2E, 0x41, 0x40,
    0x75, 0x0B, 0xF3, 0x0F, 0x10, 0x42, 0x04, 0x0F,
    0x2E, 0x41, 0x44, 0x74, 0x0E, 0x48, 0x8B, 0x02,
    0x83, 0x89, 0x90, 0x00, 0x00, 0x00, 0x09, 0x48,
    0x89, 0x41, 0x40, 0xF3, 0xC3,
};
inline constexpr uint8_t   kSigRenderViewUpdateMatrices[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B,
};

inline constexpr uintptr_t kVtblDx11RenderTarget  = 0x1414E50A0ULL;
inline constexpr uintptr_t kVtblDxRenderTargetSet = 0x1414E5110ULL;
inline constexpr size_t    kMaxViews              = 2u;

// Dx11RenderContext / Dx11Texture / Dx11RenderTarget offsets.
inline constexpr size_t kOffDx11CtxD3dContext     = 0x0018ULL;
inline constexpr size_t kOffDx11CtxCurrentRt      = 0x0028ULL;
inline constexpr size_t kOffDx11CtxCachedPS       = 0x1D00ULL;
inline constexpr size_t kOffDx11CtxCachedCS       = 0x1D18ULL;
inline constexpr size_t kOffDx11TextureD3dRes     = 0x0098ULL;
inline constexpr size_t kOffDx11TextureSrvLinear  = 0x00A8ULL;
inline constexpr size_t kOffDx11TextureSrv        = 0x00B0ULL;
inline constexpr size_t kOffDx11RtRtv0            = 0x0028ULL;
inline constexpr size_t kOffDx11RtDsv             = 0x0068ULL;

// WorldRenderer / WorldRendererSettings / WorldRendererView / RenderView / PostProcessDrawContext offsets.
inline constexpr size_t kOffWorldRendererSettings     = 0x000C8ULL;
inline constexpr size_t kOffWorldRendererFrameCount   = 0x00200ULL;
inline constexpr size_t kOffWorldRendererDeltaTime    = 0x00204ULL;
inline constexpr size_t kOffWorldRendererGpuFrameIdx  = 0x00244ULL;
inline constexpr size_t kOffWorldRendererSunDir       = 0x313F0ULL;
inline constexpr size_t kOffWrsMotionBlurEnable       = 0x00106ULL;
inline constexpr size_t kOffWrsReadOnlyDepthEnable    = 0x00115ULL;
inline constexpr size_t kOffWrsMotionBlurMaxFrameTime = 0x00094ULL;
inline constexpr size_t kOffShaderSysMipmapBias       = 0x00034ULL;
inline constexpr size_t kOffViewDepthTexReadOnly      = 0x000E8ULL;
inline constexpr size_t kOffViewHdr0Tex               = 0x00108ULL;
inline constexpr size_t kOffViewGBuffer0Tex           = 0x00150ULL;
inline constexpr size_t kOffViewDepthTexFallback      = 0x00508ULL;
inline constexpr size_t kOffViewLinearDepthTex        = 0x00518ULL;
inline constexpr size_t kOffViewIndex                 = 0x00560ULL;
inline constexpr size_t kOffViewWorldViewMode         = 0x00588ULL;
inline constexpr size_t kOffViewCurrRenderView        = 0x005D0ULL;
inline constexpr size_t kOffViewPrevRenderView        = 0x00EF0ULL;
inline constexpr size_t kOffViewIsCameraCut           = 0x01810ULL;
inline constexpr size_t kOffViewVemMotionBlurEnable   = 0x324F4ULL;
inline constexpr size_t kOffViewMotionBlurEnabled     = 0x3279FULL;
inline constexpr size_t kOffViewSpriteDofEnabled      = 0x327A0ULL;
inline constexpr size_t kOffViewInternalWidth         = 0x329B0ULL;
inline constexpr size_t kOffViewInternalHeight        = 0x329B4ULL;
inline constexpr size_t kOffViewOutputRenderTarget    = 0x329C0ULL;
inline constexpr size_t kOffViewOutputViewport        = 0x329D0ULL;
inline constexpr size_t kOffRenderViewViewportOff     = 0x00040ULL;
inline constexpr size_t kOffRenderViewProjType        = 0x00060ULL;
inline constexpr size_t kOffRenderViewNearPlane       = 0x0006CULL;
inline constexpr size_t kOffRenderViewDirtyFlags      = 0x00090ULL;
inline constexpr size_t kOffRenderViewProjMatrix      = 0x002D0ULL;
inline constexpr size_t kOffPpDrawCtxRenderContext    = 0x00030ULL;
inline constexpr size_t kOffFinalPostSrcHdrTex        = 0x00030ULL;
inline constexpr size_t kOffDrawViewOutFgTransparent  = 0x000F0ULL;
inline constexpr size_t kOffDispatchListChunkCount    = 0x00128ULL;
inline constexpr size_t kOffDispatchListChunksPtr     = 0x00130ULL;

// SEH-guarded Frostbite DX11 object accessors shared across display passes and Photo Mode.
inline ID3D11DeviceContext* ReadDx11DeviceContext(uintptr_t renderCtxAddr) noexcept {
    uintptr_t ptr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(renderCtxAddr) ||
        !ru::seh::SafeReadPtr(renderCtxAddr + kOffDx11CtxD3dContext, ptr) ||
        !ru::seh::IsPlausibleUserPtr(ptr)) {
        return nullptr;
    }
    return reinterpret_cast<ID3D11DeviceContext*>(ptr);
}

inline ID3D11ShaderResourceView* ReadDx11TextureSrv(uintptr_t dx11TexAddr, bool linear = false) noexcept {
    uintptr_t ptr = 0u;
    const size_t off = linear ? kOffDx11TextureSrvLinear : kOffDx11TextureSrv;
    if (!ru::seh::IsPlausibleUserPtr(dx11TexAddr) ||
        !ru::seh::SafeReadPtr(dx11TexAddr + off, ptr) ||
        !ru::seh::IsPlausibleUserPtr(ptr)) {
        return nullptr;
    }
    return reinterpret_cast<ID3D11ShaderResourceView*>(ptr);
}

inline ID3D11Resource* ReadDx11TextureResource(uintptr_t dx11TexAddr) noexcept {
    uintptr_t ptr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(dx11TexAddr) ||
        !ru::seh::SafeReadPtr(dx11TexAddr + kOffDx11TextureD3dRes, ptr) ||
        !ru::seh::IsPlausibleUserPtr(ptr)) {
        return nullptr;
    }
    return reinterpret_cast<ID3D11Resource*>(ptr);
}

inline ID3D11RenderTargetView* ReadDx11RtRtv0(uintptr_t dx11RtAddr) noexcept {
    uintptr_t ptr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(dx11RtAddr) ||
        !ru::seh::SafeReadPtr(dx11RtAddr + kOffDx11RtRtv0, ptr) ||
        !ru::seh::IsPlausibleUserPtr(ptr)) {
        return nullptr;
    }
    return reinterpret_cast<ID3D11RenderTargetView*>(ptr);
}

inline ID3D11DepthStencilView* ReadDx11RtDsv(uintptr_t dx11RtAddr) noexcept {
    uintptr_t ptr = 0u;
    if (!ru::seh::IsPlausibleUserPtr(dx11RtAddr) ||
        !ru::seh::SafeReadPtr(dx11RtAddr + kOffDx11RtDsv, ptr) ||
        !ru::seh::IsPlausibleUserPtr(ptr)) {
        return nullptr;
    }
    return reinterpret_cast<ID3D11DepthStencilView*>(ptr);
}

} // namespace ru::frostbite::render
