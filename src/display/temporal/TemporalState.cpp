// SPDX-License-Identifier: MIT
#include "display/temporal/TemporalState.h"

#include "core/Config.h"
#include "core/Locks.h"
#include "frostbite/EngineSettings.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace ru::display {
namespace {

std::atomic<bool>                  g_shuttingDown{false};
std::atomic<bool>                  g_upscalerDelegateAvailable{false};
std::atomic<uint32_t>              g_temporalFrameIndex{0u};
std::atomic<uint32_t>              g_fsrHaltonPeriodHint{8u};
std::atomic<uint32_t>              g_settledFrames{0u};
std::atomic<bool>                  g_hasSettledHistory{false};
std::atomic<bool>                  g_pausedTemporalFrozen{false};
std::atomic<bool>                  g_captureDebugSrvs{false};
std::atomic<TemporalGpuPassHookFn> g_gpuPassHook{nullptr};

SRWLOCK           g_jitterLock = SRWLOCK_INIT;
bool              g_hasLastRenderedJitter = false;
float             g_lastRenderedJitterPxX = 0.0f;
float             g_lastRenderedJitterPxY = 0.0f;
std::atomic<bool> g_hasLastRenderedJitterAtomic{false};

} // namespace

EffectiveAaScaleState ResolveEffectiveAaScaleState() noexcept {
    EffectiveAaScaleState out{};
    const Config cfg = Config::Get();
    const float tempOverride = ru::frostbite::GetTemporaryResolutionScaleOverride();
    out.isTempOverride = std::isfinite(tempOverride) && (tempOverride > 0.0f);
    out.photoModeSsaa  = out.isTempOverride && (tempOverride > 1.001f);
    out.effectiveScale = out.isTempOverride ? tempOverride : GetEffectiveRenderScale(cfg);
    out.effectiveAa    = ResolveEffectiveAntiAliasingMode(cfg);
    return out;
}

TemporalAaKind EvaluateTemporalAaKind(uint32_t worldViewMode) noexcept {
    if (worldViewMode != 0u) {
        return TemporalAaKind::Off;
    }

    const EffectiveAaScaleState aa = ResolveEffectiveAaScaleState();

    if (IsFidelityFxTemporalUpscaler(aa.effectiveAa) &&
        !aa.photoModeSsaa &&
        aa.effectiveScale <= 1.001f &&
        g_upscalerDelegateAvailable.load(std::memory_order_acquire)) {
        return TemporalAaKind::Fsr;
    }

    if (aa.effectiveAa == AntiAliasingMode::SmaaT2x) {
        return TemporalAaKind::SmaaT2x;
    }
    return TemporalAaKind::Off;
}

TemporalAaKind GetActiveTemporalAaKind() noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire)) {
        return TemporalAaKind::Off;
    }
    return EvaluateTemporalAaKind(0u);
}

bool IsTemporalAccumulationActive() noexcept {
    const TemporalAaKind k = GetActiveTemporalAaKind();
    return k == TemporalAaKind::SmaaT2x ||
           k == TemporalAaKind::Fsr;
}

bool IsMultiFrameTaaActive() noexcept {
    return GetActiveTemporalAaKind() == TemporalAaKind::Fsr;
}

uint32_t GetTemporalFrameIndex() noexcept {
    return g_temporalFrameIndex.load(std::memory_order_acquire);
}

uint32_t GetTemporalPeriod() noexcept {
    const TemporalAaKind k = GetActiveTemporalAaKind();
    if (k == TemporalAaKind::SmaaT2x) {
        return 2u;
    }
    if (k == TemporalAaKind::Fsr) {
        const uint32_t hint = g_fsrHaltonPeriodHint.load(std::memory_order_acquire);
        return (hint > 0u) ? (std::clamp)(hint, 1u, 256u) : 8u;
    }
    return 1u;
}

bool IsTemporalAaConverged(uint32_t minSettledFrames) noexcept {
    if (!IsTemporalAccumulationActive()) {
        return true;
    }
    if (!g_hasSettledHistory.load(std::memory_order_acquire)) {
        return false;
    }
    return g_settledFrames.load(std::memory_order_acquire) >= minSettledFrames;
}

bool IsPausedTemporalFrozen() noexcept {
    return g_pausedTemporalFrozen.load(std::memory_order_acquire);
}

void SetPausedTemporalFrozen(bool frozen) noexcept {
    g_pausedTemporalFrozen.store(frozen, std::memory_order_release);
}

void SetTemporalUpscalerDelegateAvailable(bool available) noexcept {
    g_upscalerDelegateAvailable.store(available, std::memory_order_release);
}

void SetTemporalStateShuttingDown(bool shuttingDown) noexcept {
    g_shuttingDown.store(shuttingDown, std::memory_order_release);
    if (shuttingDown) {
        g_settledFrames.store(0u, std::memory_order_release);
        g_hasSettledHistory.store(false, std::memory_order_release);
        g_pausedTemporalFrozen.store(false, std::memory_order_release);
        SetLastRenderedJitterPx(false, 0.0f, 0.0f);
    }
}

void SetTemporalHaltonPeriodHint(uint32_t period) noexcept {
    g_fsrHaltonPeriodHint.store((std::clamp)(period, 1u, 256u), std::memory_order_release);
}

void AdvanceTemporalFrameIndex() noexcept {
    g_temporalFrameIndex.fetch_add(1u, std::memory_order_acq_rel);
}

void UpdateTemporalSettledHistory(bool hasHistory, uint32_t settledFrames) noexcept {
    g_settledFrames.store(settledFrames, std::memory_order_release);
    g_hasSettledHistory.store(hasHistory, std::memory_order_release);
}

void IncrementTemporalSettledFrames(bool hasHistory) noexcept {
    const uint32_t s = g_settledFrames.load(std::memory_order_acquire);
    g_settledFrames.store((std::min)(s + 1u, 10000u), std::memory_order_release);
    g_hasSettledHistory.store(hasHistory, std::memory_order_release);
}

void SetLastRenderedJitterPx(bool valid, float jx, float jy) noexcept {
    if (!valid && !g_hasLastRenderedJitterAtomic.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    ru::SrwExclusiveLock lock(g_jitterLock);
    g_hasLastRenderedJitter = valid;
    g_lastRenderedJitterPxX = valid ? jx : 0.0f;
    g_lastRenderedJitterPxY = valid ? jy : 0.0f;
    if (valid) {
        g_hasLastRenderedJitterAtomic.store(true, std::memory_order_release);
    }
}

void GetLastRenderedJitterPx(float& outJx, float& outJy) noexcept {
    ru::SrwSharedLock lock(g_jitterLock);
    if (g_hasLastRenderedJitter) {
        outJx = g_lastRenderedJitterPxX;
        outJy = g_lastRenderedJitterPxY;
    } else {
        outJx = 0.0f;
        outJy = 0.0f;
    }
}

void SetTemporalDebugSrvsCaptureActive(bool active) noexcept {
    g_captureDebugSrvs.store(active, std::memory_order_release);
}

bool IsTemporalDebugSrvsCaptureActive() noexcept {
    return g_captureDebugSrvs.load(std::memory_order_acquire);
}

void SetTemporalGpuPassHook(TemporalGpuPassHookFn fn) noexcept {
    g_gpuPassHook.store(fn, std::memory_order_release);
}

void NotifyTemporalGpuPass(void* d3dCtx, uint32_t passKind, bool begin) noexcept {
    const TemporalGpuPassHookFn fn = g_gpuPassHook.load(std::memory_order_acquire);
    if (fn != nullptr) {
        fn(d3dCtx, passKind, begin);
    }
}

} // namespace ru::display
