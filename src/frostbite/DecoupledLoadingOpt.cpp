// SPDX-License-Identifier: MIT
#include "frostbite/EngineLoadingOptInternal.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "core/Time.h"
#include "frostbite/EngineAddresses.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ru::frostbite::loading_detail {
namespace {

// Decoupled loading: uncap GameTime::tick in Mode 0 (no level installed) and Mode 4 (opaque
// loading overlay), and gate GameRenderer::createUpdateJob via its native streaming-only skip
// path so visuals/Present stay phase-locked at 30 FPS while loading ticks run unlocked.
constexpr size_t    kOffMainServer            = 0x50ULL;
constexpr size_t    kOffMainClient            = 0x58ULL;
constexpr size_t    kOffMainGameTime          = 0x68ULL;
constexpr size_t    kOffServerLevel           = 0xD8ULL;
constexpr size_t    kOffClientLevel           = 0x78ULL;
constexpr size_t    kOffClientLevelSetupName  = 0x110ULL; // ClientLevel::m_levelSetup.m_name (const char*)
constexpr size_t    kOffGameTimeKind          = 0x28ULL;
constexpr float     kFrontEndTitleCapFps      = 30.0f;

constexpr uintptr_t kAddrGameTimeMode0Wait         = 0x1403B76E2ULL;
constexpr uintptr_t kAddrGameTimeMode4LoadingUncap = 0x1403B73A7ULL;
constexpr uint8_t   kSigGameTimeMode0Wait[14] = {
    0x4C, 0x8B, 0xC6, 0x0F, 0x28, 0xCE, 0x48,
    0x8B, 0xCE, 0xE8, 0x20, 0xE0, 0xFF, 0xFF,
};
constexpr uint8_t   kSigGameTimeMode4LoadingUncap[16] = {
    0xF2, 0x0F, 0x10, 0xBE, 0x98, 0x02, 0x00, 0x00,
    0x48, 0x8B, 0xCE, 0xE8, 0xE9, 0xF3, 0xFF, 0xFF,
};

constexpr uintptr_t kAddrGameRendererCreateUpdateJob    = 0x14029CFE0ULL;
constexpr uintptr_t kAddrGameRendererCreateUpdateJobEnd = 0x14029D699ULL;
constexpr uintptr_t kAddrGameRendererLoadingGateMid     = 0x14029D17AULL;
constexpr uint8_t   kSigGameRendererLoadingGate[18] = {
    0x45, 0x84, 0xE4, 0x0F, 0x85, 0x7B, 0x04, 0x00, 0x00,
    0x45, 0x84, 0xF6, 0x0F, 0x84, 0x72, 0x04, 0x00, 0x00,
};

ru::NoDestruct<SafetyHookMid> g_gameTimeMode0WaitHook{};
ru::NoDestruct<SafetyHookMid> g_gameTimeMode4LoadingUncapHook{};
ru::NoDestruct<SafetyHookMid> g_gameRendererLoadingGateHook{};

std::atomic<int64_t> g_nextLoadingVisualQpc{0};
int64_t              g_lastDrawnLoadingQpc = 0;
uint32_t             g_skippedLoadingTicks = 0u;
float                g_skippedLoadingDeltaSec = 0.0f;
float                g_skippedLoadingRealDeltaSec = 0.0f;

void FlushSkippedLoadingDeltas(SafetyHookContext& ctx, int64_t nowQpc, int64_t freq) noexcept {
    if (g_skippedLoadingTicks == 0u &&
        g_skippedLoadingDeltaSec <= 0.0f &&
        g_skippedLoadingRealDeltaSec <= 0.0f) {
        return;
    }

    float wallDt = 0.0f;
    if (g_lastDrawnLoadingQpc > 0 && nowQpc > g_lastDrawnLoadingQpc && freq > 0) {
        wallDt = static_cast<float>(
            static_cast<double>(nowQpc - g_lastDrawnLoadingQpc) / static_cast<double>(freq));
    }

    const float curDt = std::isfinite(ctx.xmm7.f32[0]) ? ctx.xmm7.f32[0] : 0.0f;
    const float curRealDt = std::isfinite(ctx.xmm6.f32[0]) ? ctx.xmm6.f32[0] : 0.0f;
    const float flushedDt = std::clamp(std::max(curDt + g_skippedLoadingDeltaSec, wallDt), 0.0f, 0.1f);
    const float flushedRealDt = std::clamp(std::max(curRealDt + g_skippedLoadingRealDeltaSec, wallDt), 0.0f, 0.1f);

    ctx.xmm7.f32[0] = flushedDt;
    ctx.xmm6.f32[0] = flushedRealDt;
    // Sync UICppScreen::m_deltaTime via the registered gameplay/UI callback so render-time
    // widgets (e.g. loading spinner) see the full frame interval instead of the last tick delta.
    const auto syncUiDt = g_syncUiDeltaCallback.load(std::memory_order_acquire);
    if (syncUiDt != nullptr) {
        syncUiDt(flushedRealDt);
    }

    g_skippedLoadingDeltaSec = 0.0f;
    g_skippedLoadingRealDeltaSec = 0.0f;
    g_skippedLoadingTicks = 0u;
}

bool DetectFrontEndLevelActive(uintptr_t mainPtr) noexcept {
    uintptr_t clientPtr   = 0ULL;
    uintptr_t clientLevel = 0ULL;
    if (!ru::seh::SafeReadPtr(mainPtr + kOffMainClient, clientPtr) ||
        !ru::seh::IsPlausibleUserPtr(clientPtr) ||
        !ru::seh::SafeReadPtr(clientPtr + kOffClientLevel, clientLevel) ||
        !ru::seh::IsPlausibleUserPtr(clientLevel)) {
        return false;
    }

    char nameBuf[128]{};
    return ru::seh::SafeReadCStrCopy(clientLevel + kOffClientLevelSetupName, nameBuf, sizeof(nameBuf)) &&
           ru::mem::AsciiContainsIgnoreCase(nameBuf, "FrontEnd");
}

void OnGameTimeMode0WaitMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    const auto selfAddr = static_cast<uintptr_t>(ctx.rsi);
    int32_t kind = -1;
    uintptr_t mainPtr = 0;
    uintptr_t mainGameTime = 0;
    if (!ru::seh::SafeReadI32(selfAddr + kOffGameTimeKind, kind) ||
        !ru::seh::SafeReadPtr(kGlobalMainPtr, mainPtr) ||
        !ru::seh::IsPlausibleUserPtr(mainPtr) ||
        !ru::seh::SafeReadPtr(mainPtr + kOffMainGameTime, mainGameTime)) {
        ru::state::SetMode0LoadingActive(false);
        return;
    }

