// SPDX-License-Identifier: MIT
#pragma once

#include "core/Config.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ru::display {

enum class TemporalAaKind : uint8_t {
    Off     = 0,
    SmaaT2x = 1,
    Fsr     = 2, // DX12 FidelityFX FSR 3.x / FSR 4.x active.
};

struct EffectiveAaScaleState {
    AntiAliasingMode effectiveAa    = AntiAliasingMode::None;
    float            effectiveScale = 1.0f;
    bool             isTempOverride = false;
    bool             photoModeSsaa  = false;
};

// Shared pause-convergence tracker used by temporal AA passes (FSR and SMAA T2x) so static-camera
// freeze detection follows one consistent rule across temporal modes.
struct PausedFreezeTracker {
    uint32_t         staticFrames   = 0u;
    uint64_t         lastRevision   = 0ULL;
    AntiAliasingMode lastAa         = AntiAliasingMode::None;
    float            lastSharpness  = -1.0f;
    uint32_t         lastIntW       = 0u;
    uint32_t         lastIntH       = 0u;
    uint32_t         lastDspW       = 0u;
    uint32_t         lastDspH       = 0u;

    void Reset() noexcept {
        staticFrames = 0u;
    }

    // Evaluates whether static paused frames can continue accumulating and returns true once
    // the freeze threshold `convergeTarget` has been reached.
    bool Evaluate(
        bool             pausedStaticBase,
        bool             forceReset,
        uint64_t         curRevision,
        AntiAliasingMode curAa,
        float            curSharpness,
        uint32_t         intW,
        uint32_t         intH,
        uint32_t         dspW,
        uint32_t         dspH,
        uint32_t         convergeTarget) noexcept {
        const bool canAccum =
            pausedStaticBase &&
            !forceReset &&
            (curRevision == lastRevision) &&
            (curAa == lastAa) &&
            (std::fabs(curSharpness - lastSharpness) <= 1e-4f) &&
            (intW == lastIntW) &&
            (intH == lastIntH) &&
            (dspW == lastDspW) &&
            (dspH == lastDspH);
        if (!canAccum) {
            staticFrames  = 0u;
            lastRevision  = curRevision;
            lastAa        = curAa;
            lastSharpness = curSharpness;
            lastIntW      = intW;
            lastIntH      = intH;
            lastDspW      = dspW;
            lastDspH      = dspH;
            return false;
        }
        return staticFrames >= convergeTarget;
    }

    void NoteAccumulatedFrame() noexcept {
        staticFrames = (std::min)(staticFrames + 1u, 1000u);
    }
};

// Evaluates current effective AA mode and render scale (respecting Photo Mode SSAA override).
EffectiveAaScaleState ResolveEffectiveAaScaleState() noexcept;
TemporalAaKind EvaluateTemporalAaKind(uint32_t worldViewMode) noexcept;

// Active temporal state queries for downstream denoising passes, profiler, and Photo Mode.
TemporalAaKind GetActiveTemporalAaKind() noexcept;
bool IsTemporalAccumulationActive() noexcept; // True for SmaaT2x and Fsr (2-frame safe).
bool IsMultiFrameTaaActive() noexcept;        // True only for Fsr (multi-frame IIR safe).
uint32_t GetTemporalFrameIndex() noexcept;    // Monotonic render counter for view 0.
uint32_t GetTemporalPeriod() noexcept;        // Active Halton / temporal cycle length.
bool IsTemporalAaConverged(uint32_t minSettledFrames) noexcept;
bool IsPausedTemporalFrozen() noexcept;
void SetPausedTemporalFrozen(bool frozen) noexcept;

// Internal state mutators called by TemporalAa and JitterController.
void SetTemporalUpscalerDelegateAvailable(bool available) noexcept;
void SetTemporalStateShuttingDown(bool shuttingDown) noexcept;
void SetTemporalHaltonPeriodHint(uint32_t period) noexcept;
void AdvanceTemporalFrameIndex() noexcept;
void UpdateTemporalSettledHistory(bool hasHistory, uint32_t settledFrames) noexcept;
void IncrementTemporalSettledFrames(bool hasHistory) noexcept;
void SetLastRenderedJitterPx(bool valid, float jx, float jy) noexcept;

// Returns the frame-paired jitter consumed on the render thread.
void GetLastRenderedJitterPx(float& outJx, float& outJy) noexcept;

// Profiler debug SRV capture controls (debug visualization remains strictly inside tools/profiler/).
void SetTemporalDebugSrvsCaptureActive(bool active) noexcept;
bool IsTemporalDebugSrvsCaptureActive() noexcept;

// Profiler GPU pass instrumentation hook.
constexpr uint32_t kPassKindFsr1Easu = 0u;
constexpr uint32_t kPassKindFsr3     = 1u;
constexpr uint32_t kPassKindFsr4     = 2u;

using TemporalGpuPassHookFn = void(*)(void* d3dCtx, uint32_t passKind, bool begin);
void SetTemporalGpuPassHook(TemporalGpuPassHookFn fn) noexcept;
void NotifyTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept;

} // namespace ru::display
