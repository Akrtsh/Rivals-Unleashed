// SPDX-License-Identifier: MIT
#pragma once

#include "display/UpscalerTypes.h"

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace ru::display {

enum class TemporalAaKind : uint8_t {
    Off     = 0,
    SmaaT2x = 1,
    Fsr     = 2, // DX12 FidelityFX FSR 3.x / FSR 4.x active.
};

// Active temporal state queries for downstream denoising passes, profiler, and Photo Mode.
TemporalAaKind GetActiveTemporalAaKind() noexcept;
bool IsTemporalAccumulationActive() noexcept; // True for SmaaT2x and Fsr (2-frame safe).
bool IsMultiFrameTaaActive() noexcept;        // True only for Fsr (multi-frame IIR safe).
uint32_t GetTemporalFrameIndex() noexcept;    // Monotonic render counter for view 0.
uint32_t GetTemporalPeriod() noexcept;        // Active Halton / temporal cycle length.
bool IsTemporalAaConverged(uint32_t minSettledFrames) noexcept;
bool IsPausedTemporalFrozen() noexcept;
void SetPausedTemporalFrozen(bool frozen) noexcept;

// Returns the frame-paired jitter consumed on the render thread.
void GetLastRenderedJitterPx(float& outJx, float& outJy) noexcept;

// Profiler debug SRV capture controls (debug visualization remains strictly inside src/profiler/).
void SetTemporalDebugSrvsCaptureActive(bool active) noexcept;
bool IsTemporalDebugSrvsCaptureActive() noexcept;

// Profiler GPU pass instrumentation hook.
constexpr uint32_t kPassKindFsr1Easu = 0u;
constexpr uint32_t kPassKindFsr3     = 1u;
constexpr uint32_t kPassKindFsr4     = 2u;

using TemporalGpuPassHookFn = void(*)(void* d3dCtx, uint32_t passKind, bool begin);
void SetTemporalGpuPassHook(TemporalGpuPassHookFn fn) noexcept;
void NotifyTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;

// Subsystem lifecycle and display texture copy helper (used by ResampleFix).
void InitTemporalAa() noexcept;

bool BlitDisplayTexture(
    ID3D11DeviceContext* d3dCtx,
    ID3D11ShaderResourceView* srcSrv,
    ID3D11RenderTargetView* dstRtv,
    uint32_t width,
    uint32_t height) noexcept;

// Executes pending linear-HDR Motion Blur -> DoF on Frostbite's active internal HDR target
// right before Stage 24 (worldFgTransparent) for non-FSR modes (SMAA 1x, SMAA T2x, AA Off, SSAA).
// Returns true if HDR was modified by either pass.
bool RunPreFinalPostHdrMbAndDof(
    uintptr_t viewAddr,
    uintptr_t renderCtxAddr) noexcept;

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

// Stage 24 (worldFgTransparent / lens flares & lens dirt) deferral seam for the FSR HDR path.
// When active, MotionVectors Stage 24 Pre skips early execution and TemporalAa replays the pass
// onto the post-AA / post-MB / post-DoF HDR target right before drawFinalPost.
bool IsStage24FgDeferralActive() noexcept;
bool TryDeferStage24FgTransparent(
    uintptr_t viewAddr,
    uintptr_t drawViewOutAddr) noexcept;

} // namespace ru::display
