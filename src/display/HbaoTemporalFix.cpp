// SPDX-License-Identifier: MIT
#include "display/HbaoTemporalFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// HbaoSystem::drawHbaoTemporalComposite (0x1405C63E0..0x1405C676A, runs at client render FPS):
// HbaoTemporalFilterMaxNumFrames (default 8 -> 267 ms at 30 FPS) shrinks to 133/67/33 ms at 60/120/240 FPS
// when stock HBAO or HbaoFull is active. CurrentN is L8 (0..255), so scaling up to 64 keeps 267 ms parity.
constexpr uintptr_t kAddrHbaoTempCompStart     = 0x1405C63E0ULL;
constexpr uintptr_t kAddrHbaoTempCompEnd       = 0x1405C676AULL;
constexpr uintptr_t kAddrHbaoTempMaxFramesSite = 0x1405C66AAULL;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_hbaoTempMaxFramesHook{};
std::atomic<uint32_t>         g_activeCalls{0};
std::atomic<int64_t>          g_hbaoLastQpc{0};
std::atomic<uint32_t>         g_hbaoEmaDtBits{0x3D088889u}; // 1/30f
double                        g_hbaoInvQpcFreq = 0.0;

void OnHbaoTemporalMaxFramesMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeCalls);
    const uint32_t baseFrames = static_cast<uint32_t>(ctx.rax);
    if (baseFrames == 0u || baseFrames >= 64u || g_hbaoInvQpcFreq <= 0.0) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const int64_t prev = g_hbaoLastQpc.exchange(now.QuadPart, std::memory_order_relaxed);
    uint32_t emaBits = g_hbaoEmaDtBits.load(std::memory_order_relaxed);
    float emaDt = 1.0f / 30.0f;
    std::memcpy(&emaDt, &emaBits, sizeof(emaDt));
    if (!std::isfinite(emaDt) || emaDt <= 0.0f) {
        emaDt = 1.0f / 30.0f;
    }

    if (prev > 0 && now.QuadPart > prev) {
        const float dt = static_cast<float>(static_cast<double>(now.QuadPart - prev) * g_hbaoInvQpcFreq);
        // Ignore sub-millisecond secondary views and long pause/load stalls.
        if (dt >= 0.001f && dt <= 0.25f) {
            emaDt = emaDt * 0.9f + dt * 0.1f;
            uint32_t nextBits = 0u;
            std::memcpy(&nextBits, &emaDt, sizeof(nextBits));
            g_hbaoEmaDtBits.store(nextBits, std::memory_order_relaxed);
        }
    }

    if (emaDt < (1.0f / 30.0f) - 0.001f) {
        const float ratio = (std::clamp)((1.0f / 30.0f) / emaDt, 1.0f, 8.0f);
        const uint32_t scaled = static_cast<uint32_t>(std::lround(static_cast<float>(baseFrames) * ratio));
        ctx.rax = static_cast<uintptr_t>((std::clamp)(scaled, baseFrames, 64u));
    }
}

} // namespace

void InstallHbaoTemporalFix() noexcept {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kExpectedHbaoTempFramesBytes[8] = {
        0xF3, 0x0F, 0x11, 0x45, 0x84,                   // movss dword ptr [rbp - 0x7c], xmm0
        0x89, 0x45, 0x88,                               // mov dword ptr [rbp - 0x78], eax
    };

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_hbaoInvQpcFreq = 1.0 / static_cast<double>(freq.QuadPart);
    }

    bool okHbaoTemp = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrHbaoTempMaxFramesSite,
            kAddrHbaoTempCompStart,
            kAddrHbaoTempCompEnd,
            "HbaoSystem::drawHbaoTemporalComposite",
            true)) {
        ru::hooks::HookTransaction txHbao;
        txHbao.SetDrainCounter(&g_activeCalls, 200);
        if (txHbao.AddMidVerified(
                g_hbaoTempMaxFramesHook,
                kAddrHbaoTempMaxFramesSite,
                kExpectedHbaoTempFramesBytes,
                sizeof(kExpectedHbaoTempFramesBytes),
                &OnHbaoTemporalMaxFramesMid,
                "HbaoSystem::drawHbaoTemporalComposite")) {
            txHbao.Commit();
            okHbaoTemp = true;
        }
    }

    log::Debug(
        "HbaoTemporalFix: %s (@ 0x%llX).",
        okHbaoTemp ? "hook armed" : "verification or mid-hook install failed",
        static_cast<unsigned long long>(kAddrHbaoTempMaxFramesSite));
}

} // namespace ru::display
