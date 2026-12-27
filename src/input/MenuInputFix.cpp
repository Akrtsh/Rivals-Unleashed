// SPDX-License-Identifier: MIT
#include "input/MenuInputFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ru::input {
namespace {

// Client::update (0x140281470..0x140281D07) skips Client::updateInput on ticks == 0 render
// frames whenever TimeScale > 1e-6 and !Main::isPaused(). In Hideout, Command Post, and unpaused
// menus, that quantizes UI navigation input to 30 Hz (up to 33.3 ms lag and dropped fast taps).
// When the ClientUIMenuRootWidgetEntity singleton (0x141D9ECF0) is active, route ticks == 0 frames
// into Client::updateInput(self, realDt, 0) while leaving live driving input cadence untouched.
constexpr uintptr_t kAddrClientUpdateBegin  = 0x140281470ULL;
constexpr uintptr_t kAddrClientUpdateEnd    = 0x140281D07ULL;
constexpr uintptr_t kAddrMenuInputGateSite  = 0x140281A52ULL;
constexpr uintptr_t kAddrMenuInputCallSite  = 0x140281A5FULL;
constexpr uintptr_t kGlobalMenuRootPtr      = 0x141D9ECF0ULL;
constexpr uintptr_t kVtableMenuRootWidget   = 0x1415BE8A0ULL;

constexpr uint8_t kSigMenuInputGate[13] = {
    0x48, 0x8B, 0x43, 0x50,
    0x80, 0xB8, 0xDB, 0x00, 0x00, 0x00, 0x00,
    0x74, 0x11,
};

// UIInputManager::updateActions (0x1403570A0..0x14035723F) runs at render FPS via
// UISystem::update and resets m_repeatTimer ([rax+0x28]) to 0 on fire without carrying
// fractional overshoot or accounting for the skipped dt on the fire frame. At 30 FPS its
// period is T_30 = (ceil(interval / (1/30)) + 1) * (1/30), whereas at 120/240 FPS it
// accelerates by 23%..85%. Preserve bit-exact 0.0f reset at <= 30 FPS and carry overshoot
// against T_30 at > 30 FPS so menu and EasyDrive repeat matches vanilla 30 FPS 1:1.
constexpr uintptr_t kAddrUiInputActionsBegin = 0x1403570A0ULL;
constexpr uintptr_t kAddrUiInputActionsEnd   = 0x14035723FULL;
constexpr uintptr_t kAddrUiRepeatResetSite   = 0x14035718BULL;
constexpr uintptr_t kAddrUiRepeatResumeSite  = 0x140357194ULL;

constexpr uint8_t kSigUiRepeatReset[9] = {
    0xF3, 0x0F, 0x11, 0x50, 0x2C, // movss dword ptr [rax + 0x2c], xmm2
    0x44, 0x89, 0x60, 0x28,       // mov dword ptr [rax + 0x28], r12d
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
std::atomic<bool>             g_installed{false};
ru::hooks::StripedCallCounter g_activeMenuInputCalls{};
ru::NoDestruct<SafetyHookMid> g_menuRenderRateInputMidHook{};
ru::NoDestruct<SafetyHookMid> g_uiInputRepeatMidHook{};

void OnMenuRenderRateInput(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeMenuInputCalls);
    uintptr_t menuRoot = 0ULL;
    uintptr_t menuVft  = 0ULL;
    if (ru::seh::SafeReadPtr(kGlobalMenuRootPtr, menuRoot) &&
        ru::seh::IsPlausibleUserPtr(menuRoot) &&
        ru::seh::SafeReadPtr(menuRoot, menuVft) &&
        menuVft == kVtableMenuRootWidget) {
        ctx.rip = kAddrMenuInputCallSite;
    }
}

void OnUiInputRepeatCadence(SafetyHookContext& ctx) {
    ru::hooks::ScopedStripedActiveCall activeGuard(g_activeMenuInputCalls);
    float interval = 0.0f;
    if (!ru::seh::IsPlausibleUserPtr(ctx.rax) ||
        !ru::seh::SafeReadF32(ctx.rax + 0x20ULL, interval)) {
        return;
    }
    const float dt    = ctx.xmm6.f32[0];
    const float timer = ctx.xmm0.f32[0];
    float nextTimer   = 0.0f;
    constexpr float kRefDt30 = 1.0f / 30.0f;
    if (std::isfinite(dt) && dt > 1e-5f && dt < kRefDt30 - 1e-4f &&
        std::isfinite(interval) && interval >= 0.0f && std::isfinite(timer)) {
        const float refSteps =
            std::ceil((std::max)(0.0f, interval * 30.0f - 1e-4f)) + 1.0f;
        const float targetPeriod = refSteps * kRefDt30;
        const float minPreRoll   = interval - targetPeriod;
        const float maxCarry     = (interval > 1e-5f) ? (interval - 1e-5f) : -1e-5f;
        nextTimer = fb::clamp(timer + dt - targetPeriod, minPreRoll, maxCarry);
    }
    if (!ru::seh::WriteFieldSafeNoProtect<float>(ctx.rax + 0x2CULL, ctx.xmm2.f32[0]) ||
        !ru::seh::WriteFieldSafeNoProtect<float>(ctx.rax + 0x28ULL, nextTimer)) {
        return;
    }
    ctx.rip = kAddrUiRepeatResumeSite;
}

bool TryInstallVerifiedMidHook(
    uintptr_t targetAddr,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    safetyhook::MidHookFn callback,
    ru::NoDestruct<SafetyHookMid>& outHook,
    const char* label) noexcept {
    if (!ru::mem::IsMemoryReadable(targetAddr, 16) ||
        !ru::hooks::VerifyFunctionPdataContaining(targetAddr, expectedBegin, expectedEnd, label, true)) {
        ru::log::Warn("MenuInputFix: %s (0x%llX) failed .pdata verification; skipping.",
                      label, static_cast<unsigned long long>(targetAddr));
        return false;
    }
    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeMenuInputCalls, 200);
    if (!tx.AddMid(outHook, targetAddr, callback, label)) {
        return false;
    }
    tx.Commit();
    return true;
}

} // namespace

void InstallMenuInputFix() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (ru::hooks::VerifyPrologueBytes(
            kAddrMenuInputGateSite,
            kSigMenuInputGate,
            sizeof(kSigMenuInputGate),
            "Client::update(MenuRenderRateInput)")) {
        TryInstallVerifiedMidHook(
            kAddrMenuInputGateSite,
            kAddrClientUpdateBegin,
            kAddrClientUpdateEnd,
            &OnMenuRenderRateInput,
            g_menuRenderRateInputMidHook,
            "Client::update(MenuRenderRateInput)");
    }

    if (ru::hooks::VerifyPrologueBytes(
            kAddrUiRepeatResetSite,
            kSigUiRepeatReset,
            sizeof(kSigUiRepeatReset),
            "UIInputManager::updateActions(RepeatCadence)")) {
        TryInstallVerifiedMidHook(
            kAddrUiRepeatResetSite,
            kAddrUiInputActionsBegin,
            kAddrUiInputActionsEnd,
            &OnUiInputRepeatCadence,
            g_uiInputRepeatMidHook,
            "UIInputManager::updateActions(RepeatCadence)");
    }

    ru::log::Debug(
        "MenuInputFix: installed (MenuInput=%d, UiRepeat=%d).",
        static_cast<bool>(*g_menuRenderRateInputMidHook) ? 1 : 0,
        static_cast<bool>(*g_uiInputRepeatMidHook) ? 1 : 0);
}

} // namespace ru::input
