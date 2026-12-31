// SPDX-License-Identifier: MIT
#include "core/RuntimeState.h"
#include "core/Locks.h"
#include "core/Time.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace ru::state {
namespace {

std::atomic<uint64_t>  g_pausedSceneRevision{1ULL};
std::atomic<uint64_t>  g_drivingMenuCloseGen{0ULL};
std::atomic<int64_t>   g_lastGameplaySimQpc{0};
std::atomic<float>     g_smoothedFrameDelta{1.0f / 30.0f};
std::atomic<bool>      g_mode0LoadingActive{false};
std::atomic<uint64_t>  g_mainFrameSequence{0ULL};
SRWLOCK                g_fsrNameLock = SRWLOCK_INIT;
char                   g_fsr3DisplayName[32] = "FSR 3.1";
char                   g_fsr4DisplayName[32] = "FSR 4";
std::atomic<uint32_t>  g_dxAsyncInFlightCount{0u};
std::atomic<bool>      g_keyboardActiveInputDevice{false};
std::atomic<uintptr_t> g_gameWindowHwnd{0};
std::atomic<bool>      g_gameWindowForegroundKnown{false};
std::atomic<bool>      g_gameWindowForeground{false};

void CopyFixedName(char* out, size_t cap, const char* src) noexcept {
    if (out == nullptr || cap == 0u) {
        return;
    }
    const size_t len = (src != nullptr) ? std::strlen(src) : 0u;
    const size_t copyLen = std::min(len, cap - 1u);
    if (copyLen > 0u) {
        std::memcpy(out, src, copyLen);
    }
    out[copyLen] = '\0';
}

void SetLockedDisplayName(char (&dst)[32], const char* name, const char* fallback) noexcept {
    const char* effective = (name != nullptr && name[0] != '\0') ? name : fallback;
    ru::SrwExclusiveLock lock(g_fsrNameLock);
    CopyFixedName(dst, sizeof(dst), effective);
}

void CopyLockedDisplayName(char* out, size_t cap, const char (&src)[32]) noexcept {
    ru::SrwSharedLock lock(g_fsrNameLock);
    CopyFixedName(out, cap, src);
}

} // namespace

#define RU_DEFINE_BOOL_STATE(GetName, SetName, VarName, InitVal)                                  \
    namespace { std::atomic<bool> VarName{InitVal}; }                                             \
    bool GetName() noexcept { return VarName.load(std::memory_order_acquire); }                   \
    void SetName(bool value) noexcept { VarName.store(value, std::memory_order_release); }

RU_DEFINE_BOOL_STATE(IsPhotoModeActive,          SetPhotoModeActive,          g_photoModeActive,          false)
RU_DEFINE_BOOL_STATE(IsPhotoModeCaptureBusy,     SetPhotoModeCaptureBusy,     g_photoModeCaptureBusy,     false)
RU_DEFINE_BOOL_STATE(IsSimulationPaused,         SetSimulationPaused,         g_simulationPaused,         false)
RU_DEFINE_BOOL_STATE(IsLoadingBurstWindowActive, SetLoadingBurstWindowActive, g_loadingBurstWindowActive, true)
RU_DEFINE_BOOL_STATE(IsOpaqueLoadingOverlayActive, SetOpaqueLoadingOverlayActive, g_opaqueLoadingOverlayActive, false)
RU_DEFINE_BOOL_STATE(IsFrontEndLevelActive,      SetFrontEndLevelActive,      g_frontEndLevelActive,      false)
RU_DEFINE_BOOL_STATE(IsUiContextStateReady,      SetUiContextStateReady,      g_uiContextStateReady,      false)
RU_DEFINE_BOOL_STATE(IsInGarageOrHideout,        SetInGarageOrHideout,        g_inGarageOrHideout,        false)
RU_DEFINE_BOOL_STATE(IsDrivingMenuOpen,          SetDrivingMenuOpen,          g_drivingMenuOpen,          false)
RU_DEFINE_BOOL_STATE(IsMenuRootActive,           SetMenuRootActive,           g_menuRootActive,           false)
RU_DEFINE_BOOL_STATE(IsScreenFadeActiveCached,   SetScreenFadeActiveCached,   g_screenFadeActiveCached,   false)
RU_DEFINE_BOOL_STATE(IsWeatherStateValid,        SetWeatherStateValid,        g_weatherStateValid,        false)
RU_DEFINE_BOOL_STATE(IsWeatherWet,               SetWeatherWet,               g_weatherWet,               false)
RU_DEFINE_BOOL_STATE(IsAntiLag2Available,        SetAntiLag2Available,        g_antiLag2Available,        false)
RU_DEFINE_BOOL_STATE(IsNvidiaReflexAvailable,    SetNvidiaReflexAvailable,    g_nvidiaReflexAvailable,    false)
RU_DEFINE_BOOL_STATE(IsFsr3Supported,            SetFsr3Supported,            g_fsr3Supported,            false)
RU_DEFINE_BOOL_STATE(IsFsr4Supported,            SetFsr4Supported,            g_fsr4Supported,            false)

#undef RU_DEFINE_BOOL_STATE

void NotifyPausedSceneDirty() noexcept {
    g_pausedSceneRevision.fetch_add(1ULL, std::memory_order_acq_rel);
}

uint64_t GetPausedSceneRevision() noexcept {
    return g_pausedSceneRevision.load(std::memory_order_acquire);
}

