// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace ru::display {

// Explicit coordinator for cross-pass WorldRenderer handoffs (in ru_render_core):
//   Stage 21 (before radial blur) -> registered pre-transparent before-radial callback (MotionBlur)
//   Stage 21 (after radial blur)  -> registered pre-transparent after-radial callback (MotionVectors)
//   Stage 23 (DoF passthrough)    -> NotifyPipelineDofPassthrough (MotionVectors)
//   Stage 24 (pre-fgTransparent)  -> Stage24Delegate (TemporalAa: SMAA/Off MB+DoF or FSR deferral)
//   Stage 28.5 (pre-resample)     -> DispatchPreResampleCapture (PhotoModeCapture)
//
// WorldRenderer::drawRootView (0x1406DF0C0..0x1406E2B9C) hook map in execution order:
//   0x1406DF0C0  display/temporal/TemporalAa.cpp         inline entry (FinalPost/AA root view hook)
//   0x1406E03EB  display/temporal/MotionVectors.cpp      mid (Stage 15.5 camera MV + depth/gbuffer capture)
//   0x1406E0A47  display/passes/Gtao.cpp               mid (HBAO / GTAO intercept)
//   0x1406E18FC  display/world/WorldRenderPatches.cpp mid (Stage 21 pre-transparent -> RenderPipeline)
//   0x1406E1A2A  display/temporal/MotionVectors.cpp      mid (Stage 22->23 transition)
//   0x1406E1B32  display/temporal/MotionVectors.cpp      mid (Stage 24 pre -> Stage24Delegate)
//   0x1406E1B76  display/temporal/MotionVectors.cpp      mid (Stage 24 post)
//   0x1406E1F68  display/passes/AutoExposureFix.cpp    mid (pre-FinalPost auto-exposure)
//   0x1406E20EE  display/temporal/TemporalAa.cpp         mid (world overlay)
//   0x1406E246A  display/temporal/SmaaT2xFix.cpp         mid (SMAA T2x check/intercept)
//   0x1406E24BD  display/world/WorldRenderPatches.cpp mid (SMAA velocity null guard)
//   0x1406E2565  display/temporal/ResampleFix.cpp        mid (Stage 28.5 converged pre-resample -> RenderPipeline)
//   0x1406E258E  display/temporal/ResampleFix.cpp        mid (Stage 29 resample entry)
//   (also inspected read-only by profiler/GpuProfiler.cpp)
void InstallRenderPipeline() noexcept;

// Stage 21 pre-transparent callbacks (before and after radial wheel blur).
using PreTransparentPassCallback = void (*)(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput);

void RegisterPreTransparentBeforeRadial(PreTransparentPassCallback fn) noexcept;
void DispatchPreTransparentBeforeRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept;

void RegisterPreTransparentAfterRadial(PreTransparentPassCallback fn) noexcept;
void DispatchPreTransparentAfterRadial(
    void* worldRenderer,
    void* view,
    void* renderCtx,
    void* drawViewOutput) noexcept;

// Stage 23 DoF passthrough notification (breaks direct DiaphragmDof -> MotionVectors coupling).
using DofPassthroughCallback = void (*)(uint32_t viewIndex, bool passthrough) noexcept;
void RegisterDofPassthroughCallback(DofPassthroughCallback fn) noexcept;
void NotifyPipelineDofPassthrough(uint32_t viewIndex, bool passthrough) noexcept;

// Stage 24 deferral and pre-FinalPost linear-HDR MB/DoF delegate (breaks MotionVectors -> TemporalAa cycle).
struct Stage24Delegate {
    bool (*isDeferralActive)() noexcept                                              = nullptr;
    bool (*tryDeferFgTransparent)(uintptr_t viewAddr, uintptr_t drawViewOutAddr) noexcept = nullptr;
    bool (*runPreFinalPostHdrMbAndDof)(uintptr_t viewAddr, uintptr_t renderCtxAddr) noexcept = nullptr;
};

void RegisterStage24Delegate(const Stage24Delegate* del) noexcept;
bool IsPipelineStage24FgDeferralActive() noexcept;
bool TryPipelineDeferStage24FgTransparent(uintptr_t viewAddr, uintptr_t drawViewOutAddr) noexcept;
bool RunPipelinePreFinalPostHdrMbAndDof(uintptr_t viewAddr, uintptr_t renderCtxAddr) noexcept;

// Stage 28.5 pre-resample capture callback (used by PhotoModeCapture).
using PreResampleCaptureCallback = void (*)(
    uintptr_t viewAddr,
    uintptr_t worldRendererAddr,
    uintptr_t renderCtxAddr,
    uint32_t  ldrIdx) noexcept;

void RegisterPreResampleCaptureCallback(PreResampleCaptureCallback fn) noexcept;
void DispatchPreResampleCapture(
    uintptr_t viewAddr,
    uintptr_t worldRendererAddr,
    uintptr_t renderCtxAddr,
    uint32_t  ldrIdx) noexcept;

} // namespace ru::display
