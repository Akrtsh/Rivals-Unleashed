// SPDX-License-Identifier: MIT
#pragma once

#include "display/temporal/TemporalState.h"
#include "display/rhi/UpscalerTypes.h"

#include <cstdint>

struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace ru::display {

// Subsystem lifecycle (hooks WorldRenderer::drawRootView / PostProcessSystem::drawFinalPost).
void InitTemporalAa() noexcept;

// Display-resolution FinalPost status and LDR target queries (consumed by ResampleFix & PhotoModeCapture).
bool HasViewProducedDisplayResInFinalPost(uint32_t viewIndex = 0u) noexcept;
bool GetUpscaledDisplayLdrInfo(
    uint32_t viewIndex,
    ID3D11ShaderResourceView** outSrv,
    ID3D11Texture2D** outTex,
    uint32_t& outWidth,
    uint32_t& outHeight) noexcept;

// Single-owner hook delegation seam between TemporalAa (0x1406DF0C0 / 0x1405C38C0) and Upscaler.
void RegisterUpscalerDelegate(const UpscalerDelegate* delegate) noexcept;

} // namespace ru::display