void NotifyDrivingMenuClosed() noexcept {
    g_drivingMenuCloseGen.fetch_add(1ULL, std::memory_order_acq_rel);
}

uint64_t GetDrivingMenuCloseGeneration() noexcept {
    return g_drivingMenuCloseGen.load(std::memory_order_acquire);
}

void NotifyGameplaySimTick() noexcept {
    g_lastGameplaySimQpc.store(ru::time::NowQpc(), std::memory_order_relaxed);
}

bool IsGameplaySimActive() noexcept {
    const int64_t qpcFreq = ru::time::QpcFreq();
    const int64_t lastSim = g_lastGameplaySimQpc.load(std::memory_order_relaxed);
    if (qpcFreq <= 0 || lastSim <= 0) {
        return false;
    }
    const int64_t now = ru::time::NowQpc();
    // Active if a 30 Hz vehicle simulation tick ran within the last 0.20 seconds (6 physics ticks).
    return now >= lastSim && (now - lastSim) <= (qpcFreq / 5);
}

void UpdateFrameDelta(float dtSeconds) noexcept {
    if (!std::isfinite(dtSeconds) || dtSeconds <= 0.0001f || dtSeconds >= 0.25f) {
        return;
    }
    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    const float clamped = std::clamp(dtSeconds, kMinDt, kMaxDt);
    const float prev = g_smoothedFrameDelta.load(std::memory_order_relaxed);
    g_smoothedFrameDelta.store(std::clamp(prev + 0.15f * (clamped - prev), kMinDt, kMaxDt), std::memory_order_relaxed);
}

float GetSmoothedFrameDelta() noexcept {
    return std::clamp(g_smoothedFrameDelta.load(std::memory_order_relaxed), 1.0f / 240.0f, 1.0f / 30.0f);
}

void SetMode0LoadingActive(bool active) noexcept {
    g_mode0LoadingActive.store(active, std::memory_order_release);
}

bool IsLoadingVisualCapActive() noexcept {
    return g_mode0LoadingActive.load(std::memory_order_acquire) || IsOpaqueLoadingOverlayActive();
}

uint64_t GetMainFrameSequence() noexcept {
    return g_mainFrameSequence.load(std::memory_order_acquire);
}

uint64_t IncrementMainFrameSequence() noexcept {
    return g_mainFrameSequence.fetch_add(1ULL, std::memory_order_release) + 1ULL;
}

void SetFsr3DisplayName(const char* name) noexcept { SetLockedDisplayName(g_fsr3DisplayName, name, "FSR 3.1"); }
void CopyFsr3DisplayName(char* out, size_t cap) noexcept { CopyLockedDisplayName(out, cap, g_fsr3DisplayName); }
void SetFsr4DisplayName(const char* name) noexcept { SetLockedDisplayName(g_fsr4DisplayName, name, "FSR 4"); }
void CopyFsr4DisplayName(char* out, size_t cap) noexcept { CopyLockedDisplayName(out, cap, g_fsr4DisplayName); }

uint32_t GetDxAsyncInFlightCount() noexcept {
    return g_dxAsyncInFlightCount.load(std::memory_order_relaxed);
}

void IncrementDxAsyncInFlightCount() noexcept {
    g_dxAsyncInFlightCount.fetch_add(1u, std::memory_order_relaxed);
}

void DecrementDxAsyncInFlightCount() noexcept {
    uint32_t cur = g_dxAsyncInFlightCount.load(std::memory_order_relaxed);
    while (cur > 0u &&
           !g_dxAsyncInFlightCount.compare_exchange_weak(
               cur, cur - 1u, std::memory_order_relaxed, std::memory_order_relaxed)) {}
}

void NotifyKeyboardActivity() noexcept { g_keyboardActiveInputDevice.store(true, std::memory_order_release); }
void NotifyGamepadActivity() noexcept { g_keyboardActiveInputDevice.store(false, std::memory_order_release); }
bool IsKeyboardActiveInputDevice() noexcept { return g_keyboardActiveInputDevice.load(std::memory_order_acquire); }

void SetGameWindowHwnd(void* hwnd) noexcept {
    g_gameWindowHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_release);
}

void* GetGameWindowHwnd() noexcept {
    return reinterpret_cast<void*>(g_gameWindowHwnd.load(std::memory_order_acquire));
}

void SetGameWindowForeground(bool foreground) noexcept {
    g_gameWindowForeground.store(foreground, std::memory_order_release);
    g_gameWindowForegroundKnown.store(true, std::memory_order_release);
}

bool IsGameWindowForeground() noexcept {
    if (g_gameWindowForegroundKnown.load(std::memory_order_acquire)) {
        return g_gameWindowForeground.load(std::memory_order_acquire);
    }
    const auto hwnd = reinterpret_cast<HWND>(g_gameWindowHwnd.load(std::memory_order_acquire));
    const bool haveGameHwnd = (hwnd != nullptr && IsWindow(hwnd));
    if (haveGameHwnd && IsIconic(hwnd)) {
        return false;
    }
    const HWND fg = GetForegroundWindow();
    if (!fg || (!haveGameHwnd && IsIconic(fg))) {
        return false;
    }
    if (haveGameHwnd && fg == hwnd) {
        return true;
    }
    DWORD fgPid = 0u;
    GetWindowThreadProcessId(fg, &fgPid);
    return fgPid == GetCurrentProcessId();
}

} // namespace ru::state
