// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace ru::frostbite::render {

// Verified NFS14.exe v1.4.0.0 x64 Frostbite DX11 / WorldRenderer layout constants.
inline constexpr uintptr_t kAddrRenderViewSetViewportOffset = 0x1405AF660ULL;
inline constexpr uint8_t   kSigRenderViewSetViewportOffset[37] = {
    0xF3, 0x0F, 0x10, 0x02, 0x0F, 0x2E, 0x41, 0x40,
    0x75, 0x0B, 0xF3, 0x0F, 0x10, 0x42, 0x04, 0x0F,
    0x2E, 0x41, 0x44, 0x74, 0x0E, 0x48, 0x8B, 0x02,
    0x83, 0x89, 0x90, 0x00, 0x00, 0x00, 0x09, 0x48,
    0x89, 0x41, 0x40, 0xF3, 0xC3,
};

inline constexpr uintptr_t kVtblDx11RenderTarget  = 0x1414E50A0ULL;
inline constexpr uintptr_t kVtblDxRenderTargetSet = 0x1414E5110ULL;

// Dx11RenderDevice screen table (+0x30 count, +0x38 base pointer, stride 0xF0).
inline constexpr size_t kOffDx11DeviceScreenCount = 0x0030ULL;
inline constexpr size_t kOffDx11DeviceScreens     = 0x0038ULL;
inline constexpr size_t kStrideDx11Screen         = 0x00F0ULL;
inline constexpr size_t kOffDx11ScreenFullscreen  = 0x0014ULL;
inline constexpr size_t kOffDx11ScreenNeedResize  = 0x001AULL;
inline constexpr size_t kOffDx11ScreenWidth       = 0x0020ULL;
inline constexpr size_t kOffDx11ScreenHeight      = 0x0024ULL;
inline constexpr size_t kOffDx11ScreenSwapChain   = 0x00B0ULL;

// Dx11RenderContext / Dx11Texture / Dx11RenderTarget offsets.
inline constexpr size_t kOffDx11CtxD3dContext     = 0x0018ULL;
inline constexpr size_t kOffDx11TextureD3dRes     = 0x0098ULL;
inline constexpr size_t kOffDx11TextureSrvLinear  = 0x00A8ULL;
inline constexpr size_t kOffDx11TextureSrv        = 0x00B0ULL;
inline constexpr size_t kOffDx11RtRtv0            = 0x0028ULL;
inline constexpr size_t kOffDx11RtDsv             = 0x0068ULL;

// WorldRendererView / RenderView offsets.
inline constexpr size_t kOffViewIndex             = 0x00560ULL;
inline constexpr size_t kOffViewInternalWidth     = 0x329B0ULL;
inline constexpr size_t kOffViewInternalHeight    = 0x329B4ULL;
inline constexpr size_t kOffRenderViewViewportOff = 0x0040ULL;

} // namespace ru::frostbite::render