    if (selfAddr == mainGameTime) {
        ru::state::SetFrontEndLevelActive(false);
    }

    if (!g_engineLoadingOptEnabled.load(std::memory_order_acquire)) {
        ru::state::SetMode0LoadingActive(false);
        return;
    }

    uintptr_t serverPtr = 0;
    uintptr_t serverLevel = 0;
    if (ru::seh::SafeReadPtr(mainPtr + kOffMainServer, serverPtr) &&
        ru::seh::IsPlausibleUserPtr(serverPtr)) {
        (void)ru::seh::SafeReadPtr(serverPtr + kOffServerLevel, serverLevel);
    }

    uintptr_t clientPtr = 0;
    uintptr_t clientLevel = 0;
    if (ru::seh::SafeReadPtr(mainPtr + kOffMainClient, clientPtr) &&
        ru::seh::IsPlausibleUserPtr(clientPtr)) {
        (void)ru::seh::SafeReadPtr(clientPtr + kOffClientLevel, clientLevel);
    }

    if (kind == 0 && selfAddr == mainGameTime && serverLevel == 0 && clientLevel == 0) {
        ru::state::SetMode0LoadingActive(true);
        ctx.xmm6.f64[0] = 0.0;
    } else {
        ru::state::SetMode0LoadingActive(false);
    }
}

void OnGameTimeMode4LoadingUncapMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    ru::state::SetMode0LoadingActive(false);

    const auto selfAddr = static_cast<uintptr_t>(ctx.rsi);
    uintptr_t mainPtr = 0;
    uintptr_t mainGameTime = 0;
    if (!ru::seh::SafeReadPtr(kGlobalMainPtr, mainPtr) ||
        !ru::seh::IsPlausibleUserPtr(mainPtr) ||
        !ru::seh::SafeReadPtr(mainPtr + kOffMainGameTime, mainGameTime) ||
        selfAddr != mainGameTime) {
        return;
    }

    const bool isFrontEnd = DetectFrontEndLevelActive(mainPtr);
    ru::state::SetFrontEndLevelActive(isFrontEnd);

    const bool loadingOptEnabled = g_engineLoadingOptEnabled.load(std::memory_order_acquire);
    if (loadingOptEnabled) {
        (void)RefreshLoadingMode();
        if (ru::state::IsOpaqueLoadingOverlayActive()) {
            // Set a very large MaxVariableFps target so waitForTargetFrameTime completes
            // Timer::update and exits on the first pass while keeping 30 Hz stepAnchor wall-clocked.
            ctx.xmm6.f32[0] = 100000.0f;
            return;
        }
    }

    if (isFrontEnd) {
        // Cap the idle FrontEnd title screen (30 FPS looping bootflow video) to 30 FPS via
        // normal GameTime pacing rather than decoupled loading so CPU stays idle between frames.
        // Intentionally independent of FastLoading (g_engineLoadingOptEnabled).
        const float curMaxFps = ctx.xmm6.f32[0];
        if (!std::isfinite(curMaxFps) || curMaxFps <= 0.0f || curMaxFps > kFrontEndTitleCapFps) {
            ctx.xmm6.f32[0] = kFrontEndTitleCapFps;
        }
    }
}

void OnGameRendererLoadingGateMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);
    if ((ctx.r12 & 0xFFULL) != 0ULL || (ctx.r14 & 0xFFULL) == 0ULL) {
        return;
    }

    const bool loadingCap =
        g_engineLoadingOptEnabled.load(std::memory_order_acquire) &&
        ru::state::IsLoadingVisualCapActive();
    if (!loadingCap) {
        g_nextLoadingVisualQpc.store(0, std::memory_order_relaxed);
        int64_t exitNowQpc = 0;
        const int64_t exitFreq = ru::time::QpcFreq();
        if (exitFreq > 0 && g_lastDrawnLoadingQpc > 0) {
            exitNowQpc = ru::time::NowQpc();
        }
        FlushSkippedLoadingDeltas(ctx, exitNowQpc, exitFreq);
        g_lastDrawnLoadingQpc = 0;
        return;
    }

    const int64_t freq = ru::time::QpcFreq();
    if (freq <= 0) {
        FlushSkippedLoadingDeltas(ctx, 0, 0);
        return;
    }

    const int64_t nowQpc = ru::time::NowQpc();
    const int64_t interval = (freq + 15) / 30;
    const int64_t nextQpc = g_nextLoadingVisualQpc.load(std::memory_order_relaxed);
    if (nextQpc == 0) {
        g_nextLoadingVisualQpc.store(nowQpc + interval, std::memory_order_relaxed);
        FlushSkippedLoadingDeltas(ctx, nowQpc, freq);
        g_lastDrawnLoadingQpc = nowQpc;
        return;
    }

    if (nowQpc < nextQpc) {
        const float dt = ctx.xmm7.f32[0];
        const float realDt = ctx.xmm6.f32[0];
        if (std::isfinite(dt) && dt > 0.0f) {
            g_skippedLoadingDeltaSec = std::min(g_skippedLoadingDeltaSec + dt, 0.25f);
        }
        if (std::isfinite(realDt) && realDt > 0.0f) {
            g_skippedLoadingRealDeltaSec = std::min(g_skippedLoadingRealDeltaSec + realDt, 0.25f);
        }
        ++g_skippedLoadingTicks;
        // Take Frostbite's native streaming-only skip-render branch (0x14029D5FE).
        ctx.r14 &= ~0xFFULL;
        return;
    }

    int64_t updatedNext = nextQpc + interval;
    if (nowQpc >= updatedNext) {
        updatedNext = nowQpc + interval;
    }
    g_nextLoadingVisualQpc.store(updatedNext, std::memory_order_relaxed);
    FlushSkippedLoadingDeltas(ctx, nowQpc, freq);
    g_lastDrawnLoadingQpc = nowQpc;
}

} // namespace

bool InstallDecoupledLoadingHooks() noexcept {
    const ru::hooks::MidHookSpec kLoadingMidHooks[] = {
        {&g_gameTimeMode0WaitHook,         kAddrGameTimeMode0Wait,          kAddrGameTimeTick,                kAddrGameTimeTickEnd,                kSigGameTimeMode0Wait,         sizeof(kSigGameTimeMode0Wait),         &OnGameTimeMode0WaitMid,         "EngineLoadingOpt(GameTime::tick Mode 0 uncap)"},
        {&g_gameTimeMode4LoadingUncapHook, kAddrGameTimeMode4LoadingUncap,  kAddrGameTimeTick,                kAddrGameTimeTickEnd,                kSigGameTimeMode4LoadingUncap, sizeof(kSigGameTimeMode4LoadingUncap), &OnGameTimeMode4LoadingUncapMid, "EngineLoadingOpt(GameTime::tick Mode 4 loading uncap)"},
        {&g_gameRendererLoadingGateHook,   kAddrGameRendererLoadingGateMid, kAddrGameRendererCreateUpdateJob, kAddrGameRendererCreateUpdateJobEnd, kSigGameRendererLoadingGate,   sizeof(kSigGameRendererLoadingGate),   &OnGameRendererLoadingGateMid,   "EngineLoadingOpt(GameRenderer::createUpdateJob 30 FPS loading gate)"},
    };
    ru::hooks::HookTransaction txM0;
    txM0.SetDrainCounter(&g_activeHookCalls, 200);
    if (txM0.AddMidTable(kLoadingMidHooks, std::size(kLoadingMidHooks))) {
        txM0.Commit();
        log::Debug("EngineLoadingOpt: Decoupled loading armed (uncapped ticks, phase-locked 30 FPS visual draw+Present).");
        return true;
    }
    txM0.Rollback();
    log::Warn("EngineLoadingOpt: Decoupled loading hook verification failed; rolled back.");
    return false;
}

} // namespace ru::frostbite::loading_detail
